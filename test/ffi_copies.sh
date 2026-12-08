#!/usr/bin/env bash
# A foreign call's value in a body the recursion copies is each copy's own, on the net as compiled
# (src/io.c, A CHOSEN COPY IS CHOSEN FOR EVERY WALK).
#   `fsin`, `fcos`, `ftan`, `fpow` and `fatan2` are calls, not operators.  In a loop body, an operator over one --
#   `(fmul (fcos (i2f i)) K)` -- is split per copy, and each copy's operand list was read past the copy it had chosen:
#   no value, so the fold went to the soft float's pure-Lin body, and one copy's `(add X X)` gave X + 0 (with a stray
#   `(\a a)` around the answer) where the compiled code gives 2X.
#   Each case prints a sum of exact float bits (x * 2^52, floored): the net's answer must be the compiled code's.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; n=0
K=4503599627370496.0
check() {   # check <name> <float expression of i>
  local X="(f2i (fmul $2 $K))"
  printf '%s\n' "(define go (\i (\acc (if (eq i 5) acc (go (add i 1) (add acc (add $X $X)))))))" "(go 1 0)" > "$TMP/p.lin"
  n=$((n + 1))
  local net fn
  net=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/p.lin" 2>&1)
  fn=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" "$TMP/p.lin" 2>&1)
  case "$fn" in "=> "[0-9-]*) ;; *) echo "ffi_copies: FAIL $1: compiled printed '$fn'"; fail=1; return ;; esac
  [ "$net" = "$fn" ] || { echo "ffi_copies: FAIL $1: net '$net', compiled '$fn'"; fail=1; }
}
check fcos   '(fcos (i2f i))'
check fsin   '(fsin (fmul (i2f i) 0.37))'
check ftan   '(ftan (fmul (i2f i) 0.3))'
check fpow   '(fpow (i2f i) 1.5)'
check fatan2 '(fatan2 (i2f i) 1.0)'
check sqrt   '(fsqrt (i2f i))'           # an operator, for comparison: it always agreed
[ $fail = 0 ] && echo "ffi_copies: OK ($n loops: a foreign call's value in each copy of a loop body is that copy's, on the net as compiled)"
exit $fail
