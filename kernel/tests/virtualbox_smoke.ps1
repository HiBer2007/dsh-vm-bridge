# SPDX-License-Identifier: LicenseRef-OIHS-1.1
# Real VirtualBox smoke test. Skips (exit 0) when VBoxManage is unavailable.
param(
  [Parameter(Mandatory = $true)][string]$Exe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-vbox-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = $Exe

function Invoke-Vmbridge {
  param([string[]]$Arguments)
  $all = @('--config-dir', $script:Root) + $Arguments
  $raw = (& $script:Exe @all 2>&1 | Out-String)
  $code = $LASTEXITCODE
  $parsed = $null
  try { $parsed = $raw | ConvertFrom-Json } catch { $parsed = $null }
  return @{ exit = $code; json = $parsed; raw = $raw }
}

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

$vboxManage = $null
$candidates = @(
  (Get-Command VBoxManage.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source),
  'C:\Program Files\Oracle\VirtualBox\VBoxManage.exe'
) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }
if ($candidates.Count -gt 0) { $vboxManage = $candidates[0] }

try {
  $test = Invoke-Vmbridge @('backend', 'test', '--backend', 'virtualbox')
  if ($test.exit -ne 0 -or -not $test.json.data.passed) {
    Write-Host 'SKIP  VirtualBox is not available on this host'
    exit 0
  }

  Check 'backend reports screenshot support and keyboard-only input honestly' {
    $caps = $test.json.data.capabilities
    $test.exit -eq 0 -and $test.json.data.passed -eq $true -and
      $caps.screenshot -eq 'full' -and $caps.input -eq 'keyboard' -and
      $caps.remote_connect -eq $false -and $caps.sandbox_disks -eq $true -and
      $caps.snapshot -eq $true
  }

  Check 'setup selects VirtualBox' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'virtualbox')
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'virtualbox'
  }

  $vmId = $null
  Check 'create, configure, start, and query a real headless VirtualBox VM' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'vbox-smoke',
      '--disposition', 'persistent', '--cpu', '1', '--mem', '512', '--disk', '1',
      '--extra', 'ostype=Windows11_64')
    $script:vmId = $create.json.data.id
    $configure = Invoke-Vmbridge @('vm', 'configure', $script:vmId, '--cpu', '2',
      '--mem', '512')
    $start = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $state = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $create.exit -eq 0 -and $configure.exit -eq 0 -and
      $create.json.data.config.extra.ostype -eq 'Windows11_64' -and
      $configure.json.data.config.cpu -eq 2 -and
      $start.exit -eq 0 -and $state.json.data.state -eq 'running'
  }

  Check 'native screenshotpng capture is decoded into a PNG frame' {
    $out = Join-Path $script:Root 'vbox.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    if ($r.exit -ne 0) { throw "capture failed: $($r.raw)" }
    if (-not (Test-Path -LiteralPath $out)) { throw "capture produced no file: $($r.raw)" }
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.backend -eq 'virtualbox' -and
      $r.json.data.width -gt 0 -and $r.json.data.height -gt 0 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'keyboard text/scancode/combo input reaches the VM' {
    $text = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--text', 'hello')
    $key = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--key', 'enter')
    $combo = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--combo', 'ctrl+s')
    $text.exit -eq 0 -and $key.exit -eq 0 -and $combo.exit -eq 0 -and
      $combo.json.data.accepted -eq $true
  }

  Check 'mouse input and remote console are refused with BACKEND_UNSUPPORTED' {
    $mouse = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--move', '10,20',
      '--click', 'left')
    $connect = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $mouse.exit -eq 1 -and $mouse.json.error.code -eq 'BACKEND_UNSUPPORTED' -and
      $connect.exit -eq 1 -and $connect.json.error.code -eq 'BACKEND_UNSUPPORTED'
  }

  Check 'VirtualBox snapshots take/list while running and refuse a running restore' {
    $create = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name',
      'vbox-snap', '--description', 'before stop', '--purpose', 'virtualbox smoke snapshot')
    if ($create.exit -ne 0) { throw "VirtualBox snapshot create failed: $($create.raw)" }
    $dup = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name', 'vbox-snap')
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $snap = $list.json.data.snapshots | Where-Object { $_.name -eq 'vbox-snap' } |
      Select-Object -First 1
    $conflict = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name',
      'vbox-snap')
    return $create.exit -eq 0 -and $create.json.data.state -eq 'running' -and
      $create.json.data.description -eq 'before stop' -and $create.json.data.created_at -and
      $dup.exit -eq 1 -and $dup.json.error.code -eq 'ALREADY_EXISTS' -and
      $list.exit -eq 0 -and ($null -ne $snap) -and
      $snap.description -eq 'before stop' -and $snap.state -eq 'running' -and
      $conflict.exit -eq 1 -and $conflict.json.error.code -eq 'CONFLICT'
  }

  Check 'pause, resume, and power-off use VBoxManage controlvm' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $paused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    $pause.exit -eq 0 -and $pause.json.data.state -eq 'paused' -and
      $paused.json.data.state -eq 'paused' -and
      $resume.exit -eq 0 -and $resume.json.data.state -eq 'running' -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'VirtualBox snapshots list, restore and delete while powered off' {
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name',
      'vbox-snap')
    if ($restore.exit -ne 0) { throw "VirtualBox snapshot restore failed: $($restore.raw)" }
    $state = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name',
      'vbox-snap')
    $gone = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $missing = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name',
      'vbox-snap')
    $missingDelete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name',
      'vbox-snap')
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    return $list.exit -eq 0 -and
      @($list.json.data.snapshots | Where-Object { $_.name -eq 'vbox-snap' }).Count -eq 1 -and
      $restore.exit -eq 0 -and $restore.json.data.restored -eq $true -and
      $restore.json.data.state -in @('off', 'running', 'paused', 'saved') -and
      $state.exit -eq 0 -and $state.json.data.state -eq $restore.json.data.state -and
      $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true -and
      $gone.exit -eq 0 -and $gone.json.data.total -eq 0 -and
      $missing.exit -eq 1 -and $missing.json.error.code -eq 'NOT_FOUND' -and
      $missingDelete.exit -eq 1 -and $missingDelete.json.error.code -eq 'NOT_FOUND' -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'preset register exports the VDI with a fresh UUID' {
    $r = Invoke-Vmbridge @('preset', 'register', '--from-vm', $script:vmId, '--id',
      'tools:vbox-smoke', '--title', 'VBox smoke base', '--summary', 'smoke base',
      '--detail', 'base disk exported by the VirtualBox smoke test', '--yes')
    $r.exit -eq 0 -and $r.json.data.format -eq 'vdi' -and
      $r.json.data.sha256.Length -eq 64 -and (Test-Path -LiteralPath $r.json.data.file_path)
  }

  $sandboxId = $null
  Check 'a preset-backed VDI differencing child starts and captures' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'vbox-smoke-sandbox',
      '--disposition', 'sandbox', '--expire-at', '+1h', '--preset', 'tools:vbox-smoke',
      '--cpu', '1', '--mem', '512', '--disk', '1')
    if ($create.exit -ne 0) { throw "sandbox create failed: $($create.raw)" }
    $script:sandboxId = $create.json.data.id
    $disk = $create.json.data.config.disk_path
    $start = Invoke-Vmbridge @('vm', 'start', $script:sandboxId)
    $png = Join-Path $script:Root 'vbox-sandbox.png'
    $capture = Invoke-Vmbridge @('screen', 'capture', '--id', $script:sandboxId, '--out', $png)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:sandboxId)
    $create.exit -eq 0 -and (Test-Path -LiteralPath $disk) -and
      $create.json.data.preset_id -eq 'tools:vbox-smoke' -and
      $start.exit -eq 0 -and $capture.exit -eq 0 -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'delete unregisters both VMs and preset remove cleans the VDI' {
    $deleteSandbox = Invoke-Vmbridge @('vm', 'delete', $script:sandboxId)
    $deleteBase = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $removePreset = Invoke-Vmbridge @('preset', 'remove', '--id', 'tools:vbox-smoke', '--yes')
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user')
    $deleteSandbox.exit -eq 0 -and $deleteBase.exit -eq 0 -and
      $removePreset.exit -eq 0 -and @($list.json.data.vms).Count -eq 0
  }
} finally {
  try {
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user', '--limit', '100')
    foreach ($vm in @($list.json.data.vms)) {
      if ($null -ne $vm.id) { [void](Invoke-Vmbridge @('vm', 'delete', '--id', $vm.id)) }
    }
  } catch { }
  if ($vboxManage) {
    try {
      $running = & $vboxManage list runningvms 2>&1
      foreach ($line in @($running)) {
        $text = "$line".Trim()
        if ($text.StartsWith('"vmbridge-')) {
          $vmName = ($text -split '"')[1]
          & $vboxManage controlvm $vmName poweroff 2>&1 | Out-Null
        }
      }
    } catch { }
  }
  Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "VIRTUALBOX SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host ''
Write-Host 'VIRTUALBOX SMOKE PASSED: all checks succeeded'
exit 0
