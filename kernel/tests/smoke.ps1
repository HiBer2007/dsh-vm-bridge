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
      $mock.implemented -eq $true -and $hyperv.implemented -eq $true -and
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

  # ---- per-session and per-operation backend selection --------------------
  Check 'backend use isolates a session default from other sessions' {
    $use = Invoke-Vmbridge @('backend', 'use', '--backend', 'hyperv', '--session', 'smoke-backend-a')
    $a = Invoke-Vmbridge @('status', '--session', 'smoke-backend-a')
    $b = Invoke-Vmbridge @('status', '--session', 'smoke-backend-b')
    $aList = Invoke-Vmbridge @('backend', 'list', '--session', 'smoke-backend-a')
    $bList = Invoke-Vmbridge @('backend', 'list', '--session', 'smoke-backend-b')
    $use.exit -eq 0 -and $use.json.data.active_backend -eq 'hyperv' -and
      $use.json.data.source -eq 'session' -and
      $a.json.data.active_backend.id -eq 'hyperv' -and
      $a.json.data.active_backend_source -eq 'session' -and
      $a.json.data.session_backend -eq 'hyperv' -and
      $a.json.data.global_backend -eq 'mock' -and
      $b.json.data.active_backend.id -eq 'mock' -and
      $b.json.data.active_backend_source -eq 'global' -and
      $null -eq $b.json.data.session_backend -and
      $aList.json.data.active -eq 'hyperv' -and $bList.json.data.active -eq 'mock'
  }

  Check 'one session can override its default backend for one VM' {
    $created = Invoke-Vmbridge @('vm', 'create', '--name', 'smoke-backend-override',
      '--disposition', 'persistent', '--backend', 'mock', '--session', 'smoke-backend-a',
      '--purpose', 'verify per-operation backend override')
    $got = Invoke-Vmbridge @('vm', 'get', $created.json.data.id, '--session', 'smoke-backend-a')
    $other = Invoke-Vmbridge @('vm', 'create', '--name', 'smoke-backend-default',
      '--disposition', 'persistent', '--session', 'smoke-backend-b',
      '--purpose', 'verify another session uses the global default')
    $created.exit -eq 0 -and $created.json.data.backend -eq 'mock' -and
      $got.exit -eq 0 -and $got.json.data.backend -eq 'mock' -and
      $other.exit -eq 0 -and $other.json.data.backend -eq 'mock' -and
      $created.json.data.owner_session -eq 'smoke-backend-a' -and
      $other.json.data.owner_session -eq 'smoke-backend-b'
  }

  Check 'backend use --clear restores the global default for that session' {
    $clear = Invoke-Vmbridge @('backend', 'use', '--clear', '--session', 'smoke-backend-a')
    $status = Invoke-Vmbridge @('status', '--session', 'smoke-backend-a')
    $clear.exit -eq 0 -and $clear.json.data.cleared -eq $true -and
      $clear.json.data.source -eq 'global' -and
      $clear.json.data.active_backend -eq 'mock' -and
      $status.json.data.active_backend.id -eq 'mock' -and
      $status.json.data.active_backend_source -eq 'global'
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

  # ---- VM snapshots -------------------------------------------------------
  Check 'vm snapshot create records name, description, state and timestamp' {
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:createdId, '--name', 'baseline',
      '--description', 'before snapshot test', '--purpose', 'smoke snapshot baseline')
    $r.exit -eq 0 -and $r.json.data.name -eq 'baseline' -and
      $r.json.data.description -eq 'before snapshot test' -and
      $r.json.data.state -eq 'running' -and $r.json.data.created_at -and
      $r.json.data.vm_id -eq $script:createdId -and
      $r.json.data.operation -eq 'vm.snapshot.create'
  }

  Check 'a duplicate snapshot name is ALREADY_EXISTS' {
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:createdId, '--name', 'baseline')
    $r.exit -eq 1 -and $r.json.error.code -eq 'ALREADY_EXISTS'
  }

  Check 'vm snapshot list reports snapshots in positional and --id forms' {
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:createdId)
    $byId = Invoke-Vmbridge @('vm', 'snapshot', 'list', '--id', $script:createdId)
    $snap = $r.json.data.snapshots | Where-Object { $_.name -eq 'baseline' }
    $r.exit -eq 0 -and $r.json.data.total -eq 1 -and ($null -ne $snap) -and
      $snap.description -eq 'before snapshot test' -and $snap.state -eq 'running' -and
      $byId.exit -eq 0 -and $byId.json.data.total -eq 1
  }

  Check 'snapshot names must use the portable identifier form' {
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:createdId, '--name', 'bad name')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'snapshot restore rolls the VM back to the captured state' {
    [void](Invoke-Vmbridge @('vm', 'configure', $script:createdId, '--cpu', '32'))
    [void](Invoke-Vmbridge @('vm', 'pause', $script:createdId))
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:createdId, '--name', 'baseline')
    $state = Invoke-Vmbridge @('vm', 'state', $script:createdId)
    $r.exit -eq 0 -and $r.json.data.restored -eq $true -and
      $r.json.data.state -eq 'running' -and $r.json.data.name -eq 'baseline' -and
      $state.json.data.state -eq 'running'
  }

  Check 'snapshot create defaults to a safe generated name' {
    $r = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:createdId,
      '--description', 'default named')
    $name = $r.json.data.name
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:createdId, '--name', $name)
    $r.exit -eq 0 -and $name -match '^snap-[0-9]{14}-[0-9a-f]{4}$' -and
      $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true
  }

  Check 'snapshot delete removes it and missing snapshots are NOT_FOUND' {
    $delete = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:createdId, '--name', 'baseline')
    $list = Invoke-Vmbridge @('vm', 'snapshot', 'list', $script:createdId)
    $restore = Invoke-Vmbridge @('vm', 'snapshot', 'restore', $script:createdId, '--name', 'baseline')
    $again = Invoke-Vmbridge @('vm', 'snapshot', 'delete', $script:createdId, '--name', 'baseline')
    $delete.exit -eq 0 -and $delete.json.data.deleted -eq $true -and
      $list.json.data.total -eq 0 -and $restore.json.error.code -eq 'NOT_FOUND' -and
      $again.json.error.code -eq 'NOT_FOUND'
  }

  Check 'snapshot operations are audited with their purpose' {
    $r = Invoke-Vmbridge @('audit', 'list', '--limit', '80')
    $ops = @($r.json.data.records | ForEach-Object { $_.op })
    $purposes = @($r.json.data.records | ForEach-Object { $_.purpose })
    $r.exit -eq 0 -and ($ops -contains 'vm.snapshot.create') -and
      ($ops -contains 'vm.snapshot.list') -and ($ops -contains 'vm.snapshot.restore') -and
      ($ops -contains 'vm.snapshot.delete') -and
      ($purposes -contains 'smoke snapshot baseline')
  }

  Check 'snapshot operations pass the snapshot privilege gate' {
    $env:VMBRIDGE_FAKE_TOKEN = 'none'
    $env:VMBRIDGE_MOCK_PRIVILEGE = 'admin'
    try {
      $r = Invoke-Vmbridge @('vm', 'snapshot', 'create', $script:createdId, '--name', 'needs-admin')
      $r.exit -eq 1 -and $r.json.error.code -eq 'PERMISSION_INSUFFICIENT' -and
        $r.json.error.op -eq 'vm.snapshot'
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
      Remove-Item Env:\VMBRIDGE_MOCK_PRIVILEGE -ErrorAction SilentlyContinue
    }
  }

  Check 'windows-sandbox advertises no snapshot capability' {
    $r = Invoke-Vmbridge @('backend', 'status', '--backend', 'windows-sandbox')
    $r.exit -eq 0 -and $r.json.data.capabilities.snapshot -eq $false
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

  # ---- cross-session authorization (M1) ------------------------------------
  Check 'grant requires explicit confirmation without --yes' {
    $owner = Invoke-Vmbridge @('vm', 'create', '--name', 'grant-src', '--disposition',
      'persistent')
    $r = Invoke-Vmbridge @('auth', 'grant', '--to', 'guest-session', '--all')
    $script:grantVmId = $owner.json.data.id
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT' -and
      ($r.json.error.hint -ne $null)
  }

  Check 'grant with --yes opens exactly one VM to another session' {
    $r = Invoke-Vmbridge @('auth', 'grant', '--to', 'guest-session', '--vm',
      $script:grantVmId, '--yes')
    $guest = Invoke-Vmbridge @('vm', 'get', $script:grantVmId, '--session', 'guest-session')
    $script:grantId = $r.json.data.id
    $r.exit -eq 0 -and $r.json.data.grantee_session -eq 'guest-session' -and
      $r.json.data.scope -eq 'vm' -and $guest.exit -eq 0 -and
      $guest.json.data.id -eq $script:grantVmId
  }

  Check 'granted session can operate the VM, other sessions still cannot' {
    $granted = Invoke-Vmbridge @('vm', 'start', $script:grantVmId, '--session',
      'guest-session')
    $other = Invoke-Vmbridge @('vm', 'get', $script:grantVmId, '--session', 'third-session')
    $granted.exit -eq 0 -and $granted.json.data.state -eq 'running' -and
      $other.json.error.code -eq 'NO_GRANT'
  }

  Check 'revoking the grant closes access again' {
    $revoked = Invoke-Vmbridge @('auth', 'revoke', '--id', $script:grantId)
    $after = Invoke-Vmbridge @('vm', 'get', $script:grantVmId, '--session', 'guest-session')
    $revoked.exit -eq 0 -and $revoked.json.data.count -eq 1 -and
      $after.json.error.code -eq 'NO_GRANT'
  }

  Check 'grants can expire' {
    [void](Invoke-Vmbridge @('auth', 'grant', '--to', 'short-live', '--vm',
      $script:grantVmId, '--until', '+1s', '--yes'))
    Start-Sleep -Milliseconds 1600
    $r = Invoke-Vmbridge @('vm', 'get', $script:grantVmId, '--session', 'short-live')
    $r.json.error.code -eq 'NO_GRANT'
  }

  Check 'a past --until is rejected' {
    $r = Invoke-Vmbridge @('auth', 'grant', '--to', 'someone', '--vm', $script:grantVmId,
      '--until', '2000-01-01T00:00:00Z', '--yes')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'only the owner can grant access to a VM' {
    $r = Invoke-Vmbridge @('auth', 'grant', '--to', 'x', '--vm', $script:grantVmId,
      '--yes', '--session', 'not-the-owner')
    $r.exit -eq 1 -and $r.json.error.code -in @('NOT_FOUND', 'NO_GRANT')
  }

  Check 'auth requests reports the M5 card flow' {
    $r = Invoke-Vmbridge @('auth', 'requests')
    $r.exit -eq 0 -and $r.json.data.requests.Count -eq 0 -and $r.json.data.note
  }

  # ---- sandbox janitor (M1) ------------------------------------------------
  Check 'janitor dry-run reports an expired sandbox without destroying it' {
    $sandbox = Invoke-Vmbridge @('vm', 'create', '--name', 'janitor-target',
      '--disposition', 'sandbox', '--expire-at', '+1s')
    $id = $sandbox.json.data.id
    $script:janitorSandboxId = $id
    Start-Sleep -Milliseconds 1600
    $dry = Invoke-Vmbridge @('janitor', '--dry-run', '--no-wipe')
    $still = Invoke-Vmbridge @('vm', 'get', $id, '--no-wipe')
    $dry.exit -eq 0 -and $dry.json.data.examined -ge 1 -and
      ($dry.json.data.details | Where-Object { $_.vm_id -eq $id -and
        $_.action -eq 'would-expire' }) -and $still.exit -eq 0
  }

  Check 'janitor destroys the expired sandbox and its backend record' {
    $run = Invoke-Vmbridge @('janitor', '--no-wipe')
    $after = Invoke-Vmbridge @('vm', 'get', $script:janitorSandboxId, '--no-wipe')
    $run.exit -eq 0 -and $run.json.data.destroyed -ge 1 -and
      $after.json.error.code -eq 'NOT_FOUND'
  }

  Check 'a VM command lazily sweeps expired sandboxes' {
    $sandbox = Invoke-Vmbridge @('vm', 'create', '--name', 'lazy-target',
      '--disposition', 'sandbox', '--expire-at', '+1s')
    $id = $sandbox.json.data.id
    Start-Sleep -Milliseconds 1600
    $list = Invoke-Vmbridge @('vm', 'list')
    $gone = $list.json.data.vms | Where-Object { $_.id -eq $id }
    $list.exit -eq 0 -and ($null -eq $gone)
  }

  Check 'a non-expired sandbox survives a sweep' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'survivor', '--disposition',
      'sandbox', '--expire-at', '+1h')
    $sweep = Invoke-Vmbridge @('janitor', '--no-wipe')
    $check = Invoke-Vmbridge @('vm', 'get', $r.json.data.id, '--no-wipe')
    $r.exit -eq 0 -and $check.exit -eq 0
  }

  # ---- preset disks (M2) ---------------------------------------------------
  $script:imageDir = Join-Path $script:Root 'images\presets'

  Check 'preset register rejects incomplete metadata' {
    $r = Invoke-Vmbridge @('preset', 'register', '--id', 'tools:incomplete', '--title', 'T',
      '--summary', 'S')
    $r.exit -eq 1 -and $r.json.error.code -eq 'PRESET_REQUIRED_FIELDS' -and
      ($r.json.error.missing -contains 'detail')
  }

  Check 'preset import stores the image read-only with a digest' {
    $image = Join-Path $script:Root 'import.vhdx'
    Set-Content -Path $image -Value ('x' * 4096) -NoNewline
    $r = Invoke-Vmbridge @('preset', 'import', '--file', $image, '--id', 'tools:imported',
      '--title', 'Imported base', '--summary', 'one line summary',
      '--detail', 'Long detail with tools and login hints', '--os', 'windows', '--arch',
      'x64', '--tag', 'dev', '--compat', 'hyperv')
    $script:presetId = $r.json.data.id
    $script:presetFile = $r.json.data.file_path
    $attrs = (Get-Item -LiteralPath $script:presetFile).Attributes
    $r.exit -eq 0 -and $r.json.data.read_only -eq $true -and
      $r.json.data.sha256.Length -eq 64 -and $r.json.data.size_bytes -eq 4096 -and
      $r.json.data.vm_refs -eq 0 -and ($attrs -band [System.IO.FileAttributes]::ReadOnly)
  }

  Check 'a duplicate preset id is rejected' {
    $image = Join-Path $script:Root 'import.vhdx'
    $r = Invoke-Vmbridge @('preset', 'import', '--file', $image, '--id', 'tools:imported',
      '--title', 'again', '--summary', 's', '--detail', 'd')
    $r.exit -eq 1 -and $r.json.error.code -eq 'ALREADY_EXISTS'
  }

  Check 'preset list answers the documented filters' {
    $image = Join-Path $script:Root 'linux.qcow2'
    Set-Content -Path $image -Value ('l' * 512) -NoNewline
    [void](Invoke-Vmbridge @('preset', 'import', '--file', $image, '--id', 'tools:linux',
      '--title', 'Linux base', '--summary', 'small cli image',
      '--detail', 'Debian with cli tools', '--os', 'linux', '--arch', 'x64', '--tag', 'cli',
      '--compat', 'qemu'))

    $byNs = Invoke-Vmbridge @('preset', 'list', '--ns', 'tools')
    $byOs = Invoke-Vmbridge @('preset', 'list', '--os', 'linux')
    $byTag = Invoke-Vmbridge @('preset', 'list', '--tag', 'dev')
    $byCompat = Invoke-Vmbridge @('preset', 'list', '--backend', 'qemu')
    $bySize = Invoke-Vmbridge @('preset', 'list', '--min-size', '1000')
    $byText = Invoke-Vmbridge @('preset', 'list', '--text', 'login hints')
    $byName = Invoke-Vmbridge @('preset', 'list', '--name', 'linu')

    $byNs.json.data.total -eq 2 -and $byOs.json.data.total -eq 1 -and
      $byTag.json.data.total -eq 1 -and $byCompat.json.data.total -eq 1 -and
      $bySize.json.data.total -eq 1 -and $byText.json.data.total -eq 1 -and
      $byName.json.data.total -eq 1
  }

  Check 'creating a VM from a preset verifies the image and clones a child disk' {
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'from-preset', '--disposition',
      'persistent', '--preset', $script:presetId)
    $script:presetVmId = $r.json.data.id
    $disk = $r.json.data.config.disk_path
    $refs = Invoke-Vmbridge @('preset', 'get', $script:presetId)
    $r.exit -eq 0 -and $r.json.data.preset_id -eq $script:presetId -and $disk -and
      (Test-Path -LiteralPath $disk) -and $refs.json.data.vm_refs -eq 1 -and
      (Get-Content -LiteralPath $disk -Raw).Contains('mock-differencing-disk')
  }

  Check 'a referenced preset cannot be removed' {
    $r = Invoke-Vmbridge @('preset', 'remove', '--id', $script:presetId, '--yes')
    $r.exit -eq 1 -and $r.json.error.code -eq 'PRESET_IN_USE' -and
      ($r.json.error.vms | Where-Object { $_.id -eq $script:presetVmId })
  }

  Check 'preset remove needs explicit confirmation' {
    $r = Invoke-Vmbridge @('preset', 'remove', '--id', 'tools:linux')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'a tampered image is refused before a VM is created' {
    # Strip the protection the way a privileged user could, then prove the digest
    # check still refuses the image.
    & icacls $script:presetFile /reset | Out-Null
    & attrib -R $script:presetFile | Out-Null
    Set-Content -Path $script:presetFile -Value ('y' * 4096) -NoNewline
    $r = Invoke-Vmbridge @('vm', 'create', '--name', 'tampered', '--disposition',
      'persistent', '--preset', $script:presetId)
    $r.exit -eq 1 -and $r.json.error.code -eq 'PRESET_INTEGRITY_FAILED' -and
      $r.json.error.preset_id -eq $script:presetId
  }

  Check 'sealing a VM into a preset requires --yes' {
    $r = Invoke-Vmbridge @('preset', 'register', '--from-vm', $script:presetVmId, '--id',
      'tools:sealed', '--title', 'Sealed', '--summary', 's', '--detail', 'd')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'sealing a VM exports its disk into a new preset' {
    $r = Invoke-Vmbridge @('preset', 'register', '--from-vm', $script:presetVmId, '--id',
      'tools:sealed', '--title', 'Sealed base', '--summary', 'sealed from a VM',
      '--detail', 'exported by the mock backend', '--yes')
    $script:sealedId = $r.json.data.id
    $r.exit -eq 0 -and $r.json.data.sha256.Length -eq 64 -and
      (Test-Path -LiteralPath $r.json.data.file_path)
  }

  Check 'an unreferenced preset is removed together with its image' {
    $file = (Invoke-Vmbridge @('preset', 'get', $script:sealedId)).json.data.file_path
    $r = Invoke-Vmbridge @('preset', 'remove', '--id', $script:sealedId, '--yes')
    $after = Invoke-Vmbridge @('preset', 'get', $script:sealedId)
    $r.exit -eq 0 -and $r.json.data.removed -eq $true -and
      -not (Test-Path -LiteralPath $file) -and $after.json.error.code -eq 'NOT_FOUND'
  }

  # ---- screen and input (M3) ----------------------------------------------
  Check 'screen capture writes a PNG of the VM framebuffer' {
    $vm = Invoke-Vmbridge @('vm', 'create', '--name', 'screen-target', '--disposition',
      'persistent')
    $script:screenVmId = $vm.json.data.id
    $out = Join-Path $script:Root 'capture.png'
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:screenVmId, '--out', $out)
    $bytes = [System.IO.File]::ReadAllBytes($out)
    $r.exit -eq 0 -and $r.json.data.width -eq 320 -and $r.json.data.height -eq 240 -and
      $bytes.Length -gt 100 -and $bytes[0] -eq 0x89 -and $bytes[1] -eq 0x50 -and
      $bytes[2] -eq 0x4E -and $bytes[3] -eq 0x47
  }

  Check 'screen capture defaults to a path under the image store' {
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', $script:screenVmId)
    $r.exit -eq 0 -and (Test-Path -LiteralPath $r.json.data.path) -and
      $r.json.data.path.Contains('screens')
  }

  Check 'screen stream writes the requested number of frames' {
    $dir = Join-Path $script:Root 'frames'
    $r = Invoke-Vmbridge @('screen', 'stream', '--id', $script:screenVmId, '--frames', '2',
      '--interval-ms', '0', '--out-dir', $dir)
    $files = @(Get-ChildItem -LiteralPath $dir -Filter *.png -ErrorAction SilentlyContinue)
    $r.exit -eq 0 -and $r.json.data.frames.Count -eq 2 -and $files.Count -eq 2
  }

  Check 'input send accepts pointer, click, text and combo in one call' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:screenVmId, '--move', '10,20',
      '--click', 'left', '--double', '--text', 'hi', '--combo', 'ctrl+s')
    $kinds = @($r.json.data.events | ForEach-Object { $_.kind })
    $r.exit -eq 0 -and $r.json.data.accepted -eq $true -and $r.json.data.count -eq 4 -and
      ($kinds -contains 'move') -and ($kinds -contains 'click') -and
      ($kinds -contains 'text') -and ($kinds -contains 'combo') -and
      (($r.json.data.events | Where-Object { $_.kind -eq 'move' }).x -eq 10) -and
      (($r.json.data.events | Where-Object { $_.kind -eq 'move' }).y -eq 20) -and
      (($r.json.data.events | Where-Object { $_.kind -eq 'click' }).double -eq $true)
  }

  Check 'input send rejects a call with no action' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:screenVmId)
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'input send rejects malformed coordinates' {
    $r = Invoke-Vmbridge @('input', 'send', '--id', $script:screenVmId, '--move', 'abc')
    $r.exit -eq 1 -and $r.json.error.code -eq 'INVALID_ARGUMENT'
  }

  Check 'connect info describes the mock transport' {
    $r = Invoke-Vmbridge @('connect', 'info', '--id', $script:screenVmId)
    $r.exit -eq 0 -and $r.json.data.kind -eq 'mock' -and
      $r.json.data.capabilities.screenshot -eq 'full'
  }

  Check 'screen capture on an unknown VM is NOT_FOUND' {
    $r = Invoke-Vmbridge @('screen', 'capture', '--id', 'ffffffffffff')
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_FOUND'
  }

  Check 'input and screen operations are audited with their purpose' {
    [void](Invoke-Vmbridge @('input', 'send', '--id', $script:screenVmId, '--key', 'enter',
      '--purpose', 'press enter to confirm'))
    $r = Invoke-Vmbridge @('audit', 'list', '--limit', '20')
    $purposes = @($r.json.data.records | ForEach-Object { $_.purpose })
    $ops = @($r.json.data.records | ForEach-Object { $_.op })
    $r.exit -eq 0 -and ($purposes -contains 'press enter to confirm') -and
      ($ops -contains 'input.send') -and ($ops -contains 'screen.capture')
  }

  # ---- privilege elevation round-trip (M1) --------------------------------
  # Both hooks stay set across the whole check: the refusal must come from a
  # simulated non-elevated token, and the elevated child must still satisfy the
  # admin requirement. That only passes if the child really holds an admin token,
  # which is what makes this a genuine UAC round-trip rather than a replay.
  Check 'refused operation offers op_ref and uac-self completes it with a real admin token' {
    $env:VMBRIDGE_FAKE_TOKEN = 'none'
    $env:VMBRIDGE_MOCK_PRIVILEGE = 'admin'
    try {
      $failed = Invoke-Vmbridge @('vm', 'create', '--name', 'elevate-me', '--disposition',
        'persistent', '--purpose', 'elevation round trip')
      $script:opRef = $failed.json.error.op_ref
      $refused =
        $failed.exit -eq 1 -and $failed.json.error.code -eq 'PERMISSION_INSUFFICIENT' -and
        $script:opRef -and $failed.json.error.elevate_command.Contains($script:opRef)

      $elevated = Invoke-Vmbridge @('privilege', 'elevate', '--mode', 'uac-self',
        '--op-ref', $script:opRef)
      $created = $elevated.json.data.result
      $visible = Invoke-Vmbridge @('vm', 'list', '--no-wipe')
      $refused -and $elevated.exit -eq 0 -and $elevated.json.data.elevated -eq $true -and
        $created.name -eq 'elevate-me' -and
        ($visible.json.data.vms | Where-Object { $_.id -eq $created.id })
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
      Remove-Item Env:\VMBRIDGE_MOCK_PRIVILEGE -ErrorAction SilentlyContinue
    }
  }

  Check 'an op_ref is one-shot' {
    $r = Invoke-Vmbridge @('privilege', 'elevate', '--mode', 'uac-self', '--op-ref',
      $script:opRef)
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_FOUND'
  }

  Check 'unknown op_ref is NOT_FOUND' {
    $r = Invoke-Vmbridge @('privilege', 'elevate', '--mode', 'uac-self', '--op-ref',
      'doesnotexist')
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_FOUND'
  }

  Check 'delegate elevation falls back to uac-self for an unknown operation reference' {
    $r = Invoke-Vmbridge @('privilege', 'elevate', '--mode', 'delegate', '--op-ref', 'x')
    $r.exit -eq 1 -and $r.json.error.code -eq 'NOT_FOUND'
  }

  Check 'privilege grant-group reports the one-time group command' {
    $r = Invoke-Vmbridge @('privilege', 'grant-group', '--dry-run')
    $r.exit -eq 0 -and $r.json.data.dry_run -eq $true -and
      $r.json.data.applied -eq $false -and
      $r.json.data.command.Contains('net localgroup')
  }

  Check 'privilege status explains the elevation options for admin backends' {
    $env:VMBRIDGE_FAKE_TOKEN = 'none'
    try {
      $r = Invoke-Vmbridge @('privilege', 'status')
      $hyperv = $r.json.data.backends | Where-Object { $_.id -eq 'hyperv' }
      $ids = @($hyperv.options | ForEach-Object { $_.id })
      $r.exit -eq 0 -and $hyperv.satisfied -eq $false -and ($ids -contains 'uac-self')
    } finally {
      Remove-Item Env:\VMBRIDGE_FAKE_TOKEN -ErrorAction SilentlyContinue
    }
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

  Check 'help documents the snapshot commands and their id forms' {
    $r = Invoke-Vmbridge @('help')
    $usage = $r.json.data.usage
    $r.exit -eq 0 -and $usage.Contains('vm snapshot create') -and
      $usage.Contains('vm snapshot list') -and $usage.Contains('vm snapshot restore') -and
      $usage.Contains('vm snapshot delete') -and $usage.Contains('--id')
  }

  Check 'mcp and the newer command groups are documented in help' {
    $r = Invoke-Vmbridge @('help')
    $usage = $r.json.data.usage
    $r.exit -eq 0 -and $usage.Contains('mcp') -and $usage.Contains('screen') -and
      $usage.Contains('janitor') -and $usage.Contains('--no-wipe')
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
