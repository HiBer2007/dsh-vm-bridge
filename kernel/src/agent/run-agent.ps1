# SPDX-License-Identifier: LicenseRef-OIHS-1.2
# Copyright (C) 2026 HiBer2007
#
# Launcher for the vmbridge guest agent. Reads the staged configuration,
# decrypts the per-user DPAPI-protected token, and runs vmbr-agent in the
# foreground of the current interactive session. Invoked by the "VMBridge Agent"
# scheduled task or the Startup folder shortcut created by install.ps1.
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$configPath = Join-Path $root 'agent.config.json'
$tokenPath = Join-Path $root 'agent.token.dpapi'
$exePath = Join-Path $root 'vmbr-agent.exe'
foreach ($required in @($configPath, $tokenPath, $exePath)) {
  if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
    throw "Missing agent file: $required"
  }
}

try { Add-Type -AssemblyName System.Security -ErrorAction Stop } catch {}
if (-not ('System.Security.Cryptography.ProtectedData' -as [type])) {
  try { Add-Type -AssemblyName System.Security.Cryptography.ProtectedData -ErrorAction Stop } catch {}
}
if (-not ('System.Security.Cryptography.ProtectedData' -as [type])) {
  throw 'System.Security.Cryptography.ProtectedData is not available in this PowerShell.'
}

$config = Get-Content -LiteralPath $configPath -Raw -Encoding UTF8 | ConvertFrom-Json
$entropy = [Text.Encoding]::UTF8.GetBytes('vmbridge-agent-token-v1')
$protectedBytes = [IO.File]::ReadAllBytes($tokenPath)
$plainBytes = [Security.Cryptography.ProtectedData]::Unprotect(
  $protectedBytes, $entropy, [Security.Cryptography.DataProtectionScope]::CurrentUser)
$token = [Text.Encoding]::UTF8.GetString($plainBytes)
[Array]::Clear($plainBytes, 0, $plainBytes.Length)
if ([string]::IsNullOrEmpty($token)) { throw 'The stored agent token is empty.' }

# Only pass the token through the environment, never on the command line.
$env:VMBRIDGE_AGENT_TOKEN = $token
$agentArgs = @(
  '--bind', [string]$config.bind,
  '--port', [string]$config.port,
  '--base-dir', [string]$config.baseDir,
  '--max-upload-mb', [string]$config.maxUploadMb
)

$logDir = Join-Path $root 'logs'
New-Item -ItemType Directory -Path $logDir -Force | Out-Null
$logPath = Join-Path $logDir 'agent.log'
# Stay in the foreground so the scheduled task tracks the agent lifetime and
# the session keeps it on the interactive desktop.
& $exePath @agentArgs *>> $logPath
exit $LASTEXITCODE
