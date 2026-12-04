#!/usr/bin/env bash
# A lazy left fold on the net costs work in proportion to its list (#43).
#   (sfoldl (\a (\x (add a x))) 0 (hb N)) on the net copies the fold's definition once per call, and part of it
#   waits at a redex that never fires, so every call leaves one fan more on the path readers take through it.
#   Readers followed that path fan by fan -- arith's operand reads and op-head test, fn's call recogniser, the
#   demand walk -- so each operation cost the calls made so far, and the fold was quadratic: 1.2 s at N=1000,
#   24 s at N=4000.  The core now keeps what a walk through fans learns (net.c, net_descend).  This holds the
#   fans crossed one by one (LIN_WAVE_STATS `descended=`) to growing with N, not N squared: doubling the list
#   may at most triple them (quadratic would quadruple), and the answers must be right.
set -u
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
run() {   # N -> "descended" on stdout, or fail
  printf '(define hb (\\k (if (eq k 0) snil (scons k (hb (sub k 1))))))\n(sfoldl (\\a (\\x (add a x))) 0 (hb %d))\n' "$1" > "$TMP/fold$1.lin"
  local out; out=$(LIN_FN_OFF=1 LIN_WAVE_STATS=1 "$LIN_BIN" -t 1 "$TMP/fold$1.lin" 2>&1)
  local want=$(( $1 * ($1 + 1) / 2 ))
  case "$out" in *"=> $want"*) ;; *) echo "net_fold_linear: N=$1 wrong answer (want $want): $out" >&2; return 1 ;; esac
  local d; d=$(printf '%s\n' "$out" | grep -o 'descended=[0-9]*' | cut -d= -f2)
  [ -n "$d" ] || { echo "net_fold_linear: no wave stats: $out" >&2; return 1; }
  echo "$d"
}
a=$(run 1000) || exit 1
b=$(run 2000) || exit 1
if [ "$b" -gt $((3 * a)) ]; then
  echo "net_fold_linear: fans crossed one by one grew from $a (N=1000) to $b (N=2000): readers walk the waiting fans again on every operation"
  exit 1
fi
echo "net_fold_linear: OK (a lazy left fold on the net crosses $a fans one by one at N=1000, $b at N=2000)"
