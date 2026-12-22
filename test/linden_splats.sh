#!/usr/bin/env bash
# test/linden_splats.sh: Linden's splats (std/linden/linden3d.c, THE SPLATS) -- the world that stands still as a
# cloud of 3D Gaussians, what moves as meshes -- headless, on examples/linden/splatyard.lin.
#   * the scene starts (its clouds built in Lin by l3.splat_box, its light field baked) and renders, and LINDEN_STATS
#     counts the splats seen;
#   * the picture is the same whatever the threads (the splats are sorted stably, a tile blended by one thread);
#   * A MESH SHADOWS THE SPLATS: the cube drawn so only the sun sees it (l3.shadow) darkens splats and nothing else;
#   * A LAMP LIGHTS THE SPLATS: without the cube's point light pixels are darker, and none brighter;
#   * THE SPLATS HIDE A MESH: the cube behind the far wall, where its shadow falls behind it too, changes nothing.
set -u
LIN_BIN=${LIN_BIN:-./lin}
[ -f std/linden/linden.so ] || { echo "linden_splats: SKIP (no plugin: make linden)"; exit 0; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP" examples/linden/.splatyard_*.lin' EXIT
fail() { echo "linden_splats: FAIL ($1)"; exit 1; }
run() {   # run <program> <ppm> [env...]: 4 frames at 320x180
  local prog=$1 ppm=$2; shift 2
  env "$@" LINDEN_HEADLESS=1 LINDEN_RES=320x180 LINDEN_FRAMES=4 LINDEN_STATS=1 LINDEN_PPM="$ppm" timeout 300 "$LIN_BIN" "$prog" 2>&1
}
CUBE='(l3.draw 0 -1 (fmul 3.0 (fsin a)) 1.0 (fmul 3.0 (fcos a)) a 0.3 0.0 1.0'
variant() {   # variant <name> <replacement for the cube's draw>
  grep -qF "$CUBE" examples/linden/splatyard.lin || fail "splatyard.lin's cube is not drawn as this test expects"
  python3 - "$1" "$2" "$CUBE" <<'EOF'
import sys
s = open('examples/linden/splatyard.lin').read()
open('examples/linden/.splatyard_%s.lin' % sys.argv[1], 'w').write(s.replace(sys.argv[3], sys.argv[2]))
EOF
}

# 1. the scene, and the threads
out=$(run examples/linden/splatyard.lin "$TMP/a.ppm" LINDEN_THREADS=4)
[ -f "$TMP/a.ppm" ] || fail "splatyard.lin wrote no frame: $(printf '%s' "$out" | tail -3)"
seen=$(printf '%s\n' "$out" | sed -n 's/.*linden: frame 3 .* \([0-9]*\) splats seen.*/\1/p')
[ "${seen:-0}" -gt 5000 ] || fail "frame 3 saw ${seen:-no} splats: $(printf '%s' "$out" | tail -2)"
run examples/linden/splatyard.lin "$TMP/b.ppm" LINDEN_THREADS=1 >/dev/null
cmp -s "$TMP/a.ppm" "$TMP/b.ppm" || fail "the picture on one thread is not the picture on four"

# 2. a mesh's shadow on the splats: the cube unseen but casting, against no cube at all
variant none '(l3.draw 0 -1 0.0 -100.0 0.0 0.0 0.0 0.0 0.0'
variant ghost '(l3.shadow 0 (fmul 3.0 (fsin a)) 1.0 (fmul 3.0 (fcos a)) a 1.0'
run examples/linden/.splatyard_none.lin "$TMP/none.ppm" >/dev/null
run examples/linden/.splatyard_ghost.lin "$TMP/ghost.ppm" >/dev/null
[ -f "$TMP/none.ppm" ] && [ -f "$TMP/ghost.ppm" ] || fail "a variant wrote no frame"
read -r darker brighter <<< "$(python3 - "$TMP/none.ppm" "$TMP/ghost.ppm" <<'EOF'
import sys
def px(f):
    d = open(f, 'rb').read(); p = d.split(b'\n', 3); return p[3]
a, b = px(sys.argv[1]), px(sys.argv[2])
dk = sum(1 for i in range(0, len(a), 3) if sum(b[i:i + 3]) + 6 < sum(a[i:i + 3]))
br = sum(1 for i in range(0, len(a), 3) if sum(b[i:i + 3]) > sum(a[i:i + 3]) + 3)
print(dk, br)
EOF
)"
[ "$darker" -gt 50 ] || fail "the cube's shadow darkened $darker pixels of the splats"
[ "$brighter" -eq 0 ] || fail "a shadow made $brighter pixels brighter"

# 3. a lamp's light on the splats: the scene with no cube, with the lamp and with it turned off
LAMP='40.0 6.0 0.5 5.0'
grep -qF "$LAMP" examples/linden/.splatyard_none.lin || fail "splatyard.lin's lamp is not written as this test expects"
sed "s/$LAMP/0.0 0.0 0.0 5.0/" examples/linden/.splatyard_none.lin > examples/linden/.splatyard_dark.lin
run examples/linden/.splatyard_dark.lin "$TMP/dark.ppm" >/dev/null
read -r lit dimmed <<< "$(python3 -c '
import sys
def px(f): return open(f, "rb").read().split(b"\n", 3)[3]
a, b = px(sys.argv[1]), px(sys.argv[2])
print(sum(1 for i in range(0, len(a), 3) if sum(b[i:i + 3]) > sum(a[i:i + 3]) + 6),
      sum(1 for i in range(0, len(a), 3) if sum(b[i:i + 3]) + 3 < sum(a[i:i + 3])))
' "$TMP/dark.ppm" "$TMP/none.ppm")"
[ "${lit:-0}" -gt 100 ] || fail "the lamp lit ${lit:-no} pixels"
[ "${dimmed:-1}" -eq 0 ] || fail "a lamp made ${dimmed:-some} pixels darker"

# 4. the splats in front of a mesh: the cube behind the far wall (z 8, 5 high) changes no pixel
variant hidden '(l3.draw 0 -1 0.0 1.0 11.0 a 0.3 0.0 1.0'
run examples/linden/.splatyard_hidden.lin "$TMP/hidden.ppm" >/dev/null
# (a pixel counts as covered once under 1/255 of it shows: what is left behind can move it by a level, no more)
most=$(python3 - "$TMP/none.ppm" "$TMP/hidden.ppm" <<'EOF'
import sys
def px(f):
    d = open(f, 'rb').read(); p = d.split(b'\n', 3); return p[3]
a, b = px(sys.argv[1]), px(sys.argv[2])
print(max(abs(x - y) for x, y in zip(a, b)))
EOF
)
[ "$most" -le 1 ] || fail "the cube behind the wall shows through the splats (a pixel moved by $most levels)"
echo "linden_splats: OK ($seen splats seen at 320x180; the same picture on one thread and four; a mesh only the sun sees darkens $darker pixels of the splats and brightens none; a mesh behind a splat wall changes nothing)"
