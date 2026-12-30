# Build on Windows with MSVC

Use Windows 10 or newer, x64 Visual Studio 2026 Build Tools (Desktop development with C++, MSVC and Windows SDK) and CMake 4.5.2 on PATH. No package manager or full Visual Studio IDE is needed. The Visual Studio generator discovers the toolchain; an ordinary PowerShell prompt works. Run from the repository root:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

This generator is multi-configuration: select Debug/Release at build and test time, not with `CMAKE_BUILD_TYPE`. CTest runs thirty-one offline suites covering Windows ICMP, storage, integration, legacy data migration, monitoring, statistics, live display formatting, runner, targets, probes, version, arguments, logging, GUI settings, the GUI's UI-neutral models and background history/quality controller, connection-information/flag handling, the DNS benchmark engine and Windows helper validation, and the DNS catalog/manager/controller (with mocked adapter operations and no real DNS changes). Assertions remain active in Release. A missing test binary usually means that configuration has not been built; if no tests appear, configure with `-DBUILD_TESTING=ON`.

## Run from the repository root

```powershell
.\build\Debug\No2Rage-cli.exe
.\build\Debug\No2Rage-cli.exe --help
.\build\Debug\No2Rage-cli.exe --version
.\build\Debug\No2Rage-cli.exe --invalid
$LASTEXITCODE     # 2 for the invalid argument above
Get-Content .\logs\mnm.log
```

Use `build\Release` instead for the optimized executable. For the CLI, the working directory, not the executable's directory, determines the log and default `data\mnm.db` location.

The GUI (`No2Rage.exe`, built by the `mnm_gui_app` CMake target) uses `data\` next to the executable for `mnm.db`, `mnm.db.lock`, `gui-settings.cfg`, DNS catalog/rollback files, and `dns-operations\` in development and portable layouts. The per-machine installer instead writes `no2rage-install.marker` and forces all of that state under `%LOCALAPPDATA%\No2Rage`, even when Program Files is writable. Without the installer marker, if the beside-executable directory cannot be created or written, it falls back to `%LOCALAPPDATA%\No2Rage` and shows a warning. Before any per-user location opens settings or the database, it migrates existing data from the legacy `%LOCALAPPDATA%\MOBIN Network Monitor\data` folder safely, preserving the source and never overwriting existing destination data. DNS catalog/rollback files and `dns-operations\` request/response files live in that same selected data directory. The built-in DNS catalog seed is embedded in the executable, so no catalog sidecar file is required.

## Installer and release artifacts

Requirements: x64 Windows 10 or newer and Inno Setup 6. The build does not silently install Inno Setup. If `ISCC.exe` is not found, install it with:

```powershell
winget install --id JRSoftware.InnoSetup --exact
```

Then run:

```powershell
cmake --build build --config Release --parallel
cmake --build build --config Release --target package_installer
```

`scripts/build_installer.ps1` detects `ISCC.exe` from `-InnoCompiler`, `INNO_SETUP_COMPILER`, `PATH`, and standard Inno Setup 6 locations. It compiles `installer/No2Rage.iss` and produces the primary end-user artifact:

- `dist\No2Rage-Setup-1.0.1-x64.exe`
- `dist\SHA256SUMS.txt`

The installer is a single self-contained EXE; it does not require source code, CMake, Visual Studio, Python, MSVC Build Tools, a separate runtime download, or manual ZIP extraction. It installs x64 binaries to `{autopf64}\No2Rage` (typically `C:\Program Files\No2Rage`), requests per-machine administrator elevation, installs Start Menu and optional Desktop shortcuts, and offers to launch No2Rage on completion.

Installed layout:

- `No2Rage.exe` - dashboard and narrowly scoped DNS-operation helper
- `No2Rage-cli.exe` - optional command-line monitor/probe/analysis tool
- `no2rage-install.marker` - forces all user data to `%LOCALAPPDATA%\No2Rage`
- `LICENSE.txt`, `THIRD-PARTY-NOTICES.txt`, `licenses\`, and `README.md`
- uninstaller entries and shortcuts owned by the installer

Upgrade/reinstall replaces installer-owned application files while leaving `%LOCALAPPDATA%\No2Rage`, legacy migration data, settings, SQLite history, DNS catalog/rollback state, and `dns-operations` state untouched. Uninstall removes application binaries, shortcuts, and installer-owned uninstall entries only; it does not delete user data.

The direct script invocation is:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\build_installer.ps1 -BuildDir build\Release -AppVersion 1.0.1
```

## Portable Windows x64 Release package

Build the Release configuration and then run the packaging target:

```powershell
cmake --build build --config Release --parallel
cmake --build build --config Release --target package_windows
```

The target runs `scripts/package_windows.ps1` and produces:

- `dist\No2Rage-<version>-win64\` - the staged portable folder
- `dist\No2Rage-<version>-win64.zip` - the distributable archive, with the package folder as its single root

CMake passes `${PROJECT_VERSION}` from `project(No2Rage VERSION 1.0.1)`, so there is one authoritative release version. To invoke the script directly, add `-AppVersion 1.0.1`: `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package_windows.ps1 -BuildDir build -Config Release -AppVersion 1.0.1`. The output name and package version follow that same CMake value (`dist/` is ignored by Git).

Package contents: `No2Rage.exe`, `No2Rage-cli.exe`, `portable.marker`, `data\README.txt` (the package's `data\` folder starts otherwise empty so first run has safe defaults and a fresh database), `README.md`, `LICENSE`, `docs\*.md`, `third_party\sqlite\LICENSE.md`, `third_party\flag-icons\LICENSE.md`, and `SHA256SUMS.txt` with SHA-256 hashes of both executables.

`cmake --build build --config Release --target standalone_exe` additionally copies the current Release GUI target to `dist\No2Rage.exe`. The file is a generated, unversioned build output rather than the portable package itself; use `package_windows` for redistributable layouts, checksums, documentation, and `portable.marker`.

Notes:

- `CMakeLists.txt` sets `CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreaded$<$<CONFIG:Debug>:Debug>`, so Release executables link the MSVC runtime and C++ standard library statically. The package therefore needs no VC++ redistributable; the only DLL imports are inbox Windows components (Direct2D, DirectWrite, Winsock, IP Helper, User32, Kernel32, and the Windows API set).
- `portable.marker` is required for the deterministic `<package>\data` layout. Do not remove it when redistributing or the GUI falls back to working-directory-relative `data\`.
- The CLI executable keeps its existing behavior and paths (working-directory-relative `data\mnm.db`, default interval, alert defaults).
- To keep existing user data, close any running instance and copy the old `data\mnm.db` (plus `mnm.db-wal`/`mnm.db-shm` if present) and `data\gui-settings.cfg` into the package's `data\` folder before launching. Legacy version-1 to version-3 settings load read-only with compatible defaults and are migrated to version 4 only when Save Settings is clicked; malformed or unsupported files are never overwritten.
- Verification: build the ZIP, extract it to a directory outside the repository, and launch `No2Rage.exe` from an unrelated working directory. Confirm `data\mnm.db` and `data\mnm.db.lock` appear next to the executable (not in the working directory), Start/Stop writes cycles, settings persist across relaunch, and closing the window releases the lock and leaves a clean session. `No2Rage-cli.exe --help`, `--version`, and `--probe 127.0.0.1` should behave as before from any working directory.

## Generator notes

Use `cmake --help` to list generators. Use a separate build directory when switching generators or architectures. `CMAKE_EXPORT_COMPILE_COMMANDS` is enabled but Visual Studio generators do not emit `compile_commands.json`; use a Ninja generator with an x64 MSVC developer prompt if a compilation database is needed. The verified build uses Visual Studio, not Ninja.
