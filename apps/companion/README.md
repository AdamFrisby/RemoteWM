# rws-companion — minimum relay companion

Implements design §8.11–8.12, §18.3, §31.2–31.4 and Epic 2.6: an always-on agent on the
sleeping endpoints' Layer-2 network that emits Wake-on-LAN magic packets after an
authenticated request from an enrolled controller. It is **not** an RDP/VNC proxy and it
forwards no arbitrary packets: a request can only name a MAC; addresses, ports and payload
are fixed by the relay's own configuration, and the MAC must be on the allow-list.

## Targets

| Target | What |
|---|---|
| `rws-companion` | the relay executable |
| `rws::companion_client` | Qt-free controller client (`rws/companion_client/client.h`): `enrol()`, `wake(mac)`, `health()`, `requestScope()` |
| `rws_companion_proto` | wire messages (`proto/companion.proto`) |
| `rws_companion_state_proto` | on-disk config/state formats (`proto/companion_state.proto`, proto3 JSON) |
| `rws_companion_common`, `rws_companion_server` | internal: TLS/framing helpers, relay logic (linked by the tests) |

No Qt is used anywhere (the module map allows QtCore/QtNetwork here; it was not needed).

## Cryptographic design and why

**Choice: TLS 1.3 (OpenSSL) with mutually pinned self-signed Ed25519 certificates.**
The alternative on the table was libsodium `crypto_kx` + `secretstream`.

- TLS 1.3 mutual authentication is a complete, reviewed protocol: handshake, key schedule,
  forward secrecy, record layer, transcript binding. With `crypto_kx` we would have had to
  design our own handshake to get forward secrecy *and* mutual static-key authentication
  (static–static `crypto_kx` alone has no forward secrecy) — exactly the kind of bespoke
  composition the brief forbids.
- OpenSSL is already a dependency of the product (FreeRDP); no new library is introduced.
- There is no CA and no hostname check. Each device generates one self-signed certificate at
  first use; trust is the SHA-256 fingerprint of the peer's DER certificate, pinned at
  enrolment (§31.2 steps 4–5). The verify callback accepts any chain and **both** sides
  compare the peer fingerprint with their pin before any request is processed; a mismatch
  fails closed (`ErrorCode::IdentityMismatch` on the controller, `STATUS_UNAUTHENTICATED` on
  the relay). TLS 1.3 only, session tickets/resumption disabled, one short-lived connection
  per call.

**Enrolment (§31.2).** `rws-companion enrol-code` prints a one-time 128-bit code (the
"code/QR or local command" step) and stores only `SHA-256("rws-companion-enrol-v1" || code)`.
The controller connects over TLS (neither side pinned yet) and both sides prove knowledge
of the code *bound to this TLS channel*:

    proof(role) = HMAC-SHA256(key = SHA-256("rws-companion-enrol-v1" || code),
                              role || TLS-Exporter("EXPORTER-rws-companion-enrol", 32))

The controller sends `proof("client")`; the relay answers `proof("server")`. A man in the
middle terminates two different TLS sessions with two different exporter values (RFC 8446
§7.5 / RFC 5705), so it can produce neither proof without the code, and the code has too much
entropy to brute-force offline. Only after its proof verifies does each side pin the other's
certificate. Codes are single-use, expire (default 10 min), and are invalidated after 5
failed attempts. The scopes are chosen by the relay operator when the code is created
(default: `health` only, per §31.3) and stored with the controller's pin.

**Wake request (§18.3).** Over the pinned mTLS channel the controller sends
`{mac, endpoint_id, nonce(16), issued_at, expires_at}`. The relay checks, in order:
enrolled certificate → `relay.wake` scope → timestamp inside the freshness window
(default ±30 s, short expiry) → nonce not seen before (remembered until it can no longer be
accepted) → MAC on the allow-list → rate limit (sliding 60 s window, per controller and
global) → emit. TLS already prevents on-path replay; the nonce/expiry layer additionally
covers a compromised or buggy client stack and satisfies WOL-005 independently of transport.

**What a successful wake call means.** `WakeResponse`/`WakeEmission` report *packet
emission* only. It is never evidence the endpoint woke (WOL-002, §49.1); the controller must
follow up with bounded TCP probes (`rws::network`).

## Scopes (§31.3)

All eleven scopes exist in the protocol. Only `health` and `relay.wake` are implemented.
Every other scope answers `STATUS_UNSUPPORTED` (`ErrorCode::Unsupported`) and cannot be
granted by `enrol-code` — success is never faked.

## Usage

    rws-companion example-config > ~/.config/rws-companion/config.json   # then edit allowed_endpoints
    rws-companion check-config
    rws-companion run                                   # foreground; see packaging/rws-companion.service
    rws-companion enrol-code --scopes health,relay.wake [--ttl 600]
    rws-companion list-controllers
    rws-companion revoke <fingerprint-prefix>
    rws-companion fingerprint
    (all commands: --config PATH, --state-dir DIR)

- Config: `$XDG_CONFIG_HOME/rws-companion/config.json` (default `~/.config/...`). Unknown keys
  are rejected. Without a config no MAC is approved and every wake is rejected.
- State: `$XDG_STATE_HOME/rws-companion/` (default `~/.local/state/...`, mode 0700):
  `cert.pem`, `key.pem` (0600), `companion_id`, `controllers.json`,
  `pending_enrolments.json`, `audit.log`. `enrol-code`/`revoke` take effect on the running
  relay immediately (state is re-read per request under `flock`).
- Audit (§32.6): one JSON line per request in `audit.log` and on stderr via `rws::log` —
  timestamp, peer address, controller fingerprint prefix and name, operation, result, MAC,
  endpoint id, packet counts. Never codes, proofs, nonces or keys.
- Default port: TCP 47810. Run it on a LAN or WireGuard-class overlay; do not port-forward it
  to the internet (§32.3).

## Known gaps

- Linux only; IPv4 only for both the listener and wake emission.
- The freshness window assumes roughly synchronised clocks (`health()` returns the relay
  clock so the controller can diagnose skew).
- The replay cache and rate-limit counters are in memory: a relay restart forgets nonces
  (a captured request could then only be replayed inside its short expiry, and only by a
  holder of the controller's private key, since transport is mTLS).
- The private key is a 0600 file, not sealed in an OS keystore.
- No certificate rotation flow: re-enrol to change identity.
- The systemd unit is a user-unit template (`@RWS_BINDIR@` placeholder); no installer
  integration and no system-service variant yet. Binding UDP ports 9/7 as a *sender* needs
  no privileges.
- Windows/macOS service packaging (§31.5) and every non-wake companion capability (§8.12)
  are not implemented.
