#!/usr/bin/env bash
# test/net_instance_labels.sh: each call of a recursive definition copies the definition's own sharing under labels
# of its own (net_call_label, src/net.c).  A recursion that wraps its closure argument once per call -- (r1 n g)
# passing (\x ... (g ..) .. (g ..)) on -- leaves one copy of the closure's sharing per call, all under the ONE
# label the program gave it, and two calls' copies then met as partners: the program printed nothing
# (test/fuzz_net.py seed 29, reduced; issue #44).  Each program must print its answer on the net alone and with the
# compiler.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; n=0
check() {   # check <name> <answer> <program>
  printf '%s\n' "$3" > "$TMP/p.lin"
  for mode in net fn; do
    n=$((n + 1))
    if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null)
    else out=$(LIN_NO_CACHE=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); fi
    [ "$out" = "=> $2" ] || { echo "net_instance_labels: FAIL $1 ($mode): '${out:-nothing, in 60 s}' where the answer is $2"; fail=1; }
  done
}
# the closure uses its argument twice inside, once per branch
check wrap 0 '(define r1 (\n (\g (if (leq n 0) g (r1 (sub n 1) (\x2 (if (leq 5 x2) (g 7) (add (g 7) (g 0)))))))))
(r1 2 (\x13 0) 0)'
# the same with the branches lifted out (what the lift pass makes of it)
check lifted 0 '(define r1 (\n (\g (if (leq n 0) g (r1 (sub n 1) (\x2 ((if (leq 5 x2) (\g (g 7)) (\g (add (g 7) (g 0)))) g)))))))
(r1 2 (\x13 0) 0)'
# the use through a local function, and three calls
check local 0 '(define r1 (\n (\g (if (leq n 0) g (r1 (sub n 1) (\x2 (if (leq n x2) ((\f4 (f4 7)) g) ((\f5 (bor (f5 7) (f5 0))) g))))))))
(r1 3 (\x13 0) 0)'
# one recursion's calls inside another's: an instance of an instance
check nested 0 '(define r1 (\f (\n (if (eq n 0) (f 2) (bor (f n) (r1 f (sub n 1)))))))
(define r2 (\n (\g (if (eq n 0) g (r2 (sub n 1) (\x3 ((\f5 (f5 x3)) (\x4 (r1 g x4)))))))))
(r2 2 (\x16 0) 11)'
# the result read by an operator the definition also uses: the definition shares the operator's code with the rest
# of the program, and the walk that marks its labels stops at that fan instead of giving up (test/fuzz_net.py seed 29)
check shared_op 0 '(define r1 (\n (\g (if (leq n 0) g (r1 (sub n 1) (\x2 (if (leq n x2) ((\f4 (f4 7)) g) ((\f5 (bor (f5 7) (f5 0))) g))))))))
(add (r1 2 (\x13 0) 0) 0)'
# a closure that calls another recursion, applied to a computed argument (seeds 5 and 10, reduced)
check computed_arg 0 '(define r1 (\f (\n (if (eq n 0) (f 2) (bor (f 0) (r1 f 0))))))
(define r2 (\n (\g (if (eq n 0) g (r2 (sub n 1) (\x3 ((\f5 (f5 x3)) (\x4 (r1 g x4)))))))))
(r2 2 (\x16 0) (if (eq 12 2) 11 9))'
check computed_arg2 0 '(define r1 (\f (\n (if (eq n 0) (f 0) (add (f n) (r1 f 0))))))
(define r2 (\n (\g (if (leq n 0) g (r2 (sub n 1) (\x3 (r1 g x3)))))))
((\f7 (f7 5)) (\x4 (r2 x4 ((\x5 (\y6 0)) 0) (if (eq 0 8) 0 x4))))'
[ $fail = 0 ] && echo "net_instance_labels: OK ($n runs: each call reads its own copy of the closure it was passed)"
exit $fail
