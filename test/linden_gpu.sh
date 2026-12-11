#!/usr/bin/env bash
# test/linden_gpu.sh: the GPU renderer (std/linden/linden3d_gl.c, LINDEN_GPU=1) draws what the CPU's draws.
#
# The CPU renderer is the reference.  Each game is run headless twice, the same frames with the same keys, on the CPU
# and on the GPU, and the last frames compared:
#   * every frame of the GPU's run was the GPU's (LINDEN_STATS says which drew it);
#   * the pictures agree: a mean difference under 1 level in 255, and under 0.5% of the pixels off by more than 32.
#     (They are not the same to the bit: the GPU picks a texture's level of detail as GPUs do, blends splats far to
#     near where the CPU goes near to far and stops when a pixel is covered, and takes e^x from its own hardware --
#     a few levels at texture edges, nothing more.  The games: meshes with textures, a light field, point lights,
#     the sun's shadows and bloom (courtyard); lit splats over meshes (splatyard); a captured model's baked splats
#     (lego, when its pack has been made) -- each at 640x360 and at 1920x1080.)
#
# Where there is no GPU to be had (no libEGL, no OpenGL ES 3 context) this skips, unless LINDEN_GPU_REQUIRED=1 (CI
# installs Mesa, whose llvmpipe draws on the CPU as a GPU would, and sets it).
set -u
LIN_BIN=${LIN_BIN:-./lin}
[ -f std/linden/linden.so ] || { echo "linden_gpu: SKIP (no plugin: make linden)"; exit 0; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "linden_gpu: FAIL ($1)"; exit 1; }
run() {   # run <game> <res> <gpu 0|1> <ppm>
  LINDEN_GPU=$3 LINDEN_HEADLESS=1 LINDEN_RES=$2 LINDEN_FRAMES=${FRAMES:-6} LINDEN_KEYS=${KEYS:-4,4,4,1,1,1} LINDEN_STATS=1 \
    LINDEN_PPM="$4" timeout 900 "$LIN_BIN" "$1" 2>&1
}
# is there a GPU?
out=$(run examples/linden/courtyard.lin 64x36 1 "$TMP/probe.ppm")
if printf '%s\n' "$out" | grep -q 'LINDEN_GPU:.*the CPU draws'; then
  why=$(printf '%s\n' "$out" | grep 'LINDEN_GPU:' | head -3 | tr '\n' ' ')
  [ "${LINDEN_GPU_REQUIRED:-0}" = 1 ] && fail "no GPU, and one is required: $why"
  echo "linden_gpu: SKIP (no GPU: $why)"; exit 0
fi
gpu=$(printf '%s\n' "$out" | grep -o 'LINDEN_GPU: [^(]*' | head -1 | sed "s/LINDEN_GPU: //; s/ *$//")
GAMES="examples/linden/courtyard.lin examples/linden/splatyard.lin"
[ -f examples/linden/assets/lego.lsp ] && GAMES="$GAMES examples/linden/lego.lin"
said=""
for g in $GAMES; do
  for res in 640x360 1920x1080; do
    n=$(basename "$g" .lin)-$res
    run "$g" "$res" 0 "$TMP/$n-cpu.ppm" > "$TMP/$n-cpu.log" || fail "$g at $res on the CPU: $(tail -3 "$TMP/$n-cpu.log")"
    run "$g" "$res" 1 "$TMP/$n-gpu.ppm" > "$TMP/$n-gpu.log" || fail "$g at $res on the GPU: $(tail -3 "$TMP/$n-gpu.log")"
    frames=$(grep -c '^linden: frame' "$TMP/$n-gpu.log"); drew=$(grep -c '| gpu:' "$TMP/$n-gpu.log")
    [ "$frames" -gt 0 ] && [ "$frames" = "$drew" ] || fail "$g at $res: the GPU drew $drew of $frames frames: $(grep LINDEN_GPU "$TMP/$n-gpu.log" | head -3)"
    r=$(python3 - "$TMP/$n-cpu.ppm" "$TMP/$n-gpu.ppm" <<'PY'
import sys
def ppm(p):
    b = open(p, 'rb').read(); _, size, _, px = b.split(b'\n', 3); w, h = map(int, size.split()); return w, h, px
w, h, a = ppm(sys.argv[1]); w2, h2, b = ppm(sys.argv[2])
if (w, h) != (w2, h2): print('sizes %dx%d and %dx%d' % (w, h, w2, h2)); sys.exit(1)
tot = 0; big = 0
for i in range(0, w * h * 3, 3):
    d = max(abs(a[i] - b[i]), abs(a[i + 1] - b[i + 1]), abs(a[i + 2] - b[i + 2]))
    tot += abs(a[i] - b[i]) + abs(a[i + 1] - b[i + 1]) + abs(a[i + 2] - b[i + 2])
    if d > 32: big += 1
mean = tot / (w * h * 3); pct = 100 * big / (w * h)
print('mean %.2f, %.2f%% past 32' % (mean, pct))
sys.exit(0 if mean < 1.0 and pct < 0.5 else 1)
PY
) || fail "$g at $res: the GPU's picture is not the CPU's ($r)"
    said="$said $(basename "$g" .lin) $res: $r;"
  done
done
echo "linden_gpu: OK (on $gpu:$said)"
