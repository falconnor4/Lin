# Performance roadmap

What stands between Lin and its claim, measured, and where each piece of work
belongs.  The rule this follows: **the core is the oracle**.  Its rewrite rules
define what a program means and must stay small and correct; speed comes from
drivers, which may only produce what the rules would have produced, and are
checked against them.  Numbers below are from a 4-core x86-64 machine; see
[`bench/`](../bench/README.md) for the full table and its method.

## Where the time goes

**Compiled code is level with C on one core.**  The function compiler
(`std/drivers/fn.c`) turns recursive functions into the C a programmer would
write: `fib`, `loop`, `tak`, `mandel`, `nqueens` and `bst` run within a few
percent of `cc -O3` on one core.  Where Lin is ahead, it is fusion (`seqs`),
sharing (`binarytrees` as written), arenas and in-place update
(`binarytrees_distinct`, `omap`) and parallelism the program did not ask for.

**What the compiler declines runs on the net, and the net is slow.**  With the
compiler off (`LIN_FN_OFF=1`), `fib 24` is 13.8M interactions in 19.6 s: about
0.7M interactions a second, about 14,000 instructions each (callgrind, `fib 14`),
and no faster on four threads (`LIN_WAVE_STATS`: `width=1`, `par_batches=0`: the
needed-order walk finds one redex at a time).  Where that time goes:

- 88% is under the `arith` driver: an operator's operands are forced (a nested
  needed-order reduction through `net_force`) and read back as numbers by
  `readback` before the operation is computed in one step.
- 30% is the `copy` driver copying finished values whole.  A number is a chain of
  bit cells, about 21 nodes a copy here; the walks it declines average 8 nodes
  (`LIN_COPY_STATS`), so its credit scheme is doing its job: the cost is the
  representation, not waste.

So a program that falls off the compiler is two to three orders of magnitude
slower than one that does not.  `bench/coverage.sh` lists, for any set of
programs, the calls the compiler declined and why: that list is the most direct
work list for making *every* program fast.

## Work, in order of what it buys

1. **Widen the function compiler** (`fn.c`, a driver).  Every decline reason
   `bench/coverage.sh` reports is a class of programs that runs on the net.
   Closing them moves programs from the slow path to the fast one, which is worth
   more than any speed-up of the slow path.  Run over `examples/` (outside Linden
   and the interactive ones), every program that recurses compiles whole except
   `examples/games/tictactoe.lin`, a game-tree search: 205 calls declined, 146 of
   them "a closure where a number belongs" (a board passed as a function).  It is
   also the clearest cost of declining late: its first run compiles 227 units and
   takes 4.4 s, where the same program with the compiler off takes 0.5 s, and its
   warm runs gain nothing from the compiler (535 ms against 498 ms).  A decline
   the compiler can foresee should cost no C compile.

2. **A work-stealing scheduler for compiled forks** (`fn.c`).  Compiled code forks
   independent calls to a fixed depth, `log2(threads) + 2`, with a thread per
   fork.  That is ahead of OpenMP tasks on balanced trees (`fib`, `tak`) and
   behind on uneven ones: `nqueens` is 114 ms against OpenMP's 45 ms.  Deeper fixed
   forking was measured and is not the answer (`nqueens` 121 → 94 ms, `tak` 27 →
   69 ms, `bintree_distinct` 44 → 75 ms at depth +6): a pool of one worker per core
   with per-worker deques, forking lazily, is.

3. **Cold start** (`fn.c`).  A new program's first run compiles its units with the
   system C compiler.  Tiered compilation (`-O1` now, `-O3` in the background; see
   [drivers](drivers.md#tiered-compilation)) cut first runs (`fasta` 1.18 → 0.52 s, `omap` 2.0 → 1.1 s, `regexredux` 1.7 → 1.4 s), but every unit
   still pays for parsing the ~75 KB runtime prelude it carries: a one-function
   unit costs about 100 ms at `-O1`, and `bench/knucleotide.lin`'s first run
   compiles seven units one after another (2.7 s, against 63 ms warm).  A
   precompiled header for the prelude, built once per cache, would remove most of
   that fixed cost; compiling independent units concurrently would remove more.

4. **Flat data where C has it** (`fn.c`).  The rows where Lin is behind are a
   persistent structure against flat memory: a list of characters (`words`), a
   hash trie (`knucleotide`), list permutations (`fannkuch`), a list of records
   (`nbody`), and inner loops over a list that C vectorises over an array
   (`spectralnorm`).  Owned vectors already give arrays a flat block updated in
   place; the same treatment for a list the compiler can see is consumed once
   (a string, a permutation) is the general form.

5. **A faster net path, as a driver.**  The two costs above suggest the shape: a
   driver that holds numbers in its own storage (the driver interface already has
   value domains, `val_box`/`val_unbox`) would make a number's copy one node and its
   operation one step without a forcing walk; and a reducer that keeps a stack of
   redexes per worker, instead of a global wave the demand walk fills one pair at a
   time, would let the net use more than one core.  Both are drivers: the core's
   reducer stays the definition they are checked against (`test/driver_selftest.sh`,
   `test/fn_compile.sh` compare every driver's answers with the net's own).

## Fixed on the way here

- `bench/knucleotide.lin` ran out of memory and `bench/pidigits.lin` ran 13× slower
  (6.9 s) since constants began to be baked once as data (commit `c1cdb01`): a
  16.5M-node constant was copied into each reference, and a vector constant baked
  as its fallback trie stopped the compiler keeping numbers flat.  Constants are
  now baked only when that is worth it (`test/precompile_keep.sh`).
- Multi-threaded runs sent compiled element loops to Mesa's software Vulkan device,
  slower than the CPU threads it runs on (`bench/words.lin`: 80 ms on four threads,
  15 ms on one).  Software devices are now used only when asked for.
