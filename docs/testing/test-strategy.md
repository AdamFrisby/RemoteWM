# Test strategy

Source: design 39. Test status per requirement lives in [traceability.md](traceability.md).

## Layers

- **Unit**: domain validation, topology matching, layout solver, directional focus, Leader state machine, modifier
  cleanup, coordinate transforms, clipboard provenance, reconnect backoff, WoL packets, capability gating, vault
  records, DB migrations. Registered with `remotewm_add_test`; label `unit`.
- **Component**: shell with synthetic shared-memory surfaces, core with a mock worker, worker crash/restart, RDP
  adapter against controlled servers, RFB parser against a synthetic server, secure-store test keyrings, relay checks.
- **Integration** (label `integration`): shell+core+worker, multiple sessions, monitor hotplug, lock events, audio
  focus, clipboard trust zones, WoL relay, reboot/reconnect. May use GPL test servers (Xvnc, x11vnc, xrdp) as separate
  processes only.
- **End-to-end**: real Windows/KDE/GNOME-xrdp/macOS endpoints, display topologies, keyboard layouts.
- **Performance**: throughput, input latency, frame time, memory, output suppression, 8-hour soak, reconnect storm.
- **Security**: parser fuzzing (libFuzzer), malformed IPC, certificate changes, token theft, secret-log scan,
  oversized clipboard, relay replay/rate limits, update signature failure.

## Running

```sh
scripts/test.sh dev                 # all
scripts/test.sh dev -L unit         # unit only
scripts/test.sh asan                # sanitizer run
```

## Gates

See CONTRIBUTING.md and design 40.3. CI (`.github/workflows/ci.yml`) runs dev and asan builds, format check, secret
scan and licence scan.
