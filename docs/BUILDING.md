# Build on Windows with MSVC

Use Windows 10 or newer, x64 Visual Studio 2026 Build Tools (Desktop development with C++, MSVC and Windows SDK) and CMake 4.5.2 on PATH. No package manager or full Visual Studio IDE is needed. The Visual Studio generator discovers the toolchain; an ordinary PowerShell prompt works. Run from the repository root:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

This generator is multi-configuration: select Debug/Release at build and test time, not with `CMAKE_BUILD_TYPE`. CTest runs twelve offline suites covering Windows ICMP, storage, integration, monitoring, statistics, live display formatting, runner, targets, probes, version, arguments, and logging. Assertions remain active in Release. A missing test binary usually means that configuration has not been built; if no tests appear, configure with `-DBUILD_TESTING=ON`.

## Run from the repository root

```powershell
.\build\Debug\mnm_app.exe
.\build\Debug\mnm_app.exe --help
.\build\Debug\mnm_app.exe --version
.\build\Debug\mnm_app.exe --invalid
$LASTEXITCODE     # 2 for the invalid argument above
Get-Content .\logs\mnm.log
```

Use `build\Release` instead for the optimized executable. The working directory, not the executable's directory, determines the log location.

## Generator notes

Use `cmake --help` to list generators. Use a separate build directory when switching generators or architectures. `CMAKE_EXPORT_COMPILE_COMMANDS` is enabled but Visual Studio generators do not emit `compile_commands.json`; use a Ninja generator with an x64 MSVC developer prompt if a compilation database is needed. The verified build uses Visual Studio, not Ninja.
