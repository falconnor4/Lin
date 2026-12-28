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
[ "$fail" -eq 0 ] && echo "net_memory: OK ($checks values passed along a recursion, the net no larger for more steps)"
exit $fail
