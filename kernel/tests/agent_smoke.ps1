# SPDX-License-Identifier: LicenseRef-OIHS-1.2
# Copyright (C) 2026 HiBer2007
#
# End-to-end smoke test for vmbr-agent. Starts the agent on an ephemeral
# loopback port, then exercises /health, authentication, /exec (argv quoting,
# timeout, output cap), /upload + /download (binary, overwrite, traversal,
# limits, Expect: 100-continue), input validation, concurrency and /screen.
# The screenshot check accepts an explicit 503 DESKTOP_UNAVAILABLE when the
# current session has no capturable interactive desktop (locked/disconnected).
param(
  [Parameter(Mandatory = $true)][string]$Exe
)

$ErrorActionPreference = 'Stop'
$script:Failures = New-Object System.Collections.ArrayList
$script:ScreenNote = $null
$script:ScreenOk = $false
$script:AgentProcesses = New-Object System.Collections.ArrayList
$script:Root = Join-Path ([System.IO.Path]::GetTempPath()) ("vmbr-agent-smoke-" + [guid]::NewGuid().ToString('N').Substring(0, 10))
New-Item -ItemType Directory -Path $script:Root -Force | Out-Null
$script:Exe = (Resolve-Path -LiteralPath $Exe).Path
$script:Token = 'smoke-' + [guid]::NewGuid().ToString('N') + [guid]::NewGuid().ToString('N')
$script:Port = 0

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

function Assert-True {
  param([bool]$Condition, [string]$Message)
  if (-not $Condition) { throw $Message }
}

function Get-ErrorCode {
  param($Response)
  if ($null -eq $Response.Json -or $null -eq $Response.Json.error) { return $null }
  return [string]$Response.Json.error.code
}

# ---------------------------------------------------------------------------
# Raw HTTP helpers (binary-safe, no proxy/IE dependency, PS 5.1 compatible).
# ---------------------------------------------------------------------------
function New-AgentRequestBytes {
  param(
    [string]$Method = 'GET',
    [string]$Path = '/',
    [AllowNull()][AllowEmptyString()][string]$Token = $null,
    [byte[]]$Body = $null,
    [AllowNull()][AllowEmptyString()][string]$BodyText = $null,
    [hashtable]$Headers = @{},
    [switch]$ExpectContinue,
    [int]$Port = 0
  )
  if ($null -eq $Body) {
    if ($null -ne $BodyText) { $Body = [Text.Encoding]::UTF8.GetBytes($BodyText) }
    else { $Body = New-Object byte[] 0 }
  }
  if (-not $PSBoundParameters.ContainsKey('Token')) { $Token = $script:Token }
  $sb = New-Object Text.StringBuilder
  [void]$sb.Append("$Method $Path HTTP/1.1`r`n")
  [void]$sb.Append("Host: 127.0.0.1:$script:Port`r`n")
  [void]$sb.Append("Connection: close`r`n")
  if ($ExpectContinue) { [void]$sb.Append("Expect: 100-continue`r`n") }
  if ($Token -ne '') { [void]$sb.Append("Authorization: Bearer $Token`r`n") }
  foreach ($key in $Headers.Keys) { [void]$sb.Append("${key}: $($Headers[$key])`r`n") }
  if ($Method -eq 'POST' -or $Body.Length -gt 0) { [void]$sb.Append("Content-Length: $($Body.Length)`r`n") }
  [void]$sb.Append("`r`n")
  $head = [Text.Encoding]::ASCII.GetBytes($sb.ToString())
  $all = New-Object byte[] ($head.Length + $Body.Length)
  [Array]::Copy($head, 0, $all, 0, $head.Length)
  if ($Body.Length -gt 0) { [Array]::Copy($Body, 0, $all, $head.Length, $Body.Length) }
  return $all
}

function Read-UntilHeaderEnd {
  param([System.IO.Stream]$Stream, [int]$MaxBytes = 65536)
  $ms = New-Object System.IO.MemoryStream
  $state = 0
  $one = New-Object byte[] 1
  while ($ms.Length -lt $MaxBytes) {
    $n = $Stream.Read($one, 0, 1)
    if ($n -le 0) { break }
    $ms.WriteByte($one[0])
    if (($state -eq 0 -or $state -eq 2) -and $one[0] -eq 13) { $state++ }
    elseif (($state -eq 1 -or $state -eq 3) -and $one[0] -eq 10) { $state++ }
    elseif ($one[0] -eq 13) { $state = 1 }
    elseif ($one[0] -eq 10) { $state = 2 }
    else { $state = 0 }
    if ($state -eq 4) { break }
  }
  return $ms.ToArray()
}

function Read-ToEnd {
  param([System.IO.Stream]$Stream, [byte[]]$Prefix = $null)
  $ms = New-Object System.IO.MemoryStream
  if ($null -ne $Prefix) { $ms.Write($Prefix, 0, $Prefix.Length) }
  $buffer = New-Object byte[] 65536
  while (($n = $Stream.Read($buffer, 0, $buffer.Length)) -gt 0) { $ms.Write($buffer, 0, $n) }
  return $ms.ToArray()
}

function ConvertFrom-AgentRaw {
  param([byte[]]$Raw)
  $idx = -1
  for ($i = 0; $i -le $Raw.Length - 4; $i++) {
    if ($Raw[$i] -eq 13 -and $Raw[$i + 1] -eq 10 -and $Raw[$i + 2] -eq 13 -and $Raw[$i + 3] -eq 10) { $idx = $i; break }
  }
  if ($idx -lt 0) { throw "Malformed HTTP response (no header terminator), received $($Raw.Length) bytes" }
  $headerText = [Text.Encoding]::ASCII.GetString($Raw, 0, $idx)
  $lines = $headerText -split "`r`n"
  $parts = $lines[0] -split ' '
  if ($parts.Length -lt 2 -or -not $parts[0].StartsWith('HTTP/')) { throw "Malformed HTTP status line: $($lines[0])" }
  $status = [int]$parts[1]
  $headers = @{}
  for ($i = 1; $i -lt $lines.Length; $i++) {
    $colon = $lines[$i].IndexOf(':')
    if ($colon -gt 0) {
      $headers[$lines[$i].Substring(0, $colon).ToLowerInvariant()] = $lines[$i].Substring($colon + 1).Trim()
    }
  }
  $bodyLength = $Raw.Length - ($idx + 4)
  $body = New-Object byte[] $bodyLength
  if ($bodyLength -gt 0) { [Array]::Copy($Raw, $idx + 4, $body, 0, $bodyLength) }
  if ($headers.ContainsKey('content-length') -and [int64]$headers['content-length'] -ne $bodyLength) {
    throw "Content-Length header ($($headers['content-length'])) does not match body bytes ($bodyLength)"
  }
  $text = [Text.Encoding]::UTF8.GetString($body)
  $json = $null
  try { $json = $text | ConvertFrom-Json } catch { $json = $null }
  return @{ Status = $status; Headers = $headers; Raw = $Raw; Body = $body; Text = $text; Json = $json }
}

function Read-AgentResponse {
  param([System.Net.Sockets.TcpClient]$Client)
  $stream = $Client.GetStream()
  $stream.ReadTimeout = 30000
  $raw = Read-ToEnd -Stream $stream
  return ConvertFrom-AgentRaw -Raw $raw
}

function Invoke-Agent {
  param(
    [string]$Method = 'GET',
    [string]$Path = '/',
    [AllowNull()][AllowEmptyString()][string]$Token = $null,
    [byte[]]$Body = $null,
    [AllowNull()][AllowEmptyString()][string]$BodyText = $null,
    [hashtable]$Headers = @{},
    [switch]$ExpectContinue
  )
  # PowerShell converts $null to '' when binding to a [string] parameter, so
  # use parameter presence (not $null) to detect "token not specified".
  if (-not $PSBoundParameters.ContainsKey('Token')) { $Token = $script:Token }
  if ($null -eq $Body -and $null -ne $BodyText) { $Body = [Text.Encoding]::UTF8.GetBytes($BodyText) }
  if ($null -eq $Body) { $Body = New-Object byte[] 0 }
  $request = New-AgentRequestBytes -Method $Method -Path $Path -Token $Token -Body $Body -Headers $Headers -ExpectContinue:$ExpectContinue
  $targetPort = $script:Port
  if ($Port -gt 0) { $targetPort = $Port }
  $client = New-Object System.Net.Sockets.TcpClient
  try {
    $client.Connect('127.0.0.1', $targetPort)
    $stream = $client.GetStream()
    $stream.ReadTimeout = 30000
    $stream.WriteTimeout = 30000
    if ($ExpectContinue) {
      # Send headers only, then wait for either "100 Continue" or a final error.
      $headerLength = $request.Length - $Body.Length
      $stream.Write($request, 0, $headerLength)
      $stream.Flush()
      $interim = Read-UntilHeaderEnd -Stream $stream
      $interimText = [Text.Encoding]::ASCII.GetString($interim)
      if ($interimText.StartsWith('HTTP/1.1 100')) {
        if ($Body.Length -gt 0) { $stream.Write($Body, 0, $Body.Length); $stream.Flush() }
        $raw = Read-ToEnd -Stream $stream
      } else {
        $raw = Read-ToEnd -Stream $stream -Prefix $interim
      }
    } else {
      $stream.Write($request, 0, $request.Length)
      $stream.Flush()
      $raw = Read-ToEnd -Stream $stream
    }
  } finally {
    $client.Close()
  }
  return ConvertFrom-AgentRaw -Raw $raw
}

function Invoke-Exec {
  param([string]$Command, [string[]]$Arguments = @(), [string]$Cwd = $null, [int]$TimeoutMs = 0)
  $request = @{ command = $Command }
  if ($Arguments.Count -gt 0) { $request['args'] = @($Arguments) }
  if ($Cwd) { $request['cwd'] = $Cwd }
  if ($TimeoutMs -gt 0) { $request['timeout_ms'] = $TimeoutMs }
  return Invoke-Agent -Method POST -Path '/exec' -BodyText ($request | ConvertTo-Json -Compress -Depth 6)
}

function Invoke-PostJson {
  param([string]$Path, [string]$Text)
  return Invoke-Agent -Method POST -Path $Path -BodyText $Text
}

# ---------------------------------------------------------------------------
# Agent process helpers
# ---------------------------------------------------------------------------
function Start-TestAgent {
  param([string]$TokenArgument = $null, [string]$TokenEnvironment = $null, [string]$ExtraArgs = '')
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $script:Exe
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.CreateNoWindow = $true
  $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
  $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
  $args = '--bind 127.0.0.1 --port 0 --base-dir "' + (Join-Path $script:Root 'files') + '" --max-upload-mb 2'
  if ($ExtraArgs) { $args = $args + ' ' + $ExtraArgs }
  if ($TokenArgument) { $args = $args + ' --token "' + $TokenArgument + '"' }
  $psi.Arguments = $args
  foreach ($name in @('VMBRIDGE_AGENT_TOKEN', 'VMBRIDGE_AGENT_PORT', 'VMBRIDGE_AGENT_BIND', 'VMBRIDGE_AGENT_BASE_DIR', 'VMBRIDGE_AGENT_MAX_UPLOAD_MB')) {
    if ($psi.EnvironmentVariables.ContainsKey($name)) { $psi.EnvironmentVariables.Remove($name) }
  }
  if ($TokenEnvironment) { $psi.EnvironmentVariables['VMBRIDGE_AGENT_TOKEN'] = $TokenEnvironment }
  $process = [System.Diagnostics.Process]::Start($psi)
  [void]$script:AgentProcesses.Add($process)
  $lineTask = $process.StandardOutput.ReadLineAsync()
  if (-not $lineTask.Wait(10000)) {
    try { $process.Kill() } catch {}
    throw 'agent did not print a startup line within 10 seconds'
  }
  $line = $lineTask.Result
  if ($null -eq $line -or $line -notmatch ':(\d+)\s*$') {
    $stderr = ''
    try { $stderr = $process.StandardError.ReadToEnd() } catch {}
    throw "agent failed to start (line='$line'): $stderr"
  }
  return @{ Process = $process; Port = [int]$Matches[1]; Line = $line }
}

function Stop-TestProcess {
  param([System.Diagnostics.Process]$Process)
  if ($null -eq $Process) { return }
  try {
    if (-not $Process.HasExited) {
      $Process.Kill()
      [void]$Process.WaitForExit(5000)
    }
  } catch {}
  try { $Process.Dispose() } catch {}
}

function Get-PngSize {
  param([byte[]]$Bytes)
  if ($Bytes.Length -lt 24) { throw 'PNG shorter than 24 bytes' }
  $signature = @(137, 80, 78, 71, 13, 10, 26, 10)
  for ($i = 0; $i -lt 8; $i++) { if ($Bytes[$i] -ne $signature[$i]) { throw 'missing PNG signature' } }
  if ([Text.Encoding]::ASCII.GetString($Bytes, 12, 4) -ne 'IHDR') { throw 'PNG does not start with IHDR' }
  $width = ([int]$Bytes[16] -shl 24) -bor ([int]$Bytes[17] -shl 16) -bor ([int]$Bytes[18] -shl 8) -bor [int]$Bytes[19]
  $height = ([int]$Bytes[20] -shl 24) -bor ([int]$Bytes[21] -shl 16) -bor ([int]$Bytes[22] -shl 8) -bor [int]$Bytes[23]
  return @{ Width = $width; Height = $height }
}

$screenOk = $false
try {
  # ---- startup guards -------------------------------------------------------
  Check 'missing token refuses to start (server and env paths tested below)' {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $script:Exe
    $psi.Arguments = '--bind 127.0.0.1 --port 0'
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    foreach ($name in @('VMBRIDGE_AGENT_TOKEN', 'VMBRIDGE_AGENT_PORT', 'VMBRIDGE_AGENT_BIND', 'VMBRIDGE_AGENT_BASE_DIR', 'VMBRIDGE_AGENT_MAX_UPLOAD_MB')) {
      if ($psi.EnvironmentVariables.ContainsKey($name)) { $psi.EnvironmentVariables.Remove($name) }
    }
    $p = [System.Diagnostics.Process]::Start($psi)
    try {
      if (-not $p.WaitForExit(5000)) { throw 'agent did not exit when no token was configured' }
      $err = $p.StandardError.ReadToEnd()
      return ($p.ExitCode -eq 2 -and $err -match 'refusing to start')
    } finally { Stop-TestProcess $p }
  }

  Check '--version and --help work' {
    $version = (& $script:Exe --version | Out-String).Trim()
    $codeV = $LASTEXITCODE
    $help = (& $script:Exe --help | Out-String)
    $codeH = $LASTEXITCODE
    return ($codeV -eq 0 -and $version -match '^vmbr-agent \d+\.\d+\.\d+$' -and $codeH -eq 0 -and $help -match '--token' -and $help -match '/upload')
  }

  # ---- start agent with the token passed as a CLI argument -----------------
  $agent = Start-TestAgent -TokenArgument $script:Token
  $script:Port = $agent.Port
  Write-Host "INFO  agent started on 127.0.0.1:$($script:Port): $($agent.Line)"

  # A second instance started with only the environment token verifies the env
  # configuration path and that /exec children do not inherit the token.
  Check 'agent accepts VMBRIDGE_AGENT_TOKEN from the environment and hides it from exec children' {
    $second = Start-TestAgent -TokenEnvironment $script:Token
    try {
      $info = Invoke-Agent -Port $second.Port -Method GET -Path '/info'
      $exec = Invoke-Agent -Port $second.Port -Method POST -Path '/exec' -BodyText '{"command":"cmd.exe","args":["/d","/c","set VMBRIDGE_AGENT_TOKEN"]}'
      return ($info.Status -eq 200 -and $info.Json.ok -eq $true -and
              $exec.Status -eq 200 -and $exec.Json.ok -eq $false -and
              [string]::IsNullOrEmpty($exec.Json.stdout.Trim()) -and $exec.Json.exit_code -ne 0)
    } finally { Stop-TestProcess $second.Process }
  }

  # ---- /health and auth ----------------------------------------------------
  Check '/health works without a token' {
    $r = Invoke-Agent -Method GET -Path '/health' -Token ''
    return ($r.Status -eq 200 -and $r.Json.ok -eq $true -and $r.Json.version -eq '0.1.0' -and
            -not [string]::IsNullOrEmpty($r.Json.user) -and $null -ne $r.Json.session -and
            $r.Headers['content-type'] -match '^application/json')
  }

  Check 'all non-/health requests require a valid token' {
    $missing = Invoke-Agent -Method GET -Path '/info' -Token ''
    $wrong = Invoke-Agent -Method GET -Path '/info' -Token 'wrong-token'
    $unknown = Invoke-Agent -Method GET -Path '/does-not-exist' -Token ''
    $wrongExec = Invoke-Agent -Method POST -Path '/exec' -Token 'wrong-token' -BodyText '{"command":"cmd.exe"}'
    $wrongHeader = Invoke-Agent -Method GET -Path '/info' -Token '' -Headers @{ 'X-Vmbr-Agent-Token' = 'wrong-token' }
    return ($missing.Status -eq 401 -and (Get-ErrorCode $missing) -eq 'UNAUTHORIZED' -and
            $missing.Headers['www-authenticate'] -match 'Bearer' -and
            $wrong.Status -eq 401 -and $unknown.Status -eq 401 -and
            $wrongExec.Status -eq 401 -and $wrongHeader.Status -eq 401)
  }

  Check 'Bearer and X-Vmbr-Agent-Token both authorize /info' {
    $bearer = Invoke-Agent -Method GET -Path '/info'
    $header = Invoke-Agent -Method GET -Path '/info' -Token '' -Headers @{ 'X-Vmbr-Agent-Token' = $script:Token }
    $caps = @($bearer.Json.capabilities)
    return ($bearer.Status -eq 200 -and $bearer.Json.ok -eq $true -and
            ($caps -contains 'screen') -and ($caps -contains 'exec') -and ($caps -contains 'upload') -and
            $bearer.Json.limits.max_upload_bytes -eq (2 * 1024 * 1024) -and
            $header.Status -eq 200 -and $header.Json.ok -eq $true)
  }

  Check 'method and route validation' {
    $postHealth = Invoke-Agent -Method POST -Path '/health'
    $getExec = Invoke-Agent -Method GET -Path '/exec'
    $missing = Invoke-Agent -Method GET -Path '/nope'
    return ($postHealth.Status -eq 405 -and (Get-ErrorCode $postHealth) -eq 'METHOD_NOT_ALLOWED' -and
            $postHealth.Headers['allow'] -eq 'GET' -and $getExec.Status -eq 405 -and
            $missing.Status -eq 404 -and (Get-ErrorCode $missing) -eq 'NOT_FOUND')
  }

  # ---- /exec ---------------------------------------------------------------
  $workdir = Join-Path $script:Root 'work dir'
  New-Item -ItemType Directory -Path $workdir -Force | Out-Null

  Check 'exec runs a direct process and captures stdout/stderr/cwd' {
    $r = Invoke-Exec -Command 'cmd.exe' -Arguments @('/d', '/c', 'cd & echo out-line & echo err-line 1>&2') -Cwd $workdir
    return ($r.Status -eq 200 -and $r.Json.ok -eq $true -and $r.Json.exit_code -eq 0 -and
            $r.Json.timed_out -eq $false -and
            $r.Json.stdout -match [regex]::Escape($workdir) -and $r.Json.stdout -match 'out-line' -and
            $r.Json.stderr -match 'err-line')
  }

  Check 'exec passes argv verbatim (spaces, quotes, backslashes, unicode)' {
    $helper = Join-Path $script:Root 'argdump.ps1'
    $helperSource = @'
$utf8 = New-Object System.Text.UTF8Encoding($false)
$out = [Console]::OpenStandardOutput()
$json = ConvertTo-Json -InputObject @($args) -Compress
$bytes = $utf8.GetBytes($json)
$out.Write($bytes, 0, $bytes.Length)
$out.Flush()
'@
    Set-Content -LiteralPath $helper -Value $helperSource -Encoding ASCII
    # Keep this .ps1 pure ASCII: Windows PowerShell 5.1 reads BOM-less files
    # using the ANSI code page. The CJK characters are built from code points.
    $unicodeArg = 'unicode-' + [char]0x4F60 + [char]0x597D
    $expected = @('hello world', 'quote"inside', 'trail\', 'back\slash\\', $unicodeArg)
    $r = Invoke-Exec -Command 'powershell.exe' -Arguments (@('-NoProfile', '-NonInteractive', '-File', $helper) + $expected)
    if ($r.Status -ne 200 -or $r.Json.ok -ne $true) { throw "exec failed: $($r.Text)" }
    # PS 5.1 emits JSON arrays from ConvertFrom-Json as one pipeline object, so
    # collect the elements explicitly.
    $parsed = $r.Json.stdout | ConvertFrom-Json
    $got = @()
    foreach ($item in $parsed) { $got += [string]$item }
    if ($got.Count -ne $expected.Count) { throw "expected $($expected.Count) args, got $($got.Count): $($r.Json.stdout)" }
    for ($i = 0; $i -lt $expected.Count; $i++) {
      if ([string]$got[$i] -ne $expected[$i]) { throw "argument $i mismatch: expected '$($expected[$i])' got '$($got[$i])'" }
    }
    return $true
  }

  Check 'exec reports non-zero exit codes without failing HTTP' {
    $r = Invoke-Exec -Command 'cmd.exe' -Arguments @('/d', '/c', 'exit 7')
    return ($r.Status -eq 200 -and $r.Json.ok -eq $false -and $r.Json.exit_code -eq 7 -and $r.Json.timed_out -eq $false)
  }

  Check 'exec timeout terminates the process' {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $r = Invoke-Exec -Command 'powershell.exe' -Arguments @('-NoProfile', '-NonInteractive', '-Command', 'Start-Sleep -Seconds 10') -TimeoutMs 500
    $sw.Stop()
    return ($r.Status -eq 200 -and $r.Json.ok -eq $false -and $r.Json.timed_out -eq $true -and $sw.ElapsedMilliseconds -lt 7000)
  }

  Check 'exec spawn failure returns structured EXEC_FAILED' {
    $r = Invoke-Exec -Command 'vmbr-definitely-missing-executable-xyz.exe'
    return ($r.Status -eq 500 -and (Get-ErrorCode $r) -eq 'EXEC_FAILED' -and
            $r.Json.ok -eq $false -and $null -ne $r.Json.error.win32_error)
  }

  Check 'exec validates request fields' {
    $badArgs = Invoke-PostJson -Path '/exec' -Text '{"command":"cmd.exe","args":"not-an-array"}'
    $badTimeout = Invoke-PostJson -Path '/exec' -Text '{"command":"cmd.exe","args":["/d","/c","exit 0"],"timeout_ms":-5}'
    $badJson = Invoke-PostJson -Path '/exec' -Text '{not json'
    $badCwd = Invoke-Exec -Command 'cmd.exe' -Arguments @('/d', '/c', 'exit 0') -Cwd (Join-Path $script:Root 'no-such-dir')
    return ($badArgs.Status -eq 400 -and $badArgs.Json.error.code -eq 'INVALID_ARGUMENT' -and
            $badTimeout.Status -eq 400 -and $badJson.Status -eq 400 -and $badJson.Json.error.code -eq 'INVALID_JSON' -and
            $badCwd.Status -eq 400 -and (Get-ErrorCode $badCwd) -eq 'INVALID_ARGUMENT')
  }

  Check 'exec large output is drained, capped at 4 MiB and flagged truncated' {
    # Emit 5 MiB directly from PowerShell (no cmd.exe /c nested-quote rules).
    $r = Invoke-Exec -Command 'powershell.exe' -Arguments @('-NoProfile', '-NonInteractive', '-Command', "[Console]::Out.Write('A' * 5242880)")
    # Windows PowerShell 5.1's ConvertFrom-Json rejects JSON strings above its
    # 2 MB JavaScriptSerializer limit, so verify the 4 MiB response as raw text.
    if ($r.Status -ne 200) { throw "exec failed: status=$($r.Status)" }
    foreach ($needle in @('"exit_code":0', '"ok":true', '"stderr":""', '"stderr_truncated":false', '"stdout_truncated":true', '"timed_out":false')) {
      if (-not $r.Text.Contains($needle)) { throw "missing $needle in large-output response" }
    }
    $captured = [regex]::Match($r.Text, '"stdout":"(A*)"')
    if (-not $captured.Success) { throw 'stdout field not found in large-output response' }
    if ($captured.Groups[1].Length -ne (4 * 1024 * 1024)) { throw "expected 4 MiB stdout, got $($captured.Groups[1].Length) chars" }
    return $true
  }

  # ---- /upload and /download ----------------------------------------------
  $binary = New-Object byte[] 4096
  for ($i = 0; $i -lt $binary.Length; $i++) { $binary[$i] = [byte]($i % 256) }
  $uploadRel = 'sub dir/data.bin'
  $uploadPath = Join-Path (Join-Path $script:Root 'files') 'sub dir\data.bin'

  Check 'upload creates parent directories and preserves binary bytes' {
    $r = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($uploadRel)) -Body $binary
    if ($r.Status -ne 200 -or $r.Json.ok -ne $true) { throw "upload failed: $($r.Text)" }
    if ($r.Json.bytes -ne $binary.Length) { throw "reported bytes $($r.Json.bytes)" }
    if (-not (Test-Path -LiteralPath $uploadPath -PathType Leaf)) { throw "file not created at $uploadPath" }
    $onDisk = [System.IO.File]::ReadAllBytes($uploadPath)
    if ($onDisk.Length -ne $binary.Length) { throw 'on-disk length mismatch' }
    for ($i = 0; $i -lt $binary.Length; $i++) { if ($onDisk[$i] -ne $binary[$i]) { throw "byte mismatch at $i" } }
    return ($r.Json.path -ieq $uploadPath)
  }

  Check 'upload refuses to overwrite by default and overwrites with overwrite=1' {
    $first = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($uploadRel)) -BodyText 'second'
    $still = [System.IO.File]::ReadAllBytes($uploadPath)
    $explicitNo = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($uploadRel) + '&overwrite=0') -BodyText 'third'
    $yes = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($uploadRel) + '&overwrite=1') -BodyText 'replaced'
    $after = [System.IO.File]::ReadAllBytes($uploadPath)
    return ($first.Status -eq 409 -and (Get-ErrorCode $first) -eq 'ALREADY_EXISTS' -and $still.Length -eq $binary.Length -and
            $explicitNo.Status -eq 409 -and $yes.Status -eq 200 -and $yes.Json.ok -eq $true -and $yes.Json.overwritten -eq $true -and
            [Text.Encoding]::UTF8.GetString($after) -eq 'replaced')
  }

  Check 'upload supports absolute paths, empty files and Expect: 100-continue' {
    $absTarget = Join-Path $script:Root 'absolute-upload.txt'
    $abs = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($absTarget)) -BodyText 'absolute-data'
    $emptyRel = 'empty.txt'
    $empty = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($emptyRel)) -Body (New-Object byte[] 0)
    $expectRel = 'expect.txt'
    $expect = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString($expectRel)) -BodyText 'via-100-continue' -ExpectContinue
    $expectPath = Join-Path (Join-Path $script:Root 'files') 'expect.txt'
    return ($abs.Status -eq 200 -and $abs.Json.ok -eq $true -and [IO.File]::ReadAllText($absTarget) -eq 'absolute-data' -and
            $empty.Status -eq 200 -and $empty.Json.bytes -eq 0 -and $empty.Json.path -ieq (Join-Path (Join-Path $script:Root 'files') 'empty.txt') -and
            (Get-Item -LiteralPath (Join-Path (Join-Path $script:Root 'files') 'empty.txt')).Length -eq 0 -and
            $expect.Status -eq 200 -and $expect.Json.ok -eq $true -and (Test-Path -LiteralPath $expectPath) -and
            [IO.File]::ReadAllText($expectPath) -eq 'via-100-continue')
  }

  Check 'upload rejects traversal, missing/invalid paths and bad overwrite values' {
    $interior = Join-Path (Join-Path $script:Root 'files') '..\escape.txt'
    $t1 = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString('..\escape.txt')) -BodyText 'nope'
    $t2 = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString('a/../../escape2.txt')) -BodyText 'nope'
    $missing = Invoke-Agent -Method POST -Path '/upload' -BodyText 'nope'
    $emptyPath = Invoke-Agent -Method POST -Path '/upload?path=' -BodyText 'nope'
    $badOverwrite = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString('x.txt') + '&overwrite=maybe') -BodyText 'nope'
    $reserved = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString('CON')) -BodyText 'nope'
    $escapeFile = Join-Path $script:Root 'escape.txt'
    return ($t1.Status -eq 400 -and (Get-ErrorCode $t1) -eq 'PATH_OUTSIDE_BASE' -and
            $t2.Status -eq 400 -and (Get-ErrorCode $t2) -eq 'PATH_OUTSIDE_BASE' -and
            -not (Test-Path -LiteralPath $escapeFile) -and
            $missing.Status -eq 400 -and (Get-ErrorCode $missing) -eq 'INVALID_ARGUMENT' -and
            $emptyPath.Status -eq 400 -and (Get-ErrorCode $emptyPath) -eq 'INVALID_PATH' -and
            $badOverwrite.Status -eq 400 -and (Get-ErrorCode $badOverwrite) -eq 'INVALID_ARGUMENT' -and
            $reserved.Status -eq 400 -and (Get-ErrorCode $reserved) -eq 'INVALID_PATH')
  }

  Check 'upload and JSON body limits return 413 (Expect: 100-continue path)' {
    $tooBig = New-Object byte[] (2 * 1024 * 1024 + 1)
    $r = Invoke-Agent -Method POST -Path ('/upload?path=' + [uri]::EscapeDataString('too-big.bin')) -Body $tooBig -ExpectContinue
    $jsonBody = '{"command":"cmd.exe","pad":"' + ('x' * (1024 * 1024 + 16)) + '"}'
    $r2 = Invoke-Agent -Method POST -Path '/exec' -BodyText $jsonBody -ExpectContinue
    $tooBigPath = Join-Path (Join-Path $script:Root 'files') 'too-big.bin'
    return ($r.Status -eq 413 -and (Get-ErrorCode $r) -eq 'PAYLOAD_TOO_LARGE' -and -not (Test-Path -LiteralPath $tooBigPath) -and
            $r2.Status -eq 413 -and (Get-ErrorCode $r2) -eq 'PAYLOAD_TOO_LARGE')
  }

  Check 'download returns exact uploaded bytes and structured errors' {
    $ok = Invoke-Agent -Method GET -Path ('/download?path=' + [uri]::EscapeDataString($uploadRel))
    $missing = Invoke-Agent -Method GET -Path ('/download?path=' + [uri]::EscapeDataString('no-such-file.txt'))
    $trav = Invoke-Agent -Method GET -Path ('/download?path=' + [uri]::EscapeDataString('..\outside.txt'))
    $noPath = Invoke-Agent -Method GET -Path '/download'
    if ($ok.Status -ne 200) { throw "download failed: $($ok.Text)" }
    if ($ok.Headers['content-type'] -notmatch '^application/octet-stream') { throw 'wrong content-type' }
    if ($ok.Text -ne 'replaced') { throw "unexpected downloaded body '$($ok.Text)'" }
    return ($missing.Status -eq 404 -and (Get-ErrorCode $missing) -eq 'FILE_NOT_FOUND' -and
            $trav.Status -eq 400 -and (Get-ErrorCode $trav) -eq 'PATH_OUTSIDE_BASE' -and
            $noPath.Status -eq 400 -and (Get-ErrorCode $noPath) -eq 'INVALID_ARGUMENT')
  }

  # ---- /input validation (no real input is injected) -----------------------
  Check 'input rejects malformed events and returns structured unsupported errors' {
    $unknownKey = Invoke-PostJson -Path '/input' -Text '{"kind":"key","key":"definitely_not_a_key"}'
    $unknownCombo = Invoke-PostJson -Path '/input' -Text '{"kind":"combo","combo":"hyper+a"}'
    $sas = Invoke-PostJson -Path '/input' -Text '{"kind":"combo","combo":"ctrl+alt+delete"}'
    $badKind = Invoke-PostJson -Path '/input' -Text '{"kind":"teleport","x":1}'
    $badClick = Invoke-PostJson -Path '/input' -Text '{"kind":"click","x":10}'
    $batch = Invoke-PostJson -Path '/input' -Text '{"events":[{"kind":"move","x":0,"y":0},{"kind":"key","key":"not_a_key"}]}'
    $emptyText = Invoke-PostJson -Path '/input' -Text '{"kind":"text","text":""}'
    return ($unknownKey.Status -eq 422 -and (Get-ErrorCode $unknownKey) -eq 'UNSUPPORTED_INPUT' -and
            $unknownKey.Json.error.kind -eq 'key' -and
            $unknownCombo.Status -eq 422 -and (Get-ErrorCode $unknownCombo) -eq 'UNSUPPORTED_INPUT' -and
            $sas.Status -eq 422 -and $sas.Json.error.unsupported -eq 'secure_attention_sequence' -and
            $badKind.Status -eq 400 -and $badKind.Json.error.code -eq 'INVALID_ARGUMENT' -and
            $badClick.Status -eq 400 -and $emptyText.Status -eq 400 -and
            $batch.Status -eq 422 -and $batch.Json.error.index -eq 1)
  }

  # ---- concurrency ---------------------------------------------------------
  Check 'server handles concurrent connections (health stays fast during slow execs)' {
    $slow = @{ command = 'powershell.exe'; args = @('-NoProfile', '-NonInteractive', '-Command', 'Start-Sleep -Milliseconds 2000; Write-Output concurrent-done'); timeout_ms = 10000 }
    $slowBytes = [Text.Encoding]::UTF8.GetBytes(($slow | ConvertTo-Json -Compress -Depth 5))
    $clients = @()
    try {
      for ($i = 0; $i -lt 3; $i++) {
        $c = New-Object System.Net.Sockets.TcpClient
        $c.Connect('127.0.0.1', $script:Port)
        $req = New-AgentRequestBytes -Method POST -Path '/exec' -Token $script:Token -Body $slowBytes
        $stream = $c.GetStream()
        $stream.Write($req, 0, $req.Length)
        $stream.Flush()
        $clients += $c
      }
      Start-Sleep -Milliseconds 150
      $sw = [System.Diagnostics.Stopwatch]::StartNew()
      $health = Invoke-Agent -Method GET -Path '/health' -Token ''
      $healthMs = $sw.ElapsedMilliseconds
      if ($health.Status -ne 200 -or $health.Json.ok -ne $true) { throw 'health failed during concurrent execs' }
      if ($healthMs -ge 1500) { throw "health took ${healthMs}ms while slow execs were in flight (not concurrent)" }
      foreach ($c in $clients) {
        $r = Read-AgentResponse -Client $c
        if ($r.Status -ne 200 -or $r.Json.ok -ne $true -or $r.Json.stdout.Trim() -ne 'concurrent-done') {
          throw "concurrent exec failed: status=$($r.Status) body=$($r.Text.Substring(0, [Math]::Min(200, $r.Text.Length)))"
        }
      }
      return $true
    } finally {
      foreach ($c in $clients) { try { $c.Close() } catch {} }
    }
  }

  # ---- /screen (+ --screen-test) ------------------------------------------
  Check '/screen returns a valid PNG or an explicit DESKTOP_UNAVAILABLE' {
    $r = Invoke-Agent -Method GET -Path '/screen'
    if ($r.Status -eq 200) {
      if ($r.Headers['content-type'] -notmatch '^image/png') { throw "unexpected content-type '$($r.Headers['content-type'])'" }
      $size = Get-PngSize -Bytes $r.Body
      if ($size.Width -le 0 -or $size.Height -le 0) { throw 'PNG dimensions are not positive' }
      if ([int]$r.Headers['x-vmbr-agent-width'] -ne $size.Width -or [int]$r.Headers['x-vmbr-agent-height'] -ne $size.Height) {
        throw 'PNG header dimensions do not match IHDR'
      }
      $script:ScreenNote = "NOTE  /screen: captured a $($size.Width)x$($size.Height) PNG ($($r.Body.Length) bytes); the interactive desktop is available in this test session."
      $script:ScreenOk = $true
      return $true
    }
    if ($r.Status -eq 503 -and (Get-ErrorCode $r) -eq 'DESKTOP_UNAVAILABLE') {
      $reason = $r.Json.error.reason
      $script:ScreenNote = "SKIP  /screen: DESKTOP_UNAVAILABLE (reason=$reason); no capturable interactive desktop in this session (locked/disconnected). Accepted explicitly."
      $script:ScreenOk = $false
      return $true
    }
    throw "unexpected /screen response: status=$($r.Status) body=$($r.Text.Substring(0, [Math]::Min(200, $r.Text.Length)))"
  }

  Check '--screen-test writes a PNG or exits 3 with DESKTOP_UNAVAILABLE' {
    $target = Join-Path $script:Root 'screen-test.png'
    $output = & $script:Exe --screen-test $target 2>$null
    $code = $LASTEXITCODE
    $text = ($output | Out-String).Trim()
    $json = $null
    try { $json = $text | ConvertFrom-Json } catch { $json = $null }
    if ($code -eq 0) {
      if ($null -eq $json -or $json.ok -ne $true) { throw "--screen-test exit 0 without ok JSON: $text" }
      $bytes = [System.IO.File]::ReadAllBytes($target)
      $size = Get-PngSize -Bytes $bytes
      if ($size.Width -le 0 -or $size.Height -le 0 -or $json.width -ne $size.Width -or $json.height -ne $size.Height) { throw 'screen-test PNG dimensions mismatch' }
      if (-not $script:ScreenOk) { throw '/screen reported DESKTOP_UNAVAILABLE but --screen-test succeeded' }
      return $true
    }
    if ($code -eq 3 -and $null -ne $json -and $json.error.code -eq 'DESKTOP_UNAVAILABLE') {
      if ($script:ScreenOk) { throw '--screen-test reported DESKTOP_UNAVAILABLE but /screen succeeded' }
      return $true
    }
    throw "--screen-test failed unexpectedly: exit=$code output=$text"
  }
} finally {
  foreach ($process in $script:AgentProcesses) { Stop-TestProcess $process }
  for ($attempt = 0; $attempt -lt 5; $attempt++) {
    try {
      if (Test-Path -LiteralPath $script:Root) { Remove-Item -LiteralPath $script:Root -Recurse -Force -ErrorAction Stop }
      break
    } catch { Start-Sleep -Milliseconds 200 }
  }
}

Write-Host ''
if ($script:ScreenNote) { Write-Host $script:ScreenNote }
if ($script:Failures.Count -gt 0) {
  Write-Host "FAILED: $($script:Failures.Count) check(s) failed"
  foreach ($failure in $script:Failures) { Write-Host "  - $failure" }
  exit 1
}
Write-Host 'agent_smoke: all checks passed'
exit 0
