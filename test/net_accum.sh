#!/usr/bin/env bash
# test/net_accum.sh: reading a list an accumulator built is linear on the net (src/main.c, A BRANCH TAKES WHAT IT
# SHARES).  The accumulator was shared by the two arms of a match, and each call left that fan half-erased on it:
# reading the list back went through all of them, n^2 interactions.  Measured as the growth of the interactions
# fired from n = 400 to n = 800 (2 is linear, 4 quadratic), the net alone, with the answer checked -- for an
# accumulator a match passes on (reversing a list) and for one an `if` passes on (building one).
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
REV='(define upto (\n (if (eq n 0) nil (cons n (upto (sub n 1))))))
(define rev (\l (\acc (match l ((cons h t) (rev t (cons h acc))) (nil acc)))))
(define sum (\l (match l ((cons h t) (add h (sum t))) (nil 0))))
(sum (rev (upto N) nil))'
BUILD='(define build (\n (\acc (if (eq n 0) acc (build (sub n 1) (cons n acc))))))
(define sum (\l (match l ((cons h t) (add h (sum t))) (nil 0))))
(sum (build N nil))'
fired() {   # fired <program> <n>: the answer and the interactions fired
  printf '%s\n' "${1//N/$2}" > "$TMP/r.lin"
  LIN_FN_OFF=1 LIN_WAVE_STATS=1 timeout 120 "$LIN_BIN" "$TMP/r.lin" 2>&1 | tr '\n' ' ' | sed -n 's/^=> \([0-9]*\).*fired=\([0-9]*\).*/\1 \2/p'
}
msg=
for what in rev build; do
  if [ $what = rev ]; then prog=$REV; else prog=$BUILD; fi
  read a4 f4 <<< "$(fired "$prog" 400)"; read a8 f8 <<< "$(fired "$prog" 800)"
  [ "${a4:-}" = 80200 ] && [ "${a8:-}" = 320400 ] || { echo "net_accum: FAIL ($what: answers '${a4:-}' '${a8:-}', want 80200 320400)"; exit 1; }
  # (below 3: twice the length is at most three times the work -- linear with room, never the quadratic 4)
  awk -v a="$f4" -v b="$f8" 'BEGIN { exit !(b < 3 * a) }' || { echo "net_accum: FAIL ($what: fired $f4 then $f8: quadratic)"; exit 1; }
  msg="$msg $what $f4 then $f8,"
done
echo "net_accum: OK (400 then 800 cells on the net, interactions:${msg%,})"
