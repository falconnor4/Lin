#!/usr/bin/env bash
# ================================================================================
# The other players (std/linden/linden.c, THE OTHER PLAYERS): a game sends its words each frame and reads what the
# others sent through queries, in its pure update.  Natively, LINDEN_NET=loop is a host that answers each send with
# the game's own words as player 1, so test/linden_net.lin hears itself: the sum it prints says each query answered
# what was sent (the player's number, an integer, a float, 0 past the words and past the players), the same with
# the function compiler on and off.  Alone (no LINDEN_NET) it hears no one.  And a turn that sends is compiled as a
# turn that waits twice, and draws what the net draws.
# usage: test/linden_net.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f std/linden/linden.so ]; then
  make -s std/linden/linden.so >/dev/null 2>&1 || { echo "linden_net: SKIP (std/linden/linden.so cannot be built)"; exit 0; }
fi
fail=0
run() {   # game, env... -> what it printed
  local game=$1; shift
  env "$@" LINDEN_HEADLESS=1 LINDEN_FRAMES=10 LIN_NATIVE_CACHE="$TMP/cache" timeout 300 "$LIN_BIN" "$game" 2>"$TMP/err"
}
# frames 0..9, each hearing player 1 (1000000), its frame number (1000 t) and half of it, tenfold (5 t); one other player
want=110045225
for e in X=1 LIN_FN_OFF=1 LIN_STEP_WAIT_OFF=1; do
  got=$(run test/linden_net.lin LINDEN_NET=loop $e)
  [ "$got" = "$want" ] || { echo "FAIL: heard $got with $e, want $want"; tail -3 "$TMP/err"; fail=1; }
done
got=$(run test/linden_net.lin)
[ "$got" = 0 ] || { echo "FAIL: alone, heard $got"; fail=1; }
# the turn, compiled: it ends with io_done (a print in the turn is not compiled), and its picture shows what it heard
sed 's/(io_print (result (update s n)) (\\_ io_done))/io_done/' test/linden_net.lin > "$TMP/turn.lin"
run "$TMP/turn.lin" LINDEN_NET=loop LIN_FN_DEBUG=1 LINDEN_PPM="$TMP/c.ppm" >/dev/null
grep -q "step: compiled as its parts (2 waits in a row)" "$TMP/err" || { echo "FAIL: a turn that sends was not compiled"; grep "step:" "$TMP/err"; fail=1; }
run "$TMP/turn.lin" LINDEN_NET=loop LIN_STEP_WAIT_OFF=1 LINDEN_PPM="$TMP/n.ppm" >/dev/null
run "$TMP/turn.lin" LINDEN_PPM="$TMP/a.ppm" >/dev/null
[ -s "$TMP/c.ppm" ] && cmp -s "$TMP/c.ppm" "$TMP/n.ppm" || { echo "FAIL: the compiled turn's picture is not the net's"; fail=1; }
cmp -s "$TMP/c.ppm" "$TMP/a.ppm" && { echo "FAIL: the picture is the same alone: nothing was heard"; fail=1; }
if [ $fail = 0 ]; then echo "linden_net: OK (sent and heard back through the queries, compiled and on the net; a turn that sends compiled)"; fi
exit $fail
