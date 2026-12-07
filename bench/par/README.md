# Parallel C baselines

Each file here is the same algorithm as `../name.c`, parallelised with OpenMP the way a C programmer
would reach for first: `parallel for` with a reduction over independent iterations, and `task`s with a
depth cutoff over independent recursive calls.  Nothing else changes: same inputs, same answer, same
sequential inner loops.  `bench/run.sh` builds them with `cc -O3 -march=native -ffp-contract=off -fopenmp`
and reports them in the `C par` column, so Lin's parallel time is set against parallel C.

They exist for the benchmarks where Lin's lead comes from running work on several cores.  Where there is
no file here, the row has no parallel baseline and its `C par` column is empty.
