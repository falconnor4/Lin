#!/usr/bin/env bash
# ================================================================================
# examples/linden/moss.lin: a game whose world holds a vector, kept in the compiled step's memory.
# --------------------------------------------------------------------------------
# The clearing is a vector of cells inside the world, changed every frame.  The world stays in the
# function compiler's heap between frames (A LOOP'S STATE, KEPT HERE, std/drivers/fn.c), the vector
# included; every frame it draws must be the same as with the world written out to the net and read
# back every frame (LIN_STEP_KEEP_OFF).  With rewind on, a history of worlds -- each with its own
# vector -- is kept the same way, and holding the rewind key shows frames the game already drew.
# usage: test/linden_moss.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f std/linden/linden.so ]; then
  make -s std/linden/linden.so >/dev/null 2>&1 || { echo "linden_moss: SKIP (std/linden/linden.so cannot be built)"; exit 0; }
fi
K=0,1,1,1,1,4,4,4,4,2,2,2,2,8,8,8,8,8,8,1,1,1
R=65536                                          # key_rewind
play() {   # tag, frames, keys, env...
  local tag=$1 frames=$2 keys=$3; shift 3; mkdir -p "$TMP/$tag"
  env "$@" LINDEN_HEADLESS=1 LINDEN_FPS=0 LINDEN_FRAMES="$frames" LINDEN_KEYS="$keys" LINDEN_PPM="$TMP/$tag/%04d.ppm" \
    LIN_NATIVE_CACHE="$TMP/cache" timeout 600 "$LIN_BIN" examples/linden/moss.lin > "$TMP/$tag.out" 2> "$TMP/$tag.log"
}
sums() { (cd "$TMP/$1" && md5sum ./*.ppm); }
play kept 400 "$K" LIN_FN_DEBUG=2
play unkept 400 "$K" LIN_STEP_KEEP_OFF=1
play rewind 150 "$K,$K,$K,$K,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R,$R" LINDEN_REWIND=30
fail=0; checks=0
check() { checks=$((checks + 1)); if eval "$2"; then :; else echo "FAIL: $1"; fail=1; fi; }
check "every frame is drawn" '[ "$(ls "$TMP/kept" | wc -l)" -eq 400 ] && [ "$(ls "$TMP/rewind" | wc -l)" -eq 150 ]'
check "kept and written out every frame draw the same" '[ "$(sums kept)" = "$(sums unkept)" ]'
check "the turn is compiled" 'grep -q "step: compiled as its parts" "$TMP/kept.log"'
check "the world, its vector included, is kept between frames" '[ "$(grep -c "step: the next state kept" "$TMP/kept.log")" -gt 390 ]'
check "the moss changes the picture" '! cmp -s "$TMP/kept/0050.ppm" "$TMP/kept/0300.ppm"'
# (the keys rewind from frame 88: every frame shown while it is held is one drawn before it)
check "rewinding shows frames already drawn" '(f=$(md5sum < "$TMP/rewind/0105.ppm"); for i in $(seq -f %04g 0 87); do [ "$(md5sum < "$TMP/rewind/$i.ppm")" = "$f" ] && exit 0; done; exit 1)'
[ $fail -eq 0 ] || { tail -n 5 "$TMP"/*.log; exit 1; }
echo "linden_moss: OK ($checks checks: $(grep -c "step: the next state kept" "$TMP/kept.log") of 400 frames kept, the same frames as written out every frame; rewind)"
