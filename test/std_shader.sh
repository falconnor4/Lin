#!/usr/bin/env bash
# ================================================================================
# std/shader.lin outside any engine, and what the function compiler does with a per-pixel loop and with lets.
# --------------------------------------------------------------------------------
#   - a picture made with std/shader.lin's helpers and `pixels` is the same compiled as on the net alone
#     (LIN_FN_OFF=1: the oracle), and compiled it is a parallel loop whose colours are written straight into the
#     vector (std/drivers/fn.c, WHAT AN ELEMENT IS HANDED and the push fold);
#   - the same answer with every input given a row (LIN_PL_ROWS=1) and with the fold made push by push
#     (LIN_PL_FOLD=1): the fast paths change nothing but speed;
#   - lets nested ten deep, each value used three times, compile in bounded memory (WHAT A SHARED VALUE READS:
#     keyed by its whole environment this was exponential -- 1, 4, 19 MB at 6, 8, 10 levels, and climbing).
# usage: test/std_shader.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0
cat > "$TMP/pic.lin" <<'LIN'
(load "std/shader.lin")
(define px (\w (\h (\t (\a (\b (\c (\x (\y
  (shader.rgb (shader.smoothstep 0.0 1.0 (fdiv (i2f x) (i2f w))) (shader.tone (fmul a (fdiv (i2f y) (i2f h))))
              (shader.sat (shader.powf (fadd t (fmul 0.1 (i2f x))) 1.5))))))))))))
(define sum (\v (\i (\acc (if (eq i (alen v)) acc (sum v (add i 1) (add (mul acc 31) (aget v i))))))))
(sum (shader.pixels px 6 4 0.5 1.0 0.0 0.0) 0 7)
LIN
net=$(LIN_FN_OFF=1 timeout 600 "$LIN_BIN" "$TMP/pic.lin" 2>&1 | tail -1)
case "$net" in "=> "*) ;; *) echo "FAIL: the net did not answer the picture ($net)"; fail=1 ;; esac
for mode in X=1 LIN_PL_ROWS=1 LIN_PL_FOLD=1 LIN_GPU=0; do
  got=$(env $mode LIN_NATIVE_CACHE="$TMP/cache" LIN_FN_DEBUG=1 timeout 600 "$LIN_BIN" "$TMP/pic.lin" 2>"$TMP/log" | tail -1)
  [ "$got" = "$net" ] || { echo "FAIL: compiled ($mode) the picture is $got, on the net $net"; fail=1; }
  if [ "$mode" = X=1 ]; then
    grep -q "folds independent steps" "$TMP/log" || { echo "FAIL: the pixel loop is not a parallel loop"; fail=1; }
    grep -q "written into the vector it pushes them onto" "$TMP/log" || { echo "FAIL: the colours were not written straight into the vector"; fail=1; }
  fi
done
# lets ten deep: the compile's peak memory, bounded
python3 - "$TMP/chain.lin" <<'PY'
import sys
b = "v9"
for i in range(9, -1, -1):
    p = "x" if i == 0 else "v%d" % (i - 1)
    b = "(let ((v%d (fadd (fmul %s %s) (fmul %s 0.5)))) %s)" % (i, p, p, p, b)
open(sys.argv[1], "w").write('(load "std/std.lin")\n(define f (\\x %s))\n(define go (\\i (\\n (\\acc (if (eq i n) acc (go (add i 1) n (fadd acc (f (i2f i)))))))))\n(f2i (go 0 1000 0.0))\n' % b)
PY
peak=$(python3 - "$LIN_BIN" "$TMP/chain.lin" "$TMP/cache" <<'PY'
import os, resource, subprocess, sys
env = dict(os.environ, LIN_NATIVE_CACHE=sys.argv[3])
subprocess.run([sys.argv[1], sys.argv[2]], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=600)
print(resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024)
PY
)
# (the engine and the std alone are ~25 MB; exponential sharing was ~45 MB at ten lets and doubling a level)
[ "$peak" -lt 40 ] || { echo "FAIL: lets ten deep took $peak MB to compile"; fail=1; }
[ $fail = 0 ] || exit 1
echo "std_shader: OK (std/shader.lin's picture compiled equals the net's, by every loop form; lets ten deep compile in $peak MB)"
