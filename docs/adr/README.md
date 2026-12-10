# Architecture decision records

| ADR | Title | Status |
|---|---|---|
| [0001](0001-cpp-qt.md) | C++23 with Qt 6 Quick | Accepted |
| [0002](0002-process-per-session.md) | One worker process per remote session | Accepted |
| [0003](0003-rdp-freerdp.md) | RDP via the FreeRDP library | Accepted |
| [0004](0004-rfb-in-house.md) | In-house RFB (VNC) client | Accepted |
| [0005](0005-credential-vault.md) | Credential vault | Accepted |
| [0006](0006-stable-canvas.md) | Stable Canvas default resolution policy | Accepted |
| [0007](0007-local-first-networking.md) | Local-first networking | Accepted |
| [0008](0008-virtual-desktop-projection.md) | Virtual desktop projection | Proposed |
| [0009](0009-seamless-application-windows.md) | Seamless application windows (experimental; written separately) | Accepted (experimental) |
| [0010](0010-desktop-mode-window-manager.md) | Desktop mode: RemoteWM as a window manager for remote application windows (multi-client, local placement) | Accepted |
| [0011](0011-endpoint-tiers-agentless-and-remotewm-host.md) | Endpoint tiers: agentless (RDP/VNC, RemoteApp) by default, installed `remotewm-host` for owned machines | Accepted |
| [0012](0012-file-drag-and-drop.md) | File drag and drop between local and remote windows (staged transfer, native drop injection, drop-by-paste fallback) | Accepted |
| [0013](0013-native-low-latency-stream.md) | Native low-latency stream for hosts running remotewm-host (UDP, low-delay hardware encode, local cursor) | Accepted and integrated |
| [0014](0014-remote-unlock-and-sign-in-before-login.md) | Remote unlock and sign-in before login (Windows host service, secure-desktop stream, scopes `unlock`/`logon`) | Accepted |
| [0015](0015-kde-plasma-wayland-endpoint.md) | KDE Plasma 6 on Wayland as a tier-1 endpoint (KWin script window model, zkde_screencast + PipeWire capture, fake_input, virtual output for headless, lock screen through the stream) | Accepted |
| [0016](0016-windows-controller.md) | Windows controller (llvm-mingw + Qt llvm-mingw cross-build, named-pipe IPC with core-brokered handles, sections for frame rings, job object + Low IL workers, DPAPI vault, per-user installer) | Accepted and verified in a Windows VM |

Template: Context / Decision / Consequences / Status. Open decisions that still need ADRs are listed in design section 50.
New ADRs take the next number; superseded ADRs are kept and marked.
