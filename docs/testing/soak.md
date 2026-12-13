# Soak / robustness runs

`scripts/soak.sh` (driver `tests/soak/soak.py`) runs a RemoteWM controller for hours against endpoints it starts
itself, injects faults on a schedule and records what it takes to recover and whether anything grows.

    scripts/soak.sh [--hours 2] [--fault-interval 240] [--bin DIR] [--out DIR] [--no-shell] [--keep]

## What it runs

- **Controller**: an isolated `remotewm-core` (own data dir, runtime dir, `--vault-sealer insecure-dev-file`: test
  credentials only) and an offscreen `remotewm-shell --mode tiles --script -` subscribed to it (frame rings, input
  path, state reports). Both run on the host from `--bin` (default `build/kdectl/bin`).
- **Endpoints** (`remotewm-endpoints` image, containers `remotewm-soak-*` on a docker network of their own,
  `remotewm-soak` 172.31.77.0/24, fixed addresses): `soak-vnc` (Xvnc, VncAuth, console mirror, seamless agent),
  `soak-xrdp` (xrdp, TLS, session), `soak-shadow` (freerdp-shadow, NLA). The controller connects to the containers'
  addresses directly, not to published ports: a published port goes through docker-proxy, whose host-side TCP
  connection stays healthy whatever happens inside the container (the first runs measured every blip as "0 s").
- **Private D-Bus** with `remotewm-fake-login1` standing in for logind (system bus) and the screensaver.

## Faults (one every `--fault-interval` seconds, in this order, cycling over the endpoints)

| Fault | How |
|---|---|
| blip-short | 100 % packet loss for 15 s in the endpoint's network namespace (`tc qdisc … netem loss 100%`, run from the remotewm-dev image with `--net container:<endpoint> --cap-add NET_ADMIN`) |
| reboot | `docker restart` of the endpoint (the fixture makes a new self-signed certificate on every start: the changed identity is re-trusted the way a user would after review; noted in faults.csv) |
| blip-long | the same for 75 s |
| worker-crash | SIGKILL of one protocol worker |
| suspend | logind `PrepareForSleep(true)`, every endpoint unreachable for 45 s, then `PrepareForSleep(false)` and the network back |
| agent-restart | the seamless agent inside `soak-vnc` killed (the fixture restarts it) |
| core-restart | core and its workers SIGKILLed, core started again 2 s later (what `Restart=on-failure` / `RestartSec=2` does); the shell reconnects to it |

After a fault the harness waits until all three sessions are connected again (`connected_session_count`) and records
the time from the end of the fault; not connected after 240 s = **stuck**: a `remotewm diagnostics collect` bundle
and the shell's state are saved, and the endpoints are reconnected so one stuck session does not distort the rest.
Every 10 s: per-endpoint state and freshness as the shell shows them, RSS and open fds of core, shell and workers.

Results: `<out>/summary.md`, `summary.json`, `samples.csv`, `faults.csv`, `core.log`, `shell.log` (default out:
`/mnt/data/RemoteWM/soak/<timestamp>/`).

## Findings and fixes

| Found by | Problem | Fix |
|---|---|---|
| smoke runs (2026-12-07) | A 75 s outage left the session "Live" with frames merely "quiet" for the whole outage: TCP kept retransmitting, nothing noticed the dead path. | Workers: TCP keepalive (10 s idle, 3 x 5 s) and `TCP_USER_TIMEOUT` 20 s on VNC sockets, FreeRDP `TcpKeepAlive` / `TcpAckTimeout` on RDP: a dead path ends within ~20-25 s, core reconnects, the tile shows it. |
| smoke runs | After a core crash + restart nothing reconnected unless a workspace had been activated (the automatic layout activates none). | Core saves the endpoints whose sessions are wanted and reconnects them at start (`sessions.restored_at_start`); on the KDE VM a restored session was then dropped by the "vault unlocked" policy pass, fixed by counting it as the user's request. Test: `CoreFeatureTest.SessionsThatWereUpComeBackAfterARestartWithoutAWorkspace`. |
| smoke runs | An agent port that accepts and closes made core log connecting / awaiting_hello / backoff at info every 5 s (~50 000 lines a day, flushing the 2000-line diagnostics ring). | First cycle and every 100th event at info, the rest at debug. |
| harness | docker-proxy hid every blip; the default bridge gave a rebooted container a new address. | Direct container addresses on a network with fixed addresses. |
| 2-hour run | With `TCP_USER_TIMEOUT` 20 s a 15 s blip still cost a reconnect: the transport was declared lost 21.7 s after the blip started, 6 s after it had ended, because TCP's backed-off retransmission comes ~25 s after the start of an outage. The 75 s blip was detected at 20.0 s and the session was back 4.9 s after the network. | 30 s (keepalive 15 s + 4 x 5 s): blips up to ~25 s pass without a reconnect, a dead path still ends within ~30-35 s. Committed after the run (the run used 20 s). |

## The 2-hour run

2026-12-07 02:55-05:00, `scripts/soak.sh --hours 2.05 --fault-interval 240`, binaries built from `cce304d`..`fc42b5a`
(workers with the 20 s dead-link timeout; core with session restore at start). Results:
`/mnt/data/RemoteWM/soak/run-2h/` (summary.md, faults.csv, samples.csv, logs).

**2.05 h, 706 samples, 27 faults, 0 stuck.**

| Fault | Count | Stuck | Reconnect p50 | p95 | max |
|---|---|---|---|---|---|
| blip-short (15 s) | 7 | 0 | 0.0 s | 0.0 s | 0.0 s |
| blip-long (75 s) | 4 | 0 | 7.3 s | 13.4 s | 13.4 s |
| reboot | 4 | 0 | 3.8 s | 6.3 s | 6.3 s |
| suspend (45 s, network gone) | 3 | 0 | 1.2 s | 1.2 s | 1.2 s |
| worker-crash (SIGKILL) | 3 | 0 | 0.0 s | 1.2 s | 1.2 s |
| agent-restart | 3 | 0 | 0.0 s | 0.0 s | 0.0 s |
| core-restart (SIGKILL + start) | 3 | 0 | 0.0 s* | 0.0 s* | 0.0 s* |

Reconnect = from the end of the fault until all three sessions are connected again. *Core-restart is measured from
the moment the new core answers; it reconnected all three sessions at start (`sessions.restored_at_start count=3`)
before the first check. "0.0 s" for a short blip means the session never dropped (TCP rode it out; with the 20 s
timeout of this run some still reconnected a few seconds after the blip ended, see the finding above).

| Process | Start | End | Max | Growth / h |
|---|---|---|---|---|
| core RSS | 39.1 MB | 38.2 MB | 39.6 MB | -0.5 MB |
| core fds | 40 | 40 | 40 | 0 |
| shell RSS | 173.2 MB | 173.8 MB | 195.0 MB | +0.3 MB |
| shell fds | 16 | 16 | 16 | 0 |
| workers RSS (3) | 409.3 MB | 406.7 MB | 444.3 MB | -1.3 MB |
| workers fds (3) | 79 | 79 | 79 | 0 |

No leak trend in memory or descriptors over 27 reconnects, 3 core restarts and 3 worker crashes (start/end = median
of the first / last 10 % of samples after a 5 min warm-up). The shell's peaks follow reconnects (new rings) and return.

Not covered: real endpoint machines and Wi-Fi (the network faults are netem in a container), a real logind suspend
of the controller (fake logind on a private bus), the native stream worker, the RemoteWM host (companion) path.

## Windows application-window soak

Use two disposable Windows machines on an isolated network. Keep both console sessions
active and unlocked. Connect a Windows controller to one enrolled Windows Host in
**Application windows** mode. Turn off desktop sessions and native desktop streaming.
This run repeatedly changes focus, so use a dedicated test desktop.

On the Host, run the two fixtures in separate interactive PowerShell windows.

```powershell
powershell -Sta -File tests/windows/file-drop-fixture.ps1
powershell -Sta -File tests/windows/window-motion.ps1
```

On the controller, open the desktop shell and check both windows appear. Run the
sampler with the alias of the connected machine. The default duration is eight hours.
For a quick check, add `-Seconds 60`. Use `-Cli` for a CLI outside PATH and
`-OutputPath` for a new file outside the temporary directory.
When more than one core or shell is running, pass the test process IDs with
`-CoreProcessId` and `-ShellProcessId` and point the CLI at the same test session.

```powershell
powershell -File tests/windows/window-soak.ps1 -Endpoint WinPeer
```

The sampler alternates focus requests every five seconds and writes one JSON object
per line. The focus index identifies the requested fixture. It does not confirm that
the foreground window changed. Compare frame progress, reconnects, session state and
the shell and core working sets in MiB over time. The clock supplies regular repaint
activity even when the file-drop fixture is idle. Frame counts measure relaying through
core. This check does not measure display latency or prove that every frame was drawn.

### Windows 11 application windows, 13 December 2026

Two isolated Windows 11 evaluation VMs ran build `8ef0350` for 28,800 seconds.
The enrolled Host delivered individual windows with desktop sessions and native
desktop streaming disabled. The RDP endpoint was deliberately unused. The controller
sent 2,819 focus requests to each fixture. This run used the original test harness
with explicit process handles and the same five-second sampling loop as the script above.

| Measurement | Result |
| --- | --- |
| Samples | 5,638, all connected and focused at the session level |
| Relayed frames | 80,821 at the end, increasing by 13–16 between consecutive samples |
| Reconnects | 0 |
| Core working set | 16–39 MiB, hourly medians of 19 MiB throughout |
| Shell working set | 76–183 MiB, hourly medians of 84, 84, 85, 85, 85, 85, 85 and 84 MiB |

The guest wall clock moved backwards by eleven hours during the sixth hour.
Duration and hourly buckets use the monotonic stopwatch. Rounded elapsed times
advanced by five or six seconds per sample throughout. Neither working set showed
sustained growth in this run. The test covers core and shell with a seamless Host.
The separate multi-protocol fault-injection run exercises different workers.

A separate 66-second check used application build `0ff5b49` and the reusable
sampler with explicit process IDs. All 13 samples were connected, the relay
counter rose from 24 to 85 and no reconnects were recorded. This shorter run
checks the sampler and the updated binaries. The eight-hour figures above
apply only to `8ef0350`.
