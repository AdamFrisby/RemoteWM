---
title: "Remote Workspace Shell — Product and Technical Design Plan"
working_name: "RemoteWM / Computer Compositor"
version: "1.1"
status: "Implementation Brief"
date: "2026-08-19"
audience:
  - Product engineering
  - UX engineering
  - Systems engineering
  - Security engineering
  - Coding agents
---

# Remote Workspace Shell

## Product and Technical Design Plan

> **Implementation directive:** Build a software-only, keyboard-first “computer compositor” in which remote computers are first-class workspace objects. The controller runs on Linux, Windows, or macOS; endpoints may run Windows, Linux, or macOS; rendering and input use RDP or VNC/RFB; sleeping machines can be woken by Wake-on-LAN where hardware and network topology permit. The controller’s authenticated local session unlocks a secure credential broker so routine endpoint reconnection does not repeatedly prompt the user. Where an endpoint exposes supported virtual-desktop/workspace projection, a named OS virtual desktop may be published as a separate remote screen and managed like any other surface.

---

## 0. Document purpose

This document is both:

1. A product design for a developer who works across several physical computers, virtual machines, laptops, monitors, and ultrawide displays.
2. An implementation specification sufficiently explicit for a coding agent to create the product incrementally without inventing the core architecture.

It includes:

- user and workflow analysis;
- the product model and interaction grammar;
- keyboard, focus, input, display, session, authentication, clipboard, audio, networking, and Wake-on-LAN behaviour;
- cross-platform capability limits;
- architecture, components, IPC, protocol adapters, storage, security, observability, packaging, and performance targets;
- staged epics, acceptance criteria, test matrices, and a definition of done.

The normative words **MUST**, **MUST NOT**, **SHOULD**, **SHOULD NOT**, and **MAY** have their usual requirements meaning.

## 0.1 Revision 1.1

This revision adds **Virtual Desktop Projection**: the capability to publish a named endpoint virtual desktop—called a virtual desktop on Windows, a workspace on Linux desktops, or a Space on macOS—as a remote screen. The design distinguishes an OS virtual desktop from a virtual monitor, exposes platform limitations explicitly, and defines an RFB/RDP-compatible implementation path, endpoint-companion permissions, security policy, lifecycle, acceptance tests, and staged delivery.

---

# 1. Executive decision

## 1.1 What is being built

Build a **remote workspace shell**, not a new operating system and not another tabbed remote-desktop manager.

The central abstraction is:

> **Applications are windows inside a computer; computers are tiles inside the master workspace.**

A user should be able to:

- log into one trusted controller machine;
- have its secure local session unlock endpoint credentials;
- automatically wake and reconnect selected computers;
- see several live computers at once;
- publish a named endpoint virtual desktop/workspace as a screen and tile it independently where endpoint capability permits;
- switch keyboard and pointer ownership in tens of milliseconds;
- activate saved task layouts with a single shortcut;
- move from a 49-inch ultrawide desk setup to a laptop and have the same workspace remap sensibly;
- leave remote sessions running throughout the day without repeated login prompts;
- use Windows, Linux, and macOS endpoints without pretending their remote-access semantics are identical.

## 1.2 What is not being built

The product is not:

- a hypervisor;
- a replacement kernel;
- a cloud VDI service;
- a web browser full of RDP tabs;
- application-level remoting such as RemoteApp or seamless X11 windows;
- a generic USB-over-IP system;
- a promise of game-streaming latency;
- a universal identity federation system;
- a way to bypass endpoint lock screens or operating-system security policy;
- a magic Wake-on-LAN service that can cross arbitrary routers without an in-network relay;
- a lowest-common-denominator wrapper that represents VNC and RDP as equally capable;
- a promise that generic RDP or VNC can independently render every inactive Windows virtual desktop, Linux workspace, or macOS Space without endpoint/compositor support.

## 1.3 Recommended implementation

Use:

- **C++23** for the controller, workers, companion, and CLI;
- **Qt 6 Quick/QML** for the cross-platform shell and local UI;
- **QRhi / Qt Quick scene graph integration** for remote surfaces and GPU-portable composition;
- **FreeRDP as a linked library**, isolated in one worker process per RDP session;
- an **in-house RFB 3.8 client** for the shipping VNC path, with a GPL VNC library permitted only for a non-shipping technical spike unless the product itself adopts a compatible licence;
- **SQLite** for non-secret local state;
- native secret stores—Windows DPAPI, macOS Keychain, Linux Secret Service—to seal the application vault;
- local **Protocol Buffers over authenticated local IPC** for process control;
- shared-memory framebuffer rings first, then native cross-process GPU texture sharing as an optimisation;
- a normal application mode on all platforms and an optional Linux “shell appliance” mode launched under a minimal Wayland kiosk compositor such as Cage.

## 1.4 Product thesis

There are products that display multiple computers at once, and there are products that manage many remote sessions. The gap is a developer-oriented product that combines:

- a spatial, monitor-aware compositor;
- stable workspaces rather than tab collections;
- deterministic keyboard control;
- persistent connection and credential brokerage;
- mixed RDP/VNC capability handling;
- capability-gated projection of endpoint virtual desktops as screens;
- ultrawide logical zoning;
- safe, low-friction context switching;
- local-first operation without requiring a cloud control plane.

The difficult engineering is not producing rectangles. It is preserving the user’s mental model while multiple remote operating systems change state, resolution, focus, network condition, and authentication state underneath those rectangles.

---

# 2. Market and design context

## 2.1 Existing categories

### Control-room multi-source KVM systems

Products such as Black Box Emerald DESKVUE, Matrox Extio Aggregator Mode, and ADDERView CCS-MV validate the multi-source interaction model:

- several systems visible at once;
- live tiled layouts;
- seamless pointer movement;
- one keyboard and mouse controlling whichever source is active;
- saved canvases or operator layouts.

They are primarily sold as control-room, KVM-matrix, broadcast, industrial, or operations products. Their conceptual model is **operator + sources + infrastructure**, not **developer + task workspaces + personal computers**.

### Administrative connection managers

RDCMan, Devolutions Remote Desktop Manager, Royal TS, Remmina, and similar tools validate:

- saved endpoint inventories;
- inherited credentials;
- tabs and panes;
- thumbnails;
- protocol diversity;
- reconnect and administrative workflows.

Their conceptual model is usually **connections as documents or tabs**. They do not make the remote computers the spatial primitives of the user’s entire desktop.

### Desktop virtualisation clients

VDI clients optimise for entering one managed remote environment. They are generally not designed for fluid, simultaneous use of many personal or development computers.

### Game-streaming clients

Game-streaming software can provide excellent latency and codec quality but generally assumes one foreground stream and does not provide the richer session, clipboard, credential, multi-workspace, and mixed-protocol semantics required here.

## 2.2 Opportunity

The product opportunity sits between the categories:

| Existing category | Strength | Missing for this product |
|---|---|---|
| Control-room KVM | Multi-source visualisation and input switching | Software-only, personal, task-oriented, portable, developer UX |
| RDP/VNC manager | Endpoint inventory and protocol breadth | Spatial operating model, monitor topology, ultrawide zoning, shell-grade shortcuts |
| VDI client | Managed authentication and rich remote desktop | Concurrent heterogeneous computers |
| Game streaming | Low latency and high visual quality | Persistent multi-session workspace and general OS semantics |
| Local window manager | Excellent keyboard/spatial interaction | Remote computers as managed surfaces |

The product should borrow the **spatial certainty** of a tiling window manager, the **saved topology** of a control-room system, and the **connection intelligence** of a remote-session manager.

---

# 3. Users and operating environments

## 3.1 Primary persona: cross-platform developer

The primary user has some combination of:

- a Linux daily-driver workstation;
- a Windows workstation for Unity, Visual Studio, games, platform testing, or proprietary tools;
- a Mac for Xcode, signing, Safari testing, media tools, or Apple-platform builds;
- one or more high-power build, GPU, AI, or rendering machines;
- a company laptop;
- a personal laptop;
- VMs or lab machines;
- a desk with two to four displays, including a 34-inch or 49-inch ultrawide;
- a laptop-only travel configuration.

The machines are not disposable servers. Each may contain a long-lived graphical desktop with carefully arranged windows, running builds, editors, debuggers, terminals, chat clients, and state that should survive connection changes.

## 3.2 Secondary personas

### Platform and QA engineer

Needs three or more operating systems visible together, repeatedly performs the same test sequence, compares rendering or behaviour side by side, and needs reliable key mapping.

### DevOps / incident-response operator

Needs a machine grid, fast focus, strong production safeguards, resilient reconnect, latency and health status, and an audit trail of actions such as wake, connect, disconnect, and clipboard transfer.

### Creative or game developer

Needs a large foreground editor, one or more build/test machines, accurate pointer capture, audio, high frame rate in the active tile, and a stable remote resolution so editor panels do not rearrange every time the local layout changes.

### Security-conscious enterprise user

Needs endpoint identity verification, least-privilege credential handling, no public RDP/VNC exposure, clipboard and file-transfer policy, lock-screen shielding, and clear separation of personal, work, and production machines.

### Mobile developer

Uses a laptop as the controller away from the desk and expects task state to survive the change in local display topology.

## 3.3 Representative hardware topologies

The layout engine MUST handle at least:

1. **Laptop only**  
   14–16 inch, 1920×1200 to 3456×2234, HiDPI.

2. **Laptop + one external display**  
   The laptop may be open or clamshell.

3. **Dual 4K desk**  
   Two landscape 3840×2160 displays, possibly different scaling factors.

4. **49-inch ultrawide + side displays**  
   A 5120×1440 or 7680×2160 centre display, plus one or two portrait or landscape displays.

5. **Mixed DPI and orientation**  
   4K HiDPI primary, 1440p ultrawide, and 1080p portrait.

6. **Hot-plug and dock/undock**  
   Displays disappear and reappear while sessions remain active.

7. **Remote endpoint with its own multiple displays**  
   A VNC console may expose one combined physical framebuffer; an RDP endpoint may receive a virtual monitor topology from the client.

---

# 4. Multi-angle workflow analysis

## 4.1 The developer’s actual unit of work is a task constellation

A developer rarely thinks, “I need connection number seven.” They think:

- “I am implementing the Linux service and testing the Windows client.”
- “I need the Mac build machine beside the CI logs.”
- “I need all three platform builds visible for QA.”
- “The GPU host can stay in the corner until training finishes.”
- “I am in an incident; give me production, logs, metrics, and the jump host.”
- “I am on the laptop now; collapse this into one screen without destroying the desk layout.”

The product’s first-class saved object must therefore be a **Workspace**, not an endpoint list.

## 4.2 Spatial memory reduces context-switch cost

Developers exploit spatial memory:

- the Windows test machine is always on the right;
- the Mac is always on the upper-left side display;
- the build machine is a narrow status strip;
- the main coding machine occupies the centre two-thirds;
- production is always on a visibly protected workspace.

A tabbed manager discards this advantage. RemoteWM MUST preserve stable positions and restore them according to the current physical display topology.

## 4.3 Remote desktops are stateful, not interchangeable video feeds

A remote desktop contains:

- an OS session;
- application window positions;
- a pointer and keyboard state;
- a screen or virtual-display topology;
- clipboard state;
- audio state;
- security state;
- network and protocol state.

Changing the size of a tile may cause the remote OS to rearrange every window. Disconnecting may lock a local console. Connecting by VNC may mirror a physical screen while RDP creates or attaches to a different logical session. The UI MUST reveal these distinctions instead of hiding them until they cause damage.

## 4.4 The main daily cost is not connection time; it is attention fragmentation

The design should optimise:

- certainty about which computer receives input;
- switching without reaching for a mouse;
- visibility of background progress;
- rapid recovery after sleep, reboot, or network change;
- preservation of remote window layout;
- absence of credential prompts;
- control over what audio, clipboard, and notifications cross machine boundaries.

A technically successful connection that makes the user repeatedly ask “where am I typing?” is a failed product.

## 4.5 Persistent sessions create a resource/security tension

Keeping everything connected gives immediate switching but costs:

- network bandwidth;
- decoder CPU/GPU;
- remote encoder resources;
- local framebuffer memory;
- endpoint session licences in some environments;
- a larger attack surface;
- risk if the controller is left unlocked.

The solution is not to disconnect everything. It is to separate:

- **session persistence** from
- **visual update rate** from
- **input authority** from
- **audio activity**.

A hidden session can remain authenticated while output is suppressed and input is impossible.

## 4.6 Ultrawides are not merely large monitors

A 49-inch ultrawide is frequently used as two or three logical work areas. RemoteWM must provide its own logical zoning rather than forcing the user to configure the monitor as multiple physical inputs or rely on vendor software.

Typical patterns include:

- 2/3 main machine + 1/3 secondary;
- 1/4 + 1/2 + 1/4;
- three equal columns;
- centre 16:9 machine + narrow status rails;
- upper status strip + lower main machine;
- one maximised machine with two picture-in-picture tiles.

The layout grammar must treat logical zones as persistent named targets.

## 4.7 Keyboard control must be deterministic across nested operating systems

Every remote OS already has shortcuts. The controller OS also has shortcuts. A useful system requires a clear ownership grammar:

1. an always-local **Leader** or command chord;
2. local commands after Leader;
3. all other input sent to the focused remote endpoint;
4. an unambiguous escape from pointer or keyboard capture;
5. explicit handling of system-reserved combinations;
6. translation rules for Command, Super, Alt, Option, and Ctrl;
7. key-up cleanup when changing targets.

“Best effort” key forwarding without a state machine causes stuck modifiers and accidental commands on the wrong machine.

## 4.8 Cross-platform compatibility means a baseline plus capability tiers

The baseline that can be promised across RDP and VNC is narrower than the feature set of RDP:

- screen output;
- pointer and keyboard control;
- text clipboard where the server supports it;
- reconnect;
- saved credentials;
- layout and focus control;
- Wake-on-LAN where hardware/network permit.

Features such as audio, dynamic virtual displays, file transfer, drive redirection, relative pointer mode, server-side session attachment, and rich authentication MUST be capability-gated.

The UI should say “not supported by this endpoint mode,” not silently omit or fake the feature.

## 4.9 An OS virtual desktop is not automatically a screen

A developer may organise one physical computer into virtual desktops such as **Code**, **Build**, **QA**, **Communications**, and **Presentation**. Projecting one of those desktops as a separate RemoteWM screen has several high-value uses:

- expose only a share-safe workspace while keeping other endpoint workspaces private;
- keep a dedicated build or test desktop visible without sharing the endpoint’s entire console;
- represent two task contexts from one powerful endpoint as separate tiles;
- let a local user continue on one desktop while the controller uses another, where the endpoint compositor supports independent projection;
- bind a virtual desktop to a stable RemoteWM zone and keyboard slot.

However, an OS virtual desktop is normally a shell-level grouping and visibility policy for windows. It is **not necessarily a framebuffer, monitor, session, or independently rendered object**. Generic RDP and VNC normally expose a protocol session or monitor framebuffer, not an arbitrary inactive virtual desktop.

RemoteWM therefore defines **Virtual Desktop Projection** as an explicit, capability-gated feature. It MUST distinguish:

- **Active-only projection:** the endpoint can expose the selected virtual desktop only by making it active. This may visibly switch the endpoint’s physical console and cannot be represented as simultaneous independent desktops.
- **Independent projection:** the endpoint can render, capture, and accept input for the selected desktop without activating it on the physical console.
- **Dedicated virtual-output projection:** the endpoint creates a software virtual monitor/output and binds a RemoteWM-managed workspace to it. This is often the most practical route to an independently shareable screen, but it is not identical to capturing a pre-existing OS virtual desktop.
- **Unsupported:** the platform, desktop environment, permission state, or installed components cannot safely provide the feature.

The product MUST use the strongest available mode but never relabel active-only switching as independent projection. It MUST also use **virtual desktop**, **virtual output**, **remote session**, and **remote monitor** as separate concepts throughout the architecture and UI.

---

# 5. Day-to-day workflow catalogue

This catalogue is normative input to the product design and test plan.

## 5.1 Initial setup

1. Install RemoteWM on the controller.
2. Choose normal application mode or Linux shell mode.
3. Choose a Leader key/chord and test that it does not conflict with the local desktop.
4. Add endpoints manually or discover them on a trusted LAN.
5. Select RDP, VNC, or Auto for each endpoint.
6. Confirm whether the endpoint mode creates a remote session or mirrors the physical console.
7. Enter endpoint credentials once.
8. Confirm the endpoint certificate/fingerprint or explicit trust-on-first-use state.
9. Test text clipboard and key mapping.
10. Configure Wake-on-LAN MAC address and relay, then run a wake test.
11. Choose a stable remote-resolution policy.
12. assign the endpoint a direct-switch slot;
13. create desk and laptop topology profiles;
14. build task workspaces;
15. enable optional start-at-login and automatic workspace restore.

## 5.2 Morning arrival at a multi-monitor desk

Expected flow:

1. User signs into the controller once.
2. The OS session unlocks the RemoteWM vault.
3. RemoteWM detects the desk display topology.
4. It restores the last desk workspace or the configured morning workspace.
5. Endpoints required by that workspace are checked for reachability.
6. Sleeping endpoints receive Wake-on-LAN requests.
7. Existing sessions reconnect automatically.
8. Tiles show cached last frames with explicit stale/offline overlays until live.
9. Focus returns to the last safe endpoint only after its connection is usable.
10. No endpoint prompts appear unless credentials changed, a certificate changed, MFA is required, or the remote OS itself is locked in a way the protocol cannot automatically satisfy.

## 5.3 Primary coding loop

A common layout:

- centre ultrawide, left 65%: main Linux development machine;
- centre ultrawide, right 35%: Windows application/test machine;
- left portrait display: logs, CI, or GPU/build host;
- right display: Mac or communications machine.

Actions:

1. Focus main machine by slot or direction.
2. Edit and run tests.
3. Trigger a build on another machine.
4. Switch directly to its tile without visiting overview.
5. Return to the previous endpoint with a single “last target” shortcut.
6. Keep build output visible at a reduced refresh rate.
7. Temporarily zoom a secondary machine without modifying the saved layout.
8. Copy a command or URL across endpoints with origin clearly indicated.
9. Route audio only from the active test machine.
10. Continue working while hidden connections remain alive.

## 5.4 Cross-platform build and QA loop

1. Activate the “Cross-platform QA” workspace.
2. Windows, Linux, and macOS endpoints appear in equal or weighted zones.
3. A shared test instruction remains on the controller or a fourth tile.
4. Use directional keyboard focus to repeat the same action on each OS.
5. Use explicit special-key commands where platform mappings differ.
6. Compare rendering or output simultaneously.
7. Capture a workspace screenshot with endpoint labels, if enabled.
8. Return to “Code” without disconnecting any sessions.

## 5.5 Long-running build, render, or AI workload

1. Start workload on a powerful endpoint.
2. Demote it to a small visible tile or hidden persistent session.
3. RemoteWM lowers its frame-request rate without disconnecting.
4. Activity is indicated using available signals:
   - framebuffer changes in baseline mode;
   - CPU/job/notification data if the optional companion is installed.
5. A local notification reports completion only if the companion or an explicit integration provides trustworthy completion information.
6. One shortcut focuses and zooms the endpoint.

The baseline client MUST NOT claim to understand a job’s semantic completion by inspecting pixels.

## 5.6 Debugging across machines

Example: server on Linux, client on Windows, telemetry on a third host.

1. Activate a saved debugging workspace.
2. Pin server logs and client UI.
3. Use one command to focus the client and another to focus the server.
4. Preserve relative window positions across repeated sessions.
5. Provide a “freeze layout” mode so accidental drag or resize cannot disturb it.
6. Permit clipboard text but optionally block files into production or sensitive machines.
7. Make the focused input target visually unmistakable.

## 5.7 Meeting and screen-sharing workflow

1. Activate a “Meeting” workspace containing only share-safe endpoints and local notes.
2. Hide sensitive endpoint names, status details, clipboard history, and credentials.
3. Share one RemoteWM window or physical display rather than the entire controller desktop.
4. Temporarily pin audio from the demonstrated endpoint.
5. Prevent notifications from hidden or sensitive endpoints from appearing in the meeting workspace.
6. Leave underlying sessions connected.

P1 SHOULD support a privacy alias and a presentation-safe endpoint label.

## 5.8 Incident response

1. Activate a protected “Production Incident” workspace.
2. RemoteWM displays a persistent production trust-zone banner.
3. Focus transitions require stronger visual confirmation.
4. Clipboard transfers across trust zones require explicit approval.
5. Destructive special-key commands may require hold-to-confirm.
6. The audit log records endpoint focus, clipboard transfer, wake, connect, and disconnect events without recording keystrokes or clipboard contents.
7. The workspace can be locked against layout edits.

## 5.9 Endpoint reboot or update

1. Endpoint drops while visible.
2. RemoteWM retains the last frame under a disconnected overlay and never presents it as live.
3. The session transitions to Reconnecting.
4. Reachability probes use the configured protocol port, not ICMP alone.
5. RemoteWM retries with bounded exponential backoff.
6. Stored credentials are re-supplied without prompting.
7. The endpoint returns to its prior tile and input remains blocked until the session is fully ready.
8. If the certificate or host identity changes, automatic reconnection stops for user review.

## 5.10 Controller lock and unlock

Default “Shielded Persistence” policy:

1. Controller OS locks.
2. RemoteWM immediately:
   - removes remote pixels from local displays;
   - blocks all endpoint input;
   - suppresses or pauses remote output where possible;
   - mutes remote audio;
   - leaves selected sessions connected;
   - retains credentials only within the protected broker process.
3. User unlocks the controller.
4. RemoteWM restores cached/live visuals after OS-session confirmation.
5. Sessions do not require fresh endpoint login unless the endpoint or protocol requires it.

A stricter policy MUST be available to disconnect sensitive sessions on controller lock.

## 5.11 Controller sleep and resume

1. Controller sleeps; network transport stops.
2. Remote RDP sessions generally remain server-side if endpoint policy permits; VNC console state continues independently.
3. Controller resumes.
4. RemoteWM re-establishes network and reconnects.
5. Input target remains “none” until the user deliberately focuses a live tile.
6. Workspaces and tile geometry remain unchanged.

## 5.12 Moving from desk to laptop

1. User undocks or opens RemoteWM on another enrolled controller.
2. The “Laptop” topology profile activates.
3. The desk workspace is mapped into:
   - one maximised primary endpoint;
   - a recent-target switcher;
   - an overview grid;
   - optional picture-in-picture secondary.
4. On a second controller, the user requests endpoint control.
5. Existing controller sessions are yielded where coordination is available.
6. New connections attach to the same server-side sessions where the endpoint permits.
7. The product never assumes that two simultaneous VNC controllers are safe merely because the server allows them.

P0 supports local topology remapping on one controller. Cross-controller encrypted workspace sync and lease-based handoff are P2.

## 5.13 Network degradation

1. Latency or packet loss rises.
2. Active endpoint quality degrades gradually.
3. Background endpoints reduce update frequency first.
4. UI and input-target switching remain locally responsive.
5. The status chip shows degraded connection state without constantly distracting the user.
6. If a session fails, it reconnects without rearranging the workspace.

## 5.14 End of day

Configurable behaviours:

- keep selected endpoints connected until controller logout;
- disconnect all;
- disconnect sensitive endpoints only;
- sleep selected endpoints through companion/native command if supported;
- leave endpoints running but close transports;
- save active workspace and focus state.

RemoteWM MUST distinguish “disconnect remote transport” from “log out remote user” and MUST NOT log out endpoints implicitly.

## 5.15 Projecting an endpoint virtual desktop as a screen

Expected flow:

1. The user opens the endpoint inspector and selects **Virtual desktops / workspaces**.
2. RemoteWM queries the endpoint companion or a native protocol adapter for available desktops and the projection mode of each.
3. The UI labels each source as `Independent`, `Active-only`, `Dedicated virtual output`, `Permission required`, or `Unsupported`.
4. The user selects a named source—for example, `Windows Workstation / Build`—and chooses **Publish as screen**.
5. RemoteWM creates a projection with a stable user-visible name, canonical resolution, input policy, and reconnect policy.
6. The projection appears immediately as a normal surface/tile and can be assigned to a workspace zone, direct slot, overview group, or temporary maximise state.
7. In independent mode, the endpoint’s physical console remains on its existing desktop. Input routed to the projected tile affects only the projected desktop/output.
8. In active-only mode, RemoteWM requires explicit confirmation before changing the endpoint’s active desktop, displays a persistent local-console-impact indicator, and prevents simultaneous active-only projections from masquerading as independent screens.
9. If the source desktop is deleted, its identity becomes ambiguous, permission is revoked, or the endpoint reorders desktops without stable identifiers, the projection enters `Unbound` or `PermissionRequired`; it MUST NOT silently fall back to the current desktop.
10. Stopping the projection closes only the projection transport. It MUST NOT close applications, delete the virtual desktop, log out the endpoint user, or alter unrelated endpoint sessions unless the user explicitly requests that separate action.

The primary P1 implementation target is an endpoint companion that exposes a projection through an authenticated RFB path, allowing the controller to reuse the existing VNC worker, input, framebuffer, lifecycle, and policy machinery. Native RDP/server support MAY be used when it provides equivalent semantics.

---

# 6. Use-case inventory

## 6.1 P0 use cases

| ID | Use case | Success condition |
|---|---|---|
| UC-001 | Add an RDP endpoint | Endpoint connects, identity is verified, credential is stored securely |
| UC-002 | Add a VNC endpoint | Endpoint connects through supported RFB security, capability limits shown |
| UC-003 | Restore desk workspace | Correct topology profile and tile geometry restore after login |
| UC-004 | Focus endpoint by keyboard | Input target changes without mouse and without stuck modifiers |
| UC-005 | Focus adjacent tile | Directional navigation chooses the spatially nearest valid tile |
| UC-006 | Show overview | All configured endpoints appear with live, stale, sleeping, or error status |
| UC-007 | Maximise/restore tile | Temporary zoom does not mutate saved layout |
| UC-008 | Maintain hidden session | Hidden endpoint stays authenticated while visual output is throttled/suppressed |
| UC-009 | Auto-reconnect | Endpoint returns to the same tile after transient failure |
| UC-010 | Wake local endpoint | Magic packet sent and connection attempted until bounded timeout |
| UC-011 | Wake remote-LAN endpoint via relay | Authenticated relay emits packet on target LAN |
| UC-012 | Copy/paste text | Text crosses endpoints only according to trust policy and explicit action |
| UC-013 | Audio follows focus | RDP audio moves or mutes according to active policy |
| UC-014 | Lock controller | Remote pixels/input/audio are shielded while sessions follow policy |
| UC-015 | Dock/undock | Workspace remaps without losing sessions or saved desk geometry |
| UC-016 | Mixed OS shortcut mapping | Windows/Linux/macOS targets receive predictable modifiers |
| UC-017 | Certificate changes | Reconnect is blocked and user is warned |
| UC-018 | Endpoint unavailable | Last frame is visibly stale and never mistaken for live output |
| UC-019 | Edit ultrawide zones | User defines named logical zones and saves a layout |
| UC-020 | Command palette | Every core action is discoverable and executable by keyboard |

## 6.2 P1 use cases

| ID | Use case |
|---|---|
| UC-101 | RDP multi-monitor topology mapped to local zones |
| UC-102 | Rich clipboard formats with policy |
| UC-103 | RDP file/drive redirection |
| UC-104 | Optional endpoint companion health and notification signals |
| UC-105 | Companion-provided VNC audio |
| UC-106 | Drag/drop file broker with provenance and confirmation |
| UC-107 | Import `.rdp` profiles |
| UC-108 | Presentation-safe aliases and one-tile sharing mode |
| UC-109 | Protected endpoint confirmation policy |
| UC-110 | RDP Gateway profiles |
| UC-111 | Session recording with explicit opt-in and policy |
| UC-112 | Local automation hooks and scripting API |
| UC-113 | Publish a named endpoint virtual desktop/workspace as a screen |

## 6.3 P2 use cases

| ID | Use case |
|---|---|
| UC-201 | Encrypted workspace/profile sync between controllers |
| UC-202 | Controller lease and explicit desktop-to-laptop handoff |
| UC-203 | Hardware-token or passkey unlock policy for sensitive credentials |
| UC-204 | Endpoint companion bootstrap identity |
| UC-205 | Headless virtual-display management |
| UC-206 | RemoteApp or application-level surfaces |
| UC-207 | Mobile/tablet controller |
| UC-208 | Team-shared endpoint catalogue with role-based policy |
| UC-209 | Show multiple independently rendered inactive virtual desktops from one endpoint simultaneously |

---

# 7. Product principles

1. **Computers, not connections.**  
   The UI names and arranges machines and task workspaces; protocol details remain available but secondary.

2. **Keyboard certainty before visual cleverness.**  
   Every core operation has a deterministic keyboard path. Input target is always explicit.

3. **Stable canvas by default.**  
   Local tile animation must not make remote application windows continually reflow.

4. **Persistent does not mean noisy.**  
   Hidden sessions may remain authenticated while consuming almost no display bandwidth.

5. **One unlock, not fake federation.**  
   The controller session unlocks a local credential broker. Do not describe this as universal SSO.

6. **Capability honesty.**  
   RDP session mode and VNC console-mirror mode are visibly different products of the same shell.

7. **Local-first.**  
   Core operation requires no vendor cloud. Remote access should occur over a user-controlled trusted network or VPN.

8. **Fail closed for identity and input.**  
   Changed certificates, uncertain focus, or incomplete connection state block input rather than guessing.

9. **Spatial continuity.**  
   Endpoint positions survive reconnect, reboot, workspace changes, and display topology changes.

10. **Progressive enhancement.**  
    The core remains useful with only RDP/VNC. A companion adds health, relay, audio, file, and notification features without becoming mandatory for display/control.

11. **No accidental endpoint lifecycle changes.**  
    Disconnect, lock, log out, sleep, restart, and shut down are distinct and explicit.

12. **The local UI must remain responsive regardless of remote failure.**  
    Protocol parsing, decoding, and network stalls never block the compositor or input command layer.

13. **Projection must be explicit and honest.**  
    A virtual desktop is published only after the user selects it. Active-only switching, independent projection, and dedicated virtual outputs are visibly different capabilities; no hidden workspace is captured merely because it exists.


# 8. Product domain model

## 8.1 Controller

The **Controller** is the physical machine connected to the user’s local keyboard, pointer, audio devices, and displays.

A controller has:

- a device identity;
- an OS-native secure store;
- one or more local display topology profiles;
- local key-mapping settings;
- local credentials or encrypted credential references;
- cached workspace state;
- optional sync enrollment.

The product UI should call it **This computer** rather than “master” in user-facing text. This document uses controller for precision.

## 8.2 Endpoint

An **Endpoint** is a remote physical computer or VM.

Required fields:

- stable UUID;
- display name and optional presentation alias;
- OS family: Windows, Linux, macOS, Unknown;
- trust zone;
- direct-switch slot;
- one or more network addresses;
- Wake-on-LAN identity and relay;
- one or more connection profiles;
- optional companion identity;
- tags;
- notes;
- last-known identity fingerprint;
- last-known status;
- last-known virtual-desktop projection capability and permission state.

An endpoint is not synonymous with a connection. One Mac may have a standard VNC console profile and a future proprietary/high-performance profile. One Linux machine may expose both current-session RDP and xrdp separate-session profiles.

## 8.3 Connection profile

A **Connection Profile** defines how to reach an endpoint.

Fields include:

- protocol adapter and version;
- host/address selection policy;
- port;
- gateway or tunnel profile;
- session semantics;
- credential reference;
- certificate/fingerprint policy;
- display policy;
- keyboard mapping;
- clipboard policy;
- audio policy;
- reconnect policy;
- frame/quality policy;
- protocol-specific settings.

A connection profile MUST declare one of:

- `Session`: creates or attaches to a protocol-managed logical login session;
- `ConsoleMirror`: controls the endpoint’s current physical/graphical console;
- `CurrentSessionShare`: shares the currently logged-in graphical session using an RDP implementation;
- `Unknown`: allowed only during setup; must be resolved or shown prominently.

## 8.4 Session

A **Session** is a live or reconnectable instance of a connection profile.

A session owns:

- protocol worker;
- connection state;
- authentication state;
- capability snapshot;
- remote framebuffer surfaces;
- input state;
- clipboard channel;
- audio channels;
- timing and quality metrics;
- reconnect state;
- last frame and its timestamp.

A session can exist without a visible tile. A tile can exist while a session is offline.

## 8.5 Surface

A **Surface** is a decoded remote framebuffer or remote monitor.

- RDP may expose one large desktop surface or several virtual monitors.
- VNC may expose one framebuffer that combines physical displays, or server extensions may describe multiple screens.
- A surface has a pixel size, scale metadata if known, damage regions, cursor state, and freshness timestamp.
- A surface MAY represent a projected OS virtual desktop or a companion-managed virtual output, provided its source and capability mode are explicit.

## 8.6 Tile

A **Tile** places an endpoint session or surface in a workspace zone.

A tile owns only presentation state:

- endpoint/session reference;
- target display and zone;
- normalised geometry;
- z-order;
- crop/fit mode;
- temporary zoom state;
- visibility tier;
- pinned audio state;
- label visibility;
- input eligibility;
- layout-lock state.

Moving a tile MUST NOT destroy or restart the underlying session.

## 8.7 Workspace

A **Workspace** is a named task arrangement.

Examples:

- Code;
- Cross-platform QA;
- Unity + Mac build;
- AI / GPU;
- Production incident;
- Meeting;
- Travel;
- Machine overview.

A workspace contains:

- intended topology profile or flexible topology class;
- zone definitions;
- tiles;
- focus preference;
- session activation policy;
- audio policy;
- clipboard/trust policy overrides;
- privacy mode;
- protected-layout flag.

## 8.8 Local display topology profile

A **Topology Profile** is a saved interpretation of locally connected displays.

It includes:

- a fingerprint of physical displays and arrangement;
- logical coordinates and scale factors;
- primary display;
- named logical zones;
- workspace mapping rules;
- fuzzy-match rules for docks that report unstable identifiers.

Examples:

- `Desk — 49 centre + 2 portrait`;
- `Desk — ultrawide only`;
- `Laptop`;
- `Laptop + hotel display`;
- `Office dual 4K`.

## 8.9 Zone

A **Zone** is a named rectangle in local logical coordinates.

Zones can cover:

- all of a physical display;
- a portion of an ultrawide;
- a group spanning several displays;
- a floating picture-in-picture region.

Zone examples:

- `Centre/Main`;
- `Centre/Right Rail`;
- `Left/Portrait`;
- `All Displays`;
- `Laptop/PIP`.

Zones MUST be stored in normalised coordinates relative to their parent display or display group.

## 8.10 Credential profile

A **Credential Profile** is a reference to sealed secret material and non-secret metadata.

It includes:

- username;
- optional domain/realm;
- authentication type;
- secret-store locator;
- policy for biometric/passphrase re-authorisation;
- endpoints allowed to use it;
- last validation time;
- expiry or rotation metadata.

Plaintext secrets MUST NOT be stored in SQLite, logs, crash dumps, command lines, environment variables, QML properties, or long-lived general heap objects.

## 8.11 Relay

A **Relay** is an optional always-on software agent on the same Layer-2 network as sleeping endpoints. It emits Wake-on-LAN packets after an authenticated request from the controller.

A relay is not an RDP/VNC proxy in P0.

## 8.12 Companion

The optional **Endpoint Companion** is a small authenticated service installed on an endpoint. It MAY provide:

- endpoint identity and capability discovery;
- reachability/health;
- Wake-on-LAN relay for other machines;
- audio when the base protocol lacks it;
- file transfer;
- native notification forwarding;
- session/user state;
- safe sleep/restart/shutdown requests;
- optional metrics and job integrations;
- enumeration and projection of endpoint virtual desktops/workspaces where supported;
- creation and lifecycle management of a dedicated virtual output where supported;
- a projection-specific authenticated RFB endpoint or tunnel that reuses the controller’s VNC worker.

The companion MUST NOT be required for ordinary RDP or VNC display and control.

## 8.13 Virtual desktop descriptor and projection

A **Virtual Desktop Descriptor** describes an endpoint OS workspace that may be projectable.

Required fields:

- endpoint ID;
- opaque platform/provider ID when available;
- user-visible name;
- provider type: Windows virtual desktop, Linux workspace, macOS Space, companion-managed virtual output, or other;
- current ordinal for display only;
- active/inactive state if observable;
- projection capability mode;
- whether projection changes the physical console;
- whether multiple simultaneous projections are supported;
- permission state;
- identity stability across reconnect/reboot;
- last observed timestamp.

A **Desktop Projection** is a durable binding from a descriptor to a RemoteWM surface.

It owns:

- projection ID and user-visible alias;
- endpoint ID and provider ID;
- source selector and rebind policy;
- requested projection mode;
- negotiated projection mode;
- canonical width, height, scale, and frame policy;
- RDP/RFB transport profile or authenticated companion tunnel reference;
- input, clipboard, audio, trust-zone, and lock policies;
- reconnect and permission state;
- optional workspace/tile references.

A projection is not the virtual desktop itself. Deleting a projection MUST NOT delete the endpoint desktop or close its applications.

Identity rules:

- never bind solely by ordinal such as “Desktop 2”; ordinals can change after reorder or reboot;
- prefer an OS/provider stable ID;
- if the platform has no stable public identity, create a companion-managed marker and require explicit confirmation after ambiguity;
- if the intended source cannot be proven, enter `Unbound`; never substitute the active desktop.

Projection lifecycle states:

```text
Unavailable → PermissionRequired → Ready → Starting → Live
                                      ↘ Error / Unbound
Live → Suspended / Stale / PermissionRequired / Unbound / Stopped
```

---

# 9. Connection semantics and capability model

## 9.1 Two primary user-visible modes

### Session mode

Typical examples:

- Windows Remote Desktop;
- xrdp;
- GNOME Remote Login;
- other RDP servers that create or attach a remote login session.

Likely properties:

- credentials are supplied during protocol authentication;
- the remote desktop may be virtual rather than the physical monitor;
- remote resolution can often be negotiated;
- audio and richer clipboard channels may be available;
- reconnect can attach to a persistent server-side session;
- on client Windows editions, connecting may lock or take over the local console.

### Console-mirroring mode

Typical examples:

- standard VNC on Windows;
- macOS Screen Sharing exposed to a VNC viewer;
- TigerVNC or another server sharing an existing Linux desktop.

Likely properties:

- the client sees the graphical console already present;
- local and remote users may contend for the same pointer and screen;
- screen geometry often follows the physical/virtual display configured at the endpoint;
- VNC itself has no standard audio or file-transfer channel;
- VNC authentication does not necessarily unlock an OS screen lock;
- display behaviour depends heavily on the server.

The tile header or endpoint inspector MUST show the active mode. A setup wizard MUST explain whether local physical monitors will be blanked, locked, mirrored, or unaffected where this is known.

## 9.2 Linux modes

Linux is not one remote-desktop behaviour:

- KDE’s integrated RDP server can share the running Plasma session.
- GNOME exposes separate concepts for Desktop Sharing and Remote Login.
- xrdp provides a graphical remote login and commonly creates or reconnects a separate Xorg session.
- VNC servers may share the physical session or create a virtual session depending on server configuration.

The profile therefore stores the observed mode rather than inferring it permanently from the OS name.

## 9.3 Windows modes

- Windows Professional, Enterprise, Education, and Server editions can host Microsoft RDP; Home cannot host incoming Microsoft RDP.
- Client Windows editions generally provide one interactive user session and may lock the local console when RDP attaches.
- Windows Server/RDS semantics and licensing differ and must not be inferred from consumer Windows.
- A third-party VNC server can provide console mirroring even where Microsoft RDP hosting is unavailable.
- Network Level Authentication and certificate verification SHOULD be required for RDP.
- Remote Credential Guard is a useful Windows-domain capability but is Kerberos- and Windows-client-specific; it cannot serve as the cross-platform authentication foundation.

## 9.4 macOS modes

The universal P0 route is standard RFB/VNC through macOS Screen Sharing or Remote Management.

Important limits:

- Apple warns that generic third-party VNC access may not encrypt keystrokes; RemoteWM MUST require an encrypted tunnel or a verified encrypted VNC security type rather than expose legacy VNC directly.
- Apple’s High Performance screen sharing provides better frame rate, colour, and audio, but requires Apple Silicon on both client and host and a sufficiently recent macOS. It is therefore not part of the cross-platform RDP/VNC baseline.
- Standard RFB does not provide generic audio.
- Wake for network access is an endpoint setting, not a guarantee that every Mac state and network arrangement can be awakened by a generic controller.

## 9.5 Capability object

Each established session MUST publish a capability object rather than relying on OS heuristics.

Example:

```json
{
  "session_id": "01JZ...",
  "protocol": "rdp",
  "mode": "Session",
  "video": {
    "dynamic_resolution": true,
    "multi_monitor": true,
    "remote_cursor": true,
    "relative_pointer": true,
    "max_width": 7680,
    "max_height": 4320
  },
  "input": {
    "unicode_text": true,
    "physical_scancodes": true,
    "secure_attention_sequence": "brokered"
  },
  "clipboard": {
    "text": true,
    "html": true,
    "images": true,
    "files": false
  },
  "audio": {
    "playback": true,
    "capture": false
  },
  "session": {
    "server_side_persistence": "policy-dependent",
    "suppress_output": true
  },
  "virtual_desktops": {
    "enumerate": true,
    "projection_modes": ["ActiveOnly", "Independent"],
    "multiple_simultaneous": false,
    "stable_identity": "provider-session",
    "requires_companion": true,
    "changes_physical_console": true
  },
  "identity": {
    "encrypted_transport": true,
    "peer_verified": true
  }
}
```

Capability changes after reconnect MUST update the UI and disable invalid actions.

## 9.6 Baseline capability matrix

| Feature | Windows RDP | Linux RDP current-session | xrdp / remote login | Generic VNC/RFB | macOS generic VNC |
|---|---:|---:|---:|---:|---:|
| Screen + keyboard + pointer | Yes | Yes | Yes | Yes | Yes |
| Saved connection credentials | Yes | Yes | Yes | Yes | Yes |
| Attaches to physical console | Usually no | Often yes | Usually no | Server-defined, often yes | Yes |
| Dynamic remote resolution | Strong | Server-dependent | Common, server-dependent | Extension/server-dependent | Limited/server-dependent |
| Multiple remote virtual monitors | Strong, implementation-dependent | Server-dependent | Server-dependent | Non-standard/extension | Not baseline |
| Text clipboard | Yes | Current implementations vary | Yes | Common RFB extension/message | Common |
| Rich clipboard/files | RDP channels | Varies | Varies | No standard portable baseline | No baseline |
| Audio | Common | Server-dependent | Server-dependent | No standard | No standard |
| Relative/raw pointer | Often | Server-dependent | Server-dependent | Limited | Limited |
| Auto reattach to graphical session | Common, policy-dependent | Current session remains | Common | Console remains | Console remains |
| Generic cross-platform client | Yes via FreeRDP | Yes via FreeRDP | Yes via FreeRDP | Yes | Yes |
| Safe over untrusted internet without VPN | Only with correct TLS/gateway policy | Depends | Depends | Not legacy VNC | Not legacy VNC |
| Named OS virtual desktop as separate screen | No baseline; provider/companion-dependent | Compositor/companion-dependent | Session itself only unless companion adds projection | No RFB baseline; companion may publish a dedicated RFB surface | No generic Space baseline; active-only/provider-dependent |

“Server-dependent” MUST be represented in the product as a tested capability, not assumed support.

## 9.7 Virtual desktop projection capability

The endpoint/provider MUST publish one of these modes per descriptor:

```cpp
enum class DesktopProjectionMode {
    Unsupported,
    ActiveOnly,
    Independent,
    DedicatedVirtualOutput
};
```

Semantics:

- `Unsupported`: no safe supported projection path exists.
- `ActiveOnly`: projection requires the source desktop to become the endpoint’s active desktop. Only one active-only source per endpoint graphical session may be represented as live at a time.
- `Independent`: the source can remain inactive on the physical console while being rendered and controlled remotely.
- `DedicatedVirtualOutput`: the provider creates a new software output and exposes it as a screen; the user or companion binds a task workspace/window set to it.

Capabilities MUST separately report:

- enumerate/create/delete/rename observability;
- stable identity quality;
- simultaneous projection limit;
- input isolation;
- local-console impact;
- supported resolutions/scales;
- capture and control permission state;
- whether projection survives endpoint lock, desktop reorder, reconnect, logout, and reboot;
- whether the projection transport is RDP-native, RFB, or companion-tunnelled RFB.

### Platform implementation posture

- **Linux/Wayland:** target first. Prefer compositor-supported virtual outputs and PipeWire/portal streams, with compositor-specific workspace binding where required. An independently projected desktop/output should be exported through an authenticated RFB service so the controller reuses its normal VNC worker.
- **Windows:** the supported public virtual-desktop interface is sufficient for window membership/movement scenarios but must not be assumed to provide full enumeration, arbitrary switching, or independent capture of inactive desktops. Do not ship against undocumented Explorer interfaces. Treat active-only projection or a separate remote session/virtual-output implementation as distinct capabilities.
- **macOS:** ScreenCaptureKit exposes displays, applications, and windows as capture sources; a Space is not assumed to be a public independently capturable screen object. Support active-only or a dedicated presentation surface only where supported APIs and permissions prove the behaviour. Do not rely on private Space/virtual-display APIs in shipping builds.

A connection profile may expose no projection capability while the same endpoint’s companion exposes one. Core merges capabilities by source and displays provenance.

---

# 10. Information architecture and screen model

## 10.1 Primary views

### Workspace view

The normal operating view. It contains remote tiles and minimal local chrome.

### Overview

A keyboard-invoked overview of:

- active workspace tiles;
- other connected endpoints;
- sleeping/offline endpoints;
- recent endpoints;
- workspaces;
- alerts requiring attention.

The overview is not a separate connection manager. Activating an item focuses it in its workspace or opens it in the current workspace according to command intent.

### Command palette

A fuzzy-search palette for every action:

- endpoint names and aliases;
- workspaces;
- connect/wake/reconnect/disconnect;
- move/resize/swap;
- audio;
- clipboard;
- special keys;
- virtual desktop publish, rebind, activate, and stop actions;
- settings;
- diagnostics.

All palette commands MUST have stable machine-readable command IDs for CLI and automation parity.

### Endpoint inspector

Shows:

- endpoint identity and trust state;
- current protocol/mode;
- addresses and reachability;
- capabilities;
- credential profile;
- Wake-on-LAN and relay;
- display/resolution policy;
- session lifecycle policy;
- clipboard/audio rules;
- certificate history;
- diagnostic metrics;
- virtual desktop/workspace descriptors, projection modes, permission state, local-console impact, and publish/stop/rebind actions.

### Workspace editor

Keyboard-usable editor for:

- displays and zones;
- tile placement;
- endpoint selection;
- session activation;
- projected-desktop surface selection and binding;
- focus sequence;
- privacy/protection policy.

### Settings and onboarding

Contains controller-wide input, security, display, update, and storage settings.

## 10.2 Local chrome

Local chrome SHOULD be hidden or extremely compact during normal use.

Every visible tile can expose on hover, keyboard inspection, or persistent preference:

- endpoint alias;
- OS icon;
- protocol/mode;
- connection state;
- freshness age;
- latency;
- audio state;
- trust-zone marker;
- current input target marker.

Do not permanently consume 40–60 pixels of every tile for a title bar. A small overlay chip or edge rail is preferable.

## 10.3 Live, stale, and cached frames

A remote image MUST carry freshness semantics.

States:

- **Live:** frames are being received and session is connected.
- **Quiet live:** connected, no framebuffer changes; freshness remains valid.
- **Suppressed:** connected, output intentionally suppressed; cached frame shown only with a suppression marker.
- **Reconnecting:** cached frame visibly dimmed/treated as stale.
- **Offline:** cached frame shown only if the user has enabled it, with timestamp and strong offline overlay.
- **Identity blocked:** no remote image accepted after a peer identity change.
- **Locked/shielded:** remote pixels hidden because the controller is locked.

The product MUST never make a disconnected production console look live.

## 10.4 Status design

Connection status should be glanceable but not animated theatrics.

Suggested state labels:

- Sleeping
- Waking
- Probing
- Authenticating
- Connecting
- Live
- Background
- Output paused
- Reconnecting
- Authentication required
- Identity changed
- Offline
- Error

Spinner animations SHOULD stop after an initial interval and become quiet progress indicators.

---

# 11. Workspace and layout design

## 11.1 Workspace activation

Activating a workspace performs an atomic local transition:

1. load the workspace model;
2. match the current topology profile;
3. resolve zone mapping;
4. ensure required sessions are waking/connecting;
5. place tiles immediately using cached frames/placeholders;
6. set visibility tiers;
7. apply audio policy;
8. set focus to `None` until the preferred endpoint is input-ready;
9. focus the preferred endpoint when safe, or retain `None` if policy requires explicit choice.

Workspace activation MUST NOT wait synchronously for network operations.

## 11.2 Saved versus temporary geometry

The layout has two layers:

- **Saved geometry:** durable workspace definition.
- **Ephemeral geometry:** zoom, peek, picture-in-picture, temporary swap, or presentation mode.

Commands MUST clearly distinguish:

- temporary maximise;
- edit layout;
- save current layout;
- revert layout.

Accidental pointer drags SHOULD be disabled by default in locked workspaces.

## 11.3 Ultrawide zoning

Provide built-in templates:

- `50 / 50`;
- `66 / 34`;
- `34 / 66`;
- `25 / 50 / 25`;
- `33 / 34 / 33`;
- `main + right rail`;
- `main + two stacked right`;
- `centre 16:9 + side rails`;
- `four quadrants`;
- `full + picture-in-picture`.

A zone editor MUST allow:

- keyboard nudging;
- percentage entry;
- snap lines;
- minimum tile size;
- aspect-ratio preview;
- naming;
- export/import.

## 11.4 Topology fingerprinting

A topology profile fingerprint SHOULD use:

- display vendor/product identity;
- serial if available;
- connector/path;
- native mode;
- scale factor;
- orientation;
- relative geometry;
- laptop internal-panel identity.

Because docks and OS APIs can report unstable identifiers, matching MUST support weighted/fuzzy comparison.

Example scoring:

```text
same serial                    +100
same vendor/product             +40
same native resolution          +20
same orientation                +10
same relative neighbour pattern +20
same connector                   +5
```

The highest match above a configured confidence threshold activates automatically. Low-confidence matches prompt once and can be learned.

## 11.5 Layout remapping when displays disappear

When a desk workspace is shown on a laptop:

1. preserve the primary/focused endpoint;
2. map it to the main laptop zone;
3. place other visible endpoints into:
   - a compact strip;
   - an overview-only set;
   - or a tab stack, according to workspace policy;
4. retain original desk geometry untouched;
5. remember laptop-specific ephemeral focus;
6. restore the desk layout when the topology returns.

The solver MUST not overwrite a desk layout with collapsed laptop coordinates.

## 11.6 Directional focus algorithm

`FocusLeft`, `FocusRight`, `FocusUp`, and `FocusDown` should select spatially, not by insertion order.

Suggested algorithm:

1. compute candidate tile centres in workspace logical coordinates;
2. reject candidates outside the requested half-plane;
3. score angular deviation from the requested axis;
4. score edge-to-edge distance;
5. prefer candidates with overlapping projection on the orthogonal axis;
6. use recent focus order only as final tie-breaker.

This algorithm MUST be deterministic and unit-tested with mixed-size tiles and multiple displays.

## 11.7 Remote display stability policies

The product MUST offer four explicit policies.

### Stable Canvas — default

- Remote desktop has a canonical resolution chosen per profile.
- Local tile changes scale/crop the same remote canvas.
- Remote applications do not rearrange when the user zooms, changes workspaces, or moves tiles.
- When the active tile becomes much larger, the user may request a one-off remote resize.

Recommended for IDEs, Unity, DCC tools, dashboards, and any carefully arranged desktop.

### Adaptive Focus

- Background uses a stable canonical resolution.
- When a tile becomes focused and remains geometrically stable for a debounce interval, RemoteWM requests a remote resize.
- On focus loss, resolution remains until another policy transition; it does not immediately accordion back and forth.

Recommended where foreground pixel sharpness matters more than remote window stability.

### Workspace Bound

- Remote resolution changes only when a saved workspace is activated.
- All tiles in that workspace have known canonical remote sizes.
- Temporary zoom never changes remote resolution.

Recommended for repeatable QA and demonstrations.

### Explicit Multi-monitor

- RemoteWM presents an explicit remote virtual-monitor topology.
- Each remote monitor maps to one or more local zones.
- Changes require confirmation because remote windows may move.
- Supported only for capable RDP sessions.

Recommended for a remote workstation that should itself behave as a multi-monitor desktop.

## 11.8 Fit modes

Per tile:

- `Contain` — preserve aspect, letterbox; default.
- `Cover` — preserve aspect, crop.
- `OneToOne` — pixel-perfect with pan.
- `Stretch` — opt-in only; generally discouraged.
- `SmartPan` — one-to-one around pointer/focus, P1.

Pointer mapping MUST use the actual content rectangle after letterboxing/cropping.

## 11.9 Coordinate spaces

The renderer and input system MUST explicitly model:

1. physical display pixels;
2. local device-independent pixels;
3. workspace logical coordinates;
4. tile rectangle;
5. content rectangle after fit;
6. remote surface pixels;
7. remote desktop logical coordinates, if protocol exposes them.

No component may infer one coordinate space from an unlabelled pair of integers.

Use typed structs, for example:

```cpp
struct LocalDipPoint { double x; double y; };
struct PhysicalPixelPoint { int32_t x; int32_t y; };
struct RemotePixelPoint { int32_t x; int32_t y; };
struct NormalizedPoint { double x; double y; };
```

## 11.10 Virtual desktop projection layout semantics

A projected desktop is a normal `Surface` for layout purposes and may be:

- tiled beside another endpoint or beside another projection from the same endpoint;
- assigned to a named zone;
- maximised, peeked, hidden, or placed in overview;
- given a direct focus slot;
- retained without a visible tile;
- subject to Stable Canvas, fit, freshness, audio, clipboard, and shield policies.

Its label MUST include both endpoint and source, for example `Mac Build / Presentation Space`, unless a presentation alias is active. Two projections from one endpoint MUST remain visually distinguishable.

Local geometry changes MUST NOT change the endpoint’s active virtual desktop. Resolution changes target only the projection’s virtual output/canvas. In `ActiveOnly` mode, changing the source desktop is a session-control action requiring confirmation, not a layout side effect.

When an independent projection becomes unavailable, its tile remains in place with an `Unbound`, `Permission required`, or `Unsupported after update` overlay. The solver MUST NOT replace it with the endpoint console surface.

---

# 12. Keyboard-first interaction design

## 12.1 Leader model

The product MUST use a configurable **Leader** mechanism for commands that must never be forwarded accidentally.

Onboarding SHOULD offer:

- a user-remapped Caps Lock as Hyper;
- a multi-modifier chord;
- a rarely used function key;
- a two-key prefix similar to terminal multiplexers.

The UI and documentation use the symbolic `<Leader>` rather than assuming one universal key.

Requirements:

- Leader is consumed locally.
- A configurable timeout ends prefix mode.
- The command HUD appears only after a short delay so expert use remains visually quiet.
- A double-Leader or explicit command MAY send the physical Leader key to the remote endpoint.
- `<Leader> Esc` always releases pointer/exclusive input and returns control locally.
- Shell mode MUST guarantee the escape chord.
- Application mode MUST disclose shortcuts the host OS reserves and cannot be captured.

## 12.2 Default command map

All bindings are configurable, but a complete default grammar is required.

### Navigation

| Command | Default |
|---|---|
| Focus endpoint slot 1–9 | `<Leader> 1` … `<Leader> 9` |
| Activate workspace slot 1–9 | `<Leader> Shift+1` … `<Leader> Shift+9` |
| Focus left/down/up/right | `<Leader> H/J/K/L` |
| Focus left/down/up/right alternative | `<Leader> Arrow` |
| Focus previous endpoint | `<Leader> Backtick` |
| Cycle recent endpoints | `<Leader> Tab` |
| Show overview | `<Leader> Space` |
| Command palette | `<Leader> P` |
| Clear input focus | `<Leader> 0` |
| Escape capture/cancel | `<Leader> Esc` |

### Tile control

| Command | Default |
|---|---|
| Maximise/restore focused tile | `<Leader> Enter` |
| Temporary peek | `<Leader> Z` |
| Move tile mode | `<Leader> M` |
| Swap with direction | `<Leader> Shift+H/J/K/L` |
| Resize toward direction | `<Leader> Ctrl+H/J/K/L` |
| Toggle picture-in-picture | `<Leader> I` |
| Toggle fit mode | `<Leader> F` |
| Lock/unlock workspace editing | `<Leader> Shift+L` |
| Save layout | palette command; no dangerous single chord |

### Session control

| Command | Default |
|---|---|
| Wake focused endpoint | `<Leader> W` |
| Connect/reconnect | `<Leader> R` |
| Disconnect transport | `<Leader> D` |
| Endpoint inspector | `<Leader> E` |
| Suppress/resume output | `<Leader> Q` |
| Toggle persistence policy | palette/inspector |
| Send special key | `<Leader> S` |
| Publish/inspect virtual desktop projection | `<Leader> G` |

### Media and data

| Command | Default |
|---|---|
| Audio follows focused endpoint | `<Leader> A` |
| Pin/unpin focused audio | `<Leader> Shift+A` |
| Mute all remote audio | `<Leader> U` |
| Clipboard history/provenance | `<Leader> C` |
| Paste explicitly into focused endpoint | `<Leader> V` |
| File transfer | P1 palette action |

## 12.3 Direct endpoint slots

Direct slots are not workspaces. They are stable muscle-memory references to endpoints.

Example:

```text
1 Main Linux
2 Windows Workstation
3 Mac Build
4 GPU Host
5 Laptop
6 CI/Utility
```

If a slotted endpoint is not visible in the active workspace:

- pressing its slot focuses it in its home workspace by default;
- an alternative preference temporarily opens it as picture-in-picture;
- holding a modifier may add it to the current workspace.

The action must be predictable and user-configurable.

## 12.4 Input ownership states

The controller has exactly one global input ownership state:

```text
LocalCommand
RemoteFocused(session_id)
RemoteExclusive(session_id)
NoTarget
Shielded
```

- `LocalCommand`: Leader prefix, overview, command palette, or settings.
- `RemoteFocused`: ordinary keys and mapped pointer events go to one endpoint.
- `RemoteExclusive`: raw/relative pointer or application capture; local escape chord remains.
- `NoTarget`: no endpoint receives keys.
- `Shielded`: controller lock or security overlay; no endpoint input.

There is never an implicit “last tile under the pointer receives keyboard” state unless the user enables hover-focus policy.

## 12.5 Safe focus transition

When changing input target:

1. stop accepting new remote-directed events;
2. send key-up events for every depressed key/modifier to the old session;
3. release remote pointer buttons if necessary;
4. clear local input-state tracking;
5. set the new target;
6. show a brief target confirmation;
7. begin forwarding new events.

Events captured before the target transition MUST NOT be replayed into the new endpoint.

## 12.6 Visual target certainty

The focused endpoint MUST be indicated using more than colour alone:

- a focus outline;
- a labelled target chip;
- optional brief centre overlay showing endpoint name;
- cursor-state distinction where appropriate;
- trust-zone icon/text.

Protected endpoints SHOULD use a persistent banner or patterned marker. Do not rely on “red means production” as the only cue.

## 12.7 Hover focus

Default: click or keyboard focus.

Optional seamless mode:

- pointer crossing into another tile starts a short dwell timer;
- focus changes only if no pointer button is held;
- focus does not change during drag;
- the threshold is configurable;
- an edge transition can be cancelled by moving back;
- the target indicator changes before keyboard routing changes.

Keyboard focus SHOULD NOT follow an accidental one-pixel boundary crossing.

## 12.8 Physical versus logical keyboard modes

### Physical mode — default for development

Forward physical key positions/scancodes where the protocol supports them. This preserves shortcuts such as Ctrl+Shift+P according to the remote keyboard layout.

### Text mode

Use Unicode/text composition for entered text. This helps with characters that cannot be represented reliably through physical mapping.

The input layer SHOULD combine the modes:

- shortcuts and non-text keys through physical events;
- committed IME/text input through Unicode/text path when available.

The tile status can show a keyboard-layout mismatch warning.

## 12.9 Platform modifier profiles

Provide presets:

- `Physical`: preserve key positions.
- `Native target`: local Super maps to Command on macOS, Super on Linux, Windows key on Windows.
- `Mac from PC keyboard`: Alt/Option and Super/Command mapping.
- `PC from Mac keyboard`: Command-to-Windows/Super, Option-to-Alt.
- custom mapping.

Mapping occurs after local Leader interception but before protocol encoding.

## 12.10 System-reserved keys

Some combinations cannot be intercepted or sent normally:

- Windows secure attention sequence;
- macOS system shortcuts;
- Linux compositor-reserved shortcuts;
- laptop hardware keys.

Provide a **Send Special Key** palette with protocol-supported mechanisms:

- Ctrl+Alt+Delete / secure attention;
- Ctrl+Alt+Backspace, where desired;
- Windows key;
- Command/Option combinations;
- Print Screen;
- Break/Pause;
- function keys;
- lock screen.

Unsupported combinations MUST be disabled with an explanation.

## 12.11 Global shortcut implementation modes

### Shell mode

The application is the full-screen/kiosk shell and owns input except for system emergency paths. This provides the most reliable semantics.

### Full-screen application mode

The app captures keys while its windows are focused. Selected global commands are registered with OS APIs.

### Windowed application mode

The host window manager retains more shortcuts. RemoteWM registers only approved globals and must not promise complete interception.

On Wayland, global shortcuts and input capture depend on compositor/portal support. The product should prefer the XDG Global Shortcuts and Input Capture portals rather than insecure compositor-specific hacks.

---

# 13. Pointer, cursor, and touch input

## 13.1 Pointer routing

Pointer events are routed only to:

- the focused tile under click-to-focus policy; or
- the active tile under hover-focus policy; or
- the exclusive tile under relative mode.

Clicks on local chrome are never forwarded.

## 13.2 Pointer coordinate transform

For absolute pointer protocols:

```text
local physical pixel
→ local DIP
→ tile-local coordinate
→ content-rectangle coordinate
→ fit/crop transform
→ remote framebuffer pixel
→ protocol coordinate
```

Coordinates outside the content rectangle do not generate endpoint pointer events unless an explicit pan gesture is active.

## 13.3 Cursor rendering

Prefer a locally rendered remote cursor when the protocol exposes cursor shape and hotspot. Benefits:

- lower perceived latency;
- consistent scaling;
- cursor remains visible when background frame rate is reduced.

Fallback to the cursor embedded in the remote framebuffer.

The product must avoid showing both.

## 13.4 Relative pointer mode

RDP sessions may support relative/raw mouse semantics. Generic VNC generally does not provide an equivalent portable capability.

Use:

- explicit entry into exclusive mode;
- visible capture indicator;
- guaranteed `<Leader> Esc` release;
- no hover-focus changes while captured.

## 13.5 Multi-pointer and local console contention

VNC often controls the same pointer as a person at the endpoint. The product cannot solve contention at the protocol layer.

When companion or server metadata reveals a local user is active, RemoteWM SHOULD warn or mark the endpoint as shared-console. It MUST NOT claim exclusive ownership unless the protocol/server guarantees it.

## 13.6 Touch and pen

P0 maps touch to pointer for basic use only. Native multi-touch, pressure, pen tilt, and high-resolution wheel forwarding are P2 and capability-gated.

---

# 14. Session lifecycle and persistence

## 14.1 Session states

```mermaid
stateDiagram-v2
    [*] --> Offline
    Offline --> Waking: wake requested
    Waking --> Probing: packet sent
    Offline --> Probing: connect requested
    Probing --> Authenticating: endpoint reachable
    Probing --> Offline: wake timeout
    Authenticating --> Connecting: credentials accepted
    Authenticating --> AuthRequired: credential/MFA needed
    Authenticating --> IdentityBlocked: peer identity changed
    Connecting --> ConnectedFocused
    Connecting --> ConnectedBackground
    ConnectedFocused --> ConnectedBackground: focus leaves
    ConnectedBackground --> ConnectedFocused: focus enters
    ConnectedBackground --> OutputSuppressed: hidden/policy
    OutputSuppressed --> ConnectedBackground: visible
    ConnectedFocused --> Reconnecting: transport lost
    ConnectedBackground --> Reconnecting: transport lost
    OutputSuppressed --> Reconnecting: transport lost
    Reconnecting --> Authenticating: endpoint reachable
    Reconnecting --> Offline: policy exhausted
    AuthRequired --> Authenticating: user resolves
    IdentityBlocked --> Authenticating: user accepts new identity
    ConnectedFocused --> Disconnecting: explicit/policy
    ConnectedBackground --> Disconnecting: explicit/policy
    OutputSuppressed --> Disconnecting: explicit/policy
    Disconnecting --> Offline
```

## 14.2 Persistence policies

Per profile:

- `Manual`;
- `WhileVisible`;
- `WhileWorkspaceActive`;
- `MaintainWhileControllerLoggedIn` — recommended default;
- `AlwaysConnectedWhileAppRuns`;
- `SensitiveDisconnectOnLock`;
- `NeverAutoConnect`.

`MaintainWhileControllerLoggedIn` means:

- connect automatically after vault unlock if the endpoint is needed;
- stay connected when hidden;
- suppress output when not visible;
- reconnect after transient failure;
- disconnect when the controller user logs out or RemoteWM exits;
- shield, but do not necessarily disconnect, when the controller locks.

## 14.3 Visibility tiers

A session’s protocol transport and visual demand are separate.

| Tier | Typical state | Frame policy | Audio | Input |
|---|---|---|---|---|
| `Focused` | Active tile | Highest negotiated rate/quality | Follow/pinned | Enabled |
| `Visible` | Background tile | 10–20 fps target or damage-driven | Muted unless pinned | Disabled until focus |
| `Thumbnail` | Overview | 1–5 fps or damage-coalesced | Muted | Disabled |
| `HiddenPersistent` | Other workspace | Suppress output or minimal updates | Muted | Disabled |
| `Shielded` | Controller locked | Suppress output; no local pixels | Muted | Impossible |
| `Disconnected` | No transport | Cached frame only, stale-labelled | None | Impossible |

For RDP, use output suppression/refresh PDUs where supported. For VNC, stop incremental update requests or request at very low cadence, then request a full refresh on reveal.

## 14.4 Reconnect policy

Use bounded exponential backoff with jitter:

```text
0.5 s, 1 s, 2 s, 4 s, 8 s, 15 s, 30 s, then 60 s
```

Reset after a stable connection interval.

Retry categories:

- network unavailable: retry;
- host sleeping: offer/perform wake, then retry;
- credential rejected: stop and mark AuthRequired;
- certificate changed: stop and mark IdentityBlocked;
- server busy/licence denied: retry slowly with visible reason;
- protocol incompatibility: stop;
- explicit remote logout: reconnect only if policy says to create a new session.

## 14.5 Remote lock screens

Connection authentication and remote OS unlock are distinct.

RemoteWM P0 guarantees:

- saved RDP/VNC connection credentials can be supplied automatically;
- a persistent/reconnected RDP session can often be reattached;
- a VNC console can remain connected to whatever the endpoint displays.

RemoteWM P0 does **not** guarantee:

- universal automatic unlocking of Windows, Linux, or macOS secure lock screens through VNC;
- bypass of endpoint MFA;
- endpoint policy that logs out idle sessions;
- preservation of sessions terminated by endpoint policy or reboot.

Endpoint onboarding SHOULD test and explain observed behaviour.

## 14.6 Master lock behaviour

Policies:

### Shielded Persistence — default

- keep eligible transports;
- suppress frames;
- mute audio;
- disable clipboard;
- disable input;
- hide all cached pixels;
- unlock with the controller OS session.

### Disconnect Sensitive

- Shielded Persistence for ordinary endpoints;
- disconnect sensitive/production profiles;
- wipe session secrets.

### Disconnect All

- disconnect all remote transports on controller lock.

A controller lock event has priority over all UI and protocol events.

## 14.7 Shutdown and endpoint power control

Power actions are separate commands:

- disconnect;
- log out remote user;
- lock endpoint;
- sleep endpoint;
- restart endpoint;
- shut down endpoint.

Only disconnect is universally available. Other actions require a protocol mechanism, optional companion, or user-driven remote UI.

No workspace transition may implicitly invoke endpoint power actions.

## 14.8 Projection lifecycle and persistence

A desktop projection has an independent lifecycle from the endpoint’s main RDP/VNC session.

Rules:

- a projection MAY remain connected while hidden under the same visibility-tier policies as other sessions;
- reconnect MUST revalidate companion identity, provider capability, source identity, and permission before replaying input;
- endpoint lock MUST shield the projected pixels and disable input unless the OS/provider explicitly exposes a safe lock-screen surface and policy allows it;
- controller lock applies the normal Shielded policy;
- a projection MUST NOT automatically activate an endpoint desktop after reconnect merely to recover a frame;
- an active-only projection may reconnect into `ReadyButInactive` and await explicit user activation;
- if the source is deleted or identity cannot be proven, enter `Unbound`;
- stopping a projection releases capture/input resources and its RFB/RDP transport but does not mutate endpoint desktop/application lifecycle;
- companion or compositor restart SHOULD restore companion-managed virtual outputs where safe, but the UI must show stale state until a fresh frame and source identity are confirmed.

---

# 15. Authentication and credential brokerage

## 15.1 User experience objective

From the user’s perspective:

> Sign into the controller once; routine endpoint connect and reconnect occurs without repeated credential prompts.

Technically this is **local vault unlock plus credential replay/delegation**, not one portable identity spanning every OS.

## 15.2 Vault architecture

1. Generate a random 256-bit application vault key.
2. Seal that key with the controller OS’s user-scoped secure storage:
   - DPAPI on Windows;
   - Keychain on macOS;
   - Secret Service/libsecret on Linux.
3. Encrypt endpoint secret records using an authenticated-encryption construction such as XChaCha20-Poly1305.
4. Store only ciphertext, nonce, version, policy metadata, and secure-store references in the local database.
5. Unseal the vault only after the user’s controller session is authenticated and unlocked.
6. Keep the key in protected memory where available.
7. Zeroise plaintext immediately after use.
8. Never send plaintext secrets through general logs, telemetry, QML bindings, crash reporters, or command-line arguments.

## 15.3 Credential delivery to workers

Protocol workers are separate processes. Secret delivery uses an ephemeral one-shot channel:

1. worker requests credential by opaque reference;
2. core validates worker identity, session ID, endpoint, and policy;
3. core creates a short-lived local IPC channel;
4. secret is written once;
5. worker consumes it into a dedicated secure buffer;
6. both ends close channel;
7. worker zeroises after protocol authentication;
8. secret is not retained for rendering/session operation unless the protocol library requires it;
9. reconnect requests a fresh delivery from the broker.

The protocol worker receives only the credential necessary for its endpoint.

## 15.4 Credential scopes

Support:

- endpoint-specific;
- endpoint group;
- protocol-specific;
- environment-specific;
- controller-local only;
- user-presence required for each use;
- user-presence required after lock;
- background reconnect allowed.

Production credentials SHOULD default to re-authorisation after controller lock.

## 15.5 RDP authentication

P0:

- NLA/CredSSP where supported;
- username/password/domain;
- certificate verification and pinning;
- saved credential replay;
- no NTLM downgrade without explicit policy;
- RDP Gateway deferred unless straightforward in pinned FreeRDP version.

P1/P2, after verified library support:

- smart card;
- Kerberos integration;
- gateway credential separation;
- client certificates;
- Remote Credential Guard-equivalent modes where genuinely supported and testable.

Do not expose a checkbox for security features merely because FreeRDP has a similarly named option; add only after integration tests prove the end-to-end property.

## 15.6 VNC authentication

RFB security varies widely.

P0 shipping policy:

- support encrypted VNC security types that can be independently verified;
- allow legacy VNC Authentication only over a trusted encrypted tunnel such as WireGuard;
- disable “None” authentication except an explicit developer/test mode bound to loopback;
- pin server certificates where TLS is used;
- warn that a VNC compatibility password may differ from the endpoint OS account.

## 15.7 Identity verification

For every connection profile:

- record protocol certificate/fingerprint or equivalent host identity;
- use trust-on-first-use only with a clear first-connect confirmation;
- display identity changes prominently;
- block input and credential replay after an unexpected change;
- permit explicit replacement with an audit record;
- support centrally provisioned pins later.

DNS name alone is not endpoint identity.

## 15.8 Optional independent vault lock

Users MAY enable:

- a RemoteWM passphrase;
- OS biometric/user-presence prompt;
- hardware-backed key;
- shorter unlock lifetime for sensitive credential groups.

The default personal-developer experience can use controller-session unlock, but enterprise policy must be able to require more.

## 15.9 What the product must not claim

Do not market the design as:

- passwordless across all endpoints;
- universal SSO;
- zero trust merely because secrets are stored;
- immune to a compromised controller;
- able to prevent a malicious remote host from observing input intentionally sent to it.

A compromised unlocked controller can control the user’s remote machines. The security architecture reduces exposure; it cannot abolish this trust relationship.

---

# 16. Clipboard, files, and data boundaries

## 16.1 Clipboard broker

The controller owns a local clipboard broker. Remote clipboard updates become broker entries with:

- origin endpoint;
- timestamp;
- MIME type;
- size;
- sensitivity label if known;
- trust zone;
- expiry;
- content hash.

The broker MUST NOT automatically broadcast every clipboard change to every endpoint.

## 16.2 P0 text flow

Default behaviour:

1. Copy on endpoint A updates the broker’s current text item.
2. The local clipboard may receive it according to policy.
3. Pasting into endpoint B is explicit:
   - ordinary paste when B is focused, if trust policy allows; or
   - `<Leader> V` to choose a broker item and target.
4. The product shows origin when crossing trust zones.
5. Sensitive clipboard entries expire quickly and can be manually cleared.

### 16.2.1 Clipboard channel of a new endpoint (as built)

Each connection profile has a clipboard channel (`ClipboardPolicy.direction`: off, to-remote, from-remote, both).
Until 2026-12 a new endpoint got none, so the clipboard silently did nothing until the user found the setting.
Default now (first-run setup, `ShellSettings::newEndpointClipboard`, "clipboard default for new machines"):

| Choice | Personal | Work | Production |
|---|---|---|---|
| **By trust zone** (default) | both | both | off |
| Off | off | off | off |
| On everywhere | both | both | both |

Why this is safe enough: an open channel moves nothing by itself. Text goes to an endpoint only on an explicit paste
(`<Leader> V`, or the remote's own paste of an offer the user made), comes back only through "Copy the remote
clipboard to this computer", and every transfer still passes the trust-zone matrix of §16.3 (Work → Personal is
refused, other crossings ask). Production stays off because a mis-paste there is the expensive mistake; it is turned
on per endpoint. Existing endpoints and edits keep their setting; the CLI keeps `--clipboard` (default off).

## 16.3 Trust zones

Built-in examples:

- Personal;
- Work;
- Development;
- Production;
- Sensitive;
- Untrusted.

Policy examples:

- Personal → Work text: prompt;
- Work → Personal: deny;
- Development → Production: prompt;
- Production → Development: text only;
- Untrusted → any: sanitise/plain text only;
- file transfer into Production: deny.

Policies are user configurable, but secure defaults should be offered.

## 16.4 Clipboard loops

The broker MUST prevent loops:

- assign an origin token/content hash;
- suppress an update returning unchanged to its origin;
- debounce rapid format negotiation;
- cap size;
- avoid continuously rewriting the local clipboard.

## 16.5 Rich clipboard

P1 may support:

- HTML;
- images;
- file lists;
- RTF;
- platform-specific rich formats.

Every format requires:

- size limits;
- parser hardening;
- trust-zone rules;
- downgrade-to-plain-text option;
- sanitisation where appropriate.

## 16.6 File transfer

P1 options, in preference order:

1. RDP drive/file redirection for capable sessions;
2. endpoint companion with authenticated chunked transfer;
3. user-configured network share;
4. explicit external tool integration.

Dragging a file visually from one tile to another MUST invoke the broker and confirmation logic; it must not imply that VNC natively supports file transfer.

## 16.7 Clipboard privacy

- Do not persist clipboard contents by default.
- Clipboard history is memory-only unless explicitly enabled.
- Never include clipboard contents in diagnostics.
- Clear sensitive entries on controller lock according to policy.
- Provide a one-command “clear broker and all local clipboard state” action.

---

# 17. Audio and communications

## 17.1 Audio policy

Default: **audio follows focus**.

Options:

- follow focused endpoint;
- pin one or more endpoints;
- mix selected endpoints;
- mute all;
- duck background endpoints;
- per-workspace policy.

The UI must distinguish:

- protocol audio available;
- companion audio available;
- audio unsupported;
- muted;
- pinned.

## 17.2 RDP audio

Use FreeRDP audio redirection where negotiated. Audio decoding/playback must not run on the UI thread.

Provide:

- per-session gain;
- latency/buffer setting;
- mute;
- device selection;
- reconnect handling.

## 17.3 VNC audio

Generic RFB has no standard audio. P0 displays “Audio unavailable in this connection mode.”

P1 companion audio may use an authenticated low-latency Opus stream. It remains separate from the VNC worker and capability object.

## 17.4 Microphone

Microphone redirection is P1 and off by default because it creates substantial privacy risk. Activation must show a persistent indicator and can be denied by trust zone.

---

# 18. Wake-on-LAN and reachability

## 18.1 Requirements and limits

Wake-on-LAN requires:

- endpoint firmware support;
- NIC/OS configuration;
- power to the NIC;
- a supported sleep/off state;
- network reachability for the magic packet;
- often a sender on the same broadcast domain.

The product can automate packets and retries; it cannot guarantee unsupported hardware states.

## 18.2 Direct wake

For a controller on the same LAN:

- store endpoint MAC;
- choose interface;
- send repeated magic packets to:
  - subnet broadcast;
  - configured directed broadcast;
  - optional unicast target;
- use UDP ports 9 and/or 7 by configuration;
- then probe the actual RDP/VNC port.

Do not treat a successful UDP send as proof the endpoint woke.

## 18.3 Relay wake

Broadcast packets generally do not traverse routed VPNs. For a remote LAN, use a RemoteWM relay:

```mermaid
sequenceDiagram
    participant C as Controller
    participant R as Authenticated Relay
    participant E as Sleeping Endpoint
    C->>R: mTLS wake request(endpoint UUID, nonce, expiry)
    R->>R: verify policy, replay protection, rate limit
    R-->>E: Wake-on-LAN magic packets on local interface
    R-->>C: packet emission result
    C->>E: bounded TCP reachability probes
    E-->>C: RDP/VNC port accepts
    C->>E: normal authenticated connection
```

Relay security:

- mutual TLS or Noise-based device authentication;
- endpoint allow-list;
- nonce and short expiry;
- replay protection;
- rate limiting;
- audit event;
- no arbitrary packet forwarding.

## 18.4 Reachability state machine

Probe in this order:

1. known overlay/private addresses;
2. LAN address appropriate to active network;
3. configured DNS name;
4. optional companion heartbeat;
5. protocol TCP connect.

ICMP is supplementary only.

Wake timeout and retry policy are endpoint configurable. Default total wake window: 120 seconds, with quiet status updates.

## 18.5 Discovery

P1 may discover endpoints through:

- mDNS;
- companion advertisements;
- known VPN peer metadata;
- explicit subnet scan on trusted networks.

Discovery must be opt-in and rate-limited. It must not attempt credentials automatically against discovered hosts.

---

# 19. Multi-controller and laptop handoff

## 19.1 P0 scope

P0 stores layouts locally. A user can install RemoteWM on desktop and laptop, but profile transfer is manual/exported.

Each controller independently connects to endpoints. The product warns that simultaneous control may:

- disconnect another RDP client;
- create another server session;
- mirror the same VNC console;
- cause pointer contention.

## 19.2 P2 encrypted sync

Synchronise non-secret and secret data separately.

Non-secret:

- endpoint aliases;
- workspaces;
- zones;
- direct slots;
- tags;
- policy metadata.

Secret:

- end-to-end encrypted envelopes per enrolled controller;
- no server-held decryption key;
- explicit enrolment approval from an existing controller;
- revocation and key rotation.

## 19.3 Controller lease

A soft controller lease prevents accidental dual control:

```text
endpoint_id
controller_id
lease_id
issued_at
expires_at
mode: observe | control
```

The lease is advisory without a companion/proxy, but controllers can coordinate.

Handoff:

1. target controller requests control;
2. current controller is notified;
3. user approves or policy auto-yields;
4. current controller releases input and disconnects/suppresses;
5. target connects;
6. server-side session is reattached where supported.

Do not promise pixel-perfect seamless handoff across protocols. Preserve workspace intent and session continuity where the endpoint supports it.


# 20. Technical architecture

## 20.1 Architectural overview

```mermaid
flowchart TB
    User[Keyboard / Pointer / Displays / Audio]
    Shell[remotewm-shell<br/>Qt Quick workspace UI]
    Core[remotewm-core<br/>state, policy, vault, orchestration]
    CLI[remotewm-cli]
    RDP1[remotewm-rdp-worker<br/>session A]
    RDP2[remotewm-rdp-worker<br/>session B]
    VNC1[remotewm-vnc-worker<br/>session C]
    VPROJ[remotewm-vnc-worker<br/>projected desktop]
    DB[(SQLite<br/>non-secret state)]
    Vault[(Encrypted vault<br/>OS-sealed key)]
    Companion[remotewm-companion<br/>projection provider / relay]
    EP1[Windows endpoint]
    EP2[Linux endpoint]
    EP3[macOS endpoint]
    VDesk[Endpoint virtual desktop / output]

    User <--> Shell
    Shell <--> Core
    CLI <--> Core
    Core <--> DB
    Core <--> Vault
    Core <--> RDP1
    Core <--> RDP2
    Core <--> VNC1
    Core <--> VPROJ
    RDP1 <--> EP1
    RDP2 <--> EP2
    VNC1 <--> EP3
    Core <-. authenticated control .-> Companion
    Companion -. WoL .-> EP1
    Companion <--> VDesk
    VPROJ <-- authenticated RFB tunnel --> Companion
    RDP1 -- shared frames --> Shell
    RDP2 -- shared frames --> Shell
    VNC1 -- shared frames --> Shell
    VPROJ -- shared frames --> Shell
    Shell -- timestamped input --> RDP1
    Shell -- timestamped input --> RDP2
    Shell -- timestamped input --> VNC1
    Shell -- timestamped input --> VPROJ
```

## 20.2 Process boundaries

### `remotewm-shell`

Responsibilities:

- one top-level Qt Quick window per local physical display;
- workspace and overview rendering;
- input capture and Leader state machine;
- tile geometry and local animation;
- command palette;
- status and local notifications;
- remote surface composition;
- local audio routing UI;
- accessibility tree for local UI.

It MUST NOT:

- store plaintext credentials;
- parse RDP or RFB network data;
- block on network operations;
- own durable session policy;
- trust worker-provided pixels or metadata without bounds checking.

### `remotewm-core`

A per-user daemon/service.

Responsibilities:

- authoritative domain state;
- SQLite persistence;
- topology matching and layout orchestration;
- session lifecycle policy;
- endpoint reachability and Wake-on-LAN;
- worker launch, authentication, monitoring, and teardown;
- credential vault;
- capability registry;
- clipboard broker;
- audio policy coordination;
- audit events;
- CLI/API server;
- optional sync and companion coordination;
- virtual-desktop descriptor discovery, projection lifecycle, permission, rebind, and transport orchestration.

It should remain running while the controller user is logged in, even if shell windows restart.

### `remotewm-rdp-worker`

One process per live RDP session.

Responsibilities:

- FreeRDP context and callbacks;
- RDP negotiation and authentication;
- certificate/fingerprint reporting;
- decoded framebuffer production;
- cursor updates;
- RDP input encoding;
- clipboard virtual channel;
- audio virtual channel;
- dynamic-resolution and monitor-layout requests;
- output suppression;
- metrics.

A worker crash affects one endpoint only.

### `remotewm-vnc-worker`

One process per live VNC/RFB session.

Responsibilities:

- RFB version/security negotiation;
- TLS/security-type handling;
- framebuffer decoding;
- damage tracking;
- cursor pseudo-encoding;
- input encoding;
- text clipboard;
- desktop-size changes;
- metrics.

### `remotewm-cli`

A thin local API client. It MUST never read the credential database directly.

### `remotewm-companion`

Optional endpoint/relay service.

Responsibilities are capability-based and separately permissioned. It must not become a privileged monolith.

For Virtual Desktop Projection it may host OS-specific providers that:

- enumerate projectable virtual desktops/workspaces;
- create or attach a dedicated virtual output;
- obtain a compositor-approved frame stream;
- map input to the projected source;
- publish a projection-specific RFB 3.8 server through the authenticated companion tunnel;
- report source identity, permission, local-console impact, and lifecycle changes.

The projection RFB service MUST NOT listen as an unauthenticated general-purpose VNC server on the LAN. The preferred design is a loopback-only RFB endpoint carried through the already authenticated companion channel, or an ephemeral mutually authenticated listener bound to the enrolled controller identity.

## 20.3 Why process-per-session

Benefits:

- protocol parser isolation;
- independent crash/restart;
- decoder parallelism;
- no single UI-thread bottleneck;
- per-session resource limits;
- simpler security sandboxing;
- easier version diagnostics.

Costs:

- IPC and shared-memory complexity;
- additional memory;
- cross-process texture sharing complexity.

The costs are justified because the product’s defining workload is several simultaneous untrusted network sessions. A single process hosting all protocol libraries creates an unacceptable blast radius.

## 20.4 Threading model

### Shell

- main/UI thread: QML object model and command dispatch;
- one render thread per `QQuickWindow` under Qt’s threaded render loop;
- no protocol decoding;
- no blocking database or network calls.

### Core

- event-loop thread;
- database worker;
- reachability/WoL worker pool;
- credential broker thread with minimal surface;
- optional audio mixer thread.

### Protocol worker

- network/event thread;
- decoder tasks as permitted by protocol library;
- framebuffer publication thread or lock-free producer path;
- audio path;
- IPC control loop.

All cross-thread messages use immutable value objects or clearly owned buffers.

---

# 21. Technology decisions

## 21.1 Language: C++23

Reasons:

- direct integration with FreeRDP’s C APIs;
- mature Qt support;
- low-copy frame handling;
- platform-native input and secure-store APIs;
- one language across shell, core, workers, relay, and CLI;
- suitable for the user’s likely engineering environment;
- easier coding-agent control than a mixed C++/Rust/C# stack.

Requirements:

- RAII for all handles;
- no owning raw pointers;
- strong typed IDs;
- `std::expected` or equivalent explicit error flow;
- sanitizers in CI;
- static analysis;
- fuzzing of protocol parsers;
- no exceptions across IPC or C callback boundaries;
- no secret-bearing `std::string` where a zeroisable secure buffer is required.

## 21.2 UI: Qt 6 Quick/QML

Reasons:

- cross-platform native windows;
- high-quality text and UI;
- multi-display APIs;
- accessibility;
- animation;
- integration with QRhi and the scene graph;
- native Windows, macOS, Wayland, and X11 support.

Use only modules whose licensing is compatible with the chosen distribution model. Essential Qt libraries can be used under LGPL obligations or commercial licensing; GPL-only modules must not be pulled in accidentally.

Do not require Qt Wayland Compositor. Linux shell mode can run the ordinary Qt application as the sole client under Cage.

## 21.3 Rendering: QRhi / scene graph

The shell must display remote framebuffers as GPU textures while allowing QML overlays.

Recommended implementation sequence:

1. MVP: `QQuickItem` + custom `QSGTexture` upload from shared-memory BGRA buffers.
2. Improved: `QQuickRhiItem` or `QSGRenderNode` with explicit texture updates and damage-region uploads.
3. Optimised: platform-native shared GPU surfaces:
   - DMA-BUF on Linux;
   - D3D shared resources/handles on Windows;
   - IOSurface/Metal shared textures on macOS.

Qt documents that QRhi supports portable rendering over APIs including Vulkan, Metal, Direct3D, and OpenGL. It also advises that multiple windows may benefit from separate render threads and QRhi instances to avoid presentation throttling; the architecture should follow that guidance.

## 21.4 RDP: FreeRDP library

FreeRDP is an Apache-licensed RDP implementation and library.

Rules:

- pin an exact tested release;
- monitor upstream security advisories;
- build only required channels/codecs;
- never shell out to `xfreerdp` for the product path;
- wrap FreeRDP behind an internal adapter interface;
- keep each context in its own worker process;
- use explicit certificate callbacks;
- test multi-monitor and mixed-DPI behaviour rather than assuming upstream correctness.

## 21.5 VNC/RFB: in-house client

RFB is standardised in RFC 6143 and is sufficiently bounded to implement a client.

Common VNC libraries such as LibVNCServer/LibVNCClient and TigerVNC are GPL-licensed. Unless the shipping product adopts a compatible licence or obtains other rights:

- a GPL library MAY be used in an isolated technical spike;
- code MUST NOT be copied from it into the proprietary implementation;
- the shipping client SHOULD implement RFB from the RFC and independently documented extensions;
- legal review is required before distribution.

## 21.6 Database: SQLite

Use SQLite in WAL mode for local non-secret state.

Requirements:

- schema migrations;
- foreign keys;
- typed repository layer;
- transactions for workspace changes;
- crash-safe writes;
- no plaintext secrets;
- periodic integrity check;
- export/import with schema version.

## 21.7 Cryptography

Recommended:

- libsodium for XChaCha20-Poly1305, random generation, memory zeroisation, and optional secure memory;
- platform secure store for sealing the vault key;
- platform TLS or OpenSSL/BoringSSL according to packaging constraints;
- mTLS or a Noise-based protocol for companion/relay identity.

Do not implement novel cryptography.

## 21.8 IPC encoding

Use Protocol Buffers for control messages because:

- schemas are explicit;
- generated C++ types;
- versioning;
- bounded parsing can be enforced;
- straightforward CLI and test tooling.

Frames do not go through protobuf. They use shared memory plus small notification messages.

---

# 22. Repository structure

```text
remote-workspace-shell/
├── CMakeLists.txt
├── CMakePresets.json
├── LICENSES/
├── README.md
├── SECURITY.md
├── CONTRIBUTING.md
├── docs/
│   ├── product/
│   │   └── remote-workspace-shell-design.md
│   ├── adr/
│   │   ├── 0001-cpp-qt.md
│   │   ├── 0002-process-per-session.md
│   │   ├── 0003-rdp-freerdp.md
│   │   ├── 0004-rfb-in-house.md
│   │   ├── 0005-credential-vault.md
│   │   ├── 0006-stable-canvas.md
│   │   ├── 0007-local-first-networking.md
│   │   └── 0008-virtual-desktop-projection.md
│   ├── protocol/
│   ├── security/
│   └── testing/
├── schemas/
│   └── proto/
│       ├── common.proto
│       ├── core_api.proto
│       ├── worker_control.proto
│       ├── frame_transport.proto
│       ├── clipboard.proto
│       └── companion.proto
├── apps/
│   ├── shell/
│   ├── core/
│   ├── cli/
│   └── companion/
├── workers/
│   ├── rdp/
│   └── vnc/
├── libs/
│   ├── domain/
│   ├── ipc/
│   ├── render/
│   ├── input/
│   ├── layout/
│   ├── vault/
│   ├── storage/
│   ├── network/
│   ├── wol/
│   ├── clipboard/
│   ├── audio/
│   ├── projection/
│   ├── telemetry/
│   └── platform/
│       ├── linux/
│       ├── windows/
│       └── macos/
├── tests/
│   ├── unit/
│   ├── integration/
│   ├── e2e/
│   ├── protocol/
│   ├── fuzz/
│   ├── performance/
│   ├── visual/
│   └── fixtures/
├── packaging/
│   ├── linux/
│   ├── windows/
│   └── macos/
├── scripts/
├── third_party/
│   ├── manifest.lock
│   └── notices/
└── tools/
    ├── synthetic-rfb-server/
    ├── frame-pattern-client/
    ├── input-latency-probe/
    └── topology-fixture-generator/
```

Keep domain logic independent of QML and protocol libraries.

---

# 23. Core interfaces

## 23.1 Protocol adapter

```cpp
enum class SessionMode {
    Session,
    ConsoleMirror,
    CurrentSessionShare,
    Unknown
};

enum class VisibilityTier {
    Focused,
    Visible,
    Thumbnail,
    HiddenPersistent,
    Shielded
};

struct RemoteSessionCapabilities {
    SessionMode mode;
    VideoCapabilities video;
    InputCapabilities input;
    ClipboardCapabilities clipboard;
    AudioCapabilities audio;
    VirtualDesktopCapabilities virtualDesktops;
    SecurityCapabilities security;
    PersistenceCapabilities persistence;
};

class IRemoteSession {
public:
    virtual ~IRemoteSession() = default;

    virtual SessionId id() const noexcept = 0;
    virtual EndpointId endpointId() const noexcept = 0;

    virtual void connect(const ConnectionRequest&) = 0;
    virtual void disconnect(DisconnectReason) = 0;
    virtual void setVisibility(VisibilityTier) = 0;
    virtual void requestResolution(const RemoteDisplayLayout&) = 0;
    virtual void requestFullRefresh() = 0;

    virtual void sendKeyboard(const KeyboardEvent&) = 0;
    virtual void sendPointer(const PointerEvent&) = 0;
    virtual void releaseAllInput() = 0;
    virtual void sendSpecialKey(SpecialKey) = 0;

    virtual void setClipboardPolicy(const ClipboardPolicy&) = 0;
    virtual void offerClipboard(const ClipboardOffer&) = 0;
    virtual void setAudioPolicy(const SessionAudioPolicy&) = 0;

    virtual RemoteSessionCapabilities capabilities() const = 0;
};
```

The UI does not call this interface directly. Core issues commands to worker proxies.

A separate provider interface belongs to the optional companion/platform layer:

```cpp
enum class DesktopProjectionMode {
    Unsupported,
    ActiveOnly,
    Independent,
    DedicatedVirtualOutput
};

struct VirtualDesktopDescriptor {
    VirtualDesktopId id;
    std::string displayName;
    std::string provider;
    int32_t ordinalHint;
    DesktopProjectionMode mode;
    bool active;
    bool changesPhysicalConsole;
    bool stableAcrossReboot;
};

struct ProjectionRequest {
    VirtualDesktopId source;
    PixelSize canonicalSize;
    DesktopProjectionMode requestedMode;
    ProjectionInputPolicy inputPolicy;
};

class IVirtualDesktopProvider {
public:
    virtual ~IVirtualDesktopProvider() = default;
    virtual std::vector<VirtualDesktopDescriptor> enumerate() = 0;
    virtual ProjectionHandle startProjection(const ProjectionRequest&) = 0;
    virtual void stopProjection(ProjectionId) = 0;
    virtual void activateForActiveOnly(VirtualDesktopId) = 0;
    virtual ProjectionCapabilities capabilities() const = 0;
};
```

Provider APIs MUST be hidden behind platform modules and test doubles. Core never calls undocumented OS interfaces directly.

## 23.2 Worker event contract

Required events:

- `WorkerReady`;
- `ConnectionStateChanged`;
- `PeerIdentityObserved`;
- `AuthenticationRequested`;
- `CapabilitiesChanged`;
- `FrameSurfaceCreated`;
- `FrameReady`;
- `CursorChanged`;
- `ClipboardOffer`;
- `AudioFormatChanged`;
- `MetricsUpdated`;
- `RemoteDesktopResized`;
- `RemoteSessionLocked` if known;
- `FatalProtocolError`;
- `WorkerExiting`.

Every event includes:

- protocol schema version;
- session ID;
- monotonically increasing sequence;
- monotonic timestamp;
- bounded payload.

## 23.3 Input event

```protobuf
message KeyboardEvent {
  bytes session_id = 1;
  uint64 sequence = 2;
  uint64 monotonic_time_ns = 3;
  uint32 physical_usage = 4;      // USB HID usage where possible
  uint32 platform_scancode = 5;
  uint32 unicode_scalar = 6;
  bool pressed = 7;
  bool repeat = 8;
  uint32 active_modifiers = 9;
  InputEncodingPreference preference = 10;
}
```

Do not send unlabelled platform key codes.

## 23.4 Commands

All product commands have IDs such as:

```text
workspace.activate
workspace.overview
workspace.edit.toggle
tile.focus.slot
tile.focus.direction
tile.zoom.toggle
tile.move
tile.resize
session.wake
session.connect
session.reconnect
session.disconnect
session.output.toggle
session.special_key.send
audio.follow_focus
audio.pin.toggle
clipboard.paste
clipboard.clear
security.input.release
security.shield
```

The QML UI, keyboard layer, CLI, and future automation API all invoke the same command registry.

---

# 24. IPC and frame transport

## 24.1 Local IPC

Platform transport:

- Linux/macOS: Unix domain sockets;
- Windows: named pipes.

Security:

- per-user endpoint;
- restrictive filesystem/ACL permissions;
- peer process/user verification;
- random per-launch worker token;
- protocol version negotiation;
- message size limits;
- no listening TCP socket for local control.

## 24.2 Worker launch

1. Core creates IPC endpoint and random worker token.
2. Core launches worker with:
   - IPC locator;
   - non-secret session ID;
   - one-time token via inherited handle or protected environment only if unavoidable.
3. Worker connects.
4. Core verifies OS process identity and token.
5. Worker receives non-secret connection settings.
6. Credential is provided over the one-shot secret channel only when requested.

Prefer inherited handles over command-line tokens.

## 24.3 Shared-memory framebuffer MVP

Each surface uses a small ring, normally two or three buffers.

Header:

```cpp
struct FrameBufferHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t pixelFormat;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t bufferCount;
    std::atomic<uint64_t> publishedFrame;
    std::atomic<uint64_t> acknowledgedFrame;
};
```

Per frame metadata:

- frame sequence;
- timestamp;
- dirty rectangles;
- cursor state sequence;
- full-frame flag;
- colour-space metadata if known.

Rules:

- integer overflow checks before allocation;
- maximum dimensions and stride;
- read-only mapping in shell where possible;
- worker never writes a buffer still in use;
- shell may drop frames;
- latest frame wins;
- no unbounded queue.

## 24.4 Damage-region upload

For each frame:

1. validate and coalesce dirty rectangles;
2. cap rectangle count;
3. if damaged area exceeds threshold, upload full texture;
4. otherwise update subregions;
5. schedule render only on displays containing the surface;
6. acknowledge frame after upload or safe drop.

Background sessions should coalesce damage over their lower frame interval.

## 24.5 Native GPU sharing

P1 optimisation.

Linux:

- decoder/worker exports DMA-BUF where compatible;
- shell imports into Vulkan/OpenGL through QRhi-compatible native paths;
- explicit sync primitives.

Windows:

- worker exports D3D shared texture handle;
- shell imports into matching D3D device;
- keyed mutex/fence.

macOS:

- worker publishes IOSurface;
- shell imports to Metal texture;
- synchronises generations.

The implementation must retain the shared-memory fallback for incompatible drivers and testability.

## 24.6 Backpressure

When shell cannot consume frames:

- worker overwrites the oldest safe ring slot;
- dropped frame counters increase;
- protocol adapter may request reduced frame rate or suppress output;
- never buffer seconds of stale remote UI.

Input events have a separate high-priority IPC channel so heavy video cannot delay keyboard or pointer control.

---

# 25. RDP worker design

## 25.1 FreeRDP integration

Use FreeRDP as a library with a custom context.

Required callbacks and integration points include:

- context allocation/free;
- pre-connect;
- post-connect;
- authentication;
- certificate verification;
- changed-certificate verification;
- begin/end paint and invalid regions;
- pointer shape/position;
- resize/desktop resize;
- channel connected/disconnected;
- clipboard;
- audio;
- connection error.

Exact APIs depend on the pinned FreeRDP release and MUST be wrapped in one compatibility module.

## 25.2 RDP settings model

P0 settings:

- hostname/port;
- username/domain;
- NLA required;
- TLS security enabled;
- certificate policy;
- gateway placeholder disabled unless implemented;
- colour depth;
- codec preferences;
- network profile;
- clipboard text;
- audio playback;
- dynamic resolution;
- multimon;
- remote desktop dimensions;
- keyboard layout;
- performance flags;
- keepalive/reconnect;
- output suppression.

Store user intent in the domain model, then translate to pinned FreeRDP settings in the worker. Do not expose every library flag as product UI.

## 25.3 RDP paint path

On paint completion:

1. obtain FreeRDP primary framebuffer/invalid region;
2. validate dimensions;
3. copy or convert damaged pixels into the current shared-memory frame;
4. publish metadata;
5. notify shell;
6. reset invalid region.

Initial implementation may use BGRA8. Colour management/HDR is P2.

## 25.4 Dynamic resolution

Guard with:

- session capability;
- profile resolution policy;
- debounce;
- minimum/maximum size;
- no requests during local tile animation;
- no more than one outstanding change;
- confirmation for monitor-topology changes;
- timeout/recovery if the server does not apply it.

Suggested debounce:

- tile geometry stable for at least 750 ms;
- focused for at least 500 ms;
- requested area differs by at least 15%;
- minimum 5 seconds between automatic remote resizes.

Stable Canvas sends no automatic resize after initial connect.

## 25.5 RDP multi-monitor

Represent remote monitors explicitly:

```cpp
struct RemoteMonitor {
    MonitorId id;
    Rect<int32_t> remoteRect;
    bool primary;
    double requestedScale;
    std::optional<ZoneId> mappedZone;
};
```

Requirements:

- validate FreeRDP/server limits;
- support mixed local orientations only after tests;
- show a preview of remote topology;
- warn that remote windows can move;
- persist per connection profile;
- provide one-command fallback to single stable canvas.

Mixed DPI/orientation and Wayland paths must be part of the test matrix because these areas have historically produced client/server interoperability defects.

## 25.6 RDP output suppression

When hidden:

- use the protocol’s suppress-output mechanism if supported;
- retain connection/channel state;
- continue keepalives;
- on reveal, enable output and request refresh;
- keep cached frame marked suppressed until a new live frame arrives.

## 25.7 RDP clipboard

P0 text only:

- sanitise line endings where necessary;
- cap size;
- attach origin token;
- handle delayed rendering without blocking shell;
- prevent loops.

P1 formats use isolated parsers and policy.

## 25.8 RDP audio

Audio frames flow worker → audio service, not through QML.

The audio service:

- timestamps/buffers;
- resamples;
- applies per-session gain;
- follows focus policy;
- recovers after reconnect;
- reports underruns.

## 25.9 Windows session caveat

The setup wizard MUST state that connecting to a Windows client endpoint using Microsoft RDP can affect the physical console and interactive login. The user should be able to choose VNC console mirror instead where simultaneous local visibility is required.

---

# 26. VNC/RFB worker design

## 26.1 Standards scope

Implement RFB protocol version 3.8 first, while tolerating compatible 3.3/3.7 servers through explicit negotiation.

P0 message support:

Server to client:

- `FramebufferUpdate`;
- `SetColourMapEntries` if needed;
- `Bell`;
- `ServerCutText`.

Client to server:

- `SetPixelFormat`;
- `SetEncodings`;
- `FramebufferUpdateRequest`;
- `KeyEvent`;
- `PointerEvent`;
- `ClientCutText`.

## 26.2 P0 encodings

Implement independently from specifications:

1. Raw;
2. CopyRect;
3. Hextile;
4. ZRLE;
5. Tight, if required for acceptable macOS/server performance and independently specified;
6. Cursor pseudo-encoding;
7. DesktopSize;
8. ExtendedDesktopSize where server support is useful;
9. LastRect;
10. ContinuousUpdates/Fence as P1 if not needed for MVP.

Start with Raw + CopyRect for conformance, then add ZRLE/Hextile before broad testing.

## 26.3 Pixel formats

Support:

- 32-bit true colour;
- 24-bit packed conversion;
- 16-bit 565;
- endian handling;
- server-selected format fallback.

Convert to shell canonical BGRA8 initially.

All calculations use checked arithmetic and configurable maximum framebuffer dimensions.

## 26.4 Security types

The worker has a pluggable security handshake.

Policies:

- `None`: test/loopback only;
- classic VNC password authentication: permitted only over a trusted encrypted tunnel and labelled legacy;
- TLS/VeNCrypt: preferred where server support permits;
- Apple-specific compatibility behaviour: integration-tested, never assumed;
- unknown security types: fail closed.

The VNC password scheme is legacy and must not be treated as transport encryption.

## 26.5 Frame request scheduling

VNC is client-driven.

- Focused: continuous/incremental updates as rapidly as server/network permit.
- Visible: incremental requests at normal cadence, locally frame-capped.
- Thumbnail: coalesced or periodic.
- HiddenPersistent: pause update requests but keep transport alive, or very low-rate keepalive depending server behaviour.
- Reveal: request non-incremental full framebuffer refresh.

## 26.6 Desktop resize

When a server advertises resize support:

- capability is recorded;
- policy remains Stable Canvas unless user chooses otherwise;
- local tile changes do not imply server resize;
- explicit resolution request is debounced;
- failure falls back to local scaling.

On a console-mirroring server, remote physical display changes may resize the framebuffer asynchronously. The tile adapts without mutating its saved local geometry.

## 26.7 Keyboard mapping

RFB `KeyEvent` uses X keysyms. Build a tested mapping layer from:

- USB HID usage / physical key;
- logical Unicode/text;
- target keyboard profile;
- X keysym.

Requirements:

- left/right modifier distinction where possible;
- dead keys;
- function/navigation keys;
- keypad;
- non-US layouts;
- Unicode fallback;
- key-up cleanup on focus change.

Do not conflate Qt key values with RFB keysyms.

## 26.8 Clipboard

`ClientCutText`/`ServerCutText` supplies the P0 text path. Respect encoding conventions of tested servers; normalise into UTF-8 internally.

## 26.9 Audio/file limitations

The worker publishes capabilities as unsupported. The UI does not show dead controls unless a companion adds those capabilities.

## 26.10 Parser hardening

Treat every length and rectangle from the server as hostile.

Mandatory:

- checked additions/multiplications;
- maximum rectangle count;
- maximum compressed block size;
- decompression ratio limits;
- timeouts;
- memory caps;
- fuzzing with malformed messages;
- no recursive parsing;
- no unbounded string allocation;
- worker process sandbox.

---

# 27. Layout engine implementation

## 27.1 Domain representation

```cpp
struct Zone {
    ZoneId id;
    DisplayGroupId parent;
    NormalizedRect rect;
    std::string name;
    int priority;
};

struct TilePlacement {
    TileId id;
    EndpointId endpoint;
    std::optional<ConnectionProfileId> profile;
    ZoneId zone;
    NormalizedRect rectWithinZone;
    FitMode fit;
    int zOrder;
    bool visible;
};

struct WorkspaceDefinition {
    WorkspaceId id;
    std::string name;
    std::optional<TopologyProfileId> preferredTopology;
    std::vector<Zone> zones;
    std::vector<TilePlacement> tiles;
    WorkspacePolicy policy;
};
```

## 27.2 Layout solver responsibilities

- map saved display identities to current displays;
- resolve missing zones;
- preserve aspect and minimum tile size;
- avoid overlap for tiled layouts;
- support intentional overlap for picture-in-picture;
- produce deterministic output;
- preserve the currently focused endpoint where possible;
- retain original layouts by topology;
- expose reasons for remapping.

## 27.3 Constraint priorities

1. Keep primary endpoint visible.
2. Keep protected endpoint labels visible.
3. Do not place a tile outside usable display bounds.
4. Respect minimum dimensions.
5. Preserve zone assignment.
6. Preserve relative ordering.
7. Preserve aspect ratio.
8. Preserve exact size.
9. Keep secondary endpoints visible.
10. Collapse low-priority endpoints to overview if necessary.

## 27.4 Topology events

On monitor hotplug:

1. freeze remote resolution requests;
2. snapshot current ephemeral geometry;
3. debounce OS display changes until topology stabilises;
4. match topology profile;
5. solve local layout;
6. move shell windows;
7. update tile visibility tiers;
8. restore input only if focused tile remains valid;
9. unfreeze remote resolution according to policy.

A USB-C dock may generate several transient topologies; debounce for approximately 1–2 seconds.

---

# 28. Input subsystem implementation

## 28.1 Platform adapters

### Linux/Wayland

- Qt key/pointer events while focused;
- XDG Global Shortcuts portal for selected global actions;
- XDG Input Capture/libei for supported capture flows;
- shell mode under Cage for strongest ownership;
- no reliance on X11-only global hooks in the Wayland product path.

### Windows

- Raw Input for physical keyboard/mouse data;
- registered hotkeys for global commands where possible;
- low-level hooks only where necessary and security-reviewed;
- `SendSAS`/RDP protocol mechanism for secure attention rather than local key synthesis;
- DPAPI for vault sealing.

### macOS

- ordinary Qt events when focused;
- Accessibility/Input Monitoring permission for global or low-level input features;
- event taps where appropriate;
- Keychain for vault sealing;
- clear onboarding for permissions;
- preserve a guaranteed local escape path.

## 28.2 Input event pipeline

```mermaid
flowchart LR
    OS[Platform input adapter]
    Normalize[Normalize HID/scancode/text]
    Leader[Leader state machine]
    Command[Command registry]
    Focus[Input target manager]
    Map[Endpoint key mapping]
    Worker[Protocol worker]

    OS --> Normalize --> Leader
    Leader -- local command --> Command
    Leader -- remote input --> Focus --> Map --> Worker
```

## 28.3 State tracking

Track:

- physical keys down;
- logical modifiers;
- pointer buttons;
- current input target;
- exclusive-capture state;
- Leader prefix state;
- IME composition state;
- per-session keys believed down.

On:

- focus change;
- disconnect;
- controller lock;
- worker crash;
- app deactivation under strict setting;
- escape capture;

send or synthesize required releases, then clear state.

## 28.4 Input latency

Input messages have:

- monotonic timestamp;
- sequence number;
- high-priority IPC queue;
- no dependency on frame acknowledgements.

The shell should update the focus marker locally before network round-trip, but only after the target transition state machine completes.

---

# 29. Storage model

## 29.1 SQLite tables

Suggested schema:

```sql
CREATE TABLE endpoints (
    endpoint_id BLOB PRIMARY KEY,
    display_name TEXT NOT NULL,
    presentation_alias TEXT,
    os_family INTEGER NOT NULL,
    trust_zone_id BLOB,
    direct_slot INTEGER,
    notes TEXT,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
);

CREATE TABLE endpoint_addresses (
    address_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    address TEXT NOT NULL,
    port_hint INTEGER,
    network_scope INTEGER NOT NULL,
    priority INTEGER NOT NULL,
    last_success_at INTEGER
);

CREATE TABLE connection_profiles (
    profile_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    name TEXT NOT NULL,
    protocol INTEGER NOT NULL,
    session_mode INTEGER NOT NULL,
    settings_json TEXT NOT NULL,
    credential_ref BLOB,
    peer_identity_policy_json TEXT NOT NULL,
    lifecycle_policy_json TEXT NOT NULL,
    display_policy_json TEXT NOT NULL
);

CREATE TABLE credential_metadata (
    credential_ref BLOB PRIMARY KEY,
    username TEXT,
    domain TEXT,
    auth_type INTEGER NOT NULL,
    sealed_secret_locator TEXT NOT NULL,
    policy_json TEXT NOT NULL,
    last_validated_at INTEGER
);

CREATE TABLE topology_profiles (
    topology_id BLOB PRIMARY KEY,
    name TEXT NOT NULL,
    fingerprint_json TEXT NOT NULL,
    match_policy_json TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
);

CREATE TABLE workspaces (
    workspace_id BLOB PRIMARY KEY,
    name TEXT NOT NULL,
    direct_slot INTEGER,
    policy_json TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
);

CREATE TABLE workspace_variants (
    variant_id BLOB PRIMARY KEY,
    workspace_id BLOB NOT NULL REFERENCES workspaces(workspace_id) ON DELETE CASCADE,
    topology_id BLOB REFERENCES topology_profiles(topology_id),
    definition_json TEXT NOT NULL,
    revision INTEGER NOT NULL
);

CREATE TABLE wake_profiles (
    wake_profile_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    mac_address BLOB NOT NULL,
    relay_id BLOB,
    settings_json TEXT NOT NULL
);

CREATE TABLE peer_identities (
    identity_id BLOB PRIMARY KEY,
    profile_id BLOB NOT NULL REFERENCES connection_profiles(profile_id) ON DELETE CASCADE,
    identity_type INTEGER NOT NULL,
    fingerprint BLOB NOT NULL,
    first_seen_at INTEGER NOT NULL,
    last_seen_at INTEGER NOT NULL,
    state INTEGER NOT NULL
);

CREATE TABLE desktop_projections (
    projection_id BLOB PRIMARY KEY,
    endpoint_id BLOB NOT NULL REFERENCES endpoints(endpoint_id) ON DELETE CASCADE,
    display_name TEXT NOT NULL,
    provider_type INTEGER NOT NULL,
    provider_source_id BLOB,
    source_selector_json TEXT NOT NULL,
    requested_mode INTEGER NOT NULL,
    negotiated_mode INTEGER,
    transport_profile_id BLOB REFERENCES connection_profiles(profile_id),
    display_policy_json TEXT NOT NULL,
    lifecycle_policy_json TEXT NOT NULL,
    permission_policy_json TEXT NOT NULL,
    last_bound_at INTEGER,
    state INTEGER NOT NULL
);

CREATE TABLE audit_events (
    event_id BLOB PRIMARY KEY,
    timestamp INTEGER NOT NULL,
    event_type INTEGER NOT NULL,
    endpoint_id BLOB,
    session_id BLOB,
    metadata_json TEXT NOT NULL
);
```

Use JSON only for versioned, validated settings objects; do not turn the entire database into untyped JSON.

## 29.2 Secret record

Example encrypted record:

```json
{
  "version": 1,
  "credential_ref": "base64-id",
  "algorithm": "XChaCha20-Poly1305",
  "nonce": "base64",
  "ciphertext": "base64",
  "aad": {
    "controller_id": "uuid",
    "credential_ref": "uuid",
    "auth_type": "rdp-password"
  }
}
```

The database contains the locator, not plaintext.

## 29.3 Migration

Every release:

- embeds ordered migrations;
- backs up before destructive migration;
- uses transaction;
- validates resulting schema;
- records application/schema versions;
- preserves export compatibility for at least one previous major version.

---

# 30. Local API and CLI

## 30.1 CLI commands

```bash
remotewm status
remotewm endpoint list
remotewm endpoint show <alias-or-id>
remotewm endpoint add --protocol rdp --host host.example
remotewm endpoint test <alias>
remotewm endpoint wake <alias>
remotewm endpoint connect <alias>
remotewm endpoint disconnect <alias>
remotewm endpoint focus <alias>
remotewm endpoint desktops <alias>
remotewm projection list
remotewm projection publish <endpoint> <desktop-id> --name <alias>
remotewm projection stop <projection-id>
remotewm projection focus <projection-id>
remotewm workspace list
remotewm workspace activate <name>
remotewm workspace export <name> --output workspace.json
remotewm topology list
remotewm clipboard clear
remotewm audio mute-all
remotewm security shield
remotewm diagnostics collect --output bundle.zip
```

Requirements:

- human-readable default;
- `--json` stable output;
- non-zero exit codes;
- commands return after core accepts asynchronous action unless `--wait` is explicit;
- never accept passwords on command line;
- secret entry uses OS UI, stdin with explicit protected mode, or secure prompt;
- no remote endpoint is controlled merely by listing it.

## 30.2 Local API

Core exposes a versioned local-only API for shell and CLI.

Categories:

- query endpoints/workspaces/topology/projections;
- enumerate endpoint virtual desktops and projection capabilities;
- subscribe to state changes;
- invoke command;
- edit domain objects;
- start secure credential prompt;
- retrieve diagnostic counters;
- export/import.

P1 may expose an automation socket with per-client permissions and disabled-by-default access.

---

# 31. Optional companion architecture

## 31.1 Design rule

The companion enhances capability but never replaces RDP/VNC as the principal display/control path.

## 31.2 Identity

Enrollment:

1. controller creates enrolment request;
2. endpoint companion displays code/QR or accepts local command;
3. devices perform mutually authenticated key exchange;
4. controller stores companion public key;
5. endpoint stores controller permission scope;
6. subsequent communication uses mTLS/Noise and short-lived sessions.

## 31.3 Permission scopes

Independent scopes:

- health read;
- wake relay;
- notification read;
- audio capture;
- file receive/send;
- power actions;
- process/job integration;
- session state;
- virtual desktop enumerate;
- virtual desktop project/control;
- virtual output create/remove.

Default companion install grants only identity/health to the enrolling user. Virtual-desktop enumeration and projection require separate, explicit grants; creation/removal of virtual outputs is a stronger grant than observation or control.

## 31.4 Relay mode

A companion may act as a relay for other endpoints on selected interfaces. Wake requests are allow-listed and rate-limited.

## 31.5 Cross-platform service constraints

- Windows: per-user agent plus optional service for wake relay/power operations.
- Linux: user service for notifications/audio; optional system service for relay.
- macOS: login item/background service subject to platform permissions.

Virtual Desktop Projection adapters are platform-specific:

- Linux: prefer user-session service plus compositor portal/API; a system service is not permitted to bypass the logged-in compositor’s consent boundary.
- Windows: use supported public APIs and ordinary screen/input permissions; any signed virtual-display driver is a separate optional component and requires its own ADR, installer, threat model, and rollback path.
- macOS: use ScreenCaptureKit and Accessibility/Remote Desktop permissions where applicable; private Spaces or virtual-display APIs are prohibited in shipping code.

Do not require administrator privileges for basic health identity.

---

# 32. Security architecture

## 32.1 Assets

Protect:

- endpoint credentials;
- controller vault key;
- endpoint identity pins;
- remote pixels;
- keyboard and clipboard data;
- companion keys;
- workspace metadata;
- audit trail;
- software update channel.

## 32.2 Threat model

| Threat | Example | Required mitigation |
|---|---|---|
| Endpoint impersonation | DNS spoof or changed RDP certificate | Pin identity; block on change |
| Credential theft from worker | Parser exploit reads all passwords | Per-session worker; one-shot least-privilege secret |
| Protocol memory corruption | Malformed RFB rectangle | Worker sandbox, bounds checks, fuzzing |
| Public service exposure | VNC port forwarded to internet | VPN-first guidance; insecure mode warnings |
| Wrong-target input | Command typed into production | deterministic focus, target marker, modifier release |
| Clipboard exfiltration | Work secret pasted into personal host | trust-zone policy and explicit crossing |
| Stale-frame deception | Offline console appears live | freshness state and strong stale overlay |
| Relay abuse | Attacker wakes arbitrary LAN systems | mTLS, allow-list, nonce, rate limit |
| Controller theft | Laptop contains endpoint passwords | OS-sealed vault, optional passphrase, disk encryption guidance |
| Compromised controller | Malware drives all endpoints | outside complete prevention; minimise privilege and audit |
| Malicious update | Supply-chain compromise | signed updates, reproducible/dependency controls |
| Diagnostic leakage | Logs include hostnames/passwords | structured redaction, no secrets |
| Dual controller contention | Laptop and desktop both send input | soft lease/handoff, warning |
| Lock-screen leakage | remote pixels remain visible while local locked | immediate Shielded state |
| Hidden-workspace exposure | projection accidentally captures a private or newly active endpoint desktop | explicit source grant, stable identity, no fallback, source label, shield on ambiguity |
| Projection control crossover | input intended for projected workspace reaches physical console or another desktop | provider-reported isolation, one input owner, active-only warning, conformance tests |

## 32.3 Network policy

Default guidance:

- use LAN or a user-managed WireGuard-class overlay;
- do not expose RDP or VNC directly to the public internet;
- require NLA/TLS for RDP;
- require encrypted transport for VNC;
- support RDP Gateway later;
- separate connection transport trust from endpoint certificate trust.

The product does not need to bundle a VPN in P0.

## 32.4 Worker sandboxing

### Linux

P1:

- separate UID or user namespace where feasible;
- seccomp allow-list;
- no arbitrary filesystem access;
- no access to vault/database;
- restricted network destination;
- read-only executable/resources;
- memory and CPU limits.

### Windows

P1:

- Job Object;
- restricted token/AppContainer where compatible;
- deny child process creation;
- named-pipe ACL;
- network isolation where possible;
- process mitigation policies.

### macOS

P1:

- app sandbox-compatible worker or hardened runtime;
- restricted file access;
- XPC or secured Unix socket;
- code signing and library validation.

Sandboxing must be tested with codec and GPU requirements.

## 32.5 Secure coding rules

- all network input untrusted;
- checked integer arithmetic;
- maximum framebuffer dimensions;
- maximum clipboard size;
- maximum protocol message size;
- no format-string logging of remote text;
- no unsafe deserialisation;
- dependency lock file and SBOM;
- vulnerability scanning;
- secret memory zeroisation;
- crash dumps disabled or scrubbed for secret-bearing processes;
- certificate errors never auto-accepted after first trust;
- no default “ignore certificate” switch.

## 32.6 Audit events

Record metadata, not content:

- controller lock/unlock integration event;
- endpoint wake;
- connect/disconnect/reconnect;
- authentication failure;
- identity first seen/changed/accepted;
- focus entering protected endpoint;
- clipboard crossing trust zones;
- file transfer;
- power command;
- projection permission grant/revoke;
- projection start/stop/rebind/failure;
- active-only endpoint desktop activation;
- policy change.

Never record keystrokes, screen contents, passwords, or clipboard payloads.

---

# 33. Performance and resource design

## 33.1 Performance priorities

1. Local command and focus response.
2. Active endpoint input latency.
3. Active endpoint visual latency.
4. UI frame consistency.
5. Visible background usefulness.
6. Hidden session persistence.
7. Connection density.

A background thumbnail must never make active typing feel worse.

## 33.2 Target workloads

P0 qualification targets:

### Workload A — common developer desk

- one active 4K or 3440×1440 RDP session at up to 60 fps;
- two visible 1080p/1440p sessions at 10–20 fps;
- three hidden persistent sessions;
- two or three local displays.

### Workload B — QA grid

- six visible 1920×1080 sessions;
- one focused at 30–60 fps;
- five capped at 10–15 fps;
- keyboard focus changes every few seconds.

### Workload C — ultrawide workstation

- 5120×1440 local display;
- two remote tiles with Stable Canvas;
- one portrait side display;
- dock/undock while sessions remain connected.

### Workload D — degraded network

- 50–100 ms RTT;
- 1% packet loss;
- one endpoint disconnect/reconnect;
- local UI remains smooth.

## 33.3 Product targets

These are engineering targets, not guarantees about endpoint/server behaviour.

| Metric | Target |
|---|---:|
| Local keyboard command dispatch p95 | < 10 ms |
| Input-target transition p95 | < 20 ms |
| Overview open with cached frames | < 100 ms |
| Temporary maximise animation start | < 50 ms |
| Shell frame rate during normal local animation | 60 fps on supported hardware |
| Active LAN input-to-present contribution | minimise; target < 50 ms excluding endpoint app latency |
| Worker crash containment | no shell/core crash |
| Hidden session reveal from cached frame | immediate; live freshness follows |
| Connected-session capacity P0 | 8 qualified; architecture supports 16 |
| Stored endpoints/workspaces | at least 1,000 / 100 |
| Core idle CPU with no sessions | < 1% typical desktop |
| Hidden suppressed session CPU | near-zero decoder use |
| Memory growth over 8-hour run | no unbounded growth |

## 33.4 Frame-rate scheduling

Suggested defaults:

- Focused: protocol maximum, local cap 60;
- Visible large: cap 20 unless motion demands;
- Visible small: cap 10;
- Thumbnail: cap 2;
- Hidden: suppress;
- Shielded: suppress.

Damage-driven protocols can render fewer frames when nothing changes.

## 33.5 Framebuffer memory

A 4K BGRA framebuffer is roughly 32 MiB. Triple buffering many sessions is expensive.

Optimisations:

- two buffers where safe;
- allocate only negotiated size;
- hidden sessions retain one compressed/cached screenshot rather than live rings where possible;
- texture pooling;
- lower-resolution thumbnails;
- output suppression;
- native GPU sharing to avoid extra copies.

Expose a session budget setting for constrained laptops.

## 33.6 Quality adaptation

Adapt in this order under load:

1. reduce background frame caps;
2. suppress hidden outputs;
3. reduce background codec quality/remote resolution only if policy permits;
4. reduce active chroma/quality;
5. never sacrifice input queue responsiveness;
6. never silently alter Stable Canvas resolution.

---

# 34. Observability and diagnostics

## 34.1 Local metrics

Per session:

- connection state duration;
- RTT if available;
- decoded frames/sec;
- presented frames/sec;
- dropped frames;
- dirty pixel ratio;
- decode time;
- upload time;
- end-to-end frame age estimate;
- input queue depth;
- audio buffer/underruns;
- reconnect count;
- bytes in/out;
- worker CPU/memory;
- current visibility tier.

Controller:

- UI frame time;
- render-thread stalls;
- topology events;
- command latency;
- vault state;
- database health;
- worker restarts.

## 34.2 Logs

Structured logs with:

- timestamp;
- process;
- session ID;
- endpoint UUID, optionally hashed in export;
- event code;
- severity;
- redacted metadata.

Never log:

- password;
- authentication tokens;
- clipboard content;
- raw keystrokes;
- frame pixels;
- full command lines containing secrets;
- unredacted crash memory.

## 34.3 Diagnostics bundle

User-triggered bundle contains:

- versions and build IDs;
- sanitised settings;
- topology description;
- capability snapshots;
- recent structured logs;
- worker crash metadata;
- performance counters;
- dependency/SBOM summary.

The user sees a redaction preview before export.

## 34.4 Telemetry

Default: no vendor telemetry required.

Optional opt-in metrics may include aggregate:

- endpoint count;
- protocol mix;
- workspace count;
- crash signatures;
- performance percentiles;
- feature usage.

Never transmit endpoint addresses, names, credentials, clipboard, screen content, or remote usernames.

---

# 35. Packaging and operating modes

## 35.1 Linux

Primary initial target: current Ubuntu/Kubuntu-class distribution on Wayland.

Packages:

- native `.deb` for primary target;
- RPM/AppImage later;
- avoid making Flatpak the only package because global input and shell integration are constrained;
- user systemd service for `remotewm-core`;
- autostart shell;
- optional Cage session entry for appliance mode.

Shell-mode login session:

```text
display manager
→ user authenticates
→ Cage starts
→ remotewm-shell is sole maximised application
→ remotewm-core user service starts/unlocks
```

The controller remains a normal Linux system underneath.

## 35.2 Windows

- signed installer/MSIX or signed bootstrapper;
- per-user core by default;
- optional service only for privileged companion/relay functions;
- Raw Input;
- DPAPI;
- auto-start at user login;
- update packages signed and rollback-capable.

## 35.3 macOS

- signed and notarised application;
- hardened runtime;
- Keychain;
- explicit Accessibility/Input Monitoring onboarding;
- launch at login;
- DMG or PKG according to update strategy;
- no claim that generic VNC can use Apple’s proprietary High Performance mode.

## 35.4 Updates

- signed manifest;
- HTTPS plus signature verification;
- phased rollout;
- rollback;
- protocol worker can be versioned with the app but never downloaded unsigned;
- security update channel;
- SBOM and third-party notices.

---

# 36. Accessibility and ergonomics

P0 local UI requirements:

- complete keyboard operation;
- screen-reader labels for local controls/status;
- scalable text;
- high-contrast mode;
- focus indicators not dependent on colour;
- reduced motion;
- configurable animation duration;
- no rapid flashing;
- commands discoverable in palette;
- optional large endpoint target overlay;
- support left-handed pointer settings through OS.

Remote screen content itself is not made accessible by the controller unless the remote OS provides its own accessibility through the stream. Do not claim semantic access to remote applications.


# 37. Normative requirements

## 37.1 Product and domain requirements

| ID | Priority | Requirement |
|---|---:|---|
| PROD-001 | P0 | The product MUST model endpoints independently from connection profiles and live sessions. |
| PROD-002 | P0 | The product MUST model workspaces as named spatial arrangements. |
| PROD-003 | P0 | The product MUST support at least 1,000 saved endpoints and 100 workspaces without UI degradation. |
| PROD-004 | P0 | The product MUST expose the session mode: Session, CurrentSessionShare, ConsoleMirror, or Unknown. |
| PROD-005 | P0 | Core use MUST require no vendor cloud account. |
| PROD-006 | P0 | RDP and VNC MUST be implemented through adapter boundaries and capability objects. |
| PROD-007 | P0 | Unsupported capabilities MUST be disabled and explained, not silently simulated. |
| PROD-008 | P0 | Disconnect MUST NOT imply remote logout, lock, sleep, restart, or shutdown. |
| PROD-009 | P1 | Endpoint companion features MUST remain optional and capability-scoped. |
| PROD-010 | P2 | Profile sync MUST be end-to-end encrypted between enrolled controllers. |

## 37.2 Workspace and display requirements

| ID | Priority | Requirement |
|---|---:|---|
| DISP-001 | P0 | The shell MUST support one top-level workspace window per local display. |
| DISP-002 | P0 | The shell MUST support mixed resolution, orientation, and scaling factors. |
| DISP-003 | P0 | A topology profile MUST be selected from physical display identity and arrangement. |
| DISP-004 | P0 | The user MUST be able to define logical zones within an ultrawide. |
| DISP-005 | P0 | Workspaces MUST have independent variants for desk and laptop topologies. |
| DISP-006 | P0 | Dock/undock MUST not destroy the saved desk layout. |
| DISP-007 | P0 | Temporary maximise/peek MUST not mutate saved geometry. |
| DISP-008 | P0 | Tile fit MUST default to aspect-preserving Contain. |
| DISP-009 | P0 | Pointer mapping MUST account for letterbox/crop transforms. |
| DISP-010 | P0 | Stable Canvas MUST be the default remote-resolution policy. |
| DISP-011 | P0 | Local tile animation MUST NOT trigger continuous remote resolution changes. |
| DISP-012 | P0 | A disconnected/cached frame MUST be visibly stale. |
| DISP-013 | P0 | The active input target MUST be indicated by label/shape as well as colour. |
| DISP-014 | P1 | Explicit RDP multi-monitor layouts MUST map remote monitors to local zones. |
| DISP-015 | P1 | The renderer SHOULD support zero-copy/native GPU surfaces with fallback. |
| DISP-016 | P2 | HDR and colour-managed remote surfaces MAY be supported. |

## 37.3 Input requirements

| ID | Priority | Requirement |
|---|---:|---|
| INP-001 | P0 | Every core action MUST be keyboard executable. |
| INP-002 | P0 | A configurable Leader mechanism MUST reserve local commands. |
| INP-003 | P0 | `<Leader> Esc` or equivalent MUST always release remote capture. |
| INP-004 | P0 | The product MUST track depressed keys and release them on target change. |
| INP-005 | P0 | Input events queued before a focus change MUST NOT be delivered to the new endpoint. |
| INP-006 | P0 | Only one session may own keyboard input at a time. |
| INP-007 | P0 | Directional focus MUST be spatial and deterministic. |
| INP-008 | P0 | Endpoint direct slots 1–9 MUST be supported. |
| INP-009 | P0 | Workspace direct slots 1–9 MUST be supported. |
| INP-010 | P0 | The input layer MUST distinguish physical key events from committed text. |
| INP-011 | P0 | Modifier mappings MUST be configurable by target OS/profile. |
| INP-012 | P0 | Click-to-focus MUST be the default pointer policy. |
| INP-013 | P0 | Hover focus, if enabled, MUST use dwell and refuse changes during drag. |
| INP-014 | P0 | Remote pointer capture MUST have a persistent indicator and escape path. |
| INP-015 | P0 | Platform-reserved shortcuts that cannot be captured MUST be disclosed. |
| INP-016 | P1 | Relative/raw pointer mode SHOULD be supported for capable RDP sessions. |
| INP-017 | P2 | Native pen/multitouch MAY be supported where protocols permit. |

## 37.4 Session requirements

| ID | Priority | Requirement |
|---|---:|---|
| SES-001 | P0 | Sessions MUST exist independently of tile visibility. |
| SES-002 | P0 | Hidden persistent sessions MUST disable input. |
| SES-003 | P0 | Hidden sessions SHOULD suppress remote output where supported. |
| SES-004 | P0 | Reconnect MUST use bounded exponential backoff with jitter. |
| SES-005 | P0 | Authentication failure MUST stop automatic retries and enter AuthRequired. |
| SES-006 | P0 | Peer identity change MUST stop automatic credential replay. |
| SES-007 | P0 | The default policy MUST maintain selected sessions while the controller user remains logged in. |
| SES-008 | P0 | Controller lock MUST enter Shielded state before any further remote input. |
| SES-009 | P0 | Shielded state MUST hide remote pixels and mute audio. |
| SES-010 | P0 | Sensitive profiles MUST support disconnect-on-lock. |
| SES-011 | P0 | Resume from controller sleep MUST reconnect without changing workspace geometry. |
| SES-012 | P0 | Worker failure MUST affect only its session. |
| SES-013 | P0 | A session MUST expose a current capability snapshot. |
| SES-014 | P1 | Cross-controller handoff SHOULD use a controller lease. |

## 37.5 Authentication and security requirements

| ID | Priority | Requirement |
|---|---:|---|
| AUTH-001 | P0 | Endpoint credentials MUST be entered once and stored only through the credential broker. |
| AUTH-002 | P0 | The vault key MUST be sealed to the controller user through the native secure store. |
| AUTH-003 | P0 | Plaintext credentials MUST NOT be stored in SQLite. |
| AUTH-004 | P0 | Credentials MUST NOT appear in logs, telemetry, command lines, or environment variables. |
| AUTH-005 | P0 | Workers MUST receive only the credential required for their session. |
| AUTH-006 | P0 | Secret delivery MUST use authenticated one-shot local IPC. |
| AUTH-007 | P0 | Secret buffers MUST be zeroised after use. |
| AUTH-008 | P0 | RDP MUST prefer/require NLA and TLS according to profile policy. |
| AUTH-009 | P0 | Legacy VNC authentication MUST require an encrypted tunnel or explicit unsafe development mode. |
| AUTH-010 | P0 | Endpoint peer identity MUST be pinned or explicitly accepted. |
| AUTH-011 | P0 | Changed peer identity MUST block connection until user action. |
| AUTH-012 | P0 | Core operation MUST NOT expose RDP/VNC publicly by default. |
| AUTH-013 | P0 | Diagnostics MUST redact addresses/usernames according to export policy and always omit secrets. |
| AUTH-014 | P1 | Protocol workers SHOULD be OS-sandboxed. |
| AUTH-015 | P1 | Sensitive credential groups SHOULD support user-presence re-authorisation. |
| AUTH-016 | P2 | Synced secrets MUST use per-controller end-to-end encrypted envelopes. |

## 37.6 RDP requirements

| ID | Priority | Requirement |
|---|---:|---|
| RDP-001 | P0 | FreeRDP MUST be linked as a library in a dedicated worker process. |
| RDP-002 | P0 | The FreeRDP version MUST be pinned and recorded in diagnostics/SBOM. |
| RDP-003 | P0 | RDP certificate verification callbacks MUST be implemented. |
| RDP-004 | P0 | Frame updates MUST use damage regions where available. |
| RDP-005 | P0 | Text clipboard redirection MUST be supported. |
| RDP-006 | P0 | Audio playback redirection SHOULD be supported in MVP. |
| RDP-007 | P0 | Dynamic resolution MUST obey the selected resolution policy and debounce. |
| RDP-008 | P0 | Output suppression MUST be used for hidden sessions where negotiated. |
| RDP-009 | P0 | The product MUST explain Windows host-edition and local-console caveats during setup. |
| RDP-010 | P1 | Remote multi-monitor layouts MUST be integration-tested on mixed orientation/DPI. |
| RDP-011 | P1 | RDP Gateway MAY be added after certificate and credential separation tests. |
| RDP-012 | P2 | Smart card/Kerberos/advanced delegation MUST be added only after verified end-to-end support. |

## 37.7 VNC requirements

| ID | Priority | Requirement |
|---|---:|---|
| VNC-001 | P0 | The shipping VNC client MUST have a licensing path compatible with the product. |
| VNC-002 | P0 | RFB parsing MUST occur in a dedicated worker process. |
| VNC-003 | P0 | RFB 3.8 negotiation MUST be supported. |
| VNC-004 | P0 | Raw, CopyRect, and at least one compressed practical encoding MUST be supported. |
| VNC-005 | P0 | DesktopSize changes MUST be handled. |
| VNC-006 | P0 | Text clipboard MUST be supported. |
| VNC-007 | P0 | Keyboard mapping MUST convert physical/text input to tested X keysyms. |
| VNC-008 | P0 | All lengths, rectangles, and decompression sizes MUST be bounded and checked. |
| VNC-009 | P0 | The UI MUST state that generic VNC lacks standard audio/file transfer. |
| VNC-010 | P0 | Legacy unencrypted VNC MUST be blocked or restricted to trusted tunnel policy. |
| VNC-011 | P1 | VeNCrypt/TLS SHOULD be supported where interoperable. |
| VNC-012 | P1 | Parser and decoder fuzz targets MUST run continuously. |

## 37.8 Clipboard and audio requirements

| ID | Priority | Requirement |
|---|---:|---|
| CLIP-001 | P0 | Text clipboard entries MUST include endpoint origin and timestamp. |
| CLIP-002 | P0 | Clipboard data MUST NOT be broadcast automatically to all endpoints. |
| CLIP-003 | P0 | Cross-trust-zone paste MUST obey explicit policy. |
| CLIP-004 | P0 | Clipboard loops MUST be detected by token/hash. |
| CLIP-005 | P0 | Clipboard sizes MUST be bounded. |
| CLIP-006 | P0 | Clipboard content MUST not be written to diagnostics. |
| CLIP-007 | P1 | Rich formats MUST be parsed in isolated, hardened components. |
| CLIP-008 | P1 | File transfer MUST expose provenance and confirmation. |
| AUD-001 | P0 | Default remote audio policy MUST follow focus. |
| AUD-002 | P0 | Background audio MUST be muted unless pinned. |
| AUD-003 | P0 | Controller lock MUST mute all remote audio. |
| AUD-004 | P0 | VNC audio MUST be reported unsupported without companion. |
| AUD-005 | P1 | Microphone redirection MUST be off by default and visibly indicated. |

## 37.9 Wake/network requirements

| ID | Priority | Requirement |
|---|---:|---|
| WOL-001 | P0 | Wake profiles MUST store MAC, interface/broadcast policy, and optional relay. |
| WOL-002 | P0 | A successful packet send MUST NOT be reported as a successful wake. |
| WOL-003 | P0 | Wake completion MUST be determined by bounded reachability probes. |
| WOL-004 | P0 | Remote routed-LAN wake MUST use an authenticated relay or explicit user network mechanism. |
| WOL-005 | P0 | Relay requests MUST include replay protection and rate limiting. |
| WOL-006 | P0 | The UI MUST explain hardware/firmware prerequisites. |
| NET-001 | P0 | Connection addresses MUST support ordered LAN/VPN/DNS candidates. |
| NET-002 | P0 | ICMP MUST NOT be the sole reachability test. |
| NET-003 | P0 | The product MUST recommend private LAN/VPN operation rather than port forwarding. |
| NET-004 | P1 | Discovery MUST be opt-in, trusted-network-only, and rate-limited. |

## 37.10 Performance and reliability requirements

| ID | Priority | Requirement |
|---|---:|---|
| PERF-001 | P0 | Network or decoder stalls MUST NOT block the shell UI thread. |
| PERF-002 | P0 | Input IPC MUST be separate from frame data and high priority. |
| PERF-003 | P0 | The shell MUST be able to drop obsolete frames. |
| PERF-004 | P0 | No frame queue may grow without a fixed bound. |
| PERF-005 | P0 | Background sessions MUST be throttled before the active session. |
| PERF-006 | P0 | The qualified P0 system MUST sustain the defined common developer workload. |
| PERF-007 | P0 | Eight-hour soak tests MUST show no unbounded memory growth. |
| PERF-008 | P0 | Worker crashes MUST be detected and recoverable. |
| PERF-009 | P1 | Native GPU sharing SHOULD reduce copies without removing fallback. |
| REL-001 | P0 | State-changing database operations MUST be transactional. |
| REL-002 | P0 | Schema migration MUST be rollback-safe or backed up. |
| REL-003 | P0 | Unexpected app termination MUST not corrupt workspace definitions. |
| REL-004 | P0 | Core restart MUST reconstruct sessions and shell state safely. |

## 37.11 Virtual desktop projection requirements

| ID | Priority | Requirement |
|---|---:|---|
| VDESK-001 | P1 | Where an endpoint exposes a supported provider, the product MUST allow the user to publish a named OS virtual desktop/workspace as a RemoteWM screen surface. |
| VDESK-002 | P1 | Every descriptor MUST report `Unsupported`, `ActiveOnly`, `Independent`, or `DedicatedVirtualOutput`; the UI MUST explain the negotiated mode. |
| VDESK-003 | P1 | A projected desktop MUST participate in normal tile placement, overview, focus, fit, Stable Canvas, visibility, lock, clipboard, audio, and reconnect policies. |
| VDESK-004 | P1 | The source MUST be bound by a stable provider identity where available and MUST NOT be rebound solely by ordinal. |
| VDESK-005 | P1 | If source identity is missing or ambiguous, the projection MUST enter `Unbound` and MUST NOT fall back to the active desktop. |
| VDESK-006 | P1 | Active-only projection MUST require explicit activation, disclose physical-console impact, and MUST NOT claim simultaneous independent projection. |
| VDESK-007 | P1 | Independent projection MUST prove that input and rendered output remain scoped to the projected source while the physical console stays on another desktop. |
| VDESK-008 | P1 | Starting or stopping a projection MUST NOT implicitly create/delete endpoint desktops, close applications, log out the user, or change endpoint power state. |
| VDESK-009 | P1 | Virtual-desktop enumeration, projection/control, and virtual-output creation MUST be independent companion permission scopes. |
| VDESK-010 | P1 | Projection transport MUST reuse the normal RDP/RFB worker architecture or an authenticated companion-tunnelled RFB endpoint; it MUST NOT create an unauthenticated LAN VNC service. |
| VDESK-011 | P1 | Controller and endpoint lock events MUST shield projection pixels, disable input, and revoke or suspend capture according to policy. |
| VDESK-012 | P1 | Shipping platform adapters MUST use supported public APIs; undocumented Windows shell interfaces and private macOS Spaces/virtual-display APIs are prohibited without an approved exceptional ADR and compatibility/security programme. |
| VDESK-013 | P1 | Provider capability and source identity MUST be revalidated after endpoint reboot, compositor restart, desktop reorder, permission change, and product update. |
| VDESK-014 | P2 | Where a provider supports it, multiple inactive virtual desktops from one endpoint SHOULD be projectable and controllable simultaneously as distinct surfaces. |

---

# 38. UX acceptance criteria

## 38.1 Morning restore

Given:

- controller is logged out;
- Windows, Linux, and Mac endpoints are asleep or disconnected;
- a desk workspace is configured;
- credentials and Wake-on-LAN are configured;

When:

- the user logs into the controller;

Then:

- the vault unlocks through the controller user context;
- the correct display topology profile is selected;
- the workspace appears immediately with placeholders/cached frames;
- required endpoints enter Waking/Connecting;
- no plaintext credential prompt appears for valid stored credentials;
- input focus remains `None` until a session is ready;
- each endpoint returns to its configured tile;
- identity changes stop automatic connect.

## 38.2 Focus safety

Given two live endpoints, including a protected endpoint:

When the user holds Ctrl on endpoint A and switches to endpoint B:

- endpoint A receives Ctrl-up;
- endpoint B does not receive an inherited Ctrl-down;
- no queued A keystroke is delivered to B;
- the B target indicator appears;
- a test application on each endpoint reports no stuck modifiers.

## 38.3 Stable Canvas

Given an IDE arranged on an RDP endpoint:

When the user:

- resizes the local tile;
- temporarily maximises it;
- opens overview;
- switches workspace;
- restores the tile;

Then the remote desktop resolution and window positions remain unchanged under Stable Canvas.

## 38.4 Dock/undock

Given a workspace saved for a 49-inch ultrawide and two side displays:

When the user undocks to a laptop:

- the primary endpoint remains accessible;
- secondary endpoints move to configured compact/overview placement;
- no remote sessions disconnect solely due to topology change;
- the desk layout data remains unchanged.

When the desk topology returns:

- the original layout restores;
- tile positions match within a small logical-coordinate tolerance.

## 38.5 Hidden persistence

Given a connected endpoint in another workspace:

When it becomes hidden:

- it cannot receive input;
- audio mutes unless pinned by explicit policy;
- output is suppressed or throttled;
- session remains authenticated;
- switching back shows the cached frame immediately and requests live refresh;
- no endpoint login prompt occurs unless required by endpoint policy.

## 38.6 Lock shielding

Given multiple visible live endpoints:

When the controller OS locks:

- remote pixels disappear before or atomically with lock transition handling;
- input queues are cleared;
- keys/buttons are released;
- all remote audio is muted;
- clipboard broker follows lock-clear policy;
- sensitive sessions disconnect if configured;
- ordinary persistent sessions may remain connected but output is suppressed.

## 38.7 VNC capability honesty

Given a generic macOS VNC endpoint:

- the profile is labelled Console Mirror;
- audio controls state unsupported;
- no file-transfer action is presented as native VNC;
- transport encryption warning appears unless tunnel/TLS is verified;
- remote physical-console implications are explained.

## 38.8 Virtual desktop projection

### Independent mode

Given a qualified endpoint with two virtual desktops/workspaces named `Code` and `Build`, and a provider reporting `Independent`:

When the user publishes `Build` as a screen:

- a tile labelled `<endpoint> / Build` appears;
- the endpoint physical console remains on `Code`;
- a fresh frame from `Build` is displayed;
- keyboard/pointer input sent to the projection affects only `Build`;
- the projection can be maximised, moved, hidden, restored, and assigned to a saved workspace without changing endpoint desktop activation;
- controller lock shields it;
- stopping the projection leaves `Build` and its applications intact.

When the endpoint reorders desktops:

- the binding follows the stable source identity;
- if identity cannot be proven, the tile becomes `Unbound` and no other desktop is shown.

### Active-only mode

Given a provider reporting `ActiveOnly`:

- publishing explains that the endpoint console will switch;
- no switch occurs until explicit confirmation;
- the tile carries a persistent active-only/local-console-impact indicator;
- requesting a second active-only source from the same graphical session either switches the existing projection or is rejected; it never displays two cached desktops as though both were live;
- reconnect does not silently activate the desktop.

---

# 39. Test strategy

## 39.1 Test layers

### Unit tests

- domain validation;
- topology matching;
- layout solver;
- directional focus;
- Leader state machine;
- input modifier cleanup;
- coordinate transforms;
- clipboard provenance/loop prevention;
- reconnect backoff;
- Wake-on-LAN packet construction;
- capability gating;
- vault record encoding;
- database migrations.

### Component tests

- shell renders synthetic shared-memory surfaces;
- core launches and authenticates mock worker;
- worker crash/restart;
- RDP adapter against controlled RDP endpoints;
- RFB parser against synthetic server;
- secure-store adapters with test keyrings;
- relay request verification.

### Integration tests

- shell + core + worker;
- multiple live sessions;
- monitor hotplug;
- controller lock event;
- audio focus policy;
- clipboard across trust zones;
- WOL relay on a test VLAN;
- endpoint reboot/reconnect.

### End-to-end tests

- real Windows, KDE, GNOME/xrdp, macOS endpoints;
- desk and laptop display topologies;
- keyboard layouts;
- protocol/session-mode matrix.

### Performance tests

- frame throughput;
- input latency;
- render frame time;
- memory;
- output suppression;
- 8-hour soak;
- reconnect storm;
- six-session QA grid.

### Security tests

- parser fuzzing;
- malformed IPC;
- certificate changes;
- worker token theft attempt;
- secret logging scan;
- sandbox escape review;
- clipboard oversized payload;
- relay replay/rate limits;
- update signature failure.

## 39.2 Controller platform matrix

At minimum:

| Controller | Window system | Required stage |
|---|---|---|
| Ubuntu/Kubuntu current LTS-class | Wayland/Plasma | Primary P0 |
| Ubuntu current LTS-class | GNOME Wayland | P0 qualification |
| Windows current supported desktop | DWM | Cross-platform P0/P1 |
| macOS current supported release | Quartz/Metal | Cross-platform P0/P1 |
| Linux X11 | Compatibility | P1, not architecture baseline |

## 39.3 Endpoint matrix

### Windows

- Windows 11 Pro RDP;
- Windows Server RDP;
- Windows Home or Pro with a common VNC server;
- locked/unlocked;
- physical console in use;
- dynamic resolution;
- single/multiple remote monitors;
- reboot/reconnect;
- NLA and certificate change;
- virtual desktop provider reports supported public capability honestly;
- active-only projection warning and source revalidation;
- no dependency on undocumented Explorer virtual-desktop interfaces.

### Linux

- KDE integrated current-session RDP;
- GNOME Desktop Sharing;
- GNOME Remote Login;
- xrdp separate session;
- TigerVNC or equivalent console/virtual session;
- Wayland and Xorg;
- locked/unlocked;
- resize;
- clipboard;
- wake;
- KDE/Plasma and GNOME projection capability probes;
- compositor-created virtual monitor/output where supported;
- independent projection input isolation;
- PipeWire/portal stream reconnect and permission revocation.

### macOS

- Screen Sharing/Remote Management generic VNC;
- logged-in console;
- login/lock screen;
- display connected and headless cases;
- wake for network access where supported;
- standard VNC security warning path;
- multiple displays as exposed by server;
- ScreenCaptureKit source inventory and permission path;
- Space projection reported unsupported or active-only unless a supported independent provider is proven;
- no private Space or virtual-display APIs in shipping test build.

## 39.4 Display matrix

- 1920×1080;
- 2560×1440;
- 3440×1440;
- 5120×1440;
- 3840×2160 at 100%, 150%, 200%;
- dual 4K;
- companion-managed 1920×1080 and 2560×1440 virtual outputs;
- 4K + 1080 portrait;
- ultrawide + two portrait;
- laptop hotplug;
- displays reordered;
- mixed refresh rates;
- display temporarily disappearing during dock negotiation.

## 39.5 Keyboard matrix

- US/AU/UK;
- German;
- French;
- Japanese IME;
- dead keys;
- AltGr;
- Mac keyboard controlling Windows/Linux;
- PC keyboard controlling macOS;
- remote application capturing relative input;
- held modifiers during focus switch;
- local compositor reserved shortcuts.

## 39.6 Network matrix

Use network emulation:

- LAN 1 ms;
- Wi-Fi jitter;
- 30 ms;
- 100 ms;
- 250 ms;
- 1% loss;
- 5% burst loss;
- bandwidth caps;
- route changes;
- VPN roaming;
- endpoint sleep;
- DNS failure;
- IPv4/IPv6;
- certificate interception;
- relay offline.

## 39.7 RFB fuzzing

Fuzz targets:

- version negotiation;
- security negotiation;
- pixel format;
- framebuffer update header;
- rectangle coordinates;
- each encoding decoder;
- compressed payloads;
- clipboard;
- desktop resize;
- cursor;
- partial/truncated messages.

Seed corpus includes valid captures created in a controlled lab, not user data.

Run with:

- AddressSanitizer;
- UndefinedBehaviorSanitizer;
- integer sanitizer where available;
- memory limits;
- timeouts.

## 39.8 Visual regression

Synthetic endpoints render:

- checkerboards;
- pixel-coordinate labels;
- animated cursor;
- colour bars;
- mixed DPI text;
- moving dirty rectangles;
- resize events.

Capture shell output and compare geometry/freshness overlays with tolerance.

## 39.9 Input latency probe

A test endpoint displays a visual marker and records receipt time for a unique input event. Controller records:

- local event time;
- worker send time;
- endpoint receive/display time;
- shell frame present time.

This separates:

- local command latency;
- network/protocol latency;
- endpoint processing;
- frame return/presentation.

---

# 40. Implementation plan for coding agents

## 40.1 Execution rules

The coding agent MUST:

1. Treat this document as the product contract.
2. Implement milestones in dependency order.
3. Create an ADR before changing a foundational decision.
4. Keep the repository buildable at the end of each task.
5. Add tests with each behaviour.
6. Never add a GPL dependency to shipping targets without an approved licensing ADR.
7. Never log credentials, clipboard contents, or raw keystrokes.
8. Treat all remote protocol input as malicious.
9. Prefer a complete vertical slice over broad stubs.
10. Mark intentionally unsupported functionality in capabilities rather than fake it.
11. Avoid placeholder “success” responses for unimplemented protocol actions.
12. Run formatting, static analysis, unit tests, and relevant integration tests before completing a task.
13. Update requirement traceability and documentation.
14. Preserve cross-platform abstraction boundaries even when the first implementation is Linux.
15. Ask for no product decisions already made in this document; create an ADR for genuine unresolved engineering choices.

## 40.2 Branch and commit discipline

Per task:

- branch: `feat/<epic>-<task>`;
- focused commits;
- tests in same commit or immediately adjacent;
- generated files separated where practical;
- no unrelated formatting churn;
- include requirement IDs in commit/PR description;
- include manual verification steps;
- include licence impact.

## 40.3 Build quality gates

Every merge MUST satisfy:

```text
cmake configure succeeds
all changed platform targets compile
unit tests pass
integration tests relevant to change pass
clang-format check passes
clang-tidy baseline has no new warnings
ASan/UBSan tests pass on Linux where applicable
dependency/SBOM manifest updated
no secret patterns detected
licence scan passes
requirement traceability updated
```

---

# 41. Milestone 0 — feasibility spikes

**Purpose:** retire the highest-risk assumptions before building product breadth.

Spikes may be separate throwaway executables but must produce ADRs, benchmarks, and reusable test fixtures.

## M0.1 FreeRDP embedded framebuffer spike

Deliver:

- CMake target linking pinned FreeRDP;
- connect to Windows RDP and one Linux RDP server;
- credentials provided through callback, not CLI;
- certificate callback;
- receive framebuffer and invalid rectangles;
- publish frames to a simple Qt texture;
- send keyboard/pointer;
- disconnect cleanly.

Acceptance:

- 30-minute session without crash;
- no credentials in process command line/log;
- 4K frame displays correctly;
- damage regions verified with synthetic motion;
- held-modifier release test passes.

## M0.2 Multi-session isolation spike

Deliver:

- four independent RDP worker processes;
- mock core launches/monitors them;
- one Qt window tiles four surfaces;
- terminate one worker deliberately.

Acceptance:

- remaining three continue;
- UI remains responsive;
- crashed worker restarts or shows isolated error;
- memory/CPU baseline recorded.

## M0.3 Qt multi-display/QRhi spike

Deliver:

- one `QQuickWindow` per connected display;
- synthetic moving textures;
- hotplug handling;
- ultrawide zone overlay;
- render-thread instrumentation.

Acceptance:

- mixed-DPI mapping correct;
- no window presentation throttling under target topology;
- topology debounce documented;
- recommended QRhi integration pattern recorded in ADR.

## M0.4 Stable Canvas versus dynamic resize spike

Deliver:

- same RDP endpoint under:
  - fixed canvas;
  - focused debounced resize;
  - remote multi-monitor;
- record remote window reflow and latency.

Acceptance:

- Stable Canvas proves local zoom without remote rearrangement;
- debounce/failure behaviour documented;
- multi-monitor issues and supported combinations captured.

## M0.5 RFB/VNC implementation and licensing spike

Deliver:

- independent minimal RFB client implementing version/security negotiation and Raw encoding from RFC;
- optionally compare against LibVNCClient in a non-shipping GPL spike;
- connect to macOS and one Linux/Windows VNC server;
- security-type inventory.

Acceptance:

- licensing ADR completed;
- shipping approach approved;
- framebuffer, pointer, keyboard, text clipboard demonstrated;
- transport-security gaps documented.

## M0.6 Credential-vault spike

Deliver:

- platform secure-store adapter on primary Linux controller;
- generated vault key;
- encrypted credential record;
- one-shot credential delivery to mock worker;
- memory/log inspection.

Acceptance:

- restart and OS login unlock works;
- credential absent from DB/logs/command line;
- worker cannot request another endpoint’s credential;
- lock callback shields mock sessions.

## M0.7 Input capture spike

Deliver:

- Leader state machine;
- global shortcut path on Plasma Wayland;
- focused raw key path;
- pointer capture and escape;
- scancode/HID normalisation.

Acceptance:

- direct slot switch while modifier held produces no stuck key;
- host-reserved limitations documented;
- shell-mode fallback demonstrated under Cage.

## M0.8 Virtual Desktop Projection feasibility spike

Deliver:

- a platform capability report distinguishing OS virtual desktops, virtual outputs, protocol sessions, and monitors;
- Linux/Wayland proof that creates or selects a projectable workspace/output, obtains a compositor-approved frame stream, maps input, and exposes it to the existing VNC worker through an authenticated/loopback RFB path;
- Windows probe using only supported public APIs, documenting whether only active-only behaviour is possible and rejecting undocumented shell interfaces;
- macOS probe using ScreenCaptureKit-supported sources and permissions, documenting the absence or presence of a supported Space-level source;
- stable-source-ID, reorder, delete, permission-revoke, lock, and reconnect test fixtures;
- ADR 0008 selecting the first shipping provider and projection transport.

Acceptance:

- at least one Linux desktop/compositor demonstrates an independently controllable projected screen while the physical console remains on another workspace or output;
- the controller renders and controls it through the standard RFB worker path;
- no unauthenticated VNC listener is exposed;
- Windows/macOS capability reports fail closed rather than using private APIs or claiming unsupported independence;
- deletion or ambiguity produces `Unbound`, never fallback content;
- performance and CPU cost are measured at 1920×1080/30 fps and 2560×1440/30 fps.

### Milestone 0 exit criterion

Do not proceed until:

- embedded FreeRDP is viable;
- four-session process isolation is viable;
- Qt multi-display rendering is viable;
- VNC licensing path is approved;
- vault architecture works;
- guaranteed escape/input ownership works on primary platform;
- Virtual Desktop Projection has a proven Linux path or is explicitly staged behind a resolved provider ADR.

---

# 42. Milestone 1 — Linux RDP vertical slice

**Target:** usable on Kubuntu/Plasma Wayland with RDP endpoints.

## Epic 1.1 Repository and CI foundation

Tasks:

- create repository structure;
- CMake presets;
- dependency pinning;
- third-party notice generation;
- Linux CI;
- sanitizers;
- test framework;
- protobuf generation;
- structured logging;
- UUID/typed ID library;
- coding standards.

Acceptance:

- clean checkout builds;
- unit test sample runs;
- SBOM generated;
- no GPL shipping dependency.

## Epic 1.2 Core daemon and local API

Tasks:

- core process lifecycle;
- Unix socket API;
- peer UID verification;
- command registry;
- state subscription;
- worker launcher;
- mock worker;
- graceful restart.

Acceptance:

- shell/CLI reconnect after core restart;
- unauthorised local user cannot connect;
- malformed protobuf rejected.

## Epic 1.3 Domain and storage

Tasks:

- endpoints;
- profiles;
- sessions;
- workspaces;
- topology profiles;
- zones;
- tile placements;
- SQLite migrations;
- repositories;
- import/export.

Acceptance:

- transaction tests;
- migration rollback/backup;
- 1,000 endpoints/100 workspaces benchmark.

## Epic 1.4 Credential broker

Tasks:

- Linux Secret Service adapter;
- vault key generation/sealing;
- AEAD records;
- secure buffers;
- one-shot worker channel;
- lock/unlock integration;
- credential prompt UI.

Acceptance:

- AUTH-001 through AUTH-007 tests;
- no secret in crash/log/database scans.

## Epic 1.5 RDP worker

Tasks:

- pinned FreeRDP build;
- context wrapper;
- NLA/TLS;
- certificate pinning;
- framebuffer shared memory;
- cursor;
- keyboard/pointer;
- text clipboard;
- output suppression;
- reconnect;
- metrics.

Acceptance:

- Windows and Linux RDP endpoints;
- 4K;
- worker isolation;
- identity-change block;
- text clipboard provenance.

## Epic 1.6 Shell basics

Tasks:

- one window;
- QML theme/system;
- tile item;
- remote texture;
- endpoint label/status;
- focus marker;
- overview;
- command palette;
- direct slots;
- maximise/restore;
- cached/stale frames.

Acceptance:

- no mouse required for core flow;
- every action invokes command registry;
- screen-reader labels for local controls.

## Epic 1.7 Input subsystem

Tasks:

- platform adapter;
- Leader;
- direct slots;
- directional focus;
- modifier cleanup;
- key mappings;
- special-key palette;
- pointer transform;
- capture escape.

Acceptance:

- INP requirements P0 on Plasma Wayland;
- automated stuck-key tests.

## Epic 1.8 Session policy

Tasks:

- state machine;
- visibility tiers;
- reconnect;
- controller lock/shield;
- background suppression;
- audio mute policy placeholder.

Acceptance:

- hidden session stays authenticated;
- lock shields;
- reconnect maintains tile.

### Milestone 1 exit criterion

A developer can use one Linux controller to operate at least four RDP endpoints in a keyboard-first workspace for a full working day.

---

# 43. Milestone 2 — multi-display, ultrawide, VNC, Wake-on-LAN

## Epic 2.1 Multi-display shell

Tasks:

- one Qt window per display;
- shared workspace model;
- topology detection/fingerprint;
- fuzzy profile match;
- dock debounce;
- layout solver;
- display hotplug.

Acceptance:

- specified display matrix;
- desk/laptop layouts remain separate;
- sessions survive hotplug.

## Epic 2.2 Ultrawide zones and workspace editor

Tasks:

- templates;
- custom zones;
- keyboard edit;
- snap;
- locked workspace;
- topology variants;
- import/export.

Acceptance:

- create 66/34 layout without mouse;
- 49-inch topology test;
- deterministic remap.

## Epic 2.3 Resolution policies

Tasks:

- Stable Canvas;
- Adaptive Focus;
- Workspace Bound;
- fit modes;
- dynamic-resolution debounce;
- explicit resize command.

Acceptance:

- remote IDE window positions stable under default;
- adaptive resize never triggers during animation;
- failed resize recovers.

## Epic 2.4 Shipping RFB client

Tasks:

- RFB 3.8;
- security policy;
- Raw/CopyRect/Hextile/ZRLE or approved compressed set;
- cursor;
- DesktopSize;
- keyboard;
- pointer;
- text clipboard;
- visibility scheduling;
- fuzz harnesses.

Acceptance:

- macOS standard VNC;
- Linux VNC;
- Windows VNC;
- no shipping GPL contamination;
- security warning/tunnel policy.

## Epic 2.5 Wake-on-LAN

Tasks:

- MAC/interface model;
- packet generation;
- direct wake;
- reachability probe;
- waking UI;
- retries/timeouts;
- test wizard.

Acceptance:

- wake Windows/Linux hardware in lab;
- report unsupported failure honestly;
- packet send not conflated with success.

## Epic 2.6 Relay companion minimum

Tasks:

- companion identity/enrolment;
- relay scope;
- authenticated wake request;
- replay/rate limit;
- service packaging for Linux first.

Acceptance:

- controller outside target LAN wakes endpoint through relay;
- unapproved endpoint request rejected;
- audit records metadata.

## Epic 2.7 Clipboard broker and trust zones

Tasks:

- origin token;
- text history memory store;
- cross-zone policy;
- lock clear;
- loop prevention;
- explicit paste UI.

Acceptance:

- work→personal denied under policy;
- no loops between two live endpoints;
- no clipboard content in diagnostics.

## Epic 2.8 RDP audio

Tasks:

- worker audio channel;
- audio service;
- follow-focus;
- pin/mix;
- mute on lock;
- device selection.

Acceptance:

- audio moves correctly among two RDP endpoints;
- VNC shows unsupported;
- no UI-thread audio work.

### Milestone 2 exit criterion

The primary Linux controller provides the complete software-only product concept across mixed Windows/Linux/macOS endpoints, multi-display desks, ultrawides, and laptop remapping.

---

# 44. Milestone 3 — Windows and macOS controller parity

## Epic 3.1 Platform abstraction audit

Before implementation:

- enumerate Linux-specific assumptions;
- ensure domain/core/protocol workers remain portable;
- define platform interfaces for secure store, lock events, displays, input, autostart, IPC, notifications, and packaging.

## Epic 3.2 Windows controller

Tasks:

- named-pipe IPC and ACL;
- DPAPI adapter;
- Raw Input;
- global shortcuts;
- lock/unlock;
- display topology;
- D3D/QRhi path;
- signed packaging;
- worker process restrictions.

Acceptance:

- P0 workflow matrix on Windows controller;
- no credentials in Windows Error Reporting dump policy;
- mixed-DPI displays.

## Epic 3.3 macOS controller

Tasks:

- Keychain adapter;
- Unix IPC;
- Accessibility/Input Monitoring onboarding;
- event input adapter;
- lock/unlock;
- display topology;
- Metal/QRhi path;
- signed/notarised packaging.

Acceptance:

- P0 workflow matrix;
- guaranteed release shortcut;
- permission denial produces clear degraded mode;
- generic RDP and VNC both work.

## Epic 3.4 Cross-platform conformance

Create controller conformance suite so identical domain commands produce equivalent outcomes.

Acceptance:

- workspace export from one controller imports on another;
- endpoint direct slots and mappings retain semantics;
- capability differences only where platform APIs impose them.

---

# 45. Milestone 4 — hardening and progressive enhancement

## Epic 4.1 Worker sandboxing

- Linux seccomp/user namespace;
- Windows restricted process;
- macOS hardened sandbox;
- destination/network restrictions where feasible.

## Epic 4.2 Native GPU frame sharing

Implement per platform with shared-memory fallback and benchmarks.

## Epic 4.3 Companion health and notifications

- CPU/memory/uptime;
- active user/session state;
- native notification forwarding with privacy policy;
- job integration API;
- no screen scraping claims.

## Epic 4.4 Companion audio and file transfer

- Opus audio for VNC endpoints;
- authenticated transfer;
- chunk hashes/resume;
- trust-zone confirmation;
- malware-scan hook.

## Epic 4.5 RDP richer channels

- rich clipboard;
- drive redirection;
- gateway;
- advanced auth only after security review.

## Epic 4.6 Protected workspaces

- production banner;
- stronger focus confirmation;
- destructive command confirmation;
- audit viewer;
- exportable policy.

## Epic 4.7 Reliability

- crash recovery;
- database backup;
- worker update compatibility;
- long soak;
- network chaos;
- power failure simulations.

## Epic 4.8 Virtual Desktop Projection — Linux first

Tasks:

- descriptor/projection domain model and migrations;
- companion permission scopes;
- Linux compositor/portal provider selected by ADR 0008;
- dedicated virtual-output or independent-workspace stream;
- projection-specific authenticated RFB service/tunnel;
- input mapping and isolation;
- endpoint inspector and publish/rebind/stop UX;
- tile, workspace, command-palette, CLI, audit, shielding, and reconnect integration;
- Windows and macOS capability adapters that report supported active-only/unsupported states without private APIs;
- conformance, security, and performance tests from VDESK requirements.

Acceptance:

- Linux independent-mode criteria in §38.8 pass on the qualified compositor;
- projection uses the existing VNC worker and normal surface pipeline;
- the endpoint console can remain on another workspace/output;
- source deletion, permission revocation, lock, companion restart, and network reconnect fail safely;
- Windows/macOS UI reports actual capability and never exposes a non-functional publish action;
- no new public unauthenticated endpoint port exists.

---

# 46. Milestone 5 — sync and handoff

## Epic 5.1 Controller identity and enrolment

- device key pair;
- enrolment from existing controller;
- revocation;
- recovery.

## Epic 5.2 End-to-end encrypted profile sync

- conflict-free non-secret objects;
- per-controller encrypted secret envelopes;
- no server plaintext;
- local-only/self-hosted transport option.

## Epic 5.3 Controller lease and handoff

- advisory control lease;
- handoff UI;
- yield;
- simultaneous-control warning;
- VNC observe/control distinction where possible.

## Epic 5.4 Travel experience

- low-bandwidth presets;
- one-screen workspace;
- connection candidate ordering;
- VPN roaming recovery;
- privacy mode.

---

# 47. Milestone 6 — Linux shell appliance

## Scope

Offer an optional session that feels like an operating system while remaining an ordinary Linux application stack.

Tasks:

- display-manager session entry;
- Cage launch;
- start/restart core and shell;
- network settings entry point;
- audio/device settings;
- emergency local terminal or desktop escape according to policy;
- update UI;
- recovery mode;
- installer image optional.

Acceptance:

- user logs into Linux and lands directly in RemoteWM;
- Leader and escape are fully deterministic;
- multiple displays initialise correctly;
- shell crash restarts without losing core sessions;
- user can leave to a normal KDE/GNOME session.

Do not fork or build a compositor unless Cage proves insufficient and an ADR justifies the cost.

---

# 48. Suggested first release scope

A credible first public release should include:

- Linux controller, with Windows/macOS controllers either beta or immediate follow-up;
- RDP and VNC;
- up to eight qualified simultaneous connections;
- saved workspaces;
- multi-display and ultrawide zones;
- Stable Canvas and explicit resize;
- keyboard Leader, slots, directional focus, overview, command palette;
- secure credential vault;
- persistent hidden sessions;
- controller lock shielding;
- text clipboard with provenance;
- RDP audio;
- direct Wake-on-LAN and relay;
- topology-aware laptop remapping;
- local-only operation;
- diagnostics and signed updates;
- Virtual Desktop Projection as a qualified P1 feature on the first supported Linux compositor, when M0.8 succeeds without destabilising the release.

Defer:

- file drag/drop;
- rich clipboard;
- VNC audio;
- advanced RDP auth/gateway;
- profile cloud sync;
- mobile;
- broad cross-platform independent virtual-desktop projection beyond qualified providers;
- general headless virtual-display management unrelated to a projection;
- RemoteApp;
- session recording.

---

# 49. Product risks and mitigations

## 49.1 “Pure software” versus Wake-on-LAN reality

Risk: users expect every powered-off machine to wake.

Mitigation:

- setup test;
- hardware/firmware checklist;
- distinguish sleep/hibernate/off support;
- relay;
- honest status;
- never promise success from packet transmission alone.

## 49.2 VNC security and quality

Risk: macOS compatibility VNC may be unencrypted/less capable; VNC codec quality varies.

Mitigation:

- require VPN/TLS;
- warn during setup;
- implement practical encodings;
- optional companion audio;
- leave room for future protocol adapters without weakening baseline.

## 49.3 RDP changes local console behaviour

Risk: developer expects the Windows monitor to remain locally usable.

Mitigation:

- explicit session-mode explanation;
- profile choice between RDP and VNC;
- first-connect preview;
- icon indicating physical-console impact.

## 49.4 Dynamic resolution destroys remote workspace

Risk: local tile changes repeatedly rearrange IDE/editor windows.

Mitigation:

- Stable Canvas default;
- debounce;
- explicit multi-monitor changes;
- preview and undo.

## 49.5 Wrong-target input

Risk: commands land on production or another machine.

Mitigation:

- one input owner;
- Leader grammar;
- release all keys;
- target overlay;
- protected workspace;
- no focus change while drag/capture;
- optional stronger confirmation.

## 49.6 Persistent sessions consume too much

Risk: many live streams degrade active work.

Mitigation:

- visibility tiers;
- output suppression;
- frame budget;
- session budget;
- process metrics;
- active-first scheduling.

## 49.7 Cross-platform shortcut capture

Risk: host OS intercepts keys.

Mitigation:

- configurable Leader;
- portal/native APIs;
- shell mode on Linux;
- permissions onboarding on macOS;
- disclose unavailable bindings;
- command palette fallback.

## 49.8 Licensing contamination

Risk: GPL VNC code or Qt module constrains distribution unexpectedly.

Mitigation:

- dependency allow-list;
- licence scan;
- ADR;
- in-house RFB;
- dynamic linking/Qt obligations or commercial licence;
- no copying from GPL spike.

## 49.9 Protocol library vulnerabilities

Risk: RDP/VNC parsers handle hostile data.

Mitigation:

- pinned updated dependencies;
- process isolation;
- sandboxing;
- fuzzing;
- SBOM/security response;
- network restriction.

## 49.10 Credentials and controller compromise

Risk: a compromised controller has broad reach.

Mitigation:

- OS-sealed vault;
- scoped credentials;
- user-presence policy;
- trust zones;
- no cloud plaintext;
- no public endpoints;
- protected endpoint confirmations;
- audit;
- acknowledge residual risk.

## 49.11 Mac feature ceiling

Risk: generic cross-platform VNC cannot match Apple’s High Performance screen-sharing path.

Mitigation:

- position P0 as productive desktop control, not high-end colour/video remoting;
- optional future Mac-native adapter if legally/technically available;
- no false parity claims;
- provide stable UI and keyboard advantages even where stream quality is limited.

## 49.12 Headless endpoints

Risk: VNC servers provide no usable framebuffer without a display or virtual display driver.

Mitigation:

- P0 requires a working server framebuffer;
- onboarding tests resolution;
- document dummy plug/virtual display options;
- companion-managed virtual outputs are introduced only through the capability-gated projection provider or a separately reviewed headless-display feature.

## 49.13 Virtual desktop projection exposes the wrong workspace

Risk: an unstable desktop ordinal, endpoint reorder, desktop deletion, compositor restart, or active-only fallback exposes a private workspace instead of the selected source.

Mitigation:

- stable provider identity, never ordinal-only binding;
- no fallback to current desktop;
- `Unbound` state on ambiguity;
- persistent endpoint/source label;
- explicit active-only confirmation;
- shield on permission or identity change;
- audit projection activation and rebind;
- adversarial reorder/delete/restart tests.

## 49.14 Platform projection APIs are incomplete or private

Risk: a prototype depends on undocumented Windows Explorer COM interfaces or private macOS Spaces/virtual-display APIs, then breaks on an OS update or fails code-signing/security review.

Mitigation:

- supported public APIs only in shipping builds;
- Linux/compositor-specific provider first;
- capability-gated unsupported state on other platforms;
- separate signed-driver ADR for any Windows virtual-output component;
- OS beta qualification and provider kill switch;
- never make cross-platform parity a launch claim.

---

# 50. Open decisions requiring ADRs

These are legitimate implementation decisions, not reasons to stall the first vertical slice.

1. **Product licence/business model**  
   Determines Qt licence handling and whether GPL VNC components are possible.

2. **Minimum Qt version**  
   Pin after testing controller OS support and QRhi APIs.

3. **Protocol Buffer transport framing**  
   Choose length-prefix and backpressure details.

4. **Secret-memory implementation**  
   libsodium secure memory versus platform-specific locked pages.

5. **VNC compressed encodings**  
   Exact P0 order based on independent specifications and interoperability tests.

6. **Linux secure-store fallback**  
   Behaviour when no Secret Service provider is running.

7. **Local audio backend**  
   Qt Multimedia versus a dedicated cross-platform audio library.

8. **Update framework**  
   Platform-specific versus common signed updater.

9. **Sync transport**  
   Self-hosted service, object store, peer-to-peer, or user-selected provider.

10. **Optional cloud services**  
    Must remain non-essential to local operation.

11. **Product name**  
    “Remote Workspace Shell” is a descriptive working name.

12. **First shipping Virtual Desktop Projection provider**  
    Select the qualified Linux compositor/API and define whether the first implementation binds an existing workspace or creates a dedicated virtual output.

13. **Projection transport and encoding**  
    Decide between loopback RFB over companion tunnel, ephemeral mutually authenticated RFB, or a native RDP extension while preserving the normal worker/surface architecture.

---

# 51. Agent task template

Every implementation task should use this template.

```markdown
# Task: <concise title>

## Objective
State the user-visible or architectural outcome.

## Requirements
List exact requirement IDs.

## Context
Name relevant domain objects, APIs, ADRs, and constraints.

## In scope
Exact components and behaviour.

## Out of scope
Explicit exclusions.

## Design
Data flow, state transitions, error handling, security, and platform notes.

## Files/modules
Expected directories and interfaces.

## Tests
Unit, integration, platform, negative, and performance tests.

## Acceptance criteria
Binary, observable outcomes.

## Security checklist
Secrets, untrusted input, permissions, logs, bounds, identity.

## Licence checklist
Dependencies and distribution implications.

## Completion
Build commands, test commands, documentation/traceability updates.
```

A task is not complete because code compiles. Its acceptance criteria and negative cases must pass.

---

# 52. Definition of done for release

A release candidate is done only when:

- all P0 requirements are traced to tests or explicit manual qualification;
- primary workflows complete without repeated endpoint credential prompts;
- controller lock shielding is verified;
- identity changes block reconnect;
- Windows, Linux, and macOS endpoint modes are labelled accurately;
- RDP and VNC paths pass the endpoint matrix;
- desk/laptop topology remapping passes;
- ultrawide zones pass;
- keyboard-only operation passes;
- stuck-modifier tests pass;
- eight-session workload passes;
- 8-hour soak shows no unbounded growth;
- protocol fuzzing has no known crashing corpus;
- no known plaintext secret leakage exists;
- dependency licences and SBOM are reviewed;
- installers are signed;
- diagnostics redaction is reviewed;
- documentation explains VNC transport security, Windows RDP console behaviour, Wake-on-LAN limits, macOS feature limits, and Virtual Desktop Projection capability modes;
- rollback from update is tested;
- recovery from worker and shell crashes is tested.

---

# 53. Recommended product language

Use:

- **Controller** — this physical keyboard/display machine.
- **Endpoint** — a remote computer.
- **Workspace** — a task layout.
- **Tile** — an endpoint’s placement.
- **Session mode** — remote logical login/session.
- **Console mirror** — physical/current desktop sharing.
- **Persistent session** — authenticated connection maintained by policy.
- **Stable Canvas** — fixed remote resolution with local scaling.
- **Shielded** — controller locked; no pixels/audio/input.
- **Wake relay** — authenticated in-LAN software that emits Wake-on-LAN.
- **Projected desktop** — a named endpoint OS virtual desktop/workspace published as a RemoteWM screen surface.
- **Virtual output** — a software-created monitor/framebuffer target; not synonymous with an OS virtual desktop.
- **Active-only projection** — projection that must make the endpoint desktop active and may affect its physical console.
- **Independent projection** — projection rendered and controlled without activating it on the endpoint console.

Avoid:

- “universal SSO”;
- “zero trust” without a defined architecture;
- “native performance” for generic VNC;
- “OS replacement”;
- “seamless” where protocols can still reconnect or reflow;
- “works from anywhere” without VPN/relay prerequisites;
- “all features on all platforms.”

---

# 54. Final design summary

The correct product is a **local-first computer compositor** with the following hierarchy:

```text
Controller login
└── secure credential broker
    └── persistent sessions and projection providers
        └── remote framebuffer surfaces
            ├── protocol monitor/session surfaces
            ├── projected virtual-desktop/output surfaces
            └── tiles composed from either surface type
                └── topology-aware task workspaces
```

Its defining behaviours are:

- one controller login unlocks securely stored endpoint credentials;
- remote sessions remain active or reconnect automatically;
- multiple endpoints are visible at once;
- a keyboard Leader grammar makes switching deterministic;
- one explicit input target prevents ambiguity;
- workspaces preserve spatial memory;
- ultrawides are divided into named logical zones;
- remote canvases stay stable by default;
- hidden sessions consume little visual bandwidth;
- controller lock shields pixels, audio, clipboard, and input;
- RDP richness and VNC universality coexist through capability tiers;
- Wake-on-LAN uses direct packets locally and an authenticated relay remotely;
- Windows, Linux, and macOS differences are exposed honestly;
- supported endpoint virtual desktops can be published as screens, with active-only and independent modes never conflated;
- protocol workers are isolated from the UI and credential vault;
- core operation requires no cloud.

The product should feel less like opening remote-desktop clients and more like switching rooms in one coherent computing environment.

---

# Appendix A — Example configurations

## A.1 Endpoint profile

```yaml
endpoint:
  id: "0191f9b7-..."
  name: "Windows Workstation"
  presentation_alias: "Windows"
  os_family: windows
  trust_zone: work
  direct_slot: 2
  addresses:
    - value: "100.96.12.4"
      scope: overlay
      priority: 100
    - value: "192.168.20.12"
      scope: lan
      priority: 90
  wake:
    mac: "00:11:22:33:44:55"
    relay: "home-linux-relay"
    timeout_seconds: 120
  profiles:
    - name: "RDP session"
      protocol: rdp
      mode: session
      credential_ref: "cred-windows-work"
      lifecycle: maintain_while_controller_logged_in
      display:
        policy: stable_canvas
        width: 3840
        height: 2160
        fit: contain
      security:
        nla_required: true
        certificate: pin
      clipboard:
        text: allow
        cross_zone: prompt
      audio:
        playback: follow_focus
  projections:
    - id: "windows-build-desktop"
      name: "Windows / Build"
      provider: endpoint_companion
      source:
        provider_id: "opaque-provider-id"
        fallback_name: "Build"
        allow_ordinal_rebind: false
      requested_mode: independent
      display:
        policy: stable_canvas
        width: 2560
        height: 1440
      transport:
        protocol: rfb
        route: authenticated_companion_tunnel
      lifecycle:
        maintain_while_controller_logged_in: true
        on_ambiguous_source: unbound
      security:
        projection_permission: explicit
        shield_on_endpoint_lock: true
```

## A.2 Ultrawide topology

```yaml
topology:
  name: "Desk — 49 centre + portraits"
  match:
    confidence_required: 0.80
  displays:
    - alias: left
      identity: "vendor-product-serial"
      orientation: portrait
    - alias: centre
      identity: "vendor-product-serial"
      orientation: landscape
    - alias: right
      identity: "vendor-product-serial"
      orientation: portrait
  zones:
    - name: "Left/Full"
      display: left
      rect: [0.0, 0.0, 1.0, 1.0]
    - name: "Centre/Main"
      display: centre
      rect: [0.0, 0.0, 0.66, 1.0]
    - name: "Centre/Secondary"
      display: centre
      rect: [0.66, 0.0, 0.34, 1.0]
    - name: "Right/Full"
      display: right
      rect: [0.0, 0.0, 1.0, 1.0]
```

## A.3 Developer workspace

```yaml
workspace:
  name: "Code"
  direct_slot: 1
  policy:
    focus_on_activate: "main-linux"
    privacy_mode: false
    layout_locked: true
  tiles:
    - endpoint: main-linux
      zone: "Centre/Main"
      fit: contain
    - endpoint: windows-workstation
      zone: "Centre/Secondary"
      fit: contain
    - endpoint: gpu-host
      zone: "Left/Full"
      fit: cover
      visibility_priority: low
    - endpoint: mac-build
      zone: "Right/Full"
      fit: contain
```

---

# Appendix B — Example command flows

## B.1 Wake and focus

```mermaid
sequenceDiagram
    participant U as User
    participant S as Shell
    participant C as Core
    participant R as Relay
    participant E as Endpoint
    participant W as Worker

    U->>S: <Leader> 3
    S->>C: focus endpoint slot 3
    C->>C: endpoint offline; policy permits wake
    C->>R: authenticated wake request
    R-->>E: magic packets
    C->>E: protocol-port probes
    E-->>C: reachable
    C->>W: launch/connect
    W->>C: peer identity + auth request
    C->>W: one-shot credential
    W->>C: Connected + capabilities
    C->>S: session input-ready
    S->>S: safe focus transition
    S-->>U: target overlay + live tile
```

## B.2 Focus switch with held modifier

```mermaid
sequenceDiagram
    participant K as Keyboard
    participant S as Shell/Input
    participant A as Worker A
    participant B as Worker B

    K->>S: Ctrl down
    S->>A: Ctrl down
    K->>S: Leader + 2
    S->>A: release all (Ctrl up)
    S->>S: clear input state
    S->>S: set target B
    S-->>K: target confirmation
    K->>S: Ctrl physically released
    Note over S,B: no inherited Ctrl event sent to B
```

## B.3 Controller lock

```mermaid
sequenceDiagram
    participant OS as Controller OS
    participant C as Core
    participant S as Shell
    participant W as Workers
    participant A as Audio
    participant V as Vault

    OS->>C: session locking
    C->>S: enter Shielded
    C->>W: release input + visibility Shielded
    C->>A: mute all
    C->>V: apply lock credential policy
    S->>S: remove remote pixels
    OS->>C: session unlocked
    C->>V: revalidate user context
    C->>W: restore allowed visibility
    C->>S: restore workspace with no input target
```

---

# Appendix C — Primary technical references

These references establish feasibility, platform behaviour, protocol scope, and licensing constraints. Re-check versions and current documentation when implementation begins.

1. **Black Box Emerald DESKVUE PE+** — multi-source workspace, up to 16 systems and multiple 4K/5K monitors:  
   https://www.blackbox.com/en-au/store/product/detail/Emerald-DESKVUE-PE-Multi-Source-Receiver-Quad-Monitor-Fiber/EMD5004FPE-R

2. **Matrox Extio 3 Aggregator Mode** — mouse movement between systems and four-system tile view:  
   https://video.matrox.com/en/products/kvm-extenders/extio-3-series/n3408

3. **FreeRDP repository** — Apache-licensed RDP implementation and client library:  
   https://github.com/FreeRDP/FreeRDP

4. **RFB protocol, RFC 6143** — protocol used by VNC:  
   https://datatracker.ietf.org/doc/html/rfc6143

5. **LibVNCServer/LibVNCClient licence** — GPL implications:  
   https://github.com/LibVNC/libvncserver

6. **TigerVNC licence and implementation**:  
   https://github.com/TigerVNC/tigervnc

7. **Microsoft: Enable Remote Desktop** — Windows host editions, NLA, and network guidance:  
   https://learn.microsoft.com/en-us/windows-server/remote/remote-desktop-services/remotepc/remote-desktop-allow-access

8. **Microsoft: Remote Credential Guard** — credential delegation limits and Kerberos/Windows requirements:  
   https://learn.microsoft.com/en-us/windows/security/identity-protection/remote-credential-guard

9. **Microsoft DPAPI `CryptProtectData`** — user/computer-scoped data protection:  
   https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptprotectdata

10. **KDE Plasma 6.5 remote desktop update** — integrated RDP server account/clipboard behaviour:  
    https://kde.org/announcements/plasma/6/6.5.0/

11. **GNOME Desktop Sharing**:  
    https://help.gnome.org/gnome-help/sharing-desktop.html

12. **GNOME Remote Login**:  
    https://help.gnome.org/gnome-help/remote-login.html

13. **xrdp repository** — graphical RDP login and TLS default:  
    https://github.com/neutrinolabs/xrdp

14. **Apple: VNC access and control** — compatibility VNC and security warning:  
    https://support.apple.com/en-au/guide/remote-desktop/apde0dd523e/mac

15. **Apple: High Performance screen sharing** — Apple-Silicon/macOS requirements, audio/frame-rate capabilities, and limits:  
    https://support.apple.com/guide/remote-desktop/use-high-performance-screen-sharing-apdf8e09f5a9/mac

16. **Apple: Wake for network access**:  
    https://support.apple.com/guide/mac-help/mh27905/mac

17. **Microsoft: Wake-on-LAN behaviour**:  
    https://learn.microsoft.com/en-us/troubleshoot/windows-client/setup-upgrade-and-drivers/wake-on-lan-feature

18. **Qt: QRhi under QML** — portable custom rendering under Qt Quick:  
    https://doc.qt.io/qt-6/qtquick-scenegraph-rhiunderqml-example.html

19. **Qt: QRhi** — threading guidance for multiple windows:  
    https://doc.qt.io/qt-6/qrhi.html

20. **Qt open-source licence obligations**:  
    https://www.qt.io/development/open-source-lgpl-obligations

21. **Cage Wayland kiosk** — minimal one-application compositor under MIT licence:  
    https://github.com/cage-kiosk/cage

22. **XDG Global Shortcuts portal**:  
    https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GlobalShortcuts.html

23. **XDG Input Capture portal**:  
    https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.InputCapture.html

24. **Secret Service API** — Linux secret-store interface:  
    https://specifications.freedesktop.org/secret-service/latest/

25. **Apple Keychain Services**:  
    https://developer.apple.com/documentation/security/keychain-services

26. **WireGuard** — cross-platform private network transport:  
    https://www.wireguard.com/

27. **Microsoft `IVirtualDesktopManager`** — supported Windows virtual-desktop application interface and its limited public method surface:  
    https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nn-shobjidl_core-ivirtualdesktopmanager

28. **Apple ScreenCaptureKit `SCShareableContent`** — supported capture inventory of displays, applications, and windows:  
    https://developer.apple.com/documentation/screencapturekit/scshareablecontent

29. **XDG Desktop Portal ScreenCast** — monitor/window capture and `VIRTUAL` source type for extending with a virtual monitor:  
    https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.ScreenCast.html

30. **XDG Desktop Portal Input Capture** — compositor-mediated input capture and mapping for virtual-screen workflows:  
    https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.InputCapture.html

---

# Appendix D — Immediate coding-agent starting prompt

Use the following only after the project repository is created.

```markdown
You are implementing Milestone 0 of the Remote Workspace Shell design.

Read this design document in full before changing code. Treat its normative requirements and architecture as binding. Do not broaden scope beyond the selected spike. Do not add shipping GPL dependencies. Never place credentials in command-line arguments, environment variables, logs, QML properties, or SQLite.

Begin with M0.1: FreeRDP embedded framebuffer spike.

Deliver:
1. A CMake-based C++23 project that pins and links FreeRDP as a library.
2. A minimal worker executable that connects to a configured RDP endpoint using callbacks for authentication and certificate verification.
3. A Qt 6 Quick test shell that receives a BGRA framebuffer from the worker through bounded shared memory and displays it as a texture.
4. Keyboard and pointer forwarding.
5. Correct key-up cleanup on disconnect and focus loss.
6. Structured, redacted diagnostics.
7. Unit tests for shared-memory bounds and input-state cleanup.
8. An integration test plan for Windows RDP and one Linux RDP server.
9. ADR 0003 describing the exact FreeRDP version, build options, callbacks, licence, and update policy.
10. Benchmark notes for 1080p and 4K.

Before writing implementation code:
- inspect the pinned FreeRDP headers and examples;
- identify exact callback APIs for the selected version;
- write the process/IPC sequence and memory ownership notes;
- add a threat note for malformed frames and credential delivery.

The spike is successful only when:
- the UI remains responsive;
- no credential appears in process listings, logs, or database;
- a 4K session renders;
- damage regions update;
- keyboard and pointer work;
- the worker can be killed without killing the Qt shell;
- all acceptance evidence is recorded in docs/spikes/m0-1-results.md.

Do not claim support for audio, clipboard, dynamic resolution, or multiple sessions in this task unless they are actually implemented and tested.
```
