#!/usr/bin/env bash
# Effects a RECURSION makes, not io_loop: each call's copy of the recursion's body holds its own values, and the
# runner reaches them through the fans of those copies.
#   - a world call whose operand the recursion computed: the runner reads the operand by the copy it came down
#     (src/io.c, FOLLOWING THE COPY A WALK CAME DOWN).  Before, the operand did not read, and the call was not
#     made (a warning, and before that nothing at all); before THAT fix's own bracket rule, every call read the
#     first call's value.
#   - a print whose continuation is a function, `(\_ (loop (add i 1)))`: it is applied when it is reached through
#     the recursion's fans too (std/drivers/readback.c, A CONTINUATION REACHED THROUGH A FAN).  Before, the
#     program printed its first message and ended, saying nothing.
# Each program is run compiled and on the net alone (LIN_FN_OFF=1).
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
n=0; fail=0
check() {   # name, program, expected output
  n=$((n+1)); printf '%s\n' "$2" > "$TMP/p$n.lin"
  for mode in compiled net; do
    if [ $mode = net ]; then got=$(LIN_FN_OFF=1 timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | grep -v '^=>')
    else got=$(timeout 120 "$LIN_BIN" "$TMP/p$n.lin" 2>&1 | grep -v '^=>'); fi
    if [ "$got" != "$3" ]; then echo "io_recursion: $1 ($mode): got '$got', want '$3'"; fail=1; fi
  done
}
SEQ='(load "std/std.lin")
(define seq (\es (\k (match es (nil (k 0)) ((cons e rest) (e (\_ (seq rest k))))))))'
check "world calls a recursion computed the operands of" "$SEQ
(define call (\x (\k (io_wait (ccall \"labs\" (cons x nil)) (\r (io_print (str_of_num r) (io_print \" \" (k 0))))))))
(define calls (\i (if (eq i 4) nil (cons (call (sub 0 (mul i 7))) (calls (add i 1))))))
(seq (calls 1) (\_ (io_print \"end\" io_done)))" '7 14 21 end'
check "... with each operand used twice, through a shared helper" "$SEQ
(define lo (\i (sub 0 (mul 3 i))))
(define call (\a (\b (\k (io_wait (ccall \"labs\" (cons (add a b) nil)) (\r (io_print (str_of_num r) (io_print \" \" (k 0)))))))))
(define calls (\i (if (eq i 5) nil (cons (call (lo i) (sub (lo i) 1)) (calls (add i 1))))))
(seq (calls 1) (\_ (io_print \"end\" io_done)))" '7 13 19 25 end'
check "a print's continuation a function, in a recursion" '(load "std/std.lin")
(define loop (\i (if (eq i 3) io_done (io_print (str_of_num i) (\_ (loop (add i 1)))))))
(loop 0)' '012'
check "... and an effect" '(load "std/std.lin")
(define loop (\i (if (eq i 3) io_done (io_print (str_of_num i) (loop (add i 1))))))
(loop 0)' '012'
[ $fail = 0 ] && echo "io_recursion: OK ($n programs, compiled and on the net: a recursion's world calls read their own operands; a function continuation runs)"
exit $fail
