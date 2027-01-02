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
# The same under each driver that reads operators itself, and with an ordinary list for the argument, whose first
# element is what does not end.
defs="$defs"'
(define run2 (\n (\f (\a (if (eq n 0) (f a) (run2 (sub n 1) f a))))))'
for driver in cpu native simd; do
  for arg in '(w -4)' '(cons (w -4) nil)'; do
    printf '(load "std/drivers/driver.lin")\n(set_driver "%s")\n%s\n(run2 2 (\\x ((\\y 7) x)) %s)\n' "$driver" "$defs" "$arg" > "$TMP/d.lin"
    for off in 1 ""; do
      checks=$((checks+1))
      out=$( (ulimit -v 3000000; env ${off:+LIN_FN_OFF=1} LIN_NO_CACHE=1 LIN_NATIVE_CACHE="$TMP/native" timeout 60 "$LIN_BIN" "$TMP/d.lin") 2>&1); rc=$?
      [ $rc = 0 ] && [ "$(echo "$out" | tail -1)" = "=> 7" ] || { echo "FAIL not_an_operator: $driver $arg ${off:+(compiler off)}: status $rc, '$(echo "$out" | tail -1 | head -c 80)'"; fail=1; }
    done
  done
done

[ $fail = 0 ] && echo "not_an_operator: OK ($checks checks)"
exit $fail
