# No2Rage v1.0.2 release notes

No2Rage is a native Windows x64 network monitoring application with a
Direct2D/DirectWrite dashboard, SQLite history, smart alerts, read-only
connection information, DNS management, and a command-line monitoring tool.

## What's changed in v1.0.2

- **Simplified DNS Benchmark:** the benchmark panel now opens to a compact
  per-server ICMP Ping view showing each provider name/address, live Ping
  status, latest RTT, average RTT, jitter, and packet loss.
- **Honest live Ping results:** a real ICMP echo reply shows green
  `Reachable` Ping even when every DNS query fails; DNS failures never make
  Ping red. RTT is ICMP round-trip time, not DNS query time. Unsupported,
  blocked, or not-sent ICMP stays neutral (`Unavailable`) and is excluded
  from loss. Unavailable metrics show `N/A` instead of fabricated values, and
  IPv4/IPv6 servers keep separate results.
- **Collapsed `Advanced Diagnostics`:** UDP/53 and TCP/53 toggles, query
  hostname, request counts, concurrency, detailed DNS response
  classification, progress/comparison details, and per-target diagnostics are
  available under an optional `Advanced Diagnostics` section that is closed
  by default. The existing benchmark engine and diagnostics remain intact.
- **Per-server `Apply DNS`:** each DNS catalog row now offers an `Apply DNS`
  action beside `Test`. It opens the existing explicit confirmation showing
  the provider, addresses, target adapter, protocols, and changed settings;
  nothing is applied without confirmation. It reuses the existing DNS Manager
  validation, optional UAC elevation, rollback, and Windows read-back flow,
  and leaves other protocols and adapter settings unchanged.
- **DNS Benchmark accuracy retained:** direct UDP/TCP timing keeps the first
  successful response separate from later cache-affected samples, validates
  the query hostname before starting, and retains detailed DNS response
  classification and cancellation/partial-result behavior.

## Primary release download

- `No2Rage-Setup-1.0.2-x64.exe`
- A single self-contained Inno Setup installer
- No CMake, Visual Studio, Python, source code, ZIP extraction, or VC++
  redistributable is required on the target computer

## Installed files

The installer places these files in the selected application directory
(default: `C:\Program Files\No2Rage`):

- `No2Rage.exe` - GUI and DNS elevation helper
- `No2Rage-cli.exe` - command-line tool
- `no2rage-install.marker` - forces per-user data storage
- `README.md`
- `LICENSE.txt`
- `THIRD-PARTY-NOTICES.txt`
- `licenses/sqlite-license.md`
- `licenses/flag-icons-license.md`
- `unins000.exe` and `unins000.dat`

Shortcuts:

- Start Menu folder `No2Rage`
- Start Menu application shortcut
- Start Menu command-line help shortcut
- Desktop application shortcut (enabled by default)

## Data and upgrade safety

Settings, monitoring history, DNS catalog state, rollback state, and narrowly
scoped DNS operation files remain stored under:

```text
%LOCALAPPDATA%\No2Rage
```

They are not stored under Program Files. Installing, upgrading, or reinstalling
does not overwrite existing user data. Uninstalling removes only
installer-owned application files, shortcuts, and uninstall registry entries;
settings and monitoring history remain available for a later reinstall.

## Release checksums

`SHA256SUMS.txt` is generated in the same `dist` directory as the installer.
Verify the setup executable before installing:

```powershell
Get-FileHash .\No2Rage-Setup-1.0.2-x64.exe -Algorithm SHA256
Get-Content .\SHA256SUMS.txt
```
