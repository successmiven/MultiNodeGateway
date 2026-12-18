<#
.SYNOPSIS
    Makes PowerShell 7 (pwsh) the default for the bare name `powershell` on Windows.

.DESCRIPTION
    Why a shim is needed:
      * Windows resolves `powershell` to C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe (v5.1).
      * That directory is owned by NT SERVICE\TrustedInstaller and CANNOT be safely replaced
        (Windows servicing would revert it and it can break components).
      * The MACHINE PATH is always searched before the USER PATH, so a shim placed in a
        user-only directory (e.g. %LOCALAPPDATA%\Microsoft\WindowsApps) is permanently
        shadowed and has NO effect.
      * HKCU\...\App Paths is only consulted by ShellExecute/CreateProcess, not by the
        PATH search that `cmd`, `where`, and PowerShell's Get-Command use.

    Therefore the only reliable, reversible fix is to PREPEND a shim directory to the
    MACHINE PATH so it is found before System32\WindowsPowerShell\v1.0.

    This script:
      1. Creates a shim directory (default C:\Program Files\PowerShellShim).
      2. Writes powershell.cmd and powershell.bat there, forwarding all arguments to pwsh.exe.
      3. Prepends that directory to the machine PATH (HKLM), if not already present.
      4. Records the original machine PATH in a backup file for one-command rollback.

    Run -Revert to restore the original machine PATH and remove the shim.

.PARAMETER ShimDir
    Directory to hold the shim. Default: C:\Program Files\PowerShellShim

.PARAMETER Revert
    Undo everything: restores machine PATH from the backup and deletes the shim directory.

.PARAMETER PwshPath
    Explicit path to pwsh.exe. Auto-detected if omitted.

.EXAMPLE
    # Run in an ELEVATED PowerShell 7 session:
    pwsh -File .\Set-PowerShell7AsDefault.ps1

.EXAMPLE
    # Undo:
    pwsh -File .\Set-PowerShell7AsDefault.ps1 -Revert

.NOTES
    Requires an ELEVATED (Run as Administrator) session. This script verifies that and
    refuses to run otherwise, so it cannot half-apply a broken PATH.
#>

[CmdletBinding()]
param(
    [string]$ShimDir = 'C:\Program Files\PowerShellShim',
    [string]$PwshPath,
    [switch]$Revert
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$BackupFile = Join-Path $env:ProgramData 'PowerShell7Default_machinePath.bak'
$RegKey     = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment'

function Assert-Elevated {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($id)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "This script must run ELEVATED. Open PowerShell 7 'as Administrator' and re-run.`n(Current user: $($id.Name) — not elevated.)"
    }
}

function Get-MachinePath {
    (Get-ItemProperty -Path $RegKey -Name Path).Path
}

function Set-MachinePath {
    param([Parameter(Mandatory)][string]$Value)
    # Preserve as REG_EXPAND_SZ so entries like %SystemRoot% keep working.
    Set-ItemProperty -Path $RegKey -Name Path -Value $Value -Type ExpandString
}

function Split-PathEntries {
    param([string]$PathValue)
    $PathValue -split ';' | Where-Object { $_ -ne '' }
}

Assert-Elevated

# ---------------------------------------------------------------- REVERT MODE
if ($Revert) {
    Write-Host '=== Reverting to the original machine PATH ===' -ForegroundColor Cyan

    if (-not (Test-Path -LiteralPath $BackupFile)) {
        throw "Backup file not found: $BackupFile`nCannot revert safely. Remove the shim entry from the machine PATH manually."
    }

    $original = (Get-Content -LiteralPath $BackupFile -Raw).Trim()
    Set-MachinePath -Value $original
    Write-Host "Machine PATH restored from backup." -ForegroundColor Green

    if (Test-Path -LiteralPath $ShimDir) {
        Remove-Item -LiteralPath $ShimDir -Recurse -Force
        Write-Host "Removed shim directory: $ShimDir" -ForegroundColor Green
    }

    Write-Host "`nRevert complete. Open a NEW terminal to pick up the change." -ForegroundColor Yellow
    return
}

# ---------------------------------------------------------------- INSTALL MODE
Write-Host '=== Making PowerShell 7 the default for `powershell` ===' -ForegroundColor Cyan

# 1. Locate pwsh.exe
if (-not $PwshPath) {
    $cmd = Get-Command pwsh.exe -ErrorAction SilentlyContinue
    if (-not $cmd) { throw 'pwsh.exe not found on PATH. Install PowerShell 7 first.' }
    $PwshPath = $cmd.Source
}
if (-not (Test-Path -LiteralPath $PwshPath)) { throw "pwsh.exe not found at: $PwshPath" }

$ver = & $PwshPath -NoProfile -Command '$PSVersionTable.PSVersion.ToString()'
Write-Host "Found pwsh.exe : $PwshPath (version $ver)" -ForegroundColor Gray

# 2. Refuse if the shim dir would collide with a real file
if ((Test-Path -LiteralPath $ShimDir) -and -not (Test-Path -LiteralPath $ShimDir -PathType Container)) {
    throw "Path exists and is not a directory: $ShimDir"
}

# 3. Back up the original machine PATH once
if (-not (Test-Path -LiteralPath $BackupFile)) {
    $orig = Get-MachinePath
    Set-Content -LiteralPath $BackupFile -Value $orig -Encoding UTF8 -NoNewline
    Write-Host "Backed up original machine PATH -> $BackupFile" -ForegroundColor Gray
} else {
    Write-Host "Backup already exists, keeping the earliest one: $BackupFile" -ForegroundColor Gray
}

# 4. Create shim dir + forwarders
New-Item -ItemType Directory -Path $ShimDir -Force | Out-Null

# A .cmd forwarder. Quoting note: %* re-expands arguments as given by the caller.
$cmdShim = @"
@echo off
rem --- PowerShell 7 shim: forwards `powershell` calls to pwsh.exe ---
rem Generated by Set-PowerShell7AsDefault.ps1
"$PwshPath" %*
"@

# Same for .bat (some tooling prefers .bat over .cmd via PATHEXT order).
Set-Content -LiteralPath (Join-Path $ShimDir 'powershell.cmd') -Value $cmdShim -Encoding ASCII
Copy-Item -LiteralPath (Join-Path $ShimDir 'powershell.cmd') -Destination (Join-Path $ShimDir 'powershell.bat') -Force

Write-Host "Created shim: $ShimDir\powershell.cmd / .bat" -ForegroundColor Green
Write-Host "  -> forwards to: $PwshPath" -ForegroundColor Gray

# 5. Prepend to machine PATH
$current = Get-MachinePath
$entries = Split-PathEntries -PathValue $current

# Detect an existing equivalent entry (case/space-insensitive, trailing-slash-insensitive)
$normalize = { param($s) $s.Trim().TrimEnd('\').ToLowerInvariant() }
$shimNorm  = & $normalize $ShimDir
$already   = $entries | Where-Object { (& $normalize $_) -eq $shimNorm }

# Detect a stale shim entry under a different path (e.g. re-run with -ShimDir changed)
$stale = $entries | Where-Object {
    $n = & $normalize $_
    $n -ne $shimNorm -and $n -match 'powershellshim'
}

if ($stale) {
    Write-Host "Removing stale shim entries: $($stale -join ', ')" -ForegroundColor Yellow
    $entries = $entries | Where-Object { $stale -notcontains $_ }
}

if ($already -and -not $stale) {
    Write-Host 'Shim directory already leads the machine PATH; nothing to change.' -ForegroundColor Yellow
} else {
    $newEntries = @($ShimDir) + $entries
    $newPath = ($newEntries -join ';')
    Set-MachinePath -Value $newPath
    Write-Host "Prepended shim directory to the MACHINE PATH." -ForegroundColor Green
}

# 6. Broadcast WM_SETTINGCHANGE so already-running apps refresh
$sig = @'
using System;
using System.Runtime.InteropServices;
public class EnvBroadcast {
    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern IntPtr SendMessageTimeout(IntPtr hWnd, uint Msg, UIntPtr wParam,
        string lParam, uint fuFlags, uint uTimeout, out UIntPtr lpdwResult);
}
'@
try {
    Add-Type -TypeDefinition $sig -ErrorAction Stop
    $HWND_BROADCAST = [IntPtr]0xffff
    $WM_SETTINGCHANGE = 0x1a
    $res = [UIntPtr]::Zero
    [void][EnvBroadcast]::SendMessageTimeout($HWND_BROADCAST, $WM_SETTINGCHANGE, [UIntPtr]::Zero,
        'Environment', 2, 5000, [ref]$res)
    Write-Host 'Broadcast environment change.' -ForegroundColor Gray
} catch {
    Write-Host "Could not broadcast env change (harmless; new terminals still work): $($_.Exception.Message)" -ForegroundColor DarkYellow
}

# 7. Report
Write-Host "`n=== Done ===" -ForegroundColor Cyan
Write-Host "Open a NEW terminal, then verify with:" -ForegroundColor Yellow
Write-Host "    where.exe powershell" -ForegroundColor White
Write-Host "    powershell -NoProfile -Command `$PSVersionTable.PSVersion" -ForegroundColor White
Write-Host "`nTo undo:  pwsh -File `"$PSCommandPath`" -Revert" -ForegroundColor Yellow
