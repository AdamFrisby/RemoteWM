# ADR 0005: Credential vault

Status: Accepted (implementation in progress)

## Context

Controllers hold passwords for many endpoints, making them a high-value target (design 32.2, 49.10; AUTH-001..007). Secrets must never reach SQLite, logs, command lines or environment variables.

## Decision

Store credentials only in an encrypted vault using libsodium (XChaCha20-Poly1305). The vault key is sealed to the controller user via the native secure store (libsecret/Secret Service on Linux, Keychain on macOS, DPAPI/Credential Manager on Windows), with an optional passphrase. Secret buffers are zeroisable secure buffers, not `std::string`. Delivery to workers is authenticated one-shot local IPC, scoped to one session. Open decisions: secret-memory implementation (libsodium secure memory vs platform locked pages) and Linux behaviour when no Secret Service provider runs (design 50.4, 50.6); until decided, the vault must fail closed rather than fall back to plaintext.

## Consequences

- Compromise of the database alone yields no credentials.
- Linux without a Secret Service needs an explicit fallback decision (passphrase-only).
- Crash dumps for secret-bearing processes must be disabled or scrubbed.
- Compromised controller malware is out of scope for complete prevention; privilege is minimised and actions audited.
