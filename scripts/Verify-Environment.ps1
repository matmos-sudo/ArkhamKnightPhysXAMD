#requires -Version 5.1
<#
.SYNOPSIS
  Read-only compatibility verifier for Batman: Arkham Knight PhysX & GameWorks Unlock.

.DESCRIPTION
  Checks OS, GPU, AMD HIP runtime, official NVIDIA PhysX 9.23.1019, Arkham Origins
  cross-title guard, game files, running process, and existing dinput8.dll status.
  Nothing is modified. Exit code 0 = 0 FAIL checks; 1 = at least one FAIL.

.PARAMETER GameDir
  Optional path to the Batman: Arkham Knight install folder.
#>
param(
    [string]$GameDir = ''
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'KnightPhysX.Common.ps1')

Write-Output '============================================================================'
Write-Output (" Batman: Arkham Knight PhysX & GameWorks Unlock {0} - Environment Check" -f $script:ReleaseVersion)
Write-Output (" Kit folder: {0}" -f (Redact-UserPath $script:ReleaseRoot))
Write-Output '============================================================================'
Write-Output ''

$gameInfo = Find-KnightDirectory $GameDir
$checks = Invoke-EnvironmentChecks $gameInfo

$pass = 0
$warn = 0
$fail = 0
$info = 0

foreach ($c in $checks) {
    switch ($c.Status) {
        'PASS' { $pass++ }
        'WARN' { $warn++ }
        'FAIL' { $fail++ }
        default { $info++ }
    }
    Write-StatusLine $c.Status ("{0} | {1}: {2}" -f $c.Category, $c.Name, $c.Detail)
}

Write-Output ''
Write-Output ("Summary: {0} PASS, {1} WARN, {2} FAIL, {3} INFO" -f $pass, $warn, $fail, $info)
if ($fail -eq 0) {
    Write-Output 'Result: Ready for installation.'
    exit 0
} else {
    Write-Output 'Result: One or more required checks failed. Resolve [FAIL] items before installing.'
    exit 1
}
