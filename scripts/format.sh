#!/usr/bin/env bash
# clang-format all C/C++ sources. `scripts/format.sh` rewrites; `scripts/format.sh --check` fails on diffs.
# Runs inside the dev container unless REMOTEWM_FORMAT_LOCAL=1 (or already inside it).
# clang-format is pinned to one major version: formatting output differs between majors,
# so CI and every developer must use the same one (installed in docker/dev.Dockerfile).
set -euo pipefail
CLANG_FORMAT_MAJOR=21
CLANG_FORMAT="${CLANG_FORMAT:-clang-format-$CLANG_FORMAT_MAJOR}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE=(-i); [ "${1:-}" = "--check" ] && MODE=(--dry-run --Werror)
if [ "${REMOTEWM_FORMAT_LOCAL:-0}" != 1 ] && ! command -v "$CLANG_FORMAT" >/dev/null; then
  exec "$ROOT/scripts/dev.sh" "$ROOT/scripts/format.sh" "$@"
fi
cd "$ROOT"
ver="$("$CLANG_FORMAT" --version)"
case "$ver" in
  *"clang-format version $CLANG_FORMAT_MAJOR."*) echo "format.sh: $ver" ;;
  *) echo "format.sh: need clang-format $CLANG_FORMAT_MAJOR.x, got: $ver" >&2; exit 2 ;;
esac
find apps libs workers tools tests -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cpp' -o -name '*.cc' \) \
     -not -path '*/build/*' -not -path '*/generated/*' -print0 \
  | xargs -0 -r "$CLANG_FORMAT" "${MODE[@]}"
