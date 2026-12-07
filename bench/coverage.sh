#!/usr/bin/env bash
# ================================================================================
# How much of a program the function compiler takes, and why it declines the rest.
# --------------------------------------------------------------------------------
# Lin's speed comes from the `fn` driver (std/drivers/fn.c), which compiles
# recursive functions to native code; whatever it declines is reduced on the net,
# which is the language's definition and far slower.  So the question that says
# how fast an ordinary program will be is: how often does the compiler decline,
# and for what reason?  This runs each program with LIN_FN_DEBUG=1 and an empty
# native cache (so every decision is made, not recalled), and prints
#   - per program: units compiled, calls declined, and the time taken;
#   - over all of them: the decline reasons, most frequent first.
# The reasons are the work list for widening the compiler.
#
# usage: bench/coverage.sh [LIN_BIN] [file.lin...]   (default: bench/*.lin)
# COVERAGE_TSV=file also writes "program<TAB>compiled<TAB>declined" there, for bench/gate.py.
# ================================================================================
set -u
DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$DIR/.." && pwd)"
LIN="${1:-${LIN_BIN:-$ROOT/lin}}"; [ $# -gt 0 ] && shift
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
files=("$@"); [ ${#files[@]} -eq 0 ] && files=("$DIR"/*.lin)
: > "$TMP/reasons"
printf '| %-36s | %8s | %8s | %8s |\n' program compiled declined time
printf '|%s|%s|%s|%s|\n' -------------------------------------- ---------- ---------- ----------
tc=0; td=0
for f in "${files[@]}"; do
  mkdir -p "$TMP/cache"; rm -rf "$TMP/cache"/*
  s=$(date +%s%N)
  ( cd "$ROOT" && LIN_NATIVE_CACHE="$TMP/cache" LIN_FN_DEBUG=1 timeout 300 "$LIN" "$f" ) > /dev/null 2> "$TMP/log"
  ms=$(( ($(date +%s%N) - s) / 1000000 ))
  c=$(grep -c '^fn: compile ' "$TMP/log"); d=$(grep -c '^fn: declined: ' "$TMP/log")
  grep '^fn: declined: ' "$TMP/log" | sed 's/^fn: declined: //; s/[0-9][0-9]*/N/g' >> "$TMP/reasons"
  tc=$((tc + c)); td=$((td + d))
  printf '| %-36s | %8d | %8d | %5d ms |\n' "${f#$ROOT/}" "$c" "$d" "$ms"
  [ -n "${COVERAGE_TSV:-}" ] && printf '%s\t%d\t%d\n' "${f#$ROOT/}" "$c" "$d" >> "$COVERAGE_TSV"
done
echo
echo "compiled $tc, declined $td"
echo
echo "Decline reasons (numbers replaced by N), most frequent first:"
sort "$TMP/reasons" | uniq -c | sort -rn | head -40
