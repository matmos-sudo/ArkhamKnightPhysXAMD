#requires -Version 5.1
<#
.SYNOPSIS
  Uninstalls Batman: Arkham Knight PhysX & GameWorks Unlock and restores vanilla files.

.PARAMETER GameDir
  Optional path to the Batman: Arkham Knight install folder.

.PARAMETER RemoveLoader
  Also remove dinput8.dll if it matches the bundled Ultimate ASI Loader and no other .asi plugins remain.

.PARAMETER RestoreOriginsGuard
  Restore the backed-up Arkham Origins PhysXUpdateLoader registry entry (requires Administrator).

.PARAMETER DryRun
  Print all planned actions without modifying any files or registry keys.
#>
param(
    [string]$GameDir = '',
    [switch]$RemoveLoader,
    [switch]$RestoreOriginsGuard,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'KnightPhysX.Common.ps1')

Write-Output '============================================================================'
Write-Output (" Batman: Arkham Knight PhysX & GameWorks Unlock {0} - Uninstaller" -f $script:ReleaseVersion)
if ($DryRun) {
    Write-Output ' [DRY-RUN MODE - NO FILES OR REGISTRY KEYS WILL BE MODIFIED]'
}
Write-Output '============================================================================'
Write-Output ''

if (-not (Test-GameNotRunning)) {
    Write-StatusLine 'FAIL' 'BatmanAK.exe is currently running. Close the game before uninstalling.'
    exit 1
}

$backupDir = Join-Path $script:ReleaseRoot 'backup'
$manifestPath = Join-Path $backupDir 'install_manifest.json'
$manifest = $null
if (Test-Path -LiteralPath $manifestPath -PathType Leaf) {
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
}

$gameRoot = ''
if (-not [string]::IsNullOrWhiteSpace($GameDir)) {
    $gameInfo = Find-KnightDirectory $GameDir
    if ($gameInfo) { $gameRoot = $gameInfo.Path }
} elseif ($manifest -and -not [string]::IsNullOrWhiteSpace($manifest.GameDir)) {
    $gameRoot = [string]$manifest.GameDir
} else {
    $gameInfo = Find-KnightDirectory ''
    if ($gameInfo) { $gameRoot = $gameInfo.Path }
}

if ([string]::IsNullOrWhiteSpace($gameRoot) -or -not (Test-Path -LiteralPath (Join-Path $gameRoot 'Binaries\Win64\BatmanAK.exe') -PathType Leaf)) {
    Write-StatusLine 'FAIL' 'Batman: Arkham Knight installation not found. Pass -GameDir "<path>\Batman Arkham Knight".'
    exit 1
}

$binDir = Join-Path $gameRoot 'Binaries\Win64'
$pluginsDir = Join-Path $binDir 'plugins'
$bmEnginePath = Join-Path $gameRoot 'BMGame\Config\BmEngine.ini'
$bmSysPath = Join-Path $gameRoot 'BMGame\Config\BmSystemSettings.ini'

$restoreMap = @{
    'BmEngine.ini'         = $bmEnginePath
    'BmSystemSettings.ini' = $bmSysPath
    'nvcuda.dll'           = (Join-Path $binDir 'nvcuda.dll')
    'nvapi64.dll'          = (Join-Path $binDir 'nvapi64.dll')
    'dinput8.dll'          = (Join-Path $binDir 'dinput8.dll')
}

$removeFiles = @(
    (Join-Path $binDir 'nvcuda.dll'),
    (Join-Path $binDir 'nvapi64.dll'),
    (Join-Path $pluginsDir 'ArkhamKnightPhysXUnlock.asi'),
    (Join-Path $pluginsDir 'ArkhamKnightPhysXUnlock.ini'),
    (Join-Path $binDir 'ArkhamKnightPhysXUnlock.log'),
    (Join-Path $binDir 'nvapi_shim.log')
)

foreach ($rf in $removeFiles) {
    if (Test-Path -LiteralPath $rf -PathType Leaf) {
        if ($DryRun) {
            Write-StatusLine 'INFO' ("Would remove: {0}" -f $rf)
        } else {
            Remove-Item -LiteralPath $rf -Force
            Write-StatusLine 'PASS' ("Removed: {0}" -f $rf)
        }
    }
}

if ($manifest -and $manifest.Files) {
    foreach ($key in $restoreMap.Keys) {
        $entry = $manifest.Files.$key
        if ($entry -and $entry.ExistedBefore -and $entry.BackupRelPath) {
            $backupFile = Join-Path $backupDir $entry.BackupRelPath
            $destFile = $restoreMap[$key]
            if (Test-Path -LiteralPath $backupFile -PathType Leaf) {
                if ($DryRun) {
                    Write-StatusLine 'INFO' ("Would restore {0} from {1}" -f $destFile, $backupFile)
                } else {
                    Copy-Item -LiteralPath $backupFile -Destination $destFile -Force
                    Write-StatusLine 'PASS' ("Restored: {0}" -f $destFile)
                }
            }
        }
    }
}

$dinputPath = Join-Path $binDir 'dinput8.dll'
$installedLoaderByUs = ($manifest -and [bool]$manifest.InstalledLoader)
if (($installedLoaderByUs -or $RemoveLoader) -and (Test-Path -LiteralPath $dinputPath -PathType Leaf)) {
    $dinputHash = Get-Sha256 $dinputPath
    $otherAsi = @()
    if (Test-Path -LiteralPath $pluginsDir -PathType Container) {
        $otherAsi = @(Get-ChildItem -LiteralPath $pluginsDir -Filter '*.asi' -File -ErrorAction SilentlyContinue)
    }
    if ($dinputHash -eq $script:LoaderSha256 -and $otherAsi.Count -eq 0) {
        if ($DryRun) {
            Write-StatusLine 'INFO' ("Would remove bundled dinput8.dll: {0}" -f $dinputPath)
        } else {
            Remove-Item -LiteralPath $dinputPath -Force
            Write-StatusLine 'PASS' 'Removed bundled dinput8.dll.'
        }
    } else {
        Write-StatusLine 'INFO' 'Preserved dinput8.dll (third-party loader or other .asi plugins present).'
    }
}

if (Test-Path -LiteralPath $pluginsDir -PathType Container) {
    $remaining = @(Get-ChildItem -LiteralPath $pluginsDir -Force -ErrorAction SilentlyContinue)
    if ($remaining.Count -eq 0) {
        if ($DryRun) {
            Write-StatusLine 'INFO' ("Would remove empty plugins folder: {0}" -f $pluginsDir)
        } else {
            Remove-Item -LiteralPath $pluginsDir -Force
            Write-StatusLine 'PASS' 'Removed empty plugins folder.'
        }
    }
}

if ($RestoreOriginsGuard) {
    $regBackup = Join-Path $backupDir 'origins_physx_guard.reg'
    if (Test-Path -LiteralPath $regBackup -PathType Leaf) {
        if ($DryRun) {
            Write-StatusLine 'INFO' ("Would import registry backup: {0}" -f $regBackup)
        } else {
            $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
            if (-not $isAdmin) {
                Write-StatusLine 'FAIL' '-RestoreOriginsGuard requires an elevated Administrator PowerShell/Command Prompt.'
                exit 1
            }
            & reg.exe import $regBackup | Out-Null
            Write-StatusLine 'PASS' 'Restored Arkham Origins PhysXUpdateLoader registry entry.'
        }
    } else {
        Write-StatusLine 'INFO' 'No origins_physx_guard.reg backup found.'
    }
}

Write-Output ''
Write-Output 'Uninstall complete.'
exit 0
