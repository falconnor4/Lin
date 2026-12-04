#!/usr/bin/env bash
# A function prints, and the print ends (std/drivers/readback.c, WHAT FORCING WOULD UNFOLD FOR EVER).
#   The printer forces every position to reach a function's normal form, and under a binder an operator applied to
#   the bound variable cannot fold: it reduces to its pure meaning, a recursion over the bits, stuck on the variable,
#   whose normal form is infinite.  A program that was just `band` printed nothing, ever, on the net and compiled;
#   so did `(\x (add x 1))` and a recursive definition, and `num.neg` crashed.  An operator's call that mentions a
#   variable of the function being printed is printed as written, a recursion on one as `Y`; a closed one is still
#   computed.  Each case must print exactly this, compiled and on the net.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; n=0
check() {   # check <name> <want> <program>   (the want is the first line of stdout)
  printf '%s\n' "$3" > "$TMP/p.lin"
  for mode in fn net; do
    n=$((n + 1))
    if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null | head -1)
    else out=$(LIN_NO_CACHE=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null | head -1); fi
    [ "$out" = "$2" ] || { echo "print_functions: FAIL $1 ($mode): '${out:-nothing, in 20 s}' where the print is '$2'"; fail=1; }
  done
}
check band      '=> (\a (\b (band a b)))'        'band'
check add       '=> (\a (\b (add a b)))'         'add'
check partial   '=> (\a (band 3 a))'             '(band 3)'
check add1      '=> (\a (add a 1))'              '(\x (add x 1))'
check twice     '=> (\a (add a a))'              '(\x (add x x))'
check nested    '=> (\a (\b (mul (add a 1) b)))' '(\x (\y (mul (add x 1) y)))'
check if        '=> (\a (((eq a 0) 1) 2))'       '(\n (if (eq n 0) 1 2))'
check decided   '=> (\a (mul a 1))'              '(\a (if (eq 1 0) a (mul a 1)))'
check rec       '=> (\a (((eq a 0) 0) ((Y (\b (\c (((eq ? 0) 0) ((Y ?) (sub ? 1)))))) (sub a 1))))' \
  '(define f (\n (if (eq n 0) 0 (f (sub n 1)))))
f'
# closed calls are still computed: the answer, not the call
check closed    '=> (\a (a 3))'                  '(\f (f (add 1 2)))'
check closedrec '=> (\a (a 55))'                 '(define fib (\n (if (lt n 2) n (add (fib (sub n 1)) (fib (sub n 2))))))
(\f (f (fib 10)))'
check id        '=> (\a a)'                      '(\x x)'
# num.neg crashed the printer; its print is long, so only its start is pinned
printf 'num.neg\n' > "$TMP/p.lin"
for mode in fn net; do
  n=$((n + 1))
  if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); rc=$?
  else out=$(LIN_NO_CACHE=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); rc=$?; fi
  case "$out" in "=> (\a (((Y (\b"*) [ $rc = 0 ] || { echo "print_functions: FAIL num.neg ($mode): exit $rc"; fail=1; } ;;
    *) echo "print_functions: FAIL num.neg ($mode): '${out:0:80}' (exit $rc)"; fail=1 ;; esac
done
[ $fail = 0 ] && echo "print_functions: OK ($n runs: functions print, as written where their normal form is infinite)"
exit $fail
