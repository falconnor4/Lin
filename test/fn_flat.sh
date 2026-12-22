#!/usr/bin/env bash
# LISTS AS VECTORS (std/drivers/fn.c): a unit's lists that are only walked front to back and built at the back are
# compiled as owned vectors -- a cursor parameter becomes the vector and an index, a builder pushes onto an
# accumulator -- and any list the pass cannot follow stays cells.  Each program here is run three ways: compiled
# (the pass on), compiled with LIN_FN_NOFLAT=1 (cells everywhere) and on the net alone (LIN_FN_OFF=1); the three
# must agree, and the compiled run must have made some list a vector.
#   - sums, a dot product of two cursors walked together, a rest handed on (`skip`), a builder that doubles;
#   - a filter (a builder that pushes on one branch only), a map, a loop that rebuilds its list each turn;
#   - a list the unit hands back (made cells again for the host), built by reversing onto an accumulator;
#   - a list of lists: the rows are vectors, the outer list whatever the pass can prove.
# And bench/spectralnorm.lin, whose rows are the case this was written for: its answer, its loops vectors; and
# bench/nbody.lin, a list of records, compiled without a decline.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
n=0; fail=0; pass=0
check() {   # name, program, expected value
  n=$((n+1)); printf '%s\n' "$2" > "$TMP/p$n.lin"
  local f c t v
  f=$(timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | tail -1)
  c=$(LIN_FN_NOFLAT=1 timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | tail -1)
  t=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | tail -1)
  v=$(LIN_FN_DEBUG=1 timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | grep -c 'LISTS AS VECTORS\|built by apush')
  for m in "flat:$f" "cells:$c" "net:$t"; do
    if [ "${m#*:}" != "=> $3" ]; then echo "fn_flat: $1 (${m%%:*}): got '${m#*:}', want '=> $3'"; fail=1; else pass=$((pass+1)); fi
  done
  if [ "$v" -lt 1 ]; then echo "fn_flat: $1: no list was made a vector"; fail=1; else pass=$((pass+1)); fi
}
check "cursors, a dot product, a rest handed on, a builder" '(load "std/std.lin")
(define build (\n (\acc (if (eq n 0) acc (build (sub n 1) (cons n acc))))))
(define upto (\i (\n (if (eq i n) nil (cons (mul i i) (upto (add i 1) n))))))
(define sum (\l (\acc (match l (nil acc) ((cons h t) (sum t (add acc h)))))))
(define dbl (\l (match l (nil nil) ((cons h t) (cons (mul 2 h) (dbl t))))))
(define dot (\x (\y (\acc (match x (nil acc) ((cons h t) (match y (nil acc) ((cons g s) (dot t s (add acc (mul h g)))))))))))
(define skip (\l (match l (nil nil) ((cons h t) t))))
(define len (\l (\n (match l (nil n) ((cons h t) (len t (add n 1)))))))
(let ((u (upto 0 50)) (v (dbl (skip (upto 3 40)))))
  (add (mul 1000000 (sum v 0)) (add (mul 1000 (len (skip u) 0)) (dot u v 0))))' '41081414476'
check "a filter and a map, rebuilt each turn" '(load "std/std.lin")
(define upto (\i (\n (if (eq i n) nil (cons i (upto (add i 1) n))))))
(define keep (\l (match l (nil nil) ((cons h t) (if (eq (mod h 3) 0) (cons h (keep t)) (keep t))))))
(define sq (\l (match l (nil nil) ((cons h t) (cons (mul h h) (sq t))))))
(define sum (\l (\acc (match l (nil acc) ((cons h t) (sum t (add acc h)))))))
(define iter (\k (\l (if (eq k 0) l (iter (sub k 1) (sq (keep l)))))))
(sum (iter 2 (upto 0 200)) 0)' '21064026753'
check "a list handed back, reversed onto an accumulator" '(load "std/std.lin")
(define upto (\i (\n (if (eq i n) nil (cons i (upto (add i 1) n))))))
(define rev (\l (\acc (match l (nil acc) ((cons h t) (rev t (cons h acc)))))))
(define inc (\l (match l (nil nil) ((cons h t) (cons (add h 1) (inc t))))))
(inc (rev (upto 0 6) nil))' '[6 5 4 3 2 1]'
check "a list of lists" '(load "std/std.lin")
(define upto (\i (\n (if (eq i n) nil (cons i (upto (add i 1) n))))))
(define rows (\i (\n (if (eq i n) nil (cons (upto 0 i) (rows (add i 1) n))))))
(define sum (\l (\acc (match l (nil acc) ((cons h t) (sum t (add acc h)))))))
(define sums (\ls (match ls (nil nil) ((cons r rs) (cons (sum r 0) (sums rs))))))
(sum (sums (rows 0 30)) 0)' '4060'
got=$(timeout 300 "$LIN_BIN" bench/spectralnorm.lin 2>&1 | tail -1)
if [ "$got" != "=> 784791279" ]; then echo "fn_flat: spectralnorm: got '$got'"; fail=1; else pass=$((pass+1)); fi
v=$(LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" bench/spectralnorm.lin 2>&1 | grep -c 'LISTS AS VECTORS')
if [ "$v" -lt 4 ]; then echo "fn_flat: spectralnorm: its rows were not made vectors ($v)"; fail=1; else pass=$((pass+1)); fi
# A list of records is a guess the rest of the compiler refuses: bench/nbody.lin's bodies, read back from a vector as
# numbers, are taken apart as Bodies.  The attempt is made again with the lists cells, and the unit is not declined.
got=$(LIN_NATIVE_CACHE="$TMP/nb" LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" bench/nbody.lin 2>&1)
if ! printf '%s\n' "$got" | grep -q '^=> -169267133$'; then echo "fn_flat: nbody: wrong answer"; fail=1; else pass=$((pass+1)); fi
if printf '%s\n' "$got" | grep -q '^fn: declined: '; then echo "fn_flat: nbody: a unit was declined"; printf '%s\n' "$got" | grep '^fn: declined: '; fail=1; else pass=$((pass+1)); fi
# A FLOAT FOLD OVER A VECTOR is a counted loop (see emit_float_fold): the same bits, added in the same order -- with
# terms that do not add up associatively, an empty list, a second index moving beside the cursor, and a rest handed on.
floats='(load "std/std.lin")
(define upto (\i (\n (if (eq i n) nil (cons (fdiv 1.0 (i2f (add i 3))) (upto (add i 1) n))))))
(define big (\n (\v (if (eq n 0) v (big (sub n 1) (cons (fmul 10000000000.0 (i2f n)) v))))))
(define fsum (\l (\j (\acc (match l (nil acc) ((cons h t) (fsum t (add j 1) (fadd acc (fdiv h (i2f j))))))))))
(define skip (\l (match l (nil nil) ((cons h t) t))))
(let ((u (big 40 (upto 0 1000))))
  (f2i (fmul 1000.0 (fadd (fsum u 1 0.0) (fadd (fsum (skip (skip u)) 7 0.5) (fsum (upto 0 0) 1 2.5))))))'
printf '%s\n' "$floats" > "$TMP/fl.lin"
want=$(LIN_FN_OFF=1 timeout 300 "$LIN_BIN" "$TMP/fl.lin" 2>&1 | tail -1)
got=$(LIN_NATIVE_CACHE="$TMP/fl" LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$TMP/fl.lin" 2>&1)
if [ "$(printf '%s\n' "$got" | tail -1)" != "$want" ]; then echo "fn_flat: float fold: got '$(printf '%s\n' "$got" | tail -1)', the net '$want'"; fail=1; else pass=$((pass+1)); fi
if ! printf '%s\n' "$got" | grep -q 'a counted loop'; then echo "fn_flat: float fold: no counted loop"; fail=1; else pass=$((pass+1)); fi
echo "fn_flat: $pass checks passed"
exit $fail
