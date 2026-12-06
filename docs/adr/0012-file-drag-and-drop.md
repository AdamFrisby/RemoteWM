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
   - local receive: `$XDG_CACHE_HOME/remotewm/drops/<transfer id>/`; remote receive: the agent's per-user staging dir
     (`%LOCALAPPDATA%\RemoteWM Host\drops\<id>`, `~/.cache/remotewm-host/drops/<id>`). Staged files are plain data: names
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
- Nothing in a drop is ever executed or opened by RemoteWM. The agent only writes inside its staging directory.
- Limits (defaults, configurable): 10 000 files, 20 GiB total, path depth 32, name 255 UTF-16 units.

## Amendment (2026-12-06): latency first — drop now, stream on demand

Copy-then-drop makes a 2 GB drop wait minutes before the target app sees anything. Instead:

1. **Lazy share, scoped to one drop.** The receiving side exposes the dropped files immediately as a read-only,
   per-transfer virtual tree whose content is fetched on demand; the drop is injected at once. Reads block only
   until the requested range arrives; requested ranges jump the queue ahead of background prefetch.
   - Windows `remotewm-host`: Cloud Files API placeholders (cfapi sync root under the per-user staging dir; per-user,
     no administrator rights, Windows 10 1709+). `FETCH_DATA` callbacks are served from the controller.
   - Linux agent: a FUSE mount of the transfer tree in the user's session (`fusermount3`), read-only.
   - Windows tier 0 (RDP): clipboard file streams are already pull-on-demand (`FileContentsRequest` with
     offsets), so drop-by-paste is lazy by construction; RDP drive redirection is the fallback for apps that
     want a path.
   - macOS `remotewm-host`: a loopback-only WebDAV endpoint served by `remotewm-host` from the tunnelled transfer and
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
- Remote → local drops onto non-RemoteWM local apps (Dolphin) cannot be overlaid on Wayland; progress shows in the
  tray and a desktop notification.

## Phasing

1. Wire protocol (seamless agent v4 transfer extension, incl. on-demand range reads with priority) +
   `libs/transfer` (manifests, chunking, range scheduler, staging, sanitisation, limits; pure, no Qt) + X11
   agent source/target + Linux FUSE lazy tree. Testable with Xvfb.
2. Core orchestration, shell drop/drag UX (landing marker, transfers tray, cursor badge, speculative start),
   RDP clipboard files (on-demand FileContents) + drop-by-paste. Testable with the Windows VM.
3. Windows `remotewm-host` (cfapi placeholders, OLE drop injection, drag-out) and macOS (staged).

## As built: Phase 1 (2026-12-06)

Code: `libs/transfer` (README there is the API for Phase 2), protocol v4 in `libs/seamless/include/remotewm/seamless/
protocol.h` (wire spec of record) and `AgentClient` (`offerFiles`, `drop`, `dragOut`, `endDragOut`,
`pullTransfer`, `cancelTransfer`, events `DragSourceReady`, `TransferStarted/Progressed/Finished`), the X11 agent
(`tools/seamless-agent/transfers.*`, `dnd.*`, `lazy_fs.*`).

Decisions and deviations from the text above:

- **Transport.** A *dedicated transfer connection* to the same agent endpoint (`"role":"transfer"` in a v4
  hello, sent as the connection's first line), not a sub-channel of the window connection. It never takes one of
  the four controller slots (up to four transfer connections more), receives no window model, frames or input,
  and is opened on demand and closed gracefully after 3 s idle. Over stdio (one stream) the agent also accepts
  transfers on the main v4 connection, sending a transfer message only while that connection's output buffer is
  empty. Transfer messages are binary messages of type 3 on the existing frame-codec framing.
- **Pull model everywhere.** The receiver requests ranges (demand / background priority) and verifies each file
  by SHA-256 (`DigestRequest` → `DigestReply`) after the last byte; drag-out reuses it: the agent becomes the
  sender and the controller starts with `Pull`. There is no "push chunks + ack" mode: resume after a reconnect is
  the receiver re-requesting what it lost (the in-process state survives; ranges are not persisted across an
  agent restart — a restarted agent starts a transfer over).
- **Staging layout** `<root>/<id>/files/` (what a drop hands over), `.partial/<entry>`, `.complete`.
  Agent root: `~/.cache/remotewm-host/drops` (or `$XDG_CACHE_HOME/remotewm-host/drops`; `REMOTEWM_AGENT_STAGING_DIR` for
  tests). Cleanup: every 10 min, transfer directories older than 24 h; unfinished transfers without a
  transfer connection for 10 min are cancelled and deleted.
- **Lazy tree (Linux).** A read-only FUSE file system (libfuse3 low-level API, multi-threaded, no
  `allow_other`, `nosuid,nodev,noexec`; entries show the modes the staged files get, 0644 / 0755, so copies
  made from the view are ordinary writable files) is mounted **over the transfer's `files/` directory** when a drop of an
  incomplete transfer is requested, so the dropped paths stay valid: when hydration completes the mount is
  detached (`fusermount3 -u -z`) and the same paths name the real staged files; files an application still has
  open through the mount keep being served until closed. Reads block until their range arrives (demand reads first);
  a lost transfer connection makes them fail with EIO. `lazy_tree` is offered only when `/dev/fuse` and
  `fusermount3` are usable; otherwise a `drop` is answered when the transfer is staged ("drops when ready").
- **Drop ordering.** `drop` may overtake its transfer's `Offer` (different connections): the agent waits up to
  5 s for the Offer. A speculative Offer is committed by the `drop` (or deleted by `Cancel`).
- **Drag-out** has an explicit end: `drag_out_end{transfer, drop}` releases the remote button over the agent's
  catch window, so the remote source sees a completed **copy** (never a move) or a declined drop.
- **Compression**: not implemented (no zstd headers in the dev image); `Data.flags` bit0 is reserved and rejected.
- **Limits** add `maxPathBytes` 4096 and an 8 MiB encoded-manifest cap to the ADR's count/size/depth/name limits.
- **Not done in Phase 1**: Zone.Identifier (Windows, Phase 3); INCR selection transfers (uri-lists larger than
  the X server's maximum request are refused, `too_large`); Unicode normalisation / non-ASCII case-folding
  collisions (they fail at staging instead of being renamed); per-transfer audit records (the agent logs id,
  counts and bytes only — core owns the audit record in Phase 2).

Verified: unit tests (`remotewm_transfer_tests`, `remotewm_seamless_tests` incl. protocol v4 round trips, limits, fuzz and
AgentClient transfers both ways against an in-process agent), a real FUSE mount (`remotewm_seamless_agent_lazy_fs_tests`),
and Xvfb + openbox integration with real Qt XDND peers (`DndFixture` in `remotewm_seamless_agent_integration_tests`):
staged drop of 3 files + a nested directory into a Qt target, drag-out of a Qt `QDrag` source pulled byte-exact
(copy and cancel), cancel mid-transfer, hostile names, and a lazy 512 MiB drop that reached the app within a few
milliseconds of the offer with its first 4 KiB readable at once while hydration continued (needs
`--device /dev/fuse --cap-add SYS_ADMIN` and `fusermount3` in the container; skipped otherwise).

Phase 2 (core + shell + RDP) must: open the dragged files and pass descriptors (`FdFileSource::adopt`), drive
`AgentClient::offerFiles` / `drop` (speculative offer on hover, `cancelTransfer` on leave / Esc), implement the
policy checks (trust zones, confirmation, view-only refusal) and the audit record before anything is offered,
run `dragOut` when the pointer leaves a remote window with a button held and start the local `QDrag` from
`TransferStarted{receiver}` (`topLevelPaths()`, staging root `$XDG_CACHE_HOME/remotewm/drops`, cleanup), call
`endDragOut` once the local drop is decided, carry `remotewm::transfer` messages as bytes over core IPC to the RDP
worker, and serve cliprdr `FileContents` from descriptors (README).

## As built: Phase 2 (2026-12-06)

Code: `apps/core/src/transfers.{h,cpp}` (orchestration, policy, audit; client contract in `apps/core/README.md`
"File drag and drop"), proto field range 450–499 in `core_api.proto` and `worker_control.proto`,
`workers/rdp/engine/{include/remotewm/rdp/file_clip.h,src/file_clip.cpp}` + the cliprdr callbacks in `engine.cpp` and
`workers/rdp/worker/file_clip_bridge.h`, `apps/shell/src/transfer_controller.*` + `core_backend_transfers.cpp` and
the QML `TransferDropZone`, `TransferBadge`, `LandingMarker`, `TransfersTray`, `TransferRow`, `TransferGlyph`,
`TransferConfirmDialog`; CLI `remotewm transfer list|show|cancel|confirm|send|relay|accept|drag-out`.

What was built and how it behaves:

- **Transfers are core objects** (`Transfer`: id, direction to-remote / from-remote / relay, source and target party
  with name, window, trust zone and tier, mechanism, counts, total, state, bytes, rate, ETA, error token + text,
  staged paths). States: awaiting confirmation, speculative, preparing, transferring, **available** (the target
  application has the files, bytes still moving), complete, failed, cancelled, refused, **offered** (files copied on
  an RDP endpoint, fetched only when the user accepts). Finished transfers are kept (50) for the tray and the CLI.
- **Policy before any byte moves**, in this order: shield / controller lock / sleep shield; view-only profile; the
  route (VNC without an agent: "Not supported: VNC"; an RDP session without cliprdr file streams; clipboard
  direction of the profile, since drop by paste rides the clipboard channel); manifest limits; then the clipboard
  **trust matrix**: a denied cell refuses (`refused_zone`), crossing zones always asks (`transfer_confirmation`
  event, 60 s, hosts / zones / count / size, never names), a zone that asks for itself (production) asks too.
  Hover (speculative) never asks: it waits, and the dialog comes at the drop. Refusals are audited
  (`file.transfer.refused`); allowed transfers get `file.transfer.start` / `.end` (transfer id, direction,
  mechanism, endpoints, zones, files, bytes, bytes done, remote reads, outcome, reason) and confirmations
  `file.transfer.confirmed` / `.declined`. No file names in audit records or logs.
- **The shell never touches file bytes.** A Qt drop yields local paths (remote URLs refuse the whole drop); core
  builds the manifest and opens every file itself at that moment (`FdFileSource::openAll` for agents, its own
  `O_NOFOLLOW` descriptors for RDP).
- **Tier 1 agents**: hover > 300 ms offers speculatively (only to agents: on RDP an announce would replace the
  remote clipboard), leaving or Esc cancels (the agent deletes what it prefetched), the drop commits with
  `drop(window, point)`; with `lazy_tree` the state goes *available* within milliseconds and hydration continues.
  A drop on a whole-desktop tile picks the topmost window under the point. The agent assigns its own transfer id
  (`TransferRt::wire`), so core's id and the agent's staging directory name differ.
- **Drag-out**: when the pointer leaves an agent window with the left button held the shell sends `DragOut`; core
  answers once the agent caught the drag (`drag_source`), pulls into `$XDG_CACHE_HOME/remotewm/drops/<id>/files`
  (24 h cleanup every 10 min, `Options::dropsMaxAgeS`), and the transfer row carries the staged paths as soon as
  the manifest is known; the shell then starts a `QDrag` (text/uri-list + `application/x-remotewm-transfer`) and ends
  the remote drag with the outcome (`EndDragOut`: a completed copy, never a move). One attempt per press; a press
  that only selected text ("no drag") gives the button back to the window silently.
- **Relay A → B**: a drag-out dropped on another endpoint's window of the same shell becomes a relay. Agent targets
  read through `RelaySource` (B's reads block on A's receiver; demand reads jump A's queue), RDP targets start when
  A's files are staged. Dropped back onto the endpoint it came from, the staged copy is dropped as ordinary files.
  **Deviation:** the controller-side "bounded cache" is the source transfer's staging (whole files, removed when
  the relay finished), not a size-bounded cache.
- **RDP (tier 0)**: core sends `FileClipboardOffer` (Windows-sanitised names, `<= 259` UTF-16 units per path) and
  the descriptors four per `FileClipboardFds` (the IPC limit); the worker announces `FileGroupDescriptorW` +
  `Preferred DropEffect` (copy) once it has all of them, answers the descriptor list, and serves
  `FileContentsRequest` SIZE / RANGE from those descriptors only, clamped to the declared size (a grown file is
  never read past it, a shrunk one fails the read). Drop by paste: activate the RemoteApp window, click at the drop
  point, Ctrl+V (profile option `file_auto_paste=off` or `--auto-paste off` only places the files on the
  clipboard). The client advertises `CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS |
  CB_HUGE_FILE_SUPPORT_ENABLED`. Completion = every file read to its end by the server; an application that skips
  files (e.g. Windows' "don't copy" on a name clash) leaves the transfer *available* until the remote clipboard
  changes or the user cancels — the descriptors stay open meanwhile. Remote → local: the server's descriptor list
  is decoded strictly (count bounded by data length, names NUL-terminated, valid UTF-16, relative, no `..`, no
  drive letters, no control characters) into an *offered* transfer; accepting it pulls ranges
  (`RemoteFileRead` → `FileContentsRequest` RANGE, short answers completed) through a `transfer::Receiver` whose
  SHA-256 check covers the staging only (cliprdr carries no hashes); the files then land on this computer's
  clipboard (`text/uri-list` + `x-special/gnome-copied-files`) and a notification says so.
- **Shell UX**: `TransferDropZone` on Desktop-mode frames (remote windows and agentless remote desktops) and tiles;
  cursor badge per tier ("Drop on <host> — <window>", "Paste into <window> (RemoteApp)", "Paste into <host>
  (Remote Desktop)", "Not supported: VNC", "Blocked: the shield is up", "Only local files can be dropped") with
  count and size; landing marker in the target frame (follows it), "Available" / "Copying — drops when ready",
  progress, size · rate · ETA, cancel, collapses to a chip with its percentage, error chips with the reason;
  transfers tray in the task bar and the tiles top rail (progress ring, count, cancel / paste here / show / copy /
  dismiss); confirmation dialog; drag-out card on the local drag; in-shell toast and `notify-send` for files that
  arrive here (a drag-out is announced only after its drag ended and not when it was relayed).
- **Not done / not verified**: Zone.Identifier and the Windows / macOS agents (Phase 3); speculative start for RDP;
  drag-out of RDP windows (copy there and accept from the tray instead); pausing; drag-out on a Wayland
  controller (only X11 / Xvfb); the OS notification (`notify-send` is absent from the test image: only the in-shell
  toast was seen); drops on tiles (implemented, not exercised); whether Mousepad opened dropped files (the drops
  completed; the editor was not inspected). Fixed since: lazy files of the Linux agent were mode 0444 / 0555 in
  the FUSE view, so a file manager that copied from it created read-only copies; the view now shows 0644 / 0755
  (verified on XFCE: Thunar's copy of a 400 MiB lazy drop is `-rw-r--r--` and writable,
  `docs/testing/evidence/xfce-lazy-drop-thunar-copy-0644.png`).

Verified end to end (screenshots `docs/architecture/e2e-dnd-*.png`, harness `tests/dnd-e2e/harness.sh`: real
`remotewm-core` + `remotewm-shell` in Desktop mode on Xvfb, real XDND drags with `xdotool` from a local Qt drag source):
local files incl. a 1 GiB file dropped on Thunar in the XFCE VM (lazy: Thunar's own copy dialog read the FUSE view
while hydration ran at ~120 MB/s; SHA-256 equal); drag-out of two
files from Thunar (XFCE VM) into a local Qt target (SHA-256 equal) and relayed onto Thunar in another endpoint (a dockerised Linux desktop; SHA-256 equal);
cross-zone confirmation; VNC refusal; Windows 11 (fresh `clean` clone): drop by paste into a RemoteApp Explorer
folder (files, a nested folder, a non-ASCII name, the 1 GiB file at ~23 MB/s with Windows' own copy dialog and its
name-clash dialog; SHA-256 equal over SSH), into the full desktop, and Windows → this computer (copied in a
RemoteApp Explorer, accepted from the tray, SHA-256 equal). Tests: `remotewm_core_integration_tests` (`*Transfer*`:
policy, audit, confirmation, RDP paste / pull / disconnect with the mock worker, agent drop + speculative cancel,
drag-out + relay between two real agents with real Qt XDND peers, agent loss mid-transfer), `remotewm_rdp_engine_tests`
(`FileClip*`), `remotewm_rdp_cliprdr_tests` (the engine's cliprdr callbacks against a fake server), `remotewm_shell_tests`
(`Transfers*`).
