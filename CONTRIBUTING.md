# Contributing

Read [docs/architecture/module-map.md](docs/architecture/module-map.md) first: it defines build commands, conventions
and module ownership. The product contract is `docs/product/remote-workspace-shell-design.md`; cite sections by number.

## Conventions (summary)

- C++23; `remotewm::Result<T>` / `remotewm::Status` for errors; no exceptions across module, IPC or C-callback boundaries.
- Log only through `remotewm/base/log.h`; never secrets, clipboard contents or keystrokes.
- Domain and protocol libraries are Qt-free; Qt only where the module map allows.
- Treat remote protocol and IPC input as hostile; bound and check everything.
- Unsupported features report `ErrorCode::Unsupported`; never fake success.
- No GPL code in shipping targets (MIT project). GPL tools only as separate test processes.
- Formatting: `.clang-format` (4 spaces, 120 columns); `scripts/format.sh`.
- All builds run through `scripts/dev.sh` (see README).

## Quality gates (design 40.3)

Every merge must: configure and compile; pass unit and relevant integration tests; pass `scripts/format.sh --check`;
add no new clang-tidy warnings; pass ASan/UBSan tests (`asan` preset); update `third_party/manifest.lock` for
dependency changes; pass `scripts/check-secrets.sh` and `scripts/check-licenses.sh`; and update
`docs/testing/traceability.md`.

## ADR rule

Significant or hard-to-reverse decisions (design section 50 lists open ones) need an ADR in `docs/adr/` using
Context / Decision / Consequences / Status, numbered sequentially and indexed in `docs/adr/README.md`.

## Commits

Small, focused commits; reference requirement IDs. Code is not done because it compiles: acceptance and negative
cases must pass.
