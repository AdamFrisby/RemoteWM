#!/usr/bin/env bash
# Configure and build a CMake preset inside the remotewm-dev container.
#   scripts/build.sh [preset=dev] [extra cmake --build args...]
#   REMOTEWM_MODULES="libs/base;libs/layout" scripts/build.sh dev
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PRESET="${1:-dev}"; shift || true
EXTRA=()
[ -n "${REMOTEWM_MODULES:-}" ] && EXTRA+=("-DREMOTEWM_MODULES=${REMOTEWM_MODULES}")
"$ROOT/scripts/dev.sh" cmake --preset "$PRESET" "${EXTRA[@]}"
exec "$ROOT/scripts/dev.sh" cmake --build --preset "$PRESET" "$@"
