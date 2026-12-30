# No2Rage v1.0.1 release notes

No2Rage is a native Windows x64 network monitoring application with a
Direct2D/DirectWrite dashboard, SQLite history, smart alerts, read-only
connection information, DNS management, and a command-line monitoring tool.

## What's changed in v1.0.1

- Replaced the IPify public-address lookup with IPWho
  (`https://ipwho.is/`), which is reachable on networks where IPify is
  inaccessible, including some Iranian internet connections.
- Connection Information now retrieves the public IP address and
  geolocation/network details in one IPWho request instead of separate IPify
  discovery and per-address IPWho requests.
- Unsafe responses are handled without affecting the rest of the dashboard:
  `success: false`, timeouts, malformed JSON, and network errors surface as
  lookup errors and are retried only according to the existing bounded rules.
- UI layout, data presentation, local storage, and upgrade behavior are
  unchanged.

## Primary release download

- `No2Rage-Setup-1.0.1-x64.exe`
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
Get-FileHash .\No2Rage-Setup-1.0.1-x64.exe -Algorithm SHA256
Get-Content .\SHA256SUMS.txt
```
