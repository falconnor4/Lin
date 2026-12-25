#!/usr/bin/env bash
# What a game found: a helper used twice is compiled once, so nested helpers do not double the compile; running out
# of compile memory is said aloud; and a call with the wrong number of arguments is an error that says so.
# usage: test/fn_share.sh <lin> <std-dir>
LIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
cd "$(dirname "$0")/.."
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail(){ echo "FAIL: $*"; exit 1; }
helpers(){ python3 - "$1" <<'PY'
import sys
n = int(sys.argv[1])
print('(load "std/std.lin")')
print('(define h0 (\\r (\\i (add (aget r i) 1))))')
for k in range(1, n + 1):
    print('(define h%d (\\r (\\i (add (h%d r i) (mul 2 (h%d r (add i 1)))))))' % (k, k - 1, k - 1))
print('(define go (\\i (\\r (if (eq i 0) r (go (sub i 1) (aset r 3 (band (h%d r i) 255)))))))' % n)
print('(aget (go 50 (array 80 1)) 3)')
PY
}
run(){ LIN_NATIVE_CACHE="$T/cache" LIN_NO_CACHE=1 timeout 600 "$LIN" "$@" 2>&1; }
helpers 8 > "$T/h8.lin"; helpers 13 > "$T/h13.lin"
want="$(LIN_FN_OFF=1 run "$T/h8.lin")"; got="$(run "$T/h8.lin")"
[ "$got" = "$want" ] || fail "shared helpers answer '$got', the net '$want'"
# (13 deep needs gigabytes if every use is compiled again)
out="$(ulimit -v 4000000; run "$T/h13.lin")"
case "$out" in "=> "[0-9]*) ;; *) fail "13 nested helpers: $out" ;; esac
out="$(LIN_FN_NOSHARE=1 LIN_FN_MEM_MB=4 run "$T/h8.lin")"
grep -q "warning: .*LIN_FN_MEM_MB" <<<"$out" || fail "no warning at the memory limit: $out"
grep -qF "$want" <<<"$out" || fail "the answer at the memory limit: $out"
printf '(load "std/std.lin")\n(define f (\\a (\\b (add a b))))\n(define go (\\i (\\s (if (eq i 0) s (go (sub i 1) (add s (f 1)))))))\n(go 3 0)\n' > "$T/few.lin"
out="$(run "$T/few.lin")"
grep -qF '`f` takes 2 arguments, given 1' <<<"$out" || fail "too few arguments: $(head -c 200 <<<"$out")"
printf '(load "std/std.lin")\n(define f (\\a (\\b (add a b))))\n(add 1 (f 1 2 3))\n' > "$T/many.lin"
out="$(run "$T/many.lin")"
grep -qF '`f` takes 2 arguments, given more' <<<"$out" || fail "too many arguments: $(head -c 200 <<<"$out")"
printf '(load "std/std.lin")\n(define f (\\a (\\b (add a b))))\n(define twice (\\g (\\x (g (g x)))))\n(twice (f 1) 0)\n' > "$T/part.lin"
[ "$(run "$T/part.lin")" = "=> 2" ] || fail "a partial application passed on: $(run "$T/part.lin" | head -c 200)"
echo "fn_share: OK (13 nested helpers compile; the memory limit warns; argument counts are reported)"
