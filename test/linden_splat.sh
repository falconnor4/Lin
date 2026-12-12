#!/usr/bin/env bash
# ================================================================================
# Splat packs and the collision world (std/linden/splatpack.c, splatpack_load.h, collide.c).
# --------------------------------------------------------------------------------
# A small scene of Gaussians is written as a 3DGS .ply -- a 10 m floor and a wall -- and converted twice:
#   - with no collision mesh: the pack's collision is worked out from the splats (the fallback), so a body
#     dropped over the floor lands on it, one walked at the wall stops at it, and a ray down meets the floor;
#   - with a collision mesh (an .obj: a quad half a metre up): the mesh is the collision, the cells step aside,
#     so the body lands on the quad and the wall, which the mesh does not have, is not there;
#   - cropped to the floor (--crop: an object cut out of what was captured around it): the wall's splats are not
#     kept, so its cells are not solid either -- the body lands on the floor and walks on past where the wall was.
# The answers must be the same with the function compiler on and off (LIN_FN_OFF=1): the questions are
# foreign calls inside the program's functions, and a loop that asks them is compiled (the plugin declares them
# QUERIES, src/lin.h) and must make them as the net does -- not read them as data, which spelled 0.
# usage: test/linden_splat.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f std/linden/linden.so ] || [ ! -x std/linden/splatpack ]; then
  make -s std/linden/linden.so std/linden/splatpack >/dev/null 2>&1 || { echo "linden_splat: SKIP (Linden cannot be built)"; exit 0; }
fi
fail=0
python3 - "$TMP/scene.ply" <<'EOF'
import struct, sys, math
props = ["x","y","z","f_dc_0","f_dc_1","f_dc_2","opacity","scale_0","scale_1","scale_2","rot_0","rot_1","rot_2","rot_3"]
sp = []
op = math.log(0.95 / 0.05)
for i in range(100):                      # the floor: y = 0, x and z from -5 to 5, flat discs 0.06 across
  for k in range(100):
    sp.append((-5 + 0.1 * i, 0.0, -5 + 0.1 * k, 0.3, 0.2, 0.1, op, math.log(0.06), math.log(0.01), math.log(0.06), 1, 0, 0, 0))
for i in range(10):                       # the wall: x from 2 to 3, y from 0 to 2, z from -2 to 2
  for j in range(20):
    for k in range(40):
      sp.append((2.05 + 0.1 * i, 0.05 + 0.1 * j, -1.95 + 0.1 * k, 0.5, 0.5, 0.5, op, math.log(0.06), math.log(0.06), math.log(0.06), 1, 0, 0, 0))
with open(sys.argv[1], "wb") as f:
  f.write(("ply\nformat binary_little_endian 1.0\nelement vertex %d\n" % len(sp)).encode())
  for p in props: f.write(("property float %s\n" % p).encode())
  f.write(b"end_header\n")
  for s in sp: f.write(struct.pack("<14f", *s))
EOF
printf 'v -5 0.5 -5\nv 5 0.5 -5\nv 5 0.5 5\nv -5 0.5 5\nf 1 2 3\nf 1 3 4\n' > "$TMP/floor.obj"
opts="--up 0,1,0 --origin 0,0,0 --region -6,-1,-6,6,4,6"
std/linden/splatpack "$TMP/scene.ply" "$TMP/cells.lsp" $opts >"$TMP/c.log" 2>&1 || { echo "FAIL: splatpack (cells)"; cat "$TMP/c.log"; fail=1; }
std/linden/splatpack "$TMP/scene.ply" "$TMP/crop.lsp" $opts --crop -6,-1,-6,6,0.03,6 >"$TMP/k.log" 2>&1 || { echo "FAIL: splatpack (crop)"; cat "$TMP/k.log"; fail=1; }
grep -q "^splatpack: 10000 of 18000 splats kept" "$TMP/k.log" || { echo "FAIL: the crop kept $(grep -o '[0-9]* of [0-9]* splats kept' "$TMP/k.log"), want the floor's 10000 of 18000"; fail=1; }
std/linden/splatpack "$TMP/scene.ply" "$TMP/mesh.lsp" $opts --collision "$TMP/floor.obj" >"$TMP/m.log" 2>&1 || { echo "FAIL: splatpack (mesh)"; cat "$TMP/m.log"; fail=1; }
query() {   # pack -> the program printing: the landing height (cm), the stop at the wall (cm), inside the wall?, the ray down (cm)
  cat > "$TMP/q.lin" <<EOF
(load "std/std.lin")
(load "std/linden/linden.lin")
(load "std/linden/linden3d.lin")
(define cm (\v (str_of_num (f2i (fmul v 100.0)))))
(define land (\y (fadd (fadd y -0.5) (l3.clip 0.0 y 0.0 0.3 0.5 0.3 1 -5.0))))
(define walk (\x (fadd (fadd x 0.3) (l3.clip x 1.5 0.0 0.3 0.5 0.3 0 5.0))))
(define fall (\y (\n (if (eq n 0) (fadd y -0.5) (fall (fadd y (l3.clip 0.0 y 0.0 0.3 0.5 0.3 1 -0.1)) (sub n 1))))))
(io_wait (load_lib linden.plugin) (\_
 (l3.splatpack 0 "$1" 7 (\_
 (io_print (cm (land 3.0)) (\_ (io_print " " (\_ (io_print (cm (walk 0.0)) (\_ (io_print " " (\_
 (io_print (if (l3.overlap 2.5 1.0 0.0 0.1 0.1 0.1) "in" "out") (\_ (io_print " " (\_
 (io_print (cm (l3.ray 0.0 3.0 0.0 0.0 -1.0 0.0 100.0)) (\_ (io_print " " (\_
 (io_print (cm (fall 3.0 60)) (\_ (io_print "\n" (\_ io_done))))))))))))))))))))))))
EOF
  env "${@:2}" LIN_FN_DEBUG=1 timeout 300 "$LIN_BIN" "$TMP/q.lin" 2>"$TMP/q.err"
}
in_range() { [ "$1" -ge "$2" ] 2>/dev/null && [ "$1" -le "$3" ]; }
if [ $fail = 0 ]; then
  read -r ly wx inw ry fy <<<"$(query "$TMP/cells.lsp")"
  # a loop that asks: compiled (the plugin declares the questions queries), and landing where one long move lands
  grep -q "folded a call" "$TMP/q.err" && [ "$fy" = "$ly" ] || { echo "FAIL: the falling loop: compiled? $(grep -c 'folded a call' "$TMP/q.err") folds; landed at $fy cm, one move at $ly"; fail=1; }
  # the floor's cells are its discs' 1 cm and the cell they reach (0.125 m): the feet land at most a cell or two up
  in_range "$ly" 0 30 && in_range "$wx" 170 205 && [ "$inw" = in ] && in_range "$ry" 270 300 \
    || { echo "FAIL: the cells: landed at $ly cm, stopped at the wall at $wx cm, $inw the wall, the ray down $ry cm"; fail=1; }
  off=$(query "$TMP/cells.lsp" LIN_FN_OFF=1)
  [ "$off" = "$ly $wx $inw $ry $fy" ] || { echo "FAIL: compiled '$ly $wx $inw $ry $fy', the net's '$off'"; fail=1; }
  read -r my mx minw mry _ <<<"$(query "$TMP/mesh.lsp")"
  in_range "$my" 49 51 && [ "$mx" = 530 ] && [ "$minw" = out ] && in_range "$mry" 249 251 \
    || { echo "FAIL: the mesh: landed at $my cm (want 50), walked to $mx cm (want 530: no wall), $minw the wall, the ray down $mry cm (want 250)"; fail=1; }
  read -r ky kx kinw _ _ <<<"$(query "$TMP/crop.lsp")"
  in_range "$ky" 0 30 && [ "$kx" = 530 ] && [ "$kinw" = out ] \
    || { echo "FAIL: the crop: landed at $ky cm (want the floor), walked to $kx cm (want 530: the wall cropped away), $kinw the wall"; fail=1; }
fi
# PIECES OF A LEVEL beside the pack's cells: boxes a recursion computes (a platform 1 m up over the floor, in two
# halves) go in as one mesh (l3.col_mesh), solid where they are drawn, and the cells stay -- the wall is still there.
# The same boxes as a recursive list of l3.col_box calls (a slab 4 m up) are made too, each with its own copy's
# operands (src/io.c, FOLLOWING THE COPY A WALK CAME DOWN): they once went unmade, and then each got the first's.
if [ $fail = 0 ]; then
  cat > "$TMP/p.lin" <<EOF
(load "std/std.lin")
(load "std/linden/linden.lin")
(load "std/linden/linden3d.lin")
(define cm (\v (str_of_num (f2i (fmul v 100.0)))))
(define cx (\i (fsub (fmul 1.0 (i2f i)) 1.5)))
(define plat (\g (\i (if (eq i 2) g (plat (l3.box g (cx i) 1.0 0.0 0.5 0.05 0.5) (add i 1))))))
(define listed (\i (if (eq i 2) nil (cons (l3.col_box (fsub (cx i) 0.5) 4.0 -0.5 (fadd (cx i) 0.5) 4.1 0.5) (listed (add i 1))))))
(define land (\x (\y (fadd (fadd y -0.5) (l3.clip x y 0.0 0.3 0.5 0.3 1 -5.0)))))
(io_wait (load_lib linden.plugin) (\_
 (l3.seq (cons (l3.splatpack 0 "$TMP/cells.lsp" 7) (cons (l3.col_mesh (plat (array 0 0.0) 0)) (listed 0))) (\_
 (io_print (cm (land -1.5 3.0)) (\_ (io_print " " (\_ (io_print (cm (land -0.5 3.0)) (\_ (io_print " " (\_
 (io_print (cm (land 1.0 3.0)) (\_ (io_print " " (\_
 (io_print (if (l3.overlap 2.5 1.5 0.0 0.1 0.1 0.1) "in" "out") (\_ (io_print " " (\_
 (io_print (if (l3.overlap -1.5 4.05 0.0 0.1 0.01 0.1) "in" "out") (\_ (io_print " " (\_
 (io_print (if (l3.overlap -0.5 4.05 0.0 0.1 0.01 0.1) "in" "out") (\_ (io_print "\n" (\_ io_done))))))))))))))))))))))))))))
EOF
  read -r p1 p2 pf pw l1 l2 <<<"$(LINDEN_HEADLESS=1 timeout 300 "$LIN_BIN" "$TMP/p.lin" 2>"$TMP/p.err")"
  # the platform's top is 1.05 m: the feet land there over either half, and on the floor (cells) past it
  in_range "$p1" 104 106 && in_range "$p2" 104 106 && in_range "$pf" 0 30 && [ "$pw" = in ] \
    || { echo "FAIL: pieces: landed at $p1 and $p2 cm over the platform (want 105), $pf cm past it (want the floor), $pw the wall (want in)"; cat "$TMP/p.err"; fail=1; }
  [ "$l1 $l2" = "in in" ] && ! grep -q "was not made" "$TMP/p.err" \
    || { echo "FAIL: pieces: the listed boxes: $l1 the first, $l2 the second (want in in)"; cat "$TMP/p.err"; fail=1; }
fi
if [ $fail = 0 ]; then echo "linden_splat: OK (a pack's fallback collision from its splats; a collision mesh in its place; a crop; compiled and net answers equal; a level's pieces beside the cells)"; fi
exit $fail
