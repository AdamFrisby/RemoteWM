# ADR 0007: Local-first networking

Status: Accepted (implementation in progress)

## Context

The product must not require a vendor cloud account (PROD-005) and must not push users towards exposing RDP/VNC publicly (AUTH-012, NET-003; design 32.3).

## Decision

Operate over LAN or a user-managed VPN/WireGuard-class overlay; no bundled VPN in P0. Connection addresses are ordered LAN/VPN/DNS candidates (NET-001); reachability uses bounded probes, never ICMP alone (NET-002, WOL-003). Routed-LAN wake uses an authenticated relay (mTLS or Noise, allow-list, nonce, rate limit) or a user-provided mechanism (WOL-004/005). RDP requires NLA/TLS per profile; VNC requires encrypted transport. Cloud sync and services are optional and non-essential (design 50.9, 50.10 remain open).

## Consequences

- Core functionality works offline of any vendor service.
- Remote use depends on the user's VPN; documentation must say so.
- The relay is a security-sensitive component and needs replay and rate-limit tests.
