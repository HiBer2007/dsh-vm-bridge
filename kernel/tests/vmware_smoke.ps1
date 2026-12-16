# SPDX-License-Identifier: LicenseRef-OIHS-1.1
# Real VMware Workstation smoke test. Skips (exit 0) when vmrun is unavailable.
param(
  [Parameter(Mandatory = $true)][string]$Exe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-vmware-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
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

$vmrun = $null
$candidates = @(
  (Get-Command vmrun.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source),
  'C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe',
  'C:\Program Files\VMware\VMware Workstation\vmrun.exe'
) | Where-Object { $_ -and (Test-Path -LiteralPath $_) }
if ($candidates.Count -gt 0) { $vmrun = $candidates[0] }

try {
  $test = Invoke-Vmbridge @('backend', 'test', '--backend', 'vmware')
  if ($test.exit -ne 0 -or -not $test.json.data.passed) {
    Write-Host 'SKIP  VMware Workstation is not available on this host'
    exit 0
  }

  Check 'setup selects VMware' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'vmware')
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'vmware'
  }

  $vmId = $null
  Check 'create, configure, and start a VMware VM headlessly' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'vmware-smoke',
      '--disposition', 'persistent', '--cpu', '1', '--mem', '512', '--disk', '1',
      '--extra', 'guest_os=windows11-64', '--purpose', 'vmware smoke create')
    $script:vmId = $create.json.data.id
    $configure = Invoke-Vmbridge @('vm', 'configure', $script:vmId, '--cpu', '2',
      '--mem', '768')
    $start = Invoke-Vmbridge @('vm', 'start', $script:vmId, '--purpose', 'vmware smoke start')
    $create.exit -eq 0 -and $configure.exit -eq 0 -and
      $create.json.data.config.extra.guest_os -eq 'windows11-64' -and
      $configure.json.data.config.cpu -eq 2 -and
      $configure.json.data.config.mem_mb -eq 768 -and
      $start.exit -eq 0 -and $start.json.data.state -eq 'running'
  }

  Check 'connect info points at loopback VNC' {
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.kind -eq 'vnc' -and
      $r.json.data.address -match '^127\.0\.0\.1:\d+$' -and $r.json.data.running -eq $true
  }

  Check 'VNC screen capture produces a PNG' {
    $out = Join-Path $script:Root 'vmware.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -gt 0 -and $r.json.data.height -gt 0 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'VNC input reaches the VMware VM' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--move', '10,20',
      '--click', 'left', '--text', 'hi')
    $r.exit -eq 0 -and $r.json.data.accepted -eq $true
  }

  Check 'VMware snapshots create and list through vmrun' {
    $create = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name',
      'vmware-snap', '--description', 'before power cycle', '--purpose',
      'vmware smoke snapshot')
    if ($create.exit -ne 0) { throw "VMware snapshot create failed: $($create.raw)" }
    $dup = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:vmId, '--name', 'vmware-snap')
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $snap = $list.json.data.snapshots | Where-Object { $_.name -eq 'vmware-snap' } |
      Select-Object -First 1
    return $create.exit -eq 0 -and $create.json.data.name -eq 'vmware-snap' -and
      $create.json.data.description -eq 'before power cycle' -and
      $create.json.data.state -eq 'running' -and $create.json.data.created_at -and
      $dup.exit -eq 1 -and $dup.json.error.code -eq 'ALREADY_EXISTS' -and
      $list.exit -eq 0 -and ($null -ne $snap) -and
      $snap.description -eq 'before power cycle' -and $snap.state -eq 'running'
  }

  Check 'pause/resume and power-off use vmrun' {
    $pause = Invoke-Vmbridge @('vm', 'pause', $script:vmId)
    $paused = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $resume = Invoke-Vmbridge @('vm', 'resume', $script:vmId)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    $pause.exit -eq 0 -and $pause.json.data.state -eq 'paused' -and
      $paused.json.data.state -eq 'paused' -and
      $resume.exit -eq 0 -and $resume.json.data.state -eq 'running' -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'VMware snapshots list, revert and delete through vmrun' {
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name',
      'vmware-snap')
    if ($restore.exit -ne 0) { throw "VMware snapshot restore failed: $($restore.raw)" }
    $state = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name',
      'vmware-snap')
    $gone = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:vmId)
    $missing = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:vmId, '--name',
      'vmware-snap')
    $missingDelete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:vmId, '--name',
      'vmware-snap')
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:vmId)
    return $list.exit -eq 0 -and
      @($list.json.data.snapshots | Where-Object { $_.name -eq 'vmware-snap' }).Count -eq 1 -and
      $restore.exit -eq 0 -and $restore.json.data.restored -eq $true -and
      $restore.json.data.state -in @('off', 'running', 'paused', 'saved') -and
      $state.exit -eq 0 -and $state.json.data.state -eq $restore.json.data.state -and
      $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true -and
      $gone.exit -eq 0 -and $gone.json.data.total -eq 0 -and
      $missing.exit -eq 1 -and $missing.json.error.code -eq 'NOT_FOUND' -and
      $missingDelete.exit -eq 1 -and $missingDelete.json.error.code -eq 'NOT_FOUND' -and
      $stop.exit -eq 0
  }

  Check 'preset register exports the VMware disk as vmdk' {
    $r = Invoke-Vmbridge @('preset', 'register', '--from-vm', $script:vmId, '--id',
      'tools:vmware-smoke', '--title', 'VMware smoke base', '--summary', 'smoke base',
      '--detail', 'base disk exported by the VMware smoke test', '--yes')
    $r.exit -eq 0 -and $r.json.data.format -eq 'vmdk' -and
      $r.json.data.sha256.Length -eq 64 -and
      (Test-Path -LiteralPath $r.json.data.file_path)
  }

  $sandboxId = $null
  Check 'a preset-backed VMware VM starts from an independent child disk' {
    $create = Invoke-Vmbridge @('vm', 'create', '--name', 'vmware-smoke-sandbox',
      '--disposition', 'sandbox', '--expire-at', '+1h', '--preset', 'tools:vmware-smoke',
      '--cpu', '1', '--mem', '512', '--disk', '1')
    $script:sandboxId = $create.json.data.id
    $disk = $create.json.data.config.disk_path
    $start = Invoke-Vmbridge @('vm', 'start', $script:sandboxId)
    $png = Join-Path $script:Root 'vmware-sandbox.png'
    $capture = Invoke-Vmbridge @('screen', 'capture', '--id', $script:sandboxId, '--out', $png)
    $stop = Invoke-Vmbridge @('vm', 'stop', $script:sandboxId)
    $create.exit -eq 0 -and (Test-Path -LiteralPath $disk) -and
      $create.json.data.preset_id -eq 'tools:vmware-smoke' -and
      $start.exit -eq 0 -and $capture.exit -eq 0 -and
      $stop.exit -eq 0 -and $stop.json.data.state -eq 'off'
  }

  Check 'delete cleans up VM files and both records' {
    $deleteSandbox = Invoke-Vmbridge @('vm', 'delete', $script:sandboxId)
    $deleteBase = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user')
    $removePreset = Invoke-Vmbridge @('preset', 'remove', '--id', 'tools:vmware-smoke', '--yes')
    $deleteSandbox.exit -eq 0 -and $deleteBase.exit -eq 0 -and
      @($list.json.data.vms).Count -eq 0 -and $removePreset.exit -eq 0
  }
} finally {
  try {
    $list = Invoke-Vmbridge @('vm', 'list', '--owner', 'all', '--as-user', '--limit', '100')
    foreach ($vm in @($list.json.data.vms)) {
      if ($null -ne $vm.id) { [void](Invoke-Vmbridge @('vm', 'delete', '--id', $vm.id)) }
    }
  } catch { }
  if ($vmrun) {
    try {
      $running = & $vmrun -T ws list 2>&1
      foreach ($line in @($running)) {
        $text = "$line".Trim()
        if ($text.StartsWith($script:Root, [System.StringComparison]::OrdinalIgnoreCase)) {
          & $vmrun -T ws stop $text hard 2>&1 | Out-Null
        }
      }
    } catch { }
  }
  Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "VMWARE SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host ''
Write-Host 'VMWARE SMOKE PASSED: all checks succeeded'
exit 0
