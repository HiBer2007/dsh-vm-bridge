# SPDX-License-Identifier: LicenseRef-OIHS-1.1
# End-to-end test for the PVE backend against a dependency-free fake PVE API +
# VNC-over-WebSocket server.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$ServerScript
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-pve-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = $Exe

$listener = [System.Net.Sockets.TcpListener]::new([System.Net.IPAddress]::Loopback, 0)
$listener.Start()
$script:Port = $listener.LocalEndpoint.Port
$listener.Stop()
$script:Endpoint = "http://127.0.0.1:$($script:Port)"
$script:Token = 'root@pam!test=secret'
$script:Node = $null
$script:NodeOut = Join-Path $script:Root 'node.out'
$script:NodeErr = Join-Path $script:Root 'node.err'

function Check {
  param([string]$Name, [scriptblock]$Body)
  try {
    $result = & $Body
    if ($result -eq $false) { throw 'assertion returned false' }
    Write-Host "PASS  $Name"
  } catch {
    [void]$script:Failures.Add("$Name : $($_.Exception.Message)")
    Write-Host "FAIL  $Name : $($_.Exception.Message)"
  }
}

function Invoke-Vmbridge {
  param([string[]]$Arguments)
  $all = @('--config-dir', $script:Root) + $Arguments
  $raw = (& $script:Exe @all 2>&1 | Out-String)
  $code = $LASTEXITCODE
  $parsed = $null
  try { $parsed = $raw | ConvertFrom-Json } catch { $parsed = $null }
  return @{ exit = $code; json = $parsed; raw = $raw }
}

function Get-FakeState {
  return Invoke-RestMethod -Uri "$($script:Endpoint)/__state" -TimeoutSec 5
}

try {
  $node = (Get-Command node -ErrorAction Stop).Source
  $script:Node = Start-Process -FilePath $node `
    -ArgumentList @($ServerScript, "$($script:Port)") `
    -PassThru -WindowStyle Hidden `
    -RedirectStandardOutput $script:NodeOut -RedirectStandardError $script:NodeErr
  $ready = $false
  for ($i = 0; $i -lt 80; $i++) {
    try {
      $null = Get-FakeState
      $ready = $true
      break
    } catch {
      Start-Sleep -Milliseconds 100
    }
  }
  if (-not $ready) {
    $err = Get-Content $script:NodeErr -ErrorAction SilentlyContinue | Out-String
    throw "fake PVE server did not start: $err"
  }

  Check 'setup stores the endpoint/token and reports PVE available' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'pve', '--endpoint', $script:Endpoint,
      '--token', $script:Token, '--node', 'pve1', '--insecure',
      '--import-storage', 'local')
    $credText = Get-Content -LiteralPath (Join-Path $script:Root 'credentials.dat') -Raw
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'pve' -and
      $r.json.data.backend.available -eq $true -and
      $r.json.data.sandbox_only -eq $false -and
      $credText -notmatch [regex]::Escape($script:Token)
  }

  Check 'backend test passes and advertises VNC plus local preset import' {
    $r = Invoke-Vmbridge @('backend', 'test', '--backend', 'pve')
    $caps = $r.json.data.capabilities
    $r.exit -eq 0 -and $r.json.data.passed -eq $true -and
      $caps.screenshot -eq 'full' -and $caps.input -eq 'full' -and
      $caps.sandbox_disks -eq $true -and $caps.remote_connect -eq $true -and
      $caps.snapshot -eq $true -and $caps.preset_style -eq 'import-volume' -and
      $caps.extra.note -match 'template=<template vmid>' -and
      $caps.extra.note -match 'import_from=' -and
      $caps.extra.note -match 'import-storage' -and
      $caps.extra.note -match 'multipart'
  }

  $vmId = $null
  Check 'vm create calls the PVE API and returns a sandbox record' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-fake', '--disposition',
      'sandbox', '--expire-at', '+1h', '--cpu', '2', '--mem', '512', '--disk', '2',
      '--purpose', 'pve fake smoke create')
    $script:vmId = $r.json.data.id
    $state = Get-FakeState
    $r.exit -eq 0 -and $r.json.data.backend -eq 'pve' -and
      $r.json.data.disposition -eq 'sandbox' -and
      $r.json.data.config.cpu -eq 2 -and $r.json.data.config.mem_mb -eq 512 -and
      $r.json.data.config.disk_gb -eq 2 -and
      @($state.vms | Where-Object { $_.vmid -eq '100' }).Count -eq 1
  }

  Check 'vm configure updates CPU/memory and resizes the PVE disk' {
    $r = Invoke-Vmbridge @('vm', 'configure', $script:vmId, '--cpu', '4', '--mem',
      '1024', '--disk', '3')
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.vmid -eq '100' } | Select-Object -First 1
    $r.exit -eq 0 -and $vm.cores -eq 4 -and $vm.memory -eq 1024 -and
      $vm.scsi0 -eq 'local-lvm:3'
  }

  Check 'PVE template clone refuses a non-template source before cloning' {
    $before = @((Get-FakeState).vms).Count
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-bad-clone', '--disposition',
      'sandbox', '--expire-at', '+1h', '--extra', 'template=100')
    $state = Get-FakeState
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT' -and
      @($state.vms).Count -eq $before -and
      @($state.requests | Where-Object { $_.path -like '*/clone' }).Count -eq 0
  }

  Check 'vm start reaches the PVE running state' {
    $r = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'connect info returns the PVE vncproxy ticket, port and WebSocket URL' {
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $d = $r.json.data
    $ticket = 'ticket-100:root@pam'
    $expectedWs = 'ws://127.0.0.1:5900/api2/json/nodes/pve1/qemu/100/vncwebsocket' +
      '?port=5900&vncticket=ticket-100%3Aroot%40pam'
    $state = Get-FakeState
    $proxyCalls = @($state.requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -eq '/nodes/pve1/qemu/100/vncproxy' -and
        $_.body -match '(^|&)websocket=1(&|$)'
    })
    $records = Get-ChildItem -LiteralPath (Join-Path $script:Root 'images/pve') -Recurse -File
    $leaked = @($records | Where-Object {
      (Get-Content -LiteralPath $_.FullName -Raw -ErrorAction SilentlyContinue) -match
        [regex]::Escape($ticket)
    })
    $audit = Invoke-Vmbridge @('audit', 'list', '--vm', $script:vmId, '--limit', '50')
    $auditLeak = $audit.raw -match [regex]::Escape($ticket) -or
      $audit.raw -match [regex]::Escape('ticket-100%3Aroot%40pam')
    $r.exit -eq 0 -and $d.kind -eq 'novnc' -and
      $d.address -eq $script:Endpoint -and $d.url -match 'vmid=100' -and
      $d.url -match 'node=pve1' -and $d.running -eq $true -and
      $d.one_time_credential -eq $ticket -and $d.vncticket -eq $ticket -and
      $d.port -eq 5900 -and $d.password -eq 'vnc-fixed-password' -and
      $null -eq $d.expires_at -and $d.websocket_url -eq $expectedWs -and
      $d.note -match 'not a browser cookie' -and
      $d.note -match 'authenticated PVE web session' -and
      $d.websocket_url -notmatch [regex]::Escape($ticket) -and
      $proxyCalls.Count -ge 1 -and $leaked.Count -eq 0 -and
      $audit.exit -eq 0 -and -not $auditLeak
  }

  Check 'screen capture reads RFB through the PVE WebSocket' {
    $out = Join-Path $script:Root 'pve-capture.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -eq 320 -and $r.json.data.height -eq 240 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'input send reaches the PVE WebSocket VNC server' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--move', '10,20',
      '--click', 'left', '--text', 'hi', '--combo', 'ctrl+s')
    $r.exit -eq 0 -and $r.json.data.accepted -eq $true -and $r.json.data.count -eq 4
  }

  Check 'pause and resume map to PVE suspend/resume' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $paused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $running = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $pause.exit -eq 0 -and $pause.json.data.state -eq 'paused' -and
      $paused.json.data.state -eq 'paused' -and
      $resume.exit -eq 0 -and $resume.json.data.state -eq 'running' -and
      $running.json.data.state -eq 'running'
  }

  Check 'PVE snapshots create and list against the API' {
    $create = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name',
      'pve-snap', '--description', 'before rollback', '--purpose', 'pve fake snapshot')
    if ($create.exit -ne 0) { throw "PVE snapshot create failed: $($create.raw)" }
    $dup = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name', 'pve-snap')
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $snap = $list.json.data.snapshots | Where-Object { $_.name -eq 'pve-snap' } |
      Select-Object -First 1
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.vmid -eq '100' } | Select-Object -First 1
    return $create.exit -eq 0 -and $create.json.data.name -eq 'pve-snap' -and
      $create.json.data.description -eq 'before rollback' -and
      $create.json.data.state -eq 'running' -and $create.json.data.created_at -and
      $dup.exit -eq 1 -and $dup.json.error.code -eq 'ALREADY_EXISTS' -and
      $list.exit -eq 0 -and $list.json.data.total -eq 1 -and ($null -ne $snap) -and
      $snap.description -eq 'before rollback' -and $snap.state -eq 'running' -and
      @($vm.snapshots | Where-Object { $_.name -eq 'pve-snap' }).Count -eq 1
  }

  Check 'PVE snapshot rollback restores the recorded running state' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $paused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name', 'pve-snap')
    if ($restore.exit -ne 0) { throw "PVE snapshot rollback failed: $($restore.raw)" }
    $running = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    return $pause.exit -eq 0 -and $paused.json.data.state -eq 'paused' -and
      $restore.exit -eq 0 -and $restore.json.data.restored -eq $true -and
      $restore.json.data.state -eq 'running' -and $running.json.data.state -eq 'running'
  }

  Check 'PVE snapshot delete works and missing snapshots are NOT_FOUND' {
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name', 'pve-snap')
    $gone = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $missing = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name', 'pve-snap')
    $missingDelete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name',
      'pve-snap')
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.vmid -eq '100' } | Select-Object -First 1
    return $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true -and
      $gone.exit -eq 0 -and $gone.json.data.total -eq 0 -and
      $missing.exit -eq 1 -and $missing.json.error.code -eq 'NOT_FOUND' -and
      $missingDelete.exit -eq 1 -and $missingDelete.json.error.code -eq 'NOT_FOUND' -and
      @($vm.snapshots).Count -eq 0
  }

  Check 'shutdown reports the stopped PVE state' {
    $r = Invoke-Vmbridge @('vm', 'shutdown', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'off'
  }

  Check 'connect info omits the vncproxy ticket for a stopped VM' {
    $before = @((Get-FakeState).requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -like '*/vncproxy'
    }).Count
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $after = @((Get-FakeState).requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -like '*/vncproxy'
    }).Count
    $d = $r.json.data
    $r.exit -eq 0 -and $d.kind -eq 'novnc' -and $d.running -eq $false -and
      $null -eq $d.one_time_credential -and $null -eq $d.vncticket -and
      $null -eq $d.port -and $null -eq $d.password -and
      $null -eq $d.websocket_url -and $after -eq $before -and
      $d.note -match 'No vncproxy ticket'
  }

  Check 'vm delete calls the PVE DELETE endpoint and removes the record' {
    $r = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $state = Get-FakeState
    $r.exit -eq 0 -and $r.json.data.deleted -eq $true -and
      @($state.deleted | Where-Object { $_ -eq '100' }).Count -eq 1
  }

  Check 'PVE linked clone from a template applies name, CPU and memory' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-cloned', '--disposition',
      'sandbox', '--expire-at', '+1h', '--cpu', '3', '--mem', '768', '--disk', '8',
      '--extra', 'template=9000')
    if ($r.exit -ne 0) { throw "PVE template clone failed: $($r.raw)" }
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.name -eq 'pve-cloned' } | Select-Object -First 1
    $cloneCall = @($state.requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -eq '/nodes/pve1/qemu/9000/clone'
    })
    $configCall = @($state.requests | Where-Object {
      $_.method -eq 'PUT' -and $_.path -eq "/nodes/pve1/qemu/$($vm.vmid)/config"
    })
    $ok = $r.exit -eq 0 -and $null -ne $vm -and $vm.vmid -ne '9000' -and
      $vm.name -eq 'pve-cloned' -and $vm.memory -eq 768 -and $vm.cores -eq 3 -and
      $vm.scsi0 -eq 'local-lvm:base-9000-disk-0' -and $vm.status -eq 'stopped' -and
      $null -eq $vm.template -and $cloneCall.Count -eq 1 -and
      $cloneCall[0].body -match '(^|&)full=0(&|$)' -and $configCall.Count -eq 1
    if (-not $ok) {
      throw "clone assertions failed: name=$($vm.name) memory=$($vm.memory) cores=$($vm.cores) vmid=$($vm.vmid) scsi0=$($vm.scsi0) status=$($vm.status) template=$($vm.template) cloneCalls=$($cloneCall.Count) cloneBody=$($cloneCall[0].body) configCalls=$($configCall.Count)"
    }
    $delete = Invoke-Vmbridge @('vm', 'delete', '--id', $r.json.data.id)
    $after = Get-FakeState
    if (-not ($delete.exit -eq 0 -and
      @($after.deleted | Where-Object { $_ -eq $vm.vmid }).Count -eq 1)) {
      throw "cloned VM delete failed: vmid=$($vm.vmid) deleted=$($after.deleted -join ',') response=$($delete.raw)"
    }
    return $true
  }

  Check 'PVE import_from passes the pre-available image to scsi0' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-imported', '--disposition',
      'sandbox', '--expire-at', '+1h', '--extra', 'storage=local-lvm', '--extra',
      'import_from=local:import/base.qcow2')
    if ($r.exit -ne 0) { throw "PVE import_from create failed: $($r.raw)" }
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.name -eq 'pve-imported' } | Select-Object -First 1
    $createCall = @($state.requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -eq '/nodes/pve1/qemu'
    }) | Select-Object -Last 1
    $ok = $r.exit -eq 0 -and $null -ne $vm -and
      $vm.scsi0 -eq 'local-lvm:0,import-from=local:import/base.qcow2' -and
      $createCall.body -match 'scsi0=local-lvm%3A0%2Cimport-from%3Dlocal%3Aimport%2Fbase.qcow2' -and
      $vm.status -eq 'stopped'
    $delete = Invoke-Vmbridge @('vm', 'delete', '--id', $r.json.data.id)
    return $ok -and $delete.exit -eq 0
  }

  Check 'PVE rejects malformed template/import_from options before calling PVE' {
    $before = @((Get-FakeState).requests).Count
    $badTemplate = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-bad', '--disposition',
      'sandbox', '--expire-at', '+1h', '--extra', 'template=abc')
    $badImport = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-bad', '--disposition',
      'sandbox', '--expire-at', '+1h', '--extra', 'import_from=local:import/a,b')
    $both = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-bad', '--disposition',
      'sandbox', '--expire-at', '+1h', '--extra', 'template=9000', '--extra',
      'import_from=local:import/base.qcow2')
    $after = @((Get-FakeState).requests).Count
    $badTemplate.exit -eq 1 -and $badTemplate.json.error.code -eq 'INVALID_ARGUMENT' -and
      $badImport.exit -eq 1 -and $badImport.json.error.code -eq 'INVALID_ARGUMENT' -and
      $both.exit -eq 1 -and $both.json.error.code -eq 'INVALID_ARGUMENT' -and
      $after -eq $before
  }

  Check 'local preset images upload to PVE import storage, import into scsi0, and clean up' {
    $image = Join-Path $script:Root 'pve-preset.qcow2'
    $bytes = [byte[]](81, 70, 73, 251, 0, 1, 2, 3, 65, 66, 10, 13, 255, 128, 0, 99)
    [System.IO.File]::WriteAllBytes($image, $bytes)
    $register = Invoke-Vmbridge @('preset', 'register', '--id', 'tools:pve-base',
      '--title', 'PVE base', '--summary', 'local qcow2 image', '--detail',
      'upload via import content', '--file', $image, '--format', 'qcow2',
      '--compat', 'pve')
    if ($register.exit -ne 0) { throw "PVE preset register failed: $($register.raw)" }
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-preset', '--disposition',
      'sandbox', '--expire-at', '+1h', '--preset', 'tools:pve-base')
    if ($create.exit -ne 0) { throw "PVE preset create failed: $($create.raw)" }
    $state = Get-FakeState
    $vm = $state.vms | Where-Object { $_.name -eq 'pve-preset' } | Select-Object -First 1
    $uploadCall = @($state.requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -eq '/nodes/pve1/storage/local/upload'
    }) | Select-Object -Last 1
    $createCall = @($state.requests | Where-Object {
      $_.method -eq 'POST' -and $_.path -eq '/nodes/pve1/qemu'
    }) | Select-Object -Last 1
    $sha = [Security.Cryptography.SHA256]::Create()
    $expectedSha = ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace('-', '').ToLowerInvariant()
    $sha.Dispose()
    $uploaded = @($state.importHistory | Select-Object -Last 1)
    $ok = $null -ne $vm -and $null -ne $uploadCall -and $null -ne $createCall -and
      $vm.scsi0 -match '^local-lvm:0,import-from=local:import/vmbridge-[0-9a-zA-Z]+\.qcow2$' -and
      $createCall.body -match 'import-from' -and
      $uploaded.Count -eq 1 -and $uploaded[0].size -eq $bytes.Length -and
      $uploaded[0].sha256 -eq $expectedSha -and @($state.imports).Count -eq 0
    $delete = Invoke-Vmbridge @('vm', 'delete', '--id', $create.json.data.id)
    if (-not $ok) {
      throw "preset import assertions failed: scsi0=$($vm.scsi0) upload=$($uploadCall.body) uploads=$(@($state.importHistory).Count) history=$($uploaded | ConvertTo-Json -Compress) remaining=$(@($state.imports).Count) delete=$($delete.exit)"
    }
    return $delete.exit -eq 0
  }
} finally {
  try {
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user', '--limit', '100')
    foreach ($vm in @($list.json.data.vms)) {
      if ($null -ne $vm.id) {
        [void](Invoke-Vmbridge @('vm', 'delete', '--id', $vm.id))
      }
    }
  } catch { }
  if ($null -ne $script:Node) {
    try { Stop-Process -Id $script:Node.Id -Force -ErrorAction SilentlyContinue } catch { }
  }
  Start-Sleep -Milliseconds 100
  Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "PVE FAKE SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}

Write-Host ''
Write-Host 'PVE FAKE SMOKE PASSED: all API + WebSocket VNC checks succeeded'
exit 0
