#!/bin/bash
# Populate the X display in $DISPLAY with a recognisable test desktop, then
# become the window manager (so the "session" lives as long as openbox does).
#   desktop.sh <root-colour> <label>
COLOUR="${1:-#204060}"; LABEL="${2:-RemoteWM TEST}"
export LABEL
xsetroot -solid "$COLOUR"
(
  sleep 1
  # Big label with a ticking wall clock + counter (liveness indicator).
  xterm -title "$LABEL" -fa 'DejaVu Sans Mono' -fs 36 -geometry 22x3+40+40 \
        -bg "$COLOUR" -fg white +sb -e bash -c '
          n=0; printf "\033[?25l"
          while :; do printf "\033[H\033[2J%s\n%s  #%d" "$LABEL" "$(date +%T)" "$n"; n=$((n+1)); sleep 1; done' &
  xclock -update 1 -geometry 220x220-40+40 -bg white &
  xeyes -geometry 200x130-40+300 &
  xterm -title "shell - $LABEL" -geometry 90x20+40-60 -bg black -fg green \
        -e bash -c 'echo "$LABEL on $(hostname)"; exec bash' &
) &
exec openbox
