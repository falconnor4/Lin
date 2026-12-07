#!/usr/bin/env bash
# test/precompile_keep.sh: which constants are baked once as data (src/main.c, A CONSTANT IS EVALUATED ONCE), and which
# stay expressions because splicing their value would cost more than it saves.
#   * a vector constant is not baked: `vec a` is abstract, its net form only the fallback trie, and the function
#     compiler handed the trie built every number of bench/pidigits.lin as linked cells (13x slower);
#   * a constant that took no steps is not baked: it was a value already;
#   * a constant too large to copy into each reference is not baked: bench/knucleotide.lin's 250,000-letter `seq`
#     (16.5M nodes) spliced into seven references ran out of memory;
#   * a small constant that took steps to build still is (the table test/io_loop.sh steps with).
set -u
LIN_BIN=${LIN_BIN:-${1:-./lin}}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail() { echo "precompile_keep: FAIL ($1)"; exit 1; }

mkdir -p "$TMP/c1"
out=$(LIN_NATIVE_CACHE="$TMP/c1" LIN_PRECOMPILE_DEBUG=1 timeout 300 "$LIN_BIN" bench/pidigits.lin 2>&1)
printf '%s\n' "$out" | grep -q '^=> 441904$' || fail "pidigits: $(printf '%s' "$out" | tail -2)"
# (a vector constant is not tried at all: no precompile line names one)
printf '%s\n' "$out" | grep -qE '^precompile: (array\.)?aempty:|^precompile: (big\.)?big_zero:' \
  && fail "a vector constant was tried as data: $(printf '%s\n' "$out" | grep -E 'aempty|big_zero' | head -2)"

mkdir -p "$TMP/c2"
out=$( (ulimit -v 4000000; LIN_NATIVE_CACHE="$TMP/c2" LIN_PRECOMPILE_DEBUG=1 timeout 300 "$LIN_BIN" bench/knucleotide.lin) 2>&1)
printf '%s\n' "$out" | grep -q '^=> 20102390$' || fail "knucleotide: $(printf '%s' "$out" | tail -2)"
printf '%s\n' "$out" | grep -q '^precompile: seq: kept as an expression (too large' || fail "knucleotide's seq was not kept as an expression"
printf '%s\n' "$out" | grep -q '^precompile: snil: kept as an expression (no steps saved)' || fail "a constant that took no steps was baked"
printf '%s\n' "$out" | grep -q '^precompile: m1: .* -> a value' || fail "a small constant that took steps was not baked"
grep -q '^precompile: m1: kept' <<< "$out" && fail "m1 was kept as an expression"

echo "precompile_keep: OK (vectors and step-free constants stay expressions, a 16.5M-node list is not spliced into each reference, a small built table is baked)"
