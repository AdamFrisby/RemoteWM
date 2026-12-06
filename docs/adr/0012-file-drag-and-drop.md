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

## Phasing

1. Wire protocol (seamless agent v4 transfer extension) + `libs/transfer` (manifests, chunking, staging,
   sanitisation, limits; pure, no Qt) + X11 agent source/target. Testable with Xvfb.
2. Core orchestration, shell drop/drag UX, RDP clipboard files + drop-by-paste. Testable with the Windows VM.
3. Windows and macOS `rws-host` drop injection and drag-out.
