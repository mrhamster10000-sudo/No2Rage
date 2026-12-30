# No2Rage v1.0.0 intended GitHub release files

Upload these files to the GitHub Release:

1. `dist/No2Rage-Setup-1.0.0-x64.exe` - primary, single-file installer
2. `dist/SHA256SUMS.txt` - checksums for the release artifacts
3. `dist/No2Rage-1.0.0-win64.zip` - optional portable ZIP
4. `docs/RELEASE_NOTES.md` - copy into the GitHub Release description

The GitHub repository rename, remote update, commit, push, and published Release
are intentionally handled separately after these artifacts are reviewed.

## Required GitHub release name

```text
No2Rage v1.0.0
```

## Recommended GitHub Release body

```markdown
No2Rage v1.0.0 is a native Windows x64 network monitoring dashboard with
SQLite history, smart alerts, DNS management and benchmarking, connection
diagnostics, and a command-line monitoring tool.

**Primary download:** `No2Rage-Setup-1.0.0-x64.exe`

The installer is self-contained and requires no source code, CMake, Visual
Studio, Python, or VC++ redistributable. It installs to Program Files and keeps
all user settings and monitoring history under `%LOCALAPPDATA%\No2Rage`.
Upgrades and uninstalls preserve existing user data.

Please verify `SHA256SUMS.txt` before installing.
```
