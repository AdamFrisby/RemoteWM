#!/usr/bin/env bash
# remotewm-shell under a real Wayland compositor: asserts on the wire (WAYLAND_DEBUG trace of the shell) and in the
# shell's own state that the pointer lock / relative pointer / shortcut inhibitor objects are created, activated
# and released at the right transitions.
#
#   wayland_compositor_test.sh <path-to-remotewm-shell> <work-dir>
#
# Compositor: weston with its X11 backend on Xvfb, so that xdotool can inject real pointer and key input through
# the compositor (weston's headless backend has no seat). Exit code 77 = skipped (tools missing or the
# compositor did not start). weston (14) does not implement keyboard-shortcuts-inhibit; the test then asserts
# that the shell reports exactly that, and checks the inhibitor only when the compositor advertises the global.
set -u
SHELL_BIN="${1:?usage: $0 <remotewm-shell> <work-dir>}"
WORK="${2:?usage: $0 <remotewm-shell> <work-dir>}"

skip() { echo "SKIP: $*"; exit 77; }
for tool in weston Xvfb xdotool; do
  command -v "$tool" >/dev/null 2>&1 || skip "$tool not found"
done
[ -x "$SHELL_BIN" ] || { echo "FAIL: $SHELL_BIN is not executable"; exit 1; }

rm -rf "$WORK"; mkdir -p "$WORK" || skip "cannot create $WORK"
RUN="$WORK/run"
# Unix socket paths are limited to ~107 bytes.
if [ "${#RUN}" -gt 80 ]; then RUN="$(mktemp -d)" || skip "mktemp failed"; fi
mkdir -p "$RUN"; chmod 700 "$RUN"
export XDG_RUNTIME_DIR="$RUN"
LOG="$WORK/shell.err"
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done
  wait 2>/dev/null
  case "$RUN" in "$WORK"/*) ;; *) rm -rf "$RUN" ;; esac
}
trap cleanup EXIT

# ---- X server + compositor ----
Xvfb -displayfd 3 -screen 0 1400x900x24 -nolisten tcp 3>"$WORK/display" >"$WORK/xvfb.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 100); do [ -s "$WORK/display" ] && break; sleep 0.1; done
[ -s "$WORK/display" ] || skip "Xvfb did not start"
export DISPLAY=":$(cat "$WORK/display")"
SOCKET="remotewm-wl-test"
weston --backend=x11 --renderer=pixman --socket="$SOCKET" --width=1280 --height=800 --no-config \
  --log="$WORK/weston.log" >/dev/null 2>&1 &
PIDS+=($!)
for _ in $(seq 100); do [ -S "$RUN/$SOCKET" ] && break; sleep 0.1; done
[ -S "$RUN/$SOCKET" ] || skip "weston did not start (see $WORK/weston.log)"

# ---- the shell ----
SCRIPT="wait 800; state ready; wait 2500; cmd input.capture.toggle; state requested; wait 3000; state locked"
SCRIPT="$SCRIPT; wait 3500; state released; wait 500; cmd input.capture.toggle; state again; wait 2500"
SCRIPT="$SCRIPT; state relocked; wait 4000; state revoked; wait 300"
WAYLAND_DISPLAY="$SOCKET" QT_QPA_PLATFORM=wayland QT_QUICK_BACKEND=software WAYLAND_DEBUG=1 \
  timeout 60 "$SHELL_BIN" --demo --mode tiles --fullscreen --script "$SCRIPT" >"$WORK/shell.out" 2>"$LOG" &
SHELL_PID=$!
PIDS+=("$SHELL_PID")

FAILED=0
fail() { echo "FAIL: $*"; FAILED=1; }
pass() { echo "ok: $*"; }
wait_state() {  # wait_state <label>
  for _ in $(seq 200); do
    grep -q "^STATE $1 " "$LOG" 2>/dev/null && return 0
    kill -0 "$SHELL_PID" 2>/dev/null || break
    sleep 0.1
  done
  echo "FAIL: the shell never reached state '$1'"; tail -n 5 "$LOG"; exit 1
}
state() { grep "^STATE $1 " "$LOG" | tail -n 1; }
line_of() { grep -n -m1 -E -- "$1" "$LOG" | cut -d: -f1; }          # first line matching
# first line after <line> matching <regex> (the regex goes through the environment: awk -v would process its backslashes)
line_after() { RE="$2" awk -v from="$1" 'NR > from && $0 ~ ENVIRON["RE"] { print NR; exit }' "$LOG"; }
expect_state() {  # expect_state <label> <fixed string> <description>
  if state "$1" | grep -qF -- "$2"; then pass "$3"; else fail "$3 — state '$1' lacks: $2"; fi
}
count_of() { state "$1" | sed -n "s/.*\"$2\":\([0-9]*\).*/\1/p"; }

# 1. Pointer into the shell's surface, real click (keyboard + pointer focus are what the compositor requires).
wait_state ready
xdotool mousemove 300 300; sleep 0.2; xdotool mousemove 640 400; sleep 0.2; xdotool click 1

# 2. Capture requested by the shell: move the physical pointer while the lock is in place.
wait_state requested
for _ in $(seq 15); do xdotool mousemove_relative -- 7 -3; sleep 0.1; done

# 3. Locked: the user's escape, typed for real: <Leader> (Ctrl+Space) then Esc.
wait_state locked
xdotool key ctrl+space; sleep 0.3; xdotool key Escape

# 4. Released; the script captures again. Move so the compositor activates the new lock.
wait_state released
wait_state again
for _ in $(seq 8); do xdotool mousemove_relative -- 5 5; sleep 0.1; done

# 5. Locked again: another client takes the focus, so the compositor itself ends the lock.
wait_state relocked
if command -v weston-simple-shm >/dev/null 2>&1; then
  WAYLAND_DISPLAY="$SOCKET" weston-simple-shm >/dev/null 2>&1 &
  PIDS+=($!)
  HAVE_INTRUDER=1
else
  HAVE_INTRUDER=0
fi
wait_state revoked
sleep 0.6
kill "$SHELL_PID" 2>/dev/null; wait "$SHELL_PID" 2>/dev/null

# ---------------- assertions ----------------
grep -q 'wl_display#1.error' "$LOG" && fail "the compositor reported a protocol error: $(grep -m1 'wl_display#1.error' "$LOG")"
expect_state ready '"Platform: wayland' "the shell runs on the Wayland platform"
expect_state ready '"pointerCaptured":false' "no capture before it is requested"
[ -z "$(line_of 'zwp_pointer_constraints_v1#[0-9]+\.(lock|confine)_pointer' | awk -v l="$(line_of '^STATE ready ')" '$1 < l')" ] \
  && pass "no pointer constraint exists before the capture command" || fail "a pointer constraint was created before the capture command"

HAS_INHIBIT=0; grep -q 'global([0-9]*, "zwp_keyboard_shortcuts_inhibit_manager_v1"' "$LOG" && HAS_INHIBIT=1
HAS_LOCK=0; grep -q 'global([0-9]*, "zwp_pointer_constraints_v1"' "$LOG" && HAS_LOCK=1
HAS_REL=0; grep -q 'global([0-9]*, "zwp_relative_pointer_manager_v1"' "$LOG" && HAS_REL=1
echo "compositor advertises: shortcuts-inhibit=$HAS_INHIBIT pointer-constraints=$HAS_LOCK relative-pointer=$HAS_REL"

if [ "$HAS_INHIBIT" = 1 ]; then
  # --fullscreen asks for inhibition while a remote owns input.
  L_INH=$(line_of 'zwp_keyboard_shortcuts_inhibit_manager_v1#[0-9]+\.inhibit_shortcuts\(')
  [ -n "$L_INH" ] && pass "inhibit_shortcuts requested while a remote owns input" || fail "inhibit_shortcuts was never requested"
  L_LEADER=$(line_of '^STATE locked ')
  [ -n "$(line_after "${L_LEADER:-0}" 'zwp_keyboard_shortcuts_inhibitor_v1#[0-9]+\.destroy\(')" ] \
    && pass "inhibitor destroyed when Leader took the keyboard" || fail "inhibitor not released in Leader mode"
else
  expect_state ready 'Host shortcut inhibition: not available (the compositor does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1)' \
    "shortcut inhibition honestly reported as unavailable on this compositor"
  grep -q 'inhibit_shortcuts(' "$LOG" && fail "inhibit_shortcuts sent although the global is absent"
fi

if [ "$HAS_LOCK" = 1 ] && [ "$HAS_REL" = 1 ]; then
  L_REQ=$(line_of 'zwp_pointer_constraints_v1#[0-9]+\.lock_pointer\(new id zwp_locked_pointer_v1#[0-9]+, wl_surface#[0-9]+, wl_pointer#[0-9]+, nil, 1\)')
  [ -n "$L_REQ" ] && pass "lock_pointer (one-shot) sent on the shell's surface" || fail "lock_pointer was not sent"
  L_RELOBJ=$(line_of 'zwp_relative_pointer_manager_v1#[0-9]+\.get_relative_pointer\(')
  [ -n "$L_RELOBJ" ] && pass "relative pointer object created" || fail "get_relative_pointer was not sent"
  L_LOCKED=$(line_after "${L_REQ:-0}" 'zwp_locked_pointer_v1#[0-9]+\.locked\(\)')
  [ -n "$L_LOCKED" ] && pass "compositor confirmed the lock (locked event)" || fail "no locked event from the compositor"
  L_MOTION=$(line_after "${L_LOCKED:-0}" 'zwp_relative_pointer_v1#[0-9]+\.relative_motion\(')
  [ -n "$L_MOTION" ] && pass "relative_motion events delivered while locked" || fail "no relative_motion while locked"

  expect_state requested '"inputOwner":"RemoteExclusive"' "ownership is RemoteExclusive after the capture command"
  expect_state locked '"pointerCaptured":true' "shell state: pointer captured"
  expect_state locked '"pointerRelative":true' "shell state: relative mode"
  expect_state locked 'Pointer capture: locked, relative motion' "capability state shows the active lock"
  BEFORE=$(count_of requested pointerEvents); AFTER=$(count_of locked pointerEvents)
  if [ -n "$BEFORE" ] && [ -n "$AFTER" ] && [ "$AFTER" -gt "$BEFORE" ]; then
    pass "relative motion reached the remote session ($BEFORE -> $AFTER pointer events)"
  else
    fail "relative motion did not reach the remote session (pointer events ${BEFORE:-?} -> ${AFTER:-?})"
  fi

  # <Leader> Esc
  L_LOCKEDSTATE=$(line_of '^STATE locked ')
  L_DESTROY=$(line_after "${L_LOCKEDSTATE:-0}" 'zwp_locked_pointer_v1#[0-9]+\.destroy\(\)')
  L_RELEASED=$(line_of '^STATE released ')
  if [ -n "$L_DESTROY" ] && [ -n "$L_RELEASED" ] && [ "$L_DESTROY" -lt "$L_RELEASED" ]; then
    pass "<Leader> Esc destroyed the pointer lock"
  else
    fail "<Leader> Esc did not destroy the pointer lock"
  fi
  [ -n "$(line_after "${L_LOCKEDSTATE:-0}" 'zwp_relative_pointer_v1#[0-9]+\.destroy\(\)')" ] \
    && pass "<Leader> Esc destroyed the relative pointer" || fail "relative pointer not destroyed"
  expect_state released '"pointerCaptured":false' "shell state: capture released after <Leader> Esc"
  expect_state released '"inputOwner":"RemoteFocused"' "ownership back to RemoteFocused"
  expect_state released 'Pointer capture: available (lock + relative motion)' "capability state back to available"

  # Second capture, ended by the compositor.
  L_AGAIN=$(line_of '^STATE again ')
  L_REQ2=$(line_after "${L_AGAIN:-0}" 'zwp_pointer_constraints_v1#[0-9]+\.lock_pointer\(')
  [ -z "$L_REQ2" ] && L_REQ2=$(line_after "${L_RELEASED:-0}" 'zwp_pointer_constraints_v1#[0-9]+\.lock_pointer\(')
  [ -n "$L_REQ2" ] && pass "second capture creates a new lock" || fail "second capture did not create a lock"
  expect_state relocked 'Pointer capture: locked, relative motion' "second lock confirmed by the compositor"
  if [ "$HAVE_INTRUDER" = 1 ]; then
    L_RELOCKED=$(line_of '^STATE relocked ')
    if [ -n "$(line_after "${L_RELOCKED:-0}" 'zwp_locked_pointer_v1#[0-9]+\.unlocked\(\)')" ]; then
      echo "note: the compositor sent unlocked when another client took the focus"
    else
      echo "note: the shell released the lock on focus loss before the compositor's unlocked event"
    fi
    expect_state revoked '"pointerCaptured":false' "capture ended when the surface lost focus"
    state revoked | grep -q '"inputOwner":"RemoteExclusive"' && fail "ownership still RemoteExclusive after the lock ended"
    [ -n "$(line_after "${L_RELOCKED:-0}" 'zwp_locked_pointer_v1#[0-9]+\.destroy\(\)')" ] \
      && pass "lock object destroyed after losing focus" || fail "lock object not destroyed after losing focus"
  fi
  CREATED=$(grep -c -E -- '-> zwp_pointer_constraints_v1#[0-9]+\.lock_pointer\(' "$LOG")
  DESTROYED=$(grep -c -E -- '-> zwp_locked_pointer_v1#[0-9]+\.destroy\(\)' "$LOG")
  [ "$CREATED" = "$DESTROYED" ] && pass "every lock object was destroyed ($CREATED created)" \
    || fail "lock objects leaked: $CREATED created, $DESTROYED destroyed"
else
  expect_state ready 'Pointer capture: not available' "pointer capture honestly reported as unavailable"
  expect_state locked '"pointerRelative":false' "no relative mode without the protocols"
fi

if [ "$FAILED" = 0 ]; then echo "PASS"; exit 0; fi
echo "logs: $WORK"; exit 1
