#!/usr/bin/env bash
# test/net_strict.sh: a number a recursion needs on every path is forced as each call begins (src/main.c, NEEDED
# ARGUMENTS, FORCED ON ENTRY), and nothing else is.
#   * an accumulator the loop only reads when it ends no longer piles up one pending step per call: the net, with
#     the compiler off, is the same size after 2000 calls as after 1000 (it was 1.4M nodes, then 3.1M);
#   * an argument some path does NOT need stays lazy: given a value that never finishes, the program still ends;
#   * every program gives the same answer with the compiler on.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
n=0
run() { printf '%s\n' "$1" > "$TMP/p.lin"; LIN_FN_OFF=1 timeout 60 "$LIN_BIN" --bench -t 1 "$TMP/p.lin" 2>&1; }
ans() { printf '%s\n' "$1" | grep -o '=> [^[]*' | head -1 | sed 's/ *$//'; }
nodes() { printf '%s\n' "$1" | grep -o '[0-9]* nodes' | head -1 | cut -d' ' -f1; }
both() {   # both <program> <answer>: the net alone and with the compiler
  local a; a=$(ans "$(run "$1")")
  [ "$a" = "=> $2" ] || { echo "net_strict: FAIL (net: '$1' gave '${a:-nothing, in 60 s}', want $2)"; exit 1; }
  printf '%s\n' "$1" > "$TMP/c.lin"; a=$(timeout 60 "$LIN_BIN" "$TMP/c.lin" 2>&1 | head -1)
  [ "$a" = "=> $2" ] || { echo "net_strict: FAIL (compiled: '$1' gave '${a:-nothing, in 60 s}', want $2)"; exit 1; }
  n=$((n + 2))
}
flat() {   # flat <name> <program with N> <answer at 1000> <answer at 2000>
  local o1 o2 a1 a2 s1 s2
  o1=$(run "${2//N/1000}"); o2=$(run "${2//N/2000}")
  a1=$(ans "$o1"); a2=$(ans "$o2"); s1=$(nodes "$o1"); s2=$(nodes "$o2")
  [ "$a1" = "=> $3" ] && [ "$a2" = "=> $4" ] || { echo "net_strict: FAIL ($1: answers '$a1' '$a2', want $3 $4)"; exit 1; }
  # (twice the calls, at most a fifth more net: the size of one call, not of every call)
  [ -n "$s1" ] && [ -n "$s2" ] && [ $((s2 * 5)) -le $((s1 * 6)) ] || { echo "net_strict: FAIL ($1: $s1 nodes after 1000 calls, $s2 after 2000)"; exit 1; }
  msg="$msg $1 $s1/$s2,"; n=$((n + 1))
}
msg=
flat sum '(define go (\i (\acc (if (eq i 0) acc (go (sub i 1) (add acc (mod (mul i i) 7))))))) (go N 0)' 2002 4003
flat count '(define go (\i (\acc (if (eq i 0) acc (go (sub i 1) (add acc 1)))))) (go N 0)' 1000 2000
flat first '(define go (\acc (\i (if (eq i 0) acc (go (add acc i) (sub i 1)))))) (go 0 N)' 500500 2001000
# (a match: its scrutinee, and what every branch needs)
both '(datatype L (nl) (cn h t)) (define up (\n (if (eq n 0) (nl) (cn n (up (sub n 1)))))) (define s (\l (\acc (match l ((cn h t) (s t (add acc h))) ((nl) acc))))) (s (up 100) 0)' 5050
# NOT needed on every path, so left lazy: the argument never finishes, and the program does not need it
both '(define never (\x (never x))) (define go (\i (\a (if (eq i 0) 0 (go (sub i 1) (add a 1)))))) (go 3 (never 0))' 0
both '(define never (\x (never x))) (define go (\i (\a (if (eq i 0) 7 (if (eq i 9) a (go (sub i 1) (add a 1))))))) (go 3 (never 0))' 7
both '(define never (\x (never x))) (define go (\i (\a (\b (if (eq i 0) b (go (sub i 1) (add a 1) (add b 1)))))))  (go 3 (never 0) 5)' 8
echo "net_strict: OK ($n checks; nodes after 1000/2000 calls:${msg%,})"
