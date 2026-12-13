#define _POSIX_C_SOURCE 200809L
/* ============================================================================
 * readback.c -- observing a reduced net: decode, print, run effects, dispatch FFI.
 *
 * The core reduces and shares.  Turning the reduced net back into a value -- decoding a
 * port, printing the net, running its effects, and the FFI dispatch those need -- is not
 * reduction, so it is not the core's: this driver supplies it, and the core keeps three
 * thin dispatchers (src/io.c net_print / net_run_io / net_read_value) that hand the work
 * to whichever driver declares LIN_WANT_READBACK.
 *
 * NO NODE CARRIES A NAME, so every value read here is read under an EXPECTATION:
 *
 *   - the OBSERVED RESULT is read as the DOMAIN the program's type says it means.  main.c
 *     type-checks every top-level form, so the meaning is known and is passed into net_print;
 *     Scott zero, Church TRUE and the empty list are one net, and only that expectation can
 *     tell them apart.  When the type says nothing (`.line` artifacts, a form of arrow type),
 *     the printer decodes only the shapes ONE domain claims and writes the net itself for the
 *     rest -- the honest fallback, never a guess.
 *   - an `_ffi` call's OPERANDS are read as the SIGNATURE of the symbol being called (the
 *     language's FFI convention, declared once per symbol below): a net cannot carry the C
 *     types of a call, and the caller is the only place that knows them.
 *   - an `_op`/`_ffi` HEADER is recognized by shape (std/runtime/pattern.h), and the OPERATOR
 *     of an `_op` is the first slot of its operand list -- an index into the language's op
 *     vocabulary (std/num.lin), because "which operator" is not in the wiring.
 *
 * The cut from the core is by REACHABILITY, not taste: everything here is reachable only from
 * printing, from an effect, or from `_ffi` dispatch.  What stayed in the core is what a driver
 * calls back into -- the encoding readers (net_read_int / net_read_string / net_read_float), the
 * one arg-spine decoder (net_spine_args / net_ffi_args), the force that keeps a port naming its
 * value across a reduction (net_force_val) and the fan walk a SHARED subterm is reached through
 * (net_dup_hop).  Those are net structure and reduction; this file is policy about how an
 * observed value is written down.
 *
 * A PROVIDER, not a strategy: LIN_CAP_PROVIDER, so `(set_driver ...)` -- which selects a
 * reducer and must not drop infrastructure the runtime depends on -- leaves readback
 * registered, exactly as values.c does for value storage.
 *
 * carry_save writes an EMPTY section on purpose.  A `.line` artifact runs with NO prelude,
 * so no `(set_driver "readback")` form is ever evaluated again at run time; a zero-length
 * NAMED section is what makes the artifact load this driver by name and therefore still
 * print (src/net.c lin_driver_carry_write / lin_driver_carry_read).
 * ==========================================================================*/
#include "../../src/lin.h"
#include "../runtime/pattern.h"   /* the encodings, boxes included: a reader takes the shape it expects */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#ifndef LIN_STATIC
#include <dlfcn.h>
#endif
#include <stdlib.h>

static Net *N;
/* The net writer, defined beside `print_body` and declared here because the io path prints a message
   with it too -- the same renderer, so the two can never drift. */
static void print_struct(FILE *f, Port r, int domain);
/* Where readback's VALUE is written.  The core owns the stream: a prelude load aims it at a sink so
   the effects its top-level forms perform still run (dispatch happens HERE) without joining the
   program's own output, which a `; expect` line would then be one line off from. */
#ifndef LIN_STATIC
#include <ffi.h>
#endif
#define OUT (lin_out ? lin_out : stdout)
static inline Port wire(Port p) { return N->wire[p.node * 3 + p.port]; }
static inline int live(Port p) { return p.node >= 0 && p.node < N->nn && !N->dead[p.node]; }

/* render one decoded value to a stream (1=int, 2=str, 3=bool, 4=float); returns 1 if rendered, else 0 */
static int render_val(FILE *f, Val v) {
  if (v.kind == 1) fprintf(f, "%" PRId64 "", v.iv);
  else if (v.kind == 2) fputs(v.sv, f);
  else if (v.kind == 3) fputs(v.iv ? "true" : "false", f);
  else if (v.kind == 4) { double d; memcpy(&d, &v.iv, 8); fprintf(f, "%g", d); }
  else return 0;
  fflush(f); return 1;
}

/* A BOXED value of one of the numeric driver's domains: it is unambiguous BY CONSTRUCTION (three
   binders, each applied once -- see std/runtime/pattern.h), so it is read the same way with or
   without an expectation.  0 = not that box, and a box whose payload is not in the domain's own
   encoding is NOT a value: it declines rather than being guessed at. */
static inline int box_num(Net *n, Port p, int64_t *out) {
  int w; Port pay;
  int64_t k;
  if (!lin_pat_box(n, p, &w, &pay) || w != LIN_BOX_NUM) return 0;
  /* FORCING: the payload is the value the caller is observing, so readback may reduce to it -- and
     the core's own reader is the authority here exactly as it is for every other operand walk. */
  if (!net_read_i64(n, pay, &k)) return 0;
  *out = k;
  return 1;
}
static inline int box_bool(Net *n, Port p, int64_t *out) {
  int w; Port pay;
  int64_t k;
  if (!lin_pat_box(n, p, &w, &pay) || w != LIN_BOX_BOOL) return 0;
  if ((k = net_read_int(n, pay, LIN_ENC_BOOL)) < 0) return 0;
  *out = k;
  return 1;
}

/* ---------------- value decoding, under an expectation or without one ----------------
   `decode` is the expectation: the caller states the DOMAIN the value means, and the registry
   (src/io.c) turns that into the encoding its structure must have.  A value whose structure is
   not that domain's -- including one the reduction has not reached -- reads as kind 0, which is
   the caller's cue to write the net instead. */
static Val decode(Net *n, Port p, int domain) {
  Val v = {0};
  switch (domain) {
  /* A BOX states its own domain, so it is tried BEFORE the plain encoding: `0` and both Church
     booleans are shapes two or three domains claim, and a value a driver wrote in a box is
     unambiguous -- which is the whole reason it chose that encoding at AOT time. */
  case DT_NUM: { int64_t x; if (box_num(n, p, &x) || net_read_i64(n, p, &x)) { v.iv = x; v.kind = 1; } break; }
  case DT_BOOL: { int64_t b; if (box_bool(n, p, &b) || (b = net_read_int(n, p, LIN_ENC_BOOL)) >= 0) { v.iv = b; v.kind = 3; } break; }
  case DT_STR: if (net_read_string_arena(n, p, LIN_ENC_NUM, &v.sv) >= 0) v.kind = 2; break;
  case DT_FLOAT: { double d; if (net_read_float(n, p, &d)) { memcpy(&v.iv, &d, 8); v.kind = 4; } break; }
  /* DT_FFI deliberately has NO case: dispatching a closure is `run_ffi`, which the callers do
     explicitly.  Routing it through here would call back into net_read_value, which is where this
     decode is reached from, and that is an infinite regress rather than a decode. */
  default: break;
  }
  return v;
}

/* THE VALUE AT `p` AS THE PRINTER REACHES IT.  The readers below force what they read, and forcing an application
   consumes it: `p` would name a discarded node for every reader after the first.  And a value can arrive as a fan's
   PRINCIPAL -- a superposition nobody chose a copy of -- which the cell readers' plain walk does not cross, so they
   decline; print_port_at, with no copy of that label on its stack, prints copy 1 of it, and so the printer and the
   readers disagreed about the same net.  Measured: io_print's message, a string computed through a recursion that
   calls a foreign function each step, came out written as a net (`"12\n"`, quoted, or a cell whose tail was
   such a fan: `(\a (\b ((a 49) ...)))`) where the compiled run printed 12.  So the value is reached as the
   printer reaches it: forced, and through an unchosen fan by copy 1. */
static Port value_at(Net *n, Port p) {
  for (int i = 0; i < n->nn; i++) {
    p = net_force_val(n, p);
    if (p.node <= 0 || p.node >= n->nn || n->dead[p.node] || n->tag[p.node] != DUP || p.port != 0) break;
    p = n->wire[p.node * 3 + 1];
  }
  return p;
}
/* Is `p` a STRING the structure determines on its own?  A cell chain whose payloads are numbers
   with at least one layer each: a payload that is the bare terminal (`\b0.\b1.b0`) is the same net
   as TRUE and as nil, so reading it as a character would be a guess -- and `net_read_string` has
   no way to know that, which is why this check exists here and not there. */
static const char *str_determined(Net *n, Port p) {
  char *buf = NULL; size_t len = 0, cap = 0;
  Port cur = p;
  for (size_t step = 0; step < (size_t)n->nn; step++) {                   /* as in the core: a chain longer than the net has nodes has repeated itself */
    Port head, tail;
    cur = value_at(n, cur);
    if (!net_read_cell(n, cur, &head, &tail)) {
      int64_t k = net_read_int(n, cur, LIN_ENC_STR);      /* the nil terminal ends the chain */
      if (k != 0) break;
      if (!len) { free(buf); return NULL; }
      const char *r = lin_intern(buf, len); free(buf); return r;
    }
    int64_t ch = net_read_int(n, value_at(n, head), LIN_ENC_NUM);
    if (ch <= 0 || ch > 255) break;                    /* a bare terminal payload: ambiguous */
    if (len == cap) buf = realloc(buf, cap = cap ? cap * 2 : 64);
    buf[len++] = (char)ch;
    cur = tail;
  }
  free(buf); return NULL;
}

/* WHAT AN UNLABELLED NET READS AS.  With no expectation to state, only the shapes ONE domain
   claims are decoded: an `_ffi` closure (dispatching it IS the observation), a NUMERAL CHAIN (one layer or more), and a
   string that the structure determines.  A shape TWO domains claim is NOT decoded: `\b0.\b1.b0`
   is the numeral zero, TRUE and the empty list at once, and the geometry cannot choose. */
static int fix_head(Port p, Port *app);
static Val value_any(Net *n, Port p) {
  Val v = {0};
  int64_t b;
  p = value_at(n, p);                                 /* (see value_at) */
  /* A numeral is \c.\n.((c h) t) or \c.\n.sign: one whose body under its two binders is an operator's or a
     fixpoint's application is a function, and reading it as a number forced that body -- which is what made
     `band` print for ever (see WHAT FORCING WOULD UNFOLD FOR EVER).  It is not read. */
  if (n == N) {
    Port l1 = net_dup_hop(n, p), app;
    if (l1.port == 0 && l1.node > 0 && l1.node < n->nn && !n->dead[l1.node] && n->tag[l1.node] == LAM) {
      Port l2 = net_dup_hop(n, wire((Port){l1.node, 2}));
      if (fix_head(wire((Port){l1.node, 2}), &app)) return v;
      if (l2.port == 0 && l2.node > 0 && l2.node < n->nn && !n->dead[l2.node] && n->tag[l2.node] == LAM && fix_head(wire((Port){l2.node, 2}), &app)) return v;
    }
  }
  /* A BOX NAMES ITS DOMAIN, which is what choosing the encoding at AOT time buys: it is the one
     reading that works with no expectation to state, and it is tried first for that reason. */
  if (box_num(n, p, &b)) { v.iv = b; v.kind = 1; return v; }
  if (box_bool(n, p, &b)) { v.iv = b; v.kind = 3; return v; }
  int64_t k;                                              /* (a float is a numeral: only its TYPE says float) */
  if (net_read_i64(n, p, &k)) { v.iv = k; v.kind = 1; return v; }
  { const char *s = str_determined(n, p); if (s) { v.sv = s; v.kind = 2; return v; } }
  return v;                                            /* kind 0: the caller writes the net */
}

/* resolve a driver: "cpu" -> base engine, else LinDriver sym / lin_<name>_driver / std/drivers plugin */
static void *resolve_driver(const char *dn) {
  if (!strcmp(dn, "cpu")) return NULL;
#ifdef LIN_STATIC
  { const LinStaticPlugin *pl = lin_static_plugin(dn); return pl ? (void *)pl->driver : NULL; }   /* (linked in: see LIN_PLUGIN_INIT) */
#else
  char sym[strlen(dn) + sizeof "lin__driver"]; snprintf(sym, sizeof sym, "lin_%s_driver", dn);
  void *s = dlsym(RTLD_DEFAULT, dn);
  if (!s) s = dlsym(RTLD_DEFAULT, sym);
  /* The core's loader is what dlopens `$LIN_STD_DIR/drivers/<name>.so`; a plugin's construction
     registers it with the core, which is why finding it here is enough to have it dispatched. */
  if (!s && lin_driver_load(dn)) s = dlsym(RTLD_DEFAULT, sym);
  return s;
#endif
}

/* ---------------- the FFI convention ----------------
   What an `_ffi` call's OPERANDS mean is the SIGNATURE of the symbol, and this table is where the
   language states it -- the net cannot, because a closure's argument list is a spine of values whose
   shapes are shared with every other domain.  A symbol whose operands are all `long` (which is what
   the dispatch below passes) needs no row: the DEFAULT is the number domain.  The float family is
   recognized by the `lin_f` prefix the std's float module uses. */
/* The float rows BY NAME: a float is a numeral like any integer, so nothing about an argument says it is a
   double -- only the row's signature does.  (A prefix test guessed: `lin_ffi12`, a user's 12-integer C
   function, had its integers passed as doubles once floats became numerals.) */
static int is_float_fn(const char *fn) {
  static const char *const rows[] = {
    "lin_fadd", "lin_fsub", "lin_fmul", "lin_fdiv", "lin_fpow", "lin_fatan2", "lin_fmin", "lin_fmax",
    "lin_fsqrt", "lin_fsin", "lin_fcos", "lin_ftan", "lin_fabs", "lin_fsign", "lin_ffract",
    "lin_feq", "lin_flt", "lin_fleq", "lin_ffloor", "lin_fflr", "lin_ftoi", "lin_lerp", "lin_fclamp", NULL };
  for (int i = 0; rows[i]; i++) if (!strcmp(fn, rows[i])) return 1;
  return 0;
}
static int str_fn(const char *fn) {
  return !strcmp(fn, "puts") || !strcmp(fn, "getenv") || !strcmp(fn, "system") ||
         !strcmp(fn, "dlopen") || !strcmp(fn, "lin_parse_float") || !strcmp(fn, "fopen") ||
         !strcmp(fn, "driver_set") || !strcmp(fn, "driver_add");
}
/* WHICH OF THIS DRIVER'S OWN ROWS IS A FUNCTION OF ITS OPERANDS ALONE -- the purity declaration the
   core's gate (lin_build_gate, src/io.c) turns into the build rule.  It is a DECLARATION beside the
   rows that perform the calls, never a test on the NAME: a pure callable need not be `lin_`-prefixed
   (a provider declares those where it registers them, `lin_scalar_ops_add`), and `lin_folds` /
   `lin_folded` ARE `lin_*` while observing the REDUCTION -- a build that folded them would freeze its
   own fold count into the artifact.  Everything else this driver performs reaches outside the program:
   the environment (`getenv`), the file system (`fopen`/`dlopen`), the process (`system`/`puts`/`exit`),
   the DRIVER SET (`driver_get`/`driver_set`/`driver_add`/`driver_clear` -- an artifact runs
   PRELUDE-FREE, so an answer that depends on the build host's strategies must never be baked into it),
   or an arbitrary symbol through `dlsym` (a foreign call nobody declared: the sound default is that it
   observes).  Readback is the only place that knows this, because the signature is the symbol's. */
static int ffi_row_pure(const char *fn) {
  return !strcmp(fn, "lin_float") || !strcmp(fn, "lin_parse_float") || !strcmp(fn, "lin_streq");
}
/* the domain slot `i` of the call `fn` is in (`ndoms` entries, the last one repeating) */
static void arg_doms(const char *fn, int doms[2], int *ndoms) {
  int two_str = !strcmp(fn, "lin_streq") || !strcmp(fn, "fopen");
  if (is_float_fn(fn)) { doms[0] = DT_FLOAT; *ndoms = 1; }
  else if (two_str) { doms[0] = DT_STR; doms[1] = DT_STR; *ndoms = 2; }
  else if (str_fn(fn)) { doms[0] = DT_STR; *ndoms = 1; }
  else { doms[0] = DT_NUM; *ndoms = 1; }
}

/* Builtin dispatch: table rows for simple int/bool/str; side-effectors (exit) handled before the table, else dlsym. */
#define B3(n, e) if (!strcmp(fn, n)) { v.kind = 3; v.iv = (int64_t)(e); return v; }

/* The call is DYNAMIC: libffi builds the interface from the argument KINDS, so the arity is a runtime count
   and nothing here enumerates it.  Integers and pointers both travel as 64-bit words (what every arm of the
   old ladder did), and a value of kind 4 travels as the double its bits name -- which the ladder could not
   express at all. */
#ifndef LIN_STATIC
static int64_t dyn_call(void *sym, int argc, int64_t *c_args, const Val *fargs) {
  int n = argc > 0 ? argc : 1;
  ffi_type **at = calloc((size_t)n, sizeof *at); void **av = calloc((size_t)n, sizeof *av);
  int64_t r = 0;
  if (!at || !av) { free(at); free(av); return 0; }
  for (int i = 0; i < argc; i++) { at[i] = fargs[i].kind == 4 ? &ffi_type_double : &ffi_type_sint64; av[i] = &c_args[i]; }
  ffi_cif cif;
  if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, (unsigned)argc, &ffi_type_sint64, at) == FFI_OK) ffi_call(&cif, FFI_FN(sym), &r, av);
  free(at); free(av);
  return r;
}
#endif
static Val rb_rows(const char *fn, int argc, int64_t *c_args, const Val *fargs, Val v);

static Val run_ffi(Net *n, Port p) {
  Val v = {0};
  N = n;
  p = net_dhop(n, p);
  Port a1, argp;
  /* The header is the closure's SHAPE (\_ffi.\_ret.((_ffi <fn>) <args>)), which is what a net with
     no labels can offer: which symbol it is lives in its own argument list, as a string.  The dig is
     PURE, so asking it about a port that turns out not to be a closure costs two wires and cannot
     reduce anything. */
  if (!net_ffi_header(n, (Port){p.node, 0}, &a1, &argp)) return v;
  if (a1.node < 0 || a1.port != 1 || n->tag[a1.node] != APP) return v;

  const char *fn;
  /* A NON-EMPTY name: an empty read answers 0 for a nil payload, and the header SHAPE is shared
     with the std's own `ccallN` helpers (`\fn.\args.((_ffi fn) args)`), so the empty read is how such
     a helper used to be dispatched as a call to the symbol "" (measured on `(v3scale 2.0 (vec3 ...))`).
     No foreign symbol is nameless, so the empty read is not this closure. */
  if (net_read_string_arena(n, wire((Port){a1.node, 2}), LIN_ENC_NUM, &fn) <= 0) return v;
  /* A BUILD MAY NOT MAKE THE PROGRAM'S OBSERVATIONS, and this dispatch IS reached at build time -- by
     the core's operand decoder (`dec_arg` -> `net_read_value`), i.e. by a fold asking what an operand's
     VALUE is -- so performing a call that reaches outside the net here freezes the build host's answer
     into the artifact.  Measured before the rule: `lin build` of test/runtime_ffi.lin (whose whole
     point is that N exists only at RUN time) baked the build-time `getenv("N")`: built with N=2 the
     artifact printed 3 for every N, built without N it printed 1 where the interpreter prints 7.
     ONE GATE, ASKED BEFORE ANY OPERAND IS READ: the answer is this driver's own declaration for its
     rows (`ffi_row_pure`) plus whatever a provider declared pure where it registered -- and a call
     nobody declared is REFUSED, which is the sound default for a foreign symbol.  Declining leaves the
     call's redex in the net; the artifact makes it at run time, from its own environment.  Reading the
     operands first would be worse than slow: a def being precompiled has FREE VARIABLES for them, and
     forcing one walks a knot that never becomes a value. */
  if (!lin_build_gate(fn, ffi_row_pure(fn))) return v;
  int doms[2], ndoms;
  arg_doms(fn, doms, &ndoms);
  /* COUNT FIRST, THEN SIZE.  `net_spine_slots` reads slot CELLS and does not force them, so counting
     before decoding is safe even here (a def being precompiled has free variables in those slots), and
     an FFI call is N-ary by construction -- the argument list is a list.  The arrays are therefore the
     spine's length, never a constant: a fixed count declares a call it cannot read and the fold is then
     given up on every wave, where once would do.  The rows live in `rb_rows` so that this function owns
     the three buffers and is the one place that frees them. */
  /* Never call a symbol unless every operand is there: guessing the arity called libc `getenv()` with
     no arguments at all and segfaulted (a three-deep `_ffi` nest inside a precompiled define).  Fewer
     decoded values than slots = not foldable yet, so decline and let the redex be retried. */
  int slots = net_spine_slots(n, argp), spine = slots >= 0;
  if (slots < 0) slots = 0;                                  /* not a cons spine: only the empty arg list is concrete */
  size_t n_ = slots ? (size_t)slots : 1;
  Val *fargs = calloc(n_, sizeof *fargs);
  int64_t *c_args = calloc(n_, sizeof *c_args);
  if (!fargs || !c_args) { free(fargs); free(c_args); return v; }
  int argc = net_spine_args(n, argp, doms, ndoms, fargs, slots);
  if (argc < slots || (slots == 0 && argc != 0)) { free(fargs); free(c_args); return v; }
  /* NOT A LIST, AND NOT A VALUE EITHER: the arguments are not there yet -- a definition precompiled with them a free
     variable (`(\a (ccall "f" a))`).  Calling with none made the call once, at definition, and baked its answer in:
     measured, linden.lin's sprite loader asked for its first sprite with no arguments and never for the second. */
  if (!spine && argc == 0) { free(fargs); free(c_args); return v; }
  for (int i = 0; i < argc; i++)
    if (fargs[i].kind == 2) c_args[i] = (int64_t)(intptr_t)fargs[i].sv;   /* sv already IS a stable C string: no copy to keep alive */
    else c_args[i] = fargs[i].iv;
  v = rb_rows(fn, argc, c_args, fargs, v);
  free(fargs); free(c_args);
  return v;
}

/* The FFI rows: the effect builtins and the symbol call, over operands the caller sized from the spine. */
static Val rb_rows(const char *fn, int argc, int64_t *c_args, const Val *fargs, Val v) {

  if (!strcmp(fn, "exit")) { exit(argc > 0 ? (int)c_args[0] : 0); return v; }
  if (!strcmp(fn, "driver_get")) { LinDriver *d = lin_get_driver(); v.kind = 2; v.sv = d ? d->name : "cpu"; return v; }
  if (!strcmp(fn, "driver_set") || !strcmp(fn, "driver_add") || !strcmp(fn, "driver_clear")) {
    if (!strcmp(fn, "driver_clear")) { lin_driver_clear(); v.kind = 1; v.iv = 1; return v; }
    const char *dn = argc > 0 ? (char *)c_args[0] : "cpu";
    void *s = resolve_driver(dn);
    if (strcmp(dn, "cpu") && !s) { v.kind = 1; v.iv = 0; return v; }
    if (strcmp(fn, "driver_add")) lin_driver_clear();   /* set resets first; add appends */
    v.kind = 1; v.iv = s ? lin_driver_add((LinDriver *)s) : 1;   /* a REFUSED driver must not report itself active */
    return v;
  }
  /* Delegate to the core's registry of callable providers (e.g. arith.so); the first provider that owns
     `fn` supplies it, the registry pulls std/drivers/arith.so in on its first ask, and each provider
     states its own PURITY where it registers: under a build marker the registry consults only the ones
     that declared a call to them a function of their operands, so this row cannot bake an observation
     either -- and the value it hands back may be folded into the artifact for exactly that reason. */
  int64_t out; int okind = 0;
  if (lin_scalar_ops_run(fn, argc, c_args, &out, &okind)) {
    if (okind == 2) { v.kind = 2; v.sv = (const char *)(intptr_t)out; return v; }   /* (a string the provider keeps) */
    if (okind == 4) v.kind = 4;
    else if (okind == 3) v.kind = 3;
    else v.kind = 1;
    v.iv = out;
    return v;
  }
  if (!strcmp(fn, "lin_folds")) { v.kind = 1; v.iv = lin_fold_total(); return v; }
  B3("lin_folded", lin_fold_total() > 0);
  /* String-typed-arg only: a closure carrying an INT/BOOL/FLOAT where a
     string is expected (e.g. a residual under an accelerator driver) must NOT
     strcmp()/strtod()/strlen/dlsym-call through an int-garbage pointer — that
     segfaults.  Guard each on its argument kind: a known string FFI with a
     non-string arg yields a clean no-value instead of a crash. */
  if (fargs[0].kind != 2 && argc > 0 &&
      (!strcmp(fn, "lin_parse_float") || !strcmp(fn, "lin_streq") ||
       !strcmp(fn, "dlopen") || !strcmp(fn, "lin_dlopen") || !strcmp(fn, "puts") || !strcmp(fn, "getenv")))
    return v;
  if (fargs[0].kind == 2) {
    if (!strcmp(fn, "lin_parse_float") && argc > 0) { double d = strtod((char *)c_args[0], NULL); int64_t rb; memcpy(&rb, &d, 8); v.kind = 4; v.iv = rb; return v; }
    if (!strcmp(fn, "lin_streq") && argc >= 2 && fargs[1].kind == 2) { v.kind = 3; v.iv = !strcmp((char *)c_args[0], (char *)c_args[1]); return v; }
#ifdef LIN_STATIC
    /* (`lin_dlopen` too: std/ffi.lin's load_lib, which natively finds the file as a source file is found) */
    if ((!strcmp(fn, "dlopen") || !strcmp(fn, "lin_dlopen")) && argc > 0) {   /* nothing to open: what a static build has is linked
                                                  in, so the PATH names the plugin (its file name, less the extension) and that copy is started */
      const char *path = (char *)c_args[0], *base = strrchr(path, '/'); base = base ? base + 1 : path;
      size_t len = strcspn(base, "."); char name[len + 1]; memcpy(name, base, len); name[len] = 0;
      v.kind = 1; v.iv = lin_static_plugin(name) != NULL; return v;
    }
#else
    if (!strcmp(fn, "dlopen") && argc > 0) { v.kind = 1; v.iv = (int64_t)(intptr_t)dlopen((char *)c_args[0], RTLD_NOW | RTLD_GLOBAL); return v; }
#endif
    if (!strcmp(fn, "puts") && argc > 0) { v.kind = 1; v.iv = puts((char *)c_args[0]); return v; }
    if (!strcmp(fn, "getenv") && argc > 0) { char *ev = getenv((char *)c_args[0]); v.kind = 2; v.sv = ev ? ev : "(null)"; return v; }
  }
  if (!strcmp(fn, "lin_float")) { double d = (double)c_args[0]; int64_t rb; memcpy(&rb, &d, 8); v.kind = 4; v.iv = rb; return v; }
  /* A `lin_fs` call: like the `lin_f` float family above (its operands are floats), except the
     result is a STRING -- the caller's own buffer, which a bulk call needs to answer a whole
     frame/table/scan in ONE dispatch instead of a fold per element.  The name states the
     signature, exactly as `lin_f` does; nothing here knows what the call means. */
#ifdef LIN_STATIC
  /* (a static build calls only what a provider registered by name -- lin_scalar_ops_add -- and the rows above) */
  fprintf(stderr, "ffi: '%s' is not provided in this build\n", fn);
  return v;
#else
  if (!strncmp(fn, "lin_fs", 6)) {
    void *bsym = dlsym(RTLD_DEFAULT, fn);
    if (!bsym) { fprintf(stderr, "ffi: symbol '%s' not found\n", fn); return v; }
    v.kind = 2; v.sv = (char *)(intptr_t)dyn_call(bsym, argc, c_args, fargs);
    return v;
  }
  fflush(stdout); void *sym = dlsym(RTLD_DEFAULT, fn);
  if (!sym) { fprintf(stderr, "ffi: symbol '%s' not found\n", fn); return v; }
  v.kind = 1; v.iv = dyn_call(sym, argc, c_args, fargs);
  return v;
#endif
}

static int net_try_ffi(Net *n, Port p) {
  return render_val(OUT, run_ffi(n, p));
}

/* ---------------- the effect encoding ----------------
   std/io.lin writes an effect as

       \e. ((((e <code>) p0) p1) p2)

   -- the tag's OWN binder applied to the effect's CODE first, then its payloads.  A code is a
   numeral of the language's number encoding, which is how the language states an index, and it is
   what makes the effects tellable apart with no label: `io_print msg next` and `io_wait src cb` are
   OTHERWISE THE SAME NET (a payload and a continuation).  The code's payload count is fixed
   (below), so a lambda that merely applies its own binder to a number is not mistaken for one. */
enum { EFF_DONE = 0, EFF_PRINT, EFF_WRITE, EFF_WAIT, EFF_LOOP, EFF_NEXT, EFF_N };
/* How many payloads each code carries.  EVERY code carries at least two, and that is what keeps an
   effect apart from the language's own data: `\k.((k a) b)` is a PAIR and `\c.\n.((c h) t)` is a LIST
   CELL, so an effect with fewer payloads than two would make every such VALUE read as a finished
   effect -- measured: `(pair true false)` printed nothing, swallowed as `io_done`. */
static const int eff_pay[EFF_N] = { 1, 2, 3, 2, 2, 1 };

/* WHICH EFFECT A VALUE IS.  An effect is a value of std/io.lin's datatype `_Io`, so it is six dispatch
   binders over its constructor's MARKER, `((\_c (d_i f1..fk)) ID)` -- the ID names the constructor, and the
   constructor is the code (they are declared in the codes' order).  A marker the reduction already fired
   leaves `(d_i f1..fk)`, and the head binder's place says the same thing.  The walk READS the body below the
   forced top, never demands it: forcing a payload here would evaluate work nothing asked for.  `hop` says
   whether the walk crosses fans (the effect's own copy is then checked when eff_open takes it apart). */
static int eff_code(Net *n, Port l, int hop) {
  if (!live(l) || n->tag[l.node] != LAM || l.port != 0) return -1;
  int bind[EFF_N];
  Port cur = l, body = (Port){-1, 0};
  for (int i = 0; i < EFF_N; i++) {
    if (!live(cur) || n->tag[cur.node] != LAM || cur.port != 0) return -1;
    bind[i] = cur.node;
    body = wire((Port){cur.node, 2});
    if (hop) body = net_dhop(n, body);
    cur = body;
  }
  if (!live(body) || n->tag[body.node] != APP || body.port != 1) return -1;
  Port fl = wire((Port){body.node, 0});
  if (hop) fl = net_dhop(n, fl);
  if (live(fl) && n->tag[fl.node] == LAM && fl.port == 0 && live(wire((Port){fl.node, 1})) &&
      n->tag[wire((Port){fl.node, 1}).node] == ERA) {
    const LinCtor *ci = lin_ctor_info(net_read_int(n, wire((Port){body.node, 2}), LIN_ENC_NUM));
    if (!ci || strcmp(ci->dt, "_Io") || ci->m != EFF_N || ci->i < 0 || ci->i >= EFF_N || ci->k != eff_pay[ci->i]) return -1;
    return ci->i;
  }
  int nargs = 0; Port hd = body;                    /* (the marker fired: the head binder says it) */
  while (live(hd) && n->tag[hd.node] == APP && hd.port == 1) { nargs++; hd = wire((Port){hd.node, 0}); if (hop) hd = net_dhop(n, hd); }
  if (!live(hd) || n->tag[hd.node] != LAM || hd.port != 1) return -1;
  for (int i = 0; i < EFF_N; i++) if (bind[i] == hd.node) return nargs == eff_pay[i] ? i : -1;
  return -1;
}
static int eff_dig(Net *n, Port p, int *code, Port pay[3], int *npay) {
  (void)pay;
  int c = eff_code(n, net_dup_hop(n, net_force_val(n, p)), 1);
  if (c < 0) return 0;
  *code = c; *npay = eff_pay[c];
  return 1;
}

/* A non-forcing "is this an effect?" test, for the continuation check below: the shape only. */
static int eff_shape(Net *n, Port p) {
  for (int step = 0; step < n->nn && p.node >= 0 && p.node < n->nn && !n->dead[p.node] && n->tag[p.node] == DUP; step++)
    p = p.port == 0 ? wire((Port){p.node, 1}) : wire((Port){p.node, 0});
  return eff_code(n, p, 0) >= 0;
}

/* The string encoding, built here because readback is who needs one (an input line, a command's
   output): a list (the core's list datatype) of character-code numerals, built as a source literal is. */
static Port net_alloc_string(Net *n, const char *s) {
  Scope sc = scope_nil();
  Port cur = net_alloc_list_nil(n);
  for (int64_t i = (int64_t)strlen(s) - 1; i >= 0; i--) {
    Port ch = net_alloc_scott(n, (unsigned char)s[i]);
    Port c_lam = net_alloc(n, LAM, sc), n_lam = net_alloc(n, LAM, sc);
    Port a1 = net_alloc(n, APP, sc), a2 = net_alloc(n, APP, sc);
    net_link(n, (Port){c_lam.node, 2}, (Port){n_lam.node, 0}, 0);
    net_link(n, (Port){a1.node, 0}, (Port){c_lam.node, 1}, 0); net_link(n, (Port){a1.node, 2}, ch, 0);
    net_link(n, (Port){a2.node, 0}, (Port){a1.node, 1}, 0); net_link(n, (Port){a2.node, 2}, cur, 0);
    net_link(n, (Port){n_lam.node, 2}, (Port){a2.node, 1}, 0);
    net_link(n, (Port){n_lam.node, 1}, net_alloc(n, ERA, sc), 0);
    cur = (Port){c_lam.node, 0};
  }
  return cur;
}

static void chomp(char *s) { size_t l = strlen(s); if (l > 0 && s[l - 1] == '\n') s[l - 1] = 0; }
/* What a source answers, read whole into a buffer that grows with it: input has no size the program must fit. */
typedef struct { char *s; size_t len, cap; } InBuf;
static void ib_add(InBuf *b, const char *p, size_t k) {
  if (b->len + k + 1 > b->cap) { while (b->len + k + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 256; b->s = realloc(b->s, b->cap); }
  memcpy(b->s + b->len, p, k); b->len += k; b->s[b->len] = 0;
}
static void read_stream(FILE *f, InBuf *b, int is_pipe) {
  if (!f) return;
  char chunk[BUFSIZ]; size_t nr;   /* (the stdio buffer's own size: a chunk, not a limit) */
  while ((nr = fread(chunk, 1, sizeof chunk, f)) > 0) ib_add(b, chunk, nr);
  if (b->s) chomp(b->s);
  if (is_pipe == 1) pclose(f); else if (!is_pipe) fclose(f);
}
static void read_stdin(InBuf *b) {                  /* one line */
  char *line = NULL; size_t cap = 0; ssize_t k = getline(&line, &cap, stdin);
  if (k > 0) { ib_add(b, line, (size_t)k); chomp(b->s); }
  free(line);
}

/* apply effect continuation `fn` to value `arg`, relink ROOT, and re-reduce: the single monadic step shared by every effect (print/read/wait/ffi) */
static void eff_apply(Net *n, Port fn, Port arg) {
  Port app = net_alloc(n, APP, scope_nil());
  net_link(n, (Port){app.node, 0}, fn, 1); net_link(n, (Port){app.node, 2}, arg, 1);
  net_link(n, (Port){0, 0}, (Port){app.node, 1}, 1);
}

/* TAKE THE EFFECT APART BY REDUCTION.  The shape walk above RECOGNISES an effect, but a walk cannot
   EXTRACT one that is shared: an effect a recursive function returns is reached through the fans of its
   instantiations, and a walk across a fan reads one copy (the first) whatever copy the program is at --
   measured: a loop of `io_print`s printed its first message and then re-read that same effect forever.
   So the effect is APPLIED to a decoder, `\c.\a.\b.\d.<hole>`, and the reducer performs exactly the
   copying the program's own reduction would: the code and the payloads arrive on HOLDERS, ROOT nodes
   (which never form a redex, net.c), and a two-payload effect leaves the decoder's last lambda unapplied
   where a three-payload one consumes it.  The holders are this run's, reused by every effect it opens. */
/* BETWEEN TWO EFFECTS IS A SAFEPOINT.  The run is pinned (rb_run_io) because readback holds ports while
   it decodes, and a pinned net defers erasure and slot reuse -- for a program that is one effect that is
   nothing, but a loop of effects (a game's frames) then never reclaims what each step discards: measured,
   ~80 nodes kept per step and every step slower than the last.  Once an effect is consumed the runner holds
   no port but its holders (ROOT nodes, which nothing frees), so the reduction that follows runs unpinned. */
static void io_reduce(Net *n, int64_t step_limit) {
  int pins = n->pins;
  n->pins = 0;
  net_reduce(n, step_limit);
  n->pins = pins;
}
typedef struct { Net *n; int h[5]; } EffHold;
static EffHold eh;
static void eff_erase(Net *n, Port p) {             /* a consumed payload: the calculus's own eraser reclaims it */
  if (p.node < 0 || p.node >= n->nn || n->dead[p.node]) return;
  Port e = net_alloc(n, ERA, scope_nil());
  net_link(n, e, p, 1);
}
/* Payload i, as its holder sees it NOW: reading a payload forces it, and a force re-aims the wire (a shared
   payload is copied, net_force_val), so a port saved before the read can name a node the copy left behind. */
static Port eff_pay_now(Net *n, int i) { (void)n; return wire((Port){eh.h[i + 1], 0}); }
static int eff_open(Net *n, int64_t step_limit, int *code, Port pay[3], int *npay) {
  if (eh.n != n) { eh.n = n; for (int i = 0; i < 5; i++) eh.h[i] = net_alloc(n, ROOT, scope_nil()).node; }
  Scope sc = scope_nil();
  int c = *code, k = eff_pay[c];
  /* the effect is applied to six handlers: its own constructor's takes the fields onto the holders and
     answers the sentinel; the others are erasers, as the constructor erases them */
  Port val = wire((Port){0, 0}), head = (Port){-1, 0}, fnp = (Port){-1, 0};
  for (int i = 0; i < EFF_N; i++) {
    Port hnd;
    if (i == c) {
      Port lam[3];
      for (int j = 0; j < k; j++) lam[j] = net_alloc(n, LAM, sc);
      for (int j = 0; j < k; j++) {
        net_link(n, (Port){lam[j].node, 1}, (Port){eh.h[j + 1], 0}, 0);
        net_link(n, (Port){lam[j].node, 2}, j + 1 < k ? (Port){lam[j + 1].node, 0} : (Port){eh.h[4], 0}, 0);
      }
      hnd = (Port){lam[0].node, 0};
    } else hnd = net_alloc(n, ERA, sc);
    Port app = net_alloc(n, APP, sc);
    net_link(n, (Port){app.node, 2}, hnd, 0);
    if (i == 0) head = app; else net_link(n, (Port){app.node, 0}, fnp, 0);
    fnp = (Port){app.node, 1};
  }
  net_link(n, (Port){0, 0}, fnp, 0);
  net_link(n, (Port){head.node, 0}, val, 1);        /* (the head application is the redex) */
  net_reduce(n, step_limit);
  Port r = wire((Port){0, 0});
  if (r.node != eh.h[4]) return 0;
  for (int i = 0; i < k; i++) pay[i] = wire((Port){eh.h[i + 1], 0});
  *npay = k;
  return 1;
}

static int64_t swept_at;                          /* the live size after the loop's last sweep: it sweeps when that doubles */
static int *loops, nloops, cloops;                /* the holders of the running loops' steps, innermost last */
static void **loop_unit; static char *loop_tried;   /* ... and each one's compiled step (fn: lin_fn_step_compile), once tried */
/* THE STEP, COMPILED.  The fn driver compiles a loop's step once, as a unit from the state to the effect the turn
   ends with (std/drivers/fn.c, A LOOP'S STEP, COMPILED); a turn is then a call, and the net is not reduced at all.
   A step it does not compile -- or a turn it hands back -- is the copy below, as before. */
typedef void *(*StepCompile)(Net *, int, Port);
typedef int (*StepRun)(Net *, void *, Port, Port *);
#ifdef LIN_STATIC
extern void *lin_fn_step_compile(Net *, int, Port); extern int lin_fn_step_run(Net *, void *, Port, Port *);
static StepCompile step_compile(void) { return lin_fn_step_compile; }
static StepRun step_run(void) { return lin_fn_step_run; }
#else
static StepCompile step_compile(void) {
  static int tried; static StepCompile f;
  if (!tried) { tried = 1; f = (StepCompile)dlsym(RTLD_DEFAULT, "lin_fn_step_compile"); if (!f && lin_driver_load("fn")) f = (StepCompile)dlsym(RTLD_DEFAULT, "lin_fn_step_compile"); }
  return f;
}
static StepRun step_run(void) {
  static int tried; static StepRun f;
  if (!tried) { tried = 1; f = (StepRun)dlsym(RTLD_DEFAULT, "lin_fn_step_run"); }
  return f;
}
#endif

/* A TURN IS A FRESH INSTANCE OF THE STEP.  The turn is made the way a compiled call instantiates a function:
   the step's net is copied, node for node, and the copy is applied to the state.  That is what a duplication of
   the step would build once it had finished propagating (a copied fan keeps its label, as a commuted one does),
   but built at once: a LAZY copy leaves the turn's body behind fans of its own until each application in it
   fires, and the turn's operands -- a frame, a message -- are then reachable only ACROSS those fans, where a
   reader cannot tell one copy from the other (measured: the loop's state read as the copy it came from, or not
   at all).  The copy takes everything wired to the step -- what it shares with the rest of the net through fans
   comes along, as structure nothing will ask for again -- unless that reaches a holder: then it stops at the
   step's SHARES (a fan entered at an auxiliary port).  A share of something the step USES (a definition, a
   value) gives the copy a share of its own, a fresh fan.  A share the step FEEDS (the argument or body of an
   application or abstraction still waiting) is not copied at all: what the step puts into it may be the step's
   own VARIABLE, which the copy binds to a state of its own, and an eraser on the copy's side leaves the
   application waiting for the original's variable, which nothing ever binds (measured: a loop whose state was
   a vector, on the net, printed a stuck term -- forcing the state split operators in the trie code the step
   shares with it, and the step fed those through the splits' fans).  The turn is then the lazy copy below,
   the calculus's own duplication, which is right whatever the step shares.  A wire to a node already gone
   (left by a rewrite that discarded what it led to) is neither: the copy's end gets an eraser, and it no longer
   costs the turn its closed copy (measured: one such wire made every turn of a loop share its step's
   constants through fans, and the fans tangled the state with the step).  Returns the copy's root port,
   or {-1} when the step is gone. */
static int *cp_map, *cp_list; static size_t cp_cap;
static int node_arity(const Net *n, int i) { int t = n->tag[i]; return t == ERA || t == ROOT ? 1 : 3; }
/* a share the step FEEDS: the fans' principals lead to the argument or body port of an application or abstraction */
static int share_fed(const Net *n, Port x) {
  for (int k = 0; k < n->nn && x.node >= 0 && x.node < n->nn && !n->dead[x.node] && n->tag[x.node] == DUP && x.port != 0; k++)
    x = n->wire[x.node * 3];
  return x.node >= 0 && x.node < n->nn && !n->dead[x.node] && x.port == 2 && (n->tag[x.node] == APP || n->tag[x.node] == LAM);
}
static Port copy_closed(Net *n, int holder) {
  Port top = wire((Port){holder, 0});
  if (top.node < 0 || top.node >= n->nn || n->dead[top.node]) return (Port){-1, 0};
  if (cp_cap < (size_t)n->nn) {
    size_t old = cp_cap; cp_cap = (size_t)n->nn * 2;
    cp_map = realloc(cp_map, cp_cap * sizeof *cp_map); cp_list = realloc(cp_list, cp_cap * sizeof *cp_list);
    for (size_t i = old; i < cp_cap; i++) cp_map[i] = -1;
  }
  size_t m = 0; int closed = 0;
  for (int edges = 0; edges < 2 && !closed; edges++) {      /* first all of it; then up to the shares */
    for (size_t k = 0; k < m; k++) cp_map[cp_list[k]] = -1;
    m = 0; closed = 1;
    cp_list[m++] = top.node; cp_map[top.node] = -2;        /* (-2: in the set, not copied yet) */
    for (size_t k = 0; k < m && closed; k++) {
      int i = cp_list[k];
      for (int p = 0; p < node_arity(n, i); p++) {
        Port w = n->wire[i * 3 + p];
        if (w.node == holder) continue;                       /* (the holder: what the copy hangs from) */
        if (w.node < 0 || w.node >= n->nn || n->dead[w.node]) continue;   /* (a wire to nothing: the copy's gets an eraser) */
        if (n->tag[w.node] == ROOT) { closed = 0; break; }
        if (edges && n->tag[w.node] == DUP && w.port != 0) {     /* (a share: below -- unless the step feeds it) */
          if (share_fed(n, w)) { closed = 0; break; }
          continue;
        }
        if (cp_map[w.node] == -1) { cp_map[w.node] = -2; cp_list[m++] = w.node; }
      }
    }
  }
  Port res = {-1, 0};
  if (closed) {
    for (size_t k = 0; k < m; k++) { int i = cp_list[k]; cp_map[i] = net_alloc(n, n->tag[i], n->scope[i]).node; }
    for (size_t k = 0; k < m; k++) {
      int i = cp_list[k];
      for (int p = 0; p < node_arity(n, i); p++) {
        Port w = n->wire[i * 3 + p];
        if (w.node == holder) continue;
        if (w.node < 0 || w.node >= n->nn || n->dead[w.node]) { net_link(n, (Port){cp_map[i], p}, net_alloc(n, ERA, scope_nil()), 1); continue; }
        if (cp_map[w.node] == -1) {                           /* a share the copy did not take in */
          Port d = net_alloc(n, DUP, net_fresh_label(n));    /* (used: a share of the copy's own) */
          net_link(n, (Port){d.node, 0}, w, 1);
          net_link(n, (Port){d.node, 1}, (Port){i, p}, 1);
          net_link(n, (Port){d.node, 2}, (Port){cp_map[i], p}, 1);
        } else if (i < w.node || (i == w.node && p < w.port))  /* (each inside wire once) */
          net_link(n, (Port){cp_map[i], p}, (Port){cp_map[w.node], w.port}, 1);
      }
    }
    res = (Port){cp_map[top.node], top.port};
  }
  for (size_t k = 0; k < m; k++) cp_map[cp_list[k]] = -1;
  if (cp_cap < (size_t)n->nn) { size_t old = cp_cap; cp_cap = (size_t)n->nn * 2;   /* (the copy grew the net) */
    cp_map = realloc(cp_map, cp_cap * sizeof *cp_map); cp_list = realloc(cp_list, cp_cap * sizeof *cp_list);
    for (size_t i = old; i < cp_cap; i++) cp_map[i] = -1; }
  return res;
}
/* A LOOP'S STATE IS FORCED TO DATA (net_force_data, src/io.c).  Under needed order a part of the state that no turn
   looks at is never evaluated, so it grows by one suspended step per turn -- measured, a list of 40 numbers advanced
   each turn and never read kept 186 nodes per turn, without end.  A loop's state is what the program carries on
   with, so before the next turn it is evaluated as data -- a pure foreign call in it included (a float the program
   parsed from a literal, `(float "8.5")`): its number, not the call, is what the turn reads (lin.h, lin_data_fold). */
static int data_fold(Net *n, Port use) {
  Port p = net_dhop(n, wire(use)), a1, argp;
  if (!live(p) || !net_ffi_header(n, (Port){p.node, 0}, &a1, &argp) || !live(a1) || a1.port != 1 || n->tag[a1.node] != APP) return 0;
  const char *fn;
  if (net_read_string_arena(n, wire((Port){a1.node, 2}), LIN_ENC_NUM, &fn) <= 0 || !ffi_row_pure(fn) || !strcmp(fn, "lin_streq")) return 0;
  Val fv = run_ffi(n, p);
  if (fv.kind != 1 && fv.kind != 4) return 0;             /* (a number, or a float's bits: both numerals) */
  Port old = wire(use);
  net_link(n, use, net_alloc_scott(n, fv.iv), 1);
  eff_erase(n, old);
  return 1;
}
static void force_data(Net *n, Port use) { lin_data_fold = data_fold; net_force_data(n, use, 0); }
static int64_t run_io_body(Net *n, int64_t step_limit) {
  N = n;
  int did_io = 0;
  static Net *loops_net;                             /* (the loops are this net's: a resumed run keeps them, another net starts afresh) */
  if (loops_net != n) { loops_net = n; nloops = 0; lin_io_looping = 0; swept_at = 0; }
  int k_pending = 0;                                 /* a print's continuation went in unapplied (below) */
  for (;;) {
    Port r = net_dup_hop(n, net_force_val(n, wire((Port){0, 0})));  /* an effect is only visible once reached */
    int code; Port pay[3]; int npay;
    if (!eff_dig(n, r, &code, pay, &npay)) {
      /* A CONTINUATION REACHED THROUGH A FAN.  A print's continuation is applied to a unit when it is a function and
         not an effect, but the test is of its shape where it stands, and a recursion's continuation stands behind
         the fans of the recursion's copies: it went in as it was, and reduced to the function it is.  Measured:
         `(io_print (str_of_num i) (\_ (loop (add i 1))))` printed 0 and ended the program, which said nothing. */
      if (k_pending && live(r) && n->tag[r.node] == LAM && r.port == 0) {
        k_pending = 0;
        eff_apply(n, wire((Port){0, 0}), net_alloc_scott(n, 0));
        io_reduce(n, step_limit);
        continue;
      }
      break;
    }
    k_pending = 0;
    if (!eff_open(n, step_limit, &code, pay, &npay)) break;

    if (code == EFF_DONE) { for (int i = 0; i < npay; i++) eff_erase(n, eff_pay_now(n, i)); nloops = 0; lin_io_looping = 0; return 1; }
    if (code == EFF_PRINT || code == EFF_WRITE) {
      FILE *out_fp = stdout;
      Port msg_p, next_p;
      if (code == EFF_WRITE) {                          /* `io_write_to dst msg next`: dst 2 = stderr */
        int64_t dst = net_read_int(n, pay[0], LIN_ENC_NUM);
        if (dst == 2) out_fp = stderr;
        msg_p = pay[1]; next_p = pay[2];
      } else { msg_p = pay[0]; next_p = pay[1]; }
      if (!net_try_ffi(n, msg_p)) {
        Val mv = value_any(n, msg_p);
        /* A message the structure does not determine -- `(io_print (not false) ...)` hands over the
           bare terminal, which is the numeral zero, TRUE and nil at once -- is written as the NET IT
           IS, exactly as the top-level readback writes one.  There is no expectation to decode it
           with: an effect payload carries no domain (the `_eff` encoding states a payload COUNT and
           nothing else, std/io.lin), and the reader that used to resolve this read it off the node's
           carrier name, which is the thing this net no longer has.  Guessing a domain would be the
           name-sniffing the design removed; `?` was not an answer at all. */
        if (!render_val(out_fp, mv)) print_struct(out_fp, msg_p, -1);
      }
      fflush(out_fp);
      eff_erase(n, eff_pay_now(n, code == EFF_WRITE));   /* (printed: the message is consumed) */
      if (code == EFF_WRITE) eff_erase(n, eff_pay_now(n, 0));
      /* The continuation is applied to a unit value unless it IS already an effect (a monadic
         chain): an effect value is what the program returns, so it must not be applied to one. */
      next_p = eff_pay_now(n, code == EFF_WRITE ? 2 : 1);
      if (live(next_p) && n->tag[next_p.node] == LAM && !eff_shape(n, next_p))
        eff_apply(n, next_p, net_alloc_scott(n, 0));
      else { net_link(n, (Port){0, 0}, next_p, 1); k_pending = 1; }
      io_reduce(n, step_limit);
      did_io = 1;
      continue;
    }
    /* EFF_LOOP / EFF_NEXT: `io_loop s step` runs `step s`, and an `io_next s2` it ends with runs `step s2`.
       THE RUNNER HOLDS `step` AND HANDS EACH TURN A COPY OF IT (a fan of a fresh label: aux 1 is this turn's,
       aux 2 goes back to the holder).  That is the point of the effect: a loop written as a recursive
       function shares its body with its own next call (the recursion's template), so what a turn computes --
       the operands of a call to the world -- sits behind superpositions that only that recursion could
       resolve, and a call that observes the world cannot be folded inside the reduction to resolve them.
       Copied from outside, a turn's body is an ordinary copy: its values read as values. */
    if (code == EFF_LOOP || code == EFF_NEXT) {
      Port s_p = eff_pay_now(n, 0);
      if (code == EFF_LOOP) {
        if (nloops == cloops) { cloops = cloops ? cloops * 2 : 4; loops = realloc(loops, sizeof *loops * (size_t)cloops);
          loop_unit = realloc(loop_unit, sizeof *loop_unit * (size_t)cloops); loop_tried = realloc(loop_tried, (size_t)cloops); }
        loop_unit[nloops] = NULL; loop_tried[nloops] = 0;
        Port h = net_alloc(n, ROOT, scope_nil());
        net_link(n, (Port){h.node, 0}, eff_pay_now(n, 1), 0);
        loops[nloops++] = h.node;
        lin_io_looping = 1;
      } else {
        if (nloops == 0) { eff_erase(n, s_p); break; }   /* (`io_next` outside any loop: nothing to continue) */
      }
      force_data(n, (Port){eh.h[1], 0});                  /* (the state, as data: see above) */
      {                                                    /* (a safepoint: the runner holds only its holders) */
        int64_t live = (int64_t)n->nn - n->nfree;
        if (live > 2 * swept_at) { int pins = n->pins; n->pins = 0; net_sweep(n); n->pins = pins; swept_at = (int64_t)n->nn - n->nfree; }
      }
      {                                                    /* the compiled step, when there is one */
        int li = nloops - 1;
        if (!loop_tried[li]) { loop_tried[li] = 1; StepCompile sc = step_compile(); if (sc) loop_unit[li] = sc(n, loops[li], eff_pay_now(n, 0)); }
        Port ev; StepRun sr = step_run();
        if (loop_unit[li] && sr && sr(n, loop_unit[li], eff_pay_now(n, 0), &ev)) {
          eff_erase(n, eff_pay_now(n, 0));                /* (read in: the turn's state is consumed) */
          net_link(n, (Port){0, 0}, ev, 1);
          io_reduce(n, step_limit); did_io = 1;           /* (unpinned: what the turn discarded is reclaimed) */
          if (lin_io_yield) { lin_io_yield = 0; return LIN_IO_SUSPENDED; }   /* (a turn that waited: its call may hand the host its turn) */
          continue;
        }
      }
      net_reify_data(n, (Port){eh.h[1], 0});              /* (... and as data of its own: net_reify_data, src/io.c) */
      s_p = eff_pay_now(n, 0);
      int h = loops[nloops - 1];
      Port app = net_alloc(n, APP, scope_nil());
      Port inst = copy_closed(n, h);
      net_link(n, (Port){app.node, 2}, s_p, 0);
      net_link(n, (Port){0, 0}, (Port){app.node, 1}, 0);
      if (inst.node >= 0) net_link(n, (Port){app.node, 0}, inst, 1);
      else {                                                   /* (not closed: a lazy copy, with a fan of its own) */
        Port f = wire((Port){h, 0});
        Port d = net_alloc(n, DUP, net_fresh_label(n));
        net_link(n, (Port){d.node, 2}, (Port){h, 0}, 0);
        net_link(n, (Port){app.node, 0}, (Port){d.node, 1}, 0);
        net_link(n, (Port){d.node, 0}, f, 1);
      }
      io_reduce(n, step_limit); did_io = 1;
      continue;
    }
    /* EFF_WAIT: `io_wait src cb`.  The source may be a descriptor, a command, a file, a timer or an
       FFI result, and the answer is handed to the continuation -- as a bool, a number or a string,
       whichever the source produced. */
    {
      Port src_p = pay[0], cb = pay[1];
      InBuf ib = { NULL, 0, 0 }; ib_add(&ib, "", 0);
      int64_t res_int = -1; int is_int = 0;
      /* the runner OBSERVES the source, so it forces it: under needed order nothing else had a reason to */
      if (src_p.node >= 0) src_p = net_force_val(n, src_p);
      lin_fan_follow_begin();                               /* (a call's operands are its own copy's: follow it) */
      Val fv = (src_p.node >= 0) ? run_ffi(n, src_p) : (Val){0};
      lin_fan_follow_end();
      /* A CALL THAT CANNOT BE MADE SAYS SO.  A closure whose operands do not read -- each is held by one copy of a
         recursion's body, and which copy this call is the runner cannot tell (src/io.c, WHEN COPY 1 IS NOT A GUESS)
         -- used to fall through to the descriptor read below, which answers nothing: the call was skipped and the
         program went on.  Measured: a game's development walls, a recursive list of l3.col_box calls, were never
         built, and its player walked through them.  The answer is still empty (a run does not stop on it), but
         the program is told, once per symbol. */
      if (!fv.kind && src_p.node >= 0 && !lin_build_depth && !lin_precompile_depth) {
        Port q = net_dhop(n, src_p), a1, argp; const char *fn;
        if (q.port == 0 && net_ffi_header(n, (Port){q.node, 0}, &a1, &argp) && a1.node >= 0 && a1.port == 1 &&
            n->tag[a1.node] == APP && net_read_string_arena(n, wire((Port){a1.node, 2}), LIN_ENC_NUM, &fn) > 0) {
          static char **warned; static size_t nwarned, cwarned;
          int seen = 0;
          for (size_t i = 0; i < nwarned; i++) if (!strcmp(warned[i], fn)) seen = 1;
          if (!seen) {
            if (nwarned == cwarned) { size_t c = cwarned ? cwarned * 2 : 4; char **w = realloc(warned, c * sizeof *w); if (w) { warned = w; cwarned = c; } }
            if (nwarned < cwarned) { char *d = strdup(fn); if (d) warned[nwarned++] = d; }
            fprintf(stderr, "lin: io_wait: the call to %s was not made: its operands did not read as values (one held by "
                            "each copy of a recursion?  io_loop state, or one list or array, reads as values)\n", fn);
          }
        }
      }
      if (fv.kind == 1) { res_int = fv.iv; is_int = 1; }
      else if (fv.kind == 3) is_int = 2;                      /* bool result */
      else if (fv.kind == 4) is_int = 3;                      /* float result (its bits) */
      else if (fv.kind == 2) ib_add(&ib, fv.sv, strlen(fv.sv));
      else if (src_p.node < 0) read_stdin(&ib);
      else {
        int64_t fd = net_read_int(n, src_p, LIN_ENC_NUM);
        if (fd == 0) read_stdin(&ib);
        else if (fd > 0) {                           /* what the descriptor has now (a short read ends it) */
          char chunk[BUFSIZ]; ssize_t nr;   /* (the stdio buffer's own size: a chunk, not a limit) */
          while ((nr = read((int)fd, chunk, sizeof chunk)) > 0) { ib_add(&ib, chunk, (size_t)nr); if ((size_t)nr < sizeof chunk) break; }
          chomp(ib.s);
        }
        else {
          const char *src;
          if (net_read_string_arena(n, src_p, LIN_ENC_NUM, &src) >= 0) {
            if (!strcmp(src, "stdin") || !strcmp(src, "0")) read_stdin(&ib);
            else if (!strcmp(src, "stdin:all")) read_stream(stdin, &ib, 2);   /* (all of it; stdin stays open) */
            else if (src[0] == '!' || !strncmp(src, "cmd:", 4)) read_stream(popen(src[0] == '!' ? src + 1 : src + 4, "r"), &ib, 1);
            else if (!strncmp(src, "sleep:", 6)) { res_int = strtoll(src + 6, NULL, 10); if (res_int > 0) usleep((useconds_t)(res_int * 1000)); is_int = 1; }
            else read_stream(fopen(!strncmp(src, "file:", 5) ? src + 5 : src, "r"), &ib, 0);
          }
        }
      }
      char *in_buf = ib.s;
      char *endptr = NULL;
      int64_t val = (!is_int && in_buf[0]) ? strtoll(in_buf, &endptr, 10) : -1;
      double fd_; memcpy(&fd_, &fv.iv, 8);
      Port arg = (is_int == 3) ? net_alloc_float(n, fd_) : (is_int == 2) ? net_alloc_bool(n, (int)fv.iv) : is_int ? net_alloc_scott(n, res_int) : (in_buf[0] && endptr && !*endptr && val >= 0) ? net_alloc_scott(n, val) : net_alloc_string(n, in_buf);
      free(ib.s);
      if (pay[0].node >= 0) eff_erase(n, eff_pay_now(n, 0));   /* (observed: the source is consumed) */
      cb = eff_pay_now(n, 1);
      eff_apply(n, cb, arg);
      io_reduce(n, step_limit); did_io = 1;
      if (lin_io_yield) { lin_io_yield = 0; return LIN_IO_SUSPENDED; }   /* the host's turn (lin.h) */
      continue;
    }
  }
  return did_io;
}

/* ---------------- value rendering, net printer ---------------- */

static unsigned char *vis_print = NULL;
static uint64_t *vis_fan = NULL;   /* the copy state of the visit in progress: the same node in another copy is not a cycle */
/* capacity of vis_print (and 3x for viz_txt).  Printing can ALLOCATE: node 0's
   LAM case calls net_read_int, whose readback peek asks the drivers to
   materialise a closure, and a driver does that with net_alloc_scott.  So
   `N->nn` grows while we print and the arrays must be indexed against the
   capacity they were allocated with, not against the current node count. */
static size_t vis_cap = 0;

/* Readback renders into a buffer so a shared (DAG) subterm is rendered ONCE and
   replayed from a memo on later visits; re-walking it was exponential in the number
   of sharing points (bench_combinators: 62 s of printing for 1.1 s of reduction). */
static char *ob_buf = NULL; static size_t ob_len, ob_cap;
static char **viz_txt = NULL;      /* memo: node*3+port -> rendered text */
static int *viz_depth = NULL;      /* ... and the binder depth it was rendered at (see pp_push) */
static uint64_t *viz_fan = NULL;   /* ... and the copies the walk was in (fan_hash: which copy a fan leaves by) */
static int64_t qmarks = 0;            /* '?' (unexpressible sharing / over-depth) marks emitted so far */
static int64_t dmarks = 0;            /* '_' marks emitted for a node the reduction DISCARDED */
static int64_t ymarks = 0;            /* recursions printed as written: a function with no finite normal form */

/* The binders currently being printed, innermost last.  An occurrence carries no name of its own --
   print_port renders it from the binder node its wire leads to -- and a net has no stored name to
   fall back on: a source binder name is not part of the net's MEANING (α-equivalent nets ARE one
   net).  The printer therefore GENERATES the name at render time from the binder DEPTH it
   introduces: a, b, ... z, a1, ... .  Depth is what a reader needs -- nested binders never collide,
   and two sibling binders may share a name because their scopes do not overlap -- and it is
   deterministic, so the same net always prints the same text. */
/* binder_name writes 'a' + d%26, then d/26 in decimal: an int's decimal is at most 3 chars per byte, which is what sizes the field */
static struct { int node; char printed[sizeof "a" + sizeof(int) * 3]; } *pp_stack;
static int pp_top = 0, pp_cap = 0;

static void binder_name(int depth, char *out, size_t outsz) {
  int d = depth < 0 ? 0 : depth;
  if (d < 26) snprintf(out, outsz, "%c", 'a' + d);
  else snprintf(out, outsz, "%c%d", 'a' + (d % 26), d / 26);
}
/* The binders below pp_floor are out of scope: a fixpoint's function is closed (recursion is a top-level definition's),
   so a variable of it that reaches one of them got there through a fan shared with the unfolded copy -- see
   print_written. */
static int pp_floor;
/* WHICH COPY THE WALK IS IN.  A fan copies lazily: a shared lambda's two copies meet their body through one fan, and
   its variable through another fan with the same label -- the pair the core's rule would annihilate.  A walk that
   entered the copy fan by copy i is in copy i, so where it meets a fan with that label from the shared side it leaves
   by i as well; always leaving by the first copy read the other copy's variable (inside `Y`, the outer function's,
   printed as `?`).  The stack is the copies entered, innermost last; a fan with no entry is left by its first copy,
   as before. */
typedef struct { Scope lab; int side; } FanIn;
static FanIn *fan_st; static int fan_top, fan_cap;
static int fan_side(Scope lab, int *at) {
  for (int i = fan_top - 1; i >= 0; i--) if (scope_eq(N, fan_st[i].lab, lab)) { *at = i; return fan_st[i].side; }
  *at = -1; return 1;
}
static void fan_push(Scope lab, int side) {
  if (fan_top == fan_cap) fan_st = realloc(fan_st, sizeof *fan_st * (size_t)(fan_cap = fan_cap ? fan_cap * 2 : 32));
  fan_st[fan_top++] = (FanIn){lab, side};
}
/* The walks that look past fans (fhop) change the stack as they go, so what is printed below a hop is printed in
   the state the hop left, and the caller's state is put back after: fan_save / fan_load around every hop whose
   subterm is printed, and around every walk that only asks (fix_head). */
typedef struct { FanIn *s; int n; } FanSnap;
static FanSnap fan_save(void) {
  FanSnap k = {NULL, fan_top};
  if (fan_top) { k.s = malloc(sizeof *k.s * (size_t)fan_top); memcpy(k.s, fan_st, sizeof *k.s * (size_t)fan_top); }
  return k;
}
static void fan_load(FanSnap *k) {
  if (k->n > fan_cap) fan_st = realloc(fan_st, sizeof *fan_st * (size_t)(fan_cap = k->n));
  if (k->n) memcpy(fan_st, k->s, sizeof *fan_st * (size_t)k->n);
  fan_top = k->n; free(k->s); k->s = NULL;
}
static Port fhop(Port p) {                         /* net_dup_hop, choosing each copy by the walk's own (above) */
  for (int64_t k = 0; k < N->nn; k++) {
    if (p.node <= 0 || p.node >= N->nn || N->dead[p.node] || N->tag[p.node] != DUP) return p;
    if (p.port != 0) { fan_push(N->scope[p.node], p.port); p = wire((Port){p.node, 0}); continue; }
    int at, side = fan_side(N->scope[p.node], &at);
    if (at >= 0) { memmove(fan_st + at, fan_st + at + 1, sizeof *fan_st * (size_t)(fan_top - at - 1)); fan_top--; }
    p = wire((Port){p.node, side});
  }
  return p;
}
static uint64_t fan_hash(void) {                   /* (what the print memo is keyed by besides the binder depth) */
  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < fan_top; i++) { h = (h ^ fan_st[i].lab) * 1099511628211ULL; h = (h ^ (uint64_t)fan_st[i].side) * 1099511628211ULL; }
  return h;
}
static const char *pp_lookup(int node) {
  for (int i = pp_top - 1; i >= pp_floor; i--) if (pp_stack[i].node == node) return pp_stack[i].printed;
  return NULL;
}
static const char *pp_push(int node) {
  if (pp_top >= pp_cap) pp_stack = realloc(pp_stack, (size_t)(pp_cap = pp_cap ? pp_cap * 2 : 32) * sizeof *pp_stack);
  pp_stack[pp_top].node = node;
  binder_name(pp_top, pp_stack[pp_top].printed, sizeof pp_stack[pp_top].printed);
  return pp_stack[pp_top++].printed;
}

static void ob_need(size_t k) {
  if (ob_len + k + 1 > ob_cap) {
    size_t c = ob_cap ? ob_cap : 256;
    while (c < ob_len + k + 1) c *= 2;
    ob_buf = realloc(ob_buf, c); ob_cap = c;
  }
}
static void ob_putc(int c) { ob_need(1); ob_buf[ob_len++] = (char)c; }
static void ob_puts(const char *s) { size_t k = strlen(s); ob_need(k); memcpy(ob_buf + ob_len, s, k); ob_len += k; }
static void ob_printf(const char *f, ...) {
  char tmp[128]; va_list ap; va_start(ap, f);
  int k = vsnprintf(tmp, sizeof tmp, f, ap); va_end(ap);
  if (k > 0) ob_puts(tmp);
}
/* A FORCE ON ENTRY IS NOT PART OF THE VALUE.  A recursion that needs a number on every path forces it as each call
   begins (src/main.c, NEEDED ARGUMENTS, FORCED ON ENTRY): its body becomes `(if (eq x 0) (\u u) (\u u)) body`.
   Under a binder that number is a variable, the test cannot decide, and the print showed the force, once per call
   it unfolded.  For either answer of the test the application IS the body, so the body is what is printed: the
   text just written from `at` is checked for exactly `((((eq X 0) (\v v)) (\v v)) Y)`, and becomes `Y`. */
static size_t ob_group(size_t i) {                 /* the end of the balanced text starting at i, or 0 */
  if (i >= ob_len) return 0;
  if (ob_buf[i] != '(') {                          /* an atom: up to a space or a close */
    while (i < ob_len && ob_buf[i] != ' ' && ob_buf[i] != ')' && ob_buf[i] != '(') i++;
    return i;
  }
  int d = 0;
  for (; i < ob_len; i++) {
    if (ob_buf[i] == '(') d++;
    else if (ob_buf[i] == ')' && --d == 0) return i + 1;
  }
  return 0;
}
static int ob_lit(size_t *i, const char *s) {
  size_t k = strlen(s);
  if (*i + k > ob_len || memcmp(ob_buf + *i, s, k)) return 0;
  *i += k; return 1;
}
static int ob_ident(size_t *i, size_t *b, size_t *n) {  /* a binder's name, its text at *b of length *n */
  *b = *i;
  while (*i < ob_len && ((ob_buf[*i] >= 'a' && ob_buf[*i] <= 'z') || (ob_buf[*i] >= '0' && ob_buf[*i] <= '9'))) (*i)++;
  *n = *i - *b; return *n > 0;
}
static int ob_id_fn(size_t *i) {                        /* `(\v v)` */
  size_t b, n, b2, n2;
  return ob_lit(i, "(\\") && ob_ident(i, &b, &n) && ob_lit(i, " ") && ob_ident(i, &b2, &n2) && n == n2 &&
         !memcmp(ob_buf + b, ob_buf + b2, n) && ob_lit(i, ")");
}
static void elide_force(size_t at) {
  size_t i = at, x, y, ye;
  if (!ob_lit(&i, "((((eq ")) return;
  x = i; if (!(i = ob_group(x)) || i == x) return;
  if (!ob_lit(&i, " 0) ") || !ob_id_fn(&i) || !ob_lit(&i, ") ") || !ob_id_fn(&i) || !ob_lit(&i, ") ")) return;
  y = i; if (!(ye = ob_group(y)) || ye + 1 != ob_len || ob_buf[ye] != ')') return;
  memmove(ob_buf + at, ob_buf + y, ye - y); ob_len = at + (ye - y);
}
/* render a decoded value into the output buffer; 1 when it rendered */
static int ob_val(Val v) {
  if (v.kind == 1) ob_printf("%" PRId64 "", v.iv);
  else if (v.kind == 2) { ob_putc('"'); ob_puts(v.sv); ob_putc('"'); }
  else if (v.kind == 3) ob_puts(v.iv ? "true" : "false");
  else if (v.kind == 4) { double d; memcpy(&d, &v.iv, 8); ob_printf("%g", d); }
  else return 0;
  return 1;
}

/* Render a port representation into the output buffer.

   `dom` is the DOMAIN the position is expected to mean (-1 = the caller has none): the observed
   result's type at the root, and nothing below it -- a net does not type its own subterms, and
   inventing one is the guess this whole design refuses to make.  With no expectation, only the
   shapes ONE domain claims are decoded (value_any) and everything else prints as the net it is.

   SHARED NORMAL FORMS -- the marker below is not a bug to "fix" by unfolding.  Optimal sharing leaves
   normal forms that are not trees, and arriving back at a node already on the print stack emits `?`.
   The VALUE is unaffected (applying the knot gives the exact answer).  Unfolding was measured and is
   WRONG as well as costly: it under-counts on one fan branch and over-counts on re-entry, because a
   knot is genuinely recursive.  Readback prints the sharing and reports the marker on stderr so it can
   never pass for an answer. */
/* WHAT FORCING WOULD UNFOLD FOR EVER.  A function's value is its normal form, and the printer forces every position
   to reach it -- but under a binder an operator applied to the bound variable cannot fold, so it reduces to its
   pure meaning (std/num.lin, a recursion over the bits), and a recursive call on the variable unfolds again: the
   condition is stuck on the variable, both branches are printed, and the recursive one recurses.  The normal form
   is infinite; `band`, `(\x (add x 1))` or a recursive `f`, printed, never ended.
   So an application whose HEAD is an operator or the fixpoint combinator, and which MENTIONS A VARIABLE of a
   function being printed, is printed as it is written: the operator by its name, `(band a b)`, the fixpoint as
   `Y`, its arguments as anything else is.  A closed one is forced as before -- `(\f (f (add 1 2)))` prints 3. */
/* A CALL OF AN OPERATOR'S DEFINITION: `(add x 1)` is `((\\a.\\b.<add's _op application>) x 1)` until it is reduced -- or,
   as the compiler leaves it, the redexes nested, `((\\a.((\\b.<...>) 1)) x)`.  Followed down through every redex to
   the operator's application, recording which argument each lambda on the way binds: the application's node, or -1. */
typedef struct { int64_t *lam; Port *arg; FanSnap *st; int64_t n, cap; } OpBind;   /* (as long as the chain: op_free) */
static void op_free(OpBind *bd) {
  for (int64_t i = 0; i < bd->n; i++) free(bd->st[i].s);
  free(bd->lam); free(bd->arg); free(bd->st); bd->lam = NULL; bd->arg = NULL; bd->st = NULL; bd->n = bd->cap = 0;
}
/* Walked with fhop: each argument is kept with the copy state it hangs in (an operator's definition is shared by
   every call of it, and its binders are reached through the copy this call entered). */
static int64_t op_call(Port p, OpBind *bd) {
  bd->n = bd->cap = 0; bd->lam = NULL; bd->arg = NULL; bd->st = NULL;
  Port *args = NULL; FanSnap *ast = NULL; int64_t acap = 0, k = 0, r = -1;
  FanSnap top = fan_save();
  while (bd->n <= N->nn) {                      /* (each pass binds a lambda at least: the net's size bounds the chain) */
    Port q = fhop(p), first = q; k = 0;
    while (q.port == 1 && q.node > 0 && q.node < N->nn && !N->dead[q.node] && N->tag[q.node] == APP && k <= N->nn) {
      if (k == acap) { acap = acap ? acap * 2 : 8; args = realloc(args, sizeof *args * (size_t)acap); ast = realloc(ast, sizeof *ast * (size_t)acap); }
      args[k] = wire((Port){q.node, 2}); ast[k++] = fan_save(); q = fhop(wire((Port){q.node, 0}));
    }
    if (q.port != 0 || q.node <= 0 || q.node >= N->nn || N->dead[q.node] || N->tag[q.node] != LAM || !k) break;
    if (lin_pat_op_head(N, q, NULL)) {           /* reached: the operator's own application */
      if (bd->n && lin_pat_op_code(N, first.node) >= 0) r = first.node;
      break;
    }
    int ok = 1;
    for (int64_t i = k - 1; i >= 0; i--) {       /* the lambdas the arguments bind, outermost first */
      if (q.port != 0 || q.node <= 0 || q.node >= N->nn || N->dead[q.node] || N->tag[q.node] != LAM) { ok = 0; break; }
      if (bd->n == bd->cap) {
        bd->cap = bd->cap ? bd->cap * 2 : 8;
        bd->lam = realloc(bd->lam, sizeof *bd->lam * (size_t)bd->cap); bd->arg = realloc(bd->arg, sizeof *bd->arg * (size_t)bd->cap);
        bd->st = realloc(bd->st, sizeof *bd->st * (size_t)bd->cap);
      }
      bd->lam[bd->n] = q.node; bd->arg[bd->n] = args[i]; bd->st[bd->n++] = ast[i]; ast[i].s = NULL;
      p = wire((Port){q.node, 2});
      if (i) q = fhop(p);
    }
    for (int64_t i = 0; i < k; i++) { free(ast[i].s); ast[i].s = NULL; }
    k = 0;
    if (!ok) break;
  }
  for (int64_t i = 0; i < k; i++) free(ast[i].s);
  free(args); free(ast);
  if (r < 0) { op_free(bd); fan_load(&top); }
  else free(top.s);                              /* (found: the walk's state is the operator's -- the caller keeps it) */
  return r;
}
static int fix_head_walk(Port p, Port *app) {
  Port q = fhop(p);
  for (int64_t k = 0; k < N->nn; k++) {
    if (q.port != 1 || q.node <= 0 || q.node >= N->nn || N->dead[q.node] || N->tag[q.node] != APP) return 0;
    /* an operator's definition called (op_call), at any level of the spine -- `if` is `((c t) e)`, and reducing the
       call is the force this test exists to avoid */
    { OpBind bd; FanSnap k0 = fan_save(); if (op_call(q, &bd) >= 0) { op_free(&bd); free(k0.s); *app = q; return 3; } fan_load(&k0); }
    Port f = fhop(wire((Port){q.node, 0}));
    if (f.port == 0 && f.node > 0 && f.node < N->nn && !N->dead[f.node] && N->tag[f.node] == LAM) {
      if (lin_pat_op_head(N, f, NULL) && lin_pat_op_code(N, q.node) >= 0) { *app = q; return 1; }
      if (lin_pat_y(N, f.node)) { *app = q; return 2; }
      return 0;
    }
    q = f;
  }
  return 0;
}
static int fix_head(Port p, Port *app) {          /* the operator or fixpoint heading p's application spine, or 0 */
  FanSnap k = fan_save(); int r = fix_head_walk(p, app); fan_load(&k); return r;   /* (asks: the walk's state is put back) */
}
static unsigned char *om_seen; static size_t om_cap;
/* does the term at p name a binder on the print stack?  Walked DOWNWARD only -- into an application's function and
   argument, a lambda's body, a shared value through its fan -- so what encloses p is not mistaken for its part. */
static int mentions_stacked(Port p) {
  if (!pp_top) return 0;
  if (om_cap < (size_t)N->nn) { free(om_seen); om_cap = (size_t)N->nn * 2; om_seen = malloc(om_cap); }
  memset(om_seen, 0, (size_t)N->nn);
  Port *st = malloc(sizeof *st * 64); int sn = 0, sc = 64, hit = 0;
  st[sn++] = p;
  while (sn && !hit) {
    Port q = st[--sn];
    if (q.node <= 0 || q.node >= N->nn || N->dead[q.node] || (om_seen[q.node] >> q.port) & 1) continue;
    om_seen[q.node] |= (unsigned char)(1 << q.port);
    Port nx[2]; int nn = 0, t = N->tag[q.node];
    if (t == LAM && q.port == 1) { if (pp_lookup(q.node)) hit = 1; continue; }
    if (t == LAM && q.port == 0) nx[nn++] = wire((Port){q.node, 2});
    else if (t == APP && q.port == 1) { nx[nn++] = wire((Port){q.node, 0}); nx[nn++] = wire((Port){q.node, 2}); }
    else if (t == DUP && q.port != 0) nx[nn++] = wire((Port){q.node, 0});
    else if (t == DUP) { nx[nn++] = wire((Port){q.node, 1}); nx[nn++] = wire((Port){q.node, 2}); }
    for (int k = 0; k < nn; k++) { if (sn + 1 >= sc) st = realloc(st, sizeof *st * (size_t)(sc *= 2)); st[sn++] = nx[k]; }
  }
  free(st); return hit;
}
static void print_port(Port p, int depth, int dom);
static void print_written(Port app, int kind, int depth) {   /* an operator's or a fixpoint's application, as written */
  if (kind == 3) {   /* a call of an operator's definition: the operator, each operand the argument its binder names */
    FanSnap k0 = fan_save();
    OpBind bd; int64_t b = op_call(app, &bd);   /* (leaves the walk inside the definition, where its operands are) */
    const char *nm = lin_op_fn(lin_pat_op_code(N, b));
    if (nm && !strncmp(nm, "lin_", 4)) nm += 4;
    ob_putc('('); ob_puts(nm ? nm : "?");
    Port cur = lin_pat_op_args(N, b), x, rest;
    for (int64_t j = 0; j < N->nn && lin_pat_cell_at(N, cur, &x, &rest); j++) {
      FanSnap inside = fan_save();
      Port v = fhop(x), out = x; int64_t from = -1;
      for (int64_t r = 0, hit = 1; hit && r < bd.n; r++) {   /* (an argument can itself be a variable the chain binds) */
        hit = 0;
        for (int64_t i = 0; i < bd.n; i++) if (v.port == 1 && v.node == bd.lam[i]) {
          out = bd.arg[i]; from = i; FanSnap t = {NULL, bd.st[i].n};
          if (t.n) { t.s = malloc(sizeof *t.s * (size_t)t.n); memcpy(t.s, bd.st[i].s, sizeof *t.s * (size_t)t.n); }
          fan_load(&t); v = fhop(out); hit = 1; break;
        }
      }
      if (from >= 0) {                               /* the argument, in the state it hangs in */
        FanSnap t = {NULL, bd.st[from].n};
        if (t.n) { t.s = malloc(sizeof *t.s * (size_t)t.n); memcpy(t.s, bd.st[from].s, sizeof *t.s * (size_t)t.n); }
        fan_load(&t);
      } else { FanSnap t = fan_save(); fan_load(&inside); inside = t; }   /* (the definition's own operand, where it is) */
      ob_putc(' '); print_port(out, depth + 1, -1); cur = rest;
      fan_load(&inside);
    }
    ob_putc(')'); op_free(&bd); fan_load(&k0); return;
  }
  if (kind == 1) {
    const char *nm = lin_op_fn(lin_pat_op_code(N, app.node));
    if (nm && !strncmp(nm, "lin_", 4)) nm += 4;
    ob_putc('('); ob_puts(nm ? nm : "?");
    Port cur = lin_pat_op_args(N, app.node), x, rest;
    for (int64_t k = 0; k < N->nn && lin_pat_cell_at(N, cur, &x, &rest); k++) { ob_putc(' '); print_port(x, depth + 1, -1); cur = rest; }
    ob_putc(')'); return;
  }
  /* the spine down to the fixpoint: each application written, the combinator itself as `Y` (its own body has no
     normal form either) */
  FanSnap k0 = fan_save();
  Port f = fhop(wire((Port){app.node, 0}));
  ob_putc('(');
  if (f.port == 0 && N->tag[f.node] == LAM && lin_pat_y(N, f.node)) ob_putc('Y');
  else {
    fan_load(&k0); k0 = fan_save();
    Port inner; int k2 = fix_head(wire((Port){app.node, 0}), &inner);
    if (k2 == 2) { fhop(wire((Port){app.node, 0})); print_written(inner, 2, depth + 1); }   /* (in the state that reaches it) */
    else print_port(wire((Port){app.node, 0}), depth + 1, -1);
  }
  fan_load(&k0);
  int fl = pp_floor; pp_floor = pp_top;             /* (the function: closed) */
  ob_putc(' '); print_port(wire((Port){app.node, 2}), depth + 1, -1); ob_putc(')');
  pp_floor = fl;
}
/* p's spine down to the application fix_head found at its head, each application above it written as it is */
static void print_spine(Port p, Port app, int kind, int depth) {
  FanSnap k0 = fan_save();
  Port q = fhop(p);
  if (q.node == app.node || q.port != 1 || N->tag[q.node] != APP) { print_written(app, kind, depth); fan_load(&k0); return; }
  FanSnap here = fan_save();
  size_t at = ob_len;
  ob_putc('('); print_spine(wire((Port){q.node, 0}), app, kind, depth + 1); ob_putc(' ');
  fan_load(&here);
  print_port(wire((Port){q.node, 2}), depth + 1, -1); ob_putc(')'); elide_force(at);
  fan_load(&k0);
}
static void print_port_at(Port p, int depth, int dom);
static void print_port(Port p, int depth, int dom) {   /* a subterm, printed in the copy state it is reached in */
  FanSnap k = fan_save(); print_port_at(p, depth, dom); fan_load(&k);
}
static void print_port_at(Port p, int depth, int dom) {
  if (p.node < 0 || p.node >= N->nn) { ob_putc('?'); qmarks++; return; }
  { Port app; int k = fix_head(p, &app);
    /* an operator by its own call -- `if`'s branches can be open while its test is closed, and a closed test is decided
       -- but a fixpoint by the spine: `(Y F)` alone is closed, and unfolds for ever all the same */
    if (k && mentions_stacked(k == 2 ? p : app)) { if (k == 2) ymarks++; print_spine(p, app, k, depth); return; } }
  /* A BOX IS TRANSPARENT TO THE PRINTER, and it is unwrapped BEFORE the force: it states its payload's
     domain -- the whole point of choosing that encoding at AOT time -- so the payload is the value
     here, rendered with THAT domain, and one the domain does not hold is rendered as the value it is
     rather than as the box's own application. */
  int boxed = 0;
  { int bw; Port bpay;
    if (lin_pat_box(N, p, &bw, &bpay)) { p = bpay; boxed = 1; dom = bw == LIN_BOX_NUM ? DT_NUM : DT_BOOL; } }
  /* Everything the printer is about to render is observed, so it is forced first: under needed
     order a sub-term the program never demanded is still an unreduced thunk, and printing it as
     written would report the term instead of its value. */
  p = net_force_val(N, p);
  if (depth > N->nn || p.node < 0 || p.node >= N->nn) { ob_putc('?'); qmarks++; return; }
  /* ...and asked again of what the force reached: a decided `if` hands over its branch, which can be the call */
  { Port app; int k = fix_head(p, &app);
    if (k && mentions_stacked(k == 2 ? p : app)) { if (k == 2) ymarks++; print_spine(p, app, k, depth); return; } }
  if (N->dead[p.node]) { ob_putc('_'); dmarks++; return; }
  if (N->tag[p.node] == LAM && p.port == 1) {
    const char *nm = pp_lookup(p.node);
    /* An occurrence whose binder is not on the print stack: the shared net has no tree that binds
       it, which is the same thing the `?` mark says everywhere else. */
    if (nm) ob_puts(nm); else { ob_putc('?'); qmarks++; }
    return;
  }
  size_t key = (size_t)p.node * 3 + (size_t)p.port;
  int in_vis = (size_t)p.node < vis_cap, in_txt = key < vis_cap * 3;
  uint64_t fh = fan_hash();
  if (viz_txt && in_txt && !pp_floor && viz_txt[key] && viz_depth[key] == pp_top && viz_fan[key] == fh) { ob_puts(viz_txt[key]); return; }   /* in_txt: printing FORCES, which grows the net, so a key can outrun the table */
  if (vis_print && in_vis && vis_print[p.node] && vis_fan[p.node] == fh) { ob_putc('?'); qmarks++; return; }
  unsigned char vis_was = 0; uint64_t fan_was = 0;
  if (vis_print && in_vis) { vis_was = vis_print[p.node]; fan_was = vis_fan[p.node]; vis_print[p.node] = 1; vis_fan[p.node] = fh; }
  int64_t q0 = qmarks; size_t o0 = ob_len;
  switch (N->tag[p.node]) {
  case ROOT: print_port(wire(p), depth + 1, dom); break;
  case ERA: ob_putc('_'); break;
  case DUP:
    if (p.port != 0) {                                 /* into a copy: remembered for the fans of its label below */
      fan_push(N->scope[p.node], p.port);
      print_port(wire((Port){p.node, 0}), depth + 1, dom);
      fan_top--;
    } else {                                           /* out of the shared side: by the copy the walk is in */
      int at, side = fan_side(N->scope[p.node], &at);
      if (at < 0) { print_port(wire((Port){p.node, 1}), depth + 1, dom); break; }
      FanIn e = fan_st[at];                            /* (spent while below: the pair has met) */
      memmove(fan_st + at, fan_st + at + 1, sizeof *fan_st * (size_t)(fan_top - at - 1)); fan_top--;
      print_port(wire((Port){p.node, side}), depth + 1, dom);
      memmove(fan_st + at + 1, fan_st + at, sizeof *fan_st * (size_t)(fan_top - at)); fan_st[at] = e; fan_top++;
    }
    break;
  case APP:
    ob_putc('('); print_port(wire((Port){p.node, 0}), depth + 1, -1); ob_putc(' ');
    print_port(wire((Port){p.node, 2}), depth + 1, -1); ob_putc(')'); elide_force(o0); break;
  case LAM:
    if (p.port == 0) {
      /* AN `_FFI` CLOSURE'S VALUE IS WHAT DISPATCHING IT PRODUCES, and that is true of a closure
         NESTED in the term as much as of the observed result -- `print_body` already dispatches the
         result, and a tuple slot (`(v3y (vec3 0.0 (fmul 2.0 2.0) 0.0))`) went undecoded without this
         and printed as the closure it is written as.  The dig is pure and two wires deep on a port
         that turns out not to be a closure, so asking first costs nothing. */
      if (ob_val(run_ffi(N, p))) break;
      if (dom >= 0 && ob_val(decode(N, p, dom))) break;
      /* A stated domain that does not hold falls through to what the STRUCTURE determines.  A box's
         payload is the case that needs it: the driver chose the encoding, and if the read declines
         the payload is still whatever it is -- rendering it as the box's own application would be
         reporting the envelope instead of the letter. */
      if (dom == -1 || boxed) { if (ob_val(value_any(N, p))) break; }   /* (-2: a datatype's value -- not a numeral or a string) */
      ob_printf("(\\%s ", pp_push(p.node));
      print_port(wire((Port){p.node, 2}), depth + 1, -1); ob_putc(')'); pp_top--; break;
    }
    print_port(wire(p), depth + 1, dom); break;
  }
  if (vis_print && in_vis) { vis_print[p.node] = vis_was; vis_fan[p.node] = fan_was; }
  /* Memoise only context-free renders: a '?' on the way in means this text was shaped by an
     in-progress ancestor (a real cycle), so it must not be replayed -- and neither may a text
     whose binder names were generated for a DIFFERENT depth, which is why the depth is stored
     beside it (an α-name is a function of the scope the text lands in). */
  if (viz_txt && in_txt && !pp_floor && qmarks == q0) {   /* (not under a floor: what it may name is narrower there) */
    size_t k = ob_len - o0;
    char *t = malloc(k + 1);
    if (t) { memcpy(t, ob_buf + o0, k); t[k] = 0; viz_txt[key] = t; viz_depth[key] = pp_top; viz_fan[key] = fh; }
  }
}

/* Write the net at `r` -- as it is, sharing and all -- to `f`, through the one renderer.  The
   bookkeeping the walk needs (the sharing memo, the buffer) belongs to the RENDERER, not to the
   top-level readback, because `io_print` renders with it too. */
static void print_struct(FILE *f, Port r, int domain) {
  fan_top = 0; pp_floor = 0;
  vis_cap = (size_t)(N->nn + 1);
  vis_print = calloc(vis_cap, 1); vis_fan = calloc(vis_cap, sizeof *vis_fan);
  viz_txt = calloc(vis_cap * 3, sizeof *viz_txt);
  viz_depth = calloc(vis_cap * 3, sizeof *viz_depth);
  viz_fan = calloc(vis_cap * 3, sizeof *viz_fan);
  ob_len = 0; qmarks = 0; dmarks = 0; ymarks = 0;
  print_port(r, 0, domain);
  fwrite(ob_buf, 1, ob_len, f);
  fflush(f);
  if (viz_txt) { for (size_t i = 0; i < vis_cap * 3; i++) free(viz_txt[i]); free(viz_txt); viz_txt = NULL; }
  free(viz_depth); viz_depth = NULL; free(viz_fan); viz_fan = NULL;
  free(vis_print); vis_print = NULL; free(vis_fan); vis_fan = NULL; vis_cap = 0;
}

/* A DATATYPE'S VALUE, BY NAME.  A constructor states which it is (lin.h, the constructor registry): its body is
   `((\_c (d_i f1..fk)) ID)` under its m dispatch binders.  The spine is read WITHOUT forcing -- the marker is a
   redex under a lambda, and forcing there would reduce it away -- and each field is forced to its value and
   printed the same way: `(node leaf (node leaf leaf))`, not a lambda term.
   ALL OR NOTHING: a value whose markers were reduced away (a normal form), or whose field is reached only
   through a superposition the walk cannot resolve, is not guessed at -- the caller prints the term. */
static int ctor_fields(Net *n, Port p, FILE *f, int depth);
static int field_value(Net *n, Port p, FILE *f, int depth) {
  int64_t amb = lin_fan_ambiguous;
  Port v = net_dup_hop(n, net_force_val(n, p));
  if (lin_fan_ambiguous != amb) return 0;                       /* which copy is this field's?  not known here */
  if (v.node < 0 || v.node >= n->nn || n->dead[v.node] || n->tag[v.node] != LAM || v.port != 0) return 0;
  if (depth <= n->nn && ctor_fields(n, v, f, depth)) return 1;   /* (a walk of distinct nodes) */
  Val x = value_any(n, v);
  if (x.kind == 2) { fprintf(f, "\"%s\"", x.sv); return 1; }
  return x.kind && render_val(f, x);
}
static int ctor_fields(Net *n, Port p, FILE *f, int depth) {
  Port q = net_dhop(n, p);
  int m = 0;
  for (int i = 0; i < n->nn && live(q) && n->tag[q.node] == LAM && q.port == 0; i++) { m++; q = net_dhop(n, wire((Port){q.node, 2})); }
  if (!m || !live(q) || n->tag[q.node] != APP || q.port != 1) return 0;
  Port cl = net_dhop(n, wire((Port){q.node, 0}));
  if (!live(cl) || n->tag[cl.node] != LAM || cl.port != 0) return 0;
  Port bnd = wire((Port){cl.node, 1});                          /* the marker's binder is unused: an eraser, */
  for (int i = 0; i < n->nn && live(bnd) && n->tag[bnd.node] == DUP && bnd.port != 0; i++)
    bnd = wire((Port){bnd.node, 0});                            /* ...also through the fan copying it */
  if (!live(bnd) || n->tag[bnd.node] != ERA) return 0;
  int64_t id;
  if (!net_read_i64(n, wire((Port){q.node, 2}), &id)) return 0;
  const LinCtor *ci = lin_ctor_info(id);
  if (!ci || ci->m != m) return 0;
  Port x = net_dhop(n, wire((Port){cl.node, 2})), *fields = malloc(sizeof *fields * (size_t)(ci->k + 1));
  int nf = 0;
  while (nf < ci->k && live(x) && n->tag[x.node] == APP && x.port == 1) { fields[nf++] = wire((Port){x.node, 2}); x = net_dhop(n, wire((Port){x.node, 0})); }
  /* the head is a dispatch binder -- its own, or, in a value copied lazily, the fan superposing the copies'
     binders; WHICH one the marker's ID already says */
  int head_ok = live(x) && ((n->tag[x.node] == LAM && x.port == 1) || (n->tag[x.node] == DUP && x.port == 0));
  int ok = nf == ci->k && head_ok;
  const char *nm = strrchr(ci->name, '.'); nm = nm ? nm + 1 : ci->name;
  if (ok && !nf) fputs(nm, f);
  else if (ok) {
    fprintf(f, "(%s", nm);
    for (int j = nf - 1; j >= 0 && ok; j--) { fputc(' ', f); ok = field_value(n, fields[j], f, depth + 1); }
    fputc(')', f);
  }
  free(fields);
  return ok;
}
static int print_ctor(Net *n, Port p, FILE *out) {
  char *buf = NULL; size_t len = 0;
  FILE *f = open_memstream(&buf, &len);
  if (!f) return 0;
  int ok = ctor_fields(n, p, f, 0);
  fclose(f);
  if (ok) { fwrite(buf, 1, len, out); fflush(out); }
  free(buf);
  return ok;
}

/* A VALUE OF A DECLARED TYPE, BY THE TYPE.  The checker's descriptor of the result (lin.h: type_desc) says
   which datatype it is, and each constructor's declared field types say what its fields are, so the value is
   read layer by layer as that datatype -- `(scons 1 (scons 2 snil))` -- with no marker and no guess.  A field
   whose type was not declared (`?`) is printed the way an untyped value is. */
static const char *td_skip(const char *d) {
  switch (*d) {
  case 'N': case 'B': case 'F': case 'S': case '?': return d + 1;
  case 'L': return td_skip(d + 1);
  case 'P': { const char *e = strchr(d, ';'); return e ? e + 1 : d + strlen(d); }
  case 'D': { const char *q = strchr(d, '('); if (!q) return d + strlen(d); q++;
              while (*q && *q != ')') { const char *r = td_skip(q); if (r == q) return q; q = r; } return *q ? q + 1 : q; }
  default: return d;
  }
}
/* d with each P<j>; replaced by args[j] (an argument this datatype's own descriptor gave): malloc'd */
static char *td_subst(const char *d, const char *e, const char **args, const char **aend, int nargs) {
  size_t cap = (size_t)(e - d) + 1, len = 0; char *o = malloc(cap);
  for (const char *q = d; q < e; ) {
    const char *from = q, *to; const char *nx;
    if (*q == 'P') { int j = atoi(q + 1); nx = td_skip(q); if (j >= 0 && j < nargs) { from = args[j]; to = aend[j]; } else { from = "?"; to = from + 1; } }
    else { nx = q + 1; to = nx; }
    size_t l = (size_t)(to - from);
    while (len + l + 1 > cap) { cap *= 2; o = realloc(o, cap); }
    memcpy(o + len, from, l); len += l; q = nx;
  }
  o[len] = 0; return o;
}
static int print_typed(Net *n, Port p, const char *d, FILE *f, int depth);
static int print_num_list(Net *n, Port p, FILE *f);
/* A field whose type was not declared: its constructor's marker if it still has one, a numeral if it reads as
   one, a layer of the enclosing datatype (the usual undeclared field is the recursive one), else the term. */
static int print_untyped(Net *n, Port p, const char *parent, FILE *f, int depth) {
  Port v = net_dup_hop(n, net_force_val(n, p));
  { char *buf = NULL; size_t len = 0; FILE *g = open_memstream(&buf, &len); int ok = 0;   /* (all or nothing) */
    if (g) { ok = ctor_fields(n, v, g, depth); fclose(g); }
    if (ok) fwrite(buf, 1, len, f);
    free(buf);
    if (ok) return 1; }
  int64_t x;
  if (net_read_i64(n, v, &x)) { fprintf(f, "%" PRId64 "", x); return 1; }
  if (parent) {
    char *buf = NULL; size_t len = 0; FILE *g = open_memstream(&buf, &len); int ok = 0;
    if (g) { char *d = malloc(strlen(parent) + 4); sprintf(d, "D%s()", parent); ok = print_typed(n, v, d, g, depth + 1); free(d); fclose(g); }
    if (ok) fwrite(buf, 1, len, f);
    free(buf);
    if (ok) return 1;
  }
  print_struct(f, v, -1); return 1;
}
static int print_typed_in(Net *n, Port p, const char *d, FILE *f, int depth, const char *parent);
static int print_typed(Net *n, Port p, const char *d, FILE *f, int depth) { return print_typed_in(n, p, d, f, depth, NULL); }
static int print_typed_in(Net *n, Port p, const char *d, FILE *f, int depth, const char *parent) {
  if (depth > n->nn) return 0;                      /* (a walk of distinct layers) */
  int dom = *d == 'N' ? DT_NUM : *d == 'B' ? DT_BOOL : *d == 'F' ? DT_FLOAT : *d == 'S' ? DT_STR : -1;
  if (dom >= 0) {
    Val v = decode(n, p, dom);
    if (v.kind == 2) { fprintf(f, "\"%s\"", v.sv); return 1; }
    return render_val(f, v);
  }
  if (*d == 'L') {                                  /* a list: text when it spells some, else its elements */
    if (d[1] == 'N' || d[1] == '?') {
      if (print_num_list(n, p, f)) return 1;
      Val v = decode(n, p, DT_STR);
      if (v.kind == 2) { fprintf(f, "\"%s\"", v.sv); return 1; }
      if (d[1] == 'N') return 0;
    }
    Port cur = p; int k = 0, ok = 1;
    fputc('[', f);
    for (size_t step = 0; ok && step <= (size_t)n->nn; step++) {
      Port head, tail;
      if (!net_read_cell(n, cur, &head, &tail)) { ok = net_read_int(n, cur, LIN_ENC_STR) == 0; break; }
      if (k++) fputc(' ', f);
      ok = print_typed_in(n, head, d + 1, f, depth + 1, parent);
      cur = tail;
    }
    fputc(']', f);
    return ok;
  }
  if (*d != 'D') return print_untyped(n, p, parent, f, depth);
  const char *lp = strchr(d, '('); if (!lp) return 0;
  char *name = strndup(d + 1, (size_t)(lp - d - 1));
  const char **args = NULL, **aend = NULL; int nargs = 0;
  for (const char *q = lp + 1; *q && *q != ')'; ) { const char *r = td_skip(q); if (r == q) break;
    args = realloc(args, sizeof *args * (size_t)(nargs + 1)); aend = realloc(aend, sizeof *aend * (size_t)(nargs + 1));
    args[nargs] = q; aend[nargs] = r; nargs++; q = r; }
  int m = 0, kmax = 0;
  for (int64_t id = 1; lin_ctor_info(id); id++) { const LinCtor *c = lin_ctor_info(id); if (!strcmp(c->dt, name)) { m = c->m; if (c->k > kmax) kmax = c->k; } }
  const LinCtor *ci = NULL; int i = -1, k = -1, ok = 0;
  Port *fields = malloc(sizeof *fields * (size_t)(kmax + 1));
  if (m) k = net_read_scott(n, p, m, &i, fields, kmax);
  if (k >= 0) for (int64_t id = 1; lin_ctor_info(id); id++) { const LinCtor *c = lin_ctor_info(id); if (!strcmp(c->dt, name) && c->i == i && c->k == k) ci = c; }
  if (ci) {
    const char *nm = strrchr(ci->name, '.'); nm = nm ? nm + 1 : ci->name;
    ok = 1;
    if (!k) fputs(nm, f);
    else {
      fprintf(f, "(%s", nm);
      const char *fd = ci->fdesc ? ci->fdesc : "";
      for (int j = 0; j < k && ok; j++) {
        const char *fe = *fd ? td_skip(fd) : fd;
        char *sub = fe > fd ? td_subst(fd, fe, args, aend, nargs) : NULL;
        fputc(' ', f); ok = print_typed_in(n, fields[j], sub ? sub : "?", f, depth + 1, name);
        free(sub); fd = fe;
      }
      fputc(')', f);
    }
  }
  free(fields); free(args); free(aend); free(name);
  return ok;
}
static int print_by_type(Net *n, Port p, const char *d, FILE *out) {
  char *buf = NULL; size_t len = 0;
  FILE *f = open_memstream(&buf, &len);
  if (!f) return 0;
  int ok = print_typed(n, p, d, f, 0);
  fclose(f);
  if (ok) { fwrite(buf, 1, len, out); fflush(out); }
  free(buf);
  return ok;
}

/* A `list num` IS the string encoding, so the type cannot tell `"Hi"` from `(list3 10 20 30)`.  The elements can:
   a list whose numbers are all text (printable bytes, tab, newline) prints as the string it spells, any other
   list of numbers as the list it is -- `[10 20 30]` -- rather than as bytes no one typed.  0 = not a list of
   numbers (the caller decodes as before). */
static int print_num_list(Net *n, Port p, FILE *f) {
  int64_t *xs = NULL; size_t k = 0, cap = 0; int text = 1, ok = 0;
  Port cur = p;
  for (size_t step = 0; step <= (size_t)n->nn; step++) {
    Port head, tail;
    if (!net_read_cell(n, cur, &head, &tail)) { ok = k > 0 && net_read_int(n, cur, LIN_ENC_STR) == 0; break; }
    int64_t x; if (!net_read_i64(n, head, &x)) break;
    if (k == cap) xs = realloc(xs, sizeof *xs * (cap = cap ? cap * 2 : 16));
    xs[k++] = x;
    text &= (x >= 32 && x <= 255 && x != 127) || x == 9 || x == 10 || x == 13;
    cur = tail;
  }
  if (ok && !text) {
    fputc('[', f);
    for (size_t i = 0; i < k; i++) fprintf(f, i ? " %" PRId64 "" : "%" PRId64 "", xs[i]);
    fputc(']', f); fflush(f);
  }
  free(xs);
  return ok && !text;
}

static int print_body(Net *n, int domain) {
  N = n;
  Port r = net_dup_hop(n, net_force_val(n, wire((Port){0, 0})));   /* the result is observed here */
  if (r.node >= 0 && r.node < n->nn && n->tag[r.node] == LAM) {
    /* Observing an `_ffi` closure IS its effect, so it is dispatched first whatever the type says. */
    /* ...unless the type says what it is instead: a datatype's value or a list of known elements is data, and a
       cell holding a list is the same shape as an `_ffi` closure. */
    int typed_data = domain == LIN_DOM_DATA || (domain == DT_STR && lin_result_desc && lin_result_desc[0] == 'L' && lin_result_desc[1] != '?');
    if (!typed_data && render_val(OUT, run_ffi(n, r))) return 0;
    if (domain == LIN_DOM_DATA && lin_result_desc && print_by_type(n, r, lin_result_desc, OUT)) return 0;   /* by its type */
    if (domain == DT_STR && lin_result_desc && lin_result_desc[0] == 'L' && lin_result_desc[1] != 'N' && lin_result_desc[1] != '?'
        && print_by_type(n, r, lin_result_desc, OUT)) return 0;   /* a list of something else, by its elements' type */
    if (domain == DT_STR && print_num_list(n, r, OUT)) return 0;   /* a list of numbers that is not text */
    if ((domain < 0 || domain == LIN_DOM_DATA) && print_ctor(n, r, OUT)) return 0;   /* a datatype's value, by its constructors' names */
    if (domain == LIN_DOM_DATA) domain = -2;          /* (not a numeral or a string: the term, as it is) */
    else {
    /* The type is the expectation when there is one; without it only what the structure determines
       is decoded.  Either way a value that does not hold is written as the net it is. */
    Val v = domain >= 0 ? decode(n, r, domain) : value_any(n, r);
    if (v.kind == 2) { fprintf(OUT, "\"%s\"", v.sv); fflush(OUT); return 0; }
    if (render_val(OUT, v)) return 0;
    }
  }
  if (domain == LIN_DOM_DATA) domain = -2;
  print_struct(OUT, r, domain);
  /* Neither mark is an answer, and both used to be emitted silently with exit status 0.  They mean
     different things, so they are reported differently -- on STDERR, so a test that compares stdout
     (test/expect.sh) is unaffected, and so the value on stdout stays exactly what it was.
       '_' -- the readback walked into a node the reduction had already discarded.  That is a
              malformed normal form, not sharing: a live wire points at a dead node, so the result
              is NOT a value.  Reported as an error because it is one.
       '?' -- the walk re-entered a node on its own stack, or met a binder no printed scope binds.
              The value is still correct (forcing it with `count` or applying it gives the exact
              answer -- see test/optimality.py), but the kernel/shared form cannot be written as a
              tree, and readback prints the sharing rather than unfolding it on purpose: unfolding is
              the blow-up optimal reduction avoids.  Two different shared values can print the same
              text, so a '?'-bearing result must not be treated as an answer by anything downstream.
              See print_port for the decision. */
  if (dmarks) {
    fprintf(stderr, "lin: readback reached a node the reduction had discarded (%" PRId64 " mark(s)); "
                    "the result is not a value\n", dmarks);
    fflush(stderr);
  } else if (ymarks) {
    fprintf(stderr, "lin: note: the value is a function whose normal form is infinite (it recurses on its own "
                    "argument); the recursion is printed as written, Y for the fixpoint -- apply it to see what it computes%s\n",
            qmarks ? " (a `?` inside Y is a variable the recursion shares with the copy unfolded around it)" : "");
    fflush(stderr);
  } else if (qmarks) {
    fprintf(stderr, "lin: note: readback of a shared normal form (%" PRId64 " mark(s)); the value is "
                    "correct but the printed text is not unique -- force it with `count` or by "
                    "applying it\n", qmarks);
    fflush(stderr);
  }
  return 0;
}

/* ---- the driver's hooks ---------------------------------------------------------------- */

/* One value observed at `p`, as the DOMAIN the caller states: an `_ffi` closure is dispatched here,
   and the encoding readers answer everything else (a scalar is net structure, so decoding it is
   not a policy question).  A closure is dispatched at its PRINCIPAL port -- the port the header walk
   starts from -- because the port the value was reached by may be a bound-variable occurrence. */
static int rb_read_value(Net *n, void *st, Port p, int domain, Val *v) {
  (void)st;
  if (domain == DT_FFI || domain < 0) {
    /* A slot can still be an unreduced thunk: forcing it is what turns it into the closure whose
       value the caller is after, and this is readback -- the observer -- so demanding it is legal.
       A port names a POSITION as often as it names a term (a cell's head slot holds the port its
       term occupies), so the far end of the wire is tried too: one of the two IS the value. */
    Val r = run_ffi(n, net_force_val(n, p));
    if (!r.kind) {
      Port far = wire(net_force_val(n, p));
      if (far.node != p.node || far.port != p.port) r = run_ffi(n, far);
    }
    if (r.kind) { *v = r; return 1; }
  }
  Val d = domain >= 0 ? decode(n, p, domain) : value_any(n, p);
  if (!d.kind) return 0;
  *v = d;
  return 1;
}

/* Pinned for the whole walk: readback holds ports (its cursor, its recursion, its memo keys) across
   the forces it makes, and a reclaimed slot is REUSED, so a collection underneath it would silently
   re-point them. */
static int rb_print(Net *n, void *st, int domain) {
  (void)st;
  lin_pin(n);
  int rc = print_body(n, domain);
  lin_unpin(n);
  return rc;
}
static int64_t rb_run_io(Net *n, void *st, int64_t limit) {
  (void)st;
  lin_pin(n);
  eh.n = NULL;                                   /* (holders are this call's: a later net may reuse the address) */
  int64_t rc = run_io_body(n, limit);
  if (eh.n == n)                                 /* a holder nothing points at any more goes back to the pool */
    for (int i = 0; i < 5; i++) { Port w = n->wire[eh.h[i] * 3];
      if (w.node < 0 || w.node >= n->nn || n->dead[w.node] || n->wire[w.node * 3 + w.port].node != eh.h[i]) { n->tag[eh.h[i]] = ERA; net_drop(n, eh.h[i]); } }
  eh.n = NULL;
  lin_unpin(n);
  return rc;
}

LinDriver lin_readback_driver;
LIN_PLUGIN_INIT(readback) {
  static int registered = 0;
  if (registered) return;
  registered = 1;
  lin_driver_add(&lin_readback_driver);
}

LinDriver lin_readback_driver = {
  .magic = LIN_DRIVER_MAGIC, .abi = LIN_DRIVER_ABI, .net_size = (uint32_t)sizeof(Net),
  .size = (uint32_t)sizeof(LinDriver),
  .name = "readback", .description = "readback: value decode, printing and effect/FFI dispatch",
  .caps = LIN_CAP_PROVIDER, .priority = 0,
  .wants = LIN_WANT_READBACK,
  .read_value = rb_read_value, .print = rb_print, .run_io = rb_run_io,
};
