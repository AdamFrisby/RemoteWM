# ADR 0008: Virtual desktop projection

Status: Proposed (P1; feasibility spike M0.8 pending)

## Context

Users may want an endpoint's OS virtual desktop/workspace as a RemoteWM screen surface (design 8.13, 9.7, 11.10, 49.13/49.14; VDESK-001..014). Platform APIs are uneven, and a wrong binding would expose the wrong workspace.

## Decision

Model projection through a provider capability reporting Unsupported, ActiveOnly, Independent or DedicatedVirtualOutput. Bind by stable provider identity; on missing/ambiguous identity enter Unbound and never fall back to the active desktop. Enumeration, projection/control and virtual-output creation are independent companion permission scopes. Transport reuses the normal RDP/RFB worker architecture or an authenticated companion-tunnelled RFB endpoint, never an unauthenticated LAN VNC service. Only supported public platform APIs are used. The first shipping provider and transport remain open (design 50.12, 50.13).

## Consequences

- Projected desktops reuse tiles, focus, lock shielding, clipboard and audio policy.
- Capability honesty: the UI must explain the negotiated mode.
- Requires the companion and conformance tests proving input/output isolation (VDESK-007).
