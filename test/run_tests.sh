#!/usr/bin/env bash
# ================================================================================
# Lin test runner (working-tree aware)
# --------------------------------------------------------------------------------
# Runs the full Lin Confluence & Stability suite against a binary + std of your
# choice, rooted at the repository checkout.  Defaults to `./lin` (built from
# the current working tree, so uncommitted changes ARE tested - unlike `nix run
# .#test`, which only sees git-committed content because flakes stage `src = ./`).
#
# Usage:
#   test/run_tests.sh [LIN_BIN] [LIN_STD_DIR]        # run everything
#   LIN_BIN=./lin test/run_tests.sh
#   LIN_BIN=./lin LIN_STD_DIR=./std make test
#
# Mirror of flake.nix's `lin-test` runner (Tiers 1-5); keep both in sync.
# ================================================================================

set -e
. "$(dirname "$0")/common.sh"     # ROOT / LIN_BIN / STD_DIR resolution, shared (see test/common.sh)
lin_test_env "${1:-}" "${2:-}" || exit 1

pass=0; fail=0; total_checks=0
t_start=$(date +%s%3N 2>/dev/null || date +%s)

. "$ROOT/test/expect.sh"          # the shared `; expect` matcher (see test/expect.sh)

run_test() {
  f="$1"
  t0=$(date +%s%3N 2>/dev/null || date +%s)
  lin_expect_check "$LIN_BIN" "$f"
  t1=$(date +%s%3N 2>/dev/null || date +%s)
  dur=$((t1 - t0)); total_checks=$((total_checks + EXP_N))
  if [ "$EXP_OK" = 1 ]; then pass=$((pass+1)); printf "PASS %-32s (%2d checks, %3dms)\n" "$f" "$EXP_N" "$dur"
  else fail=$((fail+1)); printf "FAIL %-32s (got %d want %d)\n" "$f" "$(printf '%s\n' "$EXP_GOT" | grep -c . || true)" "$EXP_N"
    echo "--- want ---"; printf '%s\n' "$EXP_WANT"
    echo "--- got  ---"; printf '%s\n' "$EXP_GOT"
  fi
}

printf "Running Lin Confluence & Stability Test Suite against %s\n" "$LIN_BIN"

printf "[Tier 1: Core Interaction Calculus & Primitives]\n"
for f in test/levels.lin test/basics.lin test/booleans.lin test/combinators.lin test/pairs.lin test/scott.lin test/scott_arith.lin test/float.lin test/vector.lin test/math.lin test/strings.lin test/string.lin test/adts.lin test/multi_file.lin test/modules.lin test/numbers.lin test/higher_order.lin test/let.lin test/mutual.lin test/test_escapes_utf8.lin test/types.lin test/datatype.lin test/patterns.lin test/guards_fields.lin test/seq.lin test/array.lin test/owned_vector.lin test/string_ops.lin test/omap.lin test/hmap.lin test/big.lin test/regex.lin test/adt_types.lin test/loop.lin; do
  run_test "$f"
done

printf "[Tier 2: Foreign Function Interface & System Drivers]\n"
for f in test/float_share.lin test/ffi.lin test/ffi_advanced.lin test/ffi_systems.lin test/driver_gpu.lin test/gpu_dispatch.lin test/unison.lin test/simd_fold.lin test/redeclare_value.lin; do
  run_test "$f"
done

# Tier 2.05: the same GPU programs with the net reducer ON THE DEVICE (std/drivers/gpu.c, THE NET REDUCER), whenever
# a Vulkan device is there -- a CPU one (Mesa's lavapipe) counts, so a machine with no GPU still runs them.  The
# answers must be the CPU engine's, and LIN_GPU_SELFTEST must find every op the device computed equal to the host's.
if LIN_GPU_DEVICE=1 LIN_GPU_DEBUG=1 "$LIN_BIN" test/gpu_dispatch.lin 2>&1 >/dev/null | grep -q "net reducer runs on"; then
  for f in test/driver_gpu.lin test/gpu_dispatch.lin test/unison.lin; do
    LIN_GPU_DEVICE=1 run_test "$f"
    if LIN_GPU_DEVICE=1 LIN_GPU_SELFTEST=1 "$LIN_BIN" "$f" 2>&1 >/dev/null | grep -q "GPU selftest\] MISMATCH"; then
      fail=$((fail+1)); echo "FAIL $f: the device's ops differ from the host's (LIN_GPU_SELFTEST)"
    fi
  done
else
  echo "SKIP the device net reducer: no Vulkan device, or no glslangValidator to compile its shader"
fi

# Operands that only exist at RUN time (via getenv), so the folds they feed cannot be resolved at
# compile time.  N is what the program reads; it is fixed so the assertions can state values.
N=6 run_test test/runtime_ffi.lin

# A program that OBSERVES the world (a shell reading this process's environment): the interpreter
# answers for ITS process, and aot_equiv.py pins the build half -- the build must not run the
# command, must say what it stopped at, and the artifact must decide from its own environment.
run_test test/build_observe.lin

# ----------------------------------------------------------------------------
# Tier 2.5: Canonical cross-driver selftest
#   Runs std/selftest.lin under the base CPU engine (golden) and under every
#   registered driver, requiring value-for-value equality (test/driver_selftest.sh).
#   This is the CONTRACT any current or future driver must satisfy.
# ----------------------------------------------------------------------------
DS_LOG=$(mktemp)
if bash test/driver_selftest.sh "$LIN_BIN" "$STD_DIR" >"$DS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 46)); echo "PASS test/driver_selftest.sh (2 drivers x 23 probes)"
  rm -f "$DS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/driver_selftest.sh"; cat "$DS_LOG"; rm -f "$DS_LOG"
fi

# The driver ABI's other half: what happens when a hook misbehaves.  A parallel wave cannot grow the
# net, so an arg_fold that allocates past the wave's reservation used to write past the arrays
# (measured: SIGSEGV, ASan heap-buffer-overflow, `free(): invalid pointer`).  It is now diagnosed.
PG_LOG=$(mktemp)
if ! command -v python3 >/dev/null 2>&1; then
  fail=$((fail+1)); echo "FAIL test/parallel_guard.py (python3 not found)"
elif python3 test/parallel_guard.py "$LIN_BIN" "$STD_DIR" >"$PG_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 2)); echo "PASS test/parallel_guard.py ($(tail -1 "$PG_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/parallel_guard.py"; cat "$PG_LOG"
fi
rm -f "$PG_LOG"

# ----------------------------------------------------------------------------
# Tier 2.6: Independent soundness oracle
#   The sharing-sensitive files (sat / sat_verify / tseitin) are checked against
#   an independent evaluation of their boolean formulas rather than against their
#   own `; expect` comments: the suite previously ASSERTED the wrong values the
#   unsound fan sharing produced (sat_verify.lin documented its own answer as a
#   "superposition collapse false negative").  Editing an expectation can no
#   longer make an unsound engine pass.
# ----------------------------------------------------------------------------
SO_LOG=$(mktemp)
if ! command -v python3 >/dev/null 2>&1; then
  fail=$((fail+1)); echo "FAIL test/soundness_enum.py (python3 not found)"
elif python3 test/soundness_enum.py "$LIN_BIN" "$STD_DIR" \
     test/sat.lin test/sat_verify.lin test/tseitin.lin >"$SO_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 35)); echo "PASS test/soundness_enum.py (35 independent evaluations)"
  rm -f "$SO_LOG"
else
  fail=$((fail+1)); echo "FAIL test/soundness_enum.py"; cat "$SO_LOG"; rm -f "$SO_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 2.7: the function compiler never changes an answer.
#   test/fuzz_compile.py generates random programs (loops, tree recursion, lists, datatypes, records,
#   closures, nested / literal / wildcard patterns, some past the parallel threshold) and requires the
#   net's answer from each compiled, on one thread, and with freed blocks poisoned.  A seeded slice runs
#   here; `python3 test/fuzz_compile.py ./lin 500 <seed>` runs a long one.
# ----------------------------------------------------------------------------
FZ_LOG=$(mktemp)
if python3 test/fuzz_compile.py "$LIN_BIN" 16 3 >"$FZ_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 16)); echo "PASS test/fuzz_compile.py ($(tail -1 "$FZ_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fuzz_compile.py"; cat "$FZ_LOG"
fi
rm -f "$FZ_LOG"

# ----------------------------------------------------------------------------
# Tier 2.71: the net gives the language's answers.
#   test/fuzz_net.py generates typed random programs made of what sharing makes hard (closures used many times,
#   `if` choosing between lambdas, closures built in an accumulator, recursion through a function argument) and
#   requires the answers of a call-by-need evaluator written apart from the net, on the net alone and compiled,
#   within a time bound.  Run on the engine before src/io.c's WHEN COPY 1 IS NOT A GUESS, it finds that hang in
#   5 of 145 programs.  A seeded slice runs here; `python3 test/fuzz_net.py ./lin 500 <seed>` runs a long one.
# ----------------------------------------------------------------------------
FN_LOG=$(mktemp)
if python3 test/fuzz_net.py "$LIN_BIN" 60 1 >"$FN_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 60)); echo "PASS test/fuzz_net.py ($(tail -1 "$FN_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fuzz_net.py"; cat "$FN_LOG"
fi
rm -f "$FN_LOG"

# ----------------------------------------------------------------------------
# Tier 2.72: and over DATA.  test/fuzz_data.py is the same oracle over lists, trees, a sum type, arrays, strings
#   and floats -- what the compiler turns into loops, vectors and updates in place.
# ----------------------------------------------------------------------------
FD_LOG=$(mktemp)
if python3 test/fuzz_data.py "$LIN_BIN" 60 1 >"$FD_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 60)); echo "PASS test/fuzz_data.py ($(tail -1 "$FD_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fuzz_data.py"; cat "$FD_LOG"
fi
rm -f "$FD_LOG"

# ----------------------------------------------------------------------------
# Tier 2.73: memory the net must give back (test/net_memory.sh).
# ----------------------------------------------------------------------------
if NM_OUT=$(bash test/net_memory.sh "$LIN_BIN" 2>&1); then
  pass=$((pass+1)); total_checks=$((total_checks + 7)); echo "PASS test/net_memory.sh ($NM_OUT)"
else
  fail=$((fail+1)); echo "FAIL test/net_memory.sh"; echo "$NM_OUT"
fi

# ----------------------------------------------------------------------------
# Tier 2.74: an ordinary function shaped like an operator's head does not compute its argument.
if NO_OUT=$(bash test/not_an_operator.sh "$LIN_BIN" 2>&1); then
  pass=$((pass+1)); total_checks=$((total_checks + 20)); echo "PASS test/not_an_operator.sh ($NO_OUT)"
else
  fail=$((fail+1)); echo "FAIL test/not_an_operator.sh"; echo "$NO_OUT"
fi

# ----------------------------------------------------------------------------
# Tier 2.75: Lévy optimality -- the engine's actual headline claim.
#   A value-based test cannot see a re-reduced shared redex: the answer is still right, only the
#   work is wrong.  test/optimality.py measures the work instead (see its docstring).
# ----------------------------------------------------------------------------
OPT_LOG=$(mktemp)
if ! command -v python3 >/dev/null 2>&1; then
  fail=$((fail+1)); echo "FAIL test/optimality.py (python3 not found)"
elif python3 test/optimality.py "$LIN_BIN" "$STD_DIR" >"$OPT_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 12)); echo "PASS test/optimality.py ($(tail -1 "$OPT_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/optimality.py"; cat "$OPT_LOG"
fi
rm -f "$OPT_LOG"

# ----------------------------------------------------------------------------
# Tier 2.8: no hardcoded limits.
#   Lin's rule is that a limit is DERIVED from the data (a net's node count, a spine's length, an
#   e-graph's class count) -- and that a chosen one is written down with a reason instead of hiding
#   in the tree.  test/no_caps.py audits the core and the drivers and fails on anything undeclared,
#   so a new hardcoded cap cannot land quietly.  `python3 test/no_caps.py --list` is the inventory.
# ----------------------------------------------------------------------------
NC_LOG=$(mktemp)
if python3 test/no_caps.py >"$NC_LOG" 2>&1; then
  n=$(sed -n 's/.*: \([0-9]*\) findings.*/\1/p' "$NC_LOG" | head -1)
  pass=$((pass+1)); total_checks=$((total_checks + ${n:-0})); echo "PASS test/no_caps.py ($(sed -n 2p "$NC_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/no_caps.py"; cat "$NC_LOG"
fi
rm -f "$NC_LOG"

# ----------------------------------------------------------------------------
# Tier 2.79: input arrives as a list (test/io_input.sh).
# ----------------------------------------------------------------------------
IO_LOG=$(mktemp)
if bash test/io_input.sh "$LIN_BIN" >"$IO_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 2)); echo "PASS test/io_input.sh ($(tail -1 "$IO_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/io_input.sh"; cat "$IO_LOG"
fi
rm -f "$IO_LOG"

# ----------------------------------------------------------------------------
# Tier 2.796: the 3D Linden scene, its shader Lin: the same picture on the GPU, the CPU's threads, and with the
# frame's constants compiled in; the frame's unit compiled once for the run (test/linden_3d.sh).
L3_LOG=$(mktemp)
if bash test/linden_3d.sh "$LIN_BIN" >"$L3_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 6)); echo "PASS test/linden_3d.sh ($(tail -1 "$L3_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_3d.sh"; cat "$L3_LOG"
fi
rm -f "$L3_LOG"
# Tier 2.7960: splat packs and the collision world: a scene's fallback collision worked out from its splats, a
# collision mesh in its place, the same answers compiled and from the net, and a level's computed pieces beside
# the cells (test/linden_splat.sh).
LP_LOG=$(mktemp)
if bash test/linden_splat.sh "$LIN_BIN" >"$LP_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 11)); echo "PASS test/linden_splat.sh ($(tail -1 "$LP_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_splat.sh"; cat "$LP_LOG"
fi
rm -f "$LP_LOG"
# Tier 2.79605: the other players: a game's words sent and heard back through the queries, compiled and on the net
# (test/linden_net.sh).
LN_LOG=$(mktemp)
if bash test/linden_net.sh "$LIN_BIN" >"$LN_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 7)); echo "PASS test/linden_net.sh ($(tail -1 "$LN_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_net.sh"; cat "$LN_LOG"
fi
rm -f "$LN_LOG"
# Tier 2.7961: per-pixel Lin shaders (std/linden/shader.lin): three examples at two window sizes, each picture the
# window's size and the same from the GPU and the CPU's threads (test/linden_shader.sh).
FS_LOG=$(mktemp)
if bash test/fn_share.sh "$LIN_BIN" "$STD_DIR" >"$FS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 9)); echo "PASS test/fn_share.sh ($(tail -1 "$FS_LOG"))"
  rm -f "$FS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/fn_share.sh"; cat "$FS_LOG"; rm -f "$FS_LOG"
fi

LS_LOG=$(mktemp)
if bash test/linden_shader.sh "$LIN_BIN" >"$LS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 26)); echo "PASS test/linden_shader.sh ($(tail -1 "$LS_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_shader.sh"; cat "$LS_LOG"
fi
rm -f "$LS_LOG"
# Tier 2.7962: std/shader.lin without an engine -- its picture compiled equals the net's by every loop form (rows or
# a header, fold or written in place), and lets ten deep compile in bounded memory (test/std_shader.sh).
SS_LOG=$(mktemp)
if bash test/std_shader.sh "$LIN_BIN" >"$SS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 7)); echo "PASS test/std_shader.sh ($(tail -1 "$SS_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/std_shader.sh"; cat "$SS_LOG"
fi
rm -f "$SS_LOG"
# Linden's 3D engine: the courtyard bakes its light field in Lin, uploads its world and renders at LINDEN_RES; the
# light field carries the walls' colours onto the sand (test/linden_courtyard.sh).
LC_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/linden_courtyard.sh >"$LC_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/linden_courtyard.sh ($(tail -1 "$LC_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_courtyard.sh"; cat "$LC_LOG"
fi
rm -f "$LC_LOG"
# Linden's splats: the world that stands still as 3D Gaussians, what moves as meshes -- the same picture on any
# number of threads, a mesh's shadow on the splats, a mesh hidden behind them (test/linden_splats.sh).
FS_LOG=$(mktemp)
if bash test/fn_share.sh "$LIN_BIN" "$STD_DIR" >"$FS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 9)); echo "PASS test/fn_share.sh ($(tail -1 "$FS_LOG"))"
  rm -f "$FS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/fn_share.sh"; cat "$FS_LOG"; rm -f "$FS_LOG"
fi

LS_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/linden_splats.sh >"$LS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/linden_splats.sh ($(tail -1 "$LS_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_splats.sh"; cat "$LS_LOG"
fi
rm -f "$LS_LOG"
# A real splat scene: the Lego bulldozer (examples/linden/lego.lin, 172k trained splats) drawn whole, the same on
# any number of threads, the right way up, its camera moved by the keys (test/linden_lego.sh; skips without the
# pack, which examples/linden/assets/lego.sh makes).
LL_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/linden_lego.sh >"$LL_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/linden_lego.sh ($(tail -1 "$LL_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_lego.sh"; cat "$LL_LOG"
fi
rm -f "$LL_LOG"

# Tier 2.7965: the GPU renderer (LINDEN_GPU=1: OpenGL ES 3 through EGL) draws what the CPU's draws -- meshes, light
# field, lights, shadows, bloom, lit and baked splats, at 640x360 and 1920x1080 (test/linden_gpu.sh; skips with no
# GPU, unless LINDEN_GPU_REQUIRED=1, as in CI, where Mesa's llvmpipe is the GPU).
LG_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/linden_gpu.sh >"$LG_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/linden_gpu.sh ($(tail -1 "$LG_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_gpu.sh"; cat "$LG_LOG"
fi
rm -f "$LG_LOG"

# Tier 2.797: a game's frame compiled whole -- a turn that waits, its parts compiled once and run around the
# frame's call -- draws what the net draws (test/linden_turn.sh).
LT_LOG=$(mktemp)
if bash test/linden_turn.sh "$LIN_BIN" >"$LT_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/linden_turn.sh ($(tail -1 "$LT_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_turn.sh"; cat "$LT_LOG"
fi
rm -f "$LT_LOG"

# Tier 2.7971: a game recorded (LINDEN_RECORD) and replayed (LINDEN_REPLAY) draws the same frames, bit for bit, and rewinds
# (test/linden_tape.sh).
LTP_LOG=$(mktemp)
if bash test/linden_tape.sh "$LIN_BIN" >"$LTP_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 12)); echo "PASS test/linden_tape.sh ($(tail -1 "$LTP_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_tape.sh"; cat "$LTP_LOG"
fi
rm -f "$LTP_LOG"

# Tier 2.798: Linden's sprites (pixel art, PNG files) and sound, and the tutorial game that uses them: the same
# picture and sound compiled on one thread or four and on the net (test/linden_assets.sh).
LA_LOG=$(mktemp)
if bash test/linden_assets.sh "$LIN_BIN" >"$LA_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 9)); echo "PASS test/linden_assets.sh ($(tail -1 "$LA_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_assets.sh"; cat "$LA_LOG"
fi
rm -f "$LA_LOG"

# Tier 2.79855: compiled forks through the work-stealing pool, at every thread count (test/fork_pool.sh).
FP_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/fork_pool.sh >"$FP_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 20)); echo "PASS test/fork_pool.sh ($(tail -1 "$FP_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fork_pool.sh"; cat "$FP_LOG"
fi
rm -f "$FP_LOG"
# Tier 2.7985: what the function compiler reports, and the same unit not built twice (test/fn_explain.sh).
FE_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/fn_explain.sh >"$FE_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 8)); echo "PASS test/fn_explain.sh ($(tail -1 "$FE_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fn_explain.sh"; cat "$FE_LOG"
fi
rm -f "$FE_LOG"
# Tier 2.7984: which constants are baked once as data and which stay expressions (test/precompile_keep.sh).
PK_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/precompile_keep.sh >"$PK_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 7)); echo "PASS test/precompile_keep.sh ($(tail -1 "$PK_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/precompile_keep.sh"; cat "$PK_LOG"
fi
rm -f "$PK_LOG"

# Tier 2.7985: a finished value copied in one step -- counting down costs the same at any counter size (test/net_copy.sh).
NC_OUT=$(LIN_BIN="$LIN_BIN" bash test/net_copy.sh 2>&1)
if [ $? -eq 0 ]; then pass=$((pass+1)); total_checks=$((total_checks + 3)); echo "PASS test/net_copy.sh ($NC_OUT)"
else fail=$((fail+1)); echo "FAIL test/net_copy.sh"; echo "$NC_OUT"; fi
# Tier 2.7986: a value copied whole gives each copy's inner fans labels of their own -- a closure applied to its own
# copy reads its own variable (test/net_copy_labels.sh: 2 programs, net and compiled).
NCL_OUT=$(LIN_BIN="$LIN_BIN" bash test/net_copy_labels.sh 2>&1)
if [ $? -eq 0 ]; then pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/net_copy_labels.sh ($NCL_OUT)"
else fail=$((fail+1)); echo "FAIL test/net_copy_labels.sh"; echo "$NCL_OUT"; fi
# each call of a recursion reads its own copy of the closure it was passed (test/net_instance_labels.sh: 7 programs,
# net and compiled; issue #44).
NIL_OUT=$(LIN_BIN="$LIN_BIN" bash test/net_instance_labels.sh 2>&1)
if [ $? -eq 0 ]; then pass=$((pass+1)); total_checks=$((total_checks + 14)); echo "PASS test/net_instance_labels.sh ($NIL_OUT)"
else fail=$((fail+1)); echo "FAIL test/net_instance_labels.sh"; echo "$NIL_OUT"; fi
# Tier 2.799: an accumulator-built list read back in linear time on the net (test/net_accum.sh).
NA_OUT=$(LIN_BIN="$LIN_BIN" bash test/net_accum.sh 2>&1)
if [ $? -eq 0 ]; then pass=$((pass+1)); total_checks=$((total_checks + 6)); echo "PASS test/net_accum.sh ($NA_OUT)"
else fail=$((fail+1)); echo "FAIL test/net_accum.sh"; echo "$NA_OUT"; fi

# Tier 2.7995: a fold reads only the copy it is given, so a branch nobody needs is never run (test/net_speculate.sh).
NS_OUT=$(LIN_BIN="$LIN_BIN" bash test/net_speculate.sh 2>&1)
if [ $? -eq 0 ]; then pass=$((pass+1)); total_checks=$((total_checks + 8)); echo "PASS test/net_speculate.sh ($NS_OUT)"
else fail=$((fail+1)); echo "FAIL test/net_speculate.sh"; echo "$NS_OUT"; fi

# Tier 2.795: effects that loop, their state read into compiled units each turn (test/io_loop.sh): compiled, kept, unkept and on the net.
# ----------------------------------------------------------------------------
IL_LOG=$(mktemp)
if bash test/io_loop.sh "$LIN_BIN" >"$IL_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 16)); echo "PASS test/io_loop.sh ($(tail -1 "$IL_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/io_loop.sh"; cat "$IL_LOG"
fi
rm -f "$IL_LOG"
# Tier 2.7951: effects a recursion makes (test/io_recursion.sh): world calls read their own copy's operands, and a
# print's function continuation runs, compiled and on the net.
IR_LOG=$(mktemp)
if bash test/io_recursion.sh "$LIN_BIN" >"$IR_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 8)); echo "PASS test/io_recursion.sh ($(tail -1 "$IR_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/io_recursion.sh"; cat "$IR_LOG"
fi
rm -f "$IR_LOG"
# Tier 2.7952: lists as vectors in the function compiler (test/fn_flat.sh): the pass on, off and the net agree.
FF_LOG=$(mktemp)
if bash test/fn_flat.sh "$LIN_BIN" >"$FF_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 20)); echo "PASS test/fn_flat.sh ($(tail -1 "$FF_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fn_flat.sh"; cat "$FF_LOG"
fi
rm -f "$FF_LOG"

# Tier 2.796: a loop's state kept resident between turns, written out to the net only on a hand-off
# (test/loop_keep.sh).
# ----------------------------------------------------------------------------
LK_LOG=$(mktemp)
if bash test/loop_keep.sh "$LIN_BIN" >"$LK_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 9)); echo "PASS test/loop_keep.sh ($(tail -1 "$LK_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/loop_keep.sh"; cat "$LK_LOG"
fi
rm -f "$LK_LOG"

# Tier 2.797: a game whose world holds a vector, kept between frames, with rewind (test/linden_moss.sh).
# ----------------------------------------------------------------------------
LM_LOG=$(mktemp)
if bash test/linden_moss.sh "$LIN_BIN" >"$LM_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 6)); echo "PASS test/linden_moss.sh ($(tail -1 "$LM_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/linden_moss.sh"; cat "$LM_LOG"
fi
rm -f "$LM_LOG"

# ----------------------------------------------------------------------------
# Tier 2.8: the net's demand walk stays proportional to the work (test/net_walk.sh).
# ----------------------------------------------------------------------------
NW_LOG=$(mktemp)
if bash test/net_walk.sh "$LIN_BIN" >"$NW_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/net_walk.sh ($(tail -1 "$NW_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/net_walk.sh"; cat "$NW_LOG"
fi
rm -f "$NW_LOG"

# ----------------------------------------------------------------------------
# Tier 2.805: a lazy left fold on the net costs work in proportion to its list, #43 (test/net_fold_linear.sh).
# ----------------------------------------------------------------------------
NF_LOG=$(mktemp)
if bash test/net_fold_linear.sh "$LIN_BIN" >"$NF_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/net_fold_linear.sh ($(tail -1 "$NF_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/net_fold_linear.sh"; cat "$NF_LOG"
fi
rm -f "$NF_LOG"

# ----------------------------------------------------------------------------
# Tier 2.806: recursion over numbers built by recursion, with the drivers and on the pure net (test/num_recursion.sh).
# ----------------------------------------------------------------------------
NR_LOG=$(mktemp)
if bash test/num_recursion.sh "$LIN_BIN" "$STD_DIR" >"$NR_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 18)); echo "PASS test/num_recursion.sh ($(tail -1 "$NR_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/num_recursion.sh"; cat "$NR_LOG"
fi
rm -f "$NR_LOG"

# ----------------------------------------------------------------------------
# Tier 2.807: the function compiler reads a value once, however many ways it tries (test/fn_markers_once.sh).
# ----------------------------------------------------------------------------
FM_LOG=$(mktemp)
if bash test/fn_markers_once.sh "$LIN_BIN" >"$FM_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 6)); echo "PASS test/fn_markers_once.sh ($(tail -1 "$FM_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/fn_markers_once.sh"; cat "$FM_LOG"
fi
rm -f "$FM_LOG"

# ----------------------------------------------------------------------------
# Tier 2.808: a function prints, and the print ends -- as written where its normal form is infinite (test/print_functions.sh).
# ----------------------------------------------------------------------------
PF_LOG=$(mktemp)
if bash test/print_functions.sh "$LIN_BIN" >"$PF_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 46)); echo "PASS test/print_functions.sh ($(tail -1 "$PF_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/print_functions.sh"; cat "$PF_LOG"
fi
rm -f "$PF_LOG"

# ----------------------------------------------------------------------------
# Tier 2.809: a foreign call's value (fsin, fcos, fpow ...) in a loop body is each copy's own, on the net as
# compiled (test/ffi_copies.sh).
# ----------------------------------------------------------------------------
FC_LOG=$(mktemp)
if bash test/ffi_copies.sh "$LIN_BIN" >"$FC_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 6)); echo "PASS test/ffi_copies.sh ($(tail -1 "$FC_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/ffi_copies.sh"; cat "$FC_LOG"
fi
rm -f "$FC_LOG"

# ----------------------------------------------------------------------------
# Tier 2.8095: a loop of independent steps whose element holds such loops compiles and answers as the net does
# (test/pl_nested.sh; bench/binarytrees.lin crashed the compiler).
# ----------------------------------------------------------------------------
PN_LOG=$(mktemp)
if bash test/pl_nested.sh "$LIN_BIN" >"$PN_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 3)); echo "PASS test/pl_nested.sh ($(tail -1 "$PN_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/pl_nested.sh"; cat "$PN_LOG"
fi
rm -f "$PN_LOG"

# ----------------------------------------------------------------------------
# Tier 2.81: declined recursive calls are copied structurally, not by the Y knot (test/y_refs.sh).
# ----------------------------------------------------------------------------
YR_LOG=$(mktemp)
if bash test/y_refs.sh "$LIN_BIN" >"$YR_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/y_refs.sh ($(tail -1 "$YR_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/y_refs.sh"; cat "$YR_LOG"
fi
rm -f "$YR_LOG"
# ----------------------------------------------------------------------------
# Tier 2.82: a number a recursion needs on every path is forced on entry, nothing else (test/net_strict.sh).
# ----------------------------------------------------------------------------
NS_LOG=$(mktemp)
if LIN_BIN="$LIN_BIN" bash test/net_strict.sh >"$NS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 11)); echo "PASS test/net_strict.sh ($(tail -1 "$NS_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/net_strict.sh"; cat "$NS_LOG"
fi
rm -f "$NS_LOG"

# ----------------------------------------------------------------------------
# Tier 2.85: a datatype's constructor type describes EVERY field.
#   The count comes from the program (test/datatype_arity.sh), so this pins the property and not a
#   number: the compiler used to scope a constructor's parameters and fields to a fixed 16, which
#   silently dropped the rest and handed the constructor a different type.
# ----------------------------------------------------------------------------
DA_LOG=$(mktemp)
if bash test/datatype_arity.sh "$LIN_BIN" >"$DA_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/datatype_arity.sh ($(tail -1 "$DA_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/datatype_arity.sh"; cat "$DA_LOG"
fi
rm -f "$DA_LOG"

# ----------------------------------------------------------------------------
# Tier 2.9: the FFI ladder's arity against the arity the language can write (test/ffi_arity.sh).
#   The ladder is ONE call per arity, so the std's ccallN family must fit inside it and a larger
#   call must be REFUSED -- not forwarded with the wrong count, which is what it used to do.
# ----------------------------------------------------------------------------
FA_LOG=$(mktemp)
if bash test/ffi_arity.sh "$LIN_BIN" >"$FA_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 1)); echo "PASS test/ffi_arity.sh ($(tail -1 "$FA_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/ffi_arity.sh"; cat "$FA_LOG"
fi
rm -f "$FA_LOG"

# ----------------------------------------------------------------------------
# Tier 2.95: the driver ABI fails CLOSED (test/driver_abi.sh).
#   A plugin IS what it declares: a driver whose declared struct cannot reach the hooks it registers
#   must be refused OUT LOUD -- never registered as a strategy that then reduces nothing.  (gpu.c set
#   no `.size`, so every hook of it read back absent while `(get_driver)` still answered `gpu`.)
#   The check count is read from the test's own summary, so it cannot drift from the assertions.
# ----------------------------------------------------------------------------
DAB_LOG=$(mktemp)
if bash test/driver_abi.sh "$LIN_BIN" "$STD_DIR" >"$DAB_LOG" 2>&1; then
  n=$(sed -n 's/.*(\([0-9]*\) checks.*/\1/p' "$DAB_LOG" | tail -1)
  pass=$((pass+1)); total_checks=$((total_checks + ${n:-0})); echo "PASS test/driver_abi.sh ($(tail -1 "$DAB_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/driver_abi.sh"; cat "$DAB_LOG"
fi
rm -f "$DAB_LOG"

printf "[Tier 3: Constraint Satisfaction & Term Rewriting]\n"
for f in test/sat.lin test/sat_verify.lin test/tseitin.lin test/tsp.lin test/egraph.lin; do
  run_test "$f"
done

printf "[Tier 4: Non-Trivial Workloads & Confluence Invariants]\n"
for f in test/graph.lin test/map.lin test/set.lin test/queue.lin test/stream.lin test/stress_wavefront.lin test/nqueens.lin test/sudoku.lin test/trees.lin test/lists.lin test/algorithms.lin test/recursion.lin test/recursion_share.lin test/selfrecursion.lin test/maybe_either.lin; do
  run_test "$f"
done

# ----------------------------------------------------------------------------
# Tier 5: Container (.line) build & execution invariants
#   Each "src.lin:EXPECTED" program is compiled to a .line container, verified
#   executable + shebang'd, run through the engine and (if /usr/bin/env exists)
#   executed directly, and both outputs must equal EXPECTED.
# ----------------------------------------------------------------------------
t0=$(date +%s%3N 2>/dev/null || date +%s)
TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT

# The loop below asserts one hard-coded string for two programs, which left the whole AOT
# pipeline (e-graph saturation, precompile/splice, net_gc, the serializer) nearly unchecked.
# test/aot_equiv.py asks the general form of the same question -- does the artifact print what
# the interpreter prints -- over a curated case set; its docstring records the miscompile that
# motivated it.  It belongs to this tier because it is a container invariant, not a language one.
AE_LOG="$TMP_DIR/aot_equiv.log"
if ! command -v python3 >/dev/null 2>&1; then
  fail=$((fail+1)); echo "FAIL test/aot_equiv.py (python3 not found)"
elif python3 test/aot_equiv.py "$LIN_BIN" "$STD_DIR" >"$AE_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 28)); echo "PASS test/aot_equiv.py ($(tail -1 "$AE_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/aot_equiv.py"; cat "$AE_LOG"
fi

line_total=0; line_fail=0
for spec in "test/line_binary.lin:LINE_BINARY_OK: 43" "test/line_ffi.lin:FFI_LINE_OK: 36"; do
  src="${spec%%:*}"; want="${spec#*:}"; name="$(basename "$src" .lin)"
  line=$((line_total + 1))
  "$LIN_BIN" build "$src" -o "$TMP_DIR/$name.line"
  lok=1
  # An artifact is a deliverable: its size is a first-class invariant.  Gauge representation
  # once inflated these files 27x (a level bit-word spilling to a per-net table) and no value
  # test noticed, so the container tier asserts a bound as well.
  sz=$(wc -c < "$TMP_DIR/$name.line")
  [ "$sz" -le 300000 ] || { echo "FAIL: $name.line is $sz bytes (bound 300000)"; lok=0; }
  [ -x "$TMP_DIR/$name.line" ] || { echo "FAIL: $name.line not executable"; lok=0; }
  head -n 1 "$TMP_DIR/$name.line" | grep -q '^#!' || { echo "FAIL: $name.line missing shebang"; lok=0; }
  out1=$("$LIN_BIN" "$TMP_DIR/$name.line")
  [ "$out1" = "$want" ] || { echo "FAIL: $name engine output '$out1' (want '$want')"; lok=0; }
  # The container's shebang is `#!<realpath argv[0]>`, i.e. absolute, so executing it directly does
  # not depend on PATH; `env` is only a proxy for "this sandbox can exec a script at all", and the
  # check is skipped where it cannot.  Testing `-x /usr/bin/env` rather than `command -v env` made
  # the check silently vanish under Nix, where there is no /usr/bin -- so the one environment that
  # needed it most was the one that skipped it.
  if command -v env >/dev/null 2>&1; then
    PATH="$(dirname "$LIN_BIN"):$PATH" "$TMP_DIR/$name.line" > "$TMP_DIR/out2"
    out2=$(cat "$TMP_DIR/out2")
    [ "$out2" = "$want" ] || { echo "FAIL: $name direct output '$out2' (want '$want')"; lok=0; }
  fi
  if [ "$lok" = 1 ]; then pass=$((pass+1)); echo "PASS $src (build+run, 4 checks)"; else fail=$((fail+1)); line_fail=$((line_fail+1)); fi
done
line_total=$((line_total + 2 * 4))
total_checks=$((total_checks + line_total))

t1=$(date +%s%3N 2>/dev/null || date +%s)

# ----------------------------------------------------------------------------
# Tier 5.4: 64-bit integers -- the net's own arithmetic and the fold drivers are one function
# ----------------------------------------------------------------------------
I64_LOG=$(mktemp)
if bash test/int64.sh "$LIN_BIN" "$STD_DIR" >"$I64_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 58)); echo "PASS test/int64.sh ($(tail -1 "$I64_LOG"))"
  rm -f "$I64_LOG"
else
  fail=$((fail+1)); echo "FAIL test/int64.sh"; cat "$I64_LOG"; rm -f "$I64_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.45: the function compiler -- a recursive function compiled from its net equals the net
# ----------------------------------------------------------------------------
FN_LOG=$(mktemp)
if bash test/fn_compile.sh "$LIN_BIN" "$STD_DIR" >"$FN_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 49)); echo "PASS test/fn_compile.sh ($(tail -1 "$FN_LOG"))"
  rm -f "$FN_LOG"
else
  fail=$((fail+1)); echo "FAIL test/fn_compile.sh"; cat "$FN_LOG"; rm -f "$FN_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.455: the program cache -- a cached run runs the compiled units again and prints the same
#   (test/program_cache.sh).
# ----------------------------------------------------------------------------
PC_LOG=$(mktemp)
if bash test/program_cache.sh "$LIN_BIN" "$STD_DIR" > "$PC_LOG" 2>&1; then
  pass=$((pass+1)); pcn=$(grep -o '[0-9]* checks' "$PC_LOG" | grep -o '[0-9]*' | head -1); total_checks=$((total_checks + ${pcn:-0}))
  echo "PASS test/program_cache.sh ($(tail -1 "$PC_LOG"))"
else
  fail=$((fail+1)); echo "FAIL test/program_cache.sh"; cat "$PC_LOG"
fi
rm -f "$PC_LOG"

# ----------------------------------------------------------------------------
# Tier 5.46: floats are net structure -- the pure soft float equals the hardware's IEEE-754
# ----------------------------------------------------------------------------
SF_LOG=$(mktemp)
if bash test/softfloat.sh "$LIN_BIN" "$STD_DIR" >"$SF_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 56)); echo "PASS test/softfloat.sh ($(tail -1 "$SF_LOG"))"
  rm -f "$SF_LOG"
else
  fail=$((fail+1)); echo "FAIL test/softfloat.sh"; cat "$SF_LOG"; rm -f "$SF_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.3: the core language with NO standard library
# ----------------------------------------------------------------------------
NS_LOG=$(mktemp)
if bash test/no_std.sh "$LIN_BIN" "$STD_DIR" >"$NS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 10)); echo "PASS test/no_std.sh ($(tail -1 "$NS_LOG"))"
  rm -f "$NS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/no_std.sh"; cat "$NS_LOG"; rm -f "$NS_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.5: Erasure
#   There is no collector: rules free what they consume and erasers consume what a
#   program discards.  This pins that discarded structure is reclaimed and that no
#   value something still needs is erased; see test/erasure.sh.
# ----------------------------------------------------------------------------
ER_LOG=$(mktemp)
if bash test/erasure.sh "$LIN_BIN" "$STD_DIR" >"$ER_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 8)); echo "PASS test/erasure.sh ($(tail -1 "$ER_LOG"))"
  rm -f "$ER_LOG"
else
  fail=$((fail+1)); echo "FAIL test/erasure.sh"; cat "$ER_LOG"; rm -f "$ER_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.6: C-emitting native driver
#   A driver that compiles cones to C is only allowed to decide WHEN a value is
#   computed, never what it is, so the test is a differential plus an attestation
#   that the compile actually happened -- without the second half a driver that
#   silently never fires passes the first.  See test/native_cone.sh.
# ----------------------------------------------------------------------------
NC_LOG=$(mktemp)
if bash test/native_cone.sh "$LIN_BIN" "$STD_DIR" >"$NC_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 5)); echo "PASS test/native_cone.sh ($(tail -1 "$NC_LOG"))"
  rm -f "$NC_LOG"
else
  fail=$((fail+1)); echo "FAIL test/native_cone.sh"; cat "$NC_LOG"; rm -f "$NC_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.7: value storage in a driver
#   The float box table used to be core state with a hardcoded container section.
#   It is a driver's now, carried as an opaque named section, which is what makes
#   an artifact self-describing and keeps the core ignorant of every value domain.
#   See test/floats_carry.sh.
# ----------------------------------------------------------------------------
FC_LOG=$(mktemp)
if bash test/floats_carry.sh "$LIN_BIN" "$STD_DIR" >"$FC_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/floats_carry.sh ($(tail -1 "$FC_LOG"))"
  rm -f "$FC_LOG"
else
  fail=$((fail+1)); echo "FAIL test/floats_carry.sh"; cat "$FC_LOG"; rm -f "$FC_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.74: a Linden image drawn scaled, and recorded sound
#   See test/linden_media.sh.
# ----------------------------------------------------------------------------
LM_LOG=$(mktemp)
if bash test/linden_media.sh "$LIN_BIN" "$STD_DIR" >"$LM_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 2)); echo "PASS test/linden_media.sh ($(tail -1 "$LM_LOG"))"
  rm -f "$LM_LOG"
else
  fail=$((fail+1)); echo "FAIL test/linden_media.sh"; cat "$LM_LOG"; rm -f "$LM_LOG"
fi

FS_LOG=$(mktemp)
if bash test/fn_share.sh "$LIN_BIN" "$STD_DIR" >"$FS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 9)); echo "PASS test/fn_share.sh ($(tail -1 "$FS_LOG"))"
  rm -f "$FS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/fn_share.sh"; cat "$FS_LOG"; rm -f "$FS_LOG"
fi

LS_LOG=$(mktemp)
if bash test/linden_sprite.sh "$LIN_BIN" "$STD_DIR" >"$LS_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 2)); echo "PASS test/linden_sprite.sh ($(tail -1 "$LS_LOG"))"
  rm -f "$LS_LOG"
else
  fail=$((fail+1)); echo "FAIL test/linden_sprite.sh"; cat "$LS_LOG"; rm -f "$LS_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.75: a big program (long constants, deep nesting, an 8 MB stack)
#   See test/big_program.sh.
# ----------------------------------------------------------------------------
BP_LOG=$(mktemp)
if bash test/big_program.sh "$LIN_BIN" "$STD_DIR" >"$BP_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 4)); echo "PASS test/big_program.sh ($(tail -1 "$BP_LOG"))"
  rm -f "$BP_LOG"
else
  fail=$((fail+1)); echo "FAIL test/big_program.sh"; cat "$BP_LOG"; rm -f "$BP_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.8: run-time work a build must NOT do
#   Every other suite here is CLOSED, so `lin build` evaluates it and ships an artifact
#   that reduces in ~1 step -- which is why a measurement of what a driver spends on
#   RECOGNISING structure at run time, taken over the corpus, measures almost nothing.
#   test/bench_runtime.lin reads N from the environment: the observation stops needed
#   order, the residual ships, and the artifact does the loop in its own process.
#   test/bench_runtime.sh pins that (answer from data size, per-run environment, and
#   under forced slot recycling, which is the hazard any node-keyed derivation has).
#   See that file's header for what it holds and why.
# ----------------------------------------------------------------------------
BR_LOG=$(mktemp)
if bash test/bench_runtime.sh "$LIN_BIN" "$STD_DIR" >"$BR_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 17)); echo "PASS test/bench_runtime.sh (17 checks: build/run differential + slot recycling)"
  rm -f "$BR_LOG"
else
  fail=$((fail+1)); echo "FAIL test/bench_runtime.sh"; cat "$BR_LOG"; rm -f "$BR_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.5: the THREADED wave path (test/wave_parallel.sh).
#   Needed order fires one pair a wave, so the OpenMP dispatcher never runs in this
#   corpus by itself -- not even in test/stress_wavefront.lin, the "64-way wavefront"
#   test, whose wavefront is the PROGRAM's, not the reducer's (measured width 1).  A
#   wave is as wide as the demand frontier, and the one way a caller may widen it is to
#   declare demand roots (`lin_demand`), so the suite compiles a probe driver that
#   observes several independent redexes at once.  It requires the width to stay 1 and
#   no thread to be dispatched WITHOUT such a caller, then that the wave really does
#   widen and the threaded path really runs at -t 2/4/8 -- exactly where `np >= 4*nth`
#   says it may, -t 8 included, on a program whose frontier reaches 32 pairs -- and that
#   every run is byte-identical to -t 1.  See that file's header for what it holds.
# ----------------------------------------------------------------------------
WP_LOG=$(mktemp)
if bash test/wave_parallel.sh "$LIN_BIN" "$STD_DIR" >"$WP_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 13)); echo "PASS test/wave_parallel.sh (13 checks: width, dispatch gate, -t 1 identity)"
  rm -f "$WP_LOG"
else
  fail=$((fail+1)); echo "FAIL test/wave_parallel.sh"; cat "$WP_LOG"; rm -f "$WP_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 5.6: the carried DEMAND CLAIM (test/demand_carry.sh).
#   `act` is not serialized and neither were the demand roots, so an artifact
#   re-derived ROOT alone and could never fire more than one pair a wave.  A net
#   file now carries the roots (v7) -- the reducer's own scheduling state, written
#   where the reducer holds it.  This tier proves the path end to end: a build-time
#   pass publishes roots, the artifact carries them, and the artifact runs wider
#   with the PRODUCER DELETED, on the same work and the same answer.  See that
#   file's header for what it does NOT claim (width, not speed).
# ----------------------------------------------------------------------------
DC_LOG=$(mktemp)
if bash test/demand_carry.sh "$LIN_BIN" "$STD_DIR" >"$DC_LOG" 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 7)); echo "PASS test/demand_carry.sh (7 checks: claim carried to the artifact, width, thread-identity)"
  rm -f "$DC_LOG"
else
  fail=$((fail+1)); echo "FAIL test/demand_carry.sh"; cat "$DC_LOG"; rm -f "$DC_LOG"
fi

# ----------------------------------------------------------------------------
# Tier 6: Budget, Command Line Interface & Flag Invariants
# ----------------------------------------------------------------------------
if bash test/test_cli_flags.sh "$LIN_BIN" >/dev/null 2>&1; then
  pass=$((pass+1)); total_checks=$((total_checks + 8)); echo "PASS test/test_cli_flags.sh (8 checks)"
else
  fail=$((fail+1)); echo "FAIL test/test_cli_flags.sh"; bash test/test_cli_flags.sh "$LIN_BIN"
fi

# The core's size is REPORTED, not gated: the hard line cap was retired by the project owner.  Keeping
# the core small is still a goal -- this line makes its growth visible in every run.
LOC=$(cat src/*.c src/*.h | wc -l)
echo "INFO src/ size: $LOC lines"

t_end=$(date +%s%3N 2>/dev/null || date +%s)
total_dur=$((t_end - t_start))
echo "========================================================================"
if [ "$fail" -eq 0 ]; then
  echo "SUCCESS: All $pass test suites passed ($total_checks assertions in $total_dur ms)"
else
  echo "FAILURE: $fail failed, $pass passed ($total_checks total assertions)"
fi
echo "========================================================================"
exit $fail