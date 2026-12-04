#!/usr/bin/env bash
# Configure and build a CMake preset inside the rws-dev container.
#   scripts/build.sh [preset=dev] [extra cmake --build args...]
#   RWS_MODULES="libs/base;libs/layout" scripts/build.sh dev
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PRESET="${1:-dev}"; shift || true
EXTRA=()
[ -n "${RWS_MODULES:-}" ] && EXTRA+=("-DRWS_MODULES=${RWS_MODULES}")
"$ROOT/scripts/dev.sh" cmake --preset "$PRESET" "${EXTRA[@]}"
exec "$ROOT/scripts/dev.sh" cmake --build --preset "$PRESET" "$@"
