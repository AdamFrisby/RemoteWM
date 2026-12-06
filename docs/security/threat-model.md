# Threat model

Source: design 32 (assets 32.1, threats 32.2, network 32.3, sandboxing 32.4, coding rules 32.5, audit 32.6).

## Trust boundaries

Controller user session (shell, core, vault) -> per-session workers (untrusted-input parsers) -> remote endpoints and
network (hostile). Companion/relay is a separate authenticated trust domain.

## Threats and mitigations

| Threat | Example | Mitigation | Requirements |
|---|---|---|---|
| Endpoint impersonation | DNS spoof, changed RDP certificate | Pin identity; block on change | AUTH-010, AUTH-011, SES-006 |
| Credential theft from worker | Parser exploit reads passwords | Worker per session; one-shot least-privilege secret | AUTH-005, AUTH-006 |
| Protocol memory corruption | Malformed RFB rectangle | Sandbox, bounds checks, fuzzing | VNC-008, VNC-012, AUTH-014 |
| Public service exposure | VNC port forwarded | VPN-first guidance, insecure-mode warnings | AUTH-012, NET-003 |
| Wrong-target input | Command typed into production | Deterministic focus, target marker, key release | INP-004, INP-005, DISP-013 |
| Clipboard exfiltration | Work secret pasted to personal host | Trust-zone policy, explicit crossing | CLIP-002, CLIP-003 |
| Stale-frame deception | Offline console appears live | Freshness state, stale overlay | DISP-012 |
| Relay abuse | Attacker wakes arbitrary LAN hosts | mTLS, allow-list, nonce, rate limit | WOL-005 |
| Controller theft | Laptop holds passwords | OS-sealed vault, optional passphrase | AUTH-002 |
| Compromised controller | Malware drives endpoints | Not fully preventable; minimise privilege, audit | - |
| Malicious update | Supply-chain compromise | Signed updates, dependency controls, SBOM | - |
| Diagnostic leakage | Logs include secrets | Structured redaction | AUTH-004, AUTH-013, CLIP-006 |
| Dual controller contention | Two controllers send input | Soft lease/handoff | SES-014 |
| Lock-screen leakage | Pixels visible while locked | Immediate Shielded state | SES-008, SES-009 |
| Hidden-workspace exposure | Projection captures wrong desktop | Stable identity, no fallback, shield on ambiguity | VDESK-004, VDESK-005 |
| Projection control crossover | Input reaches the physical console | One input owner, isolation tests | VDESK-007 |

### Agentless endpoints (ADR 0011)

- **macOS Screen Sharing (Apple auth, RFB types 30 / 33)** protects the account password against passive
  eavesdropping only; the screen and keystrokes travel unencrypted. The VNC worker therefore allows it off loopback /
  a companion tunnel only for profiles at `SECURITY_LEVEL_ALLOW_UNENCRYPTED` (an explicit per-endpoint opt-in,
  CLI `--allow-unencrypted`, shell "Allow unencrypted (Mac / trusted LAN)"). Use it on trusted networks or through
  a tunnel.
- **RDP RemoteApp (RAIL)**: window orders, titles, icons and application ids from the server are hostile input
  (bounded window count, rects, titles, icon sizes; malformed orders change nothing). Programs are launched only
  from the user's own pinned list (`ConnectionProfile.remote_apps`), with fields validated (no quotes in a path,
  alias charset, no control characters) and arguments quoted by core into one Windows command line
  (CommandLineToArgvW rules): no shell string is ever built from user input.

## Secure coding rules

Untrusted network input; checked arithmetic; max framebuffer, clipboard and message sizes; no remote text in format
strings; no unsafe deserialisation; dependency lock and SBOM; secret zeroisation; no crash dumps from secret-bearing
processes; certificate errors never auto-accepted after first trust.

Residual risk and status of each mitigation are tracked in `docs/testing/traceability.md`.
