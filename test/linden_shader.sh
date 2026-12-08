#!/usr/bin/env bash
# ================================================================================
# Per-pixel Lin shaders (std/linden/shader.lin) and the examples written with it: nebula, mandel, marcher.
# --------------------------------------------------------------------------------
# Each is drawn headless for a few frames, at two window sizes, and:
#   - the picture is the window's size (a `frame 0 0` follows LINDEN_RES, and each frame's answer carries it);
#   - the per-pixel loop is a parallel loop and a GPU kernel -- the pixel function written into the loop, its
#     lets taken with it (std/drivers/fn.c, THE ELEMENT'S OWN LETS) -- and its colours reach the frame as the
#     vector's words, not a list cell a pixel (A VECTOR'S WORDS, HANDED OVER AS THEY ARE);
#   - the picture is IDENTICAL, bit for bit, from the device (LIN_GPU=1: a software one too) and from the CPU's
#     threads (LIN_GPU=0).
# usage: test/linden_shader.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f std/linden/linden.so ]; then
  make -s std/linden/linden.so >/dev/null 2>&1 || { echo "linden_shader: SKIP (std/linden/linden.so cannot be built)"; exit 0; }
fi
render() {   # tag, game, size, env... -> $TMP/<tag>.ppm and .log
  local tag=$1 game=$2 size=$3; shift 3
  env "$@" LINDEN_HEADLESS=1 LINDEN_FPS=0 LINDEN_FRAMES=3 LINDEN_RES="$size" LINDEN_PPM="$TMP/$tag.ppm" \
    LIN_NATIVE_CACHE="$TMP/cache" LIN_FN_DEBUG=1 LIN_GPU_DEBUG=1 timeout 600 "$LIN_BIN" "examples/linden/$game.lin" >"$TMP/$tag.log" 2>&1
}
fail=0; n=0
for game in nebula mandel marcher; do
  for size in 192x108 100x150; do
    t="$game-$size"
    render "$t-gpu" "$game" "$size" LIN_GPU=1
    render "$t-cpu" "$game" "$size" LIN_GPU=0
    for k in gpu cpu; do
      [ -s "$TMP/$t-$k.ppm" ] || { echo "FAIL: $t ($k) drew no picture"; tail -5 "$TMP/$t-$k.log"; fail=1; continue 2; }
    done
    w=${size%x*} h=${size#*x}
    [ "$(head -c 20 "$TMP/$t-gpu.ppm" | tr '\n' ' ' | awk '{print $2"x"$3}')" = "$size" ] || { echo "FAIL: $t's picture is not ${w}x${h}"; fail=1; }
    cmp -s "$TMP/$t-gpu.ppm" "$TMP/$t-cpu.ppm" || { echo "FAIL: $t's picture from the device differs from the CPU threads'"; fail=1; }
    grep -q "elements are a GPU kernel" "$TMP/$t-gpu.log" || { echo "FAIL: $t's pixel loop was not written as a kernel"; fail=1; }
    grep -q "folds independent steps" "$TMP/$t-gpu.log" || { echo "FAIL: $t's pixel loop is not parallel"; fail=1; }
    n=$((n + 1))
  done
done
grep -q "handed over as its vector's words" "$TMP/nebula-192x108-gpu.log" || { echo "FAIL: the picture went to the frame a list cell a pixel"; fail=1; }
grep -q "take [0-9]* of its lets with them" "$TMP/nebula-192x108-gpu.log" || { echo "FAIL: the nebula's pixel did not take its lets into the element"; fail=1; }
where="the CPU's threads (no Vulkan device)"
g=$(sed -n "s/.*kernels run on \(.*\)/\1/p" "$TMP"/*-gpu.log | head -1); [ -n "$g" ] && where="the GPU ($g)"
[ $fail = 0 ] || exit 1
echo "linden_shader: OK ($n pictures, 3 shaders at 2 sizes, identical on $where and on the CPU threads)"
