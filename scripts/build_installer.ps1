param(
    [string]$SourceDir = '',
    [string]$BuildDir = '',
    [string]$Config = 'Release',
    [string]$OutDir = '',
    [string]$AppVersion = '',
    [string]$InnoCompiler = ''
)

# Builds No2Rage-Setup-<version>-x64.exe using Inno Setup and writes
# dist/SHA256SUMS.txt. This script intentionally does not install Inno Setup.
$ErrorActionPreference = 'Stop'

if (-not $SourceDir) { $SourceDir = Split-Path -Parent $PSScriptRoot }
$SourceDir = (Resolve-Path $SourceDir).Path
if (-not $BuildDir) { $BuildDir = Join-Path $SourceDir "build\$Config" }
if (-not (Test-Path -LiteralPath $BuildDir -PathType Container)) {
    throw "Build directory not found: $BuildDir"
}
$BuildDir = (Resolve-Path $BuildDir).Path.TrimEnd('\') + '\'
$SourceDirWithSlash = $SourceDir.TrimEnd('\') + '\'
if (-not $OutDir) { $OutDir = Join-Path $SourceDir 'dist' }
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
$OutDir = (Resolve-Path $OutDir).Path

$guiExe = Join-Path $BuildDir 'No2Rage.exe'
$cliExe = Join-Path $BuildDir 'No2Rage-cli.exe'
foreach ($exe in @($guiExe, $cliExe)) {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
        throw "Missing installer input $exe. Build $Config first: cmake --build build --config Release --parallel"
    }
}

if ([string]::IsNullOrWhiteSpace($AppVersion)) {
    throw 'No2Rage installer version is missing. Use: cmake --build build --config Release --target package_installer, or pass -AppVersion explicitly.'
}
$AppVersion = $AppVersion.Trim()
if ($AppVersion -notmatch '^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$') {
    throw "Invalid No2Rage installer version: $AppVersion"
}

$candidates = New-Object System.Collections.Generic.List[string]
if (-not [string]::IsNullOrWhiteSpace($InnoCompiler)) {
    $candidates.Add($InnoCompiler) | Out-Null
}
$envCompiler = $env:INNO_SETUP_COMPILER
if (-not [string]::IsNullOrWhiteSpace($envCompiler)) {
    $candidates.Add($envCompiler) | Out-Null
}
$command = Get-Command iscc.exe -CommandType Application -ErrorAction SilentlyContinue
if ($command) { $candidates.Add($command.Source) | Out-Null }
foreach ($programRoot in @($env:ProgramFiles, ${env:ProgramFiles(x86)}, $env:LOCALAPPDATA)) {
    if ($programRoot) {
        $candidates.Add((Join-Path $programRoot 'Inno Setup 6\ISCC.exe')) | Out-Null
        $candidates.Add((Join-Path $programRoot 'Programs\Inno Setup 6\ISCC.exe')) | Out-Null
    }
}

$iscc = $null
foreach ($candidate in ($candidates | Where-Object { $_ } | Select-Object -Unique)) {
    if (Test-Path -LiteralPath $candidate -PathType Leaf) {
        $iscc = (Resolve-Path $candidate).Path
        break
    }
}
if (-not $iscc) {
    throw @'
Inno Setup compiler (ISCC.exe) was not found.
Install the official x64 Inno Setup 6 compiler first, then rerun the target:
  winget install --id JRSoftware.InnoSetup --exact
  cmake --build build --config Release --target package_installer
Alternatively, set -InnoCompiler or the INNO_SETUP_COMPILER environment variable
to the full ISCC.exe path.
'@
}

$scriptPath = Join-Path $SourceDir 'installer\No2Rage.iss'
if (-not (Test-Path -LiteralPath $scriptPath -PathType Leaf)) {
    throw "Inno Setup script not found: $scriptPath"
}
$setupName = "No2Rage-Setup-$AppVersion-x64.exe"
$setupPath = Join-Path $OutDir $setupName
if (Test-Path -LiteralPath $setupPath) { Remove-Item -LiteralPath $setupPath -Force }

Write-Output "Inno Setup compiler: $iscc"
Write-Output "Building $setupName from $BuildDir"
& $iscc /Qp "/DAppVersion=$AppVersion" "/DSourceDir=$SourceDirWithSlash" "/DBuildDir=$BuildDir" "/DOutputDir=$OutDir" $scriptPath
if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed with exit code $LASTEXITCODE" }
if (-not (Test-Path -LiteralPath $setupPath -PathType Leaf)) {
    throw "ISCC.exe completed but did not produce: $setupPath"
}

$releaseItems = @(
    [pscustomobject]@{Path=$setupPath; Label="No2Rage-Setup-$AppVersion-x64.exe"}
    [pscustomobject]@{Path=$guiExe; Label="No2Rage.exe"}
    [pscustomobject]@{Path=$cliExe; Label="No2Rage-cli.exe"}
)
$portableZip = Join-Path $OutDir "No2Rage-$AppVersion-win64.zip"
if (Test-Path -LiteralPath $portableZip -PathType Leaf) {
    $releaseItems += [pscustomobject]@{Path=$portableZip; Label="No2Rage-$AppVersion-win64.zip"}
}

$checksumLines = @()
foreach ($item in $releaseItems) {
    $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $item.Path).Hash.ToLowerInvariant()
    $checksumLines += "$hash  $($item.Label)"
}
$sumsPath = Join-Path $OutDir 'SHA256SUMS.txt'
[System.IO.File]::WriteAllText($sumsPath, (($checksumLines -join "`r`n") + "`r`n"), [System.Text.Encoding]::ASCII)

$setupInfo = Get-Item -LiteralPath $setupPath
Write-Output ("Installer:    {0} ({1:N0} bytes)" -f $setupInfo.FullName, $setupInfo.Length)
Write-Output ("Checksums:    {0}" -f (Resolve-Path $sumsPath).Path)
Write-Output "INSTALLER_BUILD_DONE"
