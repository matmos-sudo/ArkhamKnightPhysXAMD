#requires -Version 5.1
<#
.SYNOPSIS
  Collects a redacted diagnostic bug report into bug_report.txt inside the kit folder.

.PARAMETER GameDir
  Optional path to the Batman: Arkham Knight install folder.
#>
param(
    [string]$GameDir = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'KnightPhysX.Common.ps1')

$reportPath = Join-Path $script:ReleaseRoot 'bug_report.txt'
$lines = New-Object System.Collections.Generic.List[string]

$lines.Add('============================================================================')
$lines.Add((" Batman: Arkham Knight PhysX & GameWorks Unlock {0} - Bug Report" -f $script:ReleaseVersion))
$lines.Add((" Generated: {0}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')))
$lines.Add('============================================================================')
$lines.Add('')

try {
    $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
    $lines.Add(("OS: {0} ({1}) 64-bit={2}" -f $os.Caption.Trim(), $os.Version, [Environment]::Is64BitOperatingSystem))
} catch {
    $lines.Add(("OS: <query failed: {0}>" -f $_.Exception.Message))
}

try {
    $gpus = Get-CimInstance -ClassName Win32_VideoController -ErrorAction Stop
    foreach ($gpu in $gpus) {
        $lines.Add(("GPU: {0} | Driver: {1}" -f $gpu.Name, $gpu.DriverVersion))
    }
} catch {
    $lines.Add(("GPU: <query failed: {0}>" -f $_.Exception.Message))
}

$hipPath = 'C:\Windows\System32\amdhip64_7.dll'
if (Test-Path -LiteralPath $hipPath -PathType Leaf) {
    $hipVer = (Get-Item -LiteralPath $hipPath).VersionInfo.FileVersion
    $lines.Add(("AMD HIP: {0} (v{1})" -f $hipPath, $hipVer))
} else {
    $lines.Add(("AMD HIP: MISSING ({0})" -f $hipPath))
}

$gameInfo = Find-KnightDirectory $GameDir
if ($gameInfo) {
    $lines.Add(("Storefront: {0}" -f $gameInfo.Storefront))
    $lines.Add(("GameDir: {0}" -f (Redact-UserPath $gameInfo.Path)))
} else {
    $lines.Add('Storefront: Not found')
    $lines.Add('GameDir: Not found')
}

$lines.Add('')
$lines.Add('--- Environment Checks ---')
$checks = Invoke-EnvironmentChecks $gameInfo
foreach ($c in $checks) {
    $lines.Add((Redact-UserPath ("[{0}] {1} | {2}: {3}" -f $c.Status, $c.Category, $c.Name, $c.Detail)))
}

if ($gameInfo) {
    $binDir = Join-Path $gameInfo.Path 'Binaries\Win64'
    foreach ($logName in @('ArkhamKnightPhysXUnlock.log', 'nvapi_shim.log')) {
        $logPath = Join-Path $binDir $logName
        $lines.Add('')
        $lines.Add(("--- {0} ---" -f $logName))
        if (Test-Path -LiteralPath $logPath -PathType Leaf) {
            $rawLog = Get-Content -LiteralPath $logPath -Raw -ErrorAction SilentlyContinue
            if ($null -ne $rawLog) {
                $lines.Add((Redact-UserPath $rawLog.TrimEnd()))
            } else {
                $lines.Add('<empty>')
            }
        } else {
            $lines.Add('<not present>')
        }
    }
}

$lines | Set-Content -LiteralPath $reportPath -Encoding UTF8
Write-StatusLine 'PASS' ("Bug report written to: {0}" -f $reportPath)
exit 0
