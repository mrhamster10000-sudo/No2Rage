# Project state - Stage 4.2 complete

`mnm_app --monitor [--interval <ms>] [--db <path>]` runs continuous monitoring from the Windows console executable with SQLite persistence, clean Ctrl+C shutdown, and a live per-target statistics display.

## Current implementation

- **Platform/build:** native x64 C++20 project using CMake. Core, application, logging, Windows ICMP, and storage components are separate static libraries. SQLite 3.55.0 is vendored under `third_party/sqlite` (public domain; see its `LICENSE.md`).
- **CLI:** `--help`, `--version`, `--probe <IPv4-literal>`, `--probe-all`, and `--monitor [--interval <ms>] [--db <path>]`. Defaults are 1000 ms and `data/mnm.db`. Existing commands retain their behavior.
- **Probing:** Windows IPv4 ICMP probes return success latency, timeout, cancellation, or a Win32/ICMP error. `run_probes` probes enabled targets sequentially and continues after timeout/error.
- **Targets:** validated IPv4 literals, unique IDs, display names, per-target timeout, enabled flag, and insertion order. Default targets are `4.2.2.4` and `8.8.8.8`. Target persistence is available through `SqliteCycleSink` load/add/edit/remove/set-enabled APIs.
- **Monitoring:** `MonitorController` runs non-overlapping cycles on one worker thread with an injectable clock, clean cancellation, optional callbacks, and a `CycleEventSink`. Sink failures are counted and do not stop monitoring. Thread-safe `MonitoringStatistics` tracks per-target attempted/successful/timeout/error counts, packet-loss percentage, min/average/max successful latency, and current consecutive failures. Cancelled probes are ignored; stats reset whenever `start()` begins a new session.
- **Live display:** `format_live_statistics` renders enabled targets in manager order with Sent, Received, Packet Loss %, Min / Avg / Max latency (successful probes only), Consecutive failures, and connection status (Pending, Online, or Offline). `--monitor` prints the table after the startup banner and refreshes it after every delivered cycle. A virtual-terminal console redraws the table in place as a footer; redirected and test streams receive plain snapshots. Console output remains protected by one mutex.
- **Sessions and storage:** schema v5 migrates stepwise from v1. Tables store targets, application sessions, monitor cycles, and probe results. Opening a database marks unfinished sessions unclean, starts a new active session, and preserves earlier records. Clean shutdown sets a UTC end time. Cycles carry `session_fk`; legacy rows stay unlinked. A partial unique index enforces `(session_fk, cycle_id)`.
- **Reliability and history:** SQLite uses WAL and a configurable `busy_timeout` (default 5000 ms). Failures return false without partial commits, increment `failure_count()`, and update `last_error()`. Read APIs: `list_sessions`, `find_session`, `list_cycles`, `list_cycle_results`, and `list_target_history`.
- **CLI monitor integration:** `--monitor` loads persisted targets, starts a session, prints each cycle and target result, and stores the same data. `ConsoleCycleSink` forwards events to `SqliteCycleSink` and owns console ordering. An exclusive `<db>.lock` prevents duplicate monitors for the same database. Ctrl+C/break stops the controller, joins the worker, and closes the session cleanly. Startup output is ordered safely with worker output, and the startup banner is printed only after the controller starts.

## Verification baseline

Debug and Release builds succeeded on Windows 11 x64 with Visual Studio 18 2026 Build Tools and CMake 4.5.2. All twelve CTest suites passed in both configurations:

`mnm.windows_icmp`, `mnm.storage`, `mnm.integration`, `mnm.monitor`, `mnm.statistics`, `mnm.display`, `mnm.runner`, `mnm.target`, `mnm.probe`, `mnm.version`, `mnm.arguments`, `mnm.logger`.

`mnm.storage` covers targets, sessions, history queries, transactional rollback, future-version rejection, and migrations from schema v1 through v5. `mnm.integration` covers monitoring persistence, concurrent reads, shutdown/reopen, busy-lock failure recovery, CLI cycles/results output, live statistics presence and refresh, clean session close, duplicate-monitor rejection, lock release, invalid arguments, and startup errors. `mnm.statistics` covers deterministic aggregation, packet loss, latency min/average/max, consecutive failures, ignored cancellations, target-ID keying, concurrent recording, and reset on controller restart. `mnm.display` covers status transitions, table columns and ordering, partial/total packet loss, pending targets, failure-only latency formatting, and disabled-target filtering. All integration tests use fake probe sources and a manual clock; no public internet access is required.

## Known limitations and roadmap

- Storage/session/history APIs are library-only; `mnm_app` does not yet expose target management or history browsing.
- Failed cycle deliveries are reported and counted but not retried.
- No database retention/pruning or export.
- Live statistics are console-only (no GUI or dashboard); statistics are session-scoped and not persisted across restarts.
- No advanced quality analytics (jitter/uptime), alerts, history UI, native GUI, tray, or charts.
- No hostname/DNS resolution, IPv6, diagnostics/repair suite, adapter management, installer, or packaging.
- Long-running resource use under production workloads has not been measured.
- The earlier PowerShell prototype is not part of the C++ implementation or build.

## Next recommended task

Add CLI history/session browsing and target management, then define database retention/pruning before expanding the native Windows UI.
