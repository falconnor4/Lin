#!/usr/bin/env bash
# A function prints, and the print ends (std/drivers/readback.c, WHAT FORCING WOULD UNFOLD FOR EVER).
#   The printer forces every position to reach a function's normal form, and under a binder an operator applied to
#   the bound variable cannot fold: it reduces to its pure meaning, a recursion over the bits, stuck on the variable,
#   whose normal form is infinite.  A program that was just `band` printed nothing, ever, on the net and compiled;
#   so did `(\x (add x 1))` and a recursive definition, and `num.neg` crashed.  An operator's call that mentions a
#   variable of the function being printed is printed as written, a recursion on one as `Y`; a closed one is still
#   computed.  An operator's call reached through a copy -- every accumulator recursion applied to a number -- was
#   handed to its pure meaning as the printer forced the copy, and never printed either.  Each case must print exactly
#   this, compiled and on the net.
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
    [ "$out" = "$2" ] || { echo "print_functions: FAIL $1 ($mode): '$(printf '%.120s' "${out:-nothing, in 20 s}")' where the print is '$2'"; fail=1; }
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
# inside Y each variable is its own copy's: a walk leaves a fan by the copy it entered (std/drivers/readback.c,
# WHICH COPY THE WALK IS IN) -- always leaving by the first read the outer copy's, printed as `?`
check rec       '=> (\a (((eq a 0) 0) ((Y (\b (\c (((eq c 0) 0) (b (sub c 1)))))) (sub a 1))))' \
  '(define f (\n (if (eq n 0) 0 (f (sub n 1)))))
f'
# closed calls are still computed: the answer, not the call
check closed    '=> (\a (a 3))'                  '(\f (f (add 1 2)))'
check closedrec '=> (\a (a 55))'                 '(define fib (\n (if (lt n 2) n (add (fib (sub n 1)) (fib (sub n 2))))))
(\f (f (fib 10)))'
check id        '=> (\a a)'                      '(\x x)'
# an operator's call reached through a COPY: the fold waiting for the variable was handed to beta, whose body is the
# recursion over the bits (std/drivers/arith.c, lin_readback_depth); an accumulator recursion is the common case
G='(define g (\n (\a (if (eq n 0) a (g (sub n 1) (mul a n))))))
(define s (\n (\a (if (eq n 0) a (s (sub n 1) (add a (mul n n)))))))
(define h (\n (\a (\b (if (eq n 0) (add a b) (h (sub n 1) b (add a b)))))))'
check shared    '=> (\a (mul a 2))'               '(\a ((\x (if (eq 0 0) x x)) (mul a 2)))'
check sharednest '=> (\a (mul (mul a 2) 1))'      '(\a ((\x (if (eq 0 0) x x)) (mul (mul a 2) 1)))'
check acc1      '=> (\a (mul a 1))'               "$G
(g 1)"
check acc8      '=> (\a (mul (mul (mul (mul (mul (mul (mul (mul a 8) 7) 6) 5) 4) 3) 2) 1))' "$G
(g 8)"
check accsum    '=> (\a (add (add (add (add a 16) 9) 4) 1))' "$G
(s 4)"
check acctwo    '=> (\a (add (add a (add 1 a)) (add (add 1 a) (add a (add 1 a)))))' "$G
(h 3 1)"
check recacc    '=> (\a (\b ((((eq a 0) (\c c)) (\c (((Y (\d (\e (\f ((((eq e 0) (\g g)) (\g ((d (sub e 1)) (mul g e)))) f))))) (sub a 1)) (mul c a)))) b)))' "$G
g"
check accrec    '=> (\a (((Y (\b (\c (\d ((((eq c 0) (\e e)) (\e ((b (sub c 1)) (mul e c)))) d))))) a) 1))' "$G
(\x (g x 1))"
check accclosed '=> (\a (a 120))'                 "$G
(\f (f (g 5 1)))"
# the work grew by a factor per level of the accumulator (depth 6: 6 s, depth 8: never); depth 200 must print
printf '%s\n(g 200)\n' "$G" > "$TMP/p.lin"
for mode in fn net; do
  n=$((n + 1))
  if [ $mode = net ]; then out=$(LIN_FN_OFF=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); rc=$?
  else out=$(LIN_NO_CACHE=1 timeout 20 "$LIN_BIN" "$TMP/p.lin" 2>/dev/null); rc=$?; fi
  want="=> (\a $(printf '(mul %.0s' $(seq 200))a$(for i in $(seq 200 -1 1); do printf ' %d)' $i; done))"
  [ "$rc" = 0 ] && [ "$out" = "$want" ] || { echo "print_functions: FAIL acc200 ($mode): exit $rc, '${out:0:80}'"; fail=1; }
done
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
