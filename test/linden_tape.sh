#!/usr/bin/env bash
# ================================================================================
# Linden's tape (LINDEN_RECORD / LINDEN_REPLAY, std/linden/linden.c): a game played again draws the
# same frames.
# --------------------------------------------------------------------------------
# The garden is played headless from a scripted input and recorded; the tape is replayed with no
# input of its own, and every frame of the replay must be IDENTICAL to the recording's.  The tape
# ends the replay where it ends, and other input draws other frames (so the comparison means
# something).
# And THE DEVELOPMENT LOOP's half that is Linden's (std/linden/dev.sh is the other): a game whose file
# (LINDEN_WATCH) changes ends with status 75 and its tape written, and the tape replays to the frame it
# ended on.
# And rewind inside a game (LINDEN_REWIND): while its key is held, each frame is the one before; unset, the
# key does nothing.
# usage: test/linden_tape.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
FRAMES=60
if [ ! -f std/linden/linden.so ]; then
  make -s std/linden/linden.so >/dev/null 2>&1 || { echo "linden_tape: SKIP (std/linden/linden.so cannot be built)"; exit 0; }
fi
play() {   # dir, env...
  local d=$1; shift; mkdir -p "$TMP/$d"
  env "$@" LINDEN_HEADLESS=1 LINDEN_FPS=0 LINDEN_PPM="$TMP/$d/%03d.ppm" LIN_NATIVE_CACHE="$TMP/cache" \
    timeout 600 "$LIN_BIN" examples/linden/garden.lin >"$TMP/$d.log" 2>&1
}
fail=0; checks=0
check() { checks=$((checks + 1)); if eval "$2"; then :; else echo "FAIL: $1"; fail=1; fi; }
play rec LINDEN_FRAMES=$FRAMES LINDEN_KEYS=0,2,2,2,2,8,8,8,16,16,0,1,1,1,1,4,4,4,4,4,2,2,2 LINDEN_RECORD="$TMP/game.tape"
play rep LINDEN_REPLAY="$TMP/game.tape"
play other LINDEN_FRAMES=$FRAMES LINDEN_KEYS=0,1,1,1,1,1,1,1,4,4,4,4
check "the tape has a line a frame" '[ "$(wc -l < "$TMP/game.tape")" -eq $FRAMES ]'
check "the replay ends where the tape ends" '[ "$(ls "$TMP/rep" | wc -l)" -eq $FRAMES ]'
check "the replay draws the recording's frames" 'diff -rq "$TMP/rec" "$TMP/rep" >/dev/null'
check "other input draws other frames" '! cmp -s "$TMP/rec/059.ppm" "$TMP/other/059.ppm"'
# the watch: the game runs until its file changes; its tape replays to the frame it was showing
cp examples/linden/garden.lin "$TMP/g.lin"
LINDEN_HEADLESS=1 LINDEN_KEYS=0,2,2,2,8,8,1 LINDEN_RECORD="$TMP/w.tape" LINDEN_WATCH="$TMP/g.lin" LINDEN_PPM="$TMP/w1.ppm" \
  LIN_NATIVE_CACHE="$TMP/cache" timeout 600 "$LIN_BIN" "$TMP/g.lin" >"$TMP/w1.log" 2>&1 &
pid=$!
for i in $(seq 1 600); do [ -s "$TMP/w.tape" ] && break; sleep 0.1; done
sleep 0.5; touch -d '+1 minute' "$TMP/g.lin"; wait $pid; rc=$?
n=$(wc -l < "$TMP/w.tape")
check "a change to the watched file ends the game with status 75" '[ $rc -eq 75 ]'
LINDEN_HEADLESS=1 LINDEN_REPLAY="$TMP/w.tape" LINDEN_FRAMES=$n LINDEN_PPM="$TMP/w2.ppm" LIN_NATIVE_CACHE="$TMP/cache" \
  timeout 600 "$LIN_BIN" "$TMP/g.lin" >"$TMP/w2.log" 2>&1
check "its tape replays to the frame it ended on ($n frames)" 'cmp -s "$TMP/w1.ppm" "$TMP/w2.ppm"'
# rewind (LINDEN_REWIND=30, the garden unchanged): 20 frames to the right, then 10 with the rewind key
# (key_rewind, 65536) held -- frame 20+k shows frame 20-k.  Unset, the same input plays on.
rewind_run() {   # dir, env...
  local d=$1; shift; mkdir -p "$TMP/$d"
  env "$@" LINDEN_HEADLESS=1 LINDEN_FPS=0 LINDEN_FRAMES=31 LINDEN_KEYS=$(printf '2,%.0s' $(seq 20))$(printf '65536,%.0s' $(seq 10))0 \
    LINDEN_PPM="$TMP/$d/%03d.ppm" LIN_NATIVE_CACHE="$TMP/cache" timeout 600 "$LIN_BIN" examples/linden/garden.lin >"$TMP/$d.log" 2>&1
}
rewind_run rw LINDEN_REWIND=30 LIN_FN_DEBUG=1
rewind_run norw
back=1; for k in $(seq 1 10); do cmp -s "$TMP/rw/$(printf %03d $((20 + k))).ppm" "$TMP/rw/$(printf %03d $((20 - k))).ppm" || back=0; done
check "rewind: each frame with the rewind key held is the one before" '[ $back -eq 1 ]'
check "rewind: the game moved before it rewound" '! cmp -s "$TMP/rw/000.ppm" "$TMP/rw/020.ppm"'
check "rewind on draws the game's own frames until the key is held" 'cmp -s "$TMP/rw/020.ppm" "$TMP/norw/020.ppm"'
# the history is a polymorphic datatype (History w) inside the loop's effect: the turn is still compiled, and its
# state read in every frame (std/drivers/fn.c: parameters through fields, calls and containers)
check "rewind: the turn is compiled" 'grep -q "step: compiled as its parts" "$TMP/rw.log"'
check "rewind: the state is read in every frame" '! grep -q "the state could not be read in" "$TMP/rw.log"'
check "rewind off: the key does nothing" '! cmp -s "$TMP/norw/030.ppm" "$TMP/norw/010.ppm"'
[ $fail -eq 0 ] || { cat "$TMP"/*.log; exit 1; }
echo "linden_tape: $checks checks, $FRAMES frames replayed identically"
