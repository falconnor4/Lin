#!/usr/bin/env bash
# ================================================================================
# THE DEVELOPMENT LOOP: edit a game while it runs, and keep the world where it was.
# --------------------------------------------------------------------------------
#     std/linden/dev.sh examples/linden/garden.lin
#
# The game runs with its input recorded (LINDEN_RECORD) and its file watched (LINDEN_WATCH).  Save the
# file and the game ends; this loop starts the new code, replays the tape at full speed -- every key,
# every mouse move, the clock -- and hands the controls back where they were.  A Lin game is a pure
# function of its input, so the world it replays to is the world the old code had, built again by the
# new code: a changed rule applies from the first frame, a changed picture shows at once.
#
# Escape (or closing the window) ends the loop.  An error in the edit is printed, and the loop waits for
# the next save.  LINDEN_TAPE=file keeps the tape there (default: a temporary file) -- a session to
# replay later with LINDEN_REPLAY=file, or to attach to a bug report.
# ================================================================================
set -u
[ $# -ge 1 ] || { echo "usage: $0 game.lin [lin arguments...]"; exit 2; }
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
LIN="${LIN_BIN:-$ROOT/lin}"
GAME=$1; shift
TAPE=${LINDEN_TAPE:-$(mktemp -t linden-tape.XXXXXX)}
NEXT="$TAPE.next"
: > "$TAPE"
mtime() { stat -c %Y.%y "$GAME" 2>/dev/null; }
while :; do
  LINDEN_REPLAY="$TAPE" LINDEN_RECORD="$NEXT" LINDEN_WATCH="$GAME" "$LIN" "$GAME" "$@"
  rc=$?
  [ -s "$NEXT" ] && mv "$NEXT" "$TAPE"
  [ $rc -eq 75 ] && { echo "linden: reloading $GAME"; continue; }
  [ $rc -eq 0 ] && break
  echo "linden: $GAME stopped (status $rc): waiting for the next save"   # (an error in the edit)
  t=$(mtime); while [ "$(mtime)" = "$t" ]; do sleep 0.3; done
done
[ -z "${LINDEN_TAPE:-}" ] && rm -f "$TAPE" "$NEXT"
exit 0
