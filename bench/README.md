# Benchmarks

Each benchmark is one algorithm written twice: in Lin (`name.lin`) and in the C a
programmer would naturally write for it (`name.c`).

```bash
bench/run.sh ./lin       # or: nix run .#bench
```

## Method

- **Same algorithm, natural code.** No memoisation or restructuring on the Lin
  side.  Where Lin is faster, it is because of what Lin does without being asked.
- **Two C programs.** `name.c` is the sequential C a programmer writes first.
  Where Lin's time comes from using several cores, `par/name.c` is the same
  algorithm parallelised with OpenMP the way one reaches for first (`parallel for`
  with a reduction, or tasks down to a cutoff): see [`par/`](par/README.md).
- **C is built with `cc -O3 -march=native -ffp-contract=off`** (and `-fopenmp`).
  Lin's float arithmetic is strict IEEE, so the C is held to the same; with
  contraction enabled the two programs compute different answers and cannot be
  compared.
- **Times are wall clock for the whole process, best of three.** For Lin that
  includes start-up and reading the library.  On later runs an unchanged program
  runs its compiled code directly (see [the program cache](../docs/drivers.md#the-program-cache)).
- **The first run is reported on its own** (`Lin cold`): an empty native cache, so
  the C compile of the program's units is in it.
- **Outputs must match**, or the row reports a mismatch instead of a time.
- **Two ratios**, above 1 when Lin is faster.  *1 core*: `Lin -t 1` against the
  sequential C.  *All cores*: Lin against the faster of the two C programs.

## In CI

Every push and pull request runs `.github/workflows/ci.yml`. The `test` job
builds the engine, its drivers and Linden, then runs the whole suite. The `bench`
job runs `bench/coverage.sh` and `bench/run.sh`, writes both tables to the job
summary, and gates the change with `bench/gate.py`:

- **Time.** The gate compares Lin's one-core time with `bench/baseline.tsv` in
  two ways: as an absolute time, and as a ratio to C's time on the same runner.
  Neither is steady across machines on its own. A benchmark fails only if both
  grew by more than 2x and Lin takes over 50 ms, because a real regression moves
  both. A row whose output differs from
  C's always fails.
- **Coverage.** This check is exact. A benchmark fails if the function compiler
  declines more calls on it than `bench/coverage.baseline.tsv` records.

When a change makes a benchmark faster or removes declines, the gate says so.
Lower the baseline in the same change with these two commands:

```
BENCH_TSV=bench/baseline.tsv bench/run.sh ./lin       # (truncate the file first)
COVERAGE_TSV=bench/coverage.baseline.tsv bench/coverage.sh ./lin
```

## Results

4-core x86-64, gcc 13, a shared machine (expect about 15% between runs; re-run
before quoting a number).  Nine of the programs follow the
[Computer Language Benchmarks Game](https://benchmarksgame-team.pages.debian.net/benchmarksgame/)
definitions, at reduced sizes, and generate their own input so each is a single file.

| Benchmark | C -O3 | C par | Lin | Lin -t 1 | Lin cold | 1 core | all cores | What it exercises |
|-----------|-------|-------|-----|----------|----------|--------|-----------|-------------------|
| seqs | 68 ms | | 3 ms | 4 ms | 75 ms | 17.00× | 22.67× | `std/seq.lin`: map, filter and fold over a million-element list |
| binarytrees | 167 ms | 122 ms | 18 ms | 30 ms | 180 ms | 5.57× | 6.78× | Benchmarks Game *binary-trees*, depth 16, as written: equal subtrees, which Lin builds once |
| bintree | 32 ms | 16 ms | 5 ms | 5 ms | 119 ms | 6.40× | 3.20× | A depth-20 tree with equal subtrees, built and counted |
| binarytrees_distinct | 198 ms | 143 ms | 89 ms | 102 ms | 277 ms | 1.94× | 1.61× | *binary-trees* with every node built: each leaf holds its own index |
| bintree_distinct | 60 ms | 36 ms | 44 ms | 52 ms | 148 ms | 1.15× | 0.82× | The depth-20 tree with every node built |
| fib | 136 ms | 55 ms | 24 ms | 132 ms | 196 ms | 1.03× | 2.29× | Tree recursion: `fib 40` |
| loop | 77 ms | 31 ms | 21 ms | 77 ms | 94 ms | 1.00× | 1.48× | A tail-recursive sum over 100 million iterations |
| tak | 58 ms | 31 ms | 18 ms | 63 ms | 93 ms | 0.92× | 1.72× | Calls whose arguments are calls |
| omap | 124 ms | | 104 ms | 141 ms | 1096 ms | 0.88× | 1.19× | `std/omap.lin`, a red-black tree: 200,000 inserts and lookups |
| mandel | 100 ms | 28 ms | 26 ms | 90 ms | 121 ms | 1.11× | 1.08× | Floats; three nested loops over a 1000 × 800 grid |
| bst | 30 ms | | 30 ms | 31 ms | 146 ms | 0.97× | 1.00× | A search tree: 200,000 inserts, then a weighted walk |
| fasta | 13 ms | | 14 ms | 16 ms | 522 ms | 0.81× | 0.93× | Benchmarks Game *fasta*, n = 100,000 |
| revcomp | 17 ms | | 18 ms | 22 ms | 136 ms | 0.77× | 0.94× | Benchmarks Game *reverse-complement*: 1,000,000 letters |
| pidigits | 460 ms | | 523 ms | 524 ms | 1590 ms | 0.88× | 0.88× | Benchmarks Game *pidigits*: 2,000 digits of pi on `std/big.lin` |
| collatz | 171 ms | 44 ms | 51 ms | 189 ms | 176 ms | 0.90× | 0.86× | A loop calling a helper loop; a max-reduction |
| regexredux | 67 ms | | 79 ms | 116 ms | 1423 ms | 0.58× | 0.85× | Benchmarks Game *regex-redux*, with `std/regex.lin` |
| array | 9 ms | | 12 ms | 14 ms | 223 ms | 0.64× | 0.75× | `std/array.lin`: 1M strided writes, then 1M reads |
| nbody | 18 ms | | 25 ms | 27 ms | 235 ms | 0.67× | 0.72× | Benchmarks Game *n-body*: five bodies, 200,000 steps |
| knucleotide | 37 ms | | 63 ms | 89 ms | 2734 ms | 0.42× | 0.59× | Benchmarks Game *k-nucleotide*, with `std/hmap.lin` |
| nqueens | 157 ms | 44 ms | 43 ms | 156 ms | 122 ms | 1.01× | 1.02× | Bitmask backtracking for n = 14; an unbalanced search tree |
| fannkuch | 15 ms | | 33 ms | 60 ms | 191 ms | 0.25× | 0.45× | Benchmarks Game *fannkuch-redux*, n = 9 |
| spectralnorm | 24 ms | 9 ms | 39 ms | 57 ms | 339 ms | 0.42× | 0.23× | Benchmarks Game *spectral-norm*, n = 1000 |
| words | 3 ms | | 25 ms | 16 ms | 209 ms | 0.19× | 0.12× | Text: a 1M-character string built and its words counted |

`bench/coverage.sh` reports, for the same programs, which calls the function
compiler took and which it declined, and why: the work list for the rows below.

## Reading the results

**On one core, numbers run level with C.** `fib`, `loop`, `tak`, `mandel`,
`nqueens` and `bst` are within a few percent of the sequential C: the function
compiler turns them into the loops and calls the C would have.

**Parallelism, against parallel C.** The function compiler runs independent
recursive calls on separate threads, splits loops that fold an associative
operation, maps a list in stretches, and runs independent loops of one expression
side by side.  Against hand-written OpenMP that is ahead on tree recursion (`fib`,
`tak`: ahead of these OpenMP versions, whose tasks cost more than its forks) and on `loop`, level on
`mandel` and on the uneven `nqueens` search (its forks are balanced by a
work-stealing pool, as OpenMP's tasks are), and behind where the C's inner loop
is vectorised over an array and Lin's walks a list (`spectralnorm`, `collatz`).

**Memory.** `seqs`, `binarytrees_distinct`, `omap` and `bst` are ahead or level
on one core: compiled code allocates from an arena, rebuilds structures in place
when nothing else holds them, and frees everything at once, where the C calls
`malloc` and `free` per node.  In `seqs` and `revcomp` the intermediate lists are
never built at all: a loop that builds a list and the loop that takes it apart are
fused into one.

**Sharing.** In `binarytrees` and `bintree` the two subtrees of a node are the
same expression, `(make (sub d 1))` written twice.  Lin evaluates a shared
expression once, so each level of a tree is built once and both children are the
same value; the C builds every node.  This is the language's semantics rather than
an optimisation applied to these programs, but it is not the program the C runs,
so `binarytrees_distinct` and `bintree_distinct` build every node (each leaf holds
its own index): Lin is still 1.9× and 1.15× the sequential C on one core there.

**The first run** compiles the program's units with the system C compiler: at
`-O1`, so that run is not kept waiting, while `-O3` is compiled into the cache in
the background for every later run (see [tiered compilation](../docs/drivers.md#tiered-compilation)).

## Where Lin is behind

- **`spectralnorm`, `collatz` against parallel C.** The C's inner loop runs over
  a flat array and is vectorised. `spectralnorm`'s rows are vectors too
  ([lists as vectors](../docs/drivers.md#lists-as-vectors)) and its row sum is a
  counted loop whose terms are computed several at a time. What remains is that
  gcc also runs four of the C's *rows* side by side (outer-loop vectorisation),
  each row's sum still in order; Lin computes one row at a time.
- **`words` (about 5×), `knucleotide` (about 2×).** A list of characters, and a
  hash trie, against flat C memory.  `words` is also short enough (3 ms) that
  process start is most of Lin's time.
- **`fannkuch` (about 2–4×).** Permutations are lists, and each prefix reversal
  builds a new one; the C flips nine bytes in place.
- **`nbody` (about 1.4×).** Five bodies are a list of records; the C's loop over
  an array of five structs is unrolled and vectorised.
- **`pidigits` (about 1.1×).** Big numbers are vectors of limbs, written in place
  where nothing else holds them; what remains is a copy wherever a number is still
  shared when it is rewritten.

### What the gap is made of

Two measurements say where the remaining work is.

**The list itself, not the code over it.** `spectralnorm` written in C over the
same linked lists Lin uses takes 64 ms on one core; Lin takes 61 ms. The compiled
code is as good as C's over the same data. The 2.5x to the C row comes from the
data's layout: a flat array the C compiler can vectorise, against cells it must
follow one at a time. The same holds for `nbody`, `fannkuch` and `words`. Closing
it means the function compiler choosing a flat layout for a list it can prove is
only walked in order. That is driver work, and the core's semantics don't change:
the first step is [lists as vectors](../docs/drivers.md#lists-as-vectors), which
takes `spectralnorm` on one core from 75 ms to 57 ms.

**A game's state stays in compiled memory.** A compiled game loop used to read
its whole state in from the net and write it back each frame: most of the Linden
garden's 0.33 ms a frame, and about 0.7 ms a frame for each world a rewind
history held. The state now stays in the step's memory between frames and the
net holds a token for it (`docs/drivers.md`, Loops). The garden's step takes
about 0.1 ms a frame, with or without a history of 120 worlds.

**Compile latency is the C compiler's code generation.** On a cold run the
function compiler's units go through `cc`. A precompiled header for the shared
prelude saved about 4%, clang was no faster than gcc, and `-pipe` and other
flags were within noise. What helped was compiling fewer units: a unit that
differs from an earlier one only in its literal numbers now takes them as a table
(`docs/drivers.md`), which cut tictactoe's cold compiles from 18 to 12 (4.3 s to
3.7 s). `lin --explain` prints how many units a run compiled and how long that
took.

## Programs not in the suite

**mandelbrot** in its Benchmarks Game form (bitmap output) is covered by `mandel`.
Every other Benchmarks Game program has a row above.

## Without the function compiler

`LIN_FN_OFF=1` runs the same programs by net reduction alone. They produce the
same answers, far more slowly: the interaction-net reducer is the definition of
the language, and the function compiler is what makes it fast.
