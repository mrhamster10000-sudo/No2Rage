# No2Rage v1.0.0 release notes

No2Rage is a native Windows x64 network monitoring application with a
Direct2D/DirectWrite dashboard, SQLite history, smart alerts, read-only
connection information, DNS management, and a command-line monitoring tool.

## Primary release download

- `No2Rage-Setup-1.0.0-x64.exe`
- A single self-contained Inno Setup installer
- No CMake, Visual Studio, Python, source code, ZIP extraction, or VC++
  redistributable is required on the target computer

## Highlights

- Native Win32 + Direct2D + DirectWrite dashboard
- Live monitoring, History, Internet Quality, Targets, DNS Manager, and Settings
- IPv4 ICMP and hostname target support
- SQLite persistence with v1-to-v5 schema migrations
- Session, target, packet-loss, jitter, and recovery alert categories
- Read-only connection diagnostics and hourly internet-quality analysis
- Public IPv4/IPv6, approximate IP-based location, and provider-reported ISP
- DNS catalog with 84 supplied entries, direct DNS benchmarking, adapter DNS
  management, rollback support, and DNS cache flush
- Dark and Light themes, red/blue/mono accents, density and motion controls
- Floating navigation labels that do not resize the sidebar
- Per-machine Program Files installation with user data kept in
  `%LOCALAPPDATA%\No2Rage`
- Legacy `%LOCALAPPDATA%\MOBIN Network Monitor\data` migration preserved
- `No2Rage-cli.exe` for command-line probing, monitoring, and history analysis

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
scoped DNS operation files are stored under:

```text
%LOCALAPPDATA%\No2Rage
```

They are not stored under Program Files. Installing, upgrading, or reinstalling
does not overwrite existing user data. Uninstalling removes only
installer-owned application files, shortcuts, and uninstall registry entries;
settings and monitoring history remain available for a later reinstall.

## Optional secondary artifact

`No2Rage-1.0.0-win64.zip` provides the same application as a portable folder.
Unlike the installer, the portable package contains `portable.marker` and
stores its data in the `data` folder beside the executables.

## Release checksums

`SHA256SUMS.txt` is generated in the same `dist` directory as the installer.
Verify the setup executable before publishing or installing:

```powershell
Get-FileHash .\No2Rage-Setup-1.0.0-x64.exe -Algorithm SHA256
Get-Content .\SHA256SUMS.txt
```
