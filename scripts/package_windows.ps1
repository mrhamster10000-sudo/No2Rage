param(
    [string]$BuildDir = '',
    [string]$Config = 'Release',
    [string]$SourceDir = '',
    [string]$OutDir = ''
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
$guiExe = Join-Path $configDir 'mnm_gui_app.exe'
$cliExe = Join-Path $configDir 'mnm_app.exe'
foreach ($exe in @($guiExe, $cliExe)) {
    if (-not (Test-Path $exe -PathType Leaf)) {
        throw "Missing $exe. Build the $Config configuration first: cmake --build `"$BuildDir`" --config $Config --parallel"
    }
}

# Keep the package name tied to the single source of version truth.
$versionSource = [System.IO.File]::ReadAllText((Join-Path $SourceDir 'src\core\version.cpp'))
if ($versionSource -notmatch 'return\s+"([^"]+)"') { throw 'Cannot read the application version from src\core\version.cpp' }
$version = $Matches[1]
$packageName = "mobin-network-monitor-$version-win64"

$stageRoot = Join-Path $OutDir $packageName
if (Test-Path $stageRoot) { Remove-Item -Recurse -Force $stageRoot }
New-Item -ItemType Directory -Path $stageRoot -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $stageRoot 'data'), (Join-Path $stageRoot 'docs'), (Join-Path $stageRoot 'third_party\sqlite') -Force | Out-Null

function Write-AsciiFile([string]$path, [string]$text) {
    [System.IO.File]::WriteAllText($path, $text, [System.Text.Encoding]::ASCII)
}

# Executables
Copy-Item -LiteralPath $guiExe -Destination (Join-Path $stageRoot 'mnm_gui_app.exe')
Copy-Item -LiteralPath $cliExe -Destination (Join-Path $stageRoot 'mnm_app.exe')

# The GUI switches to the portable layout when this marker sits next to the
# executable: database and settings stay in <package>\data regardless of the
# working directory used to launch it.
Write-AsciiFile (Join-Path $stageRoot 'portable.marker') (
    "MOBIN Network Monitor portable layout marker.`r`n" +
    "Keep this file next to mnm_gui_app.exe so the dashboard stores mnm.db and gui-settings.cfg in the data folder beside the executables.`r`n")

Write-AsciiFile (Join-Path $stageRoot 'data\README.txt') (
    "MOBIN Network Monitor portable data folder`r`n" +
    "=============================================`r`n`r`n" +
    "The GUI dashboard (mnm_gui_app.exe) creates and uses these files here:`r`n" +
    "  mnm.db              SQLite database (schema version 5)`r`n" +
    "  mnm.db.lock         active-instance lock while the GUI is running`r`n" +
    "  gui-settings.cfg    dashboard settings (version 2; theme, interval, timeout, alert toggles)`r`n`r`n" +
    "The console executable mnm_app.exe keeps its normal behavior and uses paths`r`n" +
    "relative to its working directory (default data\mnm.db).`r`n`r`n" +
    "Keeping existing data:`r`n" +
    "  Close any running MOBIN Network Monitor process first, then copy your old`r`n" +
    "  data\mnm.db (plus mnm.db-wal and mnm.db-shm if present) and data\gui-settings.cfg`r`n" +
    "  into this folder. Existing databases and settings are opened in place. A`r`n" +
    "  version-1 gui-settings.cfg loads with the dark theme and is rewritten as`r`n" +
    "  version 2 only when Save Settings is clicked. Malformed or unsupported files`r`n" +
    "  are never overwritten.`r`n")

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

# Checksums for the shipped binaries.
$checksumLines = @()
foreach ($name in @('mnm_gui_app.exe', 'mnm_app.exe')) {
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
