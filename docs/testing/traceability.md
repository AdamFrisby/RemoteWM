# Requirement traceability

Source: design section 37 (`docs/product/remote-workspace-shell-design.md`). Owning module follows `docs/architecture/module-map.md` and is the primary owner only; many requirements span modules.

Status values: `unverified` (default), `partial`, `verified`. Nothing here is claimed done until the integrator links a passing test.

| ID | Priority | Summary | Owning module | Status |
|---|---|---|---|---|
| PROD-001 | P0 | The product MUST model endpoints independently from connection profiles and live sessions. | libs/domain | unverified |
| PROD-002 | P0 | The product MUST model workspaces as named spatial arrangements. | libs/domain | unverified |
| PROD-003 | P0 | The product MUST support at least 1,000 saved endpoints and 100 workspaces without UI degradation. | libs/domain | unverified |
| PROD-004 | P0 | The product MUST expose the session mode: Session, CurrentSessionShare, ConsoleMirror, or Unknown. | libs/domain | unverified |
| PROD-005 | P0 | Core use MUST require no vendor cloud account. | libs/domain | unverified |
| PROD-006 | P0 | RDP and VNC MUST be implemented through adapter boundaries and capability objects. | libs/domain | unverified |
| PROD-007 | P0 | Unsupported capabilities MUST be disabled and explained, not silently simulated. | libs/domain | unverified |
| PROD-008 | P0 | Disconnect MUST NOT imply remote logout, lock, sleep, restart, or shutdown. | libs/domain | unverified |
| PROD-009 | P1 | Endpoint companion features MUST remain optional and capability-scoped. | libs/domain | unverified |
| PROD-010 | P2 | Profile sync MUST be end-to-end encrypted between enrolled controllers. | libs/domain | unverified |
| DISP-001 | P0 | The shell MUST support one top-level workspace window per local display. | libs/layout, apps/shell | unverified |
| DISP-002 | P0 | The shell MUST support mixed resolution, orientation, and scaling factors. | libs/layout, apps/shell | unverified |
| DISP-003 | P0 | A topology profile MUST be selected from physical display identity and arrangement. | libs/layout, apps/shell | unverified |
| DISP-004 | P0 | The user MUST be able to define logical zones within an ultrawide. | libs/layout, apps/shell | unverified |
| DISP-005 | P0 | Workspaces MUST have independent variants for desk and laptop topologies. | libs/layout, apps/shell | unverified |
| DISP-006 | P0 | Dock/undock MUST not destroy the saved desk layout. | libs/layout, apps/shell | unverified |
| DISP-007 | P0 | Temporary maximise/peek MUST not mutate saved geometry. | libs/layout, apps/shell | unverified |
| DISP-008 | P0 | Tile fit MUST default to aspect-preserving Contain. | libs/layout, apps/shell | unverified |
| DISP-009 | P0 | Pointer mapping MUST account for letterbox/crop transforms. | libs/layout, apps/shell | unverified |
| DISP-010 | P0 | Stable Canvas MUST be the default remote-resolution policy. | libs/layout, apps/shell | unverified |
| DISP-011 | P0 | Local tile animation MUST NOT trigger continuous remote resolution changes. | libs/layout, apps/shell | unverified |
| DISP-012 | P0 | A disconnected/cached frame MUST be visibly stale. | libs/layout, apps/shell | unverified |
| DISP-013 | P0 | The active input target MUST be indicated by label/shape as well as colour. | libs/layout, apps/shell | unverified |
| DISP-014 | P1 | Explicit RDP multi-monitor layouts MUST map remote monitors to local zones. | libs/layout, apps/shell | unverified |
| DISP-015 | P1 | The renderer SHOULD support zero-copy/native GPU surfaces with fallback. | libs/layout, apps/shell | unverified |
| DISP-016 | P2 | HDR and colour-managed remote surfaces MAY be supported. | libs/layout, apps/shell | unverified |
| INP-001 | P0 | Every core action MUST be keyboard executable. | libs/input | unverified |
| INP-002 | P0 | A configurable Leader mechanism MUST reserve local commands. | libs/input | unverified |
| INP-003 | P0 | <Leader> Esc or equivalent MUST always release remote capture. | libs/input | unverified |
| INP-004 | P0 | The product MUST track depressed keys and release them on target change. | libs/input | unverified |
| INP-005 | P0 | Input events queued before a focus change MUST NOT be delivered to the new endpoint. | libs/input | unverified |
| INP-006 | P0 | Only one session may own keyboard input at a time. | libs/input | unverified |
| INP-007 | P0 | Directional focus MUST be spatial and deterministic. | libs/input | unverified |
| INP-008 | P0 | Endpoint direct slots 1–9 MUST be supported. | libs/input | unverified |
| INP-009 | P0 | Workspace direct slots 1–9 MUST be supported. | libs/input | unverified |
| INP-010 | P0 | The input layer MUST distinguish physical key events from committed text. | libs/input | unverified |
| INP-011 | P0 | Modifier mappings MUST be configurable by target OS/profile. | libs/input | unverified |
| INP-012 | P0 | Click-to-focus MUST be the default pointer policy. | libs/input | unverified |
| INP-013 | P0 | Hover focus, if enabled, MUST use dwell and refuse changes during drag. | libs/input | unverified |
| INP-014 | P0 | Remote pointer capture MUST have a persistent indicator and escape path. | libs/input | unverified |
| INP-015 | P0 | Platform-reserved shortcuts that cannot be captured MUST be disclosed. | libs/input | unverified |
| INP-016 | P1 | Relative/raw pointer mode SHOULD be supported for capable RDP sessions. | libs/input | unverified |
| INP-017 | P2 | Native pen/multitouch MAY be supported where protocols permit. | libs/input | unverified |
| SES-001 | P0 | Sessions MUST exist independently of tile visibility. | libs/domain, apps/core | unverified |
| SES-002 | P0 | Hidden persistent sessions MUST disable input. | libs/domain, apps/core | unverified |
| SES-003 | P0 | Hidden sessions SHOULD suppress remote output where supported. | libs/domain, apps/core | unverified |
| SES-004 | P0 | Reconnect MUST use bounded exponential backoff with jitter. | libs/domain, apps/core | unverified |
| SES-005 | P0 | Authentication failure MUST stop automatic retries and enter AuthRequired. | libs/domain, apps/core | unverified |
| SES-006 | P0 | Peer identity change MUST stop automatic credential replay. | libs/domain, apps/core | unverified |
| SES-007 | P0 | The default policy MUST maintain selected sessions while the controller user remains logged in. | libs/domain, apps/core | unverified |
| SES-008 | P0 | Controller lock MUST enter Shielded state before any further remote input. | libs/domain, apps/core | unverified |
| SES-009 | P0 | Shielded state MUST hide remote pixels and mute audio. | libs/domain, apps/core | unverified |
| SES-010 | P0 | Sensitive profiles MUST support disconnect-on-lock. | libs/domain, apps/core | unverified |
| SES-011 | P0 | Resume from controller sleep MUST reconnect without changing workspace geometry. | libs/domain, apps/core | unverified |
| SES-012 | P0 | Worker failure MUST affect only its session. | libs/domain, apps/core | unverified |
| SES-013 | P0 | A session MUST expose a current capability snapshot. | libs/domain, apps/core | unverified |
| SES-014 | P1 | Cross-controller handoff SHOULD use a controller lease. | libs/domain, apps/core | unverified |
| AUTH-001 | P0 | Endpoint credentials MUST be entered once and stored only through the credential broker. | libs/vault, apps/core | unverified |
| AUTH-002 | P0 | The vault key MUST be sealed to the controller user through the native secure store. | libs/vault, apps/core | unverified |
| AUTH-003 | P0 | Plaintext credentials MUST NOT be stored in SQLite. | libs/vault, apps/core | unverified |
| AUTH-004 | P0 | Credentials MUST NOT appear in logs, telemetry, command lines, or environment variables. | libs/vault, apps/core | unverified |
| AUTH-005 | P0 | Workers MUST receive only the credential required for their session. | libs/vault, apps/core | unverified |
| AUTH-006 | P0 | Secret delivery MUST use authenticated one-shot local IPC. | libs/vault, apps/core | unverified |
| AUTH-007 | P0 | Secret buffers MUST be zeroised after use. | libs/vault, apps/core | unverified |
| AUTH-008 | P0 | RDP MUST prefer/require NLA and TLS according to profile policy. | libs/vault, apps/core | unverified |
| AUTH-009 | P0 | Legacy VNC authentication MUST require an encrypted tunnel or explicit unsafe development mode. | libs/vault, apps/core | unverified |
| AUTH-010 | P0 | Endpoint peer identity MUST be pinned or explicitly accepted. | libs/vault, apps/core | unverified |
| AUTH-011 | P0 | Changed peer identity MUST block connection until user action. | libs/vault, apps/core | unverified |
| AUTH-012 | P0 | Core operation MUST NOT expose RDP/VNC publicly by default. | libs/vault, apps/core | unverified |
| AUTH-013 | P0 | Diagnostics MUST redact addresses/usernames according to export policy and always omit secrets. | libs/vault, apps/core | unverified |
| AUTH-014 | P1 | Protocol workers SHOULD be OS-sandboxed. | libs/vault, apps/core | unverified |
| AUTH-015 | P1 | Sensitive credential groups SHOULD support user-presence re-authorisation. | libs/vault, apps/core | unverified |
| AUTH-016 | P2 | Synced secrets MUST use per-controller end-to-end encrypted envelopes. | libs/vault, apps/core | unverified |
| RDP-001 | P0 | FreeRDP MUST be linked as a library in a dedicated worker process. | workers/rdp | unverified |
| RDP-002 | P0 | The FreeRDP version MUST be pinned and recorded in diagnostics/SBOM. | workers/rdp | unverified |
| RDP-003 | P0 | RDP certificate verification callbacks MUST be implemented. | workers/rdp | unverified |
| RDP-004 | P0 | Frame updates MUST use damage regions where available. | workers/rdp | unverified |
| RDP-005 | P0 | Text clipboard redirection MUST be supported. | workers/rdp | unverified |
| RDP-006 | P0 | Audio playback redirection SHOULD be supported in MVP. | workers/rdp | unverified |
| RDP-007 | P0 | Dynamic resolution MUST obey the selected resolution policy and debounce. | workers/rdp | unverified |
| RDP-008 | P0 | Output suppression MUST be used for hidden sessions where negotiated. | workers/rdp | unverified |
| RDP-009 | P0 | The product MUST explain Windows host-edition and local-console caveats during setup. | workers/rdp | unverified |
| RDP-010 | P1 | Remote multi-monitor layouts MUST be integration-tested on mixed orientation/DPI. | workers/rdp | unverified |
| RDP-011 | P1 | RDP Gateway MAY be added after certificate and credential separation tests. | workers/rdp | unverified |
| RDP-012 | P2 | Smart card/Kerberos/advanced delegation MUST be added only after verified end-to-end support. | workers/rdp | unverified |
| VNC-001 | P0 | The shipping VNC client MUST have a licensing path compatible with the product. | workers/vnc | unverified |
| VNC-002 | P0 | RFB parsing MUST occur in a dedicated worker process. | workers/vnc | unverified |
| VNC-003 | P0 | RFB 3.8 negotiation MUST be supported. | workers/vnc | unverified |
| VNC-004 | P0 | Raw, CopyRect, and at least one compressed practical encoding MUST be supported. | workers/vnc | unverified |
| VNC-005 | P0 | DesktopSize changes MUST be handled. | workers/vnc | unverified |
| VNC-006 | P0 | Text clipboard MUST be supported. | workers/vnc | unverified |
| VNC-007 | P0 | Keyboard mapping MUST convert physical/text input to tested X keysyms. | workers/vnc | unverified |
| VNC-008 | P0 | All lengths, rectangles, and decompression sizes MUST be bounded and checked. | workers/vnc | unverified |
| VNC-009 | P0 | The UI MUST state that generic VNC lacks standard audio/file transfer. | workers/vnc | unverified |
| VNC-010 | P0 | Legacy unencrypted VNC MUST be blocked or restricted to trusted tunnel policy. | workers/vnc | unverified |
| VNC-011 | P1 | VeNCrypt/TLS SHOULD be supported where interoperable. | workers/vnc | unverified |
| VNC-012 | P1 | Parser and decoder fuzz targets MUST run continuously. | workers/vnc | unverified |
| CLIP-001 | P0 | Text clipboard entries MUST include endpoint origin and timestamp. | libs/clipboard | unverified |
| CLIP-002 | P0 | Clipboard data MUST NOT be broadcast automatically to all endpoints. | libs/clipboard | unverified |
| CLIP-003 | P0 | Cross-trust-zone paste MUST obey explicit policy. | libs/clipboard | unverified |
| CLIP-004 | P0 | Clipboard loops MUST be detected by token/hash. | libs/clipboard | unverified |
| CLIP-005 | P0 | Clipboard sizes MUST be bounded. | libs/clipboard | unverified |
| CLIP-006 | P0 | Clipboard content MUST not be written to diagnostics. | libs/clipboard | unverified |
| CLIP-007 | P1 | Rich formats MUST be parsed in isolated, hardened components. | libs/clipboard | unverified |
| CLIP-008 | P1 | File transfer MUST expose provenance and confirmation. | libs/clipboard | unverified |
| AUD-001 | P0 | Default remote audio policy MUST follow focus. | libs/audio | unverified |
| AUD-002 | P0 | Background audio MUST be muted unless pinned. | libs/audio | unverified |
| AUD-003 | P0 | Controller lock MUST mute all remote audio. | libs/audio | unverified |
| AUD-004 | P0 | VNC audio MUST be reported unsupported without companion. | libs/audio | unverified |
| AUD-005 | P1 | Microphone redirection MUST be off by default and visibly indicated. | libs/audio | unverified |
| WOL-001 | P0 | Wake profiles MUST store MAC, interface/broadcast policy, and optional relay. | libs/wol | unverified |
| WOL-002 | P0 | A successful packet send MUST NOT be reported as a successful wake. | libs/wol | unverified |
| WOL-003 | P0 | Wake completion MUST be determined by bounded reachability probes. | libs/wol | unverified |
| WOL-004 | P0 | Remote routed-LAN wake MUST use an authenticated relay or explicit user network mechanism. | libs/wol | unverified |
| WOL-005 | P0 | Relay requests MUST include replay protection and rate limiting. | libs/wol | unverified |
| WOL-006 | P0 | The UI MUST explain hardware/firmware prerequisites. | libs/wol | unverified |
| NET-001 | P0 | Connection addresses MUST support ordered LAN/VPN/DNS candidates. | libs/network | unverified |
| NET-002 | P0 | ICMP MUST NOT be the sole reachability test. | libs/network | unverified |
| NET-003 | P0 | The product MUST recommend private LAN/VPN operation rather than port forwarding. | libs/network | unverified |
| NET-004 | P1 | Discovery MUST be opt-in, trusted-network-only, and rate-limited. | libs/network | unverified |
| PERF-001 | P0 | Network or decoder stalls MUST NOT block the shell UI thread. | libs/frame, libs/render, apps/core | unverified |
| PERF-002 | P0 | Input IPC MUST be separate from frame data and high priority. | libs/frame, libs/render, apps/core | unverified |
| PERF-003 | P0 | The shell MUST be able to drop obsolete frames. | libs/frame, libs/render, apps/core | unverified |
| PERF-004 | P0 | No frame queue may grow without a fixed bound. | libs/frame, libs/render, apps/core | unverified |
| PERF-005 | P0 | Background sessions MUST be throttled before the active session. | libs/frame, libs/render, apps/core | unverified |
| PERF-006 | P0 | The qualified P0 system MUST sustain the defined common developer workload. | libs/frame, libs/render, apps/core | unverified |
| PERF-007 | P0 | Eight-hour soak tests MUST show no unbounded memory growth. | libs/frame, libs/render, apps/core | unverified |
| PERF-008 | P0 | Worker crashes MUST be detected and recoverable. | libs/frame, libs/render, apps/core | unverified |
| PERF-009 | P1 | Native GPU sharing SHOULD reduce copies without removing fallback. | libs/frame, libs/render, apps/core | unverified |
| REL-001 | P0 | State-changing database operations MUST be transactional. | libs/storage, apps/core | unverified |
| REL-002 | P0 | Schema migration MUST be rollback-safe or backed up. | libs/storage, apps/core | unverified |
| REL-003 | P0 | Unexpected app termination MUST not corrupt workspace definitions. | libs/storage, apps/core | unverified |
| REL-004 | P0 | Core restart MUST reconstruct sessions and shell state safely. | libs/storage, apps/core | unverified |
| VDESK-001 | P1 | Where an endpoint exposes a supported provider, the product MUST allow the user to publish a named OS virtual desktop/workspace as an RWS screen surface. | libs/projection | unverified |
| VDESK-002 | P1 | Every descriptor MUST report Unsupported, ActiveOnly, Independent, or DedicatedVirtualOutput; the UI MUST explain the negotiated mode. | libs/projection | unverified |
| VDESK-003 | P1 | A projected desktop MUST participate in normal tile placement, overview, focus, fit, Stable Canvas, visibility, lock, clipboard, audio, and reconnect policies. | libs/projection | unverified |
| VDESK-004 | P1 | The source MUST be bound by a stable provider identity where available and MUST NOT be rebound solely by ordinal. | libs/projection | unverified |
| VDESK-005 | P1 | If source identity is missing or ambiguous, the projection MUST enter Unbound and MUST NOT fall back to the active desktop. | libs/projection | unverified |
| VDESK-006 | P1 | Active-only projection MUST require explicit activation, disclose physical-console impact, and MUST NOT claim simultaneous independent projection. | libs/projection | unverified |
| VDESK-007 | P1 | Independent projection MUST prove that input and rendered output remain scoped to the projected source while the physical console stays on another desktop. | libs/projection | unverified |
| VDESK-008 | P1 | Starting or stopping a projection MUST NOT implicitly create/delete endpoint desktops, close applications, log out the user, or change endpoint power state. | libs/projection | unverified |
| VDESK-009 | P1 | Virtual-desktop enumeration, projection/control, and virtual-output creation MUST be independent companion permission scopes. | libs/projection | unverified |
| VDESK-010 | P1 | Projection transport MUST reuse the normal RDP/RFB worker architecture or an authenticated companion-tunnelled RFB endpoint; it MUST NOT create an unauthenticated LAN VNC service. | libs/projection | unverified |
| VDESK-011 | P1 | Controller and endpoint lock events MUST shield projection pixels, disable input, and revoke or suspend capture according to policy. | libs/projection | unverified |
| VDESK-012 | P1 | Shipping platform adapters MUST use supported public APIs; undocumented Windows shell interfaces and private macOS Spaces/virtual-display APIs are prohibited without an approved exceptional ADR and compatibility/security programme. | libs/projection | unverified |
| VDESK-013 | P1 | Provider capability and source identity MUST be revalidated after endpoint reboot, compositor restart, desktop reorder, permission change, and product update. | libs/projection | unverified |
| VDESK-014 | P2 | Where a provider supports it, multiple inactive virtual desktops from one endpoint SHOULD be projectable and controllable simultaneously as distinct surfaces. | libs/projection | unverified |
