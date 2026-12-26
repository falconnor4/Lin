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
run(){ LIN_NATIVE_CACHE="$T/cache" LIN_NO_CACHE=1 LIN_FN_TIER=1 timeout 600 "$LIN" "$@" 2>&1; }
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
# a program's own `snd` must not become the one the library's code calls (loading sprites reads pairs with it)
printf '(load "std/std.lin")\n(load "std/linden/linden.lin")\n(define snd (array 100 8000))\n(define draw (\\s (linden.frame 64 36 (linden.samples snd 22050 100 (linden.sprite 0 0 0 nil)))))\n(linden.game_with (list1 (linden.art "11/11")) draw (\\s (\\keys (add s 1))) 0)\n' > "$T/clash.lin"
out="$(LINDEN_HEADLESS=1 LINDEN_FRAMES=2 run "$T/clash.lin")"
[ -z "$out" ] || fail "a program's own snd broke the library: $(head -c 200 <<<"$out")"
printf '(load "std/std.lin")\n(define snd (\\x 7))\n(define fst (\\x (add x 1)))\n(add (snd 1) (fst 1))\n' > "$T/own.lin"
[ "$(run "$T/own.lin")" = "=> 9" ] || fail "a program's own names: $(run "$T/own.lin" | head -c 200)"
echo "fn_share: OK (13 nested helpers compile; library names are kept apart; the memory limit warns; argument counts are reported)"
