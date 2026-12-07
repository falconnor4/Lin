#!/usr/bin/env bash
# ================================================================================
# Lin against C, honestly.
# --------------------------------------------------------------------------------
# Every benchmark is one program written the natural way in each language, with no
# algorithmic help in the Lin.  Two C programs stand against it:
#   C      bench/name.c, sequential, the program a C programmer writes first;
#   C par  bench/par/name.c where there is one: the same algorithm with OpenMP
#          (`parallel for`, or tasks with a cutoff) -- the parallelism Lin finds
#          for itself, written by hand.
# Both are built with `cc -O3 -march=native -ffp-contract=off` (+ -fopenmp).
#
# Times are wall clock, best of three, and include Lin's whole process: startup,
# prelude, and the function compiler's cached build.  The first Lin run of each
# benchmark fills that cache and is reported on its own as `Lin cold` (a fresh,
# empty cache: the native compile included), so neither number hides the other.
#
# The two ratios are the ones to quote (above 1: Lin is faster):
#   1 core     C / (Lin -t 1): the same work on one core each;
#   all cores  the faster of C and C par / Lin: each side at its best.
# Outputs must be identical or the row says MISMATCH.
#
# usage: bench/run.sh [LIN_BIN] [name...]      (or: nix run .#bench)
# BENCH_TSV=file also writes the rows there, tab-separated, for bench/gate.py
# (name, C ms, C par ms or -, Lin ms, Lin -t 1 ms, Lin cold ms; MISMATCH rows as name and MISMATCH).
# ================================================================================
set -u
DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$DIR/.." && pwd)"
LIN="${1:-${LIN_BIN:-$ROOT/lin}}"; [ $# -gt 0 ] && shift
CC="${CC:-cc}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
OMP=1; echo 'int main(void){return 0;}' > "$TMP/omp.c"
"$CC" -fopenmp -o "$TMP/omp" "$TMP/omp.c" 2>/dev/null || { OMP=0; echo "(no OpenMP: the C par column is empty)"; }
best() {   # best wall-clock ms of three runs of "$@"
  local b=-1
  for _ in 1 2 3; do
    local s=$(date +%s%N); "$@" >/dev/null 2>&1; local e=$(date +%s%N)
    local ms=$(( (e - s) / 1000000 )); if [ $b -lt 0 ] || [ $ms -lt $b ]; then b=$ms; fi
  done
  echo $b
}
tsv() { [ -n "${BENCH_TSV:-}" ] && (IFS=$'\t'; echo "$*") >> "$BENCH_TSV"; return 0; }
ratio() { awk -v c="$1" -v l="$2" 'BEGIN { printf "%.2fx", (l > 0 ? c / l : 0) }'; }
printf '| %-20s | %8s | %8s | %8s | %8s | %8s | %8s | %9s |\n' benchmark "C -O3" "C par" "Lin" "Lin -t 1" "Lin cold" "1 core" "all cores"
printf '|%s|%s|%s|%s|%s|%s|%s|%s|\n' ---------------------- ---------- ---------- ---------- ---------- ---------- ---------- -----------
names=("$@"); [ ${#names[@]} -eq 0 ] && for f in "$DIR"/*.lin; do names+=("$(basename "$f" .lin)"); done
for name in "${names[@]}"; do
  f="$DIR/$name.lin"
  "$CC" -O3 -march=native -ffp-contract=off -o "$TMP/$name" "$DIR/$name.c" -lm 2>/dev/null || { echo "| $name | (C build failed)"; continue; }
  want=$("$TMP/$name")
  par=""
  if [ $OMP = 1 ] && [ -f "$DIR/par/$name.c" ]; then
    "$CC" -O3 -march=native -ffp-contract=off -fopenmp -o "$TMP/$name.par" "$DIR/par/$name.c" -lm 2>/dev/null || { echo "| $name | (C par build failed)"; continue; }
    pw=$("$TMP/$name.par"); [ "$pw" = "$want" ] || { printf '| %-20s | MISMATCH: C %s, C par %s\n' "$name" "$want" "$pw"; tsv "$name" MISMATCH; continue; }
    par=$(best "$TMP/$name.par")
  fi
  mkdir -p "$TMP/cold.$name"
  s=$(date +%s%N); got=$(LIN_NATIVE_CACHE="$TMP/cold.$name" "$LIN" "$f" 2>/dev/null | sed 's/^=> //'); cold=$(( ($(date +%s%N) - s) / 1000000 ))
  LIN_FN_TIER=0 "$LIN" "$f" >/dev/null 2>&1                   # warm the default cache for the timed runs, at -O3 now
  # (not -O1 with -O3 compiling in the background: the timed runs would measure the -O1 unit, or race the compile)
  if [ "$got" != "$want" ]; then printf '| %-20s | MISMATCH: C %s, Lin %s\n' "$name" "$want" "$got"; tsv "$name" MISMATCH; continue; fi
  c=$(best "$TMP/$name"); l=$(best "$LIN" "$f"); l1=$(best "$LIN" -t 1 "$f")
  cb=$c; [ -n "$par" ] && [ "$par" -lt "$cb" ] && cb=$par
  printf '| %-20s | %5d ms | %8s | %5d ms | %5d ms | %5d ms | %8s | %9s |\n' "$name" "$c" "${par:+$par ms}" "$l" "$l1" "$cold" \
    "$(ratio "$c" "$l1")" "$(ratio "$cb" "$l")"
  tsv "$name" "$c" "${par:--}" "$l" "$l1" "$cold"
done
