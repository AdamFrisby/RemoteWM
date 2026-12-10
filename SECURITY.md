# Security policy

## Report a vulnerability

Use **Report a vulnerability** on the repository's Security tab, or contact the maintainer privately.
Please keep vulnerability reports out of public issues and pull requests.
[GitHub private reporting](https://github.com/AdamFrisby/RemoteWM/security/advisories/new)

Include the affected commit or version, controller and endpoint platforms, connection type, and enough
detail to investigate. Remove credentials and private session content from any diagnostic attachments.

## Deployment

- Run RemoteWM on a trusted LAN or a user-managed VPN. Keep RDP and VNC off the public internet.
- Use RDP profiles that require NLA/TLS. Check changed endpoint identities before accepting them.
- Use an encrypted tunnel for legacy VNC authentication. Reserve the unencrypted override for isolated
  development environments.
- Grant only the companion permissions you need. Remote desktop access allows the controller to see and
  interact with the endpoint. Remote unlock requires its own permission.

See the [threat model](docs/security/threat-model.md) for trust boundaries and the
[security review notes](docs/security/review-2026-12-05.md) for known gaps and review scope.

## Development

Validate and bound network and IPC inputs, use checked arithmetic, and keep credentials, clipboard
contents and keystrokes out of logs. Use the vault and one-shot credential delivery for worker credentials.
Dependencies are recorded in [the manifest](third_party/manifest.lock). Generate an SBOM with
`scripts/gen-sbom.sh build/sbom.spdx.json`.
