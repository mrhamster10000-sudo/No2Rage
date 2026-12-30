# Architecture

Build dependencies (the arrows mean "uses"):

```text
mnm_app (main) --> mnm_application --> mnm_core
                                   --> mnm_logging
                                   --> mnm_storage --> mnm_core
                                                   --> mnm_sqlite (vendored SQLite)
                                   --> mnm_icmp --> mnm_core (Windows only)
```

`main` adapts argv to non-owning string views and supplies the process streams. Stream parameters let application code run in tests without redirecting process-wide state.

- **`mnm_core`** owns product identity, version, probe contracts, probe runner value types, and the target model. It requires neither infrastructure nor Windows headers.
- **`mnm_logging`** owns the synchronous UTC console/file logger. A logger borrows a console stream and owns its append-mode file stream; a mutex protects complete entries for threads sharing that instance. Logging is unbounded and non-rotating, with console fallback on file failure.
- **`mnm_application`** coordinates CLI handling, `MonitorController`, monitoring cycles, `CycleEventSink` delivery, thread-safe per-target `MonitoringStatistics`, and live statistics display formatting. `MonitorController` runs sequential non-overlapping cycles on one worker thread and supports configurable clocks, cancellation, optional callbacks, and sink-failure counting. `--monitor` renders enabled targets in manager order and refreshes the table after each cycle, using an in-place footer on capable consoles. On Windows it also uses `mnm_icmp` for IPv4 echo probes.
- **`mnm_storage`** implements `SqliteCycleSink`, `InstanceLock`, and legacy user-data directory migration (staged, verified SQLite backup with WAL/SHM handling, no overwrite, source preserved). It owns SQLite schema migration, transactional cycle/result writes, persistent targets, application sessions, history read APIs, WAL/busy-timeout configuration, and per-database lock files. SQLite is vendored as a static C library in `third_party/sqlite` under its public-domain license.
- **`mnm_app`** (output `No2Rage-cli.exe`) is the console executable. `--probe`, `--probe-all`, `--monitor`, `--help`, and `--version` are handled within the application layer.
- **`mnm_gui_app`** (output `No2Rage.exe`) is the native Win32/Direct2D GUI executable under `src/ui/win32`. It hosts `MonitoringHost`, `HistoryQualityController`, `ConnectionInfoController`, and `DnsController`; UI-neutral models and controllers live in `mnm_application`. The DNS page imports the embedded catalog resource (`IDR_DNS_CATALOG_SEED`) into `DnsCatalog`, persists user catalog state and rollback records in the writable data directory, and performs adapter/DNS/flush operations through `DnsSystemApi`, `DnsElevationRunner`, and `DnsFlushRunner` on a worker thread. Documented Windows APIs are isolated in `src/infrastructure/windows_dns.cpp`; the same executable supports a hidden, narrowly scoped `--dns-operation` helper mode launched through UAC only for an explicitly confirmed change.

The monitor writes each completed cycle through `CycleEventSink`; `No2Rage-cli.exe --monitor` uses `ConsoleCycleSink` to print output and forward to `SqliteCycleSink`. Failed storage deliveries are counted and reported without stopping monitoring. Ctrl+C requests stop, joins the worker, and then closes the active session cleanly.

## Future integration (not implemented)

A future native GUI should submit commands to the application layer and receive observation snapshots or events marshalled onto its UI thread. It should not call a ping API, wait on workers, or issue database queries directly. Quality analytics and retention policies should be added behind dedicated core/storage APIs before expanding the UI.
