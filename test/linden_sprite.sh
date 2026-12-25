#!/usr/bin/env bash
# Sprites with opacity, a turn and a source rectangle, and a looping sound faded out (test/linden_sprite.lin).
# usage: test/linden_sprite.sh <lin> <std-dir>
LIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
cd "$(dirname "$0")/.."
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
LINDEN_HEADLESS=1 LINDEN_FRAMES=12 LINDEN_PPM="$T/f.ppm" LINDEN_WAV="$T/f.wav" LIN_NATIVE_CACHE="$T/cache" \
  timeout 600 "$LIN" test/linden_sprite.lin >"$T/log" 2>&1 || { echo "FAIL: the program failed"; tail -5 "$T/log"; exit 1; }
python3 - "$T" <<'PY'
import sys, struct
T = sys.argv[1]
b = open(T + '/f.ppm', 'rb').read(); px = b.split(b'\n', 3)[3]
at = lambda x, y: tuple(px[(y * 64 + x) * 3:(y * 64 + x) * 3 + 3])
red, blue, white, black = (0xd9, 0x40, 0x2b), (0x2e, 0x5f, 0xb8), (255, 255, 255), (0, 0, 0)
for x, y, c, what in [(2, 2, (128, 128, 128), 'half opaque'), (30, 8, red, 'turned: left is on top'),
                      (30, 22, blue, 'turned: right is below'), (22, 15, black, 'turned: no longer wide'),
                      (40, 20, blue, 'part'), (47, 27, blue, 'part'), (48, 20, black, 'part ends'),
                      (56, 0, red, 'plain sprite'), (57, 0, blue, 'plain sprite')]:
    assert at(x, y) == c, (what, x, y, at(x, y), c)
w = open(T + '/f.wav', 'rb').read(); s = struct.unpack('<%dh' % ((len(w) - 44) // 2), w[44:])
loud = [i for i, v in enumerate(s) if v]
assert len(loud) > len(s) // 5, ('the loop plays on', len(loud), len(s))       # 100 samples alone are far fewer
assert loud[-1] < len(s) * 2 // 3, ('faded out', loud[-1], len(s))
PY
[ $? = 0 ] || { echo "FAIL: the picture or the sound is wrong"; exit 1; }
echo "linden_sprite: OK (opacity, a turned sprite, a stretched part; a loop played and faded out)"
