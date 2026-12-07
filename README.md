<p align="center">
  <img src="docs/Lin.svg" alt="Lin" width="240">
</p>

**Lin** is a pure functional programming language whose programs are interaction nets.
A program is compiled to a graph of four kinds of node, and evaluation is graph
rewriting: there is no garbage collector, shared work is done once, and independent
work runs in parallel without the program asking for it.

```scheme
(datatype (Tree a) (leaf) (node (v a) (l Tree a) (r Tree a)))

(define insert (\x (\t (match t
  (leaf (node x leaf leaf))
  ((node v l r) (if (lt x v) (node v (insert x l) r) (node v l (insert x r))))))))

(insert 2 (insert 1 (insert 3 leaf)))
; => (node 3 (node 1 leaf (node 2 leaf leaf)) leaf)

(ssum (smap (\x (mul x x)) (srange 0 1000000)))
; => 333332833333500000
```

## Highlights

- **A small, pure core.** The engine (`src/`, about 5,300 lines of C99) knows lambda,
  application, duplication and erasure. Numbers, strings, floats and datatypes are
  all ordinary net structure built from those.
- **No garbage collector.** Memory is reclaimed by the calculus itself: a rewrite
  frees what it consumes, and erasers remove what nothing uses.
- **Parallel by construction.** Rewrites that do not overlap fire together across
  threads; compiled functions fork independent recursive calls and split
  associative loops.
- **Compiled where it counts.** A driver reads recursive functions out of their own
  nets and compiles them to native code, with in-place update of data nothing else
  holds. The net remains the authority: anything the compiler declines is reduced
  as a net, and the two always agree.
- **Typed.** Hindley–Milner inference with parametric algebraic datatypes and
  pattern matching. Values print by their type.
- **A standard library written in Lin.** Lists, sequences, persistent arrays,
  ordered maps, strings, floats, I/O and a C FFI, loaded on demand.

## Performance

Wall-clock time for the whole process, from source, on 4 cores.  Each Lin program is set
against two C programs built with `cc -O3 -march=native`: the sequential one a C programmer
writes first, and, where Lin's time comes from using several cores, the same algorithm
parallelised with OpenMP.  Two ratios, above 1 when Lin is faster: **1 core** is
`Lin -t 1` against the sequential C; **all cores** is Lin against the faster of the two C
programs.  See [`bench/`](bench/README.md) for the method and the full table.

| Benchmark | C | C, OpenMP | Lin | 1 core | all cores |
|-----------|---|-----------|-----|--------|-----------|
| Map, filter and fold over a 1M-element list | 68 ms | | 3 ms | 17.0× | 22.7× |
| Benchmarks Game binary-trees, depth 16 (equal subtrees shared) | 167 ms | 122 ms | 18 ms | 5.6× | 6.8× |
| `fib 40`, tree recursion | 136 ms | 55 ms | 24 ms | 1.0× | 2.3× |
| Takeuchi | 58 ms | 31 ms | 18 ms | 0.92× | 1.7× |
| binary-trees with every node built | 198 ms | 143 ms | 89 ms | 1.9× | 1.6× |
| Tail-recursive sum, 100M iterations | 77 ms | 31 ms | 21 ms | 1.0× | 1.5× |
| Red-black map, 200,000 inserts and lookups | 124 ms | | 104 ms | 0.88× | 1.2× |
| Mandelbrot, 1000 × 800, in floats | 100 ms | 28 ms | 26 ms | 1.1× | 1.1× |
| Search tree, 200,000 inserts | 30 ms | | 30 ms | 0.97× | level |
| n-queens, n = 14 | 157 ms | 44 ms | 43 ms | 1.0× | 1.0× |
| Benchmarks Game pidigits, 2,000 digits | 460 ms | | 523 ms | 0.88× | 0.88× |
| Collatz, longest chain below one million | 171 ms | 44 ms | 51 ms | 0.90× | 0.86× |
| Benchmarks Game regex-redux, against POSIX `regex.h` | 67 ms | | 79 ms | 0.58× | 0.85× |
| Benchmarks Game n-body | 18 ms | | 25 ms | 0.67× | 0.72× |
| Benchmarks Game k-nucleotide | 37 ms | | 63 ms | 0.42× | 0.59× |
| Benchmarks Game fannkuch-redux, n = 9 | 15 ms | | 33 ms | 0.25× | 0.45× |
| Benchmarks Game spectral-norm, n = 1000 | 24 ms | 9 ms | 39 ms | 0.42× | 0.23× |
| Words in a 1M-character string | 3 ms | | 25 ms | 0.19× | 0.12× |

Where Lin is ahead, it is for reasons the C does not have: it never builds the
intermediate lists a pipeline describes, it computes an expression shared by two uses
once (the first binary-trees row; the second builds every node, as the Benchmarks Game
asks), it allocates from arenas and updates data in place when nothing else holds it,
and it runs independent calls in parallel without being asked.  On one core the
numeric programs run level with the C.  It is behind where a persistent structure (a
list, a trie, a hash trie) meets flat mutable memory, where hand-written OpenMP balances
an uneven search better than Lin's fixed-depth forking (n-queens), and on programs short
enough that start-up is the time (words).  A program's first run also compiles it:
100–500 ms for most of these, reported as `Lin cold` in the full table.

## Quick start

Lin builds with any C99 compiler and `libffi`. With [Nix](https://nixos.org/):

```bash
nix build              # build ./result/bin/lin
nix flake check        # run the full test suite
nix develop            # a shell with the toolchain
nix run .#linden -- three   # a Linden game (wisps, leaves, three)
```

Without Nix:

```bash
make all               # build ./lin and the drivers in std/drivers/
make test              # build, then run the full suite against the working tree
```

The gpu driver builds when the Vulkan headers are found (`libvulkan-dev`, or `VULKAN_CFLAGS`). With no
GPU, Mesa's CPU Vulkan device (`mesa-vulkan-drivers`, plus `glslang-tools` for the shader compiler)
runs everything the GPU would, so the GPU tests still run on the device path.

Run a program, evaluate an expression, or start the REPL:

```bash
./lin examples/pure-functional/scott_lists.lin
./lin -e '(mul 6 7)'
./lin
```

## Games and the browser

Linden (`std/linden/`, a module of the standard library; games in `examples/linden/`) is a small game engine whose games are Lin programs: a game is a pure
`draw` and `update` over a world value, and each frame -- drawing, input, the next world -- is compiled
to native code once and run every frame (`std/drivers/fn.c`, A LOOP'S STEP).  Headless, on four CPU
threads: `leaves.lin` ~0.2 ms a frame, `three.lin` (a 3D scene, its renderer Lin) ~4 ms, `wisps.lin`
(a first-person shooter, its ray caster Lin) ~6 ms.  Games have sprites (pixel art and PNGs), sound,
and keyboard, gamepad and touch input; [docs/linden-tutorial.md](docs/linden-tutorial.md) writes a
first game, `garden.lin`, a step at a time.
A game's input can be recorded and replayed frame for frame (`LINDEN_RECORD`, `LINDEN_REPLAY`), and
`std/linden/dev.sh game.lin` reloads a game when its file is saved, replaying the session so the new
code continues from the same world.

```bash
make all && ./lin examples/linden/wisps.lin
```

`web/build.sh` builds the engine for the browser, the games' compiled units included
(`web/linden.html` plays them, `web/index.html` is a playground).  `.github/workflows/pages.yml`
publishes both to GitHub Pages from `main` (Settings -> Pages -> Source: GitHub Actions).  See
`std/linden/README.md`.

## Documentation

| Document | Contents |
|----------|----------|
| [Getting started](docs/getting-started.md) | Building, running programs, the REPL, command-line options |
| [Language reference](docs/language.md) | Syntax, definitions, types, datatypes, pattern matching, modules |
| [Standard library](docs/stdlib.md) | Every module and what it provides |
| [Architecture](docs/architecture.md) | Interaction nets, the core engine, memory, parallel reduction |
| [Drivers](docs/drivers.md) | The driver system and the function compiler |
| [Development](docs/development.md) | Repository layout, tests, conventions |
| [Benchmarks](bench/README.md) | Method and results against C |
| [Examples](examples/README.md) | A guided index of the example programs |

## Repository layout

```
src/            the core engine: parser, type checker, net compiler, reducer
std/            the standard library (Lin) and its drivers (C plugins)
test/           the test suite
bench/          benchmarks against C
examples/       example programs
docs/           documentation
```

## Status

Lin is under active development and its interfaces may change. The test suite
(111 suites, about 1,800 assertions) passes on Linux x86-64. Known gaps are listed
in the [language reference](docs/language.md#limitations) and the
[benchmarks](bench/README.md#where-lin-is-behind).

## License

MIT
