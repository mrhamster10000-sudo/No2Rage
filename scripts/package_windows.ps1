param(
    [string]$BuildDir = '',
    [string]$Config = 'Release',
    [string]$SourceDir = '',
    [string]$OutDir = '',
    [string]$AppVersion = ''
)

# Builds the portable Windows x64 release folder and ZIP:
#   dist\<package>\  and  dist\<package>.zip
# The package is self-contained (static MSVC runtime): executables, docs, a
# portable.marker next to the GUI executable, and an empty data\ folder.

$ErrorActionPreference = 'Stop'

if (-not $SourceDir) { $SourceDir = Split-Path -Parent $PSScriptRoot }
$SourceDir = (Resolve-Path $SourceDir).Path
if (-not $BuildDir) { $BuildDir = Join-Path $SourceDir 'build' }
$BuildDir = (Resolve-Path $BuildDir).Path
if (-not (Test-Path $BuildDir -PathType Container)) { throw "Build directory not found: $BuildDir" }
if (-not $OutDir) { $OutDir = Join-Path $SourceDir 'dist' }

$configDir = Join-Path $BuildDir $Config
$guiExe = Join-Path $configDir 'No2Rage.exe'
$cliExe = Join-Path $configDir 'No2Rage-cli.exe'
foreach ($exe in @($guiExe, $cliExe)) {
    if (-not (Test-Path $exe -PathType Leaf)) {
        throw "Missing $exe. Build the $Config configuration first: cmake --build `"$BuildDir`" --config $Config --parallel"
    }
}

if ([string]::IsNullOrWhiteSpace($AppVersion)) {
    throw 'No2Rage package version is missing. Build through: cmake --build build --config Release --target package_windows, or pass -AppVersion explicitly.'
}
$version = $AppVersion.Trim()
if ($version -notmatch '^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$') { throw "Invalid No2Rage version: $version" }
$packageName = "No2Rage-$version-win64"

$stageRoot = Join-Path $OutDir $packageName
if (Test-Path $stageRoot) { Remove-Item -Recurse -Force $stageRoot }
New-Item -ItemType Directory -Path $stageRoot -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $stageRoot 'data'), (Join-Path $stageRoot 'docs'), (Join-Path $stageRoot 'third_party\sqlite'), (Join-Path $stageRoot 'third_party\flag-icons') -Force | Out-Null

function Write-AsciiFile([string]$path, [string]$text) {
    [System.IO.File]::WriteAllText($path, $text, [System.Text.Encoding]::ASCII)
}

# Executables
Copy-Item -LiteralPath $guiExe -Destination (Join-Path $stageRoot 'No2Rage.exe')
Copy-Item -LiteralPath $cliExe -Destination (Join-Path $stageRoot 'No2Rage-cli.exe')

# The GUI switches to the portable layout when this marker sits next to the
# executable: database and settings stay in <package>\data regardless of the
# working directory used to launch it.
Write-AsciiFile (Join-Path $stageRoot 'portable.marker') (
    "No2Rage portable layout marker.`r`n" +
    "Keep this file next to No2Rage.exe so the dashboard stores mnm.db and gui-settings.cfg in the data folder beside No2Rage.exe and No2Rage-cli.exe.`r`n")

Write-AsciiFile (Join-Path $stageRoot 'data\README.txt') (
    "No2Rage portable data folder`r`n" +
    "============================`r`n`r`n" +
    "The GUI dashboard (No2Rage.exe) creates and uses these files here:`r`n" +
    "  mnm.db              SQLite database (schema version 5)`r`n" +
    "  mnm.db.lock         active-instance lock while the GUI is running`r`n" +
    "  gui-settings.cfg    dashboard settings (version 4; legacy v1-v3 load read-only)`r`n" +
    "  dns-catalog.json    saved DNS catalog edits`r`n" +
    "  dns-rollback.json   saved previous DNS configuration for Restore Previous DNS`r`n" +
    "  dns-operations\     narrowly scoped elevated-helper request/response files`r`n`r`n" +
    "The console tool No2Rage-cli.exe keeps its normal CLI behavior and uses paths`r`n" +
    "relative to its working directory (default data\mnm.db).`r`n`r`n" +
    "Keeping existing data:`r`n" +
    "  Close any running No2Rage process first. If No2Rage.exe was previously run`r`n" +
    "  from a read-only folder, its data lives in" + "`r`n" +
    "  %LOCALAPPDATA%\MOBIN Network Monitor\data. No2Rage copies that data safely" + "`r`n" +
    "  into %LOCALAPPDATA%\No2Rage on first fallback launch, verifies the SQLite`r`n" +
    "  backup including pending WAL/SHM changes, keeps the legacy folder intact,`r`n" +
    "  and never overwrites an existing destination. For this portable package,`r`n" +
    "  close any running instance and copy mnm.db (plus mnm.db-wal and mnm.db-shm`r`n" +
    "  if present), gui-settings.cfg, dns-catalog.json, and dns-rollback.json into`r`n" +
    "  this folder. Version 1-3 settings load read-only and are saved as version 4`r`n" +
    "  only when Save Settings is clicked. Malformed or unsupported files are`r`n" +
    "  never overwritten.`r`n`r`n" +
    "Installer note:`r`n" +
    "  The No2Rage installer does not include portable.marker or this data folder.`r`n" +
    "  Installed builds always keep user data in %LOCALAPPDATA%\No2Rage.`r`n")

# Documentation
Copy-Item -LiteralPath (Join-Path $SourceDir 'README.md') -Destination (Join-Path $stageRoot 'README.md')
Copy-Item -LiteralPath (Join-Path $SourceDir 'LICENSE') -Destination (Join-Path $stageRoot 'LICENSE')
Get-ChildItem -LiteralPath (Join-Path $SourceDir 'docs') -Filter '*.md' -File | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $stageRoot ('docs\' + $_.Name))
}
$sqliteLicense = Join-Path $SourceDir 'third_party\sqlite\LICENSE.md'
if (Test-Path -LiteralPath $sqliteLicense -PathType Leaf) {
    Copy-Item -LiteralPath $sqliteLicense -Destination (Join-Path $stageRoot 'third_party\sqlite\LICENSE.md')
}
$flagLicense = Join-Path $SourceDir 'third_party\flag-icons\LICENSE.md'
if (Test-Path -LiteralPath $flagLicense -PathType Leaf) {
    Copy-Item -LiteralPath $flagLicense -Destination (Join-Path $stageRoot 'third_party\flag-icons\LICENSE.md')
}

# Checksums for the shipped binaries.
$checksumLines = @()
foreach ($name in @('No2Rage.exe', 'No2Rage-cli.exe')) {
    $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $stageRoot $name)).Hash.ToLowerInvariant()
    $checksumLines += "$hash  $name"
}
Write-AsciiFile (Join-Path $stageRoot 'SHA256SUMS.txt') (($checksumLines -join "`r`n") + "`r`n")

# ZIP with the package folder as the archive root.
$zipPath = Join-Path $OutDir ($packageName + '.zip')
if (Test-Path -LiteralPath $zipPath) { Remove-Item -Force -LiteralPath $zipPath }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory(
    $stageRoot, $zipPath, [System.IO.Compression.CompressionLevel]::Optimal, $true)

$zipInfo = Get-Item -LiteralPath $zipPath
Write-Output ("Packaged {0} ({1:N0} bytes)" -f $zipInfo.FullName, $zipInfo.Length)
Write-Output ("Folder:   {0}" -f $stageRoot)
