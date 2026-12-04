# Security policy

## Reporting a vulnerability

Please report privately via GitHub Security Advisories on `github.com/AdamFrisby/RemoteWM` ("Report a vulnerability"),
or contact the maintainer directly. Do not open public issues for vulnerabilities. Expect an acknowledgement within a
few days; this is an early-stage project with no formal SLA.

## Threat model summary

Full version: [docs/security/threat-model.md](docs/security/threat-model.md). Key assets are endpoint credentials, the
vault key, remote session content and input authority. Main threats: endpoint impersonation, protocol memory
corruption in workers, credential theft, wrong-target input, clipboard exfiltration, stale-frame deception, relay
abuse, supply-chain compromise, and diagnostic leakage. A fully compromised controller is not completely preventable.

## Network policy

- Use a LAN or a user-managed VPN (WireGuard-class). Do not expose RDP or VNC to the public internet; do not port-forward.
- RDP requires NLA/TLS per profile policy. Changed peer identity blocks the connection until the user acts; there is no
  "ignore certificate" switch.
- Legacy VNC authentication is only permitted through an encrypted tunnel (or an explicit unsafe development mode).
- Wake-on-LAN across routed networks uses an authenticated relay with replay protection and rate limiting.

## Secure development rules

All network and IPC input is hostile: bounded sizes, checked arithmetic, no secrets in logs, zeroised secret buffers,
credentials only via the vault and one-shot IPC. Dependencies are listed in `third_party/manifest.lock` and an SBOM is
generated with `scripts/gen-sbom.sh`.
