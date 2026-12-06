#!/usr/bin/env bash
# Scan tracked-looking source for secret patterns (design 40.3). Fails on a match.
# Allow a known-fake value by adding `remotewm-secret-ok` on the same line.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$ROOT"
PATTERNS='-----BEGIN (RSA |EC |OPENSSH |DSA |PGP )?PRIVATE KEY-----|AKIA[0-9A-Z]{16}|ghp_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{40,}|xox[baprs]-[A-Za-z0-9-]{10,}|(password|passwd|secret|api[_-]?key|token)[[:space:]]*[:=][[:space:]]*"[^"$%{}<> ]{8,}"'
hits=$(grep -rInE --exclude-dir=build --exclude-dir=.git --exclude-dir=.cache --exclude-dir=third_party \
  --exclude='check-secrets.sh' --exclude='*.md' -e "$PATTERNS" . | grep -v 'remotewm-secret-ok' || true)
if [ -n "$hits" ]; then echo "Possible secrets found:" >&2; echo "$hits" >&2; exit 1; fi
echo "check-secrets: clean"
