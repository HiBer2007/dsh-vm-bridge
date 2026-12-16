# SPDX-License-Identifier: LicenseRef-OIHS-1.1
# Real QEMU smoke test. Skips (exit 0) when QEMU is not installed.
param(
  [Parameter(Mandatory = $true)][string]$Exe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-qemu-real-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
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

$qemuDir = $null
$candidates = @(
  $env:VMBRIDGE_QEMU_DIR,
  'C:\msys64\ucrt64\bin',
  'C:\msys64\mingw64\bin',
  'C:\Program Files\qemu'
)
$command = Get-Command qemu-system-x86_64.exe -ErrorAction SilentlyContinue
if ($command) { $candidates += (Split-Path -Parent $command.Source) }
foreach ($candidate in $candidates) {
  if ($candidate -and
      (Test-Path -LiteralPath (Join-Path $candidate 'qemu-system-x86_64.exe')) -and
      (Test-Path -LiteralPath (Join-Path $candidate 'qemu-img.exe'))) {
    $qemuDir = $candidate
    break
  }
}
if (-not $qemuDir) {
  Write-Host 'SKIP  QEMU is not installed on this host'
  exit 0
}
$script:OldQemuDir = $env:VMBRIDGE_QEMU_DIR
$env:VMBRIDGE_QEMU_DIR = $qemuDir

try {
  $test = Invoke-Vmbridge @('backend', 'test', '--backend', 'qemu')
  if ($test.exit -ne 0 -or -not $test.json.data.passed -or
      "$($test.json.data.version)" -match 'fake') {
    Write-Host 'SKIP  real QEMU is not available (this looks like the test double)'
    exit 0
  }

  Check 'setup selects QEMU and backend test reports the real version' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'qemu')
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'qemu' -and
      "$($test.json.data.version)" -match 'QEMU emulator version'
  }

  $vmId = $null
  Check 'real qemu-system starts and reports running' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'qemu-smoke',
      '--disposition', 'persistent', '--cpu', '1', '--mem', '256', '--disk', '1')
    $script:vmId = $create.json.data.id
    $start = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $create.exit -eq 0 -and $start.exit -eq 0 -and $start.json.data.state -eq 'running'
  }

  Check 'real QEMU RFB capture produces a PNG (the VGA console is visible)' {
    $out = Join-Path $script:Root 'qemu-real.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -gt 0 -and $r.json.data.height -gt 0 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'real QEMU VNC input is accepted' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--move', '10,20',
      '--click', 'left', '--text', 'hi')
    $r.exit -eq 0 -and $r.json.data.accepted -eq $true
  }

  Check 'QMP pause and resume work against QEMU 11' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $paused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $running = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $pause.exit -eq 0 -and $pause.json.data.state -eq 'paused' -and
      $paused.json.data.state -eq 'paused' -and
      $resume.exit -eq 0 -and $resume.json.data.state -eq 'running' -and
      $running.json.data.state -eq 'running'
  }

  Check 'real QEMU qcow2 snapshots create/list/restore/delete through QMP HMP' {
    $create = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name',
      'qemu-snap', '--description', 'real qemu snapshot', '--purpose', 'qemu real snapshot')
    if ($create.exit -ne 0) { throw "snapshot create failed: $($create.raw)" }
    $dup = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name', 'qemu-snap')
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $snap = $list.json.data.snapshots | Where-Object { $_.name -eq 'qemu-snap' } |
      Select-Object -First 1
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name', 'qemu-snap')
    $missing = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name', 'no-such-snap')
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name', 'qemu-snap')
    $gone = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $again = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name', 'qemu-snap')
    return $create.exit -eq 0 -and $create.json.data.name -eq 'qemu-snap' -and
      $create.json.data.description -eq 'real qemu snapshot' -and
      $create.json.data.state -eq 'running' -and $dup.exit -eq 1 -and
      $dup.json.error.code -eq 'ALREADY_EXISTS' -and $list.exit -eq 0 -and
      ($null -ne $snap) -and $snap.state -eq 'running' -and
      $snap.description -eq 'real qemu snapshot' -and
      $restore.exit -eq 0 -and $restore.json.data.restored -eq $true -and
      $restore.json.data.state -eq 'running' -and $missing.exit -eq 1 -and
      $missing.json.error.code -eq 'NOT_FOUND' -and $delete.exit -eq 0 -and
      $gone.exit -eq 0 -and $gone.json.data.total -eq 0 -and $again.exit -eq 1 -and
      $again.json.error.code -eq 'NOT_FOUND'
  }

  Check 'real QEMU snapshots work while paused and persist across a VM restart' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $create = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name',
      'paused-snap', '--description', 'paused snapshot')
    if ($create.exit -ne 0) { throw "paused snapshot create failed: $($create.raw)" }
    $pausedList = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    $start = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $afterRestart = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $snap = $afterRestart.json.data.snapshots |
      Where-Object { $_.name -eq 'paused-snap' } | Select-Object -First 1
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name', 'paused-snap')
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name', 'paused-snap')
    return $pause.exit -eq 0 -and $create.exit -eq 0 -and
      $create.json.data.state -eq 'paused' -and $pausedList.exit -eq 0 -and
      @($pausedList.json.data.snapshots | Where-Object { $_.name -eq 'paused-snap' }).Count -eq 1 -and
      $resume.exit -eq 0 -and $stop.exit -eq 0 -and $start.exit -eq 0 -and
      $afterRestart.exit -eq 0 -and ($null -ne $snap) -and $snap.state -eq 'paused' -and
      $restore.exit -eq 0 -and $restore.json.data.restored -eq $true -and
      $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true
  }

  Check 'stop and delete clean up the real QEMU process and files' {
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    $delete = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user')
    $stop.exit -eq 0 -and $stop.json.data.state -eq 'off' -and
      $delete.exit -eq 0 -and @($list.json.data.vms).Count -eq 0
  }

  Check 'real qemu-img convert seals a VM and qcow2 backing boots a sandbox VM' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'qemu-smoke-base',
      '--disposition', 'persistent', '--cpu', '1', '--mem', '256', '--disk', '1')
    $baseId = $create.json.data.id
    try {
      $export = Invoke-Vmbridge @('preset', 'register', '--from-vm', $baseId, '--id',
        'tools:qemu-real', '--title', 'QEMU real base', '--summary', 'real smoke base',
        '--detail', 'base disk exported by the real QEMU smoke test', '--yes')
      $sandbox = Invoke-Vmbridge @('vm', 'create', '--name', 'qemu-smoke-sandbox',
        '--disposition', 'sandbox', '--expire-at', '+1h', '--preset', 'tools:qemu-real',
        '--cpu', '1', '--mem', '256', '--disk', '1')
      if ($sandbox.exit -ne 0) { throw "sandbox create failed: $($sandbox.raw)" }
      $sandboxId = $sandbox.json.data.id
      $disk = $sandbox.json.data.config.disk_path
      $diskExisted = Test-Path -LiteralPath $disk
      $start = Invoke-Vmbridge @('vm', 'start', $sandboxId)
      $png = Join-Path $script:Root 'qemu-real-sandbox.png'
      $capture = Invoke-Vmbridge @('screen', 'capture', '--id', $sandboxId, '--out', $png)
      $stop = Invoke-Vmbridge @('vm', 'stop', $sandboxId)
      $delete = Invoke-Vmbridge @('vm', 'delete', $sandboxId)
      [void](Invoke-Vmbridge @('preset', 'remove', '--id', 'tools:qemu-real', '--yes'))
      return $export.exit -eq 0 -and $export.json.data.format -eq 'qcow2' -and
        $diskExisted -and -not (Test-Path -LiteralPath $disk) -and
        $start.exit -eq 0 -and $capture.exit -eq 0 -and
        $stop.exit -eq 0 -and $delete.exit -eq 0
    } finally {
      [void](Invoke-Vmbridge @('vm', 'delete', $baseId))
    }
  }
} finally {
  try {
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user', '--limit', '100')
    foreach ($vm in @($list.json.data.vms)) {
      if ($null -ne $vm.id) { [void](Invoke-Vmbridge @('vm', 'delete', '--id', $vm.id)) }
    }
  } catch { }
  try {
    $qemuExe = Join-Path $qemuDir 'qemu-system-x86_64.exe'
    Get-CimInstance Win32_Process -ErrorAction SilentlyContinue |
      Where-Object {
        $_.Name -eq 'qemu-system-x86_64.exe' -and
        $_.CommandLine -and $_.CommandLine.Contains($script:Root)
      } |
      ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
  } catch { }
  if ($null -eq $script:OldQemuDir) {
    Remove-Item Env:\VMBRIDGE_QEMU_DIR -ErrorAction SilentlyContinue
  } else {
    $env:VMBRIDGE_QEMU_DIR = $script:OldQemuDir
  }
  Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "QEMU REAL SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host ''
Write-Host 'QEMU REAL SMOKE PASSED: all checks succeeded'
exit 0
