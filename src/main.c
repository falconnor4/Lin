#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "lin.h"
#include <stdlib.h>
#include <dlfcn.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>
#include <stdint.h>
#include <sys/resource.h>
#include <unistd.h>
#include <signal.h>
#ifdef _OPENMP
#include <omp.h>
static inline void set_omp_th(int t) { if (t > 0) omp_set_num_threads(t); }
#else
static inline void set_omp_th(int t) { (void)t; }
#endif

/* Past even that, it says what happened: the handler runs on a stack of its own (the one that ran out cannot). */
#ifdef __EMSCRIPTEN__
static void stack_watch(void) {}
#else
static char *stack_top; static size_t stack_room;
static void stack_fault(int sig, siginfo_t *si, void *ctx) {
  (void)ctx;
  char *at = si->si_addr;
  if (at < stack_top && (size_t)(stack_top - at) < stack_room + (1UL << 24)) {
    static const char msg[] = "Error: stack overflow: the program nests too deeply (a term or a recursion deeper than the stack; "
                              "`ulimit -Hs` caps it at most 1 GB)\n";
    if (write(2, msg, sizeof msg - 1) < 0) _exit(1);
    _exit(1);
  }
  signal(sig, SIG_DFL);                              /* (some other fault: take it as it was) */
}
static void stack_watch(void) {
  static char alt[1 << 16]; char here;
  struct rlimit rl;
  if (getrlimit(RLIMIT_STACK, &rl) || rl.rlim_cur == RLIM_INFINITY) return;
  stack_top = &here; stack_room = rl.rlim_cur;
  stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = stack_fault; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  if (!sigaltstack(&ss, NULL)) sigaction(SIGSEGV, &sa, NULL);
}
#endif
/* A DEEP PROGRAM NEEDS A DEEP STACK: the reader and every pass over a term recurse with its nesting, a list literal's
   included.  Raising the limit here is not enough on Linux -- the kernel fixes the room below the main stack at exec,
   from the limit then, so a process started under the usual 8 MB stops near 128 MB whatever it sets later (a bare
   segfault).  So it starts itself again, once, under the raised limit (which the new process already has: no loop). */
static void bump_stack(char **argv) {
  struct rlimit rl;
  if (getrlimit(RLIMIT_STACK, &rl)) return;
  rlim_t want = 1UL << 30;
  if (rl.rlim_max != RLIM_INFINITY && want > rl.rlim_max) want = rl.rlim_max;
  if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < want) {
    rl.rlim_cur = want;
    if (!setrlimit(RLIMIT_STACK, &rl)) {
#ifdef __linux__
      execv("/proc/self/exe", argv);                 /* (on failure, carry on with what there is) */
#else
      (void)argv;
#endif
    }
  }
}

Def *defs;
int ndefs = 0, defcap = 0;

static int64_t STEP_LIMIT = INT64_MAX;   /* no ceiling: the engine ALREADY stops when a wave fires nothing (the observed ports are in WHNF), so a budget never ended a reduction -- it only cut off the ones that needed more.  LIN_STEPS sets a watchdog; the message at the end reports it when one is set. */
/* Bounded so `lin build` cannot hang on a program that does not terminate at build
   time: the residual is then simply "what the compiler did not finish". */
static int bench_mode = 0;

const char *curr_ns = "";
static const char **open_ns; static int n_open_ns = 0, open_ns_cap = 0;

void set_namespace(const char *name) {
  curr_ns = (!name || !*name || !strcmp(name, "_") || !strcmp(name, "root")) ? "" : name;
}
void open_namespace(const char *name) {
  if (!name || !*name) return;
  for (int i = 0; i < n_open_ns; i++) if (!strcmp(open_ns[i], name)) return;
  if (n_open_ns == open_ns_cap) open_ns = realloc(open_ns, (size_t)(open_ns_cap = open_ns_cap ? open_ns_cap * 2 : 8) * sizeof *open_ns);
  open_ns[n_open_ns++] = name;
}
/* Definitions only ever append, and the latest of a name wins: an open-addressed index from the name to its
   latest definition, grown with the table (a prelude makes thousands of lookups; a scan per lookup was a third
   of startup). */
static int *def_ix; static size_t def_ixcap;
static int parse_std;                              /* the file being read is the standard library's (load_file) */
static size_t def_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull; return (size_t)h; }
static void def_index(int i) {
  if ((size_t)ndefs * 2 >= def_ixcap) {
    free(def_ix); def_ixcap = def_ixcap ? def_ixcap * 2 : 1024;
    while ((size_t)ndefs * 2 >= def_ixcap) def_ixcap *= 2;
    def_ix = malloc(def_ixcap * sizeof *def_ix);
    for (size_t k = 0; k < def_ixcap; k++) def_ix[k] = -1;
    for (int j = 0; j < ndefs; j++) if (j != i) def_index(j);   /* (in order: a later one replaces an earlier) */
  }
  for (size_t k = def_hash(defs[i].name) & (def_ixcap - 1);; k = (k + 1) & (def_ixcap - 1)) {
    if (def_ix[k] < 0 || !strcmp(defs[def_ix[k]].name, defs[i].name)) { def_ix[k] = i; return; }
  }
}
static Def *lookup_raw(const char *s) {
  if (!def_ixcap) return NULL;
  for (size_t k = def_hash(s) & (def_ixcap - 1); def_ix[k] >= 0; k = (k + 1) & (def_ixcap - 1))
    if (!strcmp(defs[def_ix[k]].name, s)) return &defs[def_ix[k]];
  return NULL;
}
/* `ns.name` for a LOOKUP: built in a scratch buffer, so a miss -- most of them -- allocates nothing (formatting and
   keeping a string per probe was a sixth of startup).  A hit's name is the definition's own. */
static const char *dotted(const char *ns, const char *name) {
  static char *buf; static size_t cap;
  size_t a = strlen(ns), b = strlen(name);
  if (a + b + 2 > cap) { cap = (a + b + 2) * 2; buf = realloc(buf, cap); }
  memcpy(buf, ns, a); buf[a] = '.'; memcpy(buf + a + 1, name, b + 1);
  return buf;
}
Def *def_find(const char *name) {
  Def *d;
  if (strchr(name, '.')) return lookup_raw(name);
  if (curr_ns[0] && (d = lookup_raw(dotted(curr_ns, name)))) return d;
  /* the program's own definition before an opened library namespace: `(open seq)` brings `seq.scons` in
     under its bare name, and must not take over a `scons` the program declared itself */
  if ((d = lookup_raw(name)) && d->prog) return d;
  for (int o = n_open_ns - 1; o >= 0; o--) {
    if ((d = lookup_raw(dotted(open_ns[o], name)))) return d;
  }
  return lookup_raw(name);
}

typedef struct { const char **names; int count, cap; } Guard;
static void guard_push(Guard *g, const char *name) {
  if (g->count >= g->cap) g->names = realloc(g->names, (size_t)(g->cap = g->cap ? g->cap * 2 : 64) * sizeof *g->names);
  g->names[g->count++] = name;
}
static int guard_has(Guard *g, const char *name) {
  for (int i = 0; i < g->count; i++) if (!strcmp(g->names[i], name)) return 1;
  return 0;
}

/* !=0 while def_precompile reduces an open body.  It is the core's one statement to drivers about precompilation:
   the operands here are free variables that never become concrete, so a driver must not fold (a baked closure
   would capture a stale value).  Which redexes that affects is the driver's business. */
int lin_precompile_depth = 0;
/* !=0 while the AOT build is partially evaluating the program.  Distinct from lin_precompile_depth
   (operands are free variables): this one says the reduction is happening at BUILD time, so nothing the
   program would OBSERVE at run time may be baked into the artifact -- a driver that folded a probe like
   (lin_folds)/(lin_folded) would freeze the build-time answer into the .line file for ever. */
int lin_build_depth = 0;

/* The one pipeline: a term becomes a reduced net the same way in every mode — expand defines,
   (AOT only) optimize, compile, (AOT only) offer the drivers their passes, run the core to the
   mode's limit.  `depth` raises the single build-time marker the reduction happens under.
   Returns steps run, or -1 if it did not compile. */
enum { DEPTH_RUN = 0, DEPTH_PRECOMPILE = 1, DEPTH_BUILD = 2 };
static const Scheme *build_sch;      /* the program's inferred type: what the AOT pass point is handed */
/* SHRINKING REDUCTIONS, before the term becomes a net.  `((\x B) A)` with x used at most once in B is
   B[x := A] (or just B): the term only gets smaller, and in an optimal evaluator no work moves -- a redex is
   shared across copies wherever it sits, so substituting under a lambda duplicates nothing.  What it buys is
   SIZE, and size is what the oracle pays for on every call: a recursive function's body is copied per call,
   and an inlined operator's operand list arrives as unreduced `_cl_cons` applications (each operator ~75
   nodes, copied every time).  The operator protocol's own binders (`_op`, `_k`) are left alone: their shape
   is what the fold drivers recognize (std/runtime/pattern.h).  Substitution renames a binder that would
   capture. */
/* Scoping as the compiler has it (compile.c, TLET): a lambda shadows its body; a `let` named like an
   ENCLOSING binder shadows only its body -- its value means the enclosing one -- and every name counted or
   renamed below is one an enclosing binder owns. */
/* how often x occurs free in t -- counted to 2: every question asked of it is "none, one, or more" */
static int shrink_count_to(const Term *t, const char *x, int lim) {   /* (stops at lim) */
  int c = 0;
  for (; t && c < lim; t = t->r) {                   /* (the right spine iteratively: argument lists are long there) */
    if (t->type == TVAR) return c + ((t->name == x) || !strcmp(t->name, x));
    if (t->type == TLAM && t->name && ((t->name == x) || !strcmp(t->name, x))) return c;          /* shadowed */
    if (t->type == TLET && t->name && !strcmp(t->name, x)) return c + shrink_count_to(t->l, x, lim - c);   /* value: ours */
    c += shrink_count_to(t->l, x, lim - c);
  }
  return c > lim ? lim : c;
}
static int shrink_count(const Term *t, const char *x) { return shrink_count_to(t, x, 2); }
/* EVERY BINDER COUNTED IN ONE WALK.  Asking "how often does x occur" of a body per redex re-walked the body per
   binder: an expanded program (every definition inlined at each use) has thousands of nested binders, and the
   questions were quadratic in its size (measured: examples/games/tictactoe.lin, 20 s, 87% of it here).  One walk
   with the binders in scope (a name maps to its innermost binder) counts them all, stored on the binder as
   `occ`.  Shrinking only ever lowers a count -- an argument used once moves, one used never is dropped, none is
   duplicated -- so a stored count is an upper bound, and an upper bound is safe: it can only keep a redex. */
static unsigned sp_hash(const char *s);
typedef struct { const char *nm; int top; } OccName;
typedef struct { Term *b; int prev; } OccBind;
static OccName *occ_nm; static size_t occ_cap, occ_n; static OccBind *occ_st; static int occ_sp, occ_stcap;
static OccName *occ_slot(const char *nm) {
  if ((occ_n + 1) * 2 > occ_cap) {
    OccName *o = occ_nm; size_t oc = occ_cap;
    occ_cap = occ_cap ? occ_cap * 2 : 256; occ_nm = calloc(occ_cap, sizeof *occ_nm); occ_n = 0;
    for (size_t i = 0; i < oc; i++) if (o[i].nm) { OccName *s2 = occ_slot(o[i].nm); s2->top = o[i].top; }
    free(o);
  }
  size_t j = sp_hash(nm) & (occ_cap - 1);
  while (occ_nm[j].nm && occ_nm[j].nm != nm && strcmp(occ_nm[j].nm, nm)) j = (j + 1) & (occ_cap - 1);
  if (!occ_nm[j].nm) { occ_nm[j].nm = nm; occ_nm[j].top = -1; occ_n++; }
  return &occ_nm[j];
}
static void occ_enter(Term *b) {                     /* b's name now means b (until occ_pop) */
  if (occ_sp == occ_stcap) occ_st = realloc(occ_st, (size_t)(occ_stcap = occ_stcap ? occ_stcap * 2 : 256) * sizeof *occ_st);
  OccName *s = occ_slot(b->name); occ_st[occ_sp] = (OccBind){b, s->top}; s->top = occ_sp++;
}
static void occ_pop(void) { OccBind *e = &occ_st[--occ_sp]; occ_slot(e->b->name)->top = e->prev; }
static Term *occ_binder(const char *nm) { int i = occ_slot(nm)->top; return i >= 0 ? occ_st[i].b : NULL; }
enum { OCC_MANY = 255 };                             /* (a count past what a byte holds: "many", never decremented) */
/* ...and it marks every subterm that names nothing outside itself (a list literal's rest, say).  Such a term holds
   no variable to substitute for and no free name a binder could capture, so shrinking need not look inside it: looking
   made a constant list quadratic in its length, every cell's beta walking all the cells after it.  Returns the
   outermost binder (its place on the stack) named from within: OCC_IN none, -1 a name no binder here owns. */
#define OCC_IN INT_MAX
static int occ_walk(Term *t) {
  if (!t) return OCC_IN;
  int lo = OCC_IN, depth = occ_sp;
  if (t->type == TVAR) {
    if (!t->name[0]) return OCC_IN;
    int i = occ_slot(t->name)->top;
    if (i >= 0 && occ_st[i].b->occ < OCC_MANY) occ_st[i].b->occ++;
    t->closed = 0; return i;
  }
  if (t->type == TLAM && t->name[0]) { t->occ = 1; occ_enter(t); lo = occ_walk(t->l); occ_pop(); if (lo >= depth) lo = OCC_IN; }
  else {
    lo = occ_walk(t->l);                             /* (a let's value means the enclosing names) */
    int named = t->type == TLET && t->name[0], r;
    if (named) { t->occ = 1; occ_enter(t); }
    r = occ_walk(t->r);
    if (named) { occ_pop(); if (r >= depth) r = OCC_IN; }
    if (r < lo) lo = r;
  }
  t->closed = lo == OCC_IN; return lo;
}
/* A term shrinking DROPS (an argument nobody uses, a dead let's value): the binders its names meant lose those
   uses, so a let used only inside it is seen to be dead too.  `shrink` keeps the binders in scope as it goes. */
static void occ_drop(Term *t) {
  for (; t && !t->closed; t = t->r) {
    if (t->type == TVAR) { if (t->name[0]) { Term *b = occ_binder(t->name); if (b && b->occ > 1 && b->occ < OCC_MANY) b->occ--; } return; }
    if (t->type == TLAM && t->name[0]) { occ_enter(t); occ_drop(t->l); occ_pop(); return; }
    occ_drop(t->l);
    if (t->type == TLET && t->name[0]) { occ_enter(t); occ_drop(t->r); occ_pop(); return; }
  }
}
/* what the stored count says (0 / 1 / 2 = more), or the walk when it was never counted */
static int occ_of(const Term *binder, const Term *scope) {
  if (!binder->occ) return shrink_count(scope, binder->name);
  return binder->occ - 1 > 2 ? 2 : binder->occ - 1;
}
static int shrink_seq;
static void shrink_rename(Term *t, const char *from, const char *to) {   /* free occurrences of `from` in t */
  if (!t) return;
  if (t->type == TVAR) { if (!strcmp(t->name, from)) t->name = to; return; }
  if (t->type == TLAM && t->name && !strcmp(t->name, from)) return;
  if (t->type == TLET && t->name && !strcmp(t->name, from)) { shrink_rename(t->l, from, to); return; }
  shrink_rename(t->l, from, to); shrink_rename(t->r, from, to);
}
enum { SP_ARGS = 64, SP_SLOTS = 4 * SP_ARGS };       /* one batch: a 64-bit mask of parameters, 4 table slots each (a wider list takes the general path) */
typedef struct { const char *nm[SP_SLOTS]; signed char ix[SP_SLOTS]; } SpTab;
static unsigned sp_hash(const char *s) { unsigned h = 2166136261u; for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u; return h; }
static int sp_find(const SpTab *T, const char *nm) {
  for (unsigned j = sp_hash(nm) & (SP_SLOTS - 1); T->nm[j]; j = (j + 1) & (SP_SLOTS - 1)) if (T->nm[j] == nm || !strcmp(T->nm[j], nm)) return T->ix[j];
  return -1;
}
static void sp_put(SpTab *T, const char *nm, int ix) {
  unsigned j = sp_hash(nm) & (SP_SLOTS - 1);
  while (T->nm[j]) j = (j + 1) & (SP_SLOTS - 1);
  T->nm[j] = nm; T->ix[j] = (signed char)ix;
}
static int shrink_protocol(const char *x);
static void sp_names(const Term *t, SpTab *C, int *n) {   /* every name an argument mentions (a superset of its free ones) */
  for (; t && !t->closed; t = t->r) {
    /* (never a protocol binder's name: those occurrences are bound inside the argument, and renaming an `_op`
       binder elsewhere would take its head out of the protocol -- it would be beta-reduced like any lambda) */
    if (t->name && t->name[0] && (t->type == TVAR) && !shrink_protocol(t->name) && *n < SP_SLOTS / 2 && sp_find(C, t->name) < 0) { sp_put(C, t->name, 0); (*n)++; }
    if (t->type == TVAR) return;
    sp_names(t->l, C, n);
  }
}
/* (the names the argument being substituted mentions, when they fit the table: a binder among them is renamed) */
static const SpTab *ss_names;
/* ...and when they do not: the same set, grown to fit.  Without it each binder under the substitution asked
   whether the argument mentions its name and whether the body still uses x -- two walks per binder, quadratic in
   an expanded program (measured: examples/games/tictactoe.lin, 20 s, nearly all of it here).  Renaming a binder
   the argument merely mentions is always safe, so the set answers alone. */
typedef struct { const char **nm; size_t cap, n; } NameSet;
static NameSet ss_big;
static int ns_has(const NameSet *S, const char *nm) {
  if (!S->cap) return 0;
  for (size_t j = sp_hash(nm) & (S->cap - 1); S->nm[j]; j = (j + 1) & (S->cap - 1)) if (S->nm[j] == nm || !strcmp(S->nm[j], nm)) return 1;
  return 0;
}
static void ns_put(NameSet *S, const char *nm) {
  if ((S->n + 1) * 2 > S->cap) {
    const char **o = S->nm; size_t oc = S->cap;
    S->cap = S->cap ? S->cap * 2 : 256; S->nm = calloc(S->cap, sizeof *S->nm); S->n = 0;
    for (size_t i = 0; i < oc; i++) if (o[i]) ns_put(S, o[i]);
    free(o);
  }
  size_t j = sp_hash(nm) & (S->cap - 1);
  while (S->nm[j]) { if (S->nm[j] == nm || !strcmp(S->nm[j], nm)) return; j = (j + 1) & (S->cap - 1); }
  S->nm[j] = nm; S->n++;
}
static void ns_names(const Term *t, NameSet *S) {   /* as sp_names, unbounded */
  for (; t && !t->closed; t = t->r) {
    if (t->name && t->name[0] && t->type == TVAR && !shrink_protocol(t->name)) ns_put(S, t->name);
    if (t->type == TVAR) return;
    ns_names(t->l, S);
  }
}
#define SS_CAPTURES(nm) (ss_names ? sp_find(ss_names, (nm)) >= 0 : ns_has(&ss_big, (nm)))
/* t[x := a]: consumes t, and a where the (single) occurrence is */
static Term *shrink_subst(Term *t, const char *x, Term **a) {   /* (a: taken where x is) */
  if (!t || t->closed || !*a) return t;
  if (t->type == TVAR) {
    if (!strcmp(t->name, x)) { Term *v = *a; *a = NULL; term_free(t); return v; }
    return t;
  }
  if (t->type == TLAM && t->name) {
    if (!strcmp(t->name, x)) return t;              /* shadowed: nothing below is x */
    if (SS_CAPTURES(t->name)) {   /* the binder would capture a free name of a */
      const char *fresh = lin_internf(" s%d", shrink_seq++);
      shrink_rename(t->l, t->name, fresh);
      t->name = fresh;
    }
  }
  if (t->type == TLET && t->name) {
    if (!strcmp(t->name, x)) { t->l = shrink_subst(t->l, x, a); return t; }   /* the value means our x */
    if (SS_CAPTURES(t->name)) {   /* the body would capture a free name of a */
      const char *fresh = lin_internf(" s%d", shrink_seq++);
      shrink_rename(t->r, t->name, fresh);          /* (the value's occurrences mean the enclosing one) */
      t->name = fresh;
    }
  }
  t->l = shrink_subst(t->l, x, a);
  t->r = shrink_subst(t->r, x, a);
  return t;
}
/* A WHOLE ARGUMENT LIST AT ONCE.  `((\p1 .. \pk body) a1 .. ak)` -- a constructor or a selector of many fields
   applied -- is k betas, and one at a time each walks the body: quadratic in k.  Here the body is walked once to
   count every parameter and once to substitute the linear ones.  Only when no argument mentions a parameter's
   name (then the order of the betas cannot matter); otherwise the one-at-a-time path below does it. */
static void sp_count(const Term *t, const SpTab *T, uint64_t mask, unsigned char *cnt) {
  for (; t && mask && !t->closed; t = t->r) {
    if (t->type == TVAR) { int i = sp_find(T, t->name); if (i >= 0 && ((mask >> i) & 1) && cnt[i] < 2) cnt[i]++; return; }
    if (t->type == TLAM && t->name) { int i = sp_find(T, t->name); if (i >= 0) mask &= ~((uint64_t)1 << i); sp_count(t->l, T, mask, cnt); return; }
    sp_count(t->l, T, mask, cnt);                    /* (a let's value sees the enclosing names; its body, the let's) */
    if (t->type == TLET && t->name) { int i = sp_find(T, t->name); if (i >= 0) mask &= ~((uint64_t)1 << i); }
  }
}
static Term *sp_subst(Term *t, const SpTab *T, uint64_t mask, Term **args, const SpTab *C) {
  if (!t || !mask || t->closed) return t;
  if (t->type == TVAR) {
    int i = sp_find(T, t->name);
    if (i >= 0 && ((mask >> i) & 1)) { Term *a = args[i]; args[i] = NULL; term_free(t); return a; }   /* (its one occurrence: the argument moves) */
    return t;
  }
  if (t->type == TLAM && t->name) {
    int i = sp_find(T, t->name); if (i >= 0) mask &= ~((uint64_t)1 << i);
    if (sp_find(C, t->name) >= 0) { const char *fresh = lin_internf(" s%d", shrink_seq++); shrink_rename(t->l, t->name, fresh); t->name = fresh; }
    t->l = sp_subst(t->l, T, mask, args, C);
    return t;
  }
  t->l = sp_subst(t->l, T, mask, args, C);
  if (t->type == TLET && t->name) {
    int i = sp_find(T, t->name); if (i >= 0) mask &= ~((uint64_t)1 << i);
    if (sp_find(C, t->name) >= 0) { const char *fresh = lin_internf(" s%d", shrink_seq++); shrink_rename(t->r, t->name, fresh); t->name = fresh; }
  }
  t->r = sp_subst(t->r, T, mask, args, C);
  return t;
}
static int shrink_protocol(const char *x);
static Term *shrink(Term *t);
static __attribute__((noinline)) Term *shrink_spine(Term *t) {   /* (its tables are large: kept off the recursion's frame) NULL: not such a redex (nothing was touched) */
  int n = 0; Term *h = t;
  while (h && h->type == TAPP) { n++; h = h->l; }
  if (n < 2 || n > SP_ARGS || !h || h->type != TLAM) return NULL;
  Term *lam[SP_ARGS], *arg[SP_ARGS], *app[SP_ARGS]; Term *b = h; SpTab T; memset(&T, 0, sizeof T);
  for (int i = 0; i < n; i++) {
    if (!b || b->type != TLAM || !b->name || shrink_protocol(b->name) || sp_find(&T, b->name) >= 0) return NULL;
    lam[i] = b; sp_put(&T, b->name, i); b = b->l;
  }
  { Term *a = t; for (int i = n - 1; i >= 0; i--) { app[i] = a; arg[i] = a->r; a = a->l; } }
  SpTab C; memset(&C, 0, sizeof C); int nc = 0;
  for (int i = 0; i < n; i++) sp_names(arg[i], &C, &nc);
  if (nc >= SP_SLOTS / 2) return NULL;
  for (int i = 0; i < n; i++) if (sp_find(&C, lam[i]->name) >= 0) return NULL;   /* an argument names a parameter */
  for (int i = 0; i < n; i++) arg[i] = shrink(arg[i]);
  for (int i = 0; i < n; i++) occ_enter(lam[i]);
  b = shrink(b);
  for (int i = 0; i < n; i++) occ_pop();
  unsigned char cnt[SP_ARGS] = {0};
  int counted = 1; for (int i = 0; i < n; i++) counted &= lam[i]->occ != 0;
  if (counted) for (int i = 0; i < n; i++) cnt[i] = (unsigned char)(lam[i]->occ - 1 > 2 ? 2 : lam[i]->occ - 1);
  else sp_count(b, &T, n == SP_ARGS ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1), cnt);
  uint64_t once = 0; int again = 0;
  for (int i = 0; i < n; i++) {
    if (cnt[i] == 1) { once |= (uint64_t)1 << i; again |= arg[i] && arg[i]->type == TLAM; }
    else if (cnt[i] == 0) { occ_drop(arg[i]); term_free(arg[i]); arg[i] = NULL; }
  }
  b = sp_subst(b, &T, once, arg, &C);
  for (int i = n - 1; i >= 0; i--) {                 /* a parameter used more than once keeps its redex */
    if (cnt[i] >= 2) { lam[i]->l = b; lam[i]->nl = 1; lam[i]->closed = 0; app[i]->l = lam[i]; app[i]->r = arg[i]; app[i]->closed = 0; b = app[i]; }
    else { term_release(lam[i]); term_release(app[i]); }
  }
  return again ? shrink(b) : b;
}
static int shrink_protocol(const char *x) { return !strcmp(x, "_op") || !strcmp(x, "_k") || !strcmp(x, "_c") || !strcmp(x, "_m"); }
/* body[x := *a], binders that would capture a free name of *a renamed (its own frame: the table is large) */
static __attribute__((noinline)) Term *shrink_move(Term *body, const char *x, Term **a) {
  SpTab C; memset(&C, 0, sizeof C); int nc = 0;
  sp_names(*a, &C, &nc);
  const SpTab *sv = ss_names; ss_names = nc < SP_SLOTS / 2 ? &C : NULL;
  NameSet svb = ss_big;
  if (!ss_names) { ss_big = (NameSet){0}; ns_names(*a, &ss_big); }
  body = shrink_subst(body, x, a);
  if (!ss_names) free(ss_big.nm);
  ss_big = svb; ss_names = sv;
  return body;
}
/* (a closed subterm once shrunk stays shrunk -- nothing is substituted into it -- and is marked so (closed 2): the
   re-walk a landed lambda asks for passes over it, where it walked a whole constant list again at every cell) */
static Term *shrink_node(Term *t);
static Term *shrink(Term *t) {
  if (!t || t->closed == 2) return t;
  int closed = t->closed;                            /* (read first: t may be rewritten away) */
  Term *r = shrink_node(t);
  if (r && closed) r->closed = 2;                    /* (reducing a term that names nothing outside leaves one) */
  return r;
}
static Term *shrink_node(Term *t) {
  if (t->type == TAPP && t->l && t->l->type == TAPP) { Term *r = shrink_spine(t); if (r) return r; }
  if (t->type == TLAM && t->name[0]) { occ_enter(t); t->l = shrink(t->l); occ_pop(); t->r = shrink(t->r); }
  else if (t->type == TLET && t->name[0]) { t->l = shrink(t->l); occ_enter(t); t->r = shrink(t->r); occ_pop(); }
  else { t->l = shrink(t->l); t->r = shrink(t->r); }
  /* a `let` nothing names (its value refers to itself or not at all) is never demanded: it goes */
  if (t->type == TLET && t->name && !occ_of(t, t->r)) {
    Term *body = t->r; t->r = NULL; occ_drop(t->l); term_free(t); return body;
  }
  if (t->type == TAPP && t->l && t->l->type == TLAM && t->l->name && !shrink_protocol(t->l->name)) {   /* (an annotation is the checker's, which has run) */
    Term *lam = t->l, *arg = t->r;
    /* (a binder found used twice stays so: substituting into its body renames around it, never removes a use) */
    int uses = lam->nl ? 2 : occ_of(lam, lam->l);
    if (uses > 1) lam->nl = 1;
    if (uses <= 1) {
      Term *body = lam->l; lam->l = NULL;
      /* a new redex can only appear where a LAMBDA landed in function position; anything else leaves the body
         (already shrunk) as it is -- re-walking it per beta was quadratic in a long argument list */
      int again = uses == 1 && arg && arg->type == TLAM;
      if (uses == 1) body = shrink_move(body, lam->name, &arg);
      if (uses == 0) occ_drop(arg);
      term_free(arg); term_release(lam); term_release(t);
      return again ? shrink(body) : body;
    }
  }
  return t;
}

static int64_t reduce_term(Term *t, Net *net, int optimize, int depth, int64_t limit, int *compiled, char *err, int errsz) {
  Term *ex = expand_defs(t);
  Term *opt = optimize ? egraph_optimize(ex) : ex;
  if (opt != ex && !getenv("LIN_NO_SHRINK")) { occ_walk(opt); opt = shrink(opt); }   /* what the e-graph's rewrites leave linear */
  int ok = compile(opt, net, err, errsz);
  if (!ok) { if (opt != ex) term_free(opt); term_free(ex); return -1; }
  if (compiled) *compiled = net->nn;
  if (depth == DEPTH_PRECOMPILE) lin_precompile_depth++;
  else if (depth == DEPTH_BUILD) lin_build_depth++;
  /* THE PASS POINT, and the only place the core mentions it: AOT is one very large wave with full
     information and no step limit, so a driver decides here, ONCE, what the runtime would otherwise
     re-derive every wave.  Offered under the build marker (a pass cannot bake an observation the
     program would make at run time) and before compaction, so what it rewrites is what ships.  A pass's
     subject is the value a build EVALUATED, so a pass that would encode a cone it could not evaluate
     must DECLINE instead (std/drivers/arith.c: the encoding read is the test) -- measured otherwise,
     with the build keeping its partial evaluation: `test/runtime_ffi.lin`'s declined `getenv` shipped
     ROOT inside `arith`'s num box and the artifact printed the payload as structure for ever. */
  if (depth == DEPTH_BUILD) lin_driver_aot(net, opt, build_sch);
  int64_t steps = net_reduce(net, limit);
  /* Needed order leaves a term's un-demanded thunks alone, which is exactly right at RUN time and
     useless to a build: what a build wants to bake is the VALUE, so it observes the root itself. */
  if (depth != DEPTH_RUN) net_force(net, (Port){0, 0});
  if (depth == DEPTH_BUILD) lin_driver_aot(net, opt, build_sch);
  if (depth == DEPTH_PRECOMPILE) lin_precompile_depth--;
  else if (depth == DEPTH_BUILD) lin_build_depth--;
  if (opt != ex) term_free(opt);
  term_free(ex);
  return steps;
}

/* A CONSTANT IS EVALUATED ONCE.  A definition is expanded into each place it is referenced, so a constant -- a
   definition whose body is not a function: a table, a number, a list -- is computed again by every copy of the
   code that references it.  That is invisible in code run once, and it is the whole cost in code that is COPIED
   to be run again: a loop's step is copied every turn (std/drivers/readback.c), and measured, a 256-entry table
   the step read was rebuilt every turn -- 1.7M nodes -- until the loop's state could not be forced in time and the
   loop stopped.  So a constant is evaluated the first time something references it, as data (net_force_data, the
   drivers folding as at run time), and every reference splices its VALUE (compile.c, ct_splice).  Only a value
   with no work left in it is kept: one the budget did not finish (an endless stream), or one that is a function
   or holds one with unreduced code, stays an expression, expanded as before.  LIN_PRECOMPILE=0 turns this off;
   LIN_PRECOMPILE=1 bakes every non-recursive definition, functions included (its own reduction, which does not
   fold: an open body's operands are free variables).  A recursive definition is a Y-knot, expanded textually: its
   net IS a cycle, and baking a copy would only duplicate the knot. */
/* does type `t` mention the nominal type `name` anywhere (an argument of an argument included)? */
static int type_mentions(const Type *t, const char *name) {
  for (int guard = 0; t && guard < 1 << 16; guard++) {
    if (t->kind == TLINK) { t = t->a; continue; }
    if (t->kind == TNOM && t->name && !strcmp(t->name, name)) return 1;
    if (t->kind == TVR || t->kind == TPARAM) return 0;
    if (t->b && type_mentions(t->b, name)) return 1;
    t = t->a;
  }
  return 0;
}
static void def_precompile(Def *d) {
  const char *pc = getenv("LIN_PRECOMPILE");
  int every = pc && !strcmp(pc, "1");
  if ((pc && !strcmp(pc, "0")) || d->comp_tried || d->rec) return;
  if (!every) {                                                      /* (a function -- by its TYPE: its net can look like data -- is code) */
    Type *ty = d->sch.t;
    while (ty && ty->kind == TLINK) ty = ty->a;
    if (!d->term || d->term->type == TLAM || !ty || ty->kind == TARROW || ty->kind == TVR) return;
    /* (a vector is an ABSTRACT type: its representation is the drivers' choice -- a flat block in compiled code --
       and its net form only the fallback meaning, a trie (std/array.lin).  Baked, `aempty` is that trie, and the
       function compiler, handed the trie, builds every number in bench/pidigits.lin as linked cells: 13x slower) */
    if (type_mentions(ty, "vec")) return;
  }
  d->comp_tried = 1;
  char err[512]; Net src; net_init(&src, 1 << 14);
  if (every) {
    /* `act` is what net_reduce could NOT fire because nothing demanded it, so a non-empty list means the body
       still has unreduced work.  Under needed order that is the normal case (and `(fact 5)` bakes no value at
       all until something asks for it), so caching would store the term, not a value -- and it would ALSO hide
       the body from the e-graph pass, which is measured on the expanded term (`test/aot_equiv.py`). */
    int64_t full = reduce_term(d->term, &src, 0, DEPTH_PRECOMPILE, STEP_LIMIT, NULL, err, sizeof err);
    if (full < 0 || full >= STEP_LIMIT || src.atop > 0) { net_free(&src); return; }
  } else {
    int64_t budget = (int64_t)1 << 23;
    if (reduce_term(d->term, &src, 0, DEPTH_RUN, budget, NULL, err, sizeof err) < 0) {
      if (getenv("LIN_PRECOMPILE_DEBUG")) fprintf(stderr, "precompile: %s: not compiled: %s\n", d->name, err);
      net_free(&src); return; }
    /* (what pairs are left are the constructors' markers, which forcing steps over: a value, not work) */
    int data = net_force_data(&src, (Port){0, 0}, budget);
    if (getenv("LIN_PRECOMPILE_DEBUG")) fprintf(stderr, "precompile: %s: %lld steps, %lld nodes -> %s\n", d->name, (long long)src.steps,
      (long long)((int64_t)src.nn - src.nfree), data ? "a value" : "an expression");
    if (!data) { net_free(&src); return; }
    /* Only a value WORTH splicing is kept.  One that took no steps was a value already: its term expands to the
       same thing, and keeping the term keeps what the drivers recognise in it (`big_zero` spliced as plain cells
       is a vector the function compiler no longer sees as one -- bench/pidigits.lin ran 13x slower, every number
       linked cells instead of a flat block).  And one too large is copied whole into every reference, which
       costs what computing it did (bench/knucleotide.lin's 250,000-letter `seq`, 16.5M nodes, spliced into
       seven references, ran out of memory).  The table that motivated this is small and takes steps to build. */
    int64_t nodes = (int64_t)src.nn - src.nfree;
    if (src.steps == 0 || nodes > ((int64_t)1 << 16)) {
      if (getenv("LIN_PRECOMPILE_DEBUG")) fprintf(stderr, "precompile: %s: kept as an expression (%s)\n", d->name, src.steps == 0 ? "no steps saved" : "too large to copy into each reference");
      net_free(&src); return;
    }
  }
  d->compiled = net_copy(&src); net_free(&src);
}

/* THE DEFINITIONS BEING EXPANDED, innermost last.  A reference to one of them is a CYCLE through definitions --
   mutual recursion -- and is closed by a fixpoint at the definition it re-enters (`back`).  An expansion made
   inside such a cycle names an ENCLOSING definition, so it depends on where it was expanded and is not cached
   (`dep`).  A definition's body is expanded with a FRESH guard: the binders at its use site are not in its
   scope, and letting them be would let a local `mul` capture the library's. */
static Def **ds; static unsigned char *ds_back, *ds_dep; static int dsn, dscap;
static Term *expand(Term *t, Guard *g);

/* AN OPERATOR'S MEANING IS SHARED CODE.  An `_op` head carries its operator's pure meaning,
   `((\_op ((\_k MEANING) _op)) operands)`, which runs only when no driver folds the operator.  Expanded
   like ordinary code, every use of an operator would carry its own copy of everything the meaning names --
   a soft-float `fmul` is ~90k nodes, and `bench/mandel.lin`'s twenty float operations built 2M nodes before
   the first step.  But a meaning is the same closed code at every use, so it is built ONCE per top-level
   form: inside a meaning (the body of the reserved binder `_k`), a definition is referenced by a stable
   name (" m:<def>"), and the form is wrapped in one `let` per definition so referenced, dependencies
   outermost.  The net then shares each meaning across all its uses, and copies of it are made
   incrementally, as far as a use needs (optimal sharing).  NOT ordinary code: an operator inside a shared
   body sees its operands superposed (one per copy) until the copying is done, so a fold there declines,
   and the folds are where ordinary code's speed is.  Types are not involved: checking ran before
   expansion, on the names.  A definition being expanded right now (a cycle) stays a name: term_fix
   closes it. */
static int in_meaning;
typedef struct { Def *d; const char *name; int code; } SharedDef;   /* code: shared ordinary code (" c:"), not a meaning (" m:") */
static SharedDef *gm; static int ngm, cgm, gm_on;
static const char *shared_name(Def *d, int code) { return lin_internf(code ? " c:%s" : " m:%s", d->name); }
static int gm_has(Def *d, int code) { for (int i = 0; i < ngm; i++) if (gm[i].d == d && gm[i].code == code) return 1; return 0; }
static Term *expand_def_body(Def *d, int meaning, int *owned);
static void gm_need(Def *d, int code);
static void gm_scan(const Term *t) {                /* every shared name an expansion refers to is bound */
  if (!t) return;
  if (t->type == TVAR && t->name[0] == ' ' && (t->name[1] == 'm' || t->name[1] == 'c') && t->name[2] == ':') {
    Def *d = def_find(t->name + 3); if (d) gm_need(d, t->name[1] == 'c'); return; }
  gm_scan(t->l); gm_scan(t->r);
}
static void gm_need(Def *d, int code) {
  if (gm_has(d, code)) return;
  int owned = 0;
  Term *e = expand_def_body(d, !code, &owned);
  if (!e || owned) { if (owned) term_free(e); return; }   /* (an uncacheable one is expanded in place: see expand) */
  gm_scan(e);                                       /* its dependencies first: they are bound outside it */
  if (gm_has(d, code)) return;
  if (ngm >= cgm) gm = realloc(gm, (size_t)(cgm = cgm ? cgm * 2 : 16) * sizeof *gm);
  gm[ngm++] = (SharedDef){ d, shared_name(d, code), code };
}

/* A LARGE DEFINITION IS SHARED CODE TOO.  Copied into each place that names it, a definition that names another
   twice holds two copies of everything under it, and definitions naming definitions double at every level: ten
   small ones were 380,000 nodes before the first step, and a game's build reached gigabytes.  One whose expansion
   is large is bound once per top-level form, as a meaning is, and referred to by name; a smaller one is copied, so
   a use costs a bounded amount and the whole is linear in the source.
   What a driver reads by its SHAPE is never shared, whatever its size: an operator's definition, and the pieces
   of a protocol (`_cl_cons`, any `_` name). */
#define SHARE_NODES 20000
static int tsize(const Term *t, int cap) { int n = 0; while (t && n < cap) { n += 1 + tsize(t->l, cap - n - 1); t = t->r; } return n; }
static int is_protocol_def(const Def *d) {
  const char *base = strrchr(d->name, '.'); base = base ? base + 1 : d->name;
  if (base[0] == '_') return 1;
  const Term *t = d->term;                          /* `\a.. ((\_op ..) operands)` */
  while (t && t->type == TLAM && t->name[0] != '_') t = t->l ? t->l : t->r;
  while (t && t->type == TAPP) t = t->l;
  return t && t->type == TLAM && t->name[0] == '_';
}
static int share_nodes = -1;
static int shares(const Def *d, const Term *x) {
  if (share_nodes < 0) { const char *e = getenv("LIN_SHARE"); share_nodes = e ? atoi(e) : SHARE_NODES; }
  return share_nodes && !d->rec && d->term && d->term->type == TLAM && !is_protocol_def(d) && tsize(x, share_nodes) >= share_nodes;
}

static Term *expand(Term *t, Guard *g) {
  if (!t) return NULL;
  if (t->type == TVAR) {
    if (guard_has(g, t->name)) return term_new(TVAR, t->name, NULL, NULL);
    Def *d = def_find(t->name);
    if (!d) return term_new(TVAR, t->name, NULL, NULL);
    for (int i = dsn - 1; i >= 0; i--)
      if (ds[i] == d) {                             /* a cycle: close it at ds[i], and what lies inside depends on it */
        ds_back[i] = 1;
        for (int j = i + 1; j < dsn; j++) ds_dep[j] = 1;
        return term_new(TVAR, d->name, NULL, NULL);
      }
    int owned = 0;
    Term *x = expand_def_body(d, in_meaning, &owned);
    if (!x) return NULL;
    if (owned || d->compiled) { if (gm_on) gm_scan(x); return x; }
    if (in_meaning && gm_on) { gm_need(d, 0); return term_new(TVAR, shared_name(d, 0), NULL, NULL); }   /* see in_meaning */
    if (!in_meaning && gm_on && shares(d, x)) { gm_need(d, 1); return term_new(TVAR, shared_name(d, 1), NULL, NULL); }
    if (gm_on) gm_scan(x);
    return term_copy(x);
  }
  Term *c = term_new(t->type, t->name, NULL, NULL);
  c->annot = t->annot;            /* a literal's stated type travels with it (a string is an annotated lambda) */
  /* TLET binds in both children: the value may refer to itself, which is the recursion. */
  int bound = (t->type == TLAM || t->type == TDEF || t->type == TLET);
  int meaning = t->type == TLAM && !strcmp(t->name, "_k");   /* an operator's meaning: see in_meaning */
  if (bound) guard_push(g, t->name);
  in_meaning += meaning;
  c->l = expand(t->l, g);
  in_meaning -= meaning;
  if (bound && t->type != TLET) g->count--;     /* a let's name is also bound in its body (the right child) */
  c->r = expand(t->r, g);
  if (bound && t->type == TLET) g->count--;
  return c;
}

/* A definition's expansion in the given mode (cached, unless it depends on an enclosing definition being
   expanded -- then it is the caller's to own).  A precompiled one is its value marker. */
static Term *expand_def_body(Def *d, int meaning, int *owned) {
  *owned = 0;
  Term **slot = meaning ? &d->expanded_sh : &d->expanded;   /* one expansion per mode */
  {
    if (!*slot) {
      if (dsn >= dscap) { dscap = dscap ? dscap * 2 : 32; ds = realloc(ds, (size_t)dscap * sizeof *ds);
                          ds_back = realloc(ds_back, (size_t)dscap); ds_dep = realloc(ds_dep, (size_t)dscap); }
      int me = dsn++; ds[me] = d; ds_back[me] = ds_dep[me] = 0;
      Term *body = term_copy(d->term), *e;
      int save = in_meaning; in_meaning = meaning;
      { Guard fresh = {0}; e = expand(body, &fresh); free(fresh.names); }
      in_meaning = save;
      term_free(body);
      if (ds_back[me]) { Term *fx = term_fix(d->name, e); term_free(e); e = fx; }   /* mutual recursion: a fixpoint */
      int dep = ds_dep[me];
      dsn--;
      if (dep) { *owned = 1; return e; }           /* depends on an enclosing definition: not cacheable, the caller's */
      *slot = e;
    }
    def_precompile(d);
    if (d->compiled) return term_new(TDEF, d->name, NULL, NULL); /* value marker */
    return *slot;
  }
}
/* A BRANCH TAKES WHAT IT SHARES WITH ANOTHER AS ITS OWN ARGUMENT.  A variable used in two arms of a `match` is
   shared by a fan -- and only one arm is ever taken, so one side of that fan is always erased.  A fan with one copy
   erased WAITS (net.c, THE ERASURE RULES: collapsing it is unsound in the gauge), so every evaluation leaves one
   behind on the variable's value.  In a loop that is one per call, all with the same label (the same sharing
   point), and a value built across the calls -- an accumulator -- is read back through every one of them: reading
   an accumulated list was quadratic (measured, the net alone: reversing 800 cells, 28M interactions and 73 s;
   with the accumulator passed instead, 0.6M and 0.6 s).  So the variable is passed to the arms instead of shared:

       (match l (cons h t) A) (nil B)  ->  ((match l (cons h t) \x.A) (nil \x.B)) x      x after each arm's fields

   which is the same term up to beta, with x used once.  Only binders of the form itself are lifted, never a
   protocol binder (`_op`, `_k`, ...: their shapes are what the fold drivers read) nor a shared definition (" m:", " c:"). */
typedef struct { const char **v; int n, cap; } LbNames;
static LbNames lb_scope, lb_inner;
/* (a fixpoint's own binder -- the `f` of `(Y \f. ..)` -- stays where it is: it is the knot, which nothing gains from
   passing, and a recursive function handed itself through a branch's parameter is not reduced (measured: a trie
   update two levels deep left its inner call unevaluated).  It is pushed as LB_KNOT, which shadows and is never lifted.) */
static const char LB_KNOT[] = "";
static void lb_push(LbNames *L, const char *s) {
  if (L->n == L->cap) L->v = realloc(L->v, sizeof *L->v * (size_t)(L->cap = L->cap ? L->cap * 2 : 64));
  L->v[L->n++] = s;
}
static int lb_has(const LbNames *L, const char *s) {
  for (int i = L->n - 1; i >= 0; i--) if (L->v[i] == s || !strcmp(L->v[i], s)) return 1;
  return 0;
}
static int lb_lifts(const char *s) {               /* the innermost binder of s in scope is one to lift */
  for (int i = lb_scope.n - 1; i >= 0; i--) {
    if (lb_scope.v[i] == LB_KNOT) { if (!strcmp(lb_scope.v[i - 1], s)) return 0; i--; continue; }
    if (lb_scope.v[i] == s || !strcmp(lb_scope.v[i], s)) return 1;
  }
  return 0;
}
static void lb_add(LbNames *L, const char *s) { if (!lb_has(L, s)) lb_push(L, s); }
static int lb_liftable(const char *s) { return s && s[0] && !shrink_protocol(s) && strncmp(s, " m:", 3) && strncmp(s, " c:", 3); }
static int lb_binds(const Term *t) { return (t->type == TLAM || t->type == TLET) && t->name && t->name[0]; }
static void lb_free(const Term *t, LbNames *out) {   /* the enclosing binders t uses */
  for (; t; t = t->r) {
    if (t->type == TVAR) { if (lb_liftable(t->name) && !lb_has(&lb_inner, t->name) && lb_lifts(t->name)) lb_add(out, t->name); return; }
    if (t->type == TLAM && lb_binds(t)) { lb_push(&lb_inner, t->name); lb_free(t->l, out); lb_inner.n--; continue; }
    if (t->type == TLET && lb_binds(t)) { lb_free(t->l, out); lb_push(&lb_inner, t->name); lb_free(t->r, out); lb_inner.n--; return; }
    lb_free(t->l, out);
  }
}
/* the names used in two or more of the branches, and each branch given them as parameters */
/* (`fields`: the names the arms' own fields bind -- a parameter put after them must not be one, or the field it is
   named like would be shadowed in that arm's body) */
static Term *lb_lift(Term *t, Term ***slot, Term **scan, int nb, const LbNames *fields) {
  LbNames *fv = calloc((size_t)nb, sizeof *fv), both = {0};
  for (int i = 0; i < nb; i++) lb_free(scan[i], &fv[i]);
  for (int i = 0; i < nb; i++)
    for (int j = 0; j < fv[i].n; j++) {
      int uses = 0;
      for (int k = 0; k < nb; k++) uses += lb_has(&fv[k], fv[i].v[j]);
      if (uses > 1 && !(fields && lb_has(fields, fv[i].v[j]))) lb_add(&both, fv[i].v[j]);
    }
  for (int j = both.n - 1; j >= 0; j--)
    for (int i = 0; i < nb; i++) *slot[i] = term_new(TLAM, both.v[j], *slot[i], NULL);
  for (int j = 0; j < both.n; j++) t = term_new(TAPP, "", t, term_new(TVAR, both.v[j], NULL, NULL));
  for (int i = 0; i < nb; i++) free(fv[i].v);
  free(fv); free(both.v);
  return t;
}
static void lb_walk(Term **tp) {
  for (;;) {
    Term *t = *tp;
    if (!t) return;
    if (t->type == TAPP && t->l && t->l->type == TLAM && t->l->name && !strcmp(t->l->name, "_fix_h") && t->r && t->r->type == TLAM && lb_binds(t->r)) {
      lb_walk(&t->l);                                /* (Y \f. body): f is the knot (see LB_KNOT) */
      Term *f = t->r; lb_push(&lb_scope, f->name); lb_push(&lb_scope, LB_KNOT); lb_walk(&f->l); lb_scope.n -= 2; tp = &f->r; continue;
    }
    if (t->type == TLAM && lb_binds(t)) { lb_push(&lb_scope, t->name); lb_walk(&t->l); lb_scope.n--; tp = &t->r; continue; }
    if (t->type == TLET && lb_binds(t)) { lb_walk(&t->l); lb_push(&lb_scope, t->name); lb_walk(&t->r); lb_scope.n--; return; }
    /* (an `if`'s two branches, made functions the same way.  One shape of program never returned once this was on:
       a recursive function whose `if` picks one of two lambdas, run through a closure shared three ways -- written by
       hand too, so the fault was the core's: src/io.c, WHEN COPY 1 IS NOT A GUESS.) */
    if (t->type == TAPP && t->name && !strcmp(t->name, "if") && t->l && t->l->type == TAPP) {
      Term **slot[2] = { &t->l->r, &t->r }, *scan[2] = { t->l->r, t->r };
      *tp = lb_lift(t, slot, scan, 2, NULL);
      lb_walk(&t->l->l); lb_walk(&t->l->r); lb_walk(&t->r);
      return;
    }
    if (t->type == TAPP && t->name && !strncmp(t->name, "match:", 6)) {
      /* the chain (match:Cm-1 .. (match:C0 scrutinee arm0) .. arm_m-1), each arm ((\_m \f1..\fk. body) id) */
      /* (as many links as the datatype has constructors, the outermost the last one's: the scrutinee may be a
         match itself, whose links would otherwise be taken for more arms of this one) */
      const LinCtor *last_ci = t->r && t->r->type == TAPP && t->r->r && t->r->r->type == TNUM ? lin_ctor_info(strtoll(t->r->r->name, NULL, 10)) : NULL;
      int na = 0, want = last_ci ? last_ci->m : 0;
      for (Term *c = t; na < want && c && c->type == TAPP && c->name && !strncmp(c->name, "match:", 6); c = c->l) na++;
      if (!want || na != want) { lb_walk(&t->l); tp = &t->r; continue; }   /* (not the shape the pattern compiler makes) */
      Term ***slot = malloc(sizeof *slot * (size_t)na), **scan = malloc(sizeof *scan * (size_t)na), *c = t; int ok = 1;
      LbNames fields = {0};
      for (int i = 0; i < na; i++, c = c->l) {
        Term *arm = c->r; const LinCtor *ci = NULL;
        if (arm && arm->type == TAPP && arm->l && arm->l->type == TLAM && arm->l->name && !strcmp(arm->l->name, "_m") &&
            arm->r && arm->r->type == TNUM) ci = lin_ctor_info(strtoll(arm->r->name, NULL, 10));
        Term **s = ci ? &arm->l->l : NULL;
        for (int f = 0; s && f < ci->k; f++) { s = *s && (*s)->type == TLAM && lb_binds(*s) ? s : NULL; if (s) { lb_add(&fields, (*s)->name); s = &(*s)->l; } }
        if (!s) { ok = 0; break; }
        slot[i] = s; scan[i] = arm;
      }
      if (ok) *tp = lb_lift(t, slot, scan, na, &fields);
      free(slot); free(scan); free(fields.v);
      Term *last = t; for (int i = 0; i < na; i++) { lb_walk(&last->r); if (i < na - 1) last = last->l; }
      tp = &last->l;                                 /* the scrutinee */
      continue;
    }
    lb_walk(&t->l);
    tp = &t->r;
  }
}

Term *expand_defs(Term *t) {
  /* one set of shared meanings per top-level form (see in_meaning); a nested call keeps its own */
  SharedDef *sgm = gm; int sn = ngm, sc = cgm, son = gm_on;
  gm = NULL; ngm = cgm = 0; gm_on = 1;
  Guard g = {0}; Term *res = expand(t, &g); free(g.names);
  for (int i = ngm - 1; i >= 0; i--)                /* dependencies come first in gm: they end up outermost */
    res = term_new(TLET, gm[i].name, term_copy(gm[i].code ? gm[i].d->expanded : gm[i].d->expanded_sh), res);
  free(gm);
  gm = sgm; ngm = sn; cgm = sc; gm_on = son;
  if (!getenv("LIN_NO_SHRINK")) { occ_walk(res); res = shrink(res); }  /* (see shrink, occ_walk) */
  if (!getenv("LIN_NO_LIFT")) { lb_walk(&res); lb_scope.n = lb_inner.n = 0; }   /* (see A BRANCH TAKES ...) */
  return res;
}

/* Benchmark accounting.  `eval_form` reduces the net *before* its recursion-sentinel check, so
   `run_and_report` used to re-reduce an already-reduced net and its timer always read 0.00 ms while
   `net->steps` showed the real total.  The reduction that happens is recorded here instead, plus the
   effect-continuation re-reductions in `net_run_io`, so the reported time covers getting the net to a
   value (not compile/readback). */
static int bench_measured;            /* a caller already reduced and timed it */
static double bench_ms;
static long long bench_goi0, bench_goi1;

static double ms_since(struct timespec a, struct timespec b) {
  return (b.tv_sec - a.tv_sec) * 1000.0 + (b.tv_nsec - a.tv_nsec) / 1000000.0;
}

/* The prelude is infrastructure, not the program: a top-level expression in a std module is an
   initialisation step (std/drivers/arith.lin activates the native scalar table that way), and
   printing `=> ...` for it would land in the program's own output.  A `; expect` line cannot tell
   the two apart, so a load of the prelude evaluates its forms quietly. */
static int quiet_forms = 0;

/* What the compiler KNOWS about the observed result, passed to readback so it decodes instead of
   guessing: the head of the form's type, when it names one of the builtin value domains.  An arrow
   or a type variable is not a value domain (-1), and a user datatype is a pure-Lin term whose
   encoding is its own -- readback prints the structure, which is the honest answer. */
static int type_domain(Type *t) {
  lin_result_desc = NULL;
  while (t && t->kind == TLINK) t = t->a;
  if (!t || t->kind != TNOM || !t->name) return -1;
  if (!strcmp(t->name, "num")) return DT_NUM;
  if (!strcmp(t->name, "bool")) return DT_BOOL;
  if (!strcmp(t->name, "float")) return DT_FLOAT;
  if (!strcmp(t->name, "list")) {                   /* a list IS the string encoding: cells of values */
    static char *ldesc; free(ldesc); ldesc = type_desc(t); lin_result_desc = ldesc;   /* (its elements' type, for the reader) */
    return DT_STR;
  }
  for (int64_t id = 1; lin_ctor_info(id); id++) if (!strcmp(lin_ctor_info(id)->dt, t->name)) {
    static char *desc; free(desc); desc = type_desc(t); lin_result_desc = desc;   /* (its type, for the reader) */
    return LIN_DOM_DATA;
  }
  return -1;
}

/* ---- the program cache (see lin.h) ---- */
uint64_t lin_form_key; int lin_form_idx = -1, lin_form_domain; void *lin_form_net;
static LinFormRecall form_recall; static LinFormCommit form_commit;
void lin_form_register(LinFormRecall r, LinFormCommit c) { form_recall = r; form_commit = c; }
static int form_count, form_bad, form_nest, form_skip;   /* expressions seen; one was not cacheable; inside a load; results already printed */
static int term_impure(const Term *t) {              /* an effect or a foreign call: its answer is not the source's alone */
  for (; t; t = t->r) {
    if (t->type == TLAM && t->name && (!strcmp(t->name, "_ffi") || !strncmp(t->name, "_eff", 4))) return 1;   /* (an effect: std/io.lin) */
    if (term_impure(t->l)) return 1;
  }
  return 0;
}
/* A program whose effects gave the host its turn (lin.h, lin_io_yield): the net IS the program's state, so it is
   kept here, and no later form runs before it ends -- forms run in order, and this one has not finished. */
static Net *io_suspended;
static int run_and_report(Net *net, int domain) {
  struct timespec t0, t1;
  { const char *dp = getenv("LIN_DUMP_NET"); if (dp) net_save_line(net, dp); }   /* test/netdump.py reads the dump */
  if (!bench_measured) {                 /* nobody reduced this net yet: do it here */
    if (bench_mode) {
      bench_goi0 = goi_det(net); clock_gettime(CLOCK_MONOTONIC, &t0);
      net_reduce(net, STEP_LIMIT);
      clock_gettime(CLOCK_MONOTONIC, &t1); bench_goi1 = goi_det(net);
      bench_ms = ms_since(t0, t1);
    } else {
      net_reduce(net, STEP_LIMIT);
    }
  }
  clock_gettime(CLOCK_MONOTONIC, &t0);
  int64_t io = net_run_io(net, STEP_LIMIT);
  if (io == LIN_IO_SUSPENDED) { fflush(stdout); return 1; }
  int no_io = !io;
  clock_gettime(CLOCK_MONOTONIC, &t1);
  /* net_print is what OBSERVES the value -- FFI dispatch (and so a prelude's `(set_driver ...)`)
     happens there -- so it always runs; only the `=> ` line is suppressed for the prelude. */
  int shown = lin_form_key && !form_nest && form_skip > 0;   /* (a run from the cache printed this one before it gave up) */
  if (shown) form_skip--;
  if (no_io && !quiet_forms && !shown) printf("=> ");
  if (no_io && !shown) net_print(net, domain);
  if (no_io && !quiet_forms && !shown) putchar('\n');
  if (!no_io && lin_form_key) form_bad = 1;
  if (bench_mode) {
    fprintf(stderr, "[bench] %" PRId64 " steps | %d nodes (%d live) | %.2f ms | GoI det: %lld -> %lld\n",
            net->steps, net->nn, net->nn - net->nfree, bench_ms + ms_since(t0, t1), bench_goi0, bench_goi1);
    if (getenv("LIN_LEAKCHECK")) {   /* DIAGNOSTIC ONLY: how much live structure the result still reaches */
      unsigned char *r = calloc((size_t)net->nn, 1); int *q = malloc(sizeof(int) * (size_t)net->nn), h = 0, t = 0, era = 0, dup = 0;
      r[0] = 1; q[t++] = 0;
      while (h < t) { int u = q[h++]; for (int k = 0; k < 3; k++) { Port w = net->wire[u * 3 + k];
        if (w.node >= 0 && w.node < net->nn && !net->dead[w.node] && !r[w.node]) { r[w.node] = 1; q[t++] = w.node; } } }
      for (int i = 0; i < net->nn; i++) if (!net->dead[i] && !r[i]) { era += net->tag[i] == ERA; dup += net->tag[i] == DUP; }
      fprintf(stderr, "[leak] %d reachable, %d live unreachable (%d ERA, %d DUP), %d queued redexes\n",
              t, net->nn - net->nfree - t, era, dup, net->atop / 2);
      free(r); free(q);
    }
    bench_measured = 0;
  }
  return 0;
}

/* (recursion builders: term_fix in parse.c; the Y-knot needs no bound and no widening pass) */

/* The host's call when it has had its turn: run the suspended program's effects on.  1 while it is still
   running (it gave way again), 0 once it has ended -- or when nothing was suspended. */
int lin_resume(void) {
  if (!io_suspended) return 0;
  int64_t io = net_run_io(io_suspended, STEP_LIMIT);
  fflush(stdout);
  if (io == LIN_IO_SUSPENDED) return 1;
  net_free(io_suspended); free(io_suspended); io_suspended = NULL;
  fflush(stdout); fflush(stderr);
  return 0;
}

void eval_form(Term *t) {
  char err[512]; Scheme sch;
  if (t->type == TDEF || t->type == TDEFX || t->type == TNS || t->type == TOPEN) return;
  int track = lin_form_key && !form_nest && !quiet_forms;
  if (track) { form_count++; lin_form_idx = -1; }
  if (!type_check(t, &sch, err, sizeof err)) { char tmp[300]; lin_errors++; printf("error: %s (at %s)\n", err, lin_type_where(tmp, sizeof tmp, lin_form_line)); if (track) form_bad = 1; return; }
  Term *ex = expand_defs(t); Net *np = malloc(sizeof *np); net_init(np, 1 << 10);   /* (on the heap: a suspended program keeps it, at this address) */
  if (!compile(ex, np, err, sizeof err)) { lin_errors++; printf("error: %s\n", err); net_free(np); free(np); term_free(ex); if (track) form_bad = 1; return; }
  if (track) {
    int dom = type_domain(sch.t);
    if (form_bad || term_impure(ex) || !(dom == DT_NUM || dom == DT_BOOL || dom == DT_FLOAT)) form_bad = 1;
    else { lin_form_idx = form_count - 1; lin_form_domain = dom; lin_form_net = np; }
  }
  struct timespec b0, b1;
  bench_measured = bench_mode;
  if (bench_mode) { bench_goi0 = goi_det(np); clock_gettime(CLOCK_MONOTONIC, &b0); }
  int64_t steps = net_reduce(np, STEP_LIMIT);
  if (bench_mode) { clock_gettime(CLOCK_MONOTONIC, &b1); bench_goi1 = goi_det(np); bench_ms = ms_since(b0, b1); }
  /* `steps >= STEP_LIMIT` means the reduction stopped because it ran out of budget, not because it
     reached a value.  Printing the net regardless is how a *partial* graph becomes the answer with
     exit status 0: measured, `(fib 12)` printed 0 where the answer is 144. */
  if (steps >= STEP_LIMIT) { lin_errors++; printf("error: no value within %" PRId64 " reduction steps\n", STEP_LIMIT); }
  else if (run_and_report(np, type_domain(sch.t))) {   /* suspended: the net lives on until lin_resume ends it */
    io_suspended = np;
    if (track) form_bad = 1;
    if (track) { lin_form_idx = -1; lin_form_net = NULL; }
    term_free(ex); return;
  }
  if (track) { lin_form_idx = -1; lin_form_net = NULL; }
  net_free(np); free(np); term_free(ex);
}

static const char *qualify_self;   /* the definition being read: its own name is bound by its fixpoint */
static int lz_known(const char *name);   /* (a lazy module defines it: see LAZY MODULES) */
static void qualify_free(Term *t, Guard *b) {
  if (!t) return;
  if (t->type == TVAR && !strchr(t->name, '.') && !guard_has(b, t->name) && curr_ns[0]) {
    Def *qd = lookup_raw(dotted(curr_ns, t->name));
    if (qd) t->name = qd->name;
    /* a name defined nowhere yet is one this namespace defines further down: two of its definitions that call
       each other (the first names the second before it exists) -- unless a library module defines it bare: then
       it is that module's, which a module loading another first would have had defined already, and here is
       met while the two load each other (num.lin loads big.lin, which loads string.lin, whose `_ws` names num's
       `eq` -- not the `str.eq` string.lin defines further down -- before num.lin has got to it) */
    else if (!def_find(t->name) && !(qualify_self && !strcmp(t->name, qualify_self)) && !lz_known(t->name))
      t->name = lin_internf("%s.%s", curr_ns, t->name);   /* (its own name: the fixpoint binds it) */
  }
  int bound = (t->type == TLAM || t->type == TLET);   /* a let's name is bound in its value and body */
  if (bound) guard_push(b, t->name);
  qualify_free(t->l, b); qualify_free(t->r, b);
  if (bound) b->count--;
}

/* (datatype Name (Ctor f...) ...): Scott-encode each constructor C_i (\f1..\fk \d0..\d_{m-1}).  Each becomes an ordinary inferred def, so it type-checks like hand-written Scott encoding */
static void process_def(Term *t);
static Term *scott_ctor(const char *dn, int idx, Term *fields, int m, int64_t id) {
  (void)dn;
  const char *dslot = lin_internf("_d%d", idx);
  /* curried application (d_idx f1 f2 ...) */
  Term *app = term_new(TVAR, dslot, NULL, NULL);
  for (Term *f = fields; f; f = f->r) app = term_new(TAPP, "", app, term_new(TVAR, f->name, NULL, NULL));
  /* ...stating which constructor it is: `((\_c APP) ID)` (lin.h, the constructor registry) */
  app = term_new(TAPP, "", term_new(TLAM, "_c", app, NULL), term_new(TNUM, lin_internf("%" PRId64 "", id), NULL, NULL));
  /* dispatch binders are innermost: \f1..\fk \d0..\d_{m-1} (d_i f1..fk) */
  Term *lam = app;
  for (int i = m - 1; i >= 0; i--) { const char *dn2 = lin_internf("_d%d", i); lam = term_new(TLAM, dn2, lam, NULL); }
  const char **fs = NULL; int nf = 0, cap = 0;
  for (Term *f = fields; f; f = f->r) { if (nf == cap) fs = realloc(fs, (size_t)(cap = cap ? cap * 2 : 8) * sizeof *fs); fs[nf++] = f->name; }
  for (int i = nf - 1; i >= 0; i--) lam = term_new(TLAM, fs[i], lam, NULL);
  free(fs);
  return lam;
}

/* Substitute a datatype's declared type-param references (TPARAM, `id` = param
   index) in a constructor field type with the head's concrete param variables. */
static Type *resolve_dt_type(Type *ty, Type **params) {
  if (!ty) return type_var();                       /* bare (untyped) field */
  if (ty->kind == TPARAM) return params[ty->id];    /* datatype type param -> head var */
  if (ty->kind == TARROW) return type_arrow(resolve_dt_type(ty->a, params), resolve_dt_type(ty->b, params));
  if (ty->kind == TARG) return type_arg(resolve_dt_type(ty->a, params));
  if (ty->kind == TNOM) {
    Type *n = type_nominal(ty->name); Type **cur = &n->a;
    for (Type *k = ty->a; k; k = k->b) { *cur = type_arg(resolve_dt_type(k->a, params)); cur = &(*cur)->b; }
    return n;
  }
  return ty;                                        /* TVR / TLINK */
}
static void process_datatype(Term *t) {
  lin_ctor_prog = !quiet_forms && !parse_std;
  int arity = (t->annot) ? (int)(intptr_t)t->annot : 0;    /* (datatype (Name p..) ..) arity; default 0 */
  nominal_register(t->name, arity);                         /* declare `Name` nominal with arity */
  int m = 0; for (Term *c = t->l; c; c = c->r) m++;
  int idx = 0;
  for (Term *c = t->l; c; c = c->r, idx++) {
    int nfields = 0; for (Term *f = c->l; f; f = f->r) nfields++;
    int64_t id = lin_ctor_register(t->name, curr_ns[0] && !strchr(c->name, '.') ? lin_internf("%s.%s", curr_ns, c->name) : c->name, m, idx, nfields);
    { char *fd = NULL; size_t fl = 0;                   /* (the declared field types, for a reader: lin.h) */
      for (Term *f = c->l; f; f = f->r) { char *d1 = type_desc(f->annot); size_t l1 = strlen(d1);
        fd = realloc(fd, fl + l1 + 1); memcpy(fd + fl, d1, l1 + 1); fl += l1; free(d1); }
      lin_ctor_set_fdesc(id, fd ? fd : ""); free(fd); }
    Term *lam = scott_ctor(t->name, idx, c->l, m, id);
    /* constructor type: fresh-params -> Name p1..pk.  A field with a declared
       type (annot) contributes that type (param refs resolved); an untyped field
       (no annot) contributes a fresh polymorphic var. */
    Type *head = type_nominal(t->name); Type **hp = &head->a;
    Type **params = calloc((size_t)(arity ? arity : 1), sizeof *params);   /* the DATA's sizes, not a constant: a fixed array would silently drop parameters or fields, and a dropped field changes the type inferred */
    for (int ip = 0; ip < arity; ip++) { params[ip] = type_var(); *hp = type_arg(params[ip]); hp = &(*hp)->b; }
    Type *ct = head; Type **args = NULL; int nf = 0;
    for (Term *f = c->l; f; f = f->r) { args = realloc(args, (size_t)(nf + 1) * sizeof *args); args[nf++] = resolve_dt_type(f->annot, params); }
    for (int i = nf - 1; i >= 0; i--) ct = type_arrow(args[i], ct);  /* fields left-to-right */
    free(params); free(args);
    Term *def = term_new(TDEFX, c->name, lam, NULL); def->annot = ct;
    process_def(def);                                   /* takes ownership of lam */
  }
}

/* ---------------- NEEDED ARGUMENTS, FORCED ON ENTRY ----------------
   Needed order reduces an argument only when something observes it, and a recursion that carries a number it
   only looks at once it ends -- an accumulator -- leaves every call's step pending until then: the net holds one
   unevaluated `(add acc ...)` per call, each with the numbers it reads, and grows with the calls (measured, a
   counting loop with the compiler off: 1.4M nodes after 1000 calls, 3.1M after 2000, where the same loop comparing
   its accumulator each call stays at 3.5k).  But when every way the body can reach its value needs that argument,
   evaluating it as the call begins changes no result -- the work is needed either way, so it is done once, just
   earlier -- and each call's step then folds against the previous call's number instead of piling up.

   STRICT, precisely: S(e), the parameters the weak head normal form of e certainly needs.  A parameter itself; an
   operator of the arithmetic (an `_op` closure, num.lin) applied to all its operands: every operand; an `if`: its
   test, and what BOTH branches need; a `match`: its scrutinee, and what EVERY branch needs (less the fields it
   binds); a `let` (or a lambda applied on the spot): its body, and its value when the body needs the name; the
   definition calling itself with all its arguments: the arguments in the positions found strict, which is a
   greatest fixpoint (every position at first, dropped until none drops); any other application: its head.  A
   lambda needs nothing.  A NUMBER, precisely: a parameter given directly to an operator's `num` parameter (a
   parameter has one type in its body, and the type checker holds the program to it).
   A parameter the body needs WITHOUT its recursive call (the counter of `(if (eq n 0) ..)`) is forced by every
   call already, and never piles up; only one needed through the recursion alone is the case, and only those are
   forced, by `((if (eq p 0) I I) body)`: the `if` takes the call's place, its test reads p, and
   either branch hands the body on -- nothing of the body is copied.  Not in the file that defines `eq` itself (the
   operators' pure meanings recurse through it). */
typedef unsigned long long StMask;                  /* one bit per name below: a parameter, or a binder inside */
#define ST_BITS ((int)(sizeof(StMask) * 8))
static const char *st_nm[sizeof(StMask) * 8]; static int st_n, st_k; static const char *st_self; static StMask st_cur;
static int st_ix(const char *v) { for (int i = st_n - 1; i >= 0; i--) if (!strcmp(st_nm[i], v)) return i; return -1; }   /* (the innermost binder) */
/* an operator of the arithmetic: a typed definition whose body is an `_op` closure; its arity in *k */
static Def *st_op(const char *name, int *k) {
  Def *d = def_find(name);
  for (int i = 0; d && d->term && d->term->type == TVAR && i < ndefs; i++) d = def_find(d->term->name);   /* (an alias: `(export num)` makes `eq` name `num.eq`) */
  if (!d || !d->typed || !d->term) return NULL;
  Term *b = d->term; int a = 0;
  while (b && b->type == TLAM) { b = b->l; a++; }
  if (!b || b->type != TAPP || !b->l || b->l->type != TLAM || strcmp(b->l->name, "_op")) return NULL;
  *k = a; return d;
}
static int st_num_param(const Def *d, int i) {   /* is the operator's parameter i a `num`? */
  Type *t = d->sch.t;
  for (int j = 0; t; j++) {
    while (t && t->kind == TLINK) t = t->a;
    if (!t || t->kind != TARROW) return 0;
    if (j == i) { Type *a = t->a; while (a && a->kind == TLINK) a = a->a; return a && a->kind == TNOM && a->name && !strcmp(a->name, "num"); }
    t = t->b;
  }
  return 0;
}
static StMask st_needs(Term *e);
/* what `body` needs with `x` bound around it (x's own bit in *xn, removed from the result); with no bit left for
   x, x is not tracked: a parameter of its name is shadowed, so its bit is dropped and x counts as not needed */
static StMask st_under(const char *x, Term *body, int *xn) {
  int j = st_ix(x);
  if (st_n == ST_BITS) { *xn = 0; StMask m = st_needs(body); return j >= 0 ? m & ~(1ull << j) : m; }
  st_nm[st_n++] = x; StMask m = st_needs(body); st_n--;
  *xn = (int)(m >> st_n & 1);
  return m & ~(1ull << st_n);
}
static StMask st_fields(Term *b, int k) {   /* \f1..fk. body: what body needs, less the fields */
  if (!k) return st_needs(b);
  if (!b || b->type != TLAM) return 0;
  int j = st_ix(b->name);
  if (st_n == ST_BITS) { StMask m = st_fields(b->l, k - 1); return j >= 0 ? m & ~(1ull << j) : m; }
  st_nm[st_n++] = b->name; StMask m = st_fields(b->l, k - 1); st_n--;
  return m & ~(1ull << st_n);
}
/* a declared constructor's branch, `((\_m (\f1..fk. body)) cid)`, k its fields; any other (a match the program
   encodes itself, its fields unknown): nothing */
static StMask st_branch(Term *b) {
  if (!b || b->type != TAPP || !b->l || b->l->type != TLAM || strcmp(b->l->name, "_m") || !b->r || b->r->type != TNUM) return 0;
  const LinCtor *ci = lin_ctor_info(strtoll(b->r->name, NULL, 10));
  return ci ? st_fields(b->l->l, ci->k) : 0;
}
static StMask st_needs(Term *e) {
  if (!e) return 0;
  switch (e->type) {
  case TVAR: { int i = st_ix(e->name); return i >= 0 ? 1ull << i : 0; }
  case TLAM: case TNUM: case TFLOAT: return 0;
  case TLET: {                                       /* (let ((x v)) b): b, and v when b needs x */
    int xn; StMask m = st_under(e->name, e->r, &xn);
    if (xn) { int vn; m |= st_under(e->name, e->l, &vn); }   /* (v sees x too: a recursive let) */
    return m;
  }
  case TAPP: break;
  default: return 0;
  }
  if (e->name && !strcmp(e->name, "if") && e->l && e->l->type == TAPP)   /* ((c a) b) */
    return st_needs(e->l->l) | (st_needs(e->l->r) & st_needs(e->r));
  if (e->name && !strncmp(e->name, "match:", 6)) {   /* its scrutinee, and what every branch needs */
    StMask all = ~0ull; Term *t = e;
    while (t && t->type == TAPP && t->name && !strncmp(t->name, "match:", 6)) { all &= st_branch(t->r); t = t->l; }
    return st_needs(t) | all;
  }
  if (e->l && e->l->type == TLAM) {                  /* ((\x b) v): a let */
    int xn; StMask m = st_under(e->l->name, e->l->l, &xn);
    return xn ? m | st_needs(e->r) : m;
  }
  int na = 0; Term *h = e;
  while (h && h->type == TAPP) { na++; h = h->l; }
  Term *args[na]; h = e;
  for (int j = na - 1; j >= 0; j--) { args[j] = h->r; h = h->l; }   /* (args[0] the first) */
  if (h && h->type == TVAR && st_ix(h->name) < 0) {
    if (st_self && !strcmp(h->name, st_self)) {      /* the definition calling itself */
      StMask m = 0;
      if (na >= st_k) for (int j = 0; j < st_k; j++) if (st_cur >> j & 1) m |= st_needs(args[j]);
      return m;
    }
    int k;
    if (st_op(h->name, &k) && na == k) {             /* an operator, saturated */
      StMask m = 0; for (int j = 0; j < na; j++) m |= st_needs(args[j]); return m;
    }
  }
  return st_needs(h);
}
/* parameters given directly to an operator's `num` parameter, anywhere in e */
static StMask st_nums(Term *e) {
  if (!e) return 0;
  StMask m = 0;
  if (e->type == TAPP) {
    int na = 0; Term *h = e;
    while (h && h->type == TAPP) { na++; h = h->l; }
    int k; Def *d;
    if (h && h->type == TVAR && st_ix(h->name) < 0 && (d = st_op(h->name, &k)) && na == k) {
      Term *t = e;
      for (int j = na - 1; j >= 0; j--, t = t->l) { Term *a = t->r; int i = a->type == TVAR ? st_ix(a->name) : -1; if (i >= 0 && i < st_k && st_num_param(d, j)) m |= 1ull << i; }
    }
  }
  if (e->type == TLAM || e->type == TLET) {           /* (below a binder of a parameter's name, the name is the binder's) */
    int j = st_ix(e->name);
    StMask in = st_nums(e->l) | (e->type == TLET ? st_nums(e->r) : 0);
    return m | (j >= 0 ? in & ~(1ull << j) : in);
  }
  return m | st_nums(e->l) | st_nums(e->r);
}
static Term *strict_entry(const char *self, Term *def) {
  int k; Def *eq = st_op("eq", &k);
  if (!eq || k != 2 || !st_num_param(eq, 0) || !eq->file || (lin_parse_file && !strcmp(eq->file, lin_parse_file))) return def;
  int np = 0; Term *b = def;
  while (b && b->type == TLAM) { np++; b = b->l; }
  if (!np || np > ST_BITS) return def;               /* (more parameters than bits: left lazy) */
  b = def;
  for (int i = 0; i < np; i++) { for (int j = 0; j < i; j++) if (!strcmp(b->name, st_nm[j])) return def;   /* (a repeated binder: left lazy) */
                                  st_nm[i] = b->name; b = b->l; }
  st_n = st_k = np; st_self = self;
  StMask cur = np == ST_BITS ? ~0ull : (1ull << np) - 1, nx;
  for (;;) { st_cur = cur; nx = st_needs(b) & cur; if (nx == cur) break; cur = nx; }
  st_cur = 0; StMask own = st_needs(b);             /* (what a call needs without its recursive call: forced by the call itself) */
  StMask force = cur & ~own & st_nums(b);
  st_n = st_k = 0; st_self = NULL;
  if (!force) return def;
  Term **at = &def; for (int i = 0; i < np; i++) at = &(*at)->l;
  Term *p = def;
  for (int i = 0; i < np; i++, p = p->l) if (force >> i & 1) {
    Term *test = term_new(TAPP, "", term_new(TAPP, "", term_new(TVAR, eq->name, NULL, NULL), term_new(TVAR, p->name, NULL, NULL)), term_new(TNUM, "0", NULL, NULL));
    Term *id1 = term_new(TLAM, " u", term_new(TVAR, " u", NULL, NULL), NULL), *id2 = term_new(TLAM, " u", term_new(TVAR, " u", NULL, NULL), NULL);
    *at = term_new(TAPP, "", term_new(TAPP, "if", term_new(TAPP, "", test, id1), id2), *at);
  }
  return def;
}

/* LIBRARY NAMES.  Definitions share one table and are looked up when used, so a program naming something `snd`
   took the standard library's `snd` from under the library's own code.  Where a program and the library both define
   a name, the library's is renamed " std:<name>" and so is every use of it in the library; the program's keeps the
   name. */
static const char **shadowed; static int nshadowed, cshadowed;
static const char *std_name(const char *n) { return lin_internf(" std:%s", n); }
static void rename_free(Term *t, const char *from, const char *to, Guard *b) {
  int pushed = 0;
  for (; t; t = t->r) {
    if (t->type == TVAR) { if (!strcmp(t->name, from) && !guard_has(b, from)) t->name = to; break; }
    if (t->type == TLAM || t->type == TLET) { guard_push(b, t->name); pushed++; }
    rename_free(t->l, from, to, b);
  }
  b->count -= pushed;
}
static void rename_uses(Def *d, const char *from) {
  Guard b = {0}; const char *to = std_name(from);
  rename_free(d->term, from, to, &b);
  if (d->raw) rename_free(d->raw, from, to, &b);
  free(b.names);
}
static void keep_library_names(int me) {
  Def *d = &defs[me], *old = lookup_raw(d->name);
  if (old && old != d && old->std != d->std) {       /* a clash: the library's takes its private name */
    Def *lib = d->std ? d : old; const char *name = d->name;
    lib->name = std_name(name);
    if (nshadowed == cshadowed) shadowed = realloc(shadowed, sizeof *shadowed * (size_t)(cshadowed = cshadowed ? cshadowed * 2 : 8));
    shadowed[nshadowed++] = name;
    for (int i = 0; i < ndefs; i++) if (defs[i].std) rename_uses(&defs[i], name);
    memset(def_ix, -1, def_ixcap * sizeof *def_ix);  /* (a name changed: indexed again, in order) */
    for (int i = 0; i < ndefs; i++) def_index(i);
    return;
  }
  if (d->std) {                                      /* a later library definition: clashes and uses as above */
    for (int k = 0; k < nshadowed; k++) {
      if (!strcmp(d->name, shadowed[k])) d->name = std_name(d->name);
      rename_uses(d, shadowed[k]);
    }
  }
  def_index(me);
}

static void process_def(Term *t) {
  if (ndefs >= defcap) defs = realloc(defs, (size_t)(defcap = defcap ? defcap * 2 : 128) * sizeof(Def));
  Scheme sch; sch.nq = 0; sch.t = NULL;   /* TDEF's scheme is inferred on first reference; TDEFX's IS the annotation */
  int rec = term_refs(t->l, t->name);
  if (t->type == TDEFX) sch = scheme_all((Type *)t->annot);
  Guard b = {0}; qualify_self = t->name; qualify_free(t->l, &b); qualify_self = NULL; free(b.names);
  Def *d = &defs[ndefs++];
  d->file = lin_parse_file; d->line = lin_form_line; d->prog = !quiet_forms;
  if (curr_ns[0] && !strchr(t->name, '.')) {
    const char *qn = lin_internf("%s.%s", curr_ns, t->name);
    d->name = qn;
  } else {
    d->name = t->name;
  }
  /* A NAME DECLARED AGAIN (the latest declaration wins: a library module loaded after a program, or one that
     declares the same datatype as another).  The definitions' cached expansions may hold a VALUE MARKER for it
     (expand_def: a reference standing for the precompiled value of the definition of that name) -- read again,
     the name now finds this new definition, which has no value yet, and the marker has no body to fall back on.
     So the caches are dropped and rebuilt against the definitions as they now are; what was already compiled
     into a net keeps the definition it was compiled with. */
  if (!dsn && lookup_raw(d->name))                 /* (never under an expansion: its own cache entries are in use) */
    for (int i = 0; i < ndefs - 1; i++) {
      term_free(defs[i].expanded); defs[i].expanded = NULL;
      term_free(defs[i].expanded_sh); defs[i].expanded_sh = NULL;
    }
  d->std = parse_std;
  d->sch = sch; d->typed = (t->type == TDEFX); d->rec = rec; d->raw = NULL;
  /* A self-referential body becomes the standard fixpoint `Y (\name. body)`.  The binder carries
     `t->name` and NOT the namespace-qualified `d->name`: qualify_free runs before this def exists,
     so the body's self-references are still spelled the unqualified way. */
  if (rec) { d->raw = t->l; d->term = term_fix(t->name, strict_entry(t->name, t->l)); }   /* the fix consumes nothing: the unfixed body stays for the deferred check */
  else d->term = t->l;
  t->l = NULL;
  d->expanded = NULL; d->expanded_sh = NULL; d->compiled = NULL; d->comp_tried = 0; d->typing = 0;
  if (!dsn) keep_library_names((int)(d - defs)); else def_index((int)(d - defs));
}

#include <unistd.h>
#include <signal.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static char (*loaded_paths)[PATH_MAX];
static int n_loaded = 0, loaded_cap = 0, dir_sp = 0, dir_cap = 0;
static char (*dir_stack)[PATH_MAX];

static int is_already_loaded(const char *canon) {
  for (int i = 0; i < n_loaded; i++) if (!strcmp(loaded_paths[i], canon)) return 1;
  return 0;
}
static void mark_loaded(const char *canon) {
  if (n_loaded >= loaded_cap) loaded_paths = realloc(loaded_paths, (size_t)(loaded_cap = loaded_cap ? loaded_cap * 2 : 64) * sizeof *loaded_paths);
  snprintf(loaded_paths[n_loaded++], PATH_MAX, "%s", canon);
}

static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); int64_t sz = ftell(f); fseek(f, 0, SEEK_SET);
  char *buf = malloc((size_t)sz + 1);
  if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(buf); return NULL; }
  buf[sz] = 0; fclose(f); return buf;
}

static int resolve_path(const char *rel, char *out, size_t out_sz) {
  (void)out_sz;
  char cand[PATH_MAX];
  const char *std_dir = getenv("LIN_STD_DIR") ?: "std";
  const char *sub = !strncmp(rel, "std/", 4) ? rel + 4 : rel;
  /* A `std/`-prefixed load names a standard-library module.  A configured LIN_STD_DIR (a packaged
     /nix/store std) MUST win over a coincidental ./std in the process CWD — otherwise a checkout run
     overrides the configured std with a local one, mixing two stds and stranding private defs (e.g.
     num._padd unbound when a second num.lin is loaded on top of the configured one).  A plain relative
     load still falls through to the CWD / loading-file-relative lookup below. */
  if (rel[0] != '/' && !strncmp(rel, "std/", 4)) {
    snprintf(cand, sizeof cand, "%s/%s", std_dir, sub);
    if (access(cand, R_OK) == 0 && realpath(cand, out)) return 1;
  }
  if (rel[0] != '/' && dir_sp > 0) {
    snprintf(cand, sizeof cand, "%s/%s", dir_stack[dir_sp - 1], rel);
    if (access(cand, R_OK) == 0 && realpath(cand, out)) return 1;
  }
  if (access(rel, R_OK) == 0 && realpath(rel, out)) return 1;
  snprintf(cand, sizeof cand, "%s/%s", std_dir, sub);
  if (access(cand, R_OK) == 0 && realpath(cand, out)) return 1;
  return 0;
}

/* A LIBRARY, FOUND AS A SOURCE FILE IS (std/ffi.lin's load_lib): `std/...` in the configured standard library,
   else beside the file being read, else from the working directory -- so a game that loads std/linden runs from
   any directory, as its `(load "std/linden/linden.lin")` does.  Exported for the FFI: an effect like dlopen. */
int64_t lin_dlopen(const char *rel) {
  char full[PATH_MAX];
  void *h = NULL;
  if (rel && resolve_path(rel, full, sizeof full)) h = dlopen(full, RTLD_NOW | RTLD_GLOBAL);
  if (!h && rel) h = dlopen(rel, RTLD_NOW | RTLD_GLOBAL);
  return (int64_t)(intptr_t)h;
}
static int load_file(const char *path);
/* LAZY MODULES.  A module whose top-level forms only DEFINE (definitions, namespaces, exports, loads, opens) has
   no effect until a program names something it defines, so the prelude does not parse it: a cheap scan of its
   text lists the names loading it would define, and the first form that names one loads it -- at a form
   boundary, so no definition is mid-flight while the table grows.  Resolution is unchanged: a name is looked up
   in the same order (current namespace, opened ones newest first, then global), and a module that would supply
   the first candidate is loaded before the lookup.  So the std can grow without costing a program that does not
   use it anything. */
static int lazy_ok;                                  /* (only while loading the prelude) */
typedef struct { char *path; int loaded; } LazyMod;
static LazyMod *lzm; static int nlzm, clzm;
static const char **lzk; static int *lzv; static size_t lzcap, lzn;
static int lazy_forced(const char *full) { for (int i = 0; i < nlzm; i++) if (lzm[i].loaded && !strcmp(lzm[i].path, full)) return 1; return 0; }
static int lazy_pending(const char *full) { for (int i = 0; i < nlzm; i++) if (!lzm[i].loaded && !strcmp(lzm[i].path, full)) return 1; return 0; }
static void lz_put(const char *name, int mod) {
  if ((lzn + 1) * 2 >= lzcap) {
    const char **ok = lzk; int *ov = lzv; size_t oc = lzcap;
    lzcap = lzcap ? lzcap * 2 : 1024; lzk = calloc(lzcap, sizeof *lzk); lzv = malloc(lzcap * sizeof *lzv); lzn = 0;
    for (size_t i = 0; i < oc; i++) if (ok[i]) lz_put(ok[i], ov[i]);
    free(ok); free(ov);
  }
  for (size_t k = def_hash(name) & (lzcap - 1);; k = (k + 1) & (lzcap - 1)) {
    if (!lzk[k]) { lzk[k] = name; lzv[k] = mod; lzn++; return; }
    if (!strcmp(lzk[k], name)) { lzv[k] = mod; return; }
  }
}
static int lz_get(const char *name) {
  if (!lzcap) return -1;
  for (size_t k = def_hash(name) & (lzcap - 1); lzk[k]; k = (k + 1) & (lzcap - 1)) if (!strcmp(lzk[k], name)) return lzv[k];
  return -1;
}
static int lz_known(const char *name) { return lz_get(name) >= 0; }
/* The scan: top-level forms only, strings and comments skipped.  0 = not pure (load it now). */
static int lz_tok(const char *s, int *i, char *out, int cap) {
  while (s[*i] && (isspace((unsigned char)s[*i]) || s[*i] == ';')) { if (s[*i] == ';') while (s[*i] && s[*i] != '\n') (*i)++; else (*i)++; }
  int n = 0;
  if (s[*i] == '"') {                                  /* a string token: its text without quotes */
    (*i)++;
    while (s[*i] && s[*i] != '"') { if (s[*i] == '\\' && s[*i + 1]) (*i)++; if (n < cap - 1) out[n++] = s[*i]; (*i)++; }
    if (s[*i] == '"') (*i)++;
  } else while (s[*i] && !isspace((unsigned char)s[*i]) && s[*i] != '(' && s[*i] != ')' && s[*i] != ';') { if (n < cap - 1) out[n++] = s[*i]; (*i)++; }
  out[n] = 0; return n;
}
/* skip whitespace and comments; then, at a '(', the balanced form (strings and comments inside skipped) */
static void lz_ws(const char *s, int *i) {
  while (s[*i] && (isspace((unsigned char)s[*i]) || s[*i] == ';')) { if (s[*i] == ';') while (s[*i] && s[*i] != '\n') (*i)++; else (*i)++; }
}
static void lz_skip_form(const char *s, int *i) {
  int depth = 0;
  do {
    char c = s[*i];
    if (!c) return;
    if (c == ';') { while (s[*i] && s[*i] != '\n') (*i)++; continue; }
    if (c == '"') { (*i)++; while (s[*i] && s[*i] != '"') { if (s[*i] == '\\' && s[*i + 1]) (*i)++; (*i)++; } if (s[*i]) (*i)++; continue; }
    if (c == '(') depth++; else if (c == ')') depth--;
    (*i)++;
  } while (depth > 0);
}
static int lazy_register(const char *full, const char *src) {
  const char **names = NULL; int nn = 0, cn = 0, pure = 1;
  size_t sl = strlen(src) + 1;                         /* (a token is never longer than the text) */
  char *ns = calloc(sl, 1), *tok = malloc(sl), *arg = malloc(sl);
#define LZ_ADD(nm) do { if (nn >= cn) names = realloc(names, (size_t)(cn = cn ? cn * 2 : 64) * sizeof *names); names[nn++] = (nm); } while (0)
#define LZ_QUAL(a) (ns[0] && !strchr((a), '.') ? lin_internf("%s.%s", ns, (a)) : lin_intern((a), strlen(a)))
  for (int i = 0; pure; ) {
    lz_ws(src, &i);
    if (!src[i]) break;
    if (src[i] != '(') { pure = 0; break; }            /* a bare atom at top level: an expression */
    int start = i; i++;
    if (!lz_tok(src, &i, tok, (int)sl)) { pure = 0; break; }
    if (!strcmp(tok, "define") || !strcmp(tok, "define!")) {
      if (!lz_tok(src, &i, arg, (int)sl)) { pure = 0; break; }
      LZ_ADD(LZ_QUAL(arg));
    } else if (!strcmp(tok, "namespace")) {
      lz_tok(src, &i, arg, (int)sl);
      snprintf(ns, sl, "%s", (!strcmp(arg, "_") || !strcmp(arg, "root")) ? "" : arg);
    } else if (!strcmp(tok, "export")) {
      lz_tok(src, &i, arg, (int)sl);
      size_t al = strlen(arg); int found = 0, n0 = nn;
      for (int k = 0; k < n0; k++)
        if (!strncmp(names[k], arg, al) && names[k][al] == '.' && !strchr(names[k] + al + 1, '.') && names[k][al + 1] != '_') {
          const char *suf = names[k] + al + 1; found = 1;
          LZ_ADD(ns[0] ? lin_internf("%s.%s", ns, suf) : suf);
        }
      if (!found) pure = 0;                            /* (re-exporting another file's namespace: load it now) */
    } else if (!strcmp(tok, "datatype") || !strcmp(tok, "data")) {
      /* its constructors are definitions (and a match names them while it is being READ: see lin_ctor_demand) */
      lz_ws(src, &i);
      /* the type's name -- itself a name a program may use first, as a field's type (see parse_type_atom) */
      if (src[i] == '(') { int j = i + 1; if (lz_tok(src, &j, arg, (int)sl)) LZ_ADD(lin_intern(arg, strlen(arg))); lz_skip_form(src, &i); }
      else if (lz_tok(src, &i, arg, (int)sl)) LZ_ADD(lin_intern(arg, strlen(arg)));
      for (;;) {
        lz_ws(src, &i);
        if (!src[i] || src[i] == ')') break;
        if (src[i] == '(') { int j = i + 1; if (lz_tok(src, &j, arg, (int)sl)) LZ_ADD(LZ_QUAL(arg)); lz_skip_form(src, &i); }
        else if (lz_tok(src, &i, arg, (int)sl)) LZ_ADD(LZ_QUAL(arg)); else { pure = 0; break; }
      }
    } else if (strcmp(tok, "load") && strcmp(tok, "open")) pure = 0;   /* (a dependency loads when this module does) */
    i = start; lz_skip_form(src, &i);
  }
#undef LZ_ADD
#undef LZ_QUAL
  free(ns); free(tok); free(arg);
  if (!pure || !nn) { free(names); return 0; }
  if (nlzm >= clzm) lzm = realloc(lzm, (size_t)(clzm = clzm ? clzm * 2 : 32) * sizeof *lzm);
  lzm[nlzm] = (LazyMod){ strdup(full), 0 };
  for (int k = 0; k < nn; k++) lz_put(names[k], nlzm);
  nlzm++; free(names);
  return 1;
}
/* Load what a name, as a program spells it here, would resolve to -- if a pending module supplies the first
   candidate in lookup order. */
static int lazy_try(const char *cand) {               /* 1: this candidate settles the lookup */
  { Def *d = lookup_raw(cand); if (d && !(parse_std && d->prog && !d->std)) return 1; }   /* (the library's own reads are not the program's) */
  int m = lz_get(cand);
  if (m < 0 || lzm[m].loaded) return 0;
  lzm[m].loaded = 1;
  int sq = quiet_forms, sl = lazy_ok; const char *prev_ns = curr_ns; int prev_open = n_open_ns;
  quiet_forms = 1; lazy_ok = 1;                        /* (its own dependencies stay lazy) */
  char path[PATH_MAX]; snprintf(path, sizeof path, "%s", lzm[m].path);
  form_nest++; load_file(path); form_nest--;         /* (a library module: the key covers the library) */
  quiet_forms = sq; lazy_ok = sl; curr_ns = prev_ns; n_open_ns = prev_open;
  return 1;
}
static void lazy_demand(const char *name) {
  if (!nlzm || !name || !*name) return;
  if (strchr(name, '.')) { lazy_try(name); return; }
  if (curr_ns[0] && lazy_try(dotted(curr_ns, name))) return;
  { Def *d = lookup_raw(name); if (d && d->prog && !(parse_std && !d->std)) return; }   /* (the program's own: def_find takes it first) */
  for (int o = n_open_ns - 1; o >= 0; o--) if (lazy_try(dotted(open_ns[o], name))) return;
  lazy_try(name);
}
static void lazy_demand_term(const Term *t) {
  for (; t; t = t->r) {                                /* (iterating the right spine: long applications are deep there) */
    if (t->type == TVAR) { lazy_demand(t->name); return; }
    lazy_demand_term(t->l);
  }
}
static void load_std(void) {
  const char *std = getenv("LIN_STD") ? getenv("LIN_STD") : "std/std.lin";
  quiet_forms = 1;
  lin_out = fopen("/dev/null", "w");
  lazy_ok = !getenv("LIN_EAGER_STD");
  lin_ctor_demand = lazy_demand;
  int ok = load_file(std);
  lazy_ok = 0;
  if (lin_out) fclose(lin_out);
  lin_out = NULL;
  quiet_forms = 0;
  if (!ok) fprintf(stderr, "warning: standard library not found at '%s'\n", std);
}

static int building = 0;
static Term *build_term = NULL;
/* The READER's last delivery while building was an error, i.e. the program's final form never parsed.
   A build compiles the LAST expression of the file (`build_term`), so building a truncated prefix would
   ship an artifact for a program the interpreter refuses -- measured: test/types.lin ends in an
   unterminated `(1`, the interpreter reports `parse error: missing ')'` as that form's outcome, and the
   artifact printed the 500 of the form BEFORE it.  A read error a LATER form supersedes is harmless:
   the interpreter continues form by form, and so does the build. */
static int build_read_err = 0;

static int run_line_file(const char *path) {
  Net net; if (!net_load_line(&net, path)) return 0;
  /* A v8 container carries the DOMAIN of its result (the build's type of it): a float is a numeral, so the
     structure alone cannot say "float".  An older one carries none, and readback decodes what the structure
     determines by itself. */
  run_and_report(&net, lin_line_domain); net_free(&net); return 1;
}

/* A `define!` is checked against its body once the file defining it has been read: an annotation is also how a
   definition names one that comes LATER (mutual recursion), so at its own form the later one does not exist yet. */
typedef struct { int def; Type *annot; const char *file; int line; } AnnotCheck;
static AnnotCheck *annq; static int nannq, cannq;
static void annot_queue(int def, Type *annot) {
  if (nannq == cannq) annq = realloc(annq, (size_t)(cannq = cannq ? cannq * 2 : 16) * sizeof *annq);
  annq[nannq++] = (AnnotCheck){def, annot, lin_parse_file, lin_form_line};
}
/* final: the file is read, so every name exists.  Before that (an expression about to run) a check that meets a
   name not yet defined waits for the end of the file; any other verdict is given now, before the definition runs. */
static void annot_flush(int from, int final) {
  int keep = from;
  for (int i = from; i < nannq; i++) {
    Def *d = &defs[annq[i].def]; char err[512];
    const char *bare = strrchr(d->name, '.'); bare = bare ? bare + 1 : d->name;
    int ok = type_check_annot(bare, d->rec, d->raw ? d->raw : d->term, annq[i].annot, err, sizeof err);
    if (!ok && !final && !strncmp(err, "unbound variable", 16)) { annq[keep++] = annq[i]; continue; }
    if (!ok) {
      char wb[400];
      lin_errors++;
      if (annq[i].file) printf("error: '%s' does not have the type it states: %s (at %s)\n", d->name, err, lin_type_where(wb, sizeof wb, annq[i].line));
      else printf("error: '%s' does not have the type it states: %s (at line %d)\n", d->name, err, annq[i].line);
    }
  }
  nannq = keep;
}
static void export_namespace(const char *name);   /* (export <ns>) re-export */
static void form_cb(Term *t, const char *perr, void *ud) {
  (void)ud;
  if (io_suspended) { term_free(t); return; }   /* (a suspended form has not finished: nothing after it runs yet) */
  if (perr) { build_read_err = 1; lin_errors++; form_bad = 1; printf("error: %s\n", perr); return; }
  build_read_err = 0;
  if (t->type == TDEF || t->type == TDEFX || (t->type != TLOAD && t->type != TNS && t->type != TOPEN && t->type != TEXPORT && t->type != TDATATYPE))
    lazy_demand_term(t->type == TDEF || t->type == TDEFX ? t->l : t);   /* (what this form names, loaded first) */
  if (t->type == TLOAD) {
    if (lin_form_key && !form_nest && strncmp(t->name, "std/", 4)) form_bad = 1;   /* (another source file: not in the key) */
    form_nest++; if (!load_file(t->name)) { lin_errors++; form_bad = 1; printf("error: cannot load '%s'\n", t->name); } form_nest--;
  }
  else if (t->type == TNS) set_namespace(t->name);
  else if (t->type == TOPEN) open_namespace(t->name);
  else if (t->type == TEXPORT) export_namespace(t->name);
  else if (t->type == TDEFX) {
    Type *annot = (Type *)t->annot;
    process_def(t);
    /* the standard library's annotations DECLARE representations (a list is its Scott encoding, a float its
       bits): what they state is the abstraction, not what the body derives, so those stay trusted */
    if (!(quiet_forms || parse_std)) annot_queue(ndefs - 1, annot);
  }
  else if (t->type == TDEF) process_def(t);
  else if (t->type == TDATATYPE) process_datatype(t);
  else if (building) { if (build_term) term_free(build_term); build_term = term_copy(t); }
  else { if (nannq) annot_flush(0, 0); eval_form(t); }
  term_free(t);
}

/* (export <ns>): re-export every public member of `ns` into the current namespace, mirroring hand-written `(define! y ns.y)` aliases but preserving each scheme + recursion metadata so exported names reduce exactly as their qualified originals */
static void export_namespace(const char *name) {
  if (!name || !*name) return;
  const char *pfx = lin_internf("%s.", name);
  int pflen = (int)strlen(pfx);
  /* Re-export by routing each public member through process_def as the exact `(define x ns.x)` alias shape the hand-written modules used, so each gets identical type-checking/qualification/precompile (avoiding closure-bake differences).  Collect names first so appending can't invalidate iteration */
  static const char **out; static int outcap = 0;
  int nout = 0;
  for (int i = 0; i < ndefs; i++) {
    const char *dn = defs[i].name;
    if (strncmp(dn, pfx, (size_t)pflen)) continue;
    const char *suffix = dn + pflen;
    if (!*suffix || strchr(suffix, '.')) continue;          /* only direct members */
    if (suffix[0] == '_') continue;                         /* `_`-prefixed = private */
    if (nout >= outcap) out = realloc(out, (size_t)(outcap = outcap ? outcap * 2 : 64) * sizeof *out);
    out[nout++] = suffix;
  }
  for (int k = 0; k < nout; k++) {
    /* A library module loaded LAZILY stands for one the prelude loaded before the program: its exports are
       older than anything the program defined, so they never shadow a name the program gave a meaning to
       (measured: a program's own `(datatype List (nil) (cons ..))` read as the core's list after a later form
       made std load list.lin). */
    Def *prev = quiet_forms ? lookup_raw(out[k]) : NULL;
    if (prev && prev->prog && !(parse_std && !prev->std)) continue;
    const char *fullname = lin_internf("%s.%s", name, out[k]);
    process_def(term_new(TDEF, out[k], term_new(TVAR, fullname, NULL, NULL), NULL));
  }
}

/* Is this (resolved) file the standard library's -- under its directory, however the load spelled it (`std/num.lin`,
   or `num.lin` from inside another std module)? */
static int in_std_dir(const char *full) {
  static char root[PATH_MAX]; static int have = -1;
  if (have < 0) { const char *d = getenv("LIN_STD_DIR") ?: "std"; have = realpath(d, root) != NULL; }
  size_t l = strlen(root);
  return have && !strncmp(full, root, l) && full[l] == '/';
}
static int load_file(const char *path) {
  if (!building && run_line_file(path)) return 1;
  char full[PATH_MAX];
  if (!resolve_path(path, full, sizeof full)) return 0;
  if (is_already_loaded(full) || lazy_pending(full)) return 1;
  char *src = read_file(full);
  if (!src) return 0;
  if (lazy_ok && !lazy_forced(full) && lazy_register(full, src)) { free(src); return 1; }   /* a pure module: read when a program names it */
  mark_loaded(full);
  char dir[PATH_MAX]; snprintf(dir, sizeof dir, "%s", full);
  char *last_slash = strrchr(dir, '/');
  if (last_slash) *last_slash = '\0'; else snprintf(dir, sizeof dir, ".");
  if (dir_sp >= dir_cap) dir_stack = realloc(dir_stack, (size_t)(dir_cap = dir_cap ? dir_cap * 2 : 16) * sizeof *dir_stack);
  snprintf(dir_stack[dir_sp++], PATH_MAX, "%s", dir);
  const char *prev_ns = curr_ns; int prev_n_open = n_open_ns;
  const char *prev_file = lin_parse_file; lin_parse_file = lin_intern(path, strlen(path));
  int prev_std = parse_std; lin_ctor_std = parse_std = in_std_dir(full);
  int q0 = nannq;
  parse_forms(src, form_cb, NULL);
  annot_flush(q0, 1);
  lin_parse_file = prev_file; lin_ctor_std = parse_std = prev_std;
  curr_ns = prev_ns; n_open_ns = prev_n_open;
  if (dir_sp > 0) dir_sp--;
  free(src);
  return 1;
}

/* AOT decision search (std — not core).  The artifact is the deliverable, so a build-time decision is made by
 * building the candidates and measuring them: the work the runtime still has to do (the residual's own reduction
 * -- what "AOT moved the work out" means) and how many bytes ship.  The candidate space is a row list, not a chain
 * of ifs; `LIN_AOT_SEARCH=1` explores it and ships the winner, with every candidate's numbers. */

typedef struct { const char *name; const char *egraph; const char *rules; int precompile; } AotCand;

/* Predcompiling a def means EVALUATING it the first time it is referenced.  Under needed order that
   buys nothing -- the def's body is a thunk until something demands it, so what gets baked is the
   term -- while it hides the body from the e-graph pass, which is measured on the expanded term.  The
   default therefore stays textual, and the precompiling shape remains a searchable row. */
static const AotCand aot_default_cand = { "default", NULL, NULL, 0 };
static const AotCand aot_cands[] = {
  /* name           e-graph   rules   precompile */
  { "default",      NULL,     NULL,   0 },
  { "precompiled",  NULL,     NULL,   1 },
  { "no-egraph",    "off",    NULL,   0 },
  { "rules=eta",    NULL,     "eta",  0 },
};
#define AOT_NCANDS ((int)(sizeof aot_cands / sizeof aot_cands[0]))

typedef struct { int64_t bytes, rsteps; int compiled, residual, aot_steps; int ok; } AotStats;

/* forget everything a previous candidate baked: a define's expansion and its precompiled net */
static void aot_reset_defs(void) {
  for (int i = 0; i < ndefs; i++) {
    Def *d = &defs[i];
    term_free(d->expanded); d->expanded = NULL;
    term_free(d->expanded_sh); d->expanded_sh = NULL;
    if (d->compiled) { net_free(d->compiled); free(d->compiled); d->compiled = NULL; }
    d->comp_tried = 0;
  }
}

static void aot_apply_cand(const AotCand *c) {
  if (c->egraph && !strcmp(c->egraph, "off")) setenv("LIN_NO_EGRAPH", "1", 1);
  else unsetenv("LIN_NO_EGRAPH");
  if (c->rules) setenv("LIN_EGRULES", c->rules, 1); else unsetenv("LIN_EGRULES");
  if (c->precompile) unsetenv("LIN_PRECOMPILE"); else setenv("LIN_PRECOMPILE", "0", 1);
}

/* one full pipeline: expand -> optimize -> compile -> build-time reduce -> compact -> save, then
   measure the artifact by loading it back and reducing it (the path a user's `./prog` takes, and
   effect-free: net_reduce never runs an effect) */
static int aot_run(const AotCand *c, Term *build_term, const char *out_f, AotStats *st) {
  char err[512];
  memset(st, 0, sizeof *st);
  aot_apply_cand(c);
  aot_reset_defs();
  Net net; net_init(&net, 1 << 10);
  /* AOT: run the reduction the runtime would otherwise run, and bake whatever is left.  Needed order stops at the
     first effect or observation, so the artifact keeps only what genuinely needs the runtime, and a Y-knot is left
     as the cycle it is instead of being unrolled to a guessed bound.  AN OBSERVING BUILD KEEPS THE WORK IT DID, and
     what it observed is not made here: the fold that needs it declines (io.c's one gate) and the redex it declined
     STAYS in the net (std/drivers/arith.c, the rule a precompiled def's free operands already had), so the artifact
     folds it at run time, after the observation its own environment makes -- one pass, and the partial evaluation
     ships.  Measured without the gate: `lin build` of test/runtime_ffi.lin ran the program's own `getenv` and froze
     the answer (built with N=2 the artifact printed 3 for every N; built without N it printed 1 where the
     interpreter prints 7).  Against discarding the whole net and recompiling: test/runtime_ffi.lin 483 -> 204 ms
     with the artifact's own work falling from 106 reduce steps to 1, and test/build_observe.lin 5953 -> 193 ms with
     498739 steps -> 1. */
  lin_build_observed = 0;
  int64_t baked = reduce_term(build_term, &net, 1, DEPTH_BUILD, STEP_LIMIT, &st->compiled, err, sizeof err);
  if (baked < 0) { fprintf(stderr, "error: %s\n", err); net_free(&net); return 0; }
  st->aot_steps = (int)baked; st->residual = net.nn;
  if (!net_save_line(&net, out_f)) { net_free(&net); return 0; }
  FILE *f = fopen(out_f, "rb");
  if (f) { fseek(f, 0, SEEK_END); st->bytes = ftell(f); fclose(f); }
  Net run;
  st->rsteps = -1;
  if (net_load_line(&run, out_f)) {
    lin_build_depth++;
    st->rsteps = net_reduce(&run, STEP_LIMIT);
    lin_build_depth--;
    net_free(&run);
  }
  net_free(&net);
  st->ok = 1;
  return 1;
}

/* the objective: the work left for the runtime first (an AOT build exists to remove it), the bytes
   shipped second.  `LIN_AOT_OBJ=bytes` flips the priority for deployment-size questions. */
static int aot_better(const AotStats *a, const AotStats *b, int bytes_first) {
  if (!b->ok) return 1;
  if (!a->ok) return 0;
  if (bytes_first) {
    if (a->bytes != b->bytes) return a->bytes < b->bytes;
    return a->rsteps < b->rsteps;
  }
  if (a->rsteps != b->rsteps) return a->rsteps < b->rsteps;
  return a->bytes < b->bytes;
}

static int aot_search(Term *build_term, const char *out_f) {
  int bytes_first = getenv("LIN_AOT_OBJ") && !strcmp(getenv("LIN_AOT_OBJ"), "bytes");
  int nc = 1, best = -1;
  AotStats best_st; memset(&best_st, 0, sizeof best_st);
  char tmp[4096];
  if (getenv("LIN_AOT_SEARCH")) nc = AOT_NCANDS;
  for (int i = 0; i < nc; i++) {
    const AotCand *c = (nc == 1) ? &aot_default_cand : &aot_cands[i];
    snprintf(tmp, sizeof tmp, "%s.cand%d", out_f, i);
    AotStats st;
    if (!aot_run(c, build_term, tmp, &st)) { remove(tmp); continue; }
    if (getenv("LIN_PASSES"))
      fprintf(stderr, "[aot]   candidate %-12s artifact=%" PRId64 " B, runtime=%" PRId64 " steps, compile=%d nodes\n",
              c->name, st.bytes, st.rsteps, st.compiled);
    if (best < 0 || aot_better(&st, &best_st, bytes_first)) { best_st = st; best = i; }
    else remove(tmp);
  }
  if (best < 0) { fprintf(stderr, "error: no candidate produced an artifact\n"); return 1; }
  snprintf(tmp, sizeof tmp, "%s.cand%d", out_f, best);
  if (rename(tmp, out_f) != 0) { fprintf(stderr, "error: cannot write '%s'\n", out_f); return 1; }
  if (getenv("LIN_PASSES") && best_st.ok)
    fprintf(stderr, "[aot] chosen %s: artifact=%" PRId64 " B, residual=%d nodes, runtime=%" PRId64 " reduce steps "
                    "(effects excluded), compile=%d nodes\n",
            (nc == 1) ? aot_default_cand.name : aot_cands[best].name, best_st.bytes, best_st.residual,
            best_st.rsteps, best_st.compiled);
  return 0;
}

static int do_build(const char *in_f, const char *out_f) {
  building = 1; build_term = NULL; build_read_err = 0;
  if (!load_file(in_f)) { fprintf(stderr, "error: cannot read '%s'\n", in_f); return 1; }
  /* The interpreter REFUSES a final form it cannot read (it reports the reader's error as that
     form's outcome), so a build must refuse it too: the expression it would compile is an earlier
     form, i.e. a different program.  Agreeing on refusing is the only honest agreement here. */
  if (build_read_err) { fprintf(stderr, "error: cannot build '%s': its last form did not parse\n", in_f); return 1; }
  if (!build_term && def_find("main")) build_term = term_new(TVAR, "main", NULL, NULL);
  if (!build_term) { fprintf(stderr, "error: no expression to build in '%s'\n", in_f); return 1; }
  char err[512]; Scheme sch;
  if (!type_check(build_term, &sch, err, sizeof err)) { fprintf(stderr, "error: %s\n", err); return 1; }
  lin_line_domain = type_domain(sch.t);           /* the artifact says what its result MEANS (a float is a numeral) */
  build_sch = &sch;                    /* the AOT pass point is handed the types the compiler inferred */
  /* The artifact is the deliverable, so the build's decisions are the ones the measurements choose. */
  int rc = aot_search(build_term, out_f);
  term_free(build_term);
  building = 0; build_term = NULL;
  return rc;
}

static Term *first_form;

static void cap_cb(Term *t, const char *perr, void *ud) {
  (void)ud;
  if (perr) printf("error: %s\n", perr);
  else if (!first_form) first_form = t;
  else term_free(t);
}

static void do_type(const char *expr) {
  first_form = NULL; parse_forms(expr, cap_cb, NULL); if (!first_form) return;
  lazy_demand_term(first_form);                    /* (a library name it uses: its module is read now) */
  Scheme sch; char err[512];
  if (type_check(first_form, &sch, err, sizeof err)) { scheme_print(&sch); putchar('\n'); }
  else printf("error: %s\n", err);
  term_free(first_form);
}

static void do_goi(const char *expr) {
  first_form = NULL; parse_forms(expr, cap_cb, NULL); if (!first_form) return;
  Term *ex = expand_defs(first_form); Net net; net_init(&net, 1 << 10); char err[512];
  if (compile(ex, &net, err, sizeof err)) {
    long long d1 = goi_det(&net); net_reduce(&net, STEP_LIMIT);
    printf("goi: before %lld, after %lld\n", d1, goi_det(&net));
  } else printf("error: %s\n", err);
  net_free(&net); term_free(ex); term_free(first_form);
}

static int paren_balance(const char *s, int *in_str) {
  int bal = 0;
  for (int i = 0; s[i]; i++) {
    if (*in_str) { if (s[i] == '\\' && s[i + 1]) i++; else if (s[i] == '"') *in_str = 0; continue; }
    if (s[i] == ';') break;
    if (s[i] == '"') { *in_str = 1; continue; } if (s[i] == '(') bal++; else if (s[i] == ')') bal--;
  }
  return bal;
}

static void repl(void) {
  char *buf = NULL, *line = NULL; size_t buf_cap = 0, line_cap = 0;
  int buf_len = 0, depth = 0, in_str = 0;
  printf("lin 0.1 - interaction combinator language\n");
  printf("commands: :type <expr>  :goi <expr>  :load <file>  :help  :q\n");
  for (;;) {
    printf(depth > 0 || in_str ? "...  " : "lin> ");
    fflush(stdout);
    if (getline(&line, &line_cap, stdin) < 0) break;
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = 0;

    if (depth == 0 && !in_str) {
      if (!len) continue;
      if (!strcmp(line, ":q") || !strcmp(line, ":quit")) break;
      if (!strcmp(line, ":help")) {
        printf("(\\x body) lambda | (f a b) app | (let ((x v)) b) | (define n t) | 123 Scott\n");
        continue;
      }
      if (!strncmp(line, ":load ", 6) || !strncmp(line, ":l ", 3)) {
        const char *p = line + (line[2] == ' ' ? 3 : 6); while (*p == ' ') p++;
        if (!load_file(p)) printf("error: cannot read '%s'\n", p);
        continue;
      }
      if (!strncmp(line, ":type ", 6) || !strncmp(line, ":t ", 3)) {
        const char *p = line + (line[2] == ' ' ? 3 : 6); while (*p == ' ') p++;
        do_type(p); continue;
      }
      if (!strncmp(line, ":goi ", 5)) { do_goi(line + 5); continue; }
    }

    int delta = paren_balance(line, &in_str);
    depth += delta;
    if (depth < 0) depth = 0;

    if (buf_len + (int)len + 2 > (int)buf_cap) buf = realloc(buf, buf_cap = (size_t)(buf_len + (int)len + 2) * 2);
    memcpy(buf + buf_len, line, len);
    buf_len += len;
    buf[buf_len++] = '\n';
    buf[buf_len] = 0;

    if (depth == 0 && !in_str) {
      parse_forms(buf, form_cb, NULL); annot_flush(0, 1);
      buf_len = 0;
    }
  }
}

int lin_threads = 0;
int lin_errors = 0;

static void print_usage(const char *prog) {
  printf("usage: %s [options] [files...]\n"
         "       %s build <file.lin> [-o <file.line>] [-t threads]\n"
         "options:\n"
         "  -e, --eval <expr>     evaluate an expression\n"
         "  -t, --threads <n>     threads for parallel work (default: all cores)\n"
         "  -b, --bench           print timings\n"
         "      --explain         report, at exit, each call the function compiler declined and why\n"
         "  -h, --help            this text\n"
         "  -v, --version         the version\n", prog, prog);
}

/* THE PROGRAM, FROM THE CACHE.  The key is everything the program's answers can depend on: its text, the library
   and drivers on disk, this binary, and the settings in the environment (not the thread count: a pure program's
   answer does not depend on it). */
#include <dirent.h>
#include <sys/stat.h>
extern char **environ;
static uint64_t key_mix(uint64_t h, const void *p, size_t n) { const unsigned char *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL; return h; }
static uint64_t key_stat(uint64_t h, const char *path) {
  struct stat st; if (stat(path, &st)) return key_mix(h, "?", 1);
  h = key_mix(h, path, strlen(path)); h = key_mix(h, &st.st_size, sizeof st.st_size);
  h = key_mix(h, &st.st_mtim, sizeof st.st_mtim); return h;
}
static uint64_t key_dir(uint64_t h, const char *dir) {   /* (names in directory order: a reordering is a miss, never a wrong hit) */
  DIR *d = opendir(dir); if (!d) return key_mix(h, "!", 1);
  for (struct dirent *e; (e = readdir(d)); ) {
    if (e->d_name[0] == '.') continue;
    const char *p = lin_internf("%s/%s", dir, e->d_name);
    h = key_stat(h, p);
  }
  closedir(d); return h;
}
static uint64_t program_key(const char *src) {
  uint64_t h = 1469598103934665603ULL;
  h = key_mix(h, "lin-form-1", 10);
  h = key_mix(h, src, strlen(src));
  h = key_stat(h, "/proc/self/exe");
  const char *sd = getenv("LIN_STD_DIR") ?: "std";
  h = key_dir(h, sd); h = key_dir(h, lin_internf("%s/drivers", sd)); h = key_dir(h, lin_internf("%s/runtime", sd));
  for (char **e = environ; e && *e; e++) if (!strncmp(*e, "LIN_", 4) && strncmp(*e, "LIN_THREADS=", 12) && strncmp(*e, "LIN_CACHE_DEBUG=", 16)) h = key_mix(h, *e, strlen(*e));
  return h ? h : 1;
}
/* THE CACHE FIRST.  A run the program cache can answer needs none of the library: its compiled units are the
   whole program.  So before the std is read (most of a short run's start-up: every module's file is opened
   to register its names), the record is looked for where the function compiler keeps it, and if it is there
   the two drivers a recall needs -- the compiler's, which runs the units, and readback, which prints -- are
   loaded and asked.  Returns 1 when every expression was answered; otherwise *nprinted say how many were. */
static int full_run_env(void);
static uint64_t program_key(const char *src);
static int cache_first(const char *path, int *nprinted) {
  *nprinted = 0;
  if (full_run_env()) return 0;
  char full[PATH_MAX]; char *src;
  if (!resolve_path(path, full, sizeof full) || !(src = read_file(full))) return 0;
  if (!strncmp(src, "#!", 2) && strstr(path, ".line")) { free(src); return 0; }
  uint64_t key = program_key(src); free(src);
  const char *env = getenv("LIN_NATIVE_CACHE"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  const char *dir = env && env[0] ? env : xdg && xdg[0] ? lin_internf("%s/lin/native", xdg)
                  : home && home[0] ? lin_internf("%s/.cache/lin/native", home) : lin_internf("/tmp/lin-native-%u", (unsigned)getuid());
  struct stat st;
  if (stat(lin_internf("%s/form-%016llx.txt", dir, (unsigned long long)key), &st)) return 0;
  if (!lin_driver_load("readback") || !lin_driver_load("fn") || !form_recall) return 0;
  int idx = 0;
  for (;; idx++) {
    int64_t w; int kind, dom;
    int r = form_recall(key, idx, lin_threads, &w, &kind, &dom);
    if (r == 0 && idx > 0) { if (getenv("LIN_CACHE_DEBUG")) fprintf(stderr, "[cache] %d expression%s run from compiled units\n", idx, idx == 1 ? "" : "s"); return 1; }
    if (r <= 0) break;
    Net net; net_init(&net, 16);
    Port v = kind == 3 ? net_alloc_bool(&net, w != 0) : net_alloc_scott(&net, w);
    net_link(&net, (Port){0, 0}, v, 0);
    lin_result_desc = NULL;
    run_and_report(&net, dom);
    net_free(&net);
  }
  *nprinted = idx;
  return 0;
}
static int full_run_env(void) {
  /* (a diagnostic setting, or one that changes how a program is run, asks for the run in full) */
  static const char *const full_run[] = { "LIN_FN_", "LIN_NO_", "LIN_DUMP_", "LIN_GPU_", "LIN_AOT_", "LIN_NATIVE_DEBUG=", "LIN_TRACE=", "LIN_STEPS=",
    "LIN_LEAKCHECK=", "LIN_WAVE_STATS=", "LIN_PASSES=", "LIN_EGRULES=", "LIN_PRECOMPILE=", "LIN_READBACK=", "LIN_EAGER_STD=" };
  for (char **e = environ; e && *e; e++) if (!strncmp(*e, "LIN_", 4))
    for (int k = 0; k < N_OF(full_run); k++) if (!strncmp(*e, full_run[k], strlen(full_run[k]))) return 1;
  return 0;
}
static int cache_printed;   /* expressions cache_first already answered (and printed) */
static int load_main_file(const char *path) {
  char full[PATH_MAX]; char *src;
  int dbgc = getenv("LIN_CACHE_DEBUG") != NULL;
  /* (a diagnostic setting, or one that changes how a program is run, asks for the run in full) */
  if (full_run_env()) return load_file(path);
  if (!form_recall || !resolve_path(path, full, sizeof full) || !(src = read_file(full))) return load_file(path);
  if (!strncmp(src, "#!", 2) && strstr(path, ".line")) { free(src); return load_file(path); }   /* (an artifact) */
  uint64_t key = program_key(src); free(src);
  int idx = cache_printed;
  for (; !cache_printed; idx++) {                    /* (cache_first answered some and stopped: the rest is evaluated) */
    int64_t w; int kind, dom;
    int r = form_recall(key, idx, lin_threads, &w, &kind, &dom);
    if (r == 0 && idx > 0) { if (dbgc) fprintf(stderr, "[cache] %d expression%s run from compiled units\n", idx, idx == 1 ? "" : "s"); return 1; }   /* every expression ran from its compiled unit */
    if (r <= 0) break;
    Net net; net_init(&net, 16);
    Port v = kind == 3 ? net_alloc_bool(&net, w != 0) : net_alloc_scott(&net, w);
    net_link(&net, (Port){0, 0}, v, 0);
    lin_result_desc = NULL;
    run_and_report(&net, dom);
    net_free(&net);
  }
  form_skip = idx; form_count = 0; form_bad = 0; lin_form_key = key;
  int ok = load_file(path);
  lin_form_key = 0;
  if (dbgc) fprintf(stderr, "[cache] %s\n", ok && !form_bad && form_count > 0 ? "evaluated; offered to the cache" : "evaluated; not cacheable");
  if (ok && !form_bad && form_count > 0 && form_commit) form_commit(key, form_count);
  return ok;
}

/* THE LIST TYPE IS A DATATYPE, the core's own: `list a` is `(cons h t)` or `nil`, declared here before any
   source is read, so a string literal (src/parse.c), a list built by a driver and one built by std/list.lin are
   values of ONE declared datatype -- matched by `match`, typed by the checker, taken apart by the compiler as
   data like any other.  `cons` is its first constructor and `nil` its second, the order the list encoding has
   always had (a cell is `\c.\n.((c h) t)`, the end `\c.\n.n`).  The names live in the namespace `list`. */
int64_t lin_list_cons_id, lin_list_nil_id;
static void builtin_list(void) {
  const char *sv = curr_ns; set_namespace("list"); int sq = quiet_forms; quiet_forms = 1;   /* (the language's, not the program's) */
  parse_forms("(datatype (list a) (cons (h a) (t list a)) (nil))", form_cb, NULL);
  curr_ns = sv;
  export_namespace("list");                          /* `cons` and `nil`, bare, with or without std */
  quiet_forms = sq;
  lin_list_cons_id = lin_ctor_lookup("list.cons"); lin_list_nil_id = lin_ctor_lookup("list.nil");
}

/* The native cache (compiled units, kernels, a program's forms) where the drivers look for it: LIN_NATIVE_CACHE,
   else XDG_CACHE_HOME or HOME's .cache.  When that one cannot be made -- a build sandbox's HOME is
   /homeless-shelter, unwritable -- every compile would fail and every program fall to the net, which is right
   but can be minutes where it was milliseconds (test/seq.lin, measured).  Then the cache is the temporary
   directory's instead, said once through LIN_NATIVE_CACHE so every driver agrees. */
static void native_cache_check(void) {
  const char *env = getenv("LIN_NATIVE_CACHE"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  if (env && env[0]) return;
  const char *dir = xdg && xdg[0] ? lin_internf("%s/lin/native", xdg) : home && home[0] ? lin_internf("%s/.cache/lin/native", home) : NULL;
  if (dir) {
    size_t L = strlen(dir) + 1; char p[L]; memcpy(p, dir, L);
    for (char *c = p + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(p, 0700); *c = '/'; }
    mkdir(p, 0700);
    if (!access(dir, W_OK)) return;
  }
  const char *tmp = getenv("TMPDIR");
  const char *fb = lin_internf("%s/lin-native-%u", tmp && tmp[0] ? tmp : "/tmp", (unsigned)getuid());
  mkdir(fb, 0700);
  setenv("LIN_NATIVE_CACHE", fb, 1);
}

int main(int argc, char **argv) {
  bump_stack(argv);
  stack_watch();
  native_cache_check();
  lin_domains_init();
  builtin_list();
  /* No driver is loaded by default: the core runs pure Lin, and a program asks for an accelerator
     with `(set_driver "simd")` / `(load "std/drivers/...")`.  std/std.lin activates std/drivers/
     arith.lin, which is where the shared scalar-op table comes from. */
  lin_set_self_path(argv[0]);
  if (getenv("LIN_STEPS")) STEP_LIMIT = atoll(getenv("LIN_STEPS"));
  if (getenv("LIN_THREADS")) lin_threads = atoi(getenv("LIN_THREADS"));
  set_omp_th(lin_threads); if (!lin_threads && !getenv("OMP_NUM_THREADS")) set_omp_th(1);

  if (argc > 1 && (!strcmp(argv[1], "build") || !strcmp(argv[1], "--build"))) {
    load_std();
    if (argc < 3) { fprintf(stderr, "usage: lin build <file.lin> [-o <file.line>]\n"); return 1; }
    const char *in_f = argv[2], *out_f = NULL;
    for (int i = 3; i < argc; i++) {
      if (!strcmp(argv[i], "-o") && i + 1 < argc) out_f = argv[++i];
      else if (!strcmp(argv[i], "-t") && i + 1 < argc) set_omp_th(lin_threads = atoi(argv[++i]));
    }
    char auto_out[PATH_MAX];
    if (!out_f) {
      snprintf(auto_out, sizeof auto_out, "%s", in_f);
      char *dot = strrchr(auto_out, '.');
      if (dot && !strcmp(dot, ".lin")) strcpy(dot, ".line");
      else snprintf(auto_out + strlen(auto_out), sizeof auto_out - strlen(auto_out), ".line");
      out_f = auto_out;
    }
    return do_build(in_f, out_f);
  }

  if (argc == 2 && run_line_file(argv[1])) return 0;
  if (argc == 2 && argv[1][0] != '-' && cache_first(argv[1], &cache_printed)) return 0;
  load_std();
  int ran_eval = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { print_usage(argv[0]); return 0; }
    if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) { printf("lin 0.1\n"); return 0; }
    if (!strcmp(argv[i], "-b") || !strcmp(argv[i], "--bench")) { bench_mode = 1; continue; }
    if (!strcmp(argv[i], "--explain")) { setenv("LIN_FN_REPORT", "1", 1); continue; }   /* (std/drivers/fn.c: THE DECLINE REPORT) */
    if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--threads")) {
      if (++i >= argc) { fprintf(stderr, "error: -t requires an argument\n"); return 1; }
      set_omp_th(lin_threads = atoi(argv[i]));
      continue;
    }
    if (!strcmp(argv[i], "-e") || !strcmp(argv[i], "--eval")) {
      if (++i >= argc) { fprintf(stderr, "error: -e requires an argument\n"); return 1; }
      parse_forms(argv[i], form_cb, NULL); annot_flush(0, 1); ran_eval = 1; continue;
    }
    if (argv[i][0] == '-') { fprintf(stderr, "unknown option: %s\n", argv[i]); print_usage(argv[0]); return 1; }
    /* (the one program of the run: the cache may answer for it) */
    if (!(i == argc - 1 && !ran_eval && !bench_mode ? load_main_file(argv[i]) : load_file(argv[i]))) { lin_errors++; fprintf(stderr, "error: cannot read '%s'\n", argv[i]); }
    ran_eval = 1;
  }
  if (!ran_eval) { repl(); return 0; }
  return lin_errors ? 1 : 0;
}
