#!/usr/bin/env bash
# web/build.sh: Lin for the browser -- the engine, the std and its drivers, as one WebAssembly module.
#
#   web/build.sh [-o out-dir] [-a path ...] [program.lin ...]
#
# -a adds a file or a directory of the game's own to the page's files, at the same relative path (its other
# modules, its pictures).  It may be given more than once.
#
# LIN_EMCC_FLAGS adds flags to the final link (e.g. --profiling-funcs, for names in a stack trace).
# Needs emcc (`nix shell nixpkgs#emscripten`) and, to compile programs' units ahead, the native ./lin
# built from this tree (`make all`).  Writes <out-dir>/lin.js, lin.wasm and lin.data (the std), and the same
# engine with threads: lin-mt.js, lin-mt.wasm, lin-mt.data.
#
# THREADS.  A compiled unit splits its work across threads natively (fn.c, AUTOMATIC PARALLELISM).  In a page,
# threads are Web Workers sharing the module's memory, and shared memory exists only in a page that is
# cross-origin isolated (COOP/COEP headers: web/coi.js supplies them where the host does not).  So both are
# built: the page loads lin-mt.js when it is isolated and lin.js when it is not.  The threads are made ahead
# (a pool, one per core: a page cannot wait for a worker to start), and a task that finds the pool empty runs
# where it is -- the unit's own fallback -- so the answer, and the picture, is the same either way.
#
# THE FUNCTION COMPILER, AHEAD.  Natively, std/drivers/fn compiles a program's hot recursive functions to C
# and runs them, compiling as the program runs.  A page has no C compiler, so for each program named here the
# native engine runs it once with LIN_FN_EMIT_DIR set: every unit it compiles is also written out, under the
# key the browser's engine will compute for the same unit.  Those units are compiled with emcc and linked in;
# in the page the function compiler writes the same source, finds it by that key and runs it.  A unit not
# compiled ahead is computed by the net instead: the same answer, more slowly.  See web/README.md.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=web/dist; PROGS=(); ADDS=()
while [ $# -gt 0 ]; do
  case "$1" in
    -o) OUT=$2; shift 2 ;;
    -a) a=${2#./}; case "$a" in /*|..|../*|*/../*) echo "web/build.sh: -a takes a path under the tree: $2" >&2; exit 1 ;; esac
        [ -e "$a" ] || { echo "web/build.sh: no such file: $2" >&2; exit 1; }; ADDS+=(--preload-file "${a%/}@/${a%/}"); shift 2 ;;
    *) PROGS+=("$1"); shift ;;
  esac
done
mkdir -p "$OUT"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
UNITS=web/units_none.c; UOBJS=()
if [ ${#PROGS[@]} -gt 0 ]; then
  [ -x ./lin ] || { echo "web/build.sh: build the native engine first (make all)" >&2; exit 1; }
  mkdir -p "$TMP/units"
  for p in "${PROGS[@]}"; do
    echo "web/build.sh: compiling the units of $p ahead"
    # (a Linden game runs until it is stopped: headless, for as many frames as LINDEN_FRAMES says)
    LINDEN_HEADLESS=1 LINDEN_FRAMES=${LINDEN_FRAMES:-600} LIN_FN_EMIT_DIR="$TMP/units" LIN_NO_CACHE=1 ./lin -t 1 "$p" > /dev/null
  done
  UNITS="$TMP/units.c"
  { echo '#include <stdint.h>'
    echo 'typedef int64_t (*Entry)(const int64_t *, int threads);'
    echo 'typedef struct { uint64_t h; Entry entry; int *aborted; void (*release)(void); } LinFnUnit;'
  } > "$UNITS"
  rows=""
  for c in "$TMP"/units/fn-*.c; do
    [ -e "$c" ] || continue
    h=$(basename "$c" .c); h=${h#fn-}
    # (each unit names its entry, abort flag and release alike: renamed apart, one per unit)
    # (twice: an object built for shared memory links only into the threaded engine, and the other way round)
    D="-Dlin_fn_entry=lin_fn_entry_$h -Dlin_fn_entry_here=lin_fn_entry_here_$h -Dlin_fn_aborted=lin_fn_aborted_$h -Dlin_fn_release=lin_fn_release_$h"
    emcc -O2 -std=gnu99 -w -c "$c" -o "$TMP/u-$h.o" $D
    emcc -O2 -std=gnu99 -w -pthread -c "$c" -o "$TMP/u-$h.mt.o" $D
    UOBJS+=("$TMP/u-$h.o")
    rel=0; grep -q 'lin_fn_release(void)' "$c" && rel="lin_fn_release_$h"
    echo "extern int64_t lin_fn_entry_$h(const int64_t *, int); extern int lin_fn_aborted_$h;" >> "$UNITS"
    [ "$rel" != 0 ] && echo "extern void lin_fn_release_$h(void);" >> "$UNITS"
    rows="$rows  { 0x$h, lin_fn_entry_$h, &lin_fn_aborted_$h, $rel },\n"
  done
  printf 'const LinFnUnit lin_fn_units[] = {\n%b  { 0, 0, 0, 0 }\n};\n' "$rows" >> "$UNITS"
  echo "web/build.sh: ${#UOBJS[@]} unit(s) compiled ahead"
fi
SRCS="src/*.c std/drivers/arith.c std/drivers/readback.c std/drivers/text.c std/drivers/simd.c std/drivers/fn.c std/drivers/copy.c std/linden/linden.c std/linden/linden3d.c std/linden/collide.c web/plugins.c $UNITS"
# A deep stack (the reducer and the parser recurse as deep as the program's data); memory that grows.
link() {   # link <name> [flags...]: the engine as <out>/<name>.js
  local name=$1; shift
  emcc -O2 -std=gnu99 -DLIN_STATIC -msimd128 -w ${LIN_EMCC_FLAGS:-} "$@" $SRCS -o "$OUT/$name.js" \
    -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createLin -sINVOKE_RUN=0 -sEXIT_RUNTIME=0 \
    -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=256MB -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=64MB \
    -sEXPORTED_FUNCTIONS=_main,_lin_resume,_linden_fb,_linden_w,_linden_h,_linden_input,_linden_resize,_linden_audio,_linden_rate,_linden_net_out,_linden_net_out_len,_linden_net_seq,_linden_net_in \
    -sEXPORTED_RUNTIME_METHODS=callMain,FS,ENV,HEAPU8,wasmMemory \
    --preload-file std@/std \
    --preload-file examples/linden/assets@/examples/linden/assets ${ADDS[@]+"${ADDS[@]}"} \
    --exclude-file '*.so' --exclude-file '*.c' -lm -lGL -sMAX_WEBGL_VERSION=2
}
link lin -sENVIRONMENT=web,node ${UOBJS[@]+"${UOBJS[@]}"}
MTOBJS=(); for o in ${UOBJS[@]+"${UOBJS[@]}"}; do MTOBJS+=("${o%.o}.mt.o"); done
# (a thread's stack is carved from the module's memory: 8 MB each -- a unit asking for more gets that, and its
# stack guard reads where the stack really ends, so a task too deep for it gives up to the net, never overflows)
link lin-mt -pthread -sENVIRONMENT=web,worker,node -sPTHREAD_POOL_SIZE=navigator.hardwareConcurrency \
  -sDEFAULT_PTHREAD_STACK_SIZE=8MB ${MTOBJS[@]+"${MTOBJS[@]}"}
# THE THREADS' SCRIPT, VERSIONED.  A page loads lin-mt.js?v=<version> (below), but Emscripten starts each thread
# with new Worker(new URL("lin-mt.js", import.meta.url)), and that URL drops the query: a thread would ask for plain
# lin-mt.js, which a cache may hold from the last build -- its imports not the new lin-mt.wasm's ("LinkError: import
# object field 'invoke_...' is not a Function").  So the thread asks with the page's query (its import.meta.url has
# it).  If Emscripten writes the URL some other way, the build stops.
python3 - "$OUT/lin-mt.js" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
old = 'new URL("lin-mt.js",import.meta.url)'
if s.count(old) != 1: sys.exit('web/build.sh: lin-mt.js does not start its threads as expected (new URL("lin-mt.js",import.meta.url))')
open(p, 'w').write(s.replace(old, 'new URL("lin-mt.js"+new URL(import.meta.url).search,import.meta.url)'))
PY
# The programs themselves, for a page to run (web/linden.html lists games.txt)
mkdir -p "$OUT/games"; : > "$OUT/games.txt"
for p in ${PROGS[@]+"${PROGS[@]}"}; do cp "$p" "$OUT/games/$(basename "$p")"; basename "$p" >> "$OUT/games.txt"; done
# THE BUILD'S VERSION, which the pages put on every URL of the engine.  A browser keeps each file of a deploy for a
# while (GitHub Pages: ten minutes), so after a new deploy it could hold the old lin.js with the new lin.wasm -- whose
# imports the old glue does not define (seen: "import object field 'invoke_ij' is not a Function").  The pages fetch
# this file uncached and load ./dist/<file>?v=<version>, which no cache has seen with another build.
cat "$OUT"/lin.js "$OUT"/lin.wasm "$OUT"/lin.data "$OUT"/lin-mt.js "$OUT"/lin-mt.wasm "$OUT"/games.txt | cksum | cut -d' ' -f1 > "$OUT/version.txt"
echo "web/build.sh: wrote $OUT/lin.js, lin.wasm, lin.data, and lin-mt.* (threads)"
