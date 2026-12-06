# Windows packaging (controller)

`remotewm-setup.exe` — a per-user installer / uninstaller of the Windows controller (ADR 0016 decision 5), no
administrator rights: `%LOCALAPPDATA%\Programs\RemoteWM`, Start-menu shortcut, Settings > Apps entry, and
`remotewm-core` started at sign-in (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\RemoteWM Core`).

    scripts/winsdk.sh build && scripts/winsdk.sh deploy && scripts/winsdk.sh zip && scripts/winsdk.sh installer
    # -> $REMOTEWM_WIN_BUILD/dist/remotewm-setup.exe (+ RemoteWM-win64.zip, SHA256SUMS)

    remotewm-setup.exe [--quiet] [--no-start]
    remotewm-setup.exe --uninstall [--purge] [--quiet]     (also Settings > Apps > RemoteWM > Uninstall)

`setup/setup.cpp` is the stub; the deploy tree is appended as a zip with a 16-byte footer. User data
(`%LOCALAPPDATA%\RemoteWM`: database, DPAPI-sealed vault, settings) survives updates and uninstalls unless `--purge`.
The installer is unsigned: Windows SmartScreen warns until it is code-signed (ADR 0016 "Needs a decision").
The Windows *host* (`remotewm-host.exe --install`) is separate: hosts/remotewm-host/README.md.
