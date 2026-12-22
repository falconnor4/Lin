#!/usr/bin/env bash
# A scaled image and recorded samples (test/linden_media.lin): the four pixels fill their quarters of the frame,
# and the WAV holds the samples at their level.
# usage: test/linden_media.sh <lin> <std-dir>
LIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
cd "$(dirname "$0")/.."
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
LINDEN_HEADLESS=1 LINDEN_FRAMES=4 LINDEN_PPM="$T/f.ppm" LINDEN_WAV="$T/f.wav" LIN_NATIVE_CACHE="$T/cache" LIN_FN_TIER=1 \
  timeout 600 "$LIN" test/linden_media.lin >"$T/log" 2>&1 || { echo "FAIL: the program failed"; tail -5 "$T/log"; exit 1; }
python3 - "$T" <<'PY'
import sys, struct
T = sys.argv[1]
b = open(T + '/f.ppm', 'rb').read(); px = b.split(b'\n', 3)[3]
assert len(px) == 64 * 36 * 3, 'frame size'
at = lambda x, y: tuple(px[(y * 64 + x) * 3:(y * 64 + x) * 3 + 3])
for (x, y, c) in [(0,0,(255,0,0)), (31,17,(255,0,0)), (32,0,(0,255,0)), (0,18,(0,0,255)), (63,35,(255,255,255))]:
    assert at(x, y) == c, ('pixel', x, y, at(x, y), c)
w = open(T + '/f.wav', 'rb').read(); s = struct.unpack('<%dh' % ((len(w) - 44) // 2), w[44:])
loud = [v for v in s if v]
assert 190 <= len(loud) <= 200, ('samples heard', len(loud))
assert max(loud) == 7999 or max(loud) == 8000, ('level', max(loud))
assert min(loud) in (-8000, -7999), ('level', min(loud))
PY
[ $? = 0 ] || { echo "FAIL: the picture or the sound is wrong"; exit 1; }
echo "linden_media: OK (a 2x2 image drawn 64x36; 200 recorded samples played)"
