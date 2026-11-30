#!/usr/bin/env bash
# test/net_speculate.sh: a fold reads only the copy it is given (src/io.c, WHEN COPY 1 IS NOT A GUESS).
# `tri` picks its next step with `if` -- one of two lambdas -- and runs through one closure shared three ways.  The
# fold's operand read used to cross a fan of the closure's body by taking copy 1 and forcing it: here that copy was
# the recursive call of a call that had already ended at n = 0, so its `sub n 1` ran to -1, -2, ... and the program
# never returned.  Each program on the net alone and with the compiler, under a time bound, with its answer checked.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
TRI='(define tri (\n (\a ((if (eq n 0) (\a a) (\a (tri (sub n 1) (add a n)))) a))))'
n=0
check() {   # check <expression> <answer> [<definitions>, tri's by default]
  printf '%s\n%s\n' "${3:-$TRI}" "$1" > "$TMP/s.lin"
  for mode in net fn; do
    if [ $mode = net ]; then got=$(LIN_FN_OFF=1 timeout 60 "$LIN_BIN" "$TMP/s.lin" 2>&1); else got=$(timeout 60 "$LIN_BIN" "$TMP/s.lin" 2>&1); fi
    [ "$got" = "=> $2" ] || { echo "net_speculate: FAIL ($mode: $1 gave '${got:-nothing, in 60 s}', want $2)"; exit 1; }
    n=$((n + 1))
  done
}
check '((\f (add (f 0) (add (f 0) (f 1)))) (\x (tri x 0)))' 1
check '((\f (add (f 1) (add (f 2) (f 3)))) (\x (tri x 0)))' 10
check '(ssum (smap (\x (tri x 0)) (srange 0 10)))' 165
# (found by test/fuzz_net.py) r1's result is r2's accumulator, and r1's counter on the next call: read through a
# fan-in of the label the recursive call is copied under -- this call's copy or the next's -- r1's `eq n 0` took
# the wrong one and counted past 0 for good.  No sharing in the program at all: the net's own copying.
check '(r2 3 3)' 12 '(define r1 (\n (\a (if (eq n 0) a (r1 (sub n 1) (add a 0))))))
(define r2 (\n (\a (if (eq n 0) a (r2 (sub n 1) (r1 a 12))))))'
echo "net_speculate: OK ($n checks)"
