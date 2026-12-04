# ADR 0006: Stable Canvas as default remote-resolution policy

Status: Accepted (implementation in progress)

## Context

Dynamic resolution changes rearrange windows on the endpoint, destroying a stateful remote workspace; tile animation or resizing locally must not churn remote resolution (design 4.3, 11.7, 49.4; DISP-010, DISP-011, RDP-007).

## Decision

Default to Stable Canvas: the remote desktop keeps a fixed negotiated resolution and the shell scales it locally with aspect-preserving Contain fit and correct letterbox/crop pointer transforms (DISP-008, DISP-009). Remote resolution changes happen only on explicit user request or selected policy, debounced. Local temporary maximise/peek never mutates saved geometry (DISP-007).

## Consequences

- Endpoint window layouts survive local layout changes.
- Text may be scaled (blur) compared with native-resolution matching; explicit resize modes remain available.
- Requires coordinate-space transform code and tests in `libs/layout`.
