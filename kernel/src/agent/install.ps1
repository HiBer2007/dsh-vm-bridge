# SPDX-License-Identifier: LicenseRef-OIHS-1.2
# Copyright (C) 2026 HiBer2007
#
# Stages vmbr-agent.exe plus its launcher/config/token and registers it to run
# at logon in the current user's interactive session (needed for screen capture
# and input injection). Two registration modes:
#   - Scheduled Task "VMBridge Agent" (default; falls back to Startup on failure)
#   - Startup folder shortcut (use -StartupFolder, or automatic fallback)
#
# The token is never written in plaintext: it is stored DPAPI-encrypted
# (CurrentUser scope) in <InstallDir>\agent.token.dpapi and decrypted only by
# run-agent.ps1 for the same Windows user.
#
# Examples:
#   .\install.ps1 -ExePath .\vmbr-agent.exe -Token <same-token-as-host>
#   .\install.ps1 -Token <token> -StartupFolder
#   .\install.ps1 -ExePath .\vmbr-agent.exe -InstallDir C:\vmbridge-agent -SkipRegistration
#   .\install.ps1 -Unregister
[CmdletBinding()]
param(
  [string]$ExePath = (Join-Path $PSScriptRoot 'vmbr-agent.exe'),
  [string]$InstallDir = (Join-Path $env:ProgramData 'vmbridge-agent'),
  [ValidateRange(1, 65535)][int]$Port = 48231,
  [string]$Bind = '127.0.0.1',
  [string]$Token,
  [string]$BaseDir,
  [ValidateRange(1, 4096)][int]$MaxUploadMb = 64,
  [switch]$StartupFolder,
  [switch]$SkipRegistration,
  [switch]$StartNow,
  [switch]$Unregister
)

$ErrorActionPreference = 'Stop'
$taskName = 'VMBridge Agent'
$shortcutName = 'VMBridge Agent.lnk'
$startupDir = [Environment]::GetFolderPath('Startup')
$shortcutPath = Join-Path $startupDir $shortcutName

if ($Unregister) {
  try {
    $existing = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    if ($existing) {
      Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
      Write-Host "Removed scheduled task '$taskName'."
    }
  } catch {
    Write-Warning "Could not remove scheduled task '$taskName': $($_.Exception.Message)"
  }
  if (Test-Path -LiteralPath $shortcutPath) {
    Remove-Item -LiteralPath $shortcutPath -Force
    Write-Host "Removed Startup shortcut '$shortcutPath'."
  }
  Write-Host "Staged files under '$InstallDir' were left in place; delete that directory manually if desired."
  exit 0
}

# ---- validate inputs -------------------------------------------------------
if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
  throw "vmbr-agent.exe not found at '$ExePath'. Pass -ExePath <path-to-vmbr-agent.exe>."
}
$ExePath = (Resolve-Path -LiteralPath $ExePath).Path

if ($Bind -ieq 'localhost') { $Bind = '127.0.0.1' }
$parsedAddress = $null
if (-not [System.Net.IPAddress]::TryParse($Bind, [ref]$parsedAddress) -or
    $parsedAddress.AddressFamily -ne [System.Net.Sockets.AddressFamily]::InterNetwork) {
  throw "-Bind must be an IPv4 address such as 127.0.0.1 or 0.0.0.0 (got '$Bind')."
}
$Bind = $parsedAddress.IPAddressToString
if ($Bind -ne '127.0.0.1') {
  Write-Warning "Binding to $Bind exposes the agent beyond loopback. Use a host firewall rule that allows only the hypervisor host, and keep a strong token."
}

$generatedToken = $false
if ([string]::IsNullOrEmpty($Token)) {
  $bytes = New-Object byte[] 32
  $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
  try { $rng.GetBytes($bytes) } finally { $rng.Dispose() }
  $Token = -join ($bytes | ForEach-Object { $_.ToString('x2') })
  $generatedToken = $true
}
if ($Token -match '[\r\n]') {
  throw 'The token must not contain newline characters.'
}

# Load DPAPI (Windows PowerShell 5.1 ships it in System.Security).
try { Add-Type -AssemblyName System.Security -ErrorAction Stop } catch {}
if (-not ('System.Security.Cryptography.ProtectedData' -as [type])) {
  try { Add-Type -AssemblyName System.Security.Cryptography.ProtectedData -ErrorAction Stop } catch {}
}
if (-not ('System.Security.Cryptography.ProtectedData' -as [type])) {
  throw 'System.Security.Cryptography.ProtectedData is not available in this PowerShell.'
}

# ---- create/install directory and stage files ------------------------------
if (-not (Test-Path -LiteralPath $InstallDir)) {
  New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
}
$InstallDir = (Resolve-Path -LiteralPath $InstallDir).Path
if ([string]::IsNullOrEmpty($BaseDir)) { $BaseDir = Join-Path $InstallDir 'files' }
if (-not [System.IO.Path]::IsPathRooted($BaseDir)) {
  $BaseDir = Join-Path $InstallDir $BaseDir
}
if (-not (Test-Path -LiteralPath $BaseDir)) {
  New-Item -ItemType Directory -Path $BaseDir -Force | Out-Null
}
$BaseDir = (Resolve-Path -LiteralPath $BaseDir).Path

$targetExe = Join-Path $InstallDir 'vmbr-agent.exe'
if ($ExePath -ine $targetExe) {
  Copy-Item -LiteralPath $ExePath -Destination $targetExe -Force
}
foreach ($extra in @('run-agent.ps1', 'install.ps1', 'README.md')) {
  $source = Join-Path $PSScriptRoot $extra
  $destination = Join-Path $InstallDir $extra
  if ((Test-Path -LiteralPath $source -PathType Leaf) -and ($source -ine $destination)) {
    Copy-Item -LiteralPath $source -Destination $destination -Force
  }
}

# ---- write config (no secrets) and DPAPI-protected token -------------------
$config = [ordered]@{
  bind        = $Bind
  port        = $Port
  baseDir     = $BaseDir
  maxUploadMb = $MaxUploadMb
}
$configPath = Join-Path $InstallDir 'agent.config.json'
[System.IO.File]::WriteAllText($configPath, ($config | ConvertTo-Json), (New-Object System.Text.UTF8Encoding($false)))

$entropy = [Text.Encoding]::UTF8.GetBytes('vmbridge-agent-token-v1')
$plainBytes = [Text.Encoding]::UTF8.GetBytes($Token)
try {
  $protectedBytes = [System.Security.Cryptography.ProtectedData]::Protect(
    $plainBytes, $entropy, [System.Security.Cryptography.DataProtectionScope]::CurrentUser)
} finally {
  [Array]::Clear($plainBytes, 0, $plainBytes.Length)
}
$tokenPath = Join-Path $InstallDir 'agent.token.dpapi'
[System.IO.File]::WriteAllBytes($tokenPath, $protectedBytes)

# ---- register at logon -----------------------------------------------------
$mode = 'None'
if (-not $SkipRegistration) {
  $launcher = Join-Path $InstallDir 'run-agent.ps1'
  $launcherArguments = '-NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "' + $launcher + '"'
  $registeredTask = $false
  if (-not $StartupFolder) {
    try {
      $userId = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
      $action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $launcherArguments
      $trigger = New-ScheduledTaskTrigger -AtLogOn -User $userId
      $principal = New-ScheduledTaskPrincipal -UserId $userId -LogonType Interactive -RunLevel Limited
      $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
        -MultipleInstances IgnoreNew -ExecutionTimeLimit ([TimeSpan]::Zero)
      Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $trigger -Principal $principal `
        -Settings $settings -Description 'vmbridge guest agent (HTTP JSON: screenshot, input, exec, files)' -Force | Out-Null
      $registeredTask = $true
      $mode = 'ScheduledTask'
      if (Test-Path -LiteralPath $shortcutPath) { Remove-Item -LiteralPath $shortcutPath -Force }
    } catch {
      Write-Warning "Scheduled task registration failed ($($_.Exception.Message)); falling back to the Startup folder. Re-run elevated to use Task Scheduler."
    }
  }
  if (-not $registeredTask) {
    $shell = New-Object -ComObject WScript.Shell
    $shortcut = $shell.CreateShortcut($shortcutPath)
    $shortcut.TargetPath = 'powershell.exe'
    $shortcut.Arguments = $launcherArguments
    $shortcut.WorkingDirectory = $InstallDir
    $shortcut.WindowStyle = 7
    $shortcut.Description = 'vmbridge guest agent'
    $shortcut.Save()
    $mode = 'StartupFolder'
  }
  if ($StartNow) {
    if ($mode -eq 'ScheduledTask') {
      Start-ScheduledTask -TaskName $taskName
    } else {
      Start-Process -FilePath 'powershell.exe' -ArgumentList $launcherArguments -WindowStyle Hidden
    }
  }
}

# ---- summary ---------------------------------------------------------------
Write-Host ''
Write-Host "vmbr-agent staged in: $InstallDir"
Write-Host "  executable : $targetExe"
Write-Host "  config     : $configPath (bind=$Bind port=$Port baseDir=$BaseDir maxUploadMb=$MaxUploadMb)"
Write-Host "  token      : $tokenPath (DPAPI, CurrentUser scope)"
switch ($mode) {
  'ScheduledTask' {
    Write-Host "  autostart  : scheduled task '$taskName' at logon of $([System.Security.Principal.WindowsIdentity]::GetCurrent().Name) (interactive, limited)"
    Write-Host "               start now with: Start-ScheduledTask -TaskName '$taskName'"
  }
  'StartupFolder' {
    Write-Host "  autostart  : Startup shortcut '$shortcutPath'"
    Write-Host "               start now with: powershell -NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $InstallDir 'run-agent.ps1')`""
  }
  default {
    Write-Host '  autostart  : not registered (-SkipRegistration)'
    Write-Host "               start with: powershell -NoProfile -ExecutionPolicy Bypass -File `"$(Join-Path $InstallDir 'run-agent.ps1')`""
  }
}
if ($generatedToken) {
  Write-Host ''
  Write-Host 'Generated agent token (copy it to the host now; it is only stored encrypted for this Windows user):'
  Write-Host "  $Token"
}
Write-Host ''
Write-Host 'The agent must run in the logged-on interactive session for /screen and /input to reach the desktop.'
Write-Host 'Configure the same token and http://<guest-ip-or-forwarded-port> on the vmbridge host side; read README.md for API and preset-image steps.'
exit 0
