#!/usr/bin/env bash
# The function compiler reads a value once, however many ways it tries to read it (std/drivers/fn.c, markers).
#   Reading a value as a number, a boolean or a list each starts by applying it to the cell markers, and the compiler
#   tries the three in turn; each application reaches the value's parts, read the same way, so the work multiplied at
#   every level of nesting -- and a number's bits are levels.  (\x6 (r1 (band x6 7) (div x6 (r4 2 x6)))) used four
#   times took 0.8 s compiled for x = 256, 5 s for 512 and never finished for 1024 (test/fuzz_net.py seed 10 program
#   91, reduced), where the net alone answers in milliseconds.  Each program here must print its answer, compiled
#   and on the net, within the time a few compiles take -- the large x and the original program would not end.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
D='(define r1 (\n (\a ((if (leq n 0) (\a a) (\a (r1 (sub n 1) (mul a (let ((v2 n)) v2))))) a))))
(define r4 (\n (\a ((if (eq n 0) (\b ((\x5 b) n)) (\b (r4 (sub n 1) (bxor b n)))) a))))'
fail=0; n=0
check() {   # check <name> <want> <program>
  printf '%s\n%s\n' "$D" "$3" > "$TMP/p.lin"
  for mode in fn net; do
    n=$((n + 1))
    if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null)
    else out=$(LIN_NO_CACHE=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); fi
    [ "$out" = "$2" ] || { echo "fn_markers_once: FAIL $1 ($mode): '${out:-nothing, in 20 s}' where the answer is '$2'"; fail=1; }
  done
}
for x in 256 65536; do
  check "x=$x" '=> 4' "((\f7 (add (add (f7 2) (f7 3)) (add (f7 $x) (f7 4)))) (\x6 (r1 (band x6 7) (div x6 (r4 2 x6)))))"
done
check seed10 '=> 721' '((\f7 (bor (bor (bor (f7 6) (f7 2)) (f7 9)) (bxor (add (f7 (add (f7 2) ((\f9 (f9 6)) (\x8 (r1 (band x8 7) 3))))) (f7 0)) (sub (f7 (mod (let ((v10 10)) v10) (f7 -3))) (f7 (let ((v11 (\x12 (\y13 y13)))) (f7 -1))))))) (\x6 (r1 (band x6 7) (div x6 (band (band x6 x6) (r4 2 x6))))))'
[ $fail = 0 ] && echo "fn_markers_once: OK ($n runs: a number's bits do not multiply the compiler's reads)"
exit $fail
