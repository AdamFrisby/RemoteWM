#!/usr/bin/env bash
# Run ctest for a preset inside the container (build first with scripts/build.sh).
#   scripts/test.sh [preset=dev] [extra ctest args...]   e.g. scripts/test.sh dev -LE integration
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PRESET="${1:-dev}"; shift || true
exec "$ROOT/scripts/dev.sh" ctest --preset "$PRESET" "$@"
