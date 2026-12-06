#!/usr/bin/env bash
# test/linden_courtyard.sh: Linden's 3D engine (examples/linden/linden3d.{c,lin}) and its light field, headless.
#   * courtyard.lin starts -- its light field baked by the Lin bake, its meshes and texture uploaded -- and renders
#     frames at the size LINDEN_RES asks (a frame of size 0 0 is the window's), walking as its keys say;
#   * THE LIGHT FIELD CARRIES COLOUR: with the sun's direct light off, the sand at the foot of the red wall is
#     redder than the sand at the foot of the blue one, and the other way about -- light that reached it only by
#     bouncing off the walls, in the bake;
#   * the engine's frames cost what LINDEN_STATS says, stage by stage.
set -u
LIN_BIN=${LIN_BIN:-./lin}
[ -f examples/linden/linden.so ] || { echo "linden_courtyard: SKIP (no plugin: make linden)"; exit 0; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "linden_courtyard: FAIL ($1)"; exit 1; }
ppm_px() {   # ppm_px <file> <x> <y>: "r g b" of a P6 file's pixel
  python3 - "$1" "$2" "$3" <<'EOF'
import sys
d = open(sys.argv[1], 'rb').read()
parts = d.split(b'\n', 3); w, h = map(int, parts[1].split()); px = parts[3]
x, y = int(sys.argv[2]), int(sys.argv[3]); i = (y * w + x) * 3
print(px[i], px[i + 1], px[i + 2])
EOF
}

# 1. the game, as it is: 6 frames at 320x180, walking forward
out=$(LINDEN_HEADLESS=1 LINDEN_RES=320x180 LINDEN_FRAMES=6 LINDEN_KEYS=4 LINDEN_STATS=1 \
      LINDEN_PPM="$TMP/c.ppm" timeout 300 "$LIN_BIN" examples/linden/courtyard.lin 2>&1)
[ -f "$TMP/c.ppm" ] || fail "courtyard.lin wrote no frame: $(printf '%s' "$out" | tail -3)"
[ "$(head -c 20 "$TMP/c.ppm" | sed -n 2p)" = "320 180" ] || fail "the frame is not LINDEN_RES's size: $(head -c 20 "$TMP/c.ppm" | sed -n 2p)"
printf '%s\n' "$out" | grep -q 'linden: frame 5 320x180 .*raster.*shade.*tris' || fail "no LINDEN_STATS line for frame 5"
read -r r g b <<< "$(ppm_px "$TMP/c.ppm" 160 4)"
[ "$b" -gt "$r" ] || fail "the sky at the top of the frame is not blue: $r $g $b"

# 2. the bounce alone: the sun's direct light off, and the orbs (whose lights are not baked) already gathered;
#    looking along the courtyard from the south, the red wall on the left (x -10), the blue on the right (x 10)
sed -e 's/(l3.sun SUN_X SUN_Y SUN_Z SUN_R SUN_G SUN_B/(l3.sun SUN_X SUN_Y SUN_Z 0.0 0.0 0.0/' \
    -e 's/(l3.fog 0.006 0.7 0.8 0.92/(l3.fog 0.0 0.7 0.8 0.92/' \
    -e 's/(hero 0.0 -7.0 0.0 0 0))$/(hero 0.0 -7.0 0.0 0 31))/' examples/linden/courtyard.lin > examples/linden/.courtyard_test.lin
trap 'rm -rf "$TMP" examples/linden/.courtyard_test.lin' EXIT
LINDEN_HEADLESS=1 LINDEN_RES=320x180 LINDEN_FRAMES=1 LINDEN_PPM="$TMP/b.ppm" \
   timeout 300 "$LIN_BIN" examples/linden/.courtyard_test.lin >/dev/null 2>&1
[ -f "$TMP/b.ppm" ] || fail "the bounce-only frame was not written"
read -r lr lg lb <<< "$(ppm_px "$TMP/b.ppm" 30 105)"
read -r rr rg rb <<< "$(ppm_px "$TMP/b.ppm" 290 105)"
# (left: sand by the red wall; right: sand by the blue one -- each pixel's red share against its blue)
[ $((lr * rb)) -gt $((lb * rr)) ] || fail "the sand by the red wall is not redder than by the blue: left $lr $lg $lb, right $rr $rg $rb"
echo "linden_courtyard: OK (the game baked, uploaded and rendered 6 frames at 320x180; with the sun's direct light off the sand reads $lr/$lb red/blue by the red wall, $rr/$rb by the blue -- the walls' colour, carried by the light field)"
