# libs/transfer — file transfers for drag and drop (ADR 0012)

Pure C++23, no Qt. `remotewm::transfer`, target `remotewm::transfer`. Used by `libs/seamless` (protocol v4, `AgentClient`),
`tools/seamless-agent`, and — Phase 2 — by `apps/core` (orchestration, local staging) and `workers/rdp`
(cliprdr file streams). POSIX today (Linux, macOS); on Windows only the portable part builds (manifests,
sanitisation, message codec, `Sender`) until the Phase 3 Windows staging lands.

## Model

A drag is a **manifest** (what) plus **content** (bytes), moved **receiver-driven**:

```
sender                                   receiver
  Offer{id, manifest, speculative}  ->
                                    <-   Accept
                                    <-   ReadRequest{req, entry, offset, length, priority}   (many in flight)
  Data{req, entry, offset, bytes}   ->                                                     (exactly that range)
                                    <-   DigestRequest{entry}       (when the file's bytes are all there)
  DigestReply{entry, sha256}        ->                                (receiver compares, then finalises the file)
                                    <-   Complete                    (everything staged + verified)
  Cancel{reason}                   <->                               (either side, any time)
                                    <-   Pull                        (ask a sender for its Offer, e.g. drag-out)
```

The receiver hydrates everything in the background (small files first, then large files in order, several
files and several reads in flight, a bounded window of outstanding bytes) and lets **demand reads** — a lazy file
system read, a drop target reading the first bytes, an RDP `FileContentsRequest` — jump the queue. Hydration
always runs to completion; then the files are ordinary staged files.

## Headers

| Header | What |
|---|---|
| `manifest.h` | `Limits`, `TransferId`, `Entry`/`Manifest`, `validateManifest`, `buildManifest` (local paths → manifest), `Sha256` |
| `sanitize.h` | `TargetOs`, `sanitizeName`, `isWindowsReservedName`, `localPaths` (collision-free local names) |
| `messages.h` | the message types above, `encode` / `decode` (strict, bounded), reason tokens |
| `staging.h` | `UniqueFd`, `StagingRoot`, `StagedTransfer` (openat / O_NOFOLLOW everywhere) |
| `sender.h` | `FileSource`, `FdFileSource`, `Sender` |
| `receiver.h` | `RangeSet`, `Progress`, `ReceiverOptions`, `Receiver` |
| `lazy_tree.h` | `LazyTree`: inode / lookup / readdir / read over a `Receiver` (FUSE-shaped, FUSE-free) |

## Sending (Phase 2: core, RDP worker)

```cpp
using namespace remotewm::transfer;
// 1. The user dropped local files (paths from text/uri-list; only local files, remote URLs refused before this).
auto local = buildManifest(paths);                    // symlinks / special files skipped (local->skipped, with reasons)
if (!local) ...                                       // ResourceExhausted: over the ADR limits, InvalidArgument: relative path
// 2. Descriptors are opened NOW, at drag time. Nothing else can ever be read through the transfer.
auto source = FdFileSource::openAll(*local);          // or: auto s = std::make_shared<FdFileSource>(); s->adopt(entryId, UniqueFd(fd));
// 3a. To a tier-1 agent: AgentClient does the rest.
auto id = agentClient.offerFiles(local->manifest, *source, /*speculative=*/hovering);
agentClient.drop(window, windowLocalPoint, *id);      // commits a speculative transfer
// 3b. Any other transport (core IPC, RDP): drive a Sender yourself.
Sender sender(TransferId::random(), local->manifest, *source);
transport.send(encode(sender.offer()));
for (each received payload) sender.handle(*decode(payload));        // ReadRequest, DigestRequest, Complete, Cancel, Pull
while (transportHasRoom()) if (auto m = sender.next()) transport.send(encode(*m)); else break;   // one read per call, demand first
```

`Sender` checks every read against the manifest (listed file, range inside the **declared** size — a file that grew
is never read past it, one that shrank answers `ReadFailed "source_changed"`). Persistent abuse (`bad_range`
over `SenderOptions::maxViolations`) fails the transfer. `Sender` is single-threaded; call it from one thread.

**RDP cliprdr (Phase 2):** a `FileGroupDescriptorW` lists the manifest's entries (index = position in
`manifest.entries`, directories with `FILE_ATTRIBUTE_DIRECTORY`); `FileContentsRequest(FILECONTENTS_SIZE)` answers
`entry.size`; `FILECONTENTS_RANGE(offset, length)` answers `FdFileSource::read(entry, offset, span)` — clamp to the
declared size first, exactly as `Sender::serve` does. The worker receives the descriptors from core (SCM_RIGHTS)
and never opens a path itself.

## Receiving (Phase 2: core for drag-out; the agent for drops)

```cpp
auto root = StagingRoot::open(xdgCacheHome + "/remotewm/drops");   // created 0700; refused if not owned by us / a symlink
ReceiverOptions o;                                              // limits, target OS, window, parallelism, wake hook
o.wake = [&] { wakeMyTransportLoop(); };                        // demand reads from other threads need the loop
auto r = Receiver::create(offer, root, o);                      // validates + sanitises + creates <root>/<id>/files/...
// transport loop
for (auto& m : (*r)->poll()) transport.send(encode(m));         // Accept, ReadRequests (demand first), DigestRequests, Complete / Cancel
(*r)->handle(*decode(payload));                                 // Data, ReadFailed, DigestReply, Cancel
// anywhere (any thread): lazy reads block until the range is there; IoError when disconnected / failed
(*r)->read(entryId, offset, buffer, std::chrono::seconds(30));
(*r)->topLevelPaths();                                          // absolute paths for the drop / QDrag (files/<name>)
(*r)->fileStatus(entryId);                                      // Missing / Partial / Complete: switch a lazy tree to the real file
```

With `AgentClient` (drag-out): `dragOut()` → `DragSourceReady{transfer}` → `pullTransfer(id, root)` →
`TransferStarted{receiver}` (start the local `QDrag` now: paths are known, content is hydrating) →
`TransferProgressed` → `TransferFinished{ok, stagedPath}`; finally `endDragOut(id, dropped)`.

`setConnected(false)` (transport lost) fails blocked readers of missing ranges with IoError and forgets in-flight
requests; `setConnected(true)` resumes (re-requests what was lost). A peer `Cancel` fails the transfer **without**
deleting the staging (a lazy mount may sit on it): tear the mount down, then `discard()`. `cancel(reason)` deletes.

Thread safety: `Receiver` is fully thread-safe (one mutex; `wake` and `onProgress` are called without it held).

## Staging layout and guarantees

```
<root>/                         0700, owned by the effective user
<root>/<32 hex id>/             0700
<root>/<id>/files/<tree>        sanitised names; files 0644 (exec bits cleared), mtime from the manifest
<root>/<id>/.partial/<entry>    in progress (sparse, 0600); finalised by fsync + fchmod + link-without-replace
<root>/<id>/.complete           all files verified
```

* Every path below the root is reached with `openat(..., O_NOFOLLOW | O_DIRECTORY)` per component; names are
  validated again at that layer. A symlink planted anywhere in the tree cannot redirect a write outside it.
* Existing names are never replaced (O_EXCL, link + unlink instead of rename).
* `StagingRoot::cleanup(maxAge, keep)` removes old transfer directories (never following links); the agent runs
  it every 10 min with the ADR default of 24 h.

## Limits (ADR 0012 defaults, `Limits`)

10 000 entries, 20 GiB total, depth 32, 255 UTF-16 units per name, 4096 bytes per path, 8 MiB encoded manifest,
256 KiB per read. `decode` checks counts against the message size before allocating; `validateManifest` rejects
traversal (`..`, `.`, empty components, absolute paths), duplicates, orphans (parent not listed before its child),
directories with sizes, invalid UTF-8, and sizes that overflow the total. Size lies (more bytes than asked or than
declared) and data for unknown requests fail the transfer (`protocol_error`); digest mismatches fail it with
`hash_mismatch`.

## Names (`sanitize.h`)

All OSes: control characters, C1 controls, bidi overrides/isolates, LRM/RLM/BOM and invalid UTF-8 become `_`;
`.`/`..`/empty become `_`/`__`/`_`. Linux: `/`; 255 **bytes**. Windows: `<>:"/\|?*`, trailing dots/spaces,
reserved device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9, COM¹²³, LPT¹²³, CONIN$, CONOUT$, any extension, any case)
prefixed with `_`; 255 UTF-16 units. macOS: `:`; 255 UTF-16 units. Collisions after sanitisation (ASCII
case-insensitive on Windows/macOS) get ` (2)`, ` (3)` before the extension. **Not handled:** Unicode normalisation
(macOS NFD) and non-ASCII case folding — such twins fail loudly at staging (no overwrite) instead of being renamed.

## Over core IPC

`encode(message)` is a self-contained byte string (type, version, transfer id, fields; little-endian). Carry it as a
`bytes` field; `decode(bytes, limits)` on the other side. Data flag bit0 (zstd) is reserved: this build never sets it
and rejects it (no zstd headers in the dev image) — the hook for compressible data is `Data::flags` + the
`kDataZstd` bit, negotiated per connection before use.
