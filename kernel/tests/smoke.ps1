# SPDX-License-Identifier: LGPL-3.0-only
# End-to-end smoke test for the vmbridge CLI: verifies the JSON contract, exit
# codes, session scoping, sandbox rules and the privilege gate.
param(
  [Parameter(Mandatory = $true)][string]$Exe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbridge-smoke-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$env:VMBRIDGE_HOME = $script:Root
$script:Exe = $Exe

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

# Runs the CLI and returns @{ exit = <code>; json = <parsed or $null>; raw = <text> }
function Invoke-Vmbridge {
  param([string[]]$Arguments)
  $raw = (& $script:Exe @Arguments 2>&1 | Out-String)
  $code = $LASTEXITCODE
  $parsed = $null
  try { $parsed = $raw | ConvertFrom-Json } catch { $parsed = $null }
  return @{ exit = $code; json = $parsed; raw = $raw }
}

try {
  # ---- version / help -----------------------------------------------------
  Check 'version prints a vmbridge envelope' {
    $r = Invoke-Vmbridge @('version')
    $r.exit -eq 0 -and $r.json.ok -eq $true -and $r.json.data.name -eq 'vmbridge' -and $r.json.data.version
  }

  Check 'help is available without arguments' {
    $r = Invoke-Vmbridge @()
    $r.exit -eq 0 -and $r.json.ok -eq $true -and $r.json.data.usage.Contains('vmbridge')
  }

  # ---- backends -----------------------------------------------------------
  Check 'backend list reports mock and hyperv with availability flags' {
    $r = Invoke-Vmbridge @('backend', 'list')
    $ids = @($r.json.data.backends | ForEach-Object { $_.id })
    $mock = $r.json.data.backends | Where-Object { $_.id -eq 'mock' }
    $hyperv = $r.json.data.backends | Where-Object { $_.id -eq 'hyperv' }
    $r.exit -eq 0 -and ($ids -contains 'mock') -and ($ids -contains 'hyperv') -and
      $mock.implemented -eq $true -and $hyperv.implemented -eq $false -and
      $r.json.data.default -eq 'hyperv'
  }

  Check 'backend status surfaces the capability matrix' {
    $r = Invoke-Vmbridge @('backend', 'status', '--backend', 'mock')
    $caps = $r.json.data.capabilities
    $r.exit -eq 0 -and $caps.create -eq $true -and $caps.screenshot -eq 'full' -and
      $caps.input -eq 'full'
  }

  Check 'privilege status reports the token and per-backend requirements' {
    $r = Invoke-Vmbridge @('privilege', 'status')
    $hyperv = $r.json.data.backends | Where-Object { $_.id -eq 'hyperv' }
    $mock = $r.json.data.backends | Where-Object { $_.id -eq 'mock' }
    $r.exit -eq 0 -and $r.json.data.token.level -in @('admin', 'none') -and
      $hyperv.required -eq 'admin' -and $mock.required -eq 'none'
  }

  # ---- setup --------------------------------------------------------------
  Check 'setup selects the mock backend' {
    $r = Invoke-Vmbridge @('setup', '--backend', 'mock')
    $r.exit -eq 0 -and $r.json.data.active_backend -eq 'mock' -and
      $r.json.data.sandbox_only -eq $false
  }

  # ---- vm lifecycle -------------------------------------------------------
  $createdId = $null

  Check 'vm create (persistent) returns a usable record' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'smoke-persistent', '--disposition',
      'persistent', '--cpu', '4', '--mem', '4096', '--tag', 'smoke', '--purpose', 'smoke test create')
    $script:createdId = $r.json.data.id
    $r.exit -eq 0 -and $r.json.ok -eq $true -and $r.json.data.state -eq 'off' -and
      $r.json.data.disposition -eq 'persistent' -and $r.json.data.config.cpu -eq 4 -and
      $r.json.data.backend_capabilities.create -eq $true
  }

  Check 'vm list shows the VM inside its session' {
    $r = Invoke-Vmbridge @('vm', 'list')
    $r.exit -eq 0 -and $r.json.data.total -eq 1 -and
      ($r.json.data.vms | Where-Object { $_.id -eq $script:createdId })
  }

  Check 'vm start transitions to running' {
    $r = Invoke-Vmbridge @('vm', 'start', $script:createdId, '--purpose', 'smoke test start')
    $r.exit -eq 0 -and $r.json.data.state -eq 'running' -and $r.json.data.action -eq 'start'
  }

  Check 'vm get reports the live state' {
    $r = Invoke-Vmbridge @('vm', 'get', $script:createdId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'vm state reports the backend state' {
    $r = Invoke-Vmbridge @('vm', 'state', $script:createdId)
    $r.exit -eq 0 -and $r.json.data.state -eq 'running'
  }

  Check 'vm configure changes cpu' {
    $r = Invoke-Vmbridge @('vm', 'configure', $script:createdId, '--cpu', '8')
    $r.exit -eq 0 -and $r.json.data.config.cpu -eq 8
  }

  Check 'audit trail recorded purpose strings' {
    $r = Invoke-Vmbridge @('audit', 'list', '--limit', '50')
    $purposes = @($r.json.data.records | ForEach-Object { $_.purpose })
    $r.exit -eq 0 -and ($purposes -contains 'smoke test start') -and
      ($purposes -contains 'smoke test create')
  }

  # Regression: non-ASCII arguments must survive. argv is ANSI, so the kernel
  # re-reads the wide command line; a broken build mangles these bytes and the
  # JSON dump fails with INTERNAL. Built from code points to keep this file ASCII.
  Check 'non-ASCII arguments survive the wide-command-line conversion' {
    $cjk = [string]([char]0x6F14) + [string]([char]0x793A)
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'utf8-args', '--disposition',
      'persistent', '--purpose', $cjk)
    $audit = Invoke-Vmbridge @('audit', 'list', '--limit', '5')
    $match = $audit.json.data.records | Where-Object { $_.purpose -eq $cjk }
    $r.exit -eq 0 -and $r.json.data.last_purpose -eq $cjk -and ($null -ne $match)
  }

  Check 'vm delete removes the VM' {
    $r = Invoke-Vmbridge @('vm', 'delete', $script:createdId)
    $after = Invoke-Vmbridge @('vm', 'list')
    $stillThere = $after.json.data.vms | Where-Object { $_.id -eq $script:createdId }
    $r.exit -eq 0 -and $r.json.data.deleted -eq $true -and ($null -eq $stillThere)
  }

  # ---- sandbox rules ------------------------------------------------------
  Check 'sandbox create without --expire-at is INVALID_ARGUMENT' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'no-expiry', '--disposition', 'sandbox')
    $r.exit -eq 1 -and $r.json.ok -eq $false -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'sandbox create with a relative TTL works and reports remaining time' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'ttl', '--disposition', 'sandbox',
      '--expire-at', '+2h')
    $script:sandboxId = $r.json.data.id
    $r.exit -eq 0 -and $r.json.data.disposition -eq 'sandbox' -and
      $r.json.data.remaining_seconds -gt 7000 -and $r.json.data.expired -eq $false
  }

  Check 'sandbox create with an already-past instant is rejected' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'past', '--disposition', 'sandbox',
      '--expire-at', '2000-01-01T00:00:00Z')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'sandbox TTL above the configured maximum is rejected' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'too-long', '--disposition', 'sandbox',
      '--expire-at', '+99h')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT' -and
      $r.json.error.max_hours -eq 24
  }

  Check 'persistent create is refused in sandbox-only mode' {
    $setup = Invoke-Vmbridge @('setup', '--backend', 'mock', '--sandbox-only')
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'persistent-refused', '--disposition',
      'persistent')
    $setup.exit -eq 0 -and $r.exit -eq 1 -and $r.json.error.code -eq 'SANDBOX_ONLY'
  }

  Check 'sandbox-only mode still allows sandbox VMs' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'sandbox-ok', '--disposition', 'sandbox',
      '--expire-at', '+1h')
    $r.exit -eq 0 -and $r.json.data.disposition -eq 'sandbox'
  }

  # Restore a normal installation for the remaining checks.
  [void](Invoke-Vmbridge @('setup', '--backend', 'mock'))

  # ---- session isolation --------------------------------------------------
  Check 'another session cannot see or touch this session VM' {
    $secret = Invoke-Vmbridge @('vm', 'create', '--name', 'owner-only', '--disposition',
      'persistent')
    $id = $secret.json.data.id
    $foreign = Invoke-Vmbridge @('vm', 'list', '--session', 'session-b')
    $foreignGet = Invoke-Vmbridge @('vm', 'get', $id, '--session', 'session-b')
    $foreignStart = Invoke-Vmbridge @('vm', 'start', $id, '--session', 'session-b')
    $foreign.json.data.total -eq 0 -and $foreignGet.json.error.code -eq 'NO_GRANT' -and
      $foreignStart.exit -eq 1 -and $foreignStart.json.error.code -eq 'NO_GRANT'
  }

  Check 'the owner session still sees its VM' {
    $r = Invoke-Vmbridge @('vm', 'list')
    $r.json.data.total -ge 1 -and ($r.json.data.vms | Where-Object { $_.name -eq 'owner-only' })
  }

  # ---- privilege gate -----------------------------------------------------
  # Uses the documented test hooks: VMBRIDGE_FAKE_TOKEN=none simulates a
  # non-elevated session and VMBRIDGE_MOCK_PRIVILEGE=admin makes mock
  # operations demand elevation, so the real PERMISSION_INSUFFICIENT payload can
  # be asserted from an already-elevated developer machine.
  Check 'admin-only operation on a non-elevated token returns PERMISSION_INSUFFICIENT' {
    $env:VMBRIDGE_FAKE_TOKEN = 'none'
    $env:VMBRIDGE_MOCK_PRIVILEGE = 'admin'
    try {
      $r = Invoke-Vmbridge @('vm', 'create', '--name', 'needs-admin', '--disposition',
        'persistent')
      $options = @($r.json.error.options | ForEach-Object { $_.id })
      $r.exit -eq 1 -and $r.json.ok -eq $false -and
        $r.json.error.code -eq 'PERMISSION_INSUFFICIENT' -and
        $r.json.error.needs -eq 'admin' -and $r.json.error.current -eq 'none' -and
        ($options -contains 'uac-self') -and $r.json.error.elevate_hint
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
      Remove-Item Env:\VMBRIDGE_MOCK_PRIVILEGE -ErrorAction SilentlyContinue
    }
  }

  Check 'the same operation succeeds again once the token is elevated' {
    $env:VMBRIDGE_FAKE_TOKEN = 'admin'
    $env:VMBRIDGE_MOCK_PRIVILEGE = 'admin'
    try {
      $r = Invoke-Vmbridge @('vm', 'create', '--name', 'granted', '--disposition',
        'persistent')
      $r.exit -eq 0 -and $r.json.ok -eq $true -and $r.json.data.id
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
      Remove-Item Env:\VMBRIDGE_MOCK_PRIVILEGE -ErrorAction SilentlyContinue
    }
  }

  Check 'privilege status reflects the simulated level' {
    $env:VMBRIDGE_FAKE_TOKEN = 'none'
    try {
      $r = Invoke-Vmbridge @('privilege', 'status')
      $r.exit -eq 0 -and $r.json.data.token.level -eq 'none'
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
    }
  }

  Check 'missing --name is INVALID_ARGUMENT with a machine code' {
    $r = Invoke-Vmbridge @('vm', 'create', '--disposition', 'persistent')
    $r.exit -eq 1 -and $r.json.ok -eq $false -and $r.json.error.code -eq 'INVALID_ARGUMENT' -and
      $r.json.error.option -eq 'name'
  }

  Check 'unknown command group fails cleanly' {
    $r = Invoke-Vmbridge @('nonsense')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'unknown VM id is NOT_FOUND' {
    $r = Invoke-Vmbridge @('vm', 'get', 'ffffffffffff')
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_FOUND'
  }

  Check 'unimplemented groups report NOT_IMPLEMENTED with a milestone' {
    $r = Invoke-Vmbridge @('mcp')
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_IMPLEMENTED' -and
      $r.json.error.milestone -eq 'M4'
  }

  # ---- i18n ---------------------------------------------------------------
  # Kept ASCII-only on purpose: Windows PowerShell decodes this file as ANSI, so
  # a non-ASCII literal could break parsing. The check compares the localized
  # help text against the English one instead of matching a literal.
  Check 'zh-CN localization produces different help text' {
    $en = Invoke-Vmbridge @('help', '--lang', 'en')
    $zh = Invoke-Vmbridge @('help', '--lang', 'zh-CN')
    $enText = $en.json.data.usage
    $zhText = $zh.json.data.usage
    $zh.exit -eq 0 -and $zhText.Length -gt 50 -and $zhText -ne $enText
  }
} finally {
  Remove-Item -Path $script:Root -Recurse -Force -ErrorAction SilentlyContinue
}

if ($script:Failures.Count -gt 0) {
  Write-Host ''
  Write-Host "SMOKE FAILED: $($script:Failures.Count) check(s)"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}

Write-Host ''
Write-Host 'SMOKE PASSED: all CLI contract checks succeeded'
exit 0
