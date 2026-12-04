# Local test endpoints (real RDP / VNC servers in Docker)

Reproducible remote desktops for integration tests, worker development and demos. Everything runs in
containers from one small image (`rws-endpoints`, Ubuntu 26.04; independent of `rws-dev`), needs no sudo
(only docker group membership) and publishes ports on **127.0.0.1 only**.

    scripts/endpoints.sh up            # build image, start all, wait for ports, print the table
    scripts/endpoints.sh status        # container state + table
    scripts/endpoints.sh verify        # real client checks + screenshots into build/endpoints/
    scripts/endpoints.sh logs <name>   # e.g. logs rdp-xrdp
    scripts/endpoints.sh restart [name]
    scripts/endpoints.sh down

| Name | Protocol | Host:port | User / password | Security | Desktop | Root colour | Label |
|---|---|---|---|---|---|---|---|
| `vnc-linux` | VNC (RFB 3.8, TigerVNC Xvnc) | 127.0.0.1:15901 | – / `rwstest1` | VncAuth | 1920x1080, resizable (SetDesktopSize) | `#1f4e79` blue | LINUX-A (VNC) |
| `vnc-tls` | VNC (TigerVNC Xvnc) | 127.0.0.1:15902 | – / `rwstest1` | VeNCrypt only: `X509Vnc` (self-signed cert) and `TLSVnc` (anonymous TLS) | 1920x1080, resizable | `#5b2a86` purple | LINUX-B (VNC/TLS) |
| `vnc-none` | VNC (TigerVNC Xvnc) | 127.0.0.1:15903 | none | None | 1280x800, resizable | `#2e6b34` green | LAB (VNC none) |
| `rdp-xrdp` | RDP (xrdp 0.10 + sesman, Xvnc backend) | 127.0.0.1:13389 | `rws` / `rwstest1` | TLS (`security_layer=tls`, self-signed cert generated at start); **no NLA** | size chosen by client; one session per user, reconnects resume it | `#8a3b12` orange-brown | LINUX-C (RDP) |
| `rdp-shadow` | RDP (`freerdp-shadow-cli` 3.x sharing an Xvfb display) | 127.0.0.1:13390 | `rws` / `rwstest1` | **NLA (CredSSP/NTLM)** against a SAM file; TLS-only clients are refused | fixed 1600x900 (server-dictated) | `#0f6a6a` teal | LINUX-D (RDP shadow) |

Every desktop runs openbox with: a large label window showing the endpoint label, the wall clock and a
counter that ticks every second (liveness), `xclock` with a second hand, `xeyes` (follows the pointer —
handy for input tests) and a green-on-black shell xterm (keyboard tests).

### Seamless window agents (ADR 0009)

`vnc-linux`, `vnc-tls`, `vnc-none` and `rdp-shadow` also run `rws-seamless-agent` against their desktop, so
clients get a real window list (label xterm, shell xterm, `xclock`, `xeyes` under openbox):

| Endpoint | Seamless agent (host) | Inside `rws-endpoints` network |
|---|---|---|
| `vnc-linux` | 127.0.0.1:15951 | `vnc-linux:5950` |
| `vnc-tls` | 127.0.0.1:15952 | `vnc-tls:5950` |
| `vnc-none` | 127.0.0.1:15953 | `vnc-none:5950` |
| `rdp-shadow` | 127.0.0.1:15960 | `rdp-shadow:5950` |
| `rdp-xrdp` | none (the X display is created per login by sesman) | – |

The agent binary is not baked into the image: `build/seamless/bin` (override with `RWS_SEAMLESS_BIN`) is
bind-mounted read-only at `/opt/rws-seamless`. Build it first, then (re)start the endpoints:

    scripts/dev.sh cmake -S . -B build/seamless -G Ninja -DRWS_MODULES="libs/base;libs/seamless;tools"
    scripts/dev.sh cmake --build build/seamless --target rws-seamless-agent

Without the binary the endpoints start normally and `verify` skips the seamless checks. The agent binds
container loopback (`127.0.0.1:5951`) and has no option to listen elsewhere; `seamless-forward.py`
(test fixture only) relays container port 5950 to it, and compose publishes that on host 127.0.0.1 only.
The agent is unauthenticated and serves one client at a time: a second client waits until the first disconnects.
`xclock`/`xeyes` refuse input focus (WM_HINTS), so a `focus` request raises them but they never report `focused`.

From inside another container (e.g. `RWS_DOCKER_ARGS="--network rws-endpoints" scripts/dev.sh ...`) the
endpoints are reachable by service name on their native ports: `vnc-linux:5901`, `vnc-tls:5901`,
`vnc-none:5901`, `rdp-xrdp:3389`, `rdp-shadow:3389`. With `--network host` use the 127.0.0.1 ports above.

Certificates are regenerated whenever a container is (re)created, so pin nothing across `down`/`up`.
The current `vnc-tls` certificate can be read with
`docker exec rws-endpoints-vnc-tls-1 cat /shared/vnc-tls-cert.pem`.

## Verification (`scripts/endpoints.sh verify`)

- `verify/vnc_check.py` — stdlib-only RFB 3.8 client run on the host (pure-python DES for VncAuth,
  VeNCrypt 0.2 via `ssl`). Checks negotiated security, ServerInit size and name, fetches a full Raw
  framebuffer, checks the dominant colour, re-fetches after 2 s and requires a change, writes a PNG.
  Also checks that a wrong password is rejected.
- `verify/seamless_check.py` — stdlib-only seamless-agent client on the host: checks `hello`, the snapshot's
  window titles, and that `focus`+`raise` of an unfocused xterm is confirmed by a `window_changed`.
- `verify/rdp_probe.py` — stdlib-only X.224 negotiation + TLS handshake from the host; reports which
  security protocol the server selects.
- `verify/rdp_login.sh` — runs `xfreerdp3` inside the endpoint image (`--network host`) under Xvfb,
  logs in, screenshots the client with `xwd`, checks the expected desktop colour is on screen and
  that the picture changes within ~2 s. A wrong password against `rdp-shadow` must fail.

Screenshots land in `build/endpoints/*.png` (override with `RWS_ENDPOINTS_OUT`).

## Files

- `Dockerfile`, `docker-compose.yml` — one image, one service per endpoint (`command:` = mode).
- `entrypoint.sh <mode>` — starts the server(s) for a mode; `desktop.sh <colour> <label>` — the desktop.
- `seamless-forward.py` — test-only TCP relay for the loopback-bound seamless agent (see above).
- `xrdp-config.py` — rewrites the distro `xrdp.ini`/`sesman.ini` (TLS only, single auto-selected Xvnc
  session type so client-supplied credentials log straight in, no syslog).

## Adding an endpoint

1. Add a `case` branch in `entrypoint.sh` (reuse `run_xvnc <geometry> <colour> <label> <Xvnc args...>`
   for VNC variants) with a new colour and label.
2. Add a service in `docker-compose.yml` with a free `127.0.0.1:<port>` mapping.
3. Add a row to `ENDPOINTS` and a check in `verify()` in `scripts/endpoints.sh`, and to the table above.

## Known limitations

- `rdp-xrdp` does not offer NLA (xrdp has no CredSSP server); credentials are checked by sesman/PAM after
  the TLS connection. With wrong credentials xrdp shows its own login screen rather than failing the
  connection. Use `rdp-shadow` for NLA and for hard authentication failures.
- `rdp-xrdp` is not Windows: no RemoteApp/RAIL shell, no RDPGFX H.264; the backend is Xvnc via `libvnc.so`
  (dynamic resize works through a session resize, audio is not configured). xorgxrdp is not installed.
- `rdp-shadow` mirrors one fixed-size display (no client-driven resize, single shared session, all
  clients see and control the same desktop). Xvfb runs with Composite disabled so the root colour is captured.
- `vnc-tls` uses a self-signed certificate (CN `vnc-tls.rws.test`, SAN `localhost`, `127.0.0.1`, `vnc-tls`);
  clients must trust-on-first-use or load the exported PEM. Plain VncAuth/None are refused on that port.
- Xvnc blacklisting of repeated failed logins is effectively disabled (`-BlacklistThreshold=1000000`),
  because port probes would otherwise lock clients out. Do not use it to test server-side lockout.
- These are test fixtures with a published password: ports are bound to loopback only; keep it that way.
- State (open windows, shell history) persists until the container is recreated; `restart <name>` resets it.
- No Windows, macOS (ARD) or UltraVNC/RealVNC-specific endpoints; no IPv6 listeners.
