#!/usr/bin/env bash
# test/linden_lego.sh: a real splat scene, drawn -- examples/linden/lego.lin, the Lego bulldozer (172k splats trained
# by 3D Gaussian Splatting), headless:
#   * it loads and draws all of it: the splats the frame sees are (nearly) the pack's;
#   * the picture is the same whatever the threads;
#   * the model is there, the right way round: a good part of the picture is its yellow, in the middle and above the
#     picture's middle (the camera looks down on it), with more
#     of the yellow above the middle of the model than below it (its base is grey and brown: a model upside down
#     or on its side puts the yellow elsewhere);
#   * the input moves the camera: coming nearer (the up arrow) makes the model bigger.
# The pack is made by examples/linden/assets/lego.sh (a 41 MB download, once); without it this skips -- CI makes it.
set -u
LIN_BIN=${LIN_BIN:-./lin}
[ -f std/linden/linden.so ] || { echo "linden_lego: SKIP (no plugin: make linden)"; exit 0; }
[ -f examples/linden/assets/lego.lsp ] || { echo "linden_lego: SKIP (no pack: examples/linden/assets/lego.sh)"; exit 0; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "linden_lego: FAIL ($1)"; exit 1; }
run() {   # run <ppm> [env...]: 30 frames at 320x180
  local ppm=$1; shift
  env "$@" LINDEN_HEADLESS=1 LINDEN_RES=320x180 LINDEN_FRAMES=${FRAMES:-30} LINDEN_STATS=1 LINDEN_PPM="$ppm" timeout 600 "$LIN_BIN" examples/linden/lego.lin 2>&1
}
out=$(run "$TMP/a.ppm" LINDEN_THREADS=4)
[ -s "$TMP/a.ppm" ] || fail "no frame: $(printf '%s' "$out" | tail -3)"
seen=$(printf '%s\n' "$out" | grep -o '[0-9]* splats seen' | tail -1 | cut -d' ' -f1)
[ "${seen:-0}" -gt 165000 ] || fail "the frame saw ${seen:-no} splats, want nearly the pack's 171568"
run "$TMP/b.ppm" LINDEN_THREADS=1 >/dev/null
cmp -s "$TMP/a.ppm" "$TMP/b.ppm" || fail "the picture on one thread differs from four"
# the up arrow (4) held: nearer
run "$TMP/n.ppm" LINDEN_THREADS=4 LINDEN_KEYS=4 >/dev/null
python3 - "$TMP/a.ppm" "$TMP/n.ppm" <<'PY' || exit 1
import sys
def ppm(p):
    b = open(p, 'rb').read(); _, size, _, px = b.split(b'\n', 3); w, h = map(int, size.split()); return w, h, px
def yellow(p):
    w, h, px = ppm(p); ys = []
    for i in range(w * h):
        r, g, b = px[3 * i], px[3 * i + 1], px[3 * i + 2]
        if r > 170 and g > 130 and b < 90 and r - b > 110: ys.append((i % w, i // w))
    return w, h, ys
w, h, ys = yellow(sys.argv[1])
frac = len(ys) / (w * h)
if frac < 0.02: print('linden_lego: FAIL (%.1f%% of the picture is the model\'s yellow, want 2%% or more)' % (100 * frac)); sys.exit(1)
cx = sum(x for x, _ in ys) / len(ys) / w; cy = sum(y for _, y in ys) / len(ys) / h
if not (0.25 < cx < 0.75 and 0.2 < cy < 0.48): print('linden_lego: FAIL (the yellow is centred at %.2f, %.2f of the picture, want the middle, above the stand: the camera looks down on the model)' % (cx, cy)); sys.exit(1)
ymin, ymax = min(y for _, y in ys), max(y for _, y in ys); mid = (ymin + ymax) / 2
above = sum(1 for _, y in ys if y < mid)
if above <= len(ys) - above: print('linden_lego: FAIL (as much of the yellow is low on the model as high: upside down?)'); sys.exit(1)
_, _, yn = yellow(sys.argv[2])
if len(yn) < 1.2 * len(ys): print('linden_lego: FAIL (coming nearer did not make the model bigger: %d yellow pixels, %d before)' % (len(yn), len(ys))); sys.exit(1)
print('linden_lego: OK (%.0f%% of the picture the model, centred at %.2f, %.2f; nearer, %.1fx the pixels; the same on 1 and 4 threads)' % (100 * frac, cx, cy, len(yn) / len(ys)))
PY
