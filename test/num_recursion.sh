#!/usr/bin/env bash
# ================================================================================
# Recursion over numbers built by recursion, on the drivers AND on the pure net.
# --------------------------------------------------------------------------------
# This began as the executable form of a defect found while building examples/linden: an addition over
# a numeral whose cells came from `pred`'s borrow branch (a chain whose tail is itself a recursive call)
# never reached WHNF.  The numerals it was written against (`_padd`, `num.empty?`, `num.hd`) have since
# been replaced by 64-bit two's complement bit chains (std/num.lin), so the old cases no longer named
# anything, and the chain's internals cannot be called from a typed program at all.  What is left of the
# defect is its SHAPE, and that is what this holds:
#
#   `pred` of a `pred`, an addition over `pred`'s results, and recursions whose counter or accumulator is
#   itself the result of a recursion -- each with a known literal answer.
#
# Every case runs twice.  With the drivers, arith folds the numbers and fn may compile the recursions.
# On the PURE NET -- a std directory whose drivers/ lacks arith, fn, native, simd and gpu -- every number
# is a chain of bits and every operation is std/num.lin's Scott recursion reduced by interactions alone,
# which is where the original defect lived and which nothing else in the suite runs.
#
# Each case has its own timeout, so a stall fails this test rather than hanging the run.
#
# Usage: test/num_recursion.sh [LIN_BIN] [LIN_STD_DIR]     (defaults as test/common.sh)
# ================================================================================
set -u
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
# the pure net: every std file, and every driver but the ones that fold or compile numbers
PURE="$TMP/std"; mkdir -p "$PURE/drivers"
for f in "$STD_DIR"/*; do [ "$(basename "$f")" = drivers ] || ln -s "$f" "$PURE/"; done
for f in "$STD_DIR"/drivers/*; do
  case "$(basename "$f")" in arith.*|fn.*|native.*|simd.*|gpu.*) ;; *) ln -s "$f" "$PURE/drivers/" ;; esac
done

pass=0; fail=0
run () { # run <label> <want> <program>
  local label=$1 want=$2 prog=$3 mode dir got rc
  printf '%s\n' "$prog" > "$TMP/p.lin"
  for mode in drivers pure; do
    dir=$STD_DIR; [ "$mode" = pure ] && dir=$PURE
    got=$(LIN_STD_DIR="$dir" LIN_STD="$dir/std.lin" timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); rc=$?
    got=${got#=> }
    if [ "$rc" = 124 ]; then fail=$((fail+1)); printf 'STALL %-8s %-40s (no value in 60 s)\n' "$mode" "$label"
    elif [ "$got" = "$want" ]; then pass=$((pass+1)); printf 'PASS  %-8s %-40s %s\n' "$mode" "$label" "$got"
    else fail=$((fail+1)); printf 'FAIL  %-8s %-40s got %s want %s\n' "$mode" "$label" "$got" "$want"; fi
  done
}

run 'pred (pred 2)'                    0  '(pred (pred 2))'
run 'is_zero (pred (pred 2))'          1  '(io_print (ifl (num.is_zero (num.pred (num.pred 2))) (\_ 1) (\_ 0)) io_done)'
run 'is_zero (pred (pred (pred 2)))'   0  '(io_print (ifl (num.is_zero (num.pred (num.pred (num.pred 2)))) (\_ 1) (\_ 0)) io_done)'
run 'pred (pred (add 2 0))'            0  '(pred (pred (add 2 0)))'
run 'add over pred borrows'            10 '(add (pred 4) (pred 8))'
run 'sub of a negative pred'           7  '(sub 5 (pred (pred 0)))'
run 'counter built by add'             7  '(define down (\n (if (is_zero n) 7 (down (pred n)))))
(down (add 2 1))'
run 'count down, add up'               5  '(define cnt (\n (if (is_zero n) 0 (add 1 (cnt (pred n))))))
(cnt (add 3 2))'
run 'counter built by a recursion'     6  '(define mk (\n (if (is_zero n) 0 (add 2 (mk (pred n))))))
(define down (\n (\a (if (is_zero n) a (down (pred n) (add a 1))))))
(down (mk 3) 0)'

printf -- '------------------------------------------------------------------------\n'
printf 'num_recursion: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" = 0 ]
