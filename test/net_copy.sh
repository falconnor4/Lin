#!/usr/bin/env bash
# test/net_copy.sh: a finished value is copied in one step (std/drivers/copy.c).  Counting down copies the counter
# each call; node by node that cost ~32 interactions a bit (363 a call at 8 bits, 1426 at 40), whole it costs the
# same at any size.  So: the same 400 calls from 0 and from 10^12 fire about as many interactions, with the right
# answer, on the net alone.
set -u
LIN_BIN=${LIN_BIN:-./lin}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fired() {   # fired <base>: interactions for 400 calls counting down to <base>
  printf '(define c (\\n (\\s (if (eq n %s) 0 (c (sub n 1) s)))))\n(c %s 0)\n' "$1" "$(($1 + 400))" > "$TMP/c.lin"
  out=$(LIN_FN_OFF=1 LIN_WAVE_STATS=1 timeout 60 "$LIN_BIN" "$TMP/c.lin" 2>&1)
  case "$out" in "=> 0"*) ;; *) echo "net_copy: FAIL (counting down to $1 gave '${out:-nothing, in 60 s}')" >&2; exit 1 ;; esac
  echo "$out" | sed -n 's/.*fired=\([0-9]*\).*/\1/p'
}
small=$(fired 0) || exit 1; large=$(fired 1000000000000) || exit 1
[ -n "$small" ] && [ -n "$large" ] || { echo "net_copy: FAIL (no interaction count)"; exit 1; }
[ "$large" -lt $((small * 3 / 2)) ] || { echo "net_copy: FAIL (400 calls: $small interactions from 0, $large from 10^12 -- the counter is copied node by node)"; exit 1; }
echo "net_copy: OK (400 calls: $small interactions from 0, $large from 10^12)"
