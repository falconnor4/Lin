#!/usr/bin/env bash
# test/linden_web.sh: Linden's games in the browser's engine (web/build.sh), against the native engine.
#
#   test/linden_web.sh <dist> [game.lin ...]
#
# <dist> is a web build of the games (web/build.sh -o <dist> game.lin ...: their units compiled ahead).  For each
# game, run headless for the same frames at the same size:
#   * the browser's engine runs every frame asked -- one thread and threads -- where a game the native engine runs
#     must not stop early (web/run.mjs: a page's "the game ended", as when the page's engine asks for a unit the
#     build never compiled);
#   * it finds every unit it compiles among those the build compiled ahead (LIN_FN_DEBUG's "was not compiled into
#     this build"): a miss is a step the native run compiled one way and the page another -- what put "the game
#     ended" on whenwasnow.com (falconnor4/Lin#33) -- and it runs on, slower or not at all;
#   * it draws what the native engine draws.  Linden's renderer is the same on every machine (its own exp, a stable
#     sort, a fixed order of blending), but a game's own maths goes through the C library's (sinf, powf...), and the
#     two builds' libraries may round a last bit differently -- which a bake's ray can turn into a pixel the other
#     side of an edge (courtyard.lin: 11 channels 1 off on one machine, 71 up to 15 off on GitHub's).  So at most 1
#     channel in 1000 may differ, by any amount; more is a bug in one of the two builds.  With SAVE_DIR set, the
#     frames of a game that differs at all are kept there, native and browser, to be looked at.
# Needs node; without a dist (no emcc where it was built) it skips.
set -u
DIST=${1:-}; shift || true
LIN_BIN=${LIN_BIN:-./lin}
if [ -z "$DIST" ] || [ ! -f "$DIST/lin.js" ]; then echo "linden_web: SKIP (no web build: web/build.sh -o <dist> <games>)"; exit 0; fi
command -v node >/dev/null || { echo "linden_web: SKIP (no node)"; exit 0; }
[ -f std/linden/linden.so ] || { echo "linden_web: SKIP (no plugin: make linden)"; exit 0; }
[ $# -gt 0 ] || set -- examples/linden/three.lin examples/linden/courtyard.lin examples/linden/splatyard.lin
FRAMES=${FRAMES:-6} RES=${RES:-320x180}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cat >"$TMP/same.py" <<'PY'
import sys
def ppm(p):
    b = open(p, 'rb').read(); parts = b.split(b'\n', 3); return parts[1], parts[3]
(sa, a), (sb, b) = ppm(sys.argv[1]), ppm(sys.argv[2])
if sa != sb: print('bad the frames are %s and %s' % (sa.decode(), sb.decode())); sys.exit()
d = [abs(x - y) for x, y in zip(a, b)]
n, m = sum(1 for x in d if x), max(d)
if n == 0: print('ok the same pixels as native')
elif n * 1000 <= len(d): print('ok the same pixels as native, but %d of %d channels off, by at most %d' % (n, len(d), m))
else: print('bad %d of %d channels differ from native, by at most %d' % (n, len(d), m))
PY
fail=0
for g in "$@"; do
  name=$(basename "$g" .lin)
  LINDEN_HEADLESS=1 LINDEN_FRAMES=$FRAMES LINDEN_RES=$RES LINDEN_PPM="$TMP/$name-native.ppm" timeout 600 "$LIN_BIN" "$g" >"$TMP/$name-native.log" 2>&1
  [ -s "$TMP/$name-native.ppm" ] || { echo "linden_web: FAIL ($name: the native engine wrote no frame)"; tail -5 "$TMP/$name-native.log"; fail=1; continue; }
  for mt in 0 1; do
    LIN_FN_DEBUG=1 LIN_WEB_MT=$mt LINDEN_FRAMES=$FRAMES LINDEN_RES=$RES LINDEN_PPM="$TMP/$name-web$mt.ppm" timeout 600 node web/run.mjs "$DIST" "$g" >"$TMP/$name-web$mt.log" 2>&1
    st=$?
    what="$name, the browser's engine$([ $mt = 1 ] && echo ' with threads')"
    if [ $st -ne 0 ]; then echo "linden_web: FAIL ($what: exit status $st)"; grep -v '^fn: ' "$TMP/$name-web$mt.log" | tail -5; fail=1; continue; fi
    miss=$(grep -c 'was not compiled into this build' "$TMP/$name-web$mt.log")
    if [ "$miss" -ne 0 ]; then echo "linden_web: FAIL ($what: $miss unit(s) it compiled were not compiled ahead by the build)"; fail=1; continue; fi
    same=$(python3 "$TMP/same.py" "$TMP/$name-native.ppm" "$TMP/$name-web$mt.ppm")
    if [ -n "${SAVE_DIR:-}" ] && ! cmp -s "$TMP/$name-native.ppm" "$TMP/$name-web$mt.ppm"; then
      mkdir -p "$SAVE_DIR" && cp "$TMP/$name-native.ppm" "$TMP/$name-web$mt.ppm" "$SAVE_DIR/"
    fi
    if [ "${same%% *}" != ok ]; then echo "linden_web: FAIL ($what: ${same#* })"; fail=1; continue; fi
    echo "linden_web: ok ($what, $FRAMES frames at $RES: ${same#ok })"
  done
done
exit $fail
