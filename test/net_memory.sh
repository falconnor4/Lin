#!/bin/bash
# MEMORY THE NET MUST GIVE BACK.  A value a recursion passes along without reading it gathered one duplicator per
# call above a pair of partners that could only cancel; nothing demanded them, so none of those duplications was ever
# retired -- 185 nodes a step.  The net's slot count at 2,000 steps must be what it is at 500.  (Compiler off: the
# loop as the net runs it.)
LIN_BIN="${1:-./lin}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0; checks=0
for pass_value in '7' '(\x (add x 1))' '(cons 1 nil)'; do
  nodes=()
  for steps in 500 2000; do
    printf '(define loop (\\n (\\f (if (eq n 0) 0 (loop (sub n 1) f)))))\n(loop %d %s)\n' "$steps" "$pass_value" > "$TMP/pass.lin"
    out=$(LIN_FN_OFF=1 LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" --bench "$TMP/pass.lin" 2>&1)
    case "$out" in *"=> 0"*) ;; *) echo "FAIL net_memory: passing $pass_value answered '$(echo "$out" | head -c 100)'"; fail=1 ;; esac
    nodes+=("$(echo "$out" | sed -n 's/.* \([0-9]*\) nodes (.*/\1/p')")
  done
  checks=$((checks+1))
  if [ -z "${nodes[1]}" ] || [ "${nodes[1]}" -gt $(( ${nodes[0]} * 2 )) ]; then
    echo "FAIL net_memory: passing $pass_value along: ${nodes[0]} nodes at 500 steps, ${nodes[1]} at 2000"; fail=1
  fi
done
# DEFINITIONS NAMING DEFINITIONS TWICE.  Copied into every use they double at every level (13 levels: 3 million nodes
# before the first step); a large one is bound once and shared, so the net stops growing with the depth.
{ printf '(define h0 (\\r (\\i (add (aget r i) 1))))\n'
  for k in $(seq 1 13); do printf '(define h%d (\\r (\\i (add (h%d r i) (mul 2 (h%d r (add i 1)))))))\n' $k $((k-1)) $((k-1)); done
  printf '(define go (\\i (\\r (if (eq i 0) r (go (sub i 1) (aset r 3 (band (h13 r i) 255)))))))\n(aget (go 3 (array 40 1)) 3)\n'
} > "$TMP/helpers.lin"
out=$(LIN_NO_CACHE=1 timeout 120 "$LIN_BIN" --bench "$TMP/helpers.lin" 2>&1)
copied=$(LIN_SHARE=0 LIN_NO_CACHE=1 timeout 300 "$LIN_BIN" "$TMP/helpers.lin" 2>&1 | head -1)
shared_nodes=$(echo "$out" | sed -n 's/.* \([0-9]*\) nodes (.*/\1/p')
checks=$((checks+1))
case "$out" in "$copied"*) ;; *) echo "FAIL net_memory: 13 levels of helpers: '$(echo "$out" | head -c 100)' where copying them answers '$copied'"; fail=1 ;; esac
if [ -z "$shared_nodes" ] || [ "$shared_nodes" -gt 400000 ]; then echo "FAIL net_memory: 13 levels of helpers: ${shared_nodes:-no} nodes"; fail=1; fi
[ "$fail" -eq 0 ] && echo "net_memory: OK ($checks checks: the net no larger for more steps, or for deeper helpers)"
exit $fail
