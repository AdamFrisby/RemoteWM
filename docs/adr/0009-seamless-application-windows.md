# ADR 0009: Seamless application windows

- Status: Accepted (scope extension requested by the product owner)
- Supersedes: the "not being built" entry for application-level remoting in design §1.2 and the P2 placement of UC-206
- Code: `libs/seamless` (`rws::seamless`), `tools/seamless-agent` (`rws-seamless-agent`)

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
| `PerWindowCapture` | The agent captures each window's own off-screen contents (X11 Composite redirection and per-window pixmaps) and streams windows individually. | Correct pixels regardless of remote stacking, including covered windows. | Needs a per-window pixel transport that does not exist yet. Wayland endpoints need compositor or portal support; there is no general per-window capture API for arbitrary clients. Input is still injected at remote desktop coordinates, so focus+raise before input is still required. |
| `RailNative` | RDP RemoteApp / RAIL through FreeRDP's `rail` channel. | Server-driven window lifecycle, per-window updates, no agent. | Future work. Windows endpoints only in practice: RemoteApp needs a Windows edition/role that permits it (Server with RDS, or Enterprise/Education client editions; Pro needs registry allow-listing and is not a supported configuration). xrdp does not implement general RAIL for arbitrary X11 sessions. Only the RDP engine may report this tier; an agent claiming it is downgraded. |

Current implementation status (stated plainly):

- `RegionCarved`: metadata, tracking, policy, coordinate mapping and the X11 agent are implemented and tested.
  The shell-side rendering of carved local windows is **not** implemented in this change (see Gaps).
- `PerWindowCapture`: the agent has an experimental one-shot `--per-window-capture <id> <out.ppm>` that proves the
  X11 mechanism (verified in the integration test: a covered window is captured without the covering window's
  pixels). There is no streaming. The agent therefore never advertises `per_window_pixels`, and
  `SeamlessCapabilities::fromAgent` downgrades a `per_window_capture` claim to `RegionCarved` unless the controller
  declares it can consume per-window streams.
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

## Input mapping

- Pointer: local content-area point to remote desktop pixel via `CarveMapping` (crop origin plus scale, same
  convention as §13.2). Points outside the content area are never forwarded; drags may clamp to the edge.
- Input is forwarded only while the remote window is confirmed focused and not occluded (`GesturePolicy`).
  Local focus-in sends `focus` + `raise`; input arriving before confirmation is held, not forwarded, because it
  would land on whatever covers the window remotely. Focus that is refused or times out is reported.
- Keyboard ownership, the leader key and modifier handling are unchanged (§12, §28): a focused seamless window
  owns the keyboard exactly as a focused tile does.

## Lifecycle

- Agent `hello` then `snapshot`, then incremental `window_added` / `window_changed` / `window_removed`.
  `WindowTracker` turns these into Added/Changed/Removed events with stable local ids.
- Docks, desktop windows, tooltips and notifications are not shown. Menus, popups, combo boxes and other
  override-redirect windows become frameless child surfaces attached to their parent (or the focused top-level).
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

- New module `libs/seamless` (Qt-free, depends only on `rws::base`) and the `rws-seamless-agent` tool.
- §1.2, UC-206 and the roadmap need an editorial update to reference this ADR.
- Follow-up work in modules not touched here: a `seamless` surface kind in the domain model, agent transport over
  the companion channel, shell rendering of carved windows with the local frame, persistence of colour assignments.

## Gaps and open questions

- No shell/render integration yet: nothing displays carved windows; this change delivers the logic and the agent.
- No per-window pixel stream; `PerWindowCapture` is a one-shot proof on X11 only.
- No Wayland, Windows or macOS agent. X11 without an EWMH window manager reports `Unsupported`.
- Occlusion is computed from window rectangles, so shaped or translucent windows are over-reported as covering.
- A request `result` means "delivered to the window manager"; the effect is confirmed only by later window events.
- Multi-monitor remote desktops are treated as one rectangle; windows on other remote workspaces are reported by
  some window managers as unmapped and are hidden.
