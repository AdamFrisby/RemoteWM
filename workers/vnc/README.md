# workers/vnc — in-house RFB 3.8 client

`engine/` is the sans-IO RFB engine (`remotewm::rfb`, ADR 0004), `worker/` the `remotewm-vnc-worker` process around it,
`testing/` the synthetic RFB server library used by the tests and by `tools/synthetic-rfb-server`, and
`rfb_dump.cpp` a diagnostic client (`remotewm-rfb-dump`). No GPL VNC code is used or copied.

## macOS Screen Sharing (agentless Mac, ADR 0011)

The worker talks to the VNC server built into macOS (System Settings › General › Sharing › Screen Sharing).
**None of this has been tested against a real Mac.** The tests run against `remotewm-synthetic-rfb-server --mac`,
which follows the same public descriptions as the client. A shared mistake would therefore not show up in the
tests. See the checklist below.

### Authentication

| Type | Name | Status |
|---|---|---|
| 30 | Diffie-Hellman Authentication (macOS account name + password) | implemented, **default** |
| 33 | Apple RSA (2048-bit RSA-wrapped AES key) | implemented, **opt-in** (`vnc.apple_auth=rsa`) |
| 35, 36 | Apple SRP variants | not implemented: no public description exists; never chosen |
| 2 | VNC Authentication ("VNC viewers may control screen with password") | as for any server |

- **Type 30** follows the rfbproto specification, section "Diffie-Hellman Authentication"
  (https://github.com/rfbproto/rfbproto). The server sends a generator, a key size, a prime and its public
  value. The client sends `AES-128-ECB(MD5(shared secret), user[64] ‖ pass[64])` followed by its own public
  value. Each 64-byte field is UTF-8, NUL-terminated and filled with random bytes. The shared secret is
  left-padded to the key size before hashing.
  The engine refuses groups below 1024 bits, degenerate parameters, and credentials longer than 63 bytes.
  It never truncates credentials.
- **Type 33** has no published specification. The wire format comes from public reverse-engineering notes
  (https://gist.github.com/barneygale/f5dfcb1dd87a0533aeb13bda798223f2; nothing was copied from it). The
  vncdotool issue https://github.com/sibson/vncdotool/issues/388 records that macOS 26 offers `[30, 33, 36, 35]`
  and that no client outside Apple has decoded 33 or 36.
  Type 33 is opt-in. If the format were wrong, every login would fail, and each failure could count against the
  account's failed-login lockout. When it is enabled, the engine prefers it to type 30. The engine also logs the
  server key's SHA-256 (`Capabilities::serverKeySha256`); the key is not pinned yet.
- **Preference:** VeNCrypt, then 33 (when enabled), then 30, then 2, then None.
- **Transport policy:** neither Apple scheme encrypts the session or authenticates the server. They only hide
  the password from a passive observer, and an active man-in-the-middle can still learn it. The engine therefore
  uses them only where plaintext VNC is allowed: on loopback, through a trusted tunnel, or on a profile with
  security level `ALLOW_UNENCRYPTED`. It never uses them when `require_encryption` is set. To cross an untrusted
  network, tunnel the connection (for example SSH to the Mac with port 5900 forwarded).
- **Credentials:** the worker asks for `CREDENTIAL_KIND_PASSWORD` (the account password, not a VNC password)
  and sends the profile username as `username_hint`. The account name comes from `ProvideCredential.username`
  when core sets it, otherwise from `Connect.username`. The secret arrives through the one-shot descriptor and is
  wiped after use. Without an account name, the login fails (`authentication_cancelled`) before anything is
  sent.

### Approval wait

macOS can hold a login until the person at the Mac approves it, or until its login window is ready. Once
the credentials are sent, the engine waits up to `SessionConfig::approvalTimeout` (120 s; protocol option
`vnc.approval_timeout_s`, 5–600) instead of the 15 s handshake timeout. After 3 s it reports
`ConnectionStateChanged{AUTHENTICATING, detail="waiting_for_remote_approval: …"}`. On timeout it fails with
`timeout` and a message that names the likely cause.

### Other macOS behaviour handled

- The `RFB 003.889` greeting is answered with 3.8.
- Encodings: the engine advertises Tight first. macOS is reported not to support Tight, so it should choose
  ZRLE, then Hextile, then Raw. Tight JPEG quality pseudo-encodings are ignored by servers without Tight.
- Pseudo-encodings: Cursor (macOS sends cursor shapes) and DesktopSize (a resolution change or an unplugged
  display resizes the surface). ExtendedDesktopSize is probably absent, so client-side resize falls back to
  local scaling.
- Unrequested server messages whose length is known are logged and skipped instead of ending the session:
  EndOfContinuousUpdates (150), ServerFence (248) and xvp (250). Apple's own messages are expected only after
  Apple-specific negotiation, which this client never does (unverified). A truly unknown message type still ends the session, because its
  length cannot be known.
- Clipboard: Latin-1 `ServerCutText`/`ClientCutText`. Extended (UTF-8) clipboard is used only if the server
  announces it, which macOS is not known to do.
- Keyboard: Command = `Super_L`/`Super_R` (0xFFEB/0xFFEC), Option = `Alt_L`/`Alt_R`, Control = `Control_L`.
  With the shell default (`swap_command_ctrl`, preset `mac-ctrl-cmd`), PC Ctrl+C arrives as `Super_L` + `c`.
  `tests/mac_keys_test.cpp` covers this from the modifier profile down to the encoder.

### Protocol options (profile `protocol_options`)

| Key | Values | Default |
|---|---|---|
| `vnc.apple_auth` | `dh` (type 30), `rsa` (33, then 30), `off` (never Apple auth) | `dh` |
| `vnc.approval_timeout_s` | 5–600 | 120 |

### Real-Mac checklist (not yet done)

Run `remotewm-rfb-dump <mac> 5900 --trusted-tunnel --user <account> --password-stdin --seconds 20 --out mac.ppm` on a
trusted LAN (add `--apple-auth rsa` for type 33). Then check each of the following:

1. The offered security types (log `rfb` at debug, or tcpdump) are `30, 33, 36, 35` (plus 2 with "VNC viewers
   may control screen with password" on). Type 30 logs in with a local admin and with a standard account.
2. Type 30 DH parameters: generator 2 and key size 128 (1024-bit). A smaller group is refused by design.
3. A wrong password fails with `authentication_failed`, and the Mac's failed-login counter behaves as expected.
4. Type 33 with `--apple-auth rsa`: the key packet parses (`apple_rsa_host_key_sha256=` printed), the login
   succeeds, the 4-byte zero acknowledgement arrives before SecurityResult, and the key fingerprint stays the
   same across connections (needed for future pinning).
5. Non-ASCII account names and passwords (UTF-8) log in.
6. Another user logged in at the console: the "waiting for approval" notice appears, approval leads to
   Running, a decline leads to `authentication_failed` or a closed connection, and no answer leads to `timeout`.
7. Login window and locked screen: Running, and the picture shows the login window.
8. Encoding chosen (`stats:` line): ZRLE expected; no Tight. Picture colours are correct (BGRX canonical format).
9. Cursor shape updates, and changing the Mac's resolution or unplugging a display resizes the surface.
10. Keys: Command+C/V/Tab/Space, Option for accented characters, F-keys, and arrows with Command/Option.
    Check `Super_L` = Command. If not, check whether `Meta_L` (0xFFE7) is what macOS expects.
11. Clipboard both ways with Latin-1 text; non-Latin-1 text becomes `?`.
12. A server message the engine does not know: the session must not die. If one appears, capture its type and
    length.
13. "Allow access for: Only these users" excluding the account: a clear refusal.
