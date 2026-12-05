# ADR 0010: Desktop mode — RWS as a window manager for remote application windows

Status: accepted (2026-12-05). Extends ADR 0009 (seamless application windows).

## Context

Per-window capture (ADR 0009) already streams each remote X11 window separately and injects input into it. The
user wants this as a full alternate display mode: a window manager whose windows come from many machines, where
several controllers ("clients", e.g. a laptop and a home desktop) attach to the same endpoints at once and each
presents the same windows in its own arrangement, restored from local history on connect.

## Decisions

1. **The shell owns a desktop surface.** Desktop mode is one borderless fullscreen shell window per display.
   Remote windows are items inside it, not OS top-levels: Wayland clients cannot position their own top-levels,
   and a taskbar, Alt+Tab, virtual desktops and snapping need one owner of stacking and geometry. The existing
   tile workspace stays; `rws-shell --mode desktop|tiles` and a Leader command switch between them.

2. **Local versus shared state.** Per window:

   | Local to each client (never sent to the endpoint) | Shared (lives on the endpoint, every client sees it) |
   |---|---|
   | position, display, virtual desktop, z-order / MRU | size (resize), maximised, fullscreen |
   | minimised, always-on-top, snap slot, pinned, opacity | title, icon, urgency, close, existence |
   | taskbar order, grouping | keyboard focus on the endpoint and **which client holds it** |

   The agent never moves a window on behalf of desktop-mode clients; its remote position is irrelevant because
   pixels are captured per window. Local minimise only lowers that client's stream tier to `paused`.

3. **Size is shared, presentation is local.** A window is drawn at its remote pixel size, 1:1. Resizing a frame
   sends `move_resize` (size only) and every client follows. Maximise is shared state: the requesting client asks
   for its own work-area size (clamped to the remote desktop); another client whose work area differs shows the
   window in its maximised slot scaled to fit (never upscaled past 1:1, centred, letterboxed in the host colour).
   Snapping (halves/quarters) is local intent implemented as a shared resize plus a local position.

4. **Multi-client focus.** Input is no longer exclusive. Every controller that negotiated input may inject; the
   agent serialises injections and switches the remote focus to the window being addressed. Controllers identify
   themselves (`client` in the hello: stable id, display name, colour). The agent broadcasts presence and, per
   window, the client that last focused it. A window focused by another client gets a second inner border in
   that client's colour with its name; local focus keeps the host-coloured border. Typing into a window another
   client is focused on is allowed (last writer wins) but shows a brief "shared with <name>" toast once.

5. **Placement history is local, in core's SQLite** (core is per controller machine, so this is per client):
   keyed by (endpoint, app key, role/title key, ordinal) and the display-topology fingerprint, storing position,
   size, virtual desktop, display, snap slot, minimised/maximised. On window appearance the best match is applied:
   exact topology first, then the nearest topology scaled proportionally, then cascade placement. A stored size
   is only *applied to the endpoint* when this client is the only one attached or the user asks
   ("Apply my layout"); otherwise the current shared size is kept and only local state is restored.

6. **Launcher and host status come from the agent**: desktop-entry catalogue (id, name, categories, icon),
   launch by id only (never an arbitrary command line), and periodic host stats (load, CPU, memory).

7. **Pure logic in `libs/desktop`** (no Qt): window model, stacking/MRU, virtual desktops, snap geometry,
   placement matching, Alt+Tab state machine, taskbar grouping. The shell binds it to QML.

## Contract

### Agent protocol v3 (`libs/seamless`, `tools/seamless-agent`) — additive over v2

Controller hello gains `"version":3,"client":{"id":"<uuid>","name":"laptop","color":"#rrggbb"}`. A v3 agent
advertises `"max_version":3` and caps `multi_input`, `presence`, `window_meta`, `apps`, `stats`, `icons`.

Agent → controller:

    {"type":"presence","clients":[{"id":"..","name":"..","color":"#..","input":true,"self":true}, ...]}
    {"type":"focus_owner","id":123,"client":"<client id>"|""}          on every remote focus change
    <window> gains: "class":"firefox","instance":"Navigator","role":"browser","transient_for":0,"modal":false,
                    "urgent":false,"min":[w,h],"max":[w,h],"inc":[w,h],"icon":17 (icon serial, 0 = none),
                    "desktop_file":"firefox.desktop" (best effort), "focus_client":"<client id>"|""
    {"type":"icon","id":123,"serial":17,"w":48,"h":48,"format":"argb32","data":"<base64, <= 64x64>"}
    {"type":"apps","req":9,"apps":[{"id":"firefox.desktop","name":"Firefox","generic":"Web Browser",
       "comment":"..","categories":["Network"],"icon":"<base64 png or argb32, <= 64x64>","icon_format":"png"}]}
    {"type":"stats","load":[0.42,0.30,0.25],"cpus":16,"cpu_pct":7.5,"mem_total":..,"mem_available":..,
       "swap_total":..,"swap_free":..,"uptime_s":..,"hostname":"..","windows":12}      bytes for memory

Controller → agent:

    {"type":"maximise"|"restore"|"fullscreen"|"unfullscreen","req":5,"id":123,"w":2560,"h":1380}
        w,h (maximise only) = the requesting client's work area; the agent resizes to min(work area, desktop)
        when no EWMH WM does it, and always reports "maximised" in the window state afterwards.
    {"type":"resize","req":6,"id":123,"w":800,"h":600}                  size only; honours size hints
    {"type":"get_icon","req":7,"id":123}
    {"type":"list_apps","req":9}      {"type":"launch","req":10,"app":"firefox.desktop"}
    {"type":"subscribe_stats","req":11,"interval_ms":2000}             0 = stop; min 1000

`input_owner` stays for v2 controllers. With v3 controllers present every input-capable v3 controller injects.
All new parsing obeys `Limits` (bounded counts, sizes, base64 lengths). Launch executes the desktop entry's Exec
with field codes stripped, as the agent's user, with no shell; unknown ids are refused.

### Core API (`schemas/proto/core_api.proto`, field range 350–399 reserved for this work)

- `RemoteWindow` gains the v3 metadata, `maximised`, `focus_client_id/name/color`, `focused_by_other`, icon
  serial; icons are fetched with `GetWindowIcon`.
- New requests: `ListApps{endpoint_id}`, `LaunchApp{endpoint_id, app_id}`, `GetHostStats{}` plus a
  `host_stats_changed` state event, `ListPresence`, window commands `maximise/restore/resize` with a size.
- Placement store: `ListWindowPlacements{topology_fingerprint}`, `PutWindowPlacement`, `DeleteWindowPlacement`,
  and `GetDesktopState` / `PutDesktopState` (one JSON document per topology: virtual desktops, pinned apps,
  taskbar settings). Tables `window_placements`, `desktop_state` in a new storage migration.
- Client identity: settings `client.id` (generated once), `client.name` (default hostname), `client.color`.

### Shell backend interface (`apps/shell/src/shell_backend.h`)

Declared with default no-op implementations so backends adopt them independently; see the header for the exact
signatures (`hostStats`, `presence`, `apps`, `launchApp`, `windowPlacements`, `saveWindowPlacement`,
`desktopState`, `saveDesktopState`, `windowIcon`, `clientIdentity`). `remoteWindows` rows gain: `wmClass`,
`instance`, `role`, `transientFor`, `modal`, `urgent`, `maximised`, `fullscreen`, `minW/minH/maxW/maxH/incW/incH`,
`iconSerial`, `desktopFile`, `focusClientId`, `focusClientName`, `focusClientColor`, `focusedByOther`,
`hostColor`, `endpointName`.

## Consequences

- Two clients resizing the same window fight; the last request wins and both follow. Acceptable and visible.
- The agent gains code execution by id (launch). It is limited to installed desktop entries, audited by core, and
  needs the `seamless` companion scope where a companion fronts the agent.
- X11 endpoints only, as ADR 0009. RDP RemoteApp and Wayland/Windows/macOS agents remain future work.
