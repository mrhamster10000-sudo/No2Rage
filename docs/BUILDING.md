# Build on Windows with MSVC

Use Windows 10 or newer, x64 Visual Studio 2026 Build Tools (Desktop development with C++, MSVC and Windows SDK) and CMake 4.5.2 on PATH. No package manager or full Visual Studio IDE is needed. The Visual Studio generator discovers the toolchain; an ordinary PowerShell prompt works. Run from the repository root:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

This generator is multi-configuration: select Debug/Release at build and test time, not with `CMAKE_BUILD_TYPE`. CTest runs twenty-one offline suites covering Windows ICMP, storage, integration, monitoring, statistics, live display formatting, runner, targets, probes, version, arguments, logging, GUI settings, and the GUI's UI-neutral models and background history/quality controller. Assertions remain active in Release. A missing test binary usually means that configuration has not been built; if no tests appear, configure with `-DBUILD_TESTING=ON`.

## Run from the repository root

```powershell
.\build\Debug\mnm_app.exe
.\build\Debug\mnm_app.exe --help
.\build\Debug\mnm_app.exe --version
.\build\Debug\mnm_app.exe --invalid
$LASTEXITCODE     # 2 for the invalid argument above
Get-Content .\logs\mnm.log
```

Use `build\Release` instead for the optimized executable. For the CLI, the working directory, not the executable's directory, determines the log and default `data\mnm.db` location.

The GUI (`mnm_gui_app.exe`) also keeps `data\mnm.db` and `data\gui-settings.cfg` relative to the working directory in a normal development build. When a file named `portable.marker` is present next to `mnm_gui_app.exe` (as in the portable package), it uses `data\` next to the executable instead, regardless of the working directory.

## Portable Windows x64 Release package

Build the Release configuration and then run the packaging target:

```powershell
cmake --build build --config Release --parallel
cmake --build build --config Release --target package_windows
```

The target runs `scripts/package_windows.ps1` and produces:

- `dist\mobin-network-monitor-<version>-win64\` - the staged portable folder
- `dist\mobin-network-monitor-<version>-win64.zip` - the distributable archive, with the package folder as its single root

The script can also be run directly: `powershell -NoProfile -ExecutionPolicy Bypass -File scripts\package_windows.ps1 -BuildDir build -Config Release`. The version is read from `src\core\version.cpp`, so the package name follows the application version automatically (`dist/` is ignored by Git).

Package contents: `mnm_gui_app.exe`, `mnm_app.exe`, `portable.marker`, `data\README.txt` (the package's `data\` folder starts otherwise empty so first run has safe defaults and a fresh database), `README.md`, `LICENSE`, `docs\*.md`, `third_party\sqlite\LICENSE.md`, and `SHA256SUMS.txt` with SHA-256 hashes of both executables.

Notes:

- `CMakeLists.txt` sets `CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreaded$<$<CONFIG:Debug>:Debug>`, so Release executables link the MSVC runtime and C++ standard library statically. The package therefore needs no VC++ redistributable; the only DLL imports are inbox Windows components (Direct2D, DirectWrite, Winsock, IP Helper, User32, Kernel32, and the Windows API set).
- `portable.marker` is required for the deterministic `<package>\data` layout. Do not remove it when redistributing or the GUI falls back to working-directory-relative `data\`.
- The CLI executable keeps its existing behavior and paths (working-directory-relative `data\mnm.db`, default interval, alert defaults).
- To keep existing user data, close any running instance and copy the old `data\mnm.db` (plus `mnm.db-wal`/`mnm.db-shm` if present) and `data\gui-settings.cfg` into the package's `data\` folder before launching. Version-1 settings load with the dark theme and are migrated to version 2 only when Save Settings is clicked; malformed or unsupported files are never overwritten.
- Verification: build the ZIP, extract it to a directory outside the repository, and launch `mnm_gui_app.exe` from an unrelated working directory. Confirm `data\mnm.db` and `data\mnm.db.lock` appear next to the executable (not in the working directory), Start/Stop writes cycles, settings persist across relaunch, and closing the window releases the lock and leaves a clean session. `mnm_app.exe --help`, `--version`, and `--probe 127.0.0.1` should behave as before from any working directory.

## Generator notes

Use `cmake --help` to list generators. Use a separate build directory when switching generators or architectures. `CMAKE_EXPORT_COMPILE_COMMANDS` is enabled but Visual Studio generators do not emit `compile_commands.json`; use a Ninja generator with an x64 MSVC developer prompt if a compilation database is needed. The verified build uses Visual Studio, not Ninja.
