# SPDX-License-Identifier: LicenseRef-OIHS-1.2
# Copyright (C) 2026 HiBer2007
#
# Host-side integration test for the M8 guest agent: starts vmbr-agent on an
# ephemeral loopback port, points a mock VM at it, and verifies that screen
# capture / input / guest info / exec / upload / download go through the agent.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [Parameter(Mandatory = $true)][string]$AgentExe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-agent-host-" + [guid]::NewGuid().ToString('N').Substring(0, 10))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = (Resolve-Path -LiteralPath $Exe).Path
$script:AgentExe = (Resolve-Path -LiteralPath $AgentExe).Path
$script:Token = 'host-' + [guid]::NewGuid().ToString('N') + [guid]::NewGuid().ToString('N')
$script:Agent = $null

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

function Start-TestAgent {
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $script:AgentExe
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.CreateNoWindow = $true
  $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
  $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
  $psi.Arguments = '--bind 127.0.0.1 --port 0 --base-dir "' + (Join-Path $script:Root 'files') + '" --token "' + $script:Token + '"'
  foreach ($name in @('VMBRIDGE_AGENT_TOKEN', 'VMBRIDGE_AGENT_PORT', 'VMBRIDGE_AGENT_BIND', 'VMBRIDGE_AGENT_BASE_DIR')) {
    if ($psi.EnvironmentVariables.ContainsKey($name)) { $psi.EnvironmentVariables.Remove($name) }
  }
  $process = [System.Diagnostics.Process]::Start($psi)
  $script:Agent = $process
  $lineTask = $process.StandardOutput.ReadLineAsync()
  if (-not $lineTask.Wait(10000)) {
    try { $process.Kill() } catch {}
    throw 'agent did not print a startup line within 10 seconds'
  }
  $line = $lineTask.Result
  if ($null -eq $line -or $line -notmatch ':(\d+)\s*$') {
    throw "agent failed to start (line='$line')"
  }
  return [int]$Matches[1]
}

try {
  $agentPort = Start-TestAgent
  $agentUrl = "http://127.0.0.1:$agentPort"

  Check 'setup stores the guest-agent token with DPAPI and setup succeeds' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'mock', '--guest-agent-token', $script:Token)
    $credText = Get-Content -LiteralPath (Join-Path $script:Root 'credentials.dat') -Raw
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'mock' -and
      $credText -notmatch [regex]::Escape($script:Token)
  }

  $vmId = $null
  Check 'a VM with --extra guest_agent advertises full agent capabilities' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'agent-host-smoke',
      '--disposition', 'persistent', '--extra', "guest_agent=$agentUrl")
    $script:vmId = $r.json.data.id
    $get = Invoke-Vmbridge @('vm', 'get', '--id', $script:vmId)
    $caps = $get.json.data.backend_capabilities
    $r.exit -eq 0 -and $caps.guest_agent -eq $true -and
      $caps.screenshot -eq 'full' -and $caps.input -eq 'full'
  }

  Check 'guest info reaches the configured agent' {
    $r = Invoke-Vmbridge @('guest', 'info', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.guest_agent -eq $true -and
      $r.json.data.info.ok -eq $true -and $r.json.data.info.protocol -eq 1
  }

  Check 'guest exec runs a command and captures stdout / exit code' {
    $r = Invoke-Vmbridge @('guest', 'exec', $script:vmId, '--command', 'cmd.exe',
      '--arg', '/c', '--arg', 'echo agent-host-ok')
    $bad = Invoke-Vmbridge @('guest', 'exec', $script:vmId, '--command', 'cmd.exe',
      '--arg', '/c', '--arg', 'exit 7')
    $r.exit -eq 0 -and $r.json.data.ok -eq $true -and $r.json.data.exit_code -eq 0 -and
      "$($r.json.data.stdout)" -match 'agent-host-ok' -and
      $bad.exit -eq 0 -and $bad.json.data.ok -eq $false -and
      $bad.json.data.exit_code -eq 7
  }

  Check 'guest upload and download are binary exact' {
    $source = Join-Path $script:Root 'upload-source.bin'
    $back = Join-Path $script:Root 'download-target.bin'
    $bytes = [byte[]](0, 1, 2, 3, 65, 66, 10, 13, 255, 128)
    [System.IO.File]::WriteAllBytes($source, $bytes)
    $upload = Invoke-Vmbridge @('guest', 'upload', $script:vmId, '--file', $source,
      '--to', 'nested/test.bin', '--overwrite')
    $download = Invoke-Vmbridge @('guest', 'download', $script:vmId, '--from',
      'nested/test.bin', '--out', $back)
    $sha = [Security.Cryptography.SHA256]::Create()
    $sourceHash = [BitConverter]::ToString($sha.ComputeHash([System.IO.File]::ReadAllBytes($source)))
    $backHash = [BitConverter]::ToString($sha.ComputeHash([System.IO.File]::ReadAllBytes($back)))
    $sha.Dispose()
    $download.exit -eq 0 -and [System.IO.File]::ReadAllBytes($back).Length -eq $bytes.Length -and
      $sourceHash -eq $backHash
  }

  Check 'screen capture prefers the configured guest agent' {
    $out = Join-Path $script:Root 'agent-host.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:vmId, '--out', $out)
    if ($r.exit -ne 0 -and $r.raw -match 'DESKTOP_UNAVAILABLE') {
      Write-Host 'SKIP  interactive desktop unavailable for the screenshot check'
      return $true
    }
    if ($r.exit -ne 0) { throw "capture failed: $($r.raw)" }
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -gt 0 -and $r.json.data.height -gt 0 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'an unsupported guest key is refused through the agent as BACKEND_UNSUPPORTED' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:vmId, '--key',
      'definitely-not-a-real-key')
    $r.exit -eq 1 -and $r.json.error.code -eq 'BACKEND_UNSUPPORTED'
  }

  Check 'guest delete removes the mock VM record' {
    $r = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $r.exit -eq 0 -and $r.json.data.deleted -eq $true
  }
} finally {
  if ($null -ne $script:Agent) {
    try { if (-not $script:Agent.HasExited) { $script:Agent.Kill(); [void]$script:Agent.WaitForExit(5000) } } catch { }
    try { $script:Agent.Dispose() } catch { }
  }
  try { Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue } catch { }
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "AGENT HOST SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host ''
Write-Host 'AGENT HOST SMOKE PASSED'
exit 0
