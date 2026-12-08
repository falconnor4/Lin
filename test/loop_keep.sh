#!/usr/bin/env bash
# ================================================================================
# A compiled loop's state, kept between turns (A LOOP'S STATE, KEPT HERE, std/drivers/fn.c).
# --------------------------------------------------------------------------------
# When every part of a loop's turn is compiled, its next state stays in the function compiler's heap
# and the net holds a token in its place.  This game's turn waits for a frame four times in five, and
# on the fifth prints and goes on without one -- a turn the compiled step hands back to the runner, so
# the kept state must be written out onto the net first, and kept again from the next turn.  Its
# state carries a list that grows every frame (the kept heap is reclaimed as it grows).  Everything it
# prints and every frame it draws must be the same as with the state written out every turn
# (LIN_STEP_KEEP_OFF) and as on the net (LIN_FN_OFF), a state holding a vector included.
# usage: test/loop_keep.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f std/linden/linden.so ]; then
  make -s std/linden/linden.so >/dev/null 2>&1 || { echo "loop_keep: SKIP (std/linden/linden.so cannot be built)"; exit 0; }
fi
cat > "$TMP/g.lin" <<'LIN'
(load "std/std.lin")
(load "std/linden/linden.lin")
(datatype (Trail a) (trail (pts list a) (n num)))
(datatype W (w (x num) (t num) (tr Trail num)))
(define draw (\x (linden.frame 32 24 (linden.clear 0 (linden.rect (mod x 28) 4 4 4 16777215 nil)))))
(define long (\tr (match tr ((trail ps n) n))))
(define turn (\s (match s ((w x t tr)
  (if (gt t 60) (io_print (long tr) io_done)
  (if (eq (mod t 5) 4) (io_print t (io_next (w x (add t 1) tr)))
    (linden.play (draw x) (\keys (io_next (w (add x (add 1 (band keys 3))) (add t 1)
      (match tr ((trail ps n) (trail (cons x ps) (add n 1))))))))))))))
(linden.run turn (w 0 0 (trail nil 0)))
LIN
play() {   # tag, env...
  local tag=$1; shift; mkdir -p "$TMP/$tag"
  env "$@" LINDEN_HEADLESS=1 LINDEN_FPS=0 LINDEN_KEYS=0,1,2,3,0,2 LINDEN_PPM="$TMP/$tag/%03d.ppm" LIN_NATIVE_CACHE="$TMP/cache" \
    timeout 600 "$LIN_BIN" "$TMP/g.lin" > "$TMP/$tag.out" 2> "$TMP/$tag.log"
}
play kept LIN_FN_DEBUG=2
play unkept LIN_STEP_KEEP_OFF=1
play net LIN_FN_OFF=1
fail=0; checks=0
check() { checks=$((checks + 1)); if eval "$2"; then :; else echo "FAIL: $1"; fail=1; fi; }
check "the loop prints what the net prints" 'cmp -s "$TMP/kept.out" "$TMP/net.out" && [ -s "$TMP/net.out" ]'
check "kept and written out every turn print the same" 'cmp -s "$TMP/kept.out" "$TMP/unkept.out"'
check "the frames are the net's" 'diff -rq "$TMP/kept" "$TMP/net" >/dev/null && [ "$(ls "$TMP/net" | wc -l)" -gt 40 ]'
check "the turn is compiled" 'grep -q "step: compiled as its parts" "$TMP/kept.log"'
check "the state is kept between turns" '[ "$(grep -c "step: the next state kept" "$TMP/kept.log")" -gt 30 ]'
check "a turn that does not wait gets the state written out" 'grep -q "step: the state written out to the net" "$TMP/kept.log"'
# a state holding a vector, changed every turn: kept with it (no frames: the turn prints and goes on)
cat > "$TMP/v.lin" <<'LIN'
(datatype G (g (t num) (cells vec num)))
(define turn (\s (match s ((g t cs)
  (if (gt t 6) (io_print (afold add 0 cs) io_done)
    (io_print (aget cs 1) (io_next (g (add t 1) (aset cs 1 (add (aget cs 1) t))))))))))
(io_loop (g 0 (array 4 0)) turn)
LIN
LIN_FN_DEBUG=2 LIN_NATIVE_CACHE="$TMP/cache" "$LIN_BIN" "$TMP/v.lin" > "$TMP/v.out" 2> "$TMP/v.log"
LIN_STEP_KEEP_OFF=1 LIN_NATIVE_CACHE="$TMP/cache" "$LIN_BIN" "$TMP/v.lin" > "$TMP/vu.out" 2>&1
LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/v.lin" > "$TMP/vn.out" 2>&1
# (on the net, the turn is copied from a step that shares the vector's code with the state: the step's own
#  variable reaches that code through fans, and the copy must bind it -- the smallest loop that showed it)
printf '%s\n' '(io_loop (aset (array 1 4) 0 1) (\v (io_print (aget v 0) io_done)))' > "$TMP/v1.lin"
LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/v1.lin" > "$TMP/v1.out" 2>&1
# (0, 0+0, 0+1, 1+2, 3+3, 6+4, 10+5, then the sum 15+6)
check "a vector in the state: the right prints, kept and written out" '[ "$(cat "$TMP/v.out")" = "00136101521" ] && cmp -s "$TMP/v.out" "$TMP/vu.out"'
check "a vector in the state: the same prints on the net" 'cmp -s "$TMP/v.out" "$TMP/vn.out" && [ "$(cat "$TMP/v1.out")" = "1" ]'
check "a vector in the state is kept" '[ "$(grep -c "step: the next state kept" "$TMP/v.log")" -ge 6 ]'
[ $fail -eq 0 ] || { tail -n 5 "$TMP"/*.log; cat "$TMP"/*.out; exit 1; }
echo "loop_keep: OK ($checks checks: $(grep -c "step: the next state kept" "$TMP/kept.log") turns kept, $(grep -c "step: the state written out" "$TMP/kept.log") written out, the same prints and frames as on the net)"
