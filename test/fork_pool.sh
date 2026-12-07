#!/usr/bin/env bash
# test/fork_pool.sh: compiled forks through the work-stealing pool (std/drivers/fn.c, THE FORK POOL).
# Lopsided and balanced recursions, at every thread count and fork depth, give the answer one core gives; and
# the pool is shared -- two programs' units in one process, one after the other, both use it.
set -u
LIN_BIN=${LIN_BIN:-${1:-./lin}}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "fork_pool: FAIL ($1)"; exit 1; }
cat > "$TMP/p.lin" <<'LIN'
(define place (\all (\cols (\d1 (\d2 (\avail (if (eq avail 0) 0
  (let ((bit (band avail (sub 0 avail))))
    (add (let ((nc (bor cols bit)) (n1 (shl (bor d1 bit) 1)) (n2 (shr (bor d2 bit) 1)))
           (if (eq nc all) 1 (place all nc n1 n2 (band all (bxor -1 (bor nc (bor n1 n2)))))))
         (place all cols d1 d2 (bxor avail bit)))))))))))
(place 1023 0 0 0 1023)
(define fib (\n (if (lt n 2) n (add (fib (sub n 1)) (fib (sub n 2))))))
(fib 27)
(define tak (\x (\y (\z (if (lt y x) (tak (tak (sub x 1) y z) (tak (sub y 1) z x) (tak (sub z 1) x y)) z)))))
(tak 18 12 6)
LIN
want=$(printf '=> 724\n=> 196418\n=> 7')
n=0
for d in 0 1 12 20; do
  mkdir -p "$TMP/c$d"
  for t in 1 2 3 4 8; do
    got=$(LIN_NATIVE_CACHE="$TMP/c$d" LIN_FN_FORK_DEPTH=$d "$LIN_BIN" -t $t "$TMP/p.lin" 2>&1)
    [ "$got" = "$want" ] || fail "depth +$d, -t $t: $got"
    n=$((n + 1))
  done
done
echo "fork_pool: OK ($n runs: lopsided and balanced recursions, 1-8 threads, fork depths 0-20, the answers one core gives)"
