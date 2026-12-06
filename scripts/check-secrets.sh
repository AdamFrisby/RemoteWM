#!/usr/bin/env bash
# Scan tracked-looking source for secret patterns (design 40.3). Fails on a match.
# Known-fake values (test fixtures) are allow-listed narrowly in scripts/secrets-allowlist.txt:
# one entry per rule + exact path + a regex the flagged line must match. A one-off fake value can
# instead carry `remotewm-secret-ok` on the same line.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$ROOT"
ALLOWLIST="scripts/secrets-allowlist.txt"

# rule name -> extended regex
declare -A RULES=(
  [private-key]='-----BEGIN (RSA |EC |OPENSSH |DSA |PGP )?PRIVATE KEY-----'
  [aws-access-key]='AKIA[0-9A-Z]{16}'
  [github-token]='ghp_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{40,}'
  [slack-token]='xox[baprs]-[A-Za-z0-9-]{10,}'
  [assigned-secret]='(password|passwd|secret|api[_-]?key|token)[[:space:]]*[:=][[:space:]]*"[^"$%{}<> ]{8,}"'
)

# Allow-list entries: "<rule> <path> <regex>" (regex is the rest of the line); '#' comments.
allow_rule=(); allow_path=(); allow_re=()
if [ -f "$ALLOWLIST" ]; then
  while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in ''|'#'*) continue ;; esac
    read -r r p re <<<"$line"
    [ -n "${RULES[$r]+x}" ] || { echo "check-secrets: unknown rule '$r' in $ALLOWLIST" >&2; exit 2; }
    [ -e "$p" ] || { echo "check-secrets: stale allow-list path '$p' in $ALLOWLIST" >&2; exit 2; }
    allow_rule+=("$r"); allow_path+=("$p"); allow_re+=("$re")
  done <"$ALLOWLIST"
fi
used=()

found=0
for rule in "${!RULES[@]}"; do
  while IFS= read -r hit; do
    [ -n "$hit" ] || continue
    path="${hit%%:*}"; path="${path#./}"; rest="${hit#*:}"; text="${rest#*:}"
    ok=0
    for i in "${!allow_rule[@]}"; do
      if [ "${allow_rule[$i]}" = "$rule" ] && [ "${allow_path[$i]}" = "$path" ] && [[ "$text" =~ ${allow_re[$i]} ]]; then
        ok=1; used[$i]=1; break
      fi
    done
    if [ "$ok" = 0 ]; then
      [ "$found" = 1 ] || echo "Possible secrets found:" >&2
      found=1; echo "[$rule] $hit" >&2
    fi
  done < <(grep -rInE --exclude-dir=build --exclude-dir=.git --exclude-dir=.cache --exclude-dir=third_party \
             --exclude='check-secrets.sh' --exclude='secrets-allowlist.txt' --exclude='*.md' \
             -e "${RULES[$rule]}" . | grep -v 'remotewm-secret-ok' || true)
done

# An allow-list entry that no longer matches anything is dead weight that could hide a future secret.
for i in "${!allow_rule[@]}"; do
  if [ -z "${used[$i]+x}" ]; then
    echo "check-secrets: unused allow-list entry: ${allow_rule[$i]} ${allow_path[$i]} ${allow_re[$i]}" >&2; found=1
  fi
done

[ "$found" = 0 ] || exit 1
echo "check-secrets: clean"
