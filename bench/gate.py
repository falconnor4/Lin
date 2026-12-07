#!/usr/bin/env python3
"""The benchmark gate: does a change make Lin slower, or make the compiler decline more?

    bench/gate.py BASELINE.tsv RESULTS.tsv [--coverage COV_BASE.tsv COV_NOW.tsv] [--tolerance 2.0]

Two checks, built to be stable on a shared CI machine:

* TIME, on one core.  Neither measure alone is steady across machines: absolute times move
  with the runner, and the ratio (Lin -t 1) / (C -O3) moves when one C program happens to
  suit the runner's CPU (pidigits' C ran 2.5x faster on CI's than here, Lin's time the same).
  So a benchmark fails only when BOTH grew by more than the tolerance (default 2x) -- a real
  regression moves both -- and Lin's one-core time is over 50 ms (below that, process
  start-up is most of what is measured).
  A MISMATCH row -- Lin's output differs from C's -- always fails.
* COVERAGE, which is exact: per program, the calls the function compiler declined
  (bench/coverage.sh).  More declines than the baseline fails; fewer is reported, so the
  baseline can be lowered in the same change.

Rows are bench/run.sh's BENCH_TSV and bench/coverage.sh's COVERAGE_TSV.  A benchmark with
no baseline row is reported, not gated.  Exit status 1 on any failure.
"""
import sys


def read_tsv(path):
    rows = {}
    with open(path) as f:
        for line in f:
            cols = line.rstrip("\n").split("\t")
            if cols and cols[0]:
                rows[cols[0]] = cols[1:]
    return rows


def main(argv):
    args = list(argv[1:])
    tol = 2.0
    cov = None
    if "--tolerance" in args:
        i = args.index("--tolerance"); tol = float(args[i + 1]); del args[i:i + 2]
    if "--coverage" in args:
        i = args.index("--coverage"); cov = (args[i + 1], args[i + 2]); del args[i:i + 3]
    if len(args) != 2:
        print(__doc__); return 2
    base, now = read_tsv(args[0]), read_tsv(args[1])
    bad = []
    print(f"| benchmark | C ms | Lin -t 1 ms | Lin/C now | Lin/C baseline | |")
    print(f"|---|---|---|---|---|---|")
    for name, cols in sorted(now.items()):
        if cols[0] == "MISMATCH":
            print(f"| {name} | | | | | MISMATCH |"); bad.append(f"{name}: output differs from C"); continue
        c, l1 = int(cols[0]), int(cols[3])
        r = l1 / max(c, 1)
        b = base.get(name)
        if not b or b[0] == "MISMATCH":
            print(f"| {name} | {c} | {l1} | {r:.2f} | (none) | |"); continue
        rb = int(b[3]) / max(int(b[0]), 1)
        verdict = ""
        lb = int(b[3])
        if l1 > 50 and r > rb * tol and l1 > lb * tol:
            verdict = f"SLOWER ({r / rb:.1f}x)"; bad.append(f"{name}: Lin/C {rb:.2f} -> {r:.2f}, Lin -t 1 {lb} -> {l1} ms")
        elif r < rb / tol:
            verdict = "faster: lower the baseline"
        print(f"| {name} | {c} | {l1} | {r:.2f} | {rb:.2f} | {verdict} |")
    if cov:
        cb, cn = read_tsv(cov[0]), read_tsv(cov[1])
        print()
        print("| program | compiled | declined | declined baseline | |")
        print("|---|---|---|---|---|")
        for name, cols in sorted(cn.items()):
            d = int(cols[1]); b = cb.get(name)
            if b is None:
                print(f"| {name} | {cols[0]} | {d} | (none) | |"); continue
            db = int(b[1]); verdict = ""
            if d > db:
                verdict = "MORE DECLINES"; bad.append(f"{name}: declined {db} -> {d}")
            elif d < db:
                verdict = "fewer: lower the baseline"
            print(f"| {name} | {cols[0]} | {d} | {db} | {verdict} |")
    print()
    if bad:
        print("gate: FAIL"); [print("  " + b) for b in bad]; return 1
    print("gate: OK"); return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
