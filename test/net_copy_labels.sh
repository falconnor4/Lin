#!/usr/bin/env bash
# test/net_copy_labels.sh: a value copied whole gives each copy's inner fans labels of their own
# (std/drivers/copy.c).  Two copies of one closure that shares a variable inside are two duplications; with the
# label the core's rule keeps on both, one copy applied to the other annihilated the other's fans as if partners
# and printed a broken term (test/fuzz_net.py seed 29, reduced).  And a fan inside the value that carries the
# copier's OWN label is its partner, which the rule annihilates: copying through it printed `_` for a shared
# number (seed 6, reduced).  Each program must print its answer, on the net alone and with the compiler.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; n=0
check() {   # check <name> <program> [answer, default false]
  local want=${3:-false}
  printf '%s\n' "$2" > "$TMP/p.lin"
  for mode in net fn; do
    n=$((n + 1))
    if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null)
    else out=$(LIN_NO_CACHE=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); fi
    [ "$out" = "=> $want" ] || { echo "net_copy_labels: FAIL $1 ($mode): '${out:-nothing, in 60 s}' where the answer is $want"; fail=1; }
  done
}
# a closure applied to its own copy, the shared variable used twice inside
check let '(let ((w (\g (\x ((if x (\h true) (\h (h (h false)))) g))))) ((w (w (\y false))) false))'
# the same, the closures made by a recursion
check rec '(define r (\n (\g (if (eq n 0) g (r (sub n 1) (\x ((if x (\h true) (\h (h (h false)))) g)))))))
((r 2 (\y false)) false)'
# a let-shared number erased on one side of an `if` that chooses between lambdas: the copied values hold fans of
# the copier's own label (test/fuzz_net.py seed 6 program 113, reduced)
check own '(define r1 (\f (\n (if (eq n 0) (f 0) (band (f n) (r1 f (sub n 1)))))))
(define r3 (\n (if (lt n 2) ((\f7 (mul (f7 1) (add (band (f7 3) (f7 2)) (sub (f7 3) (f7 7))))) (\x4 (r1 (if (leq x4 n) (\x5 x4) (\x6 x6)) (band x4 7)))) (r3 0))))
(let ((v22 (r3 1))) ((let ((v33 (add v22 1))) (if (leq 5 4) (\x36 v33) (\x37 v22))) 3))' 0
[ $fail = 0 ] && echo "net_copy_labels: OK ($n runs: a closure meeting its own copy reads its own variable, a fan meeting its partner inside a value annihilates)"
exit $fail
