# Drivers

A driver is a shared library, loaded at run time, that takes over part of the
work of reducing or observing a net. Drivers are where Lin's performance comes
from, and they are deliberately outside the core: the core's rewrite rules define
what a program means, and a driver may only produce what those rules would have
produced.

- [The driver contract](#the-driver-contract)
- [Loading drivers](#loading-drivers)
- [The drivers](#the-drivers)
- [The function compiler](#the-function-compiler)
  - [The program cache](#the-program-cache)

## The driver contract

1. **Same answer.** A driver's result must equal the net's own reduction. The
   test suite runs programs with and without each driver and compares.
2. **Decline, never guess.** When a driver meets something it does not handle, it
   leaves the net untouched and the core reduces it.
3. **Structure only.** A driver recognises shapes in the net: node kinds, wiring,
   and the structural conventions described in
   [Architecture](architecture.md#data-as-net-structure). Nothing in a net is
   tagged for a driver's benefit.

Before rewriting, a driver *claims* a region of the net: a set of redexes and the
ports where the region meets the rest. The core validates the claim, which is what
allows a driver to work on its region while other reduction proceeds. The
interface is declared in [`src/lin.h`](../src/lin.h).

## Loading drivers

Drivers are loaded from Lin code. The prelude loads the three that ordinary
programs rely on (`arith`, `readback`, `fn`); the others are opt-in.

```scheme
(load "std/drivers/simd.lin")     ; load a driver by its loader module
```

| Function | Meaning |
|----------|---------|
| `(set_driver name)` | Make `name` the active reduction driver |
| `(add_driver name)` | Add a driver; the most recently added is consulted first |
| `clear_drivers` | Return to the core alone |
| `get_driver` | Name of the active driver |

A driver that is not part of the standard library can be loaded by path with
`load_lib` and then registered by name; `std/linden/` does this. `load_lib`
finds a relative path as `load` does: a `std/...` path in the configured
standard library, then beside the file being read, then from the working
directory.

## The drivers

| Driver | Source | Role |
|--------|--------|------|
| `arith` | `std/drivers/arith.c` | Computes a primitive operation (`add`, `fmul`, a comparison, ...) on evaluated operands in one step, instead of rewriting through its bit-level definition |
| `fn` | `std/drivers/fn.c` | The function compiler: compiles recursive functions to native code. See below |
| `readback` | `std/drivers/readback.c` | Turns a reduced net into a printed value according to its type, runs I/O effects, and dispatches FFI calls |
| `native` | `std/drivers/native.c` | Compiles a tree of arithmetic operations to one C expression |
| `simd` | `std/drivers/simd.c` | Evaluates arithmetic in batches |
| `gpu` | `std/drivers/gpu.c` | Runs compiled loops as Vulkan compute kernels; with `LIN_GPU_DEVICE=1`, also reduces beta and annihilation redexes on the device (`LIN_GPU_SELFTEST=1` checks each op against the host). Falls back to the CPU when no device is available. A software device (Mesa's llvmpipe) is passed over for the CPU threads, which are faster, unless `LIN_GPU=1` asks for it; what a machine has is kept in the native cache, so a later run does not load the driver to find out (`std/runtime/gpuprobe.h`) |
| `text` | `std/drivers/text.c` | Constant-time indexing into strings, for text-heavy programs |

The integer and float semantics shared by every driver, and by the code the
function compiler generates, are defined once in
[`std/runtime/i64.h`](../std/runtime/i64.h).

## The function compiler

`std/drivers/fn.c` is responsible for most of Lin's speed. When reduction
reaches a call to a recursive function, the driver reads the function *out of its
net*, translates it to C, compiles it with the system C compiler, and replaces
the call with its result.

### What it compiles

- Integer and float arithmetic, comparisons, and conditionals
- Calls among functions, including mutual recursion
- Datatypes: constructors and `match`
- Lists and strings
- Higher-order calls: a function passed as an argument is inlined into a copy of
  the callee specialised to it, and a local function that uses variables of an
  enclosing one is lifted to take them as parameters

A value already present in the net when the call is reached, such as a string
read from input or a structure built earlier, is passed into the compiled code
rather than rebuilt. A small one that is pure data (constructors and numbers,
such as a table of constants the program defines) is compiled into the unit as
a constant instead, so that the program cache can answer for the program.

### What it declines

The compiled code is strict; Lin is lazy. The driver compiles only where the
difference cannot be observed, and otherwise leaves the call to the net:

- A value used in a way its inferred shape does not allow
- A value whose shape cannot be worked out. Shapes follow each value's
  datatype parameters, so a list of lists of numbers is `list(list(num))` and
  compiles, though the cells of the inner and the outer lists hold different
  kinds of value. What a unit is handed from the net is known by how the unit
  uses it: an inner list's head added as a number makes the outer list's
  elements lists of numbers. A function called at two shapes (`nth` on a list
  of lists and on the lists in it) is given a version for each
- A structure that is infinite or outgrows memory or the stack while being built:
  the compiled call is abandoned and the net computes the call lazily
- Any shape of net it does not recognise

`LIN_FN_DEBUG=1` prints each decision and the reason for each decline.

### Seeing where a program is slow: `lin --explain`

A declined call is not an error, since the net computes the same answer, but it
is where a program runs slowly. `lin --explain prog.lin` prints a summary to
stderr when the program ends. Each declined call is listed with the place of the
expression or definition being evaluated, how many times it was declined there,
and why. The summary also says how many units the C compiler built on this run
and how long that took:

```
$ lin --explain prog.lin
=> 12
lin: the function compiler declined 6 calls (the net computed them: same answer, slower)
  prog.lin:4  2x  a value applied to something that is not a branch
  prog.lin:4  4x  a closure where a number belongs
lin: compiled 1 unit with the C compiler (38 ms; cached, so the next run skips this)
```

The program's output is unchanged; the summary goes only to stderr.
`LIN_FN_REPORT=1` does the same as `--explain`. `bench/coverage.sh` totals the
reasons over many programs, and so is the work list for widening the compiler.

### Recursive calls it declines

A recursive definition reaches the net as the Y combinator applied to the
function, `Y F`. Reduced as it stands, every call runs the combinator's own
machinery: its self-application is unfolded, and `F` is copied through layers of
the combinator's fans. When the driver declines a call, it rewrites it with the
equation the combinator computes, `Y v = v (Y v)`, using only the net's own node
kinds:

- `(Y v) args` becomes `(v₁ (Y' v₂)) args`, where `v₁` and `v₂` are the two
  sides of one new fan on `v`. Nothing of `v` is copied by the driver: the fan
  copies it as each call reaches it, so a call pays only for what it uses (an
  untaken branch is never copied), and whatever is reduced in front of the fan is
  reduced once and shared by every call. The one walk over `v` is bounded: it
  marks the labels a closed `v` holds whole, so that each call's copy of them
  gets labels of its own (see the next point). Past the bound nothing is marked,
  and calls copy `v` as before.
- `Y'` is a copy of the combinator (a fixed dozen nodes) on a new application,
  and the old pair is erased, so a demand root that named it goes with it.
- The fan's label is the call's own (`net_call_label`, a fresh label marked as a
  call's, so the copies of `v`'s own fans on the call's side take that call's
  instance labels; see [the architecture](architecture.md)). Once the call's copy
  can no longer be observed, the core turns the call's fans into wires to the
  definition's side (see [the architecture](architecture.md)). Without that,
  every call would leave its fans waiting in the definition and the net would
  grow with every call.

Measured with the compiler off, against the combinator alone, on a counting loop:
the net stays at about 2,500 nodes however many calls are made (the combinator's
grows to 3.4 million after 12,800 calls), and 12,800 calls take 2.1 s instead of
98 s, with the time growing in proportion to the calls. The steps are the combinator's: the fan does the same copying, lazily.
`LIN_Y_OFF=1` turns the rewrite off.

### Numbers a recursion needs on every path

A lazy accumulator is a pending sum per call: `(go (sub i 1) (add acc 1))` hands
the next call `add acc 1` unevaluated, and the loop's last call reads a chain as
long as the loop. On the net that chain is every call's world kept alive.
Measured with the compiler off, a counting loop held 1.4 million nodes after
1,000 calls and 3.1 million after 2,000.

So before a recursive definition becomes its fixpoint, `src/main.c` asks which
parameters every path through the body needs. A path needs a parameter it tests,
gives to an operator, or passes to the recursive call in a position the call
needs. That is a greatest fixpoint, solved over the parameters: an `if` needs
its test and what both branches need, and a `match` needs its scrutinee and what
every branch needs. A parameter that is only needed through the recursion, and is
given directly to an operator on a number, is forced as each call begins. The
body becomes `(if (eq x 0) id id) body`, which is the body whatever `x` is, but
needs `x` to decide. A parameter some path does not need stays lazy, so a program
that passes a value that never finishes, and never reads it, still ends
(`test/net_strict.sh`). Forcing is safe because the parameter would be forced
anyway; it only moves when.

The same counting loop now stays at about 2,400 nodes after 1,000 calls and after
2,000. An accumulator that never reaches an operator (passed through and
returned) is not forced: its type is not known to be a number.

The printer leaves the force out: under a binder the test cannot decide, and
`(((eq x 0) id) id) body` is printed as `body`, which it is for either answer.

The `copy` driver copies a value whole when that is cheaper than the core's
fan-by-fan copy, within a budget of walking it may spend on values it then
declines. The budget grows with the work the net has done, and that work counts
the nodes the copies built, so a loop that copies its forced number each call
does not run its budget dry. Without that, the forced loop above took eight
times the steps.

### Memory in compiled code

Compiled code has one memory system: every block carries a count, in the word
before it, and compiled code keeps the count exact, in the manner of Perceus
(Reinking, Xie, de Moura and Leijen, 2021). There is no collector, and nothing is
left to the arena the unit releases when it returns except what the threads were
handed (see below). One pass decides every count, from one set of rules; whether
a block is shared is the count's question, asked at run time.

- **Explicit names.** Before counting, each function body is rewritten so that
  every value used more than once has one name (a `let`), placed exactly where
  the emitter computes it: a region binds what it certainly evaluates and uses
  twice. The pass then reasons about names only.
- **Owned and borrowed.** A name is a parameter, a `let`, or a field of a block an
  arm has taken apart. A parameter a function only reads (takes apart without
  rebuilding in it, reads the fields of, lends on) is borrowed: the caller takes
  no count for the call and the callee releases nothing. This is a fixpoint over
  the unit; a tail call that hands an owned value to a parameter keeps that
  parameter owned, so loops stay loops, and a parameter the function recurses on
  through its parts stays borrowed. Every other name is owned by the code that
  binds it.
- **Moves and duplicates.** Liveness is computed backwards. A name used where its
  value is taken over (a `let`, a constructor field, an owned parameter, a
  vector operation that consumes it, the result) moves there if nothing after
  uses it, and is given a new reference otherwise. Operands are evaluated in no
  fixed order, so a name read by two operands of one operation is live across
  both, except that a call or constructor handed a name whole takes it after
  every operand has read its numbers.
- **Drops.** A name an operation only reads, and nothing after uses, is released
  when the operation is done. A name one branch does not use, though another
  does, is released where that branch begins; an unused `let` or owned
  parameter, where its body begins.
- **Taking a block apart.** An arm of a `match` on an owned name that the arm
  does not use whole, and nothing after uses, tests the block. Unique, it frees
  it (or keeps it, below) and drops the fields the arm does not use; shared, it
  takes a count of each field the arm uses and releases the block. The fields
  are then the arm's own names, and a `match` on one of them (a nested pattern)
  takes that block apart the same way. A name for a field of a block the arm
  does not own is an alias: no count of its own, and the block is kept while
  it is used.
- **Reuse.** A block an arm took apart while it was unique is kept as a token.
  A constructor of the same size that the arm ends in is built in it, and a
  field moved back into its own slot is not stored again, so inserting into a
  tree or mapping over a list rebuilds the path in place. A path that builds no
  such constructor frees the token. When every field of the rebuilt block is
  `k == j ? f(field j) : field j` (a trie node of std/array.lin, the hash map's
  32-way nodes), only slot `k` is read and written, and the update of a shared
  node copies the node first. Destination passing works through all of this,
  so a recursive rebuild down one path is a loop.
- **Reads before a move.** A call handed a vector whole that also reads its
  length or an element in another argument moves it once: the reads happen
  before the call runs. An element read from a vector is held by the vector,
  as a field is by its block.
- **Free lists by size class.** A freed block goes on a list for its size: one
  list per size under 8 words, and one per power of two above that, so the block
  a freed vector leaves serves the next of its class.
- **Unread fields are not computed.** A constructor field that no part of the
  program reads is never evaluated or stored, matching lazy semantics.
- **Arena chunks.** Each thread allocates from chunks of its own. A task's thread
  that ends hands the rest of its chunk to the next thread that starts, so tasks
  started over and over take the same memory again.
- **Threads.** A count is plain arithmetic while one thread alone can see the
  block. What forked tasks, parallel loops and reductions are handed is frozen
  first: never counted again and freed with the unit, so threads reading one
  structure never write to it. A list a parallel map splits among the threads is
  marked shared instead: its counts are negated and from then on atomic, and it
  is freed as it is consumed. A shared block held by a single reference becomes
  local again. A parameter that is read all the way down (no part of it is ever
  given a count) is handed to threads unmarked.

### Owned vectors

`std/array.lin`'s arrays have their own type, `vec a`, and their operations
(`array`, `alen`, `aget`, `aset`, `apush`) are `_op` heads like the arithmetic
operators. On the net, and in any driver that does not know them, their meaning
is a 32-way radix trie, written in Lin. The function compiler keeps a vector as
one flat block, `{length, capacity, elements}`:

- `aget` is a load and `alen` a word.
- `aset` writes in place when the vector's count is one, and copies otherwise.
  The old array is still there for whoever holds it, so the operation is
  persistent, but the copy is paid only when the old array is actually used again.
- `apush` grows the capacity by doubling.

Elements that are data are counted like fields. A vector that crosses between
the net and compiled code, as an argument, a result or a field of either, is
converted at the edge. Coming in, the trie it is on the net is walked into one
flat block. Going out, the block is built back as the trie, with `array`'s
depth and its slots past the length holding 0 (the operations never read them).
The unit keeps its flat vectors either way.

Blocks built and freed on one thread. What is not freed is what threads were
handed, frozen, and goes with the unit:

| Benchmark | Built | Freed |
|-----------|------:|------:|
| fannkuch | 12.2M | 12.2M |
| words | 1.9M | 1.9M |
| omap | 518K | 518K |
| knucleotide | 695K | 445K |
| pidigits | 58.9M | 58.9M |

Wall-clock run times in ms (best of five, cached), with the static ownership
analysis this replaced and with counts alone, in one session on a shared
4-core machine (expect ±20%):

| Benchmark | Lin | Lin `-t 1` |
|-----------|-----|------------|
| array | 8 / 9 | 9 / 10 |
| fannkuch | 25 / 23 | 75 / 68 |
| omap | 84 / 103 | 124 / 119 |
| pidigits | 1313 / 1385 | 1305 / 1339 |
| knucleotide | 63 / 76 | 78 / 81 |
| regexredux | 67 / 81 | 83 / 112 |
| bst | 31 / 31 | 28 / 30 |
| words | 16 / 17 | 16 / 16 |
| revcomp | 20 / 19 | 19 / 19 |
| nbody | 21 / 26 | 23 / 24 |
| fasta | 14 / 14 | 15 / 14 |
| binarytrees | 15 / 12 | 22 / 20 |
| spectralnorm | 27 / 34 | 76 / 63 |

What the counted programs still pay for is counts. The regex matcher's pattern
reaches it with a shape the compiler knows only as "data", so it is owned, and
every step takes and releases a count of a piece. `words` and `bst` pay for the
count word itself, which makes a two-word cell three.

### Lists as vectors

A list a unit only walks front to back, and only builds at the back, is
compiled as an [owned vector](#owned-vectors) instead of cells:

- **A cursor:** a parameter the unit matches on and hands its rest to becomes
  two, the vector and an index. The match becomes a test of the index against
  the length, the head a read at the index, and the rest the same vector at the
  next index. A rest handed on, `(skip l)`, is a vector and an index like any other.
- **A builder:** a function whose result is a list it makes with `cons h (self …)`
  becomes a loop that pushes `h` onto an accumulator it is handed, so
  `(map f l)`, a filter or `(upto i n)` fill one block from the front.
- **At the edges:** the cells the unit is handed become a vector when it starts
  (one walk), and a vector it hands back becomes cells again.

A list that is used any other way stays cells: held by a constructor or a
closure, compared whole, handed to a function that keeps it, or one of two list
datatypes in the same unit. The decision is per parameter and per result, made
until nothing changes (`LIN_FN_DEBUG=3` prints each list that stayed cells and
why), and the pass does nothing when no list qualifies. A vector's elements are
read back as numbers, so a list of records the program takes apart (`bench/nbody.lin`'s
bodies) can make the rest of the compiler refuse the unit: it is then compiled
again with its lists as cells, and only that attempt's declines are reported.

`bench/spectralnorm.lin` is the case it was written for. Its vectors are rows of
1000 floats, each read by 1000 row sums:

| `bench/spectralnorm.lin` | Lin | Lin `-t 1` |
|-----------|-----|------------|
| cells (`LIN_FN_NOFLAT=1`) | 42 ms | 75 ms |
| vectors | 40 ms | 57 ms |

Two parallel changes came with it. A row's sum is a loop of independent steps
like the map over rows it sits inside, and spreading both put threads inside
threads. Elements of a loop that already has a step for every thread now run
their own loops plainly. And a call in tail position of the parallel entry, the
next turn of a power method, no longer counts as a level of forking, so all ten
turns spread their maps instead of only the first few.

A fold over such a vector that adds floats, `acc + term` with the term made of
arithmetic and reads, is written as a counted loop with a `double` accumulator.
The C compiler then computes the terms several at a time and still adds them one
at a time in the list's order, so the answer is the same to the bit
(`bench/spectralnorm.lin` `-t 1`: about 15% less).

### Loops

- **Tail calls** are loops.
- **Destination passing.** A function that builds a cell around its own recursive
  call, such as `map`, `filter` and `append`, is compiled to build the cell first
  and pass the address of the unfinished field to the call. The recursion becomes
  a loop, so a list of any length is processed in constant stack.
- **Indexed fields.** Reading or replacing field `k` of a wide constructor, as the
  array trie does, is one indexed load or store.
- **Fusion.** When the only use of a list one loop builds is another loop that
  takes it apart one cell per step, the two become one loop and the list is
  never built: `(sfoldl add 0 (sfilter even (smap square (srange 0 n))))` runs
  as a single loop over the integers. A cell field the consumer never reads is
  never computed. A consumer whose every step runs a loop of its own (a matrix
  row per cell) keeps its list, so its cells can still be mapped in parallel.
- **A loop's step** (`io_loop s step`, `std/io.lin`). Each turn runs `step s`
  compiled. A turn that waits on a foreign call (`io_wait`) is compiled as its
  parts: the code before the call, the call's arguments, and what follows it.
  A turn that waits again (a game's frame, then its mouse) is compiled a level
  at a time, up to four waits in a row. Each level's parts take the state and
  the answers so far, and a level where the turn may stop (`io_done`) also
  gets a part that builds that effect. `LIN_STEP_DEEP_OFF=1` compiles only
  single waits.
- **A loop's state stays in compiled memory.** When a turn ends in
  `(io_next s2)` and the state's type is known (any datatype, with its
  parameters, such as `History w` or a record holding lists), the next state is
  kept in the step's own memory and the net holds only a token for it. The next
  turn reads it from there, so a frame does not read the state in from the net
  or write it back. Only blocks the turn built are copied into the kept memory;
  blocks it kept from the previous state are shared. The kept state goes back to
  the net only when something other than the step needs it, such as a turn the
  compiler declines or the program's result. Vectors in the state are kept
  too: a vector the turn did not change is shared, and one it changed is copied
  in. `LIN_STEP_KEEP_OFF=1` turns this off.
- **A loop whose steps are independent** (a per-pixel picture, a table built
  row by row) computes its elements on threads or as a GPU kernel, then folds
  them in order. An input every element shares (the picture's size, the time) is
  handed over once, not stored per element. An input the step counts by a
  constant (the pixel index) is computed from the element's index. When the fold
  only pushes each element onto a vector, the vector is made large enough once
  and the elements are written straight into it. `LIN_PL_ROWS=1` and
  `LIN_PL_FOLD=1` turn these off. At 1080p this took a trivial shader's frame
  from about 130 ms of Lin to about 6 ms for the pixels.
- **A vector handed to a call as words.** A turn's call (Linden's frame) takes a
  list of words. A list's tail built by walking a vector from the end
  (`f v i r = if i == 0 then r else f v (i-1) (cons (aget v (i-1)) r)`) is not
  built: the call's arguments get the vector's words directly, in the same
  order. At 1080p that was 2 million list cells a frame. `LIN_FLAT_VEC_OFF=1`
  turns it off.

### Sharing

Compiled code computes a shared value once, as the net does. While a call is
being compiled, a shared value is remembered by the variables it reads rather
than by every binder it sits under. The core's reduction can leave a `let`'s
value inside lambdas that it never reads (an inlined operator's operand list),
and keyed by those, a value nested `k` lets deep was evaluated `2^k` times. A
compile attempt also stops at 1024 MB of its own memory (`LIN_FN_MEM_MB`, and says so when a call is left to the net), as it
stops when it runs out of fuel: an attempt that unrolls a loop on known values
until it gives up used to hold everything it made until then. Working out what
a value reads is bounded over a run by the evaluation it serves (eight visits
per evaluation step, after a floor), so a term that is compiled from the top
thousands of times, as printing a function does, costs no more than before. The
raymarcher example went from about 800 MB to 74 MB to compile, and the courtyard
from 2 GB to 590 MB.

- **One unit for the whole expression.** Before reduction starts, the compiler
  tries the entire expression the program observes as a single unit, so a value
  used by two calls in it is one node of the unit rather than work repeated in
  two separately compiled calls.
- **Captured values.** A function passed to `map` or `fold` may use a value
  from the enclosing scope. When that value is itself a computation, it is
  evaluated once and handed to the loop as a parameter, not re-evaluated at
  every step.
- **Equal expressions.** Within a unit, two occurrences of the same expression
  are the same node and are computed once.

### Parallelism

- **Independent calls.** When a function's result combines two or more recursive
  calls, as in `fib` or a tree traversal, they run in parallel. In a unit that
  computes only numbers, each fork goes to one process-wide pool of worker
  threads that balances the work by stealing. The forking call pushes one
  branch onto its worker's queue and computes the other. An idle worker takes
  the oldest task from another worker's queue, because that task is the
  largest. A join whose task nobody took runs the task itself; a join whose
  task was taken runs other pending work until the task is done. Since a fork
  costs only a push and a pop, forks continue to `lg(threads) + 12` levels
  (`LIN_FN_FORK_DEPTH` changes the 12), so lopsided trees such as
  `bench/nqueens.lin` keep every core busy to the end. On 4 cores this took
  nqueens from 123 ms to 49 ms, against 46 ms for C with OpenMP tasks. A unit
  that builds data still starts a thread per fork down to `lg(threads) + 2`,
  because its memory arena and guard belong to a thread.
- **Maps.** A loop that builds a list from a list, each element by a call, is
  split into stretches that run on separate threads; each builds its part of the
  result, and the parts are joined in order.
- **Reductions.** A loop that folds an associative operation over a range
  (wrapping `add` or `mul`, the bitwise operations, `max` and `min`) is split
  into chunks that run on separate threads.
- **Independent loops in one expression.** In the expression the program
  observes, operands that each run a loop run on separate threads; a value they
  share is computed once and handed to each. A loop the expression certainly
  needs starts as soon as the values it reads exist, alongside the loops bound
  before the expression is evaluated.
- **Independent steps.** A loop that folds into an accumulator the result of
  another loop that reads only the step's own state, such as
  `fannkuch`'s fold over the permutations under each rotation, computes every
  step's inner loop on worker threads and folds the results in order. The loop
  that walks the states evaluates each step in its own order and keeps the inner
  call's arguments, with the counts they took, so the threads run exactly the
  calls the loop would have made. The fold is the loop's own, so no
  associativity is assumed.

All are checked to give the same answer at every thread count
(`test/fn_compile.sh`, `test/fork_pool.sh`).

### Caching

Generated C is compiled once and cached by content hash under
`~/.cache/lin/native` (`LIN_NATIVE_CACHE` overrides the location). The first run
of a program pays for the C compiler; later runs load the cached library.

A call's numbers are written into the C as literals: the entry's constants, and
small constant data given as arguments. That is the best code for a call made
once. A program that makes the same call on different values, such as a game
asking its opponent about each position, would otherwise get a new unit per
value, each identical except for its literals. So each unit is also remembered
with its literal numbers blanked out. When a call would need a unit that differs
from an earlier one only in its literals, and that unit is not already built,
the call is compiled again with those values passed in at run time: the data as
arguments and the constants as a table. Every later call of that kind shares
the unit. On `examples/games/tictactoe.lin` this cuts a cold run from 18 units to
12 (`test/fn_explain.sh`).

### The program cache

Compiling is not the only work that can be saved. When every top-level
expression of a program was answered by a single compiled call on constants, the
function compiler records which compiled unit answered each one and with which
arguments. The next run of the same program runs those units directly, without
reading the standard library, parsing, type checking or analysing it again:
`lin` looks for the record before anything else and loads only the two drivers
a recall needs.

The cache never stores an answer: a cached run performs the whole computation.
An entry is keyed on the program's text, the library and drivers on disk, the
`lin` binary and the environment's `LIN_` settings, so changing any of them is a
different program. A program is not cached if it performs an effect or a foreign
call, loads another source file, or has an expression the compiler did not
answer with a single number or boolean. A run with a diagnostic setting
(`LIN_FN_DEBUG`, `LIN_TRACE`, and so on) is always made in full.

### Tiered compilation

A unit not yet in the native cache is needed at once, and `-O3` is most of a
program's first run (1.1 s of `bench/fasta.lin`'s, against 0.46 s at `-O1`). So
the first run compiles the unit at `-O1`, puts that object in the cache and runs
it, and a detached process compiles `-O3` and renames it over the `-O1` object
when it is done; every later run loads the `-O3` one. The two levels compute the
same values: arithmetic wraps by definition (`std/runtime/i64.h`) and floats are
strict IEEE with contraction off. An object is always written beside its name and
renamed into place, so a run that loads it meanwhile gets the old object or the
whole new one. `LIN_FN_TIER=0` compiles `-O3` at once.

### Controls

| Variable | Effect |
|----------|--------|
| `LIN_FN_OFF=1` | Disable the function compiler |
| `LIN_FN_TIER=0` | Compile a new unit at `-O3` before running it, instead of `-O1` now and `-O3` in the background |
| `LIN_FN_TIER=1` | Compile at `-O1` only: no background `-O3` compile |
| `LIN_FN_DEBUG=1` | Print decisions and timings; `2` also prints the generated C |
| `LIN_FN_REPORT=1` | At exit, summarise declined calls (place, count, reason) and C compile time; the same as `lin --explain` |
| `LIN_FN_NO_KT=1` | Always write a call's constants as literals, building a unit per value (for comparison) |
| `LIN_FN_NOFUSE=1` | Do not fuse loops (for comparison) |
| `LIN_FN_NOFLAT=1` | Keep every list as cells instead of making lists a unit only walks [vectors](#lists-as-vectors) (for comparison) |
| `LIN_FN_MEM_MB` | The memory one compile attempt may use before it declines, in MB (default 1024); a decline for it prints a warning |
| `LIN_FN_NOSHARE` | `1` compiles every use of a helper where it is used, instead of once as a function of its own |
| `LIN_PL_ROWS=1` | Store every input of a parallel loop's elements per element (for comparison) |
| `LIN_PL_FOLD=1` | Fold a parallel loop's elements one push at a time instead of writing them into the vector (for comparison) |
| `LIN_FLAT_VEC_OFF=1` | Build the list cells of a vector handed to a turn's call (for comparison) |
| `LIN_STEP_KEEP_OFF=1` | Read a loop's state in from the net every turn instead of keeping it in compiled memory (for comparison) |
| `LIN_Y_OFF=1` | Leave declined recursive calls to the Y combinator's own copying (for comparison) |
| `LIN_FN_POISON=1` | Fill freed blocks with an invalid address, so that memory read after it is freed fails instead of working by chance. The whole test suite and every benchmark pass under it |
| `LIN_FN_STATS=1` | Report the blocks each unit built and freed, per size |
| `LIN_FN_LEAKS=1` | Number every allocation site and report, when a unit ends, the sites whose blocks are still held, printing the code around each |
| `LIN_NATIVE_CC` | The C compiler to invoke (default `cc`) |
| `LIN_NATIVE_CACHE` | The cache directory |
| `LIN_NO_CACHE=1` | Do not use the program cache |
| `LIN_CACHE_DEBUG=1` | Report whether a run came from the program cache |

### Checking the compiler against the net

The net is the definition of the language and the function compiler is an
optimiser, so the two must never disagree. `test/fuzz_compile.py` generates
random programs from the shapes the compiler handles -- numeric loops, tree
recursion, lists built, mapped, filtered and folded, datatypes built and taken
apart, records rebuilt in loops, closures and partial application, shared values,
and nested, literal and wildcard patterns -- and requires each one to give the
net's answer compiled, on one thread, and with `LIN_FN_POISON`. One program in
six has a size past the parallel threshold; the net alone is too slow there, so
the compiled program on one thread (which runs no parallel code) is the
reference that the parallel and poisoned runs must match. A seeded slice runs in
the test suite; a long run is

```sh
python3 test/fuzz_compile.py ./lin 500 <seed>
```

### What the compiler leaves to the net

`test/coverage.py` runs programs (by default every `.lin` under `test`,
`examples` and `bench`) and reports, per top-level form, the reduction steps and
time the net still spent after the compiler had its turn, with the reasons the
compiler gave where it declined, ranked by time. It also lists the slowest files
with their wall time split into net, compiling and the rest (reading, checking,
expanding, the C compiler, readback), so a slow front end shows up as well:

```sh
python3 test/coverage.py ./lin [files or directories] [--min-steps N]
```

It is the list of what the compiler should learn next. At the time of writing
the remaining reasons are:

- data handed in from the net whose element shapes the unit's own use does not
  determine, and values left half-duplicated by an earlier form
  (`examples/linden`'s printing forms);
- superpositions: a value left half-duplicated in the net by an earlier form
  (`examples/games/tictactoe.lin`), which the compiler's evaluator does not read;
- `test/regex.lin`'s `Seq` arguments, whose shape is not known when the call is
  made.

## Writing a driver

A driver is a C file that includes `src/lin.h`, exports a registration symbol,
and is compiled to a shared library. `std/drivers/text.c` is the smallest
complete example; `std/drivers/arith.c` shows a driver that folds redexes. The
driver ABI is versioned, and a driver built against a different version is
refused at load (`test/driver_abi.sh`).
