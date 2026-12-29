#requires -Version 5.1

$script:ReleaseVersion = 'v0.9.0-beta'
$script:ReleaseRoot = Split-Path -Parent $PSScriptRoot

# Expected SHA-256 hashes for kit payload verification.
# Note: AsiSha256 and NvapiSha256 use placeholders until Phase 1 build hashes are patched in.
$script:LoaderSha256 = 'C4248C3CF49F2647D15A32D546CD30BFB5F572E5C95C80E62B0389BAF8920D68'
$script:ZludaSha256 = '652166E76A3CA0DD51E7EAA20FB0CEF0412ECB2AE6576B48813A650921BF1A36'
$script:AsiSha256 = 'D3A76719AA26BC10BC30DED507301A04AD55233CCB16BADBE41454CA847ED5EF'
$script:NvapiSha256 = '42F3C8608C981CCE910890D9D93127D06ECB68F65F38B90061108808E6FBA9B9'

$script:OriginsPhysXGuardRegPath = 'HKLM:\SOFTWARE\WOW6432Node\NVIDIA Corporation\PhysXUpdateLoader\DllTable\56C8B958-C577-4BC6-AEB7-4F8D3BB436C7'
$script:KnightPhysXRegPath = 'HKLM:\SOFTWARE\NVIDIA Corporation\PhysXUpdateLoader\DllTable\351C9090-206D-4915-AF80-86C5F4F22ECD'
$script:PhysXEngineRoot = 'C:\Program Files (x86)\NVIDIA Corporation\PhysX\Engine\86C5F4F22ECD'

function Redact-UserPath {
    param(
        [AllowEmptyString()]
        [string]$Text = ''
    )
    if ([string]::IsNullOrEmpty($Text)) {
        return $Text
    }
    $result = $Text
    if (-not [string]::IsNullOrEmpty($env:USERPROFILE)) {
        $escapedProfile = [regex]::Escape($env:USERPROFILE)
        $result = [regex]::Replace($result, $escapedProfile, 'C:\Users\<USER>', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    }
    $result = [regex]::Replace($result, '(?i)([A-Z]:\\Users\\)[^\\/\r\n]+', '$1<USER>')
    return $result
}

function Write-StatusLine {
    param(
        [Parameter(Mandatory = $true)]
        [ValidateSet('PASS', 'WARN', 'FAIL', 'INFO')]
        [string]$Status,
        [Parameter(Mandatory = $true)]
        [string]$Message
    )
    $safe = Redact-UserPath $Message
    Write-Output ("[{0}] {1}" -f $Status, $safe)
}

function Get-Sha256 {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        return $null
    }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToUpperInvariant()
}

function Test-GameNotRunning {
    $procs = Get-Process -Name 'BatmanAK' -ErrorAction SilentlyContinue
    return ($null -eq $procs -or @($procs).Count -eq 0)
}

function Find-KnightDirectory {
    param(
        [string]$GameDir = ''
    )

    # 1. Explicit -GameDir
    if (-not [string]::IsNullOrWhiteSpace($GameDir)) {
        $candidate = $GameDir.Trim().TrimEnd('\', '/')
        if ($candidate -match '(?i)\\Binaries\\Win64$') {
            $candidate = Split-Path -Parent (Split-Path -Parent $candidate)
        }
        $exe = Join-Path $candidate 'Binaries\Win64\BatmanAK.exe'
        if (Test-Path -LiteralPath $exe -PathType Leaf) {
            return @{ Path = $candidate; Storefront = 'Custom' }
        }
        return $null
    }

    # 2. Steam (registry + libraryfolders.vdf)
    $steamRoots = New-Object System.Collections.Generic.List[string]
    foreach ($regInfo in @(
        @{ Path = 'HKCU:\Software\Valve\Steam'; Name = 'SteamPath' },
        @{ Path = 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam'; Name = 'InstallPath' }
    )) {
        if (Test-Path -LiteralPath $regInfo.Path) {
            $val = (Get-ItemProperty -LiteralPath $regInfo.Path -Name $regInfo.Name -ErrorAction SilentlyContinue).($regInfo.Name)
            if (-not [string]::IsNullOrWhiteSpace($val)) {
                $normalized = $val.Replace('/', '\').TrimEnd('\')
                if (-not $steamRoots.Contains($normalized)) {
                    $steamRoots.Add($normalized)
                }
            }
        }
    }

    $steamLibraries = New-Object System.Collections.Generic.List[string]
    foreach ($sr in $steamRoots) {
        if (-not $steamLibraries.Contains($sr)) {
            $steamLibraries.Add($sr)
        }
        $vdfPath = Join-Path $sr 'steamapps\libraryfolders.vdf'
        if (Test-Path -LiteralPath $vdfPath -PathType Leaf) {
            $vdfLines = Get-Content -LiteralPath $vdfPath -ErrorAction SilentlyContinue
            foreach ($line in $vdfLines) {
                if ($line -match '"path"\s+"([^"]+)"') {
                    $libPath = $Matches[1].Replace('\\', '\').TrimEnd('\')
                    if (-not $steamLibraries.Contains($libPath)) {
                        $steamLibraries.Add($libPath)
                    }
                }
            }
        }
    }

    foreach ($lib in $steamLibraries) {
        $knightRoot = Join-Path $lib 'steamapps\common\Batman Arkham Knight'
        $exe = Join-Path $knightRoot 'Binaries\Win64\BatmanAK.exe'
        if (Test-Path -LiteralPath $exe -PathType Leaf) {
            return @{ Path = $knightRoot; Storefront = 'Steam' }
        }
    }

    # 3. Epic Games Store manifests
    $epicManifestDir = Join-Path $env:ProgramData 'Epic\EpicGamesLauncher\Data\Manifests'
    if (Test-Path -LiteralPath $epicManifestDir -PathType Container) {
        $items = Get-ChildItem -LiteralPath $epicManifestDir -Filter '*.item' -File -ErrorAction SilentlyContinue
        foreach ($item in $items) {
            try {
                $json = Get-Content -LiteralPath $item.FullName -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
                $installLoc = [string]$json.InstallLocation
                $launchExe = [string]$json.LaunchExecutable
                $displayName = [string]$json.DisplayName
                if (-not [string]::IsNullOrWhiteSpace($installLoc)) {
                    if ($launchExe -match '(?i)BatmanAK\.exe' -or $displayName -match '(?i)Arkham Knight') {
                        $exe = Join-Path $installLoc 'Binaries\Win64\BatmanAK.exe'
                        if (Test-Path -LiteralPath $exe -PathType Leaf) {
                            return @{ Path = $installLoc.TrimEnd('\'); Storefront = 'Epic Games Store' }
                        }
                    }
                }
            } catch {
                # Ignore malformed manifest files
            }
        }
    }

    # 4. GOG Galaxy registry
    $gogRoot = 'HKLM:\SOFTWARE\WOW6432Node\GOG.com\Games'
    if (Test-Path -LiteralPath $gogRoot) {
        $subKeys = Get-ChildItem -LiteralPath $gogRoot -ErrorAction SilentlyContinue
        foreach ($sk in $subKeys) {
            $props = Get-ItemProperty -LiteralPath $sk.PSPath -ErrorAction SilentlyContinue
            $gogPath = [string]$props.path
            if (-not [string]::IsNullOrWhiteSpace($gogPath)) {
                $exe = Join-Path $gogPath 'Binaries\Win64\BatmanAK.exe'
                if (Test-Path -LiteralPath $exe -PathType Leaf) {
                    return @{ Path = $gogPath.TrimEnd('\'); Storefront = 'GOG' }
                }
            }
        }
    }

    return $null
}

function Update-IniKeysInPlace {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [hashtable]$Updates,
        [string]$MissingKeySection = 'SystemSettings'
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "INI file not found: $Path"
    }

    $rawBytes = [System.IO.File]::ReadAllBytes($Path)
    $bomBytes = [byte[]]@()
    $encoding = [System.Text.Encoding]::ASCII

    if ($rawBytes.Length -ge 2 -and $rawBytes[0] -eq 0xFF -and $rawBytes[1] -eq 0xFE) {
        $bomBytes = [byte[]]@(0xFF, 0xFE)
        $encoding = New-Object System.Text.UnicodeEncoding($false, $false)
        $text = $encoding.GetString($rawBytes, 2, $rawBytes.Length - 2)
    } elseif ($rawBytes.Length -ge 3 -and $rawBytes[0] -eq 0xEF -and $rawBytes[1] -eq 0xBB -and $rawBytes[2] -eq 0xBF) {
        $bomBytes = [byte[]]@(0xEF, 0xBB, 0xBF)
        $encoding = New-Object System.Text.UTF8Encoding($false)
        $text = $encoding.GetString($rawBytes, 3, $rawBytes.Length - 3)
    } else {
        $encoding = New-Object System.Text.UTF8Encoding($false)
        $text = $encoding.GetString($rawBytes)
    }

    $newline = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = [System.Collections.Generic.List[string]]::new()
    foreach ($l in ($text -split "\r?\n", -1)) {
        $lines.Add($l)
    }

    $remaining = @{}
    foreach ($k in $Updates.Keys) {
        $remaining[$k.ToLowerInvariant()] = @{ Key = $k; Value = [string]$Updates[$k] }
    }

    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        if ($line -match '^(\s*)([^;\[=\s][^=]*)=(.*)$') {
            $indent = $Matches[1]
            $keyName = $Matches[2].Trim()
            $lowerKey = $keyName.ToLowerInvariant()
            if ($remaining.ContainsKey($lowerKey)) {
                $lines[$i] = "{0}{1}={2}" -f $indent, $keyName, $remaining[$lowerKey].Value
                $remaining.Remove($lowerKey) | Out-Null
            }
        }
    }

    if ($remaining.Count -gt 0 -and -not [string]::IsNullOrWhiteSpace($MissingKeySection)) {
        $sectionHeader = "[$MissingKeySection]"
        $sectionStart = -1
        $sectionEnd = $lines.Count
        for ($i = 0; $i -lt $lines.Count; $i++) {
            $trimmed = $lines[$i].Trim()
            if ($sectionStart -lt 0) {
                if ($trimmed.Equals($sectionHeader, [System.StringComparison]::OrdinalIgnoreCase)) {
                    $sectionStart = $i
                }
            } elseif ($trimmed -match '^\[.+\]$') {
                $sectionEnd = $i
                break
            }
        }

        if ($sectionStart -ge 0) {
            $insertAt = $sectionEnd
            while ($insertAt -gt ($sectionStart + 1) -and [string]::IsNullOrWhiteSpace($lines[$insertAt - 1])) {
                $insertAt--
            }
            foreach ($entry in $remaining.Values) {
                $lines.Insert($insertAt, ("{0}={1}" -f $entry.Key, $entry.Value))
                $insertAt++
            }
        }
    }

    $updatedText = [string]::Join($newline, $lines)
    $bodyBytes = $encoding.GetBytes($updatedText)
    $outBytes = New-Object byte[] ($bomBytes.Length + $bodyBytes.Length)
    if ($bomBytes.Length -gt 0) {
        [System.Buffer]::BlockCopy($bomBytes, 0, $outBytes, 0, $bomBytes.Length)
    }
    [System.Buffer]::BlockCopy($bodyBytes, 0, $outBytes, $bomBytes.Length, $bodyBytes.Length)
    [System.IO.File]::WriteAllBytes($Path, $outBytes)
}

function Invoke-EnvironmentChecks {
    param(
        [hashtable]$GameInfo = $null
    )

    $results = New-Object System.Collections.Generic.List[hashtable]
    $add = {
        param([string]$Status, [string]$Category, [string]$Name, [string]$Detail)
        $results.Add(@{ Status = $Status; Category = $Category; Name = $Name; Detail = $Detail })
    }

    # 1. 64-bit Windows 10/11
    try {
        $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
        $is64 = [Environment]::Is64BitOperatingSystem
        $ver = [System.Version]$os.Version
        if ($is64 -and $ver.Major -ge 10) {
            & $add 'PASS' 'OS' 'Windows 64-bit' ("{0} ({1})" -f $os.Caption.Trim(), $os.Version)
        } else {
            & $add 'FAIL' 'OS' 'Windows 64-bit' ("Unsupported OS: {0} ({1}), 64-bit={2}. Requires 64-bit Windows 10/11." -f $os.Caption.Trim(), $os.Version, $is64)
        }
    } catch {
        & $add 'WARN' 'OS' 'Windows 64-bit' ("Could not query Win32_OperatingSystem: {0}" -f $_.Exception.Message)
    }

    # 2. GPU(s)
    try {
        $gpus = Get-CimInstance -ClassName Win32_VideoController -ErrorAction Stop
        if ($gpus) {
            foreach ($gpu in $gpus) {
                & $add 'INFO' 'GPU' $gpu.Name ("Driver {0}" -f $gpu.DriverVersion)
            }
        } else {
            & $add 'WARN' 'GPU' 'Video Controller' 'No Win32_VideoController entries found.'
        }
    } catch {
        & $add 'WARN' 'GPU' 'Video Controller' ("Could not query Win32_VideoController: {0}" -f $_.Exception.Message)
    }

    # 3. AMD HIP runtime
    $hipPath = 'C:\Windows\System32\amdhip64_7.dll'
    if (Test-Path -LiteralPath $hipPath -PathType Leaf) {
        $hipVer = (Get-Item -LiteralPath $hipPath).VersionInfo.FileVersion
        & $add 'PASS' 'Runtime' 'AMD HIP Runtime' ("Found {0} (v{1})" -f $hipPath, $hipVer)
    } else {
        & $add 'FAIL' 'Runtime' 'AMD HIP Runtime' ("Missing {0}. Please install current AMD Adrenalin drivers." -f $hipPath)
    }

    # 4. Official NVIDIA PhysX System Software 9.23.1019
    $physxRegOk = Test-Path -LiteralPath $script:KnightPhysXRegPath
    $physxFiles = @(
        (Join-Path $script:PhysXEngineRoot 'APEX_Particles_x64.dll'),
        (Join-Path $script:PhysXEngineRoot 'APEX_TurbulenceFS_x64.dll'),
        (Join-Path $script:PhysXEngineRoot 'ImplicitLibs\PhysX3Gpu_x64.dll')
    )
    $missingPhysX = @($physxFiles | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
    if ($physxRegOk -and $missingPhysX.Count -eq 0) {
        & $add 'PASS' 'PhysX' 'NVIDIA PhysX 9.23.1019' 'Registry DllTable and 64-bit APEX/PhysX3Gpu DLLs present.'
    } else {
        & $add 'FAIL' 'PhysX' 'NVIDIA PhysX 9.23.1019' 'Missing official NVIDIA PhysX System Software 9.23.1019. Please install the free official NVIDIA PhysX 9.23.1019 package.'
    }

    # 5. Arkham Origins cross-title guard
    if (Test-Path -LiteralPath $script:OriginsPhysXGuardRegPath) {
        $enabledVal = (Get-ItemProperty -LiteralPath $script:OriginsPhysXGuardRegPath -Name 'Enabled' -ErrorAction SilentlyContinue).Enabled
        if ($null -eq $enabledVal -or [int]$enabledVal -ne 0) {
            & $add 'WARN' 'Compat' 'Arkham Origins PhysX Guard' 'Arkham Origins PhysXUpdateLoader entry is enabled. Run Install.ps1 -GuardOrigins (as Administrator) to keep Origins stable on CPU PhysX.'
        } else {
            & $add 'PASS' 'Compat' 'Arkham Origins PhysX Guard' 'Arkham Origins PhysXUpdateLoader guard is active (Enabled=0).'
        }
    } else {
        & $add 'PASS' 'Compat' 'Arkham Origins PhysX Guard' 'No conflicting Arkham Origins PhysXUpdateLoader entry present.'
    }

    # 6. Game installation files
    if ($null -ne $GameInfo -and -not [string]::IsNullOrWhiteSpace($GameInfo.Path)) {
        $gameRoot = $GameInfo.Path
        $reqFiles = @(
            'Binaries\Win64\BatmanAK.exe',
            'BMGame\Config\BmEngine.ini',
            'BMGame\Config\BmSystemSettings.ini'
        )
        $missingGameFiles = @()
        foreach ($rel in $reqFiles) {
            if (-not (Test-Path -LiteralPath (Join-Path $gameRoot $rel) -PathType Leaf)) {
                $missingGameFiles += $rel
            }
        }
        if ($missingGameFiles.Count -eq 0) {
            & $add 'PASS' 'Game' 'Installation Files' ("Found ({0}): {1}" -f $GameInfo.Storefront, $gameRoot)
        } else {
            & $add 'FAIL' 'Game' 'Installation Files' ("Missing in {0}: {1}" -f $gameRoot, ($missingGameFiles -join ', '))
        }

        # 7. Existing dinput8.dll status
        $dinputPath = Join-Path $gameRoot 'Binaries\Win64\dinput8.dll'
        if (Test-Path -LiteralPath $dinputPath -PathType Leaf) {
            $dinputHash = Get-Sha256 $dinputPath
            if ($dinputHash -eq $script:LoaderSha256) {
                & $add 'PASS' 'Loader' 'dinput8.dll' 'Bundled Ultimate ASI Loader already present (will not be overwritten).'
            } else {
                & $add 'INFO' 'Loader' 'dinput8.dll' 'Existing third-party dinput8.dll detected (will be preserved, never overwritten).'
            }
        } else {
            & $add 'INFO' 'Loader' 'dinput8.dll' 'Not present; Install.ps1 will install the bundled Ultimate ASI Loader.'
        }
    } else {
        & $add 'FAIL' 'Game' 'Installation Files' 'Batman: Arkham Knight installation not found. Pass -GameDir "<path>\Batman Arkham Knight".'
    }

    # 8. Game process closed
    if (Test-GameNotRunning) {
        & $add 'PASS' 'Process' 'BatmanAK.exe' 'Game is not running.'
    } else {
        & $add 'FAIL' 'Process' 'BatmanAK.exe' 'BatmanAK.exe is currently running. Close the game before installing or uninstalling.'
    }

    return $results
}
