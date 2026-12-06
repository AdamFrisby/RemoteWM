# ADR 0009: Seamless application windows

- Status: Accepted (scope extension requested by the product owner)
- Supersedes: the "not being built" entry for application-level remoting in design §1.2 and the P2 placement of UC-206
- Code: `libs/seamless` (`remotewm::seamless`), `tools/seamless-agent` (`remotewm-seamless-agent`)

## Context

The design brief treats a remote *desktop* as the unit that is placed in a tile (§8.5 Surface, §8.6 Tile) and
lists "application-level remoting such as RemoteApp or seamless X11 windows" as out of scope (§1.2, UC-206, §25).
The product owner has added a requirement beyond the brief:

> Applications should be able to live outside their dedicated remote desktops: windows from various machines
> displayed as local windows; if an application opens a new window, a corresponding local window appears; each
> window gets a frame with a coloured border indicating which remote host it lives on.

Design §40.1 requires an ADR before a foundational decision changes. This is that ADR.

## Decision

1. Seamless windows are added as an **additional kind of surface**, not a replacement for desktop tiles. A session
   can be shown as a desktop tile, as a set of seamless windows, or both.
2. Support is expressed as an explicit **capability tier with provenance** (`SeamlessCapabilities`), following the
   capability-honesty pattern of §9.5-9.7 and §38.7. A tier that is not available is reported as `Unsupported`;
   nothing is faked (§40.1).
3. The first shipped tier is `RegionCarved`, because it works over every existing RDP/VNC session without protocol
   changes. Higher tiers are added behind the same types.
4. Window metadata comes from a small **endpoint-side agent** speaking a bounded JSON-lines protocol. The agent's
   output is remote input and is parsed as hostile (§26.10, §32.5).
5. The host-colour frame is **local chrome drawn by the controller**. It is never derived from remote pixels or
   remote-supplied data.

## Capability tiers and their honest limits

| Tier | How it works | What the user gets | Limits that must be shown |
|---|---|---|---|
| `Unsupported` | No agent and no native channel. | Whole-desktop tiles only. | Seamless mode is unavailable; the reason is listed. |
| `RegionCarved` | The agent reports the window list and geometry. The controller shows each remote window as a local window that crops that rectangle out of the ordinary desktop session framebuffer. | Works over any RDP/VNC session, any endpoint that can run an agent. New remote windows appear as new local windows. | The picture is a crop of the remote *screen*: a part of a window that is covered remotely shows whatever covers it. Mitigation: focus+raise before input, and overlapped windows carry an `occluded` flag so the UI can badge or dim them. Windows partly off the remote screen are clipped. Minimised remote windows have no pixels. The remote desktop must be at least as large as the windows on it. One remote pointer/focus per session, so two seamless windows of one host cannot be interacted with simultaneously. |
| `PerWindowCapture` | The agent captures each window's own off-screen contents (X11 Composite redirection, per-window pixmaps, Damage) and streams windows individually over the binary frame channel of agent protocol v2. Input is injected by the agent (XTEST). | Correct pixels regardless of remote stacking: covered windows and windows hanging off the remote screen edge are complete. Menus/popups are their own child surfaces. A window is usable even when its region is not visible in the desktop session. | X11 endpoints only (Wayland needs compositor or portal support; there is no general per-window capture API for arbitrary clients). Windows the X server cannot read back (depths other than 24/32, some GPU-direct/overlay surfaces) have no stream and fall back to the desktop crop. Minimised windows have no pixels (last frame stays). Input still goes through the one remote pointer/keyboard: the window is focused/raised first, a point that is off the remote screen cannot be clicked, and two windows of one host cannot be used at the same time. |
| `RailNative` | RDP RemoteApp / RAIL through FreeRDP's `rail` channel. | Server-driven window lifecycle, per-window updates, no agent. | Future work. Windows endpoints only in practice: RemoteApp needs a Windows edition/role that permits it (Server with RDS, or Enterprise/Education client editions; Pro needs registry allow-listing and is not a supported configuration). xrdp does not implement general RAIL for arbitrary X11 sessions. Only the RDP engine may report this tier; an agent claiming it is downgraded. |

Current implementation status (stated plainly):

- `RegionCarved`: metadata, tracking, policy, coordinate mapping and the X11 agent are implemented and tested.
  It remains the fallback of every agent connection.
- `PerWindowCapture`: **implemented for X11 endpoints** in `remotewm-seamless-agent` (capture, throttling, flow
  control, input injection) and in `remotewm::seamless` (`AgentClient` + `IWindowFrameSink`, codec, caps). Verified by
  the integration tests under Xvfb + openbox (covered window shows only its own colour, resize produces a new
  generation, off-screen part is streamed, close ends the stream, xterm menu is a child surface with its own
  stream, keys typed into a covered unfocused window arrive there and only there, tiers bound the frame rate, a
  slow consumer is not flooded, static windows are resent in full on a tier raise, printable ASCII + Latin-1 +
  AltGr levels typed into `cat` arrive byte for byte with no key left down, four controllers stream
  independently and a fifth is refused) and against the dockerised endpoints (`scripts/endpoints.sh verify`).
  Wiring the sink to `remotewm::frame` rings in core and presenting them in the shell is outside `libs/seamless`.
- Honest reporting: the agent's hello keeps `mode: region_carved` and only *offers* `per_window_pixels`. The
  controller asks for the frame channel only when it has a frame sink, and `AgentClient::capabilities()` reports
  `PerWindowCapture` (provenance `Verified`) only after the first frame of the current connection was decoded.
  An offer or an acknowledgement alone never flips the mode. Connection loss drops it again. Individual windows
  without a stream (`AgentClient::streams()`) must still be shown as desktop crops.
- Automatic fallback: no sink, a v1 agent, an agent whose X server lacks Composite/Damage/XFixes, or any
  frame-channel protocol violation (the connection is dropped and re-established *without* the frame channel)
  all end in `RegionCarved`, with the reason listed in `SeamlessCapabilities::limits`.
- `RailNative`: not implemented.

Provenance (`None`, `AgentReported`, `Negotiated`, `Verified`, `UserForced`) is carried with the capabilities so
the capability panel can distinguish "the agent says so" from "observed working".

## Security and trust

- **Unforgeable host border.** The frame, its colour, the host tag and the trust-zone indicator are drawn by the
  controller outside the content area. The colour comes from `HostColorAssigner`, a function of the endpoint id and
  local user settings only. Remote pixels are confined to the content rectangle and can never paint the frame.
  A remote application can draw a fake border *inside* its content; the real one is always outside it, and the
  window title shown locally is prefixed with the local endpoint name.
- **Colour is not the only cue.** Each host also gets a short text tag (`H1`...). The palette is 12 colours with
  pairwise CIE76 distance above 15 both normally and under simulated deuteranopia (tested). With more than 12
  hosts colours repeat and are marked `PaletteReused`; the tag and endpoint name remain distinct. Users can
  override a colour; assignments persist via `exportAssignments()`/`restore()`.
- **Remote text is untrusted.** Titles and app ids are length-capped, must be valid UTF-8, and have control
  characters and bidirectional override/isolate characters stripped before they reach local chrome.
- **Trust zones (§16.3) still apply per window.** A seamless window inherits its session's trust zone; the zone
  is shown in the frame, and clipboard/file policy is evaluated exactly as for the desktop tile. Seamless windows
  from different zones sitting side by side do not relax any policy.
- **Production endpoints keep their banner.** The production marker is part of the local frame of every seamless
  window of that endpoint and cannot be hidden by the per-host colour override.
- **Agent trust.** The agent only reports metadata and performs window-manager requests. The protocol has no
  command execution and deliberately no kill request. A compromised agent can lie about titles and geometry, which
  at worst mislabels or mis-crops pixels the session could already show. It cannot change local chrome, cannot
  widen the crop beyond the session framebuffer (carve rectangles are clipped to the desktop), and cannot bind a
  local window to a different remote window silently (a reused remote id gets a new local id).
- **Agent exposure.** The agent has no authentication of its own. It speaks over stdio, a 0600 unix socket, or TCP
  bound to 127.0.0.1 only (not configurable). It is meant to be carried by the authenticated companion channel
  (§8.12, §31) or an SSH tunnel, and must never be exposed on a LAN.
- **Bounded parsing.** Maximum message size (1 MiB), nesting depth, window count (512), string lengths and
  coordinate ranges are enforced; violations are `ProtocolError`/`ResourceExhausted` and the connection is dropped.
- **Binary frame channel (v2) is remote input.** It only exists after the controller asked for it and the agent
  acknowledged; before that a binary header is just an invalid text line. Caps (`FrameLimits`): 16 MiB per
  message (checked on the 8-byte header, before anything is buffered), window dimension 8192, window area
  8192x4320, 256 rects per message, cursor 256x256. Every rect must lie inside the declared window size; raw data
  must be exactly `w*h*4` bytes; zlib data is inflated directly into the destination with the output bounded to
  exactly `w*h*4` bytes (a decompression bomb is cut off at the rect size and rejected), trailing bytes are an
  error. Size is fixed per generation, generations only increase, a new generation must start with a keyframe.
  Frames for windows the tracker does not show cost no memory. The sink supplies the destination buffer and its
  size; the client never writes outside `stride*(h-1)+w*4`. A hostile-input table covers the codec and the client.
- **Input injection is the most powerful thing the agent does.** Anyone who can speak to the agent can type and
  click in that desktop session, which is why the agent stays loopback/stdio/0600-socket only and must be
  carried by an authenticated channel. Mitigations inside the protocol: `pointer`/`key`/`set_tier` are refused
  with `hello_required` until the controller has sent its own v2 `hello` on that connection (a v1 client or a
  stray writer cannot inject by accident); requests name a window that must be in the agent's current window
  list and be viewable; pointer coordinates are window-local and bounded by the window and the screen; a key
  press is **not** injected unless the window manager confirmed the target as the active window (otherwise it
  would be typed into another application); a click is not injected while something else covers that point;
  there is still no command execution and no kill request. Only one controller at a time may inject input.
  On disconnect of that controller, focus change or SIGTERM the agent releases every key and button it holds
  and removes its temporary key mappings.
- **Input is logged as metadata only.** The agent logs one line per second of activity with the window id and
  event counts (`input injected: window=0x.. pointer_events=N key_events=M refused=K`), never keysyms, text or
  coordinates. `AgentClient` logs nothing about input.
- **Screen-content exposure.** Per-window capture lets the controller read windows that are covered or
  off-screen in the remote session, i.e. more than a viewer of the remote desktop would see. That is the point
  of the tier, and it is why the capture only starts on a controller's explicit request and stops (windows
  un-redirected) when the last streaming controller disconnects.

## Agent protocol v2 (per-window streams and input)

- Negotiation. The agent's `hello` line is unchanged in form (`"version":1`) and adds `"max_version":2` plus the
  caps `per_window_pixels`, `cursor`, `input`; v1 controllers ignore these and keep working (verified: a v1
  `remotewm-core` stays connected to the upgraded endpoint agents). A v2 controller sends
  `{"type":"hello","version":2,"frames":true,"input":true,"encodings":["zlib","raw"]}` and the agent answers
  `hello_ack` stating what is on. A v1 agent would answer `bad_request`, but is never asked (no `max_version`).
- Binary messages are interleaved with JSON lines: `0xF5 'W' type 0x00 length:u32le` + payload (0xF5 never
  starts valid UTF-8). `WindowFrame`: window id, generation, full size, flags (premultiplied alpha, keyframe,
  end-of-frame), then damage rects each followed by its pixels (B,G,R,A; raw or one zlib stream per rect; zlib
  level 1, falling back to raw per rect when it does not help). `Cursor`: the XFixes cursor image. Layout in
  `remotewm/seamless/frame_codec.h`.
- Capture. A streamed window is redirected with Composite (automatic, so the ordinary desktop picture is
  unaffected), `NameWindowPixmap` gives its backing pixmap, Damage (`NonEmpty` level, region fetched at capture
  time) gives the changed rects, MIT-SHM reads them (XGetImage when SHM attach is refused). Resize and re-map
  name a new pixmap => new generation + keyframe. Depth-32 (ARGB) windows are flagged premultiplied; depth-24
  windows are sent with A=0xFF.
- Rate and back-pressure. Tiers per window (`set_tier`): `auto` (focused window and popups 30 fps, others
  5 fps), `interactive` 60, `visible` 15, `background` 2, `paused`. Damage accumulates in the X server while a
  window waits, so an update always carries the latest contents. Frames are only produced while the agent's
  output buffer is empty and fewer than 3 `sync` markers are unacknowledged by the controller (`sync_ack`), so
  a slow link or consumer lowers the frame rate instead of queueing stale frames.
- Keyframes. Besides a new generation, the agent sends a full keyframe of a window (a) to every controller
  right after that controller's hello (also for windows mapped later), (b) when a controller raises the
  window's tier from `paused` to any streaming tier, and (c) on `refresh`. (b) exists because a window without
  damage (xeyes with a resting pointer, an idle terminal) would otherwise stay blank after HIDDEN -> VISIBLE:
  there is nothing for Damage to report, and the controller may have dropped its copy while the window was
  hidden. `AgentClient::setStreamTier` additionally queues a `refresh` behind the `set_tier` whenever it goes
  from Paused - or from no tier requested yet on this connection - to a streaming tier, so the behaviour does
  not depend on the agent build. Changes between streaming tiers do not resend the window. A sink that replaces
  its buffer without a tier change must call `requestKeyframe`.
- Input requests `pointer` (move/down/up/wheel at window-local coordinates) and `key` (X11 keysym, down/up,
  modifier mask, optional physical key `code`).
- Keys (the rules the agent applies; `tools/seamless-agent/input.h`):
  - The keysym is what the user produced and is authoritative for character keys. The agent searches the
    server's *current* keymap on shift levels 1-4 (plain, Shift, AltGr, AltGr+Shift) and makes the modifier
    state fit around the press: Shift/AltGr that the level needs and that is not down is pressed for the
    duration of the key; Shift/AltGr that is down but would produce another character (controller and
    endpoint layouts differ) is lifted for the duration of the key and pressed again. Caps Lock and Num Lock
    state of the server are taken into account.
  - Modifier keys sent by the controller (the user holds Shift, then types letters) are ordinary key presses
    that stay down until released; a key that needs Shift then finds it down and nothing is added twice.
    `mods` reports modifiers the controller considers held: Control/Alt/Super are held around the press when
    not down; Shift from `mods` only matters for non-character keys (Shift+Tab). With Control/Alt/Super
    involved, the Shift state of a *letter* is left exactly as the controller has it (Ctrl+C is never turned
    into Ctrl+Shift+C or back).
  - A key whose modifiers had to be synthesized is tapped (press + release at once), so server-side
    auto-repeat can never repeat it with other modifiers; the controller's own repeats tap it again.
  - Releases are paired with presses by `code` when given, else by keysym, else by "a held keycode that
    carries this keysym on some level" (Shift released before the key: down `>`, up `.`). A key-down for a
    keycode that is still down releases it first (the X server ignores a second press).
  - A keysym the keymap lacks is bound to one of up to 16 spare keycodes (all levels). The binding is kept
    while in use and removed after 2 s without use, on disconnect and on exit. It is deliberately *not*
    removed right after the key event: the client fetches the keymap only when it processes MappingNotify and
    would no longer find the symbol. A slot is not rebound within 150 ms of its last use for the same reason.
  - Nothing stays down: everything held is released when typing moves to another window, when the window the
    keys were typed into loses the focus, when the input owner disconnects, and on SIGTERM.

## Several controllers per agent

Decision: **up to 4 concurrent controllers with independent stream state; input injection is exclusive**.

- Socket transports accept up to `kMaxControllers` (4) connections. Every controller gets hello + snapshot at
  once and the same window diffs. Stream state is per controller: its own Damage object per window, tier,
  keyframe flag, rate clock, flow-control window and pixel encoding; pausing or raising a window in one
  controller does not touch the others. Windows stay redirected while at least one controller streams.
- Input is owned by one controller: the first whose hello asks for it gets `hello_ack "input":true`. Later
  ones are observers: `"input":false` with `reason` "input is owned by another controller ...", and their
  `pointer`/`key` requests fail with `not_input_owner`. Window-manager requests (focus, close, move) are not
  restricted. When the owner disconnects, everything it held down is released and the oldest observer that
  asked for input is promoted and told so with `{"type":"input_owner","input":true}`; `AgentClient` then
  reports `inputInjection` and emits `CapabilitiesChanged`.
- Why exclusive input rather than shared: XTEST has one pointer and one keyboard. Two writers would interleave
  drags and key sequences and corrupt each other's modifier state (one holds Shift while the other types);
  the agent could no longer guarantee "no modifier left stuck" for either. Observers cover the real needs
  (a test tool next to core, core reconnecting before its old socket is gone - the new connection streams
  immediately and inherits input the moment the old one is closed).
- A connection beyond the limit is answered with a hello carrying `"error":"busy"` and a `reason`, then
  closed. `AgentClient` reports it as `ConnectionChanged{Backoff, Unavailable, "seamless agent refused the
  connection (busy): ..."}` and keeps backing off. Nothing waits silently in the listen queue any more.
- Limits: `--stdio` is one controller by nature. Ownership passes only when the owner's connection closes;
  an owner that is connected but idle keeps input (there is no takeover request).

## Input mapping

- Pointer: local content-area point to remote desktop pixel via `CarveMapping` (crop origin plus scale, same
  convention as §13.2). Points outside the content area are never forwarded; drags may clamp to the edge.
- In `PerWindowCapture` with `capabilities().inputInjection`, core sends window-local points and keysyms with
  `AgentClient::sendPointer/sendKey`; the agent derives root coordinates from the window's current position and
  performs the focus/raise + confirmation itself, so input does not depend on the desktop session's framebuffer
  or on the VNC/RDP input path. The rules below describe the `RegionCarved` path through the desktop session.
- Input is forwarded only while the remote window is confirmed focused and not occluded (`GesturePolicy`).
  Local focus-in sends `focus` + `raise`; input arriving before confirmation is held, not forwarded, because it
  would land on whatever covers the window remotely. Focus that is refused or times out is reported.
- Keyboard ownership, the leader key and modifier handling are unchanged (§12, §28): a focused seamless window
  owns the keyboard exactly as a focused tile does.

## Lifecycle

- Agent `hello` then `snapshot`, then incremental `window_added` / `window_changed` / `window_removed`.
  `WindowTracker` turns these into Added/Changed/Removed events with stable local ids.
- Docks, desktop windows, tooltips and notifications are not shown. Menus, popups, combo boxes and other
  override-redirect windows become frameless child surfaces attached to their parent (or the focused top-level),
  positioned at `childSurfaceOffset(child, parent)` from the parent's content origin; in `PerWindowCapture`
  each has its own stream (auto tier treats popups like the focused window).
- Stream lifecycle: `IWindowFrameSink::resize` (first frame / new generation) ... `damage` ... `frameComplete`,
  and `windowClosed` when the window is removed or the agent connection ends.
- Closing a local window sends a polite close (`_NET_CLOSE_WINDOW` / `WM_DELETE_WINDOW`). The local window stays
  until the agent reports the remote window gone, since the application may ask to save. After a grace period the
  UI reports it as unresponsive. There is no escalation to killing the client.
- Local move/resize is mirrored as `move_resize`; if unsupported or refused the local window snaps back.
- Session loss removes all seamless windows of that session (`WindowTracker::reset`); reconnect starts from a new
  snapshot.

## Relation to Virtual Desktop Projection

Virtual Desktop Projection (§4.9, §8.13, §9.7) maps a remote *virtual desktop* to a local zone. Seamless windows
are the finer-grained sibling: they map a remote *window* to a local window. They share the pattern (endpoint-side
helper reports structure, controller projects it, capability object states honestly what works) and the companion
channel, and they compose: `RegionCarved` crops the framebuffer of whichever desktop is currently visible in the
session, so a window on a non-visible remote virtual desktop has no pixels and must be treated as hidden.
`PerWindowCapture` removes that dependency on X11.

## Consequences

- New module `libs/seamless` (Qt-free, depends on `remotewm::base` and zlib) and the `remotewm-seamless-agent` tool
  (xcb, xcb-composite, xcb-damage, xcb-xfixes, xcb-shm, xcb-xtest).
- §1.2, UC-206 and the roadmap need an editorial update to reference this ADR.
- Follow-up work in modules not touched here: a `seamless` surface kind in the domain model, agent transport over
  the companion channel, shell rendering of carved windows with the local frame, persistence of colour assignments.

## Gaps and open questions

- Core/shell integration of `PerWindowCapture` is not part of `libs/seamless`: core has to implement
  `IWindowFrameSink` on `remotewm::frame` rings (one ring per window generation) and route local input to
  `sendPointer`/`sendKey`; the shell has to present those rings and the child surfaces.
- No Wayland, Windows or macOS agent. X11 without an EWMH window manager reports `Unsupported`.
- Composite can only return what the X server has: windows drawn through overlays/direct scan-out or by clients
  that bypass the server's pixmaps (some GPU video paths) may read back black or stale. Not observed with the
  test endpoints (software X servers); needs checking on real GPU desktops. A remote compositing manager that
  redirects windows *manually* is compatible (redirection nests), but its effects (shadows, transparency
  blending) are not part of a window's own pixmap.
- Shaped windows are streamed as their bounding rectangle; ARGB windows carry alpha, but the shape mask is not sent.
- One cursor image per session (XFixes), not per window, and no cursor position stream.
- A key press needs one round trip to the X server to confirm focus; pointer hover raises a covered window
  (without focusing it) because XTEST cannot target a window that is not on top at that point.
- Flow control is per connection (3 batches in flight), not per window; a huge keyframe can delay other windows
  for one batch. Compression is zlib level 1 per rect: cheap, not tuned for video or photographic content.
- At most 4 controllers per agent and one input owner (see "Several controllers per agent"); no takeover of
  input from a connected owner.
- Key injection: only group 1 of the keymap is used (a second XKB group is not switched to); dead-key
  sequences are not composed (the character is bound to a spare keycode instead); Unicode keysyms outside the
  keymap depend on the application accepting a temporarily mapped keycode. Without `code`, a release whose
  keysym sits on a different key than its press on the endpoint's layout cannot be paired and the key stays
  down until the next press of it, a focus change or disconnect.
- Occlusion flags are computed from window rectangles, so shaped or translucent windows are over-reported as covering.
- A request `result` means "delivered to the window manager / injected"; the effect is confirmed only by later
  window events.
- Multi-monitor remote desktops are treated as one rectangle; windows on other remote workspaces are reported by
  some window managers as unmapped and are hidden (and have no stream while unmapped).
