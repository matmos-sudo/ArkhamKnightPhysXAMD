#requires -Version 5.1
<#
.SYNOPSIS
  Installs Batman: Arkham Knight PhysX & GameWorks Unlock.

.PARAMETER GameDir
  Optional path to the Batman: Arkham Knight install folder.

.PARAMETER Profile
  Configuration profile to install: default, safe, or diagnostic.

.PARAMETER GuardOrigins
  Sets Arkham Origins PhysXUpdateLoader Enabled=0 (requires Administrator).

.PARAMETER Force
  Bypass non-process environment check failures.

.PARAMETER DryRun
  Print all planned actions without modifying any files or registry keys.
#>
param(
    [string]$GameDir = '',
    [ValidateSet('default', 'safe', 'diagnostic')]
    [string]$Profile = 'default',
    [switch]$GuardOrigins,
    [switch]$Force,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'KnightPhysX.Common.ps1')

Write-Output '============================================================================'
Write-Output (" Batman: Arkham Knight PhysX & GameWorks Unlock {0} - Installer" -f $script:ReleaseVersion)
if ($DryRun) {
    Write-Output ' [DRY-RUN MODE - NO FILES OR REGISTRY KEYS WILL BE MODIFIED]'
}
Write-Output '============================================================================'
Write-Output ''

if (-not (Test-GameNotRunning)) {
    Write-StatusLine 'FAIL' 'BatmanAK.exe is currently running. Close the game before installing.'
    exit 1
}

$gameInfo = Find-KnightDirectory $GameDir
if (-not $gameInfo) {
    Write-StatusLine 'FAIL' 'Batman: Arkham Knight installation not found. Pass -GameDir "<path>\Batman Arkham Knight".'
    exit 1
}

if (-not $Force) {
    $checks = Invoke-EnvironmentChecks $gameInfo
    $fails = @($checks | Where-Object { $_.Status -eq 'FAIL' })
    if ($fails.Count -gt 0) {
        foreach ($f in $fails) {
            Write-StatusLine 'FAIL' ("{0} | {1}: {2}" -f $f.Category, $f.Name, $f.Detail)
        }
        Write-StatusLine 'FAIL' 'Environment checks failed. Resolve [FAIL] items or pass -Force to override.'
        exit 1
    }
}

$profileFileMap = @{
    'default'    = 'default.ini'
    'safe'       = 'safe-deferred-free.ini'
    'diagnostic' = 'diagnostic.ini'
}

$kitLoader   = Join-Path $script:ReleaseRoot 'loader\dinput8.dll'
$kitZluda    = Join-Path $script:ReleaseRoot 'zluda\nvcuda.dll'
$kitNvapi    = Join-Path $script:ReleaseRoot 'nvapi64.dll'
$kitAsi      = Join-Path $script:ReleaseRoot 'ArkhamKnightPhysXUnlock.asi'
$kitProfile  = Join-Path $script:ReleaseRoot ("profiles\{0}" -f $profileFileMap[$Profile])

$kitPayloads = @(
    @{ Name = 'loader\dinput8.dll'; Path = $kitLoader; ExpectedHash = $script:LoaderSha256 },
    @{ Name = 'zluda\nvcuda.dll'; Path = $kitZluda; ExpectedHash = $script:ZludaSha256 },
    @{ Name = 'nvapi64.dll'; Path = $kitNvapi; ExpectedHash = $script:NvapiSha256 },
    @{ Name = 'ArkhamKnightPhysXUnlock.asi'; Path = $kitAsi; ExpectedHash = $script:AsiSha256 }
)

foreach ($p in $kitPayloads) {
    if (-not (Test-Path -LiteralPath $p.Path -PathType Leaf)) {
        Write-StatusLine 'FAIL' ("Missing kit payload: {0}" -f $p.Name)
        exit 1
    }
    $actualHash = Get-Sha256 $p.Path
    if ($actualHash -ne $p.ExpectedHash) {
        Write-StatusLine 'FAIL' ("SHA-256 mismatch for {0}. Expected {1}, got {2}" -f $p.Name, $p.ExpectedHash, $actualHash)
        exit 1
    }
}

if (-not (Test-Path -LiteralPath $kitProfile -PathType Leaf)) {
    Write-StatusLine 'FAIL' ("Missing profile file: {0}" -f $kitProfile)
    exit 1
}

$gameRoot = $gameInfo.Path
$binDir = Join-Path $gameRoot 'Binaries\Win64'
$pluginsDir = Join-Path $binDir 'plugins'
$backupDir = Join-Path $script:ReleaseRoot 'backup'
$manifestPath = Join-Path $backupDir 'install_manifest.json'

$bmEnginePath = Join-Path $gameRoot 'BMGame\Config\BmEngine.ini'
$bmSysPath = Join-Path $gameRoot 'BMGame\Config\BmSystemSettings.ini'

$destDinput = Join-Path $binDir 'dinput8.dll'
$destNvcuda = Join-Path $binDir 'nvcuda.dll'
$destNvapi = Join-Path $binDir 'nvapi64.dll'
$destAsi = Join-Path $pluginsDir 'ArkhamKnightPhysXUnlock.asi'
$destIni = Join-Path $pluginsDir 'ArkhamKnightPhysXUnlock.ini'

$dinputExisted = Test-Path -LiteralPath $destDinput -PathType Leaf
$installLoader = (-not $dinputExisted)

$backupTargets = @(
    @{ Key = 'BmEngine.ini'; Source = $bmEnginePath; BackupRel = 'BmEngine.ini' },
    @{ Key = 'BmSystemSettings.ini'; Source = $bmSysPath; BackupRel = 'BmSystemSettings.ini' },
    @{ Key = 'nvcuda.dll'; Source = $destNvcuda; BackupRel = 'nvcuda.dll' },
    @{ Key = 'nvapi64.dll'; Source = $destNvapi; BackupRel = 'nvapi64.dll' },
    @{ Key = 'dinput8.dll'; Source = $destDinput; BackupRel = 'dinput8.dll' }
)

if ($DryRun) {
    Write-StatusLine 'INFO' ("Target game ({0}): {1}" -f $gameInfo.Storefront, $gameRoot)
    Write-StatusLine 'INFO' ("Profile: {0} ({1})" -f $Profile, $profileFileMap[$Profile])
    Write-StatusLine 'INFO' ("Would create/preserve vanilla backup in: {0}" -f $backupDir)
    if ($installLoader) {
        Write-StatusLine 'INFO' ("Would copy loader\dinput8.dll -> {0}" -f $destDinput)
    } else {
        Write-StatusLine 'INFO' ("Existing dinput8.dll detected at {0}; would preserve it." -f $destDinput)
    }
    Write-StatusLine 'INFO' ("Would copy zluda\nvcuda.dll -> {0}" -f $destNvcuda)
    Write-StatusLine 'INFO' ("Would copy nvapi64.dll -> {0}" -f $destNvapi)
    Write-StatusLine 'INFO' ("Would copy ArkhamKnightPhysXUnlock.asi -> {0}" -f $destAsi)
    Write-StatusLine 'INFO' ("Would copy profile -> {0}" -f $destIni)
    Write-StatusLine 'INFO' ("Would update PhysX keys in {0}" -f $bmEnginePath)
    Write-StatusLine 'INFO' ("Would update GameWorks keys in {0}" -f $bmSysPath)
    if ($GuardOrigins) {
        Write-StatusLine 'INFO' ("Would export Origins guard registry backup and set Enabled=0 at {0}" -f $script:OriginsPhysXGuardRegPath)
    }
    Write-Output ''
    Write-Output 'Dry-run complete. No changes were made.'
    exit 0
}

if (-not (Test-Path -LiteralPath $backupDir -PathType Container)) {
    New-Item -ItemType Directory -Path $backupDir -Force | Out-Null
}

# Preserve earliest original vanilla backup if manifest does not already exist
if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
    $fileRecords = @{}
    foreach ($bt in $backupTargets) {
        $exists = Test-Path -LiteralPath $bt.Source -PathType Leaf
        $origHash = $null
        $bRel = $null
        if ($exists) {
            $origHash = Get-Sha256 $bt.Source
            $bRel = $bt.BackupRel
            Copy-Item -LiteralPath $bt.Source -Destination (Join-Path $backupDir $bRel) -Force
        }
        $fileRecords[$bt.Key] = @{
            ExistedBefore  = $exists
            BackupRelPath  = $bRel
            OriginalSha256 = $origHash
        }
    }

    $manifest = @{
        ReleaseVersion  = $script:ReleaseVersion
        Storefront      = $gameInfo.Storefront
        GameDir         = $gameRoot
        InstalledLoader = $installLoader
        Profile         = $Profile
        Files           = $fileRecords
    }
    $manifest | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
    Write-StatusLine 'PASS' 'Created original vanilla backup and install_manifest.json.'
} else {
    Write-StatusLine 'INFO' 'Existing backup\install_manifest.json found; preserving earliest vanilla backup.'
}

if (-not (Test-Path -LiteralPath $pluginsDir -PathType Container)) {
    New-Item -ItemType Directory -Path $pluginsDir -Force | Out-Null
}

if ($installLoader) {
    Copy-Item -LiteralPath $kitLoader -Destination $destDinput -Force
    if ((Get-Sha256 $destDinput) -ne $script:LoaderSha256) {
        throw "Installed dinput8.dll failed SHA-256 verification."
    }
    Write-StatusLine 'PASS' 'Installed bundled Ultimate ASI Loader (dinput8.dll).'
} else {
    Write-StatusLine 'INFO' 'Preserved existing dinput8.dll.'
}

Copy-Item -LiteralPath $kitZluda -Destination $destNvcuda -Force
if ((Get-Sha256 $destNvcuda) -ne $script:ZludaSha256) {
    throw "Installed nvcuda.dll failed SHA-256 verification."
}

Copy-Item -LiteralPath $kitNvapi -Destination $destNvapi -Force
if ((Get-Sha256 $destNvapi) -ne $script:NvapiSha256) {
    throw "Installed nvapi64.dll failed SHA-256 verification."
}

Copy-Item -LiteralPath $kitAsi -Destination $destAsi -Force
if ((Get-Sha256 $destAsi) -ne $script:AsiSha256) {
    throw "Installed ArkhamKnightPhysXUnlock.asi failed SHA-256 verification."
}

Copy-Item -LiteralPath $kitProfile -Destination $destIni -Force
Write-StatusLine 'PASS' ("Installed ZLUDA, NVAPI shim, ASI plugin, and '{0}' profile." -f $Profile)

Update-IniKeysInPlace -Path $bmEnginePath -MissingKeySection 'Engine.Engine' -Updates @{
    'PhysXLevel'                    = '7'
    'PhysXGpuHeapSize'              = '256'
    'PhysXMeshCacheSize'            = '64'
    'bDisablePhysXHardwareSupport'  = 'False'
}
Write-StatusLine 'PASS' 'Updated BmEngine.ini in-place.'

Update-IniKeysInPlace -Path $bmSysPath -MissingKeySection 'SystemSettings' -Updates @{
    'bEnableInteractiveSmoke'               = 'True'
    'bEnableInteractivePaperDebris'         = 'True'
    'bEnableRainFX'                         = 'True'
    'bEnableVolumetricLighting'             = 'True'
    'bDefaultEnableInteractiveSmoke'        = 'True'
    'bDefaultEnableInteractivePaperDebris'  = 'True'
    'bDefaultEnableRainFX'                  = 'True'
    'bDefaultEnableVolumetricLighting'      = 'True'
}
Write-StatusLine 'PASS' 'Updated BmSystemSettings.ini in-place.'

if ($GuardOrigins) {
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $isAdmin) {
        Write-StatusLine 'FAIL' '-GuardOrigins requires an elevated Administrator PowerShell/Command Prompt.'
        exit 1
    }
    if (Test-Path -LiteralPath $script:OriginsPhysXGuardRegPath) {
        $regBackup = Join-Path $backupDir 'origins_physx_guard.reg'
        if (-not (Test-Path -LiteralPath $regBackup -PathType Leaf)) {
            $nativeRegPath = 'HKLM\SOFTWARE\WOW6432Node\NVIDIA Corporation\PhysXUpdateLoader\DllTable\56C8B958-C577-4BC6-AEB7-4F8D3BB436C7'
            & reg.exe export $nativeRegPath $regBackup /y | Out-Null
        }
        Set-ItemProperty -LiteralPath $script:OriginsPhysXGuardRegPath -Name 'Enabled' -Value 0 -Type DWord
        Write-StatusLine 'PASS' 'Applied Arkham Origins PhysXUpdateLoader guard (Enabled=0).'
    } else {
        Write-StatusLine 'INFO' 'Arkham Origins PhysXUpdateLoader registry key not present; no guard needed.'
    }
}

Write-Output ''
Write-Output 'Installation complete.'
exit 0
