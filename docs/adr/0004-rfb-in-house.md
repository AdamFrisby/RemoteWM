# ADR 0004: In-house RFB (VNC) client

Status: Accepted (implementation in progress)

## Context

The common VNC libraries (LibVNCClient/LibVNCServer, TigerVNC) are GPL. The project is MIT, and GPL code must not be linked or copied into shipping targets (design 21.5, 49.2, 49.8; VNC-001). RFB is specified in RFC 6143 and is bounded enough to implement.

## Decision

Implement the RFB 3.8 client in-house from RFC 6143 and independently documented extensions, in `workers/vnc`, parsed only inside the dedicated worker (VNC-002). Support Raw, CopyRect and at least one compressed encoding (the exact P0 order is an open decision, design 50.5, to be settled by interoperability tests). All lengths, rectangles and decompression sizes are bounded and checked; parser and decoder are fuzzed. Legacy VNC authentication only over an encrypted tunnel (AUTH-009, VNC-010). GPL servers (Xvnc, x11vnc) may run as separate test processes only; no code is copied from them.

## Consequences

- Licence-clean MIT distribution and full control of hostile-input handling.
- We own correctness and interoperability across servers; synthetic server and fuzzing are mandatory.
- Compression and extension coverage grows incrementally; unsupported features are reported as unsupported.
- `scripts/check-licenses.sh` enforces that no GPL VNC library is referenced.
