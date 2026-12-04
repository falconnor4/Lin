#!/usr/bin/env bash
# test/net_copy_labels.sh: a value copied whole gives each copy's inner fans labels of their own
# (std/drivers/copy.c).  Two copies of one closure that shares a variable inside are two duplications; with the
# label the core's rule keeps on both, one copy applied to the other annihilated the other's fans as if partners
# and printed a broken term (test/fuzz_net.py seed 29, reduced).  Each program must print `false`, on the net
# alone and with the compiler.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; n=0
check() {   # check <name> <program>
  printf '%s\n' "$2" > "$TMP/p.lin"
  for mode in net fn; do
    n=$((n + 1))
    if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null)
    else out=$(LIN_NO_CACHE=1 timeout 60 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); fi
    [ "$out" = "=> false" ] || { echo "net_copy_labels: FAIL $1 ($mode): '${out:-nothing, in 60 s}' where the answer is false"; fail=1; }
  done
}
# a closure applied to its own copy, the shared variable used twice inside
check let '(let ((w (\g (\x ((if x (\h true) (\h (h (h false)))) g))))) ((w (w (\y false))) false))'
# the same, the closures made by a recursion
check rec '(define r (\n (\g (if (eq n 0) g (r (sub n 1) (\x ((if x (\h true) (\h (h (h false)))) g)))))))
((r 2 (\y false)) false)'
[ $fail = 0 ] && echo "net_copy_labels: OK ($n runs: a closure meeting its own copy reads its own variable)"
exit $fail
