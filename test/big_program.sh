#!/usr/bin/env bash
# A BIG PROGRAM: long constants, deep nesting, and the 8 MB stack a shell starts with.
#   * a 40,000-element list literal nests 80,000 deep: it segfaulted under `ulimit -s 8192`;
#   * a list literal's cost grew with the square of its length (6,000 elements: 41 s);
#   * a string literal past 4096 characters was cut off, silently;
#   * a program deeper than any stack allows says so, not a bare segfault.
# usage: test/big_program.sh <lin> <std-dir>
LIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
STD="$(cd "$2" && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $1"; exit 1; }
python3 - "$T" "$STD" <<'PY'
import sys
T, STD = sys.argv[1], sys.argv[2]
head = '(load "%s/std.lin")\n(define count (\\l (match l (nil 0) ((cons h t) (add 1 (count t))))))\n' % STD
def lst(n): return ''.join('(cons %d ' % i for i in range(n)) + 'nil' + ')' * n
open(T + '/list.lin', 'w').write(head + '(count %s)\n' % lst(40000))
open(T + '/str.lin', 'w').write(head + '(count "%s")\n' % ('a' * 20000))
PY
ulimit -Ss 8192 || fail "cannot set the stack limit"
for c in "list 40000" "str 20000"; do
  set -- $c
  got="$(timeout 120 "$LIN" "$T/$1.lin" 2>&1 | tail -1)"
  [ "$got" = "=> $2" ] || fail "$1: expected => $2, got: ${got:-nothing}"
done
out="$( (ulimit -s 8192; timeout 120 "$LIN" "$T/list.lin") 2>&1 )"; rc=$?
[ $rc -eq 1 ] || fail "past the stack's hard limit: exit $rc, not 1"
case "$out" in *"stack overflow"*) ;; *) fail "past the stack's hard limit: no message: ${out: -200}" ;; esac
echo "OK: a 40,000-element list and a 20,000-character string under an 8 MB stack; overflow reported"
