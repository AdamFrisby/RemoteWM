# ADR 0016: Windows controller

Status: accepted (2026-12-07), implementation in progress (phases below). Builds on ADR 0001 (C++23 + Qt 6),
0002 (process per session), 0005 (vault), 0007 (local-first), 0012 (file drag and drop), 0013 (native stream).

## Context

The controller — `remotewm-core`, `remotewm-shell` (tiles and Desktop mode), the workers (`remotewm-rdp-worker`,
`remotewm-vnc-worker`, `remotewm-stream-worker`) and the `remotewm` CLI — is Linux-only. The user drives a fleet of KDE
Plasma (Wayland) Mini PCs from a KDE desktop **and from a Windows laptop**; the laptop needs a native controller with
the same security properties: per-session sandboxed workers, credentials only in a sealed vault and delivered
one-shot, frame rings that a worker cannot resize under the shell, a same-user-only local API, shield on lock / sleep.

The Linux implementation leans on things Windows does not have: `SCM_RIGHTS` descriptor passing on `AF_UNIX`
sockets (IPC, credentials, frame rings), sealed `memfd`s (frame rings), `SO_PEERCRED`, logind / ScreenSaver D-Bus
signals (lock, sleep), libsecret (vault key), libpulse (RDP audio), Wayland / X11 shortcut inhibition. Most of the
code is already portable (Qt, protobuf, the protocol libraries); `libs/stream` and `apps/companion` already build
for Windows inside `remotewm-host` (static mingw-w64 GCC, `docker/mingw.Dockerfile`).

## Decisions

### 1. Toolchain: llvm-mingw cross-compiled from Linux, Qt's own llvm-mingw build

- **Compiler**: [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (Clang + lld + libc++ + UCRT), a pinned
  release (`20261104`, Clang 23), downloaded by `scripts/winsdk.sh` with a pinned SHA-256 and run inside a small
  Ubuntu 26.04 tools image (`docker/win.Dockerfile`). Everything builds on the Linux dev host and on `ubuntu-latest`
  CI; no Windows machine is needed to produce a release.
- **Qt**: the Qt Company's prebuilt **Qt 6.10.2 `win64_llvm_mingw`** (built with llvm-mingw 17, UCRT, libc++), fetched
  with `aqtinstall` (pinned version; aqt verifies the archives against the mirror's SHA-256 metadata), plus
  **`linux_gcc_64` 6.10.2** as `QT_HOST_PATH` for `moc` / `rcc` / `qmlcachegen` / `qsb` — the same Qt version the Linux
  dev image ships, so QML and private-header use (QRhi, QPA native interface) behave identically. Qt stays LGPL and
  dynamically linked (ADR 0001): Qt DLLs and plugins are deployed next to the executables by `scripts/winsdk.sh
  deploy` (no `windeployqt` needed; the list is explicit and checked). Our binaries are built with a newer libc++
  than Qt's; libc++'s DLL ABI is stable and backwards compatible, so the newer `libc++.dll` / `libunwind.dll` from
  our toolchain are shipped and serve Qt too.
- **Third-party libraries**: cross-built by `scripts/winsdk.sh deps` from sha256-pinned source tarballs into a
  versioned prefix (default `/mnt/data/RemoteWM/win-sdk/<sdk-version>/prefix`, cached in CI by the script's hash):
  zlib, protobuf 3.21.12 (matches the dev image's `protoc`), SQLite (amalgamation), libsodium, OpenSSL 3.5,
  zstd, lz4, libjpeg-turbo, ngtcp2 (+ `ngtcp2_crypto_ossl`), nlohmann_json, GoogleTest, FreeRDP 3.33.1 with
  our patches (client libraries only; H.264 through **Media Foundation** — Windows' own licensed decoder — and
  **OpenH264 runtime-loaded** as on Linux: the user may drop Cisco's `openh264-2.6.0-win64.dll` next to the worker),
  and an LGPL-only FFmpeg (h264/hevc/av1 decoders + D3D11VA) for the stream worker. All static except Qt and FFmpeg
  (LGPL: DLLs). Licences go to `third_party/manifest.lock` as each library lands.
- **Rejected**:
  - *MSVC + vcpkg, native in the Windows VM*: not reproducible from the Linux host or `ubuntu-latest`, Qt from vcpkg is
    an hours-long build, MSVC Build Tools have licence terms for CI images, and the code base relies on GCC/Clang
    flags and attributes. A `windows-latest` job may still compile with MSVC later as a portability check.
  - *Ubuntu's mingw-w64 GCC (as `remotewm-host`)*: GCC 13 lacks C++23 library pieces we use, and its CRT is
    `msvcrt` while Qt's MinGW/llvm-mingw builds are UCRT — mixing CRTs across the Qt boundary is unsafe.
    `remotewm-host` keeps its static GCC build (it links no Qt); moving it to llvm-mingw is optional later.
  - *Building Qt from source for Windows*: possible with the same toolchain, but hours per CI cache miss for no gain
    while the official binaries exist.
- **Tests**: unit tests are cross-built and run **under Wine** on the Linux host / `ubuntu-latest`
  (`scripts/winsdk.sh test`), and the same binaries run **natively** on `windows-latest` (artifact hand-off), where
  named pipes, handle duplication, DPAPI and job objects behave like the real thing. Tests that need real Windows
  semantics Wine lacks are labelled `win-native` and skipped under Wine.

### 2. Platform mapping

| Concern | Linux | Windows |
|---|---|---|
| Local API + worker IPC | `AF_UNIX` stream, `SCM_RIGHTS` | **Named pipes** (`QLocalServer` / `QLocalSocket`), same framing; see 3 |
| Peer identity | `SO_PEERCRED` uid | `GetNamedPipeClientProcessId` / `…ServerProcessId` → process token user SID == ours |
| IPC endpoint privacy | `$XDG_RUNTIME_DIR/remotewm` 0700 | pipe name per user (`remotewm-<SID hash>-core`, workers `…-w-<session>-<random>`), DACL = current user only, `FILE_FLAG_FIRST_PIPE_INSTANCE`, remote clients rejected (`PIPE_REJECT_REMOTE_CLIENTS`) |
| Descriptor passing | `SCM_RIGHTS` | handles duplicated **by core** (`DuplicateHandle`), values in-band; see 3 |
| Frame rings | sealed `memfd` (no grow / shrink / reseal) | unnamed pagefile-backed **section** (`CreateFileMapping`, `SEC_COMMIT`): a section's size is fixed at creation, which is the seal. Core validates the handle (`NtQuerySection`: committed, not file-backed, exact size) before relaying it; the shell gets a duplicate with `SECTION_MAP_READ | SECTION_MAP_WRITE | SECTION_QUERY` only (no `WRITE_DAC`, no `SECTION_EXTEND_SIZE`) |
| Credential one-shot channel | `socketpair`, peer uid check | anonymous pipe (`CreatePipe`, ≥ 64 KiB buffer): core writes the secret once and closes; the read end is duplicated into the one worker; the uid check is replaced by "only core can put a handle into that worker" |
| Worker spawn | `QProcess` | `QProcess` with a `CreateProcessArgumentsModifier`: `STARTUPINFOEX` with `PROC_THREAD_ATTRIBUTE_JOB_LIST` (job object), `PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY` (no child processes), `PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY` (no extension points, image load from system / app dir only, strict handle checks), `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` (only stdio) |
| Worker sandbox | none yet (P1, AUTH-014) | **job object** (kill on core exit, 1 active process, memory cap, UI limits: no clipboard, no global atoms, no desktop switching, no foreign USER handles) + the worker **drops itself to Low integrity** right after its IPC handshake (before touching network data); **AppContainer** (with `internetClient` + `privateNetworkClientServer`) is the follow-up once drive redirection and audio are brokered |
| Core autostart | systemd user unit / XDG autostart | `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` (per user, no admin); the shell also starts core on demand |
| Vault key sealer | libsecret | **DPAPI**, user scope (`CryptProtectData`, `CRYPTPROTECT_UI_FORBIDDEN`, application entropy), blob in `<data-dir>/vault.key.dpapi`; passphrase sealer unchanged; fails closed like Linux |
| Lock / sleep | logind `Lock`/`Unlock`, `PrepareForSleep`; ScreenSaver | `WTSRegisterSessionNotification` (`WTS_SESSION_LOCK/UNLOCK`, also logoff / disconnect), `RegisterSuspendResumeNotification` + `WM_POWERBROADCAST` (`PBT_APMSUSPEND`, `PBT_APMRESUMEAUTOMATIC`) on a message-only window in core |
| RDP audio out | libpulse-simple | **WASAPI** shared mode, event driven |
| Clipboard | Qt (Wayland/X11) | Qt (`QClipboard`, Win32 backend) — no change |
| Shortcut inhibition (Alt+Tab, Win, Alt+Esc, Ctrl+Esc …) | Wayland keyboard-shortcuts-inhibit | `WH_KEYBOARD_LL` hook while a capturing remote surface has focus: system keys are swallowed and re-injected into the shell's own input path, so the Leader still works locally. **Ctrl+Alt+Del** (and Win+L) is the secure attention sequence: no user-mode program can capture it; the user sends it with `session.special_key.send` (palette / Leader) |
| Pointer lock / relative motion | Wayland pointer-constraints | `ClipCursor` to the surface + Raw Input (`WM_INPUT`) |
| Native scancodes | evdev (+8) | set-1 make codes with the `0xE0` extended flag (`QKeyEvent::nativeScanCode`) → HID usages |
| Local cursor | Qt | Qt (`QCursor` from the remote shape) |
| HiDPI | Qt | **Per-Monitor-v2** declared in the embedded application manifest (also UTF-8 active code page, long paths, Win10/11 `supportedOS`) |
| File drop in (Explorer → remote) | Qt DnD | Qt DnD (`CF_HDROP` → file URLs) — no change |
| Drag out (remote → Explorer) | `text/uri-list` of staged files | phase 2: copy fallback (stage, then a real `CF_HDROP` drag / "save to…"); phase 3: lazy **virtual files** (`CFSTR_FILEDESCRIPTORW` + `CFSTR_FILECONTENTS` `IStream` pulling from core) or Cloud Files placeholders under a per-user sync root (ADR 0012 amendment) |
| Data / cache / runtime dirs | XDG | `QStandardPaths`: `%LOCALAPPDATA%\RemoteWM` (data), `%LOCALAPPDATA%\RemoteWM\cache\drops` (received files, Mark of the Web set), no runtime dir needed for pipes |
| Executables | ELF, `$ORIGIN` RPATH | PE, DLLs next to the executables; core / shell / workers are `WIN32` subsystem (no console flash), the CLI is a console program |

### 3. Handles over IPC: core is the only duplicator

`AF_UNIX` on Windows has no `SCM_RIGHTS`, so there is no reason to bypass `QLocalSocket` there; the `Connection`
class keeps its API (`sendWithFds`, `takeReceivedFds`, `ReceivedFds` with `int`s — a kernel handle's value fits
in 32 bits by Windows contract, `HandleToLong` / `LongToHandle`) and its framing (the header word's 3-bit count),
and on Windows the frame carries the count's handle values in-band right after the header word.

Who duplicates is fixed by role, never by what a peer claims:

- **Core** (every connection accepted by core's servers is in *broker* mode) **pushes** handles it sends: it opens
  the peer (pid from the pipe, user SID checked) with `PROCESS_DUP_HANDLE` and duplicates its private copy into the
  peer; the values sent are valid in the peer. It **pulls** handles it receives: the values are the peer's own, and
  core duplicates them out of the peer with `DUPLICATE_CLOSE_SOURCE`.
- **Peers** (workers, shell, CLI) never open core: they send their own handle values (a private duplicate that core
  closes remotely) and receive ready-to-use handles.

So a sandboxed (Low IL) worker never needs a handle to core; a peer cannot make core act on a handle value of core's
choosing (core always interprets incoming values in the peer's process); and core already trusts nothing a worker
sends (the ring section is validated after the pull). A peer that sends but whose handle core never pulls (core gone)
leaks that handle until it exits — bounded by the worker's lifetime.

### 4. Security properties kept (and where Windows differs)

- Same-user local API: pipe DACL + `PIPE_REJECT_REMOTE_CLIENTS` + peer token SID check on both sides (Linux: socket dir
  0700 + `SO_PEERCRED`). Pipe-name squatting by another same-user process is in the same trust domain as on Linux
  (same uid can replace the socket); the client still verifies the server's SID.
- Workers never see the vault or database; one credential per worker, one-shot (unchanged).
- Frame rings cannot change size under the reader (sections are fixed-size); the shell's handle carries no rights to
  change the section's security or size.
- Secrets never on command lines / environment / files: the worker token still travels on stdin.
- Crash dumps: core and workers call `SetErrorMode` + exclude themselves from WER dumps
  (`WerAddExcludedApplication` is per-user, no admin) — like `prctl(PR_SET_DUMPABLE, 0)` intent on Linux.
- **Stronger than Linux today**: worker job object + Low IL (Linux workers are not OS-sandboxed yet).
- **Weaker / different**: DPAPI keys are tied to the user's logon secret — an administrator *password reset* loses
  the vault key (the vault stays locked; credentials must be entered again). Documented, not worked around.

### 5. Installer and distribution

Per-user, no administrator rights, into `%LOCALAPPDATA%\Programs\RemoteWM`: a self-contained `remotewm-setup.exe`
(our own small Win32 program carrying the zipped deploy tree, like `remotewm-host --install`) that copies the tree,
creates the Start-menu shortcut, the `HKCU\…\Uninstall\RemoteWM` entry and the core Run key, and uninstalls the
same way. **MSIX** is not used for now: it requires a signing certificate even for side-loading.
**Code signing** (Authenticode; OV/EV certificate or Azure Trusted Signing) is a **user decision**: unsigned
downloads get SmartScreen's "Windows protected your PC" until reputation builds, and some corporate policies refuse
unsigned per-user installs.

### 6. Phases

1. Libraries + core + CLI build for Windows; their unit tests pass under Wine (and natively in the VM).
2. Workers + shell run in the Windows 11 VM as a controller: tiles with VNC and RDP to the Linux VMs, Desktop mode with
   the XFCE agent, the native stream to a Linux stream host.
3. Installer, GitHub Actions Windows job (cross-build on `ubuntu-latest`, tests under Wine, native test run on
   `windows-latest`), drag-out to Explorer, AppContainer workers.

## Consequences

- One more SDK to maintain (toolchain + Qt + deps pins in `scripts/winsdk.sh`), all reproducible from Linux.
- Linux code paths stay as they are; Windows code lives in `*_win.cpp` files selected by CMake, behind the existing
  abstractions (`Connection`, `FrameRing*`, `KeySealer`, `NativeCaptureBackend`, the lock watcher); shared headers
  only grow small portability helpers (`remotewm/base/platform.h`).
- Tests that exercise POSIX-only behaviour (fork, `SCM_RIGHTS` edge cases, memfd seals) are Linux-only; their
  Windows counterparts test the handle broker and section validation.
- Shipping a Windows build makes code signing and SmartScreen reputation a product concern (decision 5).
