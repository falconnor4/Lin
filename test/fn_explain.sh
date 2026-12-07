#!/usr/bin/env bash
# test/fn_explain.sh: what the function compiler tells the programmer, and what it does not pay for twice
# (std/drivers/fn.c: THE DECLINE REPORT, THE SAME UNIT, TWICE).
#   * `lin --explain` names, at exit, where each declined call was and why -- on stderr, the program's
#     output untouched -- and how long the C compiler took on this run;
#   * a program asking the same function about several values builds the unit for the first value, and ONE
#     unit for every later value (the values passed in), not one per value: the answers are the net's.
set -u
LIN_BIN=${LIN_BIN:-${1:-./lin}}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "fn_explain: FAIL ($1)"; exit 1; }

# 1. a call the compiler declines (a closure where a number belongs) is reported with its place and reason
cat > "$TMP/declines.lin" <<'LIN'
(define apply_n (\n (\f (\x (if (eq n 0) x (apply_n (sub n 1) f (f x)))))))
(define fs (cons (\y (add y 1)) (cons (\y (mul y 2)) nil)))
(define run (\l (\x (match l ((cons f t) (run t (f x))) (nil x)))))
(run fs 5)
(apply_n 10 (\y (add y 3)) 1)
LIN
mkdir -p "$TMP/c1"
LIN_NATIVE_CACHE="$TMP/c1" "$LIN_BIN" --explain "$TMP/declines.lin" > "$TMP/out1" 2> "$TMP/err1"
[ "$(cat "$TMP/out1")" = "$(printf '=> 12\n=> 31')" ] || fail "wrong answers: $(cat "$TMP/out1")"
grep -q 'function compiler' "$TMP/out1" && fail "the report went to stdout"
plain=$(LIN_NATIVE_CACHE="$TMP/c1" "$LIN_BIN" "$TMP/declines.lin" 2>&1)
[ "$plain" = "$(cat "$TMP/out1")" ] || fail "without --explain the output differs: $plain"
grep -qE "declines\.lin:4  [0-9]+x  a closure where a number belongs" "$TMP/err1" || fail "the decline at line 4 was not reported: $(cat "$TMP/err1")"
grep -qE "compiled [0-9]+ units? with the C compiler" "$TMP/err1" || fail "no compile time reported: $(cat "$TMP/err1")"

# 2. the same function on four boards: the literal unit once, then one shared unit
cat > "$TMP/same.lin" <<'LIN'
(define count (\x (\l (match l ((cons h t) (add (if (eq h x) 1 0) (count x t))) (nil 0)))))
(define b1 (cons 1 (cons 2 (cons 1 (cons 0 nil)))))
(define b2 (cons 2 (cons 2 (cons 1 (cons 0 nil)))))
(define b3 (cons 0 (cons 0 (cons 0 (cons 1 nil)))))
(define b4 (cons 1 (cons 1 (cons 1 (cons 1 nil)))))
(count 1 b1)
(count 2 b2)
(count 0 b3)
(count 1 b4)
LIN
mkdir -p "$TMP/c2"
LIN_NATIVE_CACHE="$TMP/c2" "$LIN_BIN" --explain "$TMP/same.lin" > "$TMP/out2" 2> "$TMP/err2"
want=$(LIN_FN_OFF=1 "$LIN_BIN" "$TMP/same.lin" 2>&1)
[ "$(cat "$TMP/out2")" = "$want" ] || fail "answers differ from the net's: $(cat "$TMP/out2") vs $want"
units=$(ls "$TMP/c2"/fn-*.so 2>/dev/null | wc -l)
[ "$units" -le 2 ] || fail "$units units built for one function on four values (want at most 2)"
# (a second run builds nothing: every unit is in the cache)
LIN_NATIVE_CACHE="$TMP/c2" "$LIN_BIN" --explain "$TMP/same.lin" > "$TMP/out3" 2> "$TMP/err3"
[ "$(cat "$TMP/out3")" = "$want" ] || fail "second run's answers differ"
grep -q 'with the C compiler' "$TMP/err3" && fail "the second run compiled again: $(cat "$TMP/err3")"

echo "fn_explain: OK (declines reported on stderr with place and reason; one function on four values built $units units)"
