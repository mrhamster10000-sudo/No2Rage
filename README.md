# MOBIN NETWORK MONITOR

Native C++20/CMake network monitoring implementation in the **MOBIN NETWORK SUITE** repository. It provides a Windows console application with IPv4 ICMP probing, repeatable monitor cycles, and local SQLite persistence. No GUI or diagnostics suite is implemented yet.

## Features

- **CLI:** `--help`, `--version`, `--probe <IPv4-literal>`, `--probe-all`, and `--monitor`.
- **ICMP probing:** one-shot, single-target or sequential multi-target probes on Windows.
- **Targets:** validated targets with per-target IPv4 address, timeout, enabled flag, and insertion order. Defaults are `4.2.2.4` and `8.8.8.8`; changes persist in SQLite.
- **Monitoring:** `MonitorController` runs sequential cycles on one worker thread, waits between cycles, continues after timeout/error results, and exposes storage-delivery failures without stopping monitoring. Per-target session statistics (attempts, successes, timeouts, errors, packet loss, successful latency min/avg/max, consecutive failures) are exposed through `MonitorController::statistics()`.
- **Live statistics:** `--monitor` displays a per-target table with Sent, Received, Packet Loss %, Min / Avg / Max latency, Consecutive failures, and connection status (Pending/Online/Offline). It refreshes after every cycle; on a virtual-terminal console the footer is redrawn in place, while redirected output receives plain snapshots.
- **Storage:** `SqliteCycleSink` stores cycles and per-target results transactionally in SQLite. Schema versions migrate stepwise from v1 to v5, using WAL mode and a configurable `busy_timeout` (default 5000 ms).
- **Sessions and history:** each run creates an application session; unfinished sessions are marked unclean on the next open, clean shutdown sets the UTC end time, and cycles are unique per `(session, cycle_id)`. Read APIs expose sessions, cycles, cycle results, and target history.
- **Runtime safety:** an exclusive per-database lock file prevents two monitor processes from using the same database. Ctrl+C stops monitoring, joins the worker, and closes the session cleanly.
- **Offline tests:** twelve CTest suites cover core contracts, probes, targets, monitoring, statistics, live display formatting, SQLite migrations/storage, and CLI/database integration using fake probe sources and a manual clock.

## Build

Requirements: Windows 10 or newer x64, Visual Studio 2026 Build Tools (Desktop development with C++, MSVC and Windows SDK), and CMake 4.5.2 on `PATH`. The project requires CMake 3.20 or newer and C++20.

From the repository root:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

See [docs/BUILDING.md](docs/BUILDING.md) for build notes and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for component structure.

## Usage

```powershell
.\build\Debug\mnm_app.exe --help
.\build\Debug\mnm_app.exe --version
.\build\Debug\mnm_app.exe --probe 127.0.0.1
.\build\Debug\mnm_app.exe --probe-all
.\build\Debug\mnm_app.exe --monitor --interval 1000 --db data/mnm.db
```

`--monitor` defaults to a 1000 ms interval and `data/mnm.db`. It loads persisted targets, prints each cycle and target result to the console, refreshes the live per-target statistics table after each cycle, and writes the same records to SQLite. Local databases, WAL/SHM files, lock files, logs, test scratch directories, and build outputs are ignored by Git.

## Status and roadmap

Completed:
- **Stage 1:** CLI lifecycle, version/help, logging.
- **Stage 2:** probe contract, Windows ICMP probe, target model, probe runner.
- **Stage 3.0-3.4:** SQLite storage, persistent targets, application sessions, session-linked cycles, history read APIs, WAL/busy-timeout reliability, integration tests.
- **Stage 4.0:** `mnm_app --monitor` connects persistent monitoring to the executable with clean Ctrl+C shutdown and duplicate-session protection.
- **Stage 4.1:** thread-safe per-target monitoring statistics with packet-loss and latency summaries, consecutive failures, cancellation handling and session reset.
- **Stage 4.2:** live per-target statistics table during `--monitor`, refreshed after each cycle with in-place footer redraw on capable consoles.

Not yet implemented:
- CLI target management and history/session browsing.
- Database retention or pruning.
- Advanced quality analytics (jitter/uptime), alerts, and reports/exports.
- Native Windows GUI, tray integration, and charts.
- Hostname/DNS resolution, IPv6, diagnostics/repair tools, adapter management, installer/packaging.

The earlier PowerShell prototype is not part of this C++ build.

## Documentation

- [Architecture](docs/ARCHITECTURE.md)
- [Building](docs/BUILDING.md)
- [Probe contract](docs/PROBE_CONTRACT.md)
- [Project state](PROJECT_STATE.md)

## License

Project code is licensed under the MIT License; see [LICENSE](LICENSE). The vendored SQLite 3.55.0 amalgamation is in the public domain; see [third_party/sqlite/LICENSE.md](third_party/sqlite/LICENSE.md).
