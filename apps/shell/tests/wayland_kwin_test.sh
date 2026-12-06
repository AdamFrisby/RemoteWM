#!/usr/bin/env bash
# remotewm-shell under KWin (the primary target compositor), headless: `kwin_wayland --virtual` in a private runtime,
# config and home directory, so a running Plasma session is not touched.
#
#   wayland_kwin_test.sh <path-to-remotewm-shell> <work-dir>
#
# Asserts on the wire (WAYLAND_DEBUG trace of the shell) that the keyboard-shortcuts-inhibit object is created
# and confirmed active by KWin while a remote owns input, and destroyed in Leader mode, with local UI open,
# under the shield and when the window loses focus. The virtual backend has no pointer device, so the pointer
# lock is covered by wayland_compositor_test.sh (weston) instead; here a capture request must be refused cleanly.
# Exit code 77 = skipped (kwin_wayland missing or it did not start).
set -u
SHELL_BIN="${1:?usage: $0 <remotewm-shell> <work-dir>}"
WORK="${2:?usage: $0 <remotewm-shell> <work-dir>}"

skip() { echo "SKIP: $*"; exit 77; }
command -v kwin_wayland >/dev/null 2>&1 || skip "kwin_wayland not found"
[ -x "$SHELL_BIN" ] || { echo "FAIL: $SHELL_BIN is not executable"; exit 1; }

rm -rf "$WORK"; mkdir -p "$WORK/home/.config" "$WORK/home/.cache" "$WORK/home/.local/share" || skip "cannot create $WORK"
RUN="$WORK/run"
if [ "${#RUN}" -gt 80 ]; then RUN="$(mktemp -d)" || skip "mktemp failed"; fi  # socket path limit
mkdir -p "$RUN"; chmod 700 "$RUN"
export XDG_RUNTIME_DIR="$RUN" HOME="$WORK/home" XDG_CONFIG_HOME="$WORK/home/.config" \
       XDG_CACHE_HOME="$WORK/home/.cache" XDG_DATA_HOME="$WORK/home/.local/share"
unset WAYLAND_DISPLAY DISPLAY XDG_SESSION_ID XDG_SEAT DBUS_SESSION_BUS_ADDRESS
LOG="$WORK/shell.err"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  case "$RUN" in "$WORK"/*) ;; *) rm -rf "$RUN" ;; esac
}
trap cleanup EXIT

SOCKET="remotewm-kwin-test"
kwin_wayland --virtual --socket "$SOCKET" --no-lockscreen --width 1280 --height 800 >"$WORK/kwin.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 150); do [ -S "$RUN/$SOCKET" ] && break; sleep 0.1; done
[ -S "$RUN/$SOCKET" ] || skip "kwin_wayland --virtual did not start (see $WORK/kwin.log)"

SCRIPT="wait 1500; state ready; leader; state leader; key Escape; wait 400; state back"
SCRIPT="$SCRIPT; cmd palette.open; wait 300; state palette; key Escape; wait 400; state back2"
SCRIPT="$SCRIPT; cmd security.shield; wait 300; state shield; key Return; wait 400; state unshield"
SCRIPT="$SCRIPT; cmd input.capture.toggle; wait 400; state capture; wait 3500; state unfocused; wait 200"
WAYLAND_DISPLAY="$SOCKET" QT_QPA_PLATFORM=wayland QT_QUICK_BACKEND=software WAYLAND_DEBUG=1 \
  timeout 60 "$SHELL_BIN" --demo --mode tiles --fullscreen --script "$SCRIPT" >"$WORK/shell.out" 2>"$LOG" &
SHELL_PID=$!
PIDS+=("$SHELL_PID")

FAILED=0
fail() { echo "FAIL: $*"; FAILED=1; }
pass() { echo "ok: $*"; }
wait_state() {
  for _ in $(seq 250); do
    grep -q "^STATE $1 " "$LOG" 2>/dev/null && return 0
    kill -0 "$SHELL_PID" 2>/dev/null || break
    sleep 0.1
  done
  echo "FAIL: the shell never reached state '$1'"; tail -n 5 "$LOG"; exit 1
}
state() { grep "^STATE $1 " "$LOG" | tail -n 1; }
line_of() { grep -n -m1 -E -- "$1" "$LOG" | cut -d: -f1; }
expect_state() { if state "$1" | grep -qF -- "$2"; then pass "$3"; else fail "$3 — state '$1' lacks: $2"; fi; }
# between <label-a> <label-b> <regex>: number of trace lines matching between the two state markers
between() {
  # The regex goes through the environment: awk -v would process its backslashes.
  RE="$3" awk -v a="^STATE $1 " -v b="^STATE $2 " '$0 ~ a { on = 1; next } $0 ~ b { on = 0 } on && $0 ~ ENVIRON["RE"] { n++ } END { print n + 0 }' "$LOG"
}

# Another client takes the focus after the capture step.
wait_state capture
WAYLAND_DISPLAY="$SOCKET" QT_QPA_PLATFORM=wayland QT_QUICK_BACKEND=software \
  timeout 10 "$SHELL_BIN" --demo --mode tiles >/dev/null 2>&1 &
PIDS+=($!)
wait_state unfocused
sleep 0.5
kill "$SHELL_PID" 2>/dev/null; wait "$SHELL_PID" 2>/dev/null

grep -q 'wl_display#1.error' "$LOG" && fail "KWin reported a protocol error: $(grep -m1 'wl_display#1.error' "$LOG")"
grep -q 'global([0-9]*, "zwp_keyboard_shortcuts_inhibit_manager_v1"' "$LOG" \
  || { echo "this KWin does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1"; expect_state ready 'Host shortcut inhibition: not available' "reported as unavailable"; [ "$FAILED" = 0 ] && exit 0; exit 1; }

CREATE='-> zwp_keyboard_shortcuts_inhibit_manager_v1#[0-9]+\.inhibit_shortcuts\('
DESTROY='-> zwp_keyboard_shortcuts_inhibitor_v1#[0-9]+\.destroy\(\)'
ACTIVE='zwp_keyboard_shortcuts_inhibitor_v1#[0-9]+\.active\(\)'

L_READY=$(line_of '^STATE ready '); L_CREATE=$(line_of "$CREATE"); L_ACTIVE=$(line_of "$ACTIVE")
if [ -n "$L_CREATE" ] && [ -n "$L_ACTIVE" ] && [ "$L_CREATE" -lt "$L_ACTIVE" ] && [ "$L_ACTIVE" -lt "$L_READY" ]; then
  pass "inhibitor created and confirmed active by KWin while a remote owns input"
else
  fail "no active inhibitor before the first state (create=${L_CREATE:-none} active=${L_ACTIVE:-none})"
fi
expect_state ready '"inputOwner":"RemoteFocused"' "a remote owns input"
expect_state ready 'Host shortcut inhibition: active (confirmed by the compositor)' "capability state: active"

[ "$(between ready leader "$DESTROY")" = 1 ] && pass "Leader mode destroys the inhibitor" || fail "Leader mode did not destroy the inhibitor"
expect_state leader '"inputOwner":"LocalCommand"' "Leader owns the keyboard"
expect_state leader 'Host shortcut inhibition: available, not requested' "capability state in Leader mode: not requested"
[ "$(between leader back "$CREATE")" = 1 ] && [ "$(between leader back "$ACTIVE")" = 1 ] \
  && pass "inhibitor re-created and active after Leader mode" || fail "inhibitor not re-established after Leader mode"

[ "$(between back palette "$DESTROY")" = 1 ] && pass "local UI (palette) destroys the inhibitor" || fail "palette did not destroy the inhibitor"
[ "$(between palette back2 "$ACTIVE")" = 1 ] && pass "inhibitor active again after the palette closed" || fail "inhibitor not re-established after the palette"

[ "$(between back2 shield "$DESTROY")" = 1 ] && pass "shield destroys the inhibitor" || fail "shield did not destroy the inhibitor"
expect_state shield '"inputOwner":"Shielded"' "shielded"
[ "$(between shield unshield "$ACTIVE")" = 1 ] && pass "inhibitor active again after unlocking the shield" || fail "inhibitor not re-established after the shield"

# No pointer device on the virtual backend: the capture must be refused, not faked.
if grep -q 'wl_seat#[0-9]*\.capabilities(2)' "$LOG"; then
  expect_state capture '"pointerCaptured":false' "capture without a pointer device is refused"
  expect_state capture '"inputOwner":"RemoteFocused"' "ownership stays RemoteFocused after the refusal"
  grep -q -E -- '-> zwp_pointer_constraints_v1#[0-9]+\.(lock|confine)_pointer' "$LOG" && fail "a pointer constraint was created without a pointer"
fi

[ "$(between capture unfocused "$DESTROY")" = 1 ] && pass "losing focus destroys the inhibitor" || fail "focus loss did not destroy the inhibitor"
expect_state unfocused 'Host shortcut inhibition: requested, not in effect' "capability state without focus: not in effect"

CREATED=$(grep -c -E -- "$CREATE" "$LOG"); DESTROYED=$(grep -c -E -- "$DESTROY" "$LOG")
[ "$CREATED" = "$DESTROYED" ] && pass "every inhibitor was destroyed ($CREATED created)" || fail "inhibitors leaked: $CREATED created, $DESTROYED destroyed"

if [ "$FAILED" = 0 ]; then echo "PASS"; exit 0; fi
echo "logs: $WORK"; exit 1
