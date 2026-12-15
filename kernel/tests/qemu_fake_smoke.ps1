# SPDX-License-Identifier: LGPL-3.0-only
# End-to-end test for the QEMU backend using the fake qemu-img /
# qemu-system-x86_64 test doubles built alongside the kernel.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$FakeDir
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-qemu-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = $Exe
$script:FakeDir = $FakeDir
$script:OldQemuDir = $env:VMBRIDGE_QEMU_DIR
$env:VMBRIDGE_QEMU_DIR = $FakeDir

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

try {
  Check 'setup selects QEMU and backend test passes with the fake toolchain' {
    $setup = Invoke-Vmbridge @('setup', '--backend', 'qemu')
    $test = Invoke-Vmbridge @('backend', 'test', '--backend', 'qemu')
    $setup.exit -eq 0 -and $setup.json.data.active_backend -eq 'qemu' -and
      $test.exit -eq 0 -and $test.json.data.passed -eq $true -and
      $test.json.data.available -eq $true -and
      $test.json.data.version -ne $null
  }

  $vmId = $null
  Check 'vm create provisions a qcow2 disk through qemu-img' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'qemu-fake', '--disposition',
      'persistent', '--cpu', '2', '--mem', '512', '--disk', '1')
    $script:vmId = $r.json.data.id
    $r.exit -eq 0 -and $r.json.data.state -eq 'off' -and
      $r.json.data.config.cpu -eq 2 -and $r.json.data.config.mem_mb -eq 512
  }

  Check 'vm start launches qemu-system and reports running' {
    $r = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'connect info reports the loopback VNC address' {
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.kind -eq 'vnc' -and
      $r.json.data.address -match '^127\.0\.0\.1:\d+$' -and $r.json.data.running -eq $true
  }

  Check 'screen capture reads a real RFB frame and writes a PNG' {
    $out = Join-Path $script:Root 'qemu-capture.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -eq 320 -and $r.json.data.height -eq 240 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'input send reaches the VNC server through RFB' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--move', '10,20',
      '--click', 'left', '--text', 'hi', '--combo', 'ctrl+s')
    $r.exit -eq 0 -and $r.json.data.accepted -eq $true -and $r.json.data.count -eq 4
  }

  Check 'QMP pause and resume change the reported state' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $statePaused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $stateRunning = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $pause.exit -eq 0 -and $pause.json.data.state -eq 'paused' -and
      $statePaused.json.data.state -eq 'paused' -and
      $resume.exit -eq 0 -and $resume.json.data.state -eq 'running' -and
      $stateRunning.json.data.state -eq 'running'
  }

  Check 'QMP shutdown is accepted without tearing down the fake process' {
    $r = Invoke-Vmbridge @('vm', 'shutdown', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'vm stop terminates the process and reports off' {
    $r = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'off'
  }

  Check 'sealing a VM exports qcow2 through qemu-img and registers a preset' {
    $r = Invoke-Vmbridge @('preset', 'register', '--from-vm', $script:vmId, '--id',
      'tools:qemu-base', '--title', 'QEMU base', '--summary', 'fake qemu base',
      '--detail', 'exported through qemu-img convert', '--yes')
    $script:presetId = 'tools:qemu-base'
    $r.exit -eq 0 -and $r.json.data.format -eq 'qcow2' -and
      $r.json.data.sha256.Length -eq 64 -and
      (Test-Path -LiteralPath $r.json.data.file_path)
  }

  $sandboxId = $null
  Check 'a sandbox created from a preset gets its own qcow2 backing file' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'qemu-sandbox', '--disposition',
      'sandbox', '--expire-at', '+1h', '--preset', $script:presetId)
    $script:sandboxId = $r.json.data.id
    $disk = $r.json.data.config.disk_path
    $script:sandboxDisk = $disk
    $content = Get-Content -LiteralPath $disk -Raw
    $r.exit -eq 0 -and $r.json.data.preset_id -eq $script:presetId -and $disk -and
      (Test-Path -LiteralPath $disk) -and $content.Contains('FAKE-QCOW2') -and
      $content.Contains('parent=') -and $r.json.data.expired -eq $false
  }

  Check 'the preset-backed sandbox can start, capture a frame and stop' {
    $start = Invoke-Vmbridge @('vm', 'start', $script:sandboxId)
    $png = Join-Path $script:Root 'sandbox.png'
    $capture = Invoke-Vmbridge @('screen', 'capture', '--id', $script:sandboxId, '--out', $png)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:sandboxId)
    $start.exit -eq 0 -and $capture.exit -eq 0 -and $capture.json.data.width -eq 320 -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'vm delete removes the runtime record and the preset child disk' {
    $r = Invoke-Vmbridge @('vm', 'delete', $script:sandboxId)
    $after = Invoke-Vmbridge @('vm', 'get', $script:sandboxId, '--no-wipe')
    $r.exit -eq 0 -and $r.json.data.deleted -eq $true -and
      -not (Test-Path -LiteralPath $script:sandboxDisk) -and
      $after.json.error.code -eq 'NOT_FOUND'
  }

  Check 'the unreferenced preset can be removed after its VM is gone' {
    $r = Invoke-Vmbridge @('preset', 'remove', '--id', $script:presetId, '--yes')
    $r.exit -eq 0 -and $r.json.data.removed -eq $true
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
  try {
    $fakeExe = Join-Path $FakeDir 'qemu-system-x86_64.exe'
    Get-Process -Name 'qemu-system-x86_64' -ErrorAction SilentlyContinue |
      Where-Object { $_.Path -eq $fakeExe } |
      Stop-Process -Force -ErrorAction SilentlyContinue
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
  Write-Host "QEMU FAKE SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}

Write-Host ''
Write-Host 'QEMU FAKE SMOKE PASSED: all backend checks succeeded'
exit 0
