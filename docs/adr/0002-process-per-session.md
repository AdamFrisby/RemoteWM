# ADR 0002: One worker process per remote session

Status: Accepted (implementation in progress)

## Context

The defining workload is several simultaneous, untrusted network sessions. A single process hosting every protocol parser gives an unacceptable blast radius for memory-corruption bugs and for credential exposure (design 20.3, 32.2; SES-012, AUTH-005).

## Decision

Each session runs in its own worker executable (`remotewm-rdp-worker`, `remotewm-vnc-worker`) supervised by `remotewm-core`. Control uses protobuf messages over local IPC; frames use shared-memory rings plus small notifications; input is a separate high-priority channel (PERF-002). Workers receive only their own session's credential via authenticated one-shot delivery and never see the vault or database. OS sandboxing (seccomp/namespaces, Job Objects, app sandbox) is a P1 hardening step (AUTH-014).

## Consequences

- Crash and stall isolation: a worker failure affects only its session.
- Per-session resource limits and easier sandboxing and diagnostics.
- Costs: IPC and shared-memory complexity, extra memory, harder cross-process GPU texture sharing (deferred optimisation, PERF-009).
- Frame queues must be bounded and obsolete frames droppable (PERF-003/004).
