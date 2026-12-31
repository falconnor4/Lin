#!/bin/bash
# `\x ((\unused e) x)` HAS THE SHAPE OF AN OPERATOR'S HEAD, AND IS NOT ONE.  The arithmetic driver computed its
# argument, as an operand list, and a function that throws its argument away never returned if the argument never
# ended.  Each program here discards a recursion that does not end.
LIN_BIN=${1:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; checks=0
defs='(define r1 (\n (\g (if (eq n 0) g (r1 (sub n 1) (\x2 (g x2)))))))
(define w (\n (if (eq n 0) 0 (w (sub n 1)))))
(define k (\x ((\y 1) x)))'
check() {
  printf '%s\n%s\n' "$defs" "$1" > "$TMP/p.lin"
  for off in 1 ""; do
    checks=$((checks+1))
    out=$( (ulimit -v 2000000; env ${off:+LIN_FN_OFF=1} LIN_NO_CACHE=1 timeout 60 "$LIN_BIN" "$TMP/p.lin") 2>&1 | tr '\n' ' ')
    [ "$out" = "$2 " ] || { echo "FAIL not_an_operator: $1 ${off:+(compiler off)} printed '$out', not '$2'"; fail=1; }
  done
}
check '(k (w -4))' '=> 1'
check '(r1 1 (\x12 -3) (w -4))' '=> -3'
check '(r1 3 (\x12 -3) (w -4))' '=> -3'
check '(add (k (w -4)) 2)' '=> 3'
[ $fail = 0 ] && echo "not_an_operator: OK ($checks checks)"
exit $fail
