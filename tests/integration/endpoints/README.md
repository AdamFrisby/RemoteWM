# Local test endpoints (real RDP / VNC servers in Docker)

Reproducible remote desktops for integration tests, worker development and demos. Everything runs in
containers from one small image (`remotewm-endpoints`, Ubuntu 26.04; independent of `remotewm-dev`), needs no sudo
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

`vnc-linux`, `vnc-tls`, `vnc-none` and `rdp-shadow` also run `remotewm-seamless-agent` (protocol v1 to v4) against
their desktop, so clients get a real window list (label xterm, shell xterm, `xclock`, `xeyes` under openbox)
and, when they negotiate protocol v2, **per-window pixel streams** (`PerWindowCapture`: XComposite + XDamage +
MIT-SHM + XFixes cursor) and **input injection** (XTEST). All four X servers (three Xvnc, one Xvfb) have
Composite, DAMAGE, XFIXES, XTEST and MIT-SHM enabled; `verify` checks that.

| Endpoint | Seamless agent (host) | Inside `remotewm-endpoints` network |
|---|---|---|
| `vnc-linux` | 127.0.0.1:15951 | `vnc-linux:5950` |
| `vnc-tls` | 127.0.0.1:15952 | `vnc-tls:5950` |
| `vnc-none` | 127.0.0.1:15953 | `vnc-none:5950` |
| `rdp-shadow` | 127.0.0.1:15960 | `rdp-shadow:5950` |
| `rdp-xrdp` | none (the X display is created per login by sesman) | – |

The agent binary is not baked into the image: `build/seamless/bin` (override with `REMOTEWM_SEAMLESS_BIN`) is
bind-mounted read-only at `/opt/remotewm-seamless`; the image only carries its runtime libraries (libxcb-composite0,
-damage0, -xfixes0, -shm0, -xtest0, zlib1g). Build it first (at the real path of the build tree), then
(re)create the endpoints:

    scripts/dev.sh cmake -S . -B /mnt/data/RemoteWM/build/seamless -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DREMOTEWM_MODULES="libs/base;libs/frame;libs/seamless;tools"
    scripts/dev.sh cmake --build /mnt/data/RemoteWM/build/seamless --target remotewm-seamless-agent
    scripts/endpoints.sh up        # rebuilds the image if needed and recreates changed containers

After rebuilding only the agent, `scripts/endpoints.sh restart` is enough (the agent loop re-executes the
mounted binary). If `build/seamless` itself was deleted and recreated, the bind mount is stale
(`docker exec remotewm-endpoints-vnc-linux-1 ls /opt/remotewm-seamless` is empty): recreate with
`docker compose -f tests/integration/endpoints/docker-compose.yml up -d --force-recreate`.

Without the binary the endpoints start normally and `verify` skips the seamless checks. The agent binds
container loopback (`127.0.0.1:5951`) and has no option to listen elsewhere; `seamless-forward.py`
(test fixture only) relays container port 5950 to it, and compose publishes that on host 127.0.0.1 only.
The agent is unauthenticated and serves up to four controllers at once, each with its own streams; one of
them owns input injection (the first that asks), the others are observers until it disconnects. So a test tool
can connect while a demo `remotewm-core` is connected; it gets hello, snapshot and frames, and `"input":false` with a
reason in its `hello_ack`. A fifth connection gets a hello with `"error":"busy"` and is closed.
A v1 controller keeps working against these agents (the hello line is still `"version":1`); v2 features start
only after the controller's own `hello` request. For a private agent instance on the same desktop (what `verify`
uses when all four slots are taken): `docker exec -i -u rws -e DISPLAY=:1 remotewm-endpoints-vnc-linux-1 /opt/remotewm-seamless/remotewm-seamless-agent --stdio`.
Input injected through an agent really types/clicks in that shared test desktop.
`xclock`/`xeyes` refuse input focus (WM_HINTS), so a `focus` request raises them but they never report `focused`.

#### Protocol v3 (ADR 0010, desktop mode)

A controller that sends the v3 hello with a client identity gets multi-client input (every v3 client may type
and click; the agent attributes the remote focus to the client that caused it), presence, window metadata and
icons, shared maximise/restore/resize, host statistics and the launcher catalogue. The image carries a handful
of launchable desktop entries so `list_apps` / `launch` have something real to show:

| Desktop entry id | Starts | Icon |
|---|---|---|
| `debian-xterm.desktop`, `debian-uxterm.desktop` | `xterm` / `uxterm` (from the xterm package) | 48 px PNG (passed through) |
| `remotewm-shell.desktop` | `xterm -title "launched shell" ...` (quoted argument, `%F` field code) | 48 px PNG |
| `remotewm-xclock.desktop`, `remotewm-xeyes.desktop` | `xclock -update 1`, `xeyes` | 48 px PNG |
| `remotewm-xcalc.desktop` | `xcalc` | 128 px PNG (the agent scales it to 64 px ARGB) |
| `display-im7.q16.desktop`, `xfreerdp.desktop` | package-provided (ImageMagick viewer; xfreerdp in an xterm) | as installed |

The `remotewm-*.desktop` files live in `applications/` here and are copied to `/usr/share/applications`; their icons
are drawn with ImageMagick at image build time. Launching by id starts the program as user `rws` on the shared
test desktop, where it stays until it is closed or the endpoint is restarted.

    python3 tests/integration/endpoints/verify/seamless_v3_check.py 127.0.0.1 15951 \
        --expect-app debian-xterm.desktop --expect-app remotewm-xclock.desktop --expect-app remotewm-xcalc.desktop
    # add: --launch remotewm-xcalc.desktop --launch-class XCalc   (really opens a calculator on that desktop)

checks the v3 handshake, presence, window metadata, the catalogue and its icons, refusal of unknown ids,
host statistics and a window icon. `scripts/endpoints.sh verify` runs it (without `--launch`) for every agent,
after the v2 checks, which must stay green against a v3 agent; it needs one free controller slot. v2 controllers keep exclusive input among themselves,
exactly as described above, while v3 clients inject alongside.

#### Protocol v4 (ADR 0012, file drag and drop)

An agent built from this tree also offers v4: file transfers on a dedicated transfer connection, drop injection
(XDND source) and drag-out (XDND target). The image carries `libfuse3-4` and `fuse3` because the agent links
libfuse3 for lazy drops; the endpoint containers have no `/dev/fuse`, so they report no `lazy_tree` and stage
dropped files completely before dropping. The sample X11 apps are not XDND-aware, so a drop onto them is refused
(`no_drop_target`) — real drop targets are exercised by the Xvfb integration tests with Qt peers.

    python3 tests/integration/endpoints/verify/seamless_v4_check.py 127.0.0.1 15951 --exec remotewm-endpoints-vnc-linux-1

checks the v4 handshake, a transfer connection, a two-file nested transfer pulled and verified by the agent (with
`--exec`: byte-exact under `~remotewm/.cache/remotewm-host/drops/<id>/files`, files 0644 in a 0700 directory), the refused
drop, `drag_out` without a drag (`no_drag`), and a cancelled transfer whose staging is removed. It needs one free
controller slot (the transfer connection itself does not take one).

From inside another container (e.g. `REMOTEWM_DOCKER_ARGS="--network remotewm-endpoints" scripts/dev.sh ...`) the
endpoints are reachable by service name on their native ports: `vnc-linux:5901`, `vnc-tls:5901`,
`vnc-none:5901`, `rdp-xrdp:3389`, `rdp-shadow:3389`. With `--network host` use the 127.0.0.1 ports above.

Certificates are regenerated whenever a container is (re)created, so pin nothing across `down`/`up`.
The current `vnc-tls` certificate can be read with
`docker exec remotewm-endpoints-vnc-tls-1 cat /shared/vnc-tls-cert.pem`.

## Verification (`scripts/endpoints.sh verify`)

- `verify/vnc_check.py` — stdlib-only RFB 3.8 client run on the host (pure-python DES for VncAuth,
  VeNCrypt 0.2 via `ssl`). Checks negotiated security, ServerInit size and name, fetches a full Raw
  framebuffer, checks the dominant colour, re-fetches after 2 s and requires a change, writes a PNG.
  Also checks that a wrong password is rejected.
- `verify/seamless_check.py` — stdlib-only seamless-agent client on the host: checks `hello` (v1 form,
  `max_version` >= 2, caps `per_window_pixels` + `input`), the snapshot's window titles, and that `focus`+`raise`
  of an unfocused xterm is confirmed by a `window_changed`. Then it negotiates protocol v2 and checks the binary
  frame channel with its own strict parser: every mapped window delivers a complete keyframe whose rects decode
  (zlib) to exactly the window's size, the label window's own stream is dominated by the endpoint colour and
  delivers a delta within seconds (it ticks), `sync` flow control is answered, and a `set_tier` plus a harmless
  `pointer` move are acknowledged (as an input observer the pointer request must be refused with
  `not_input_owner`). Then: `xeyes` (static) is paused and raised again and must be resent in full without a
  refresh request, and a second controller connects while the first stays up and must get hello, snapshot,
  keyframes of every window and an explicit "input is owned by another controller". If the agent refuses the
  connection (all slots taken) the checks run through `docker exec ... --stdio` and the OK line says so. `verify` also checks the X extensions per endpoint.
- `verify/rdp_probe.py` — stdlib-only X.224 negotiation + TLS handshake from the host; reports which
  security protocol the server selects.
- `verify/rdp_login.sh` — runs `xfreerdp3` inside the endpoint image (`--network host`) under Xvfb,
  logs in, screenshots the client with `xwd`, checks the expected desktop colour is on screen and
  that the picture changes within ~2 s. A wrong password against `rdp-shadow` must fail.

Screenshots land in `build/endpoints/*.png` (override with `REMOTEWM_ENDPOINTS_OUT`).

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
  clients see and control the same desktop). Its Xvfb used to run with `-extension Composite`; Composite is now
  enabled (the agent's per-window capture needs it) and the shadow server still captures the root colour, also
  while windows are redirected (checked by `verify`). `REMOTEWM_SHADOW_XVFB_ARGS` adds Xvfb arguments if a FreeRDP
  version needs the old behaviour; the agent then reports why per-window capture is unavailable and clients stay
  `RegionCarved`.
- `rdp-xrdp` has no seamless agent, so no per-window capture (its X display only exists per login).
- `vnc-tls` uses a self-signed certificate (CN `vnc-tls.remotewm.test`, SAN `localhost`, `127.0.0.1`, `vnc-tls`);
  clients must trust-on-first-use or load the exported PEM. Plain VncAuth/None are refused on that port.
- Xvnc blacklisting of repeated failed logins is effectively disabled (`-BlacklistThreshold=1000000`),
  because port probes would otherwise lock clients out. Do not use it to test server-side lockout.
- These are test fixtures with a published password: ports are bound to loopback only; keep it that way.
- State (open windows, shell history) persists until the container is recreated; `restart <name>` resets it.
- No Windows, macOS (ARD) or UltraVNC/RealVNC-specific endpoints; no IPv6 listeners.
