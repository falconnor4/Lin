# Design: compiling each definition once, and functions as values

Status: proposed, not built.  Both pieces change the compiler's front end, so they are written down first.

## The two problems

**Definitions are copied into every use.**  `src/main.c` (`expand_defs`) builds one term per program form, with each
definition expanded where it is referenced.  A helper that calls a helper twice doubles the term and the net at
each level.  Measured, on a chain of such helpers inside one loop (4 cores):

| levels | time, compiled | peak memory |
|--------|----------------|-------------|
| 8      | 0.2 s          | 55 MB       |
| 10     | 0.4 s          | 201 MB      |
| 12     | 1.3 s          | 786 MB      |
| 13     | 2.6 s          | 1.5 GB      |

At 13 levels the net is 3 million nodes before the compiler sees it.  The compiler already emits one C function
per shared helper once inlining grows too large (`std/drivers/fn.c`, SHARED HELPERS), which bounds the generated
code; it does not bound the term or the net.

**A function chosen or built at run time is not compiled.**  The compiler specialises a callee to each function it
is handed, which needs the function to be known when the unit is compiled.  A function picked per step, built in
an accumulator, or stored in a datatype's field leaves the call to the net -- where an operator inside a shared
closure body cannot be folded and runs as arithmetic on the number's bits.  Such a loop costs about 130 KB of
memory a step.

**Declines are retried as the net unfolds.**  A recursion whose calls differ at every level is tried again at each
one; one fuzzer program ran past 200 s where the net takes 4 s.  The declines of one expression are now bounded
(`FN_GIVE_UP`), and it takes 12 s.

**The net kept memory for a value it passed along unread (fixed).**  `(define loop (\n (\f (if (eq n 0) 0
(loop (sub n 1) f)))))` kept about 185 nodes a step on the net (`LIN_FN_OFF=1`).  The cause: two fans of one label met
principal to principal and waited for demand that never came, each step stacked one more fan above them, and none of
those duplications could be retired.  Such a pair can only annihilate, so the reducer now does it at once
(`ann_drain`, `src/net.c`; test `test/net_memory.sh`).

**Still growing on the net: a function passed along and applied.**  `(loop (sub n 1) f (f a))` keeps about 100 nodes a
step and takes quadratically longer on the net alone.  Compiled, which is the default, it is flat.

## Done so far: large definitions are shared

A definition whose expansion reaches `SHARE_NODES` (20,000 term nodes) is bound once per top-level form and referred to
by name (`src/main.c`, `LIN_SHARE` to change it, 0 to copy everything).  Smaller ones are still copied.

| helpers returning numbers | copied | shared |
|---------------------------|--------|--------|
| 12 levels                 | 794 MB | 166 MB |
| 20 levels                 | out of memory | 300 MB |

Helpers returning datatypes, 12 levels: about 8 GB on the net, now 267 MB compiled.  Inline, the unit was one function
making 4,096 calls in a row, past the nesting the code writer takes, and for a unit holding data it gave up without
saying so.  It now says so under `LIN_FN_DEBUG`, and compiles the unit again with the helpers as functions.

The threshold is high on purpose.  Sharing small definitions breaks compiling `examples/linden/three.lin`: applied at
run time, a shared function is copied piece by piece, and the compiler cannot read a half-copied one.

## What was tried

Sharing helpers in the net (one `let` per helper, as operators' meanings are shared) bounds the net.  The compiler
then meets fans it cannot read: a shared body that has started being copied holds values for two callers at once.
`examples/linden/three.lin` stopped compiling.  So sharing has to happen before there is a net to share.

## Proposal 1: units from definitions

1. A definition is *separable* when it is closed (refers only to its parameters and other definitions), is not an
   `_op` head, and its type is first order (numbers, floats, booleans, datatypes, lists of those).
2. Each separable definition is type-checked once, as now, and compiled to its own net with its parameters as free
   ports.  The compiler reads that net once and emits one C function; its callers call it.
3. In the program's term, a reference to a separable definition stays a name.  The net gets a `call` head carrying
   the definition's identity, whose *pure meaning is the definition itself, expanded on demand*.  This is the
   shape `_op` heads already have, so the core learns nothing new: with no driver, the program means what it did.
4. A definition the compiler declines is expanded as today.

What must be settled before building it:

- **Laziness.**  A compiled function is strict in data: it builds a whole list where the net builds what is read.
  A separately compiled helper needs the same guard and fallback a unit has now, per call chain.
- **Specialisation.**  Today a helper is compiled knowing its call site (constant arguments, function arguments,
  captured vectors).  Separate units lose that unless the call site asks for a specialised copy.  The rule to
  start with: separate only when inlining would exceed the size bound SHARED HELPERS already uses.
- **Core surface.**  Step 3 needs the term to carry a definition's identity into the net.  This should use the
  existing constructor-marker shape and add no node kind.

## Proposal 2: closures as data

Defunctionalisation, inside the compiler: each distinct lambda that flows to a run-time position becomes a
constructor holding what it captured, and applying an unknown function becomes a `match` over the constructors of
its type.  The compiler already handles datatypes, matches and reference counts, so the new work is finding which
lambdas reach which application, and giving each captured value a stable shape.  A function result still prints as
the net prints it, so a unit whose *result* holds a function keeps declining.

## Order

Proposal 2 first.  It is contained in `std/drivers/fn.c`, the fuzzers already generate the programs it affects,
and its cliff is worse (memory per step against memory per source level).  Proposal 1 follows, since its
call-site rules will want closures-as-data for function parameters.
