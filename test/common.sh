#!/usr/bin/env bash
# Shared prologue for every Lin test entry point.
# --------------------------------------------------------------------------------
# Locates the checkout, resolves the engine binary and the std directory, exports them,
# and refuses to run against a non-executable engine.
#
# This was copy-pasted into test/run_tests.sh and test/driver_selftest.sh, and both copies
# carried the same bug: `STD_DIR="${STD_DIR:-$2}"; STD_DIR="${STD_DIR:-$ROOT/std}"` ignores an
# inherited LIN_STD_DIR, so a caller that hands over the *packaged* std -- where the driver
# plugins live -- is silently reset to the checkout's own `std/`, which under Nix contains
# `arith.c` but no `arith.so`.  The symptom was not a missing-plugin warning but
# `error: unbound variable 'num._padd'` and `error: no candidate produced an artifact`: the
# pure-Lin fallback cannot supply what the driver registers.  One implementation is what stops
# the next entry point from re-introducing it.
#
# Resolution order, most explicit first: LIN_BIN / STD_DIR from the environment, then argv[1] /
# argv[2], then LIN_STD_DIR from the environment, then the checkout's own std/.
#
# usage:
#   . "$(dirname "$0")/common.sh"
#   lin_test_env "${1:-}" "${2:-}" || exit 1
#   # now ROOT, LIN_BIN, STD_DIR, LIN_STD and LIN_STD_DIR are set, and cwd is ROOT

lin_test_env() {
  ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
  cd "$ROOT" || return 1
  LIN_BIN="${LIN_BIN:-$1}"
  LIN_BIN="${LIN_BIN:-./lin}"
  STD_DIR="${STD_DIR:-${2:-${LIN_STD_DIR:-$ROOT/std}}}"
  export LIN_STD="${LIN_STD:-$STD_DIR/std.lin}"
  export LIN_STD_DIR="$STD_DIR"
  if [ ! -x "$LIN_BIN" ]; then
    echo "Error: Lin binary '$LIN_BIN' not executable (run 'make lin' first)" >&2
    return 1
  fi
  lin_fresh || return 1
  return 0
}

# A BINARY OLDER THAN ITS SOURCE IS NOT THE CODE UNDER TEST.  `make` with no target runs `nix build`, which leaves
# ./lin and std/drivers/*.so as they were, so an edit to src/ was tested against the old engine -- and a plugin
# built from the newer tree then failed to load against it (`undefined symbol`), which reads as a driver missing,
# not as a stale build.  Only the checkout's own engine and plugins are compared: a packaged binary or std (Nix)
# is whatever it was built from.
lin_fresh() {
  local bin src newer="" so c
  bin="$(readlink -f "$LIN_BIN" 2>/dev/null)"
  if [ "$bin" = "$ROOT/lin" ]; then
    for src in "$ROOT"/src/*.c "$ROOT"/src/*.h; do
      [ "$src" -nt "$bin" ] && { newer="$src"; break; }
    done
    if [ -n "$newer" ]; then
      echo "Error: $LIN_BIN is older than ${newer#$ROOT/} -- it is not the code being tested (run 'make lin plugins'; plain 'make' runs nix build and leaves ./lin as it was)" >&2
      return 1
    fi
  fi
  if [ "$(readlink -f "$STD_DIR" 2>/dev/null)" = "$ROOT/std" ]; then
    for c in "$ROOT"/std/drivers/*.c; do
      so="${c%.c}.so"
      [ -e "$so" ] || continue                       # (not built here: gpu without Vulkan headers is skipped by make)
      for src in "$c" "$ROOT"/src/lin.h "$ROOT"/std/runtime/*.h; do
        [ "$src" -nt "$so" ] && { newer="$src"; break; }
      done
      if [ -n "$newer" ]; then
        echo "Error: ${so#$ROOT/} is older than ${newer#$ROOT/} -- it is not the code being tested (run 'make plugins')" >&2
        return 1
      fi
    done
  fi
  # Linden's plugin is loaded by path from the checkout, so it is the checkout's code whatever std is in use.
  so="$ROOT/examples/linden/linden.so"
  if [ -e "$so" ]; then
    for src in "$ROOT"/examples/linden/linden.c "$ROOT"/examples/linden/linden3d.c "$ROOT"/examples/linden/linden3d.h "$ROOT"/src/lin.h; do
      [ "$src" -nt "$so" ] && { newer="$src"; break; }
    done
    if [ -n "$newer" ]; then
      echo "Error: ${so#$ROOT/} is older than ${newer#$ROOT/} -- it is not the code being tested (run 'make linden')" >&2
      return 1
    fi
  fi
  return 0
}
