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
      '--token', $script:Token, '--node', 'pve1', '--insecure')
    $credText = Get-Content -LiteralPath (Join-Path $script:Root 'credentials.dat') -Raw
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'pve' -and
      $r.json.data.backend.available -eq $true -and
      $r.json.data.sandbox_only -eq $false -and
      $credText -notmatch [regex]::Escape($script:Token)
  }

  Check 'backend test passes and advertises VNC capabilities without local presets' {
    $r = Invoke-Vmbridge @('backend', 'test', '--backend', 'pve')
    $caps = $r.json.data.capabilities
    $r.exit -eq 0 -and $r.json.data.passed -eq $true -and
      $caps.screenshot -eq 'full' -and $caps.input -eq 'full' -and
      $caps.sandbox_disks -eq $false -and $caps.remote_connect -eq $true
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

  Check 'vm start reaches the PVE running state' {
    $r = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'connect info returns a noVNC URL for the PVE node' {
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.kind -eq 'novnc' -and
      $r.json.data.url -match 'vmid=100' -and $r.json.data.url -match 'node=pve1' -and
      $r.json.data.running -eq $true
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

  Check 'shutdown reports the stopped PVE state' {
    $r = Invoke-Vmbridge @('vm', 'shutdown', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'off'
  }

  Check 'vm delete calls the PVE DELETE endpoint and removes the record' {
    $r = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $state = Get-FakeState
    $r.exit -eq 0 -and $r.json.data.deleted -eq $true -and
      @($state.deleted | Where-Object { $_ -eq '100' }).Count -eq 1
  }

  Check 'local preset disks are refused for PVE instead of pretending to clone' {
    $image = Join-Path $script:Root 'dummy.img'
    Set-Content -LiteralPath $image -Value 'not a real disk' -Encoding ascii
    $register = Invoke-Vmbridge @('preset', 'register', '--id', 'tools:pve-base',
      '--title', 'PVE base', '--summary', 'local image', '--detail', 'should not clone',
      '--file', $image, '--format', 'vmdk', '--compat', 'pve')
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'pve-preset', '--disposition',
      'sandbox', '--expire-at', '+1h', '--preset', 'tools:pve-base')
    $register.exit -eq 0 -and $create.exit -eq 1 -and
      $create.json.error.code -eq 'BACKEND_UNSUPPORTED'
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
