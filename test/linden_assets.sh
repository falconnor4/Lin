#!/usr/bin/env bash
# ================================================================================
# Linden's sprites and sound (examples/linden/linden.c, SPRITES and SOUND), and the tutorial game that uses them.
#   - PNG files decode to exactly the pixels written into them: RGBA through every row filter, stored and
#     compressed, and a 4-bit palette with a transparent colour (test/linden_png.py writes them);
#   - pixel art draws as written, mirrored when asked, see-through where it says so;
#   - a sound starts in the frame that carries it: its first sample is that frame's, and it lasts as long as it says;
#   - garden.lin (docs/linden-tutorial.md) plays the same, picture and sound, compiled on one thread or four and
#     on the net with the compiler switched off.
# usage: test/linden_assets.sh [LIN_BIN] [LIN_STD_DIR]
# ================================================================================
. "$(dirname "$0")/common.sh"
lin_test_env "${1:-}" "${2:-}" || exit 1
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ ! -f examples/linden/linden.so ]; then
  make -s examples/linden/linden.so >/dev/null 2>&1 || { echo "linden_assets: SKIP (examples/linden/linden.so cannot be built)"; exit 0; }
fi
fail=0
python3 test/linden_png.py "$TMP" || { echo "FAIL: could not write the test PNGs"; exit 1; }
cat > "$TMP/pngs.lin" <<LIN
(load "std/std.lin")
(load "examples/linden/linden.lin")
(define draw (\t (frame 120 24 (clear 1193046 (sprite 0 0 0 (sprite 40 0 1 (sprite 80 0 2 nil)))))))
(game_with (list3 (png "$TMP/rgba.png") (png "$TMP/rgba0.png") (png "$TMP/pal4.png")) draw (\t (\k t)) 0)
LIN
cat > "$TMP/art.lin" <<'LIN'
(load "std/std.lin")
(load "examples/linden/linden.lin")
(define draw (\t (frame 16 8 (clear 0 (sprite 1 1 0 (sprite_at 8 0 1 flip_x 1 (if (eq t 2) (coin nil) nil)))))))
(game_with (list2 (art "4.4/.4./4.4") (art "1.../11../111./1111")) draw (\t (\k (add t 1))) 0)
LIN
LINDEN_HEADLESS=1 LINDEN_FRAMES=2 LINDEN_PPM="$TMP/pngs.ppm" "$LIN_BIN" "$TMP/pngs.lin" >"$TMP/pngs.log" 2>&1
LINDEN_HEADLESS=1 LINDEN_FRAMES=10 LINDEN_PPM="$TMP/art.ppm" LINDEN_WAV="$TMP/art.wav" "$LIN_BIN" "$TMP/art.lin" >"$TMP/art.log" 2>&1
python3 - "$TMP" <<'PY' || fail=1
import sys, struct
T = sys.argv[1]; bad = []
def ppm(p):
    d = open(p, 'rb').read(); h = d.split(b'\n', 3); w, _ = map(int, h[1].split()); px = h[3]
    return lambda x, y: tuple(px[(y * w + x) * 3:(y * w + x) * 3 + 3])
truth, pal = eval(open(T + '/truth.txt').read())
at = ppm(T + '/pngs.ppm')
for k, (ox, t) in enumerate([(0, truth), (40, truth), (80, pal)]):
    n = sum(at(ox + x, y) != tuple(t[y][x] or (0x12, 0x34, 0x56)) for y in range(24) for x in range(40))
    if n: bad.append('PNG %d: %d pixels differ' % (k, n))
at = ppm(T + '/art.ppm')
want = ["................", ".#.#......##....", "..#......###....", ".#.#....####...."]
want = ["...........#...."] + want[1:]
got = [''.join('#' if at(x, y) != (0, 0, 0) else '.' for x in range(16)) for y in range(4)]
if got != want: bad.append('pixel art: drew %s' % got)
if at(1, 1) != (0xd9, 0x40, 0x2b): bad.append('pixel art: colour 4 is %s' % (at(1, 1),))
w = open(T + '/art.wav', 'rb').read(); s = struct.unpack('<%dh' % ((len(w) - 44) // 2), w[44:])
nz = [i for i, v in enumerate(s) if v]
first, last = (nz[0], nz[-1]) if nz else (-1, -1)
# the coin starts with frame 2 (sample 2 * 22050 / 60 = 735) and lasts 90 ms (1984 samples)
if not (735 <= first <= 736 and 2700 <= last <= 2720): bad.append('sound: samples %d..%d' % (first, last))
for b in bad: print('FAIL:', b)
sys.exit(1 if bad else 0)
PY
KEYS=$(python3 -c "print(','.join(['2']*20+['8']*20+['1']*20+['4']*20))")
play() {   # tag, env...
  local tag=$1; shift
  env "$@" LINDEN_HEADLESS=1 LINDEN_FRAMES=80 LINDEN_KEYS="$KEYS" LINDEN_PPM="$TMP/$tag.ppm" LINDEN_WAV="$TMP/$tag.wav" \
    LIN_NATIVE_CACHE="$TMP/cache-$tag" timeout 600 "$LIN_BIN" -t "${T:-1}" examples/linden/garden.lin >"$TMP/$tag.log" 2>&1
}
play g1 X=1; T=4 play g4 X=1; play gnet LIN_FN_OFF=1
for t in g1 g4 gnet; do
  [ -s "$TMP/$t.ppm" ] && [ -s "$TMP/$t.wav" ] || { echo "FAIL: garden ($t) drew or sounded nothing"; tail -5 "$TMP/$t.log"; fail=1; }
done
grep -q "parse error" "$TMP/g1.log" && { echo "FAIL: garden.lin does not parse"; grep "parse error" "$TMP/g1.log"; fail=1; }
[ $fail = 0 ] && for t in g4 gnet; do
  cmp -s "$TMP/g1.ppm" "$TMP/$t.ppm" || { echo "FAIL: garden's picture ($t) differs from one thread's"; fail=1; }
  cmp -s "$TMP/g1.wav" "$TMP/$t.wav" || { echo "FAIL: garden's sound ($t) differs from one thread's"; fail=1; }
done
[ $fail = 0 ] || exit 1
echo "linden_assets: OK (3 PNGs exact, pixel art and its mirror, a sound in its frame, garden.lin the same compiled and on the net)"
