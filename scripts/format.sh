#!/usr/bin/env bash
# clang-format all C/C++ sources. `scripts/format.sh` rewrites; `scripts/format.sh --check` fails on diffs.
# Runs inside the dev container unless REMOTEWM_FORMAT_LOCAL=1 (or already inside it).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE=(-i); [ "${1:-}" = "--check" ] && MODE=(--dry-run --Werror)
if [ "${REMOTEWM_FORMAT_LOCAL:-0}" != 1 ] && ! command -v clang-format >/dev/null; then
  exec "$ROOT/scripts/dev.sh" "$ROOT/scripts/format.sh" "$@"
fi
cd "$ROOT"
find apps libs workers tools tests -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cpp' -o -name '*.cc' \) \
     -not -path '*/build/*' -not -path '*/generated/*' -print0 \
  | xargs -0 -r clang-format "${MODE[@]}"
