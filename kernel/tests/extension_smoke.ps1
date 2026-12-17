# SPDX-License-Identifier: LicenseRef-OIHS-1.2
# Copyright (C) 2026 HiBer2007
#
# End-to-end smoke test for the backend extension ABI. The build stages
# vmbridge-backend-example.dll under `<exe dir>\backends`; the test verifies
# discovery, the operation manifest, a custom operation invocation and the
# ordinary VM lifecycle routed through the dynamically loaded backend.
param(
  [Parameter(Mandatory = $true)][string]$Exe,
  [string]$BadAbi = ''
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-ext-smoke-" + [guid]::NewGuid().ToString('N').Substring(0, 10))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = (Resolve-Path -LiteralPath $Exe).Path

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
  Check 'the shared-library backend is discovered and reports itself as an extension' {
    $r = Invoke-Vmbridge @('backend', 'list')
    $entry = @($r.json.data.backends | Where-Object { $_.id -eq 'example' }) | Select-Object -First 1
    $r.exit -eq 0 -and $null -ne $entry -and $entry.origin -eq 'extension' -and
      $entry.display_name -eq 'Example extension' -and $entry.available -eq $true -and
      $entry.capabilities.create -eq $true
  }

  Check 'backend operations publishes the extension manifest and JSON schemas' {
    $r = Invoke-Vmbridge @('backend', 'operations', '--backend', 'example')
    $entry = @($r.json.data.backends) | Select-Object -First 1
    $names = @($entry.operations | ForEach-Object { $_.name })
    $echo = @($entry.operations | Where-Object { $_.name -eq 'example.echo' }) | Select-Object -First 1
    $r.exit -eq 0 -and $names -contains 'example.echo' -and $names -contains 'example.stats' -and
      $echo.input_schema.type -eq 'object' -and
      $echo.input_schema.required -contains 'text'
  }

  Check 'backend call invokes a custom operation with JSON arguments' {
    $r = Invoke-Vmbridge @('backend', 'call', 'example', 'example.echo',
      '--args', '{\"text\":\"hello\"}', '--purpose', 'extension smoke echo')
    $ok = $r.exit -eq 0 -and $r.json.data.backend -eq 'example' -and
      $r.json.data.operation -eq 'example.echo' -and
      $r.json.data.data.message -eq 'echo: hello' -and $r.json.data.data.length -eq 5
    if (-not $ok) { throw "exit=$($r.exit) raw=$($r.raw)" }
    return $true
  }

  Check 'unknown extension operations and malformed arguments are refused' {
    $unknown = Invoke-Vmbridge @('backend', 'call', 'example', 'no.such.operation')
    $bad = Invoke-Vmbridge @('backend', 'call', 'example', 'example.echo',
      '--args', 'not-json')
    $unknown.exit -eq 1 -and $unknown.json.error.code -eq 'BACKEND_UNSUPPORTED' -and
      $bad.exit -eq 1 -and $bad.json.error.code -eq 'INVALID_ARGUMENT'
  }

  $vmId = $null
  Check 'a VM can be created, started and inspected through the loaded backend' {
    $created = Invoke-Vmbridge @('vm', 'create', '--backend', 'example',
      '--name', 'extension-demo', '--disposition', 'persistent',
      '--purpose', 'extension smoke create')
    $script:vmId = $created.json.data.id
    $start = Invoke-Vmbridge @('vm', 'start', $script:vmId)
    $state = Invoke-Vmbridge @('vm', 'state', $script:vmId)
    $created.exit -eq 0 -and $created.json.data.backend -eq 'example' -and
      $created.json.data.state -eq 'off' -and
      $start.exit -eq 0 -and $start.json.data.state -eq 'running' -and
      $state.exit -eq 0 -and $state.json.data.state -eq 'running'
  }

  Check 'extension state is visible to a second custom operation' {
    $r = Invoke-Vmbridge @('backend', 'call', 'example', 'example.stats')
    $r.exit -eq 0 -and $r.json.data.data.count -eq 1
  }

  Check 'deleting the VM cleans up the extension record' {
    $deleted = Invoke-Vmbridge @('vm', 'delete', $script:vmId)
    $stats = Invoke-Vmbridge @('backend', 'call', 'example', 'example.stats')
    $deleted.exit -eq 0 -and $deleted.json.data.deleted -eq $true -and
      $stats.exit -eq 0 -and $stats.json.data.data.count -eq 0
  }

  if ($BadAbi -ne '') {
    Check 'an incompatible ABI version is rejected without hiding working extensions' {
      $override = Join-Path $script:Root 'override-backends'
      New-Item -ItemType Directory -Path $override -Force | Out-Null
      Copy-Item -LiteralPath $BadAbi -Destination (Join-Path $override 'bad-abi.dll')
      $previous = $env:VMBRIDGE_BACKEND_DIR
      try {
        $env:VMBRIDGE_BACKEND_DIR = $override
        $r = Invoke-Vmbridge @('backend', 'list')
      } finally {
        $env:VMBRIDGE_BACKEND_DIR = $previous
      }
      $entry = @($r.json.data.backends | Where-Object { $_.id -eq 'example' }) | Select-Object -First 1
      $diagnostics = (@($r.json.data.extension_diagnostics) -join "`n")
      $r.exit -eq 0 -and $null -ne $entry -and $entry.origin -eq 'extension' -and
        $diagnostics -match 'ABI v1 table is missing or incompatible'
    }
  }
} finally {
  try { Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue } catch { }
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "EXTENSION SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host ''
Write-Host 'EXTENSION SMOKE PASSED'
exit 0
