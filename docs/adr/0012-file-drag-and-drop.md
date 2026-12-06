# ADR 0012: File drag and drop between local and remote windows

Status: accepted (2026-12-06). Builds on ADR 0009/0010 (seamless windows, desktop mode) and ADR 0011 (tiers).

## Goal

Drag files from any window to any window, wherever each one lives: from Dolphin on the local KDE desktop onto
Slack running on a Windows host; from a remote file manager onto a local app; from a window on host A onto a
window on host B in Desktop mode. The receiving application must see an ordinary native drop of real files.

## Model

A drag is split into **source**, **transfer** and **drop**:

1. **Source** produces a file manifest (names, sizes, mtime, directory structure) plus readable content:
   - local: the shell's Qt drop event (`text/uri-list`, local files only; remote URLs are refused).
   - remote, tier 1: the host agent detects a drag leaving the remote window. When the shell reports the pointer
     crossing out of a remote window frame with a button held, the agent places an invisible drop-target window
     under the remote cursor, receives the native drag (XDND on X11, OLE `IDropTarget` on Windows,
     `NSDraggingDestination` on macOS), and reports the manifest; content is pulled on demand.
   - remote, tier 0: no drag-out. Files copied on the remote are available through the RDP clipboard
     (copy/paste), which is the agentless equivalent.
2. **Transfer** moves bytes into a **staging directory on the receiving machine** and is mediated by core:
   - chunked, resumable per file, bounded (count, total size, path depth, name length), with progress and
     cancel in the shell, and flow control so it never starves frames or input.
   - controller ↔ tier 1 host: a dedicated transfer stream to the agent (not interleaved with the frame channel),
     inside the authenticated companion tunnel where one is used; scope `file.transfer`.
   - controller ↔ tier 0 Windows (RDP): clipboard file transfer (cliprdr `FileGroupDescriptorW` +
     `FileContentsRequest/Response`), served from file descriptors core opens and passes to the worker.
   - host A → host B: relayed through the controller (A → controller staging → B). Never host to host directly.
   - local receive: `$XDG_CACHE_HOME/rws/drops/<transfer id>/`; remote receive: the agent's per-user staging dir
     (`%LOCALAPPDATA%\RWS Host\drops\<id>`, `~/.cache/rws-host/drops/<id>`). Staged files are plain data: names
     sanitised for the receiving OS (no traversal, no reserved names, no control characters, length limits),
     executable bits cleared, Zone.Identifier (Mark of the Web) set on Windows. Staging is cleaned after a
     configurable time (default 24 h) and on host uninstall.
3. **Drop** delivers the staged files to the target window at the drop point:
   - local target: the shell starts a native `QDrag` with the staged files as `text/uri-list` as soon as the
     remote manifest is known (content is fetched while the user is still dragging; the drop completes when the
     files are staged; a spinner badge on the cursor shows progress).
   - remote target, tier 1: the agent injects a real native drag of the staged files and drives it with
     synthetic pointer input to the drop point (X11: act as XDND source; Windows: `DoDragDrop` with a `CF_HDROP`
     data object driven by `SendInput`; macOS: `NSDraggingSession` from a helper window). The target app sees a
     normal file drop.
   - remote target, tier 0 Windows: files are placed on the remote clipboard as a file list, the target window
     is clicked at the drop point and `Ctrl+V` is sent ("drop by paste"). Apps that accept pasted files (Slack,
     Teams, Explorer, Outlook, most chat and mail clients) receive them; the shell says when this fallback was
     used. The user can turn auto-paste off (files are then only placed on the clipboard).
   - remote target, tier 0 VNC (macOS Screen Sharing, plain VNC): unsupported; the drop is refused with a reason.

## Policy and security

- Every transfer passes the clipboard trust-zone policy (design §clipboard): same zone = allowed, cross-zone =
  confirmation in the shell (shows host names, file count and total size, never contents). Shielded or locked
  controller = refused. View-only sessions refuse drops.
- Audit: transfer id, direction, endpoints, file count, total bytes, outcome. File names are not audited by
  default.
- Nothing in a drop is ever executed or opened by RWS. The agent only writes inside its staging directory.
- Limits (defaults, configurable): 10 000 files, 20 GiB total, path depth 32, name 255 UTF-16 units.

## Amendment (2026-12-06): latency first — drop now, stream on demand

Copy-then-drop makes a 2 GB drop wait minutes before the target app sees anything. Instead:

1. **Lazy share, scoped to one drop.** The receiving side exposes the dropped files immediately as a read-only,
   per-transfer virtual tree whose content is fetched on demand; the drop is injected at once. Reads block only
   until the requested range arrives; requested ranges jump the queue ahead of background prefetch.
   - Windows `rws-host`: Cloud Files API placeholders (cfapi sync root under the per-user staging dir; per-user,
     no administrator rights, Windows 10 1709+). `FETCH_DATA` callbacks are served from the controller.
   - Linux agent: a FUSE mount of the transfer tree in the user's session (`fusermount3`), read-only.
   - Windows tier 0 (RDP): clipboard file streams are already pull-on-demand (`FileContentsRequest` with
     offsets), so drop-by-paste is lazy by construction; RDP drive redirection is the fallback for apps that
     want a path.
   - macOS `rws-host`: a loopback-only WebDAV endpoint served by `rws-host` from the tunnelled transfer and
     mounted with the OS's own WebDAV client (`mount_webdav`, no kernel extension), per-transfer random path and
     credentials, read-only. Staged copy where that fails.
   - anything without a lazy mechanism: staged copy (the original model).
   - Host A → host B: B's on-demand reads are forwarded through core to A as they arrive (core keeps a bounded
     cache, so a second reader does not re-fetch); nothing is fully staged on the controller first.
   - Why not SSHFS/SFTP or WebDAV end to end: the transport stays the transfer protocol over the existing
     authenticated channel (it serves only the manifest's files, so there is no browsable server filesystem to
     secure); file-sharing protocols are used only as a local front-end on the receiving OS where that OS has a
     built-in client. Windows' WebDAV redirector (WebClient) is avoided: it is not always running, has a default
     50 MB file-size limit that needs admin to raise, and is on Microsoft's deprecation path; SSHFS needs
     WinFsp/macFUSE installed with admin rights.
   - Local receive (remote → local drag): staged copy into the cache; the local `QDrag` starts as soon as the
     manifest arrives and small files are complete.
2. **Always hydrate to completion in the background.** Apps such as Slack read files asynchronously (upload after
   the drop); a share that disappears mid-read would corrupt that. Background prefetch runs until every file is
   local on the receiving machine, after which the files are ordinary staged files and the controller may
   disconnect. Until then, a controller disconnect makes pending reads fail with an I/O error (never wrong bytes).
3. **Speculative start.** When a drag hovers over a remote window for more than ~300 ms (or crosses its frame
   with files), the manifest and the first bytes of each small file are sent ahead; leaving or Esc cancels and
   deletes them. Small files first, then large files in order; chunks in parallel; zstd for compressible data.
4. **Securing the share.** No new listening sockets, no SMB/WebDAV: the share exists only inside the
   authenticated channel already in use (companion mTLS tunnel or the RDP session). It is read-only, contains
   exactly the manifest's files, is visible only to the receiving user (0700 / per-user sync root), has a random
   per-transfer id, is torn down on cancel, on hydration-complete (replaced by the real files), on session end
   and on expiry, and every remote read is accounted (bytes, count) in the transfer audit record. The controller
   serves reads only from file descriptors it opened at drag time for the listed files: a read cannot reach any
   other local file even if the remote side is compromised.

## Amendment (2026-12-06): affordances

- **Landing marker.** On drop, a floating marker appears at the drop point over the target window (tiles and
  Desktop mode, rendered by the shell above the remote surface): file icon (or a stack with a count), name /
  "N files", a thin progress bar, size and ETA, and a cancel button. Lazy drops show two states: "Available"
  (the app already has the files) with a background-hydration bar; staged drops show "Copying — drops when
  ready". It follows the window if the window moves, collapses to a small chip after a few seconds, and turns
  into an error chip with a reason on failure.
- **Transfers tray.** All active and recent transfers in the taskbar (Desktop mode) and the top rail (tiles),
  with per-transfer progress, pause/cancel and "show in folder" for local receives.
- **Drag feedback.** While dragging over a remote window the cursor badge says what will happen ("Drop on
  Windows Workstation", "Paste into Slack (RemoteApp)", "Not supported: VNC") and shows the speculative-start
  progress for small drops.
- Remote → local drops onto non-RWS local apps (Dolphin) cannot be overlaid on Wayland; progress shows in the
  tray and a desktop notification.

## Phasing

1. Wire protocol (seamless agent v4 transfer extension, incl. on-demand range reads with priority) +
   `libs/transfer` (manifests, chunking, range scheduler, staging, sanitisation, limits; pure, no Qt) + X11
   agent source/target + Linux FUSE lazy tree. Testable with Xvfb.
2. Core orchestration, shell drop/drag UX (landing marker, transfers tray, cursor badge, speculative start),
   RDP clipboard files (on-demand FileContents) + drop-by-paste. Testable with the Windows VM.
3. Windows `rws-host` (cfapi placeholders, OLE drop injection, drag-out) and macOS (staged).
