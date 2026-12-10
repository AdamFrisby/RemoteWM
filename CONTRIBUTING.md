# Contributing to RemoteWM

Use GitHub issues for bug reports and feature requests. For a bug, include your controller and endpoint
operating systems, the display server if relevant, the connection type, and steps to reproduce it. Review
diagnostics for private information before attaching them. Report vulnerabilities privately using the
[security policy](SECURITY.md).

## Set up a development build

Follow the [README build instructions](README.md#build-and-test) to build and test in Docker. The
[module map](docs/architecture/module-map.md) describes module boundaries, build options and engineering
conventions. The [product design](docs/product/remote-workspace-shell-design.md) defines requirements.

## Prepare a pull request

- Keep the change focused. Describe the behaviour it changes, link the relevant issue or requirement,
  and include test results and any remaining verification gaps.
- For code changes, build and run relevant unit and integration tests. Cover expected failure cases as
  well as successful ones. Run the ASan/UBSan preset when preparing a change for merge.
- Check formatting with `scripts/format.sh --check` and resolve any new clang-tidy warnings.
- Run `scripts/check-secrets.sh` and `scripts/check-licenses.sh`. Update the
  [dependency manifest](third_party/manifest.lock) when changing dependencies.
- Update the [traceability matrix](docs/testing/traceability.md) when a requirement's implementation
  or verification status changes.
- Record significant architecture decisions in a numbered [ADR](docs/adr/README.md) with context,
  decision, consequences and status.

Use `remotewm::Result<T>` and `remotewm::Status` across module boundaries. Validate and bound remote and
IPC input, keep sensitive data out of logs, and return `ErrorCode::Unsupported` for unavailable features.
See the [module map](docs/architecture/module-map.md#conventions) for the full conventions.
