# ADR 0003: RDP via the FreeRDP library

Status: Accepted (implementation in progress)

## Context

RDP is a large protocol; reimplementing it is not viable. FreeRDP is Apache-2.0 and exposes a library API (design 21.4; RDP-001, RDP-002). Dev image provides FreeRDP 3.x and WinPR.

## Decision

Link FreeRDP/WinPR as a library inside the dedicated RDP worker only, behind an internal adapter interface, pinned to an exact tested release recorded in diagnostics and the SBOM. Never shell out to `xfreerdp`. Credentials arrive via callbacks, never command line or environment. Certificate verification callbacks are always implemented; no ignore-certificate switch. Build only needed channels/codecs. Multi-monitor and mixed-DPI behaviour is tested, not assumed.

## Consequences

- Apache-2.0 is compatible with MIT distribution; notices are required.
- Upstream security advisories must be monitored and the pin updated promptly.
- The adapter boundary keeps other RDP engines possible later.
- FreeRDP quirks (multi-monitor, DPI, clipboard) become our test responsibility.
