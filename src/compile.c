#include "lin.h"
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct { const char *name; Port bind; int count; Port *extra; int nextra, mextra; } CVar;

static CVar *cstack;
static int csp, ccsp;
static Net *N;
static jmp_buf CJ;
static char CMSG[256];

static _Noreturn void cfail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(CMSG, sizeof CMSG, fmt, ap);
  va_end(ap);
  longjmp(CJ, 1);
}

static void push_var(const char *name, Port bind) {
  if (csp >= ccsp) cstack = realloc(cstack, (size_t)(ccsp = ccsp ? ccsp * 2 : 64) * sizeof(CVar));
  CVar *e = &cstack[csp++];
  e->name = name;
  e->bind = bind; e->count = 0; e->extra = NULL; e->nextra = e->mextra = 0;
}

static void add_extra(CVar *e, Port p) {
  if (e->nextra >= e->mextra) e->extra = realloc(e->extra, (size_t)(e->mextra = e->mextra ? e->mextra * 2 : 8) * sizeof(Port));
  e->extra[e->nextra++] = p;
}

/* left-leaning DUP fan-out tree returning the root principal port */
static Port dup_tree(Port *ts, int nts, Scope sc) {
  if (nts == 1) return ts[0];
  Port d = net_alloc(N, DUP, sc);
  net_link(N, (Port){d.node, 1}, ts[0], 0);
  net_link(N, (Port){d.node, 2}, ts[1], 0);
  Port cur = (Port){d.node, 0};
  for (int i = 2; i < nts; i++) {
    Port d2 = net_alloc(N, DUP, sc);
    net_link(N, (Port){d2.node, 1}, cur, 0);
    net_link(N, (Port){d2.node, 2}, ts[i], 0);
    cur = (Port){d2.node, 0};
  }
  return cur;
}

/* A fan's gauge is the LEVEL of its sharing point: the path from the term root to the binder that
   owns it.  Distinct sharing points sit at distinct positions, so equal gauges means "the same
   sharing point" (annihilation is sound with no counter), and an enclosing binder's path is a prefix
   of everything nested inside it, so scope_meet is a genuine common ancestor. */
static Scope cur_lvl;      /* the level of the position being compiled; 0 = the term root */
/* the sharing point at the current position; `bit` steps one level in first (a binder's fan
   sits just inside its binder, so it is gauged at the body's level) */
static Scope fan_lvl(void) { return cur_lvl; }
static Scope fan_lvl_at(int bit) { return scope_app(N, cur_lvl, bit); }

/* Clone a pre-reduced define value (closed normal-form net) into N; cut the source ROOT<->value clamp so the clone ties only to the caller.  The clone is
   re-gauged at a fresh level: the body's fans were labelled during its own
   precompile reduction, so splicing it verbatim would give every reference's copy
   identical labels and two independent sharing points would annihilate. */
static Port ct_splice(Def *d, Scope sc) {
  (void)sc;
  Net *s = d->compiled;
  Scope lvl = fan_lvl();
  int n = s->nn, *map = malloc(sizeof(int) * (size_t)(n ? n : 1));
  scope_rebase_begin();
  for (int i = 0; i < n; i++)   /* only LIVE nodes: a consumed one is reclaimed, never part of the value */
    map[i] = s->dead[i] ? -1 : net_alloc(N, s->tag[i], scope_rebase(N, s, lvl, s->scope[i])).node;
  Port val = s->wire[0]; int vn = val.node;
  for (int i = 0; i < n; i++) {
    if (s->dead[i]) continue;
    for (int p = 0; p < 3; p++) {
      Port w = s->wire[i * 3 + p];
      if (w.node < 0 || s->dead[w.node] || (i == 0 && p == 0) || (i == vn && p == (int)val.port)) continue;
      net_link(N, (Port){map[i], p}, (Port){map[w.node], w.port}, 1);
    }
  }
  Port r = (Port){map[vn], val.port}; free(map);
  return r;
}

/* Where a binder's uses went: the first is whatever the bind port leads to (none, when the body IS
   that use), the rest are the ERA placeholders `ct` made, which are spent either way. */
static Port *use_ports(CVar *e, Port bind) {
  Port *ts = malloc(sizeof(Port) * (int64_t)e->count);
  ts[0] = N->wire[bind.node * 3 + bind.port];
  for (int i = 0; i < e->nextra; i++) {
    ts[i + 1] = N->wire[e->extra[i].node * 3 + 1];
    N->dead[e->extra[i].node] = 1;
    N->wire[e->extra[i].node * 3 + 1] = (Port){-1, 0};
    net_descend_forget();
  }
  return ts;
}

static Port ct(Term *t, Scope sc);        /* records: every position the compiler compiled itself */

/* The AOT pass's term -> port correspondence: filled by the walk that BUILDS the net, kept until the
   next compile, and compile-time only -- a driver gets it as a callback and never serialises it.  A
   term spliced in as a precompiled value has no entry: a decline, not a guess. */
static struct { const Term *t; Port p; } *aot_map; static int aot_n, aot_cap;

Port lin_node_of(void *ctx, const Term *t) {
  (void)ctx;
  for (int i = aot_n; i-- > 0; ) if (aot_map[i].t == t) return aot_map[i].p;
  return (Port){-1, 0};
}

static Port ct_in(Term *t, Scope sc) {
  switch (t->type) {
  case TFLOAT: { double d = strtod(t->name, NULL); int64_t bits; memcpy(&bits, &d, 8);   /* a float literal IS the numeral of its bits */
                return net_alloc_scott_at(N, bits, fan_lvl()); }
  case TNUM: return net_alloc_scott_at(N, atoll(t->name), fan_lvl());
  case TVAR: {
    for (int i = csp - 1; i >= 0; i--) {
      if (strcmp(cstack[i].name, t->name)) continue;
      CVar *e = &cstack[i];
      e->count++;
      if (e->count == 1) return e->bind;
      Port ph = net_alloc(N, ERA, scope_nil());
      add_extra(e, (Port){ph.node, 1});
      return (Port){ph.node, 1};
    }
    cfail("unbound variable '%s'", t->name);
  }
  case TLAM: {
    /* The binder's SOURCE name is not stamped anywhere: it is not part of what the net means
       (α-equivalent nets are one net), so the printer generates a name at render time and every
       reader states the encoding it expects instead of reading a label. */
    Port self = net_alloc(N, LAM, fan_lvl());
    Scope lvl = fan_lvl_at(1);
    push_var(t->name, (Port){self.node, 1});
    int my = csp - 1;
    Scope save = cur_lvl;
    cur_lvl = scope_app(N, cur_lvl, 1);
    Port body = ct(t->l, sc);
    cur_lvl = save;
    net_link(N, (Port){self.node, 2}, body, 0);
    CVar *e = &cstack[my];
    if (e->count == 0)                                   /* an unused binder: its argument is erased */
      net_link(N, (Port){self.node, 1}, net_alloc(N, ERA, scope_nil()), 0);
    if (e->count > 1) {
      Port *ts = use_ports(e, (Port){self.node, 1});
      net_link(N, (Port){self.node, 1}, dup_tree(ts, e->count, lvl), 0);
      free(ts);
    }
    free(e->extra);
    csp--;
    return self;
  }
  case TAPP: {
    Port a = net_alloc(N, APP, fan_lvl());
    Scope save = cur_lvl;
    cur_lvl = scope_app(N, cur_lvl, 1);
    net_link(N, (Port){a.node, 0}, ct(t->l, sc), 1);
    cur_lvl = scope_app(N, save, 2);
    net_link(N, (Port){a.node, 2}, ct(t->r, sc), 1);
    cur_lvl = save;
    return (Port){a.node, 1};
  }
  case TLET: {
    Scope save = cur_lvl;
    int outer = 0;
    for (int i = 0; i < csp; i++) if (!strcmp(cstack[i].name, t->name)) { outer = 1; break; }
    Term *val_term = t->l, *fix_term = NULL;
    if (!outer && term_refs(t->l, t->name)) val_term = fix_term = term_fix(t->name, t->l);
    Port val = (Port){-1, 0};
    if (outer || fix_term) { cur_lvl = scope_app(N, save, 2); val = ct(val_term, sc); }
    Port ph = net_alloc(N, ERA, scope_nil());
    push_var(t->name, (Port){ph.node, 1});
    int my = csp - 1;
    if (!outer && !fix_term) {
      cur_lvl = scope_app(N, save, 2);
      val = ct(val_term, sc);
    }
    cur_lvl = scope_app(N, save, 1);
    Port body = ct(t->r, sc);
    cur_lvl = save;
    CVar *e = &cstack[my];
    Port result = body;
    if (e->count == 0 && val.node >= 0)                  /* an unused binding: its value is erased */
      net_link(N, val, net_alloc(N, ERA, scope_nil()), 0);
    if (e->count == 1) {
      if (body.node == ph.node && body.port == 1) result = val;
      else {
        Port use0 = N->wire[ph.node * 3 + 1];
        if (use0.node >= 0 && (use0.node != val.node || use0.port != val.port)) net_link(N, use0, val, 1);
      }
    } else if (e->count > 1) {
      Port *ts = use_ports(e, (Port){ph.node, 1});
      net_link(N, dup_tree(ts, e->count, fan_lvl_at(2)), val, 1);
      free(ts);
    }
    free(e->extra);
    N->dead[ph.node] = 1; N->wire[ph.node * 3 + 1] = (Port){-1, 0}; net_descend_forget();
    csp--;
    if (fix_term) term_free(fix_term);
    return result;
  }
  case TDEF: {
    Def *dd = def_find(t->name);
    if (!t->l && dd && dd->compiled) return ct_splice(dd, sc); /* precompiled value */
    return ct(t->l, sc);
  }
  }
  return (Port){-1, 0};
}

static Port ct(Term *t, Scope sc) {
  Port p = ct_in(t, sc);
  if (aot_n == aot_cap)
    aot_map = realloc(aot_map, (size_t)(aot_cap = aot_cap ? aot_cap * 2 : 256) * sizeof *aot_map);
  aot_map[aot_n].t = t; aot_map[aot_n++].p = p;
  return p;
}

int compile(Term *t, Net *n, char *err, int errsz) {
  N = n; csp = 0; cur_lvl = 0; aot_n = 0;
  if (!cstack) { ccsp = 64; cstack = malloc((size_t)ccsp * sizeof(CVar)); }
  if (setjmp(CJ)) {
    snprintf(err, errsz, "%s", CMSG);
    return 0;
  }
  Port r = ct(t, scope_nil());
  net_link(N, (Port){0, 0}, r, 0);
  return 1;
}

/* ---------------- E-Graph AOT Optimizer ----------------
   Whole-program equality saturation over the expanded term, with sharing-aware extraction.  A PASS and
   CORE: optimal reduction is an engine goal, and this is the optimizer that establishes sharing -- the
   driver-side optimizations add SEMANTICS, not optimality.  Not part of the calculus either: it may be
   wrong or absent and every program still compiles and runs (`egraph_optimize` falls back to its input). */
typedef struct { int type; const char *name; int l, r; } ENode;
typedef struct { int parent, best_node, cost; } EClass;
typedef struct {
  ENode *nodes; int nn, ncap;
  EClass *classes; int nc, ccap;
  int *node_cls;
  int *slot, hcap;        /* (type,name,children) -> e-node, so insertion is not quadratic */
  int capture;            /* set by eg_subst when a rewrite would capture: the rule then declines */
} EGraph;

static int eg_find(EGraph *g, int c) {
  while (g->classes[c].parent != c) { g->classes[c].parent = g->classes[g->classes[c].parent].parent; c = g->classes[c].parent; }
  return c;
}

/* Opaque/leaf kinds (TDEF no-body, TDEFX, floats) have no egraph structural children: recursing into t->l yielded sentinel -1 as a child and eg_find(-1) OOB — skewed reconstruction (stray `_sz`) broke `lin build` */
static int eg_opaque(int type) {
  switch (type) {
  case TDEF:
  case TDEFX:
  case TFLOAT:
  case TNUM:
    return 1;
  default:
    return 0;
  }
}

static void eg_union(EGraph *g, int c1, int c2) {
  c1 = eg_find(g, c1); c2 = eg_find(g, c2); if (c1 == c2) return;
  if (g->classes[c1].cost <= g->classes[c2].cost) g->classes[c2].parent = c1; else g->classes[c1].parent = c2;
}

/* The rewrite rules are data: a row per optimization, with whether it is on and how often it
   fired, so a new optimization is a row rather than another arm in the saturation loop.  `eta`
   is kept as a row but is off by default: it fired zero times on every program measured, and the
   whole measured win of this pass is `beta` (`line_ffi` 8,166 -> 7,802 compiled nodes, 122,143 ->
   119,843 bytes, 13 unionations; bytes move with the container format).  LIN_EGRULES=beta,eta turns it on. */
enum { EG_BETA = 1, EG_ETA };
typedef struct { const char *name; int kind; int param; int on; int64_t fires, declines; } EgRule;
static EgRule eg_rules[] = {
  /* name   kind      param  on  fires declines */
  { "beta", EG_BETA,  64,    1,  0,    0 },
  { "eta",  EG_ETA,   0,     0,  0,    0 },
};
#define EG_NRULES ((int)(sizeof eg_rules / sizeof eg_rules[0]))
static int eg_beta_only = 1;
static void eg_rules_init(void) {
  const char *sel = getenv("LIN_EGRULES");
  eg_beta_only = !(sel && strstr(sel, "eta"));
  eg_rules[0].on = 1;
  eg_rules[1].on = !eg_beta_only;
  for (int i = 0; i < EG_NRULES; i++) { eg_rules[i].fires = 0; eg_rules[i].declines = 0; }
}

/* Cost of a form: what the extracted term will weigh. */
static int eg_cost(EGraph *g, ENode *n) {
  if (n->type == TVAR || eg_opaque(n->type)) return 1;
  if (n->type == TLAM) return 2 + g->classes[eg_find(g, n->l)].cost;
  return 3 + g->classes[eg_find(g, n->l)].cost + g->classes[eg_find(g, n->r)].cost;
}

/* e-node lookup by (type, name, children): a hash table, because the linear scan this replaces
   made insertion quadratic in the node cap and was the pass's scaling limit */
static unsigned eg_hash(int type, const char *name, int l, int r) {
  unsigned h = (unsigned)type * 2654435761u;
  for (const char *p = name ? name : ""; *p; p++) h = h * 131u + (unsigned char)*p;
  h = h * 2654435761u + (unsigned)l; h = h * 2654435761u + (unsigned)r;
  return h;
}
static void eg_rehash(EGraph *g, int cap) {
  g->hcap = cap;
  g->slot = realloc(g->slot, (size_t)cap * sizeof(int));
  memset(g->slot, -1, (size_t)cap * sizeof(int));
  for (int i = 0; i < g->nn; i++) {
    ENode *n = &g->nodes[i];
    unsigned h = eg_hash(n->type, n->name, n->l, n->r) & (unsigned)(cap - 1);
    while (g->slot[h] >= 0) h = (h + 1) & (unsigned)(cap - 1);
    g->slot[h] = i;
  }
}
static int eg_lookup(EGraph *g, int type, const char *name, int l, int r) {
  if (g->hcap <= (g->nn + 1) * 2) eg_rehash(g, g->hcap ? g->hcap * 2 : 1024);
  unsigned h = eg_hash(type, name, l, r) & (unsigned)(g->hcap - 1);
  while (g->slot[h] >= 0) {
    ENode *n = &g->nodes[g->slot[h]];
    if (n->type == type && n->l == l && n->r == r && !strcmp(n->name, name ? name : "")) return g->slot[h];
    h = (h + 1) & (unsigned)(g->hcap - 1);
  }
  return -1;
}
static void eg_insert(EGraph *g, int node) {
  unsigned h = eg_hash(g->nodes[node].type, g->nodes[node].name, g->nodes[node].l, g->nodes[node].r) & (unsigned)(g->hcap - 1);
  while (g->slot[h] >= 0) h = (h + 1) & (unsigned)(g->hcap - 1);
  g->slot[h] = node;
}

static int eg_add(EGraph *g, int type, const char *name, int l, int r) {
  if (l >= 0) l = eg_find(g, l);
  if (r >= 0) r = eg_find(g, r);
  int hit = eg_lookup(g, type, name, l, r);
  if (hit >= 0) return eg_find(g, g->node_cls[hit]);
  if (g->nn >= g->ncap) {
    g->nodes = realloc(g->nodes, (size_t)(g->ncap = g->ncap ? g->ncap * 2 : 128) * sizeof(ENode));
    g->node_cls = realloc(g->node_cls, (size_t)g->ncap * sizeof(int));
  }
  if (g->nc >= g->ccap) g->classes = realloc(g->classes, (size_t)(g->ccap = g->ccap ? g->ccap * 2 : 128) * sizeof(EClass));
  int nid = g->nn++, cid = g->nc++;
  g->nodes[nid] = (ENode){.type = type, .l = l, .r = r, .name = name ? name : ""};
  g->node_cls[nid] = cid;
  g->classes[cid] = (EClass){.parent = cid, .best_node = nid, .cost = eg_cost(g, &g->nodes[nid])};
  eg_insert(g, nid);
  return cid;
}

static int eg_add_term(EGraph *g, Term *t) {
  if (!t) return -1;
  if (t->type == TVAR) return eg_add(g, TVAR, t->name, -1, -1);
  if (t->type == TLAM) return eg_add(g, TLAM, t->name, eg_add_term(g, t->l), -1);
  if (t->type == TAPP) return eg_add(g, TAPP, "", eg_add_term(g, t->l), eg_add_term(g, t->r));
  if (t->type == TLET) return eg_add(g, TLET, t->name, eg_add_term(g, t->l), eg_add_term(g, t->r));
  return eg_opaque(t->type) ? eg_add(g, t->type, t->name, -1, -1) : eg_add_term(g, t->l);
}

static int eg_has_var(EGraph *g, int c, const char *name) {
  c = eg_find(g, c); ENode n = g->nodes[g->classes[c].best_node];
  if (n.type == TVAR) return !strcmp(n.name, name);
  if (n.type == TLAM) return strcmp(n.name, name) && eg_has_var(g, n.l, name);
  if (n.type == TAPP) return eg_has_var(g, n.l, name) || eg_has_var(g, n.r, name);
  /* Conservative for a binding: its value may refer to the name, and declining costs only rewrites. */
  if (n.type == TLET) return 1;
  return 0;
}

/* Substitute `arg` for `name` in class `c`.  Beta is only sound if this is CAPTURE-AVOIDING: the argument lands
   under whatever binders the body has, so a binder whose name occurs free in the argument would capture those
   occurrences and silently change the meaning.  Measured on `((\y (((\x (\y x)) y) 5)) 99)`: the answer is 99,
   but substituting under the inner `\y` captured the argument's `y`, the pass rewrote the term to `(\y y)`,
   extraction preferred it (cost 3 against 9), and the DEFAULT candidate shipped an artifact printing 5 where the
   interpreter printed 99.  Alpha-renaming also fixes the meaning, and was measured: it keeps the rewrite, but Lin
   PRINTS binder names, so the invented name is observable -- the same program came out `(\y%0 y)`.  A pass that
   only removes work must not alter what a program prints, so a capture-risk rewrite is DECLINED (`g->capture`),
   and extraction can then only return a term the compiler would have produced anyway. */
static int eg_subst(EGraph *g, int c, const char *name, int arg, int d, int lim) {
  /* `lim` is the class count at entry, not a chosen depth: a substitution descends only through classes that already exist (a cycle can only revisit one), so the graph's own size is the deepest it can need; snapshotted because eg_add grows the graph as the rewrite is rebuilt. */
  if (d > lim) { g->capture = 1; return c; }
  c = eg_find(g, c); ENode n = g->nodes[g->classes[c].best_node];
  if (n.type == TVAR) return !strcmp(n.name, name) ? arg : c;
  if (n.type == TLAM) {
    if (!strcmp(n.name, name)) return c;
    if (eg_has_var(g, arg, n.name)) { g->capture = 1; return c; }
    return eg_add(g, TLAM, n.name, eg_subst(g, n.l, name, arg, d + 1, lim), -1);
  }
  if (n.type == TAPP)
    return eg_add(g, TAPP, "", eg_subst(g, n.l, name, arg, d + 1, lim), eg_subst(g, n.r, name, arg, d + 1, lim));
  /* A binding is cyclic by construction, so substituting into it is declined rather than guessed at
     (the same signal a capture uses); `eg_has_var` above is conservative for the same reason. */
  if (n.type == TLET) { g->capture = 1; return c; }
  return c;
}

static void eg_saturate(EGraph *g) {
  const int rounds = 4, cap = 32768;      /* measured defaults: more rounds or a bigger cap did not pay */
  eg_rules_init();
  for (int round = 0; round < rounds; round++) {
    int start_n = g->nn;
    /* the cost model asks which classes are shared, so the counts are refreshed per round */
    for (int i = 0; i < start_n && g->nn < cap; i++) {
      ENode n = g->nodes[i]; int cls = eg_find(g, g->node_cls[i]);
      for (int r = 0; r < EG_NRULES; r++) {
        if (!eg_rules[r].on) continue;
        if (eg_rules[r].kind == EG_BETA && n.type == TAPP) {
          int fn_cls = eg_find(g, n.l), bn = g->classes[fn_cls].best_node;
          if (bn >= 0 && bn < g->nn && g->nodes[bn].type == TLAM) {
            int bl = eg_find(g, g->nodes[bn].l);
            if (g->classes[bl].cost <= eg_rules[r].param) {
              const char *vn = g->nodes[bn].name;
              /* An OPERATOR HEAD is a protocol, not a redex to simplify: `((\_op ((\_k MEANING) _op)) operands)`
                 is the shape the fold drivers recognize (pattern.h), and beta-ing either reserved binder
                 replaces the operator by its pure meaning for good (measured: `(fmul 2.0 3.0)` shipped its
                 whole soft-float meaning and its artifact ran it). */
              if (!strcmp(vn, "_op") || !strcmp(vn, "_k") || !strcmp(vn, "_c") || !strcmp(vn, "_m")) continue;
              int before = eg_find(g, cls);
              g->capture = 0;
              int sub = eg_subst(g, g->nodes[bn].l, vn, n.r, 0, g->nc);
              /* a rewrite that would capture is not applied at all -- see eg_subst */
              if (g->capture) { eg_rules[r].declines++; continue; }
              eg_union(g, cls, sub);
              if (eg_find(g, cls) != before) eg_rules[r].fires++;
            }
          }
        } else if (eg_rules[r].kind == EG_ETA && n.type == TLAM && strcmp(n.name, "_op")) {   /* (an operator head: see EG_BETA) */
          int body_cls = eg_find(g, n.l), bn = g->classes[body_cls].best_node;
          if (bn >= 0 && bn < g->nn && g->nodes[bn].type == TAPP) {
            int an_node = g->classes[eg_find(g, g->nodes[bn].r)].best_node;
            if (an_node >= 0 && an_node < g->nn) {
              ENode an = g->nodes[an_node];
              if (an.type == TVAR && !strcmp(an.name, n.name) && !eg_has_var(g, g->nodes[bn].l, n.name)) {
                int before = eg_find(g, cls);
                eg_union(g, cls, g->nodes[bn].l);
                if (eg_find(g, cls) != before) eg_rules[r].fires++;
              }
            }
          }
        }
      }
    }
    for (int i = 0; i < g->nn; i++) {
      ENode n = g->nodes[i]; int c = eg_find(g, g->node_cls[i]), cost = eg_cost(g, &n);
      if (cost < g->classes[c].cost) { g->classes[c].cost = cost; g->classes[c].best_node = i; }
    }
  }
}

typedef struct BoundVar { const char *name; struct BoundVar *next; } BoundVar;
static int eg_has_free(EGraph *g, int c, BoundVar *b, int d, int lim) {
  if (d > lim) return 1;
  c = eg_find(g, c); ENode n = g->nodes[g->classes[c].best_node];
  if (n.type == TVAR) {
    for (BoundVar *cur = b; cur; cur = cur->next) if (!strcmp(cur->name, n.name)) return 0;
    return 1;
  }
  if (eg_opaque(n.type)) return 0;
  if (n.type == TLAM) { BoundVar nb = {n.name, b}; return eg_has_free(g, n.l, &nb, d + 1, lim); }
  if (n.type == TAPP) return eg_has_free(g, n.l, b, d + 1, lim) || eg_has_free(g, n.r, b, d + 1, lim);
  if (n.type == TLET) { BoundVar nb = {n.name, b}; return eg_has_free(g, n.l, &nb, d + 1, lim) || eg_has_free(g, n.r, &nb, d + 1, lim); }
  return 0;
}

static void eg_count_uses(EGraph *g, int c, int *uses, int *vis, int d, int lim) {
  if (d > lim) return;
  c = eg_find(g, c); uses[c]++;
  if (vis[c]) return;
  vis[c] = 1;
  ENode n = g->nodes[g->classes[c].best_node];
  if (eg_opaque(n.type) || n.type == TVAR) return;
  if (n.l >= 0) eg_count_uses(g, n.l, uses, vis, d + 1, lim);
  if (n.r >= 0) eg_count_uses(g, n.r, uses, vis, d + 1, lim);
}

static Term *eg_extract(EGraph *g, int c, int d, int lim, const int *cse) {
  if (d > lim) return NULL;   /* as in eg_subst: the graph's own depth, snapshotted at entry */
  c = eg_find(g, c);
  if (cse && cse[c]) return term_new(TVAR, lin_internf("_cse%d", c), NULL, NULL);
  ENode n = g->nodes[g->classes[c].best_node];
  if (n.type == TVAR) return term_new(TVAR, n.name, NULL, NULL);
  if (eg_opaque(n.type)) return term_new(n.type, n.name, NULL, NULL);
  if (n.type == TLAM) { Term *l = eg_extract(g, n.l, d + 1, lim, cse); return l ? term_new(TLAM, n.name, l, NULL) : NULL; }
  if (n.type == TAPP || n.type == TLET) {
    Term *l = eg_extract(g, n.l, d + 1, lim, cse), *r = eg_extract(g, n.r, d + 1, lim, cse);
    if (!l || !r) { term_free(l); term_free(r); return NULL; }
    return term_new(n.type, n.name, l, r);
  }
  return NULL;
}

Term *egraph_optimize(Term *t) {
  if (!t) return NULL;
  if (getenv("LIN_NO_EGRAPH")) return term_copy(t);
  EGraph g = {0}; int root = eg_add_term(&g, t); eg_saturate(&g);
  if (root < 0) { free(g.nodes); free(g.classes); free(g.node_cls); free(g.slot); return NULL; }
  root = eg_find(&g, root);

  int *uses = calloc((size_t)g.nc + 1, sizeof(int)), *vis = calloc((size_t)g.nc + 1, sizeof(int));
  int *cse = calloc((size_t)g.nc + 1, sizeof(int));
  Term **vals = calloc((size_t)g.nc + 1, sizeof(Term*));
  int ncse = 0;

  if (uses && vis && cse && vals && !getenv("LIN_NO_CSE")) {
    eg_count_uses(&g, root, uses, vis, 0, g.nc);
    for (int c = 0; c < g.nc; c++)
      if (c != root && eg_find(&g, c) == c && uses[c] >= 2 && g.classes[c].cost >= 4 &&
          g.nodes[g.classes[c].best_node].type == TAPP && !eg_has_free(&g, c, NULL, 0, g.nc))
        cse[c] = 1;
    for (int c = 0; c < g.nc; c++) {
      if (!cse[c]) continue;
      vals[c] = eg_extract(&g, c, 0, g.nc, NULL);
      if (!vals[c]) cse[c] = 0; else ncse++;
    }
  }

  Term *res = eg_extract(&g, root, 0, g.nc, cse);
  if (res && vals && cse) {
    for (int c = g.nc - 1; c >= 0; c--) {
      if (cse[c] && vals[c]) res = term_new(TLET, lin_internf("_cse%d", c), vals[c], res);
      else if (vals[c]) term_free(vals[c]);
    }
  } else if (vals) {
    for (int c = 0; c < g.nc; c++) if (vals[c]) term_free(vals[c]);
  }

  if (getenv("LIN_PASSES")) {
    fprintf(stderr, "[egraph] %d classes, %d e-nodes, %d CSE lifted, rules:", g.nc, g.nn, ncse);
    for (int r = 0; r < EG_NRULES; r++) {
      fprintf(stderr, " %s=%s/%" PRId64 "", eg_rules[r].name, eg_rules[r].on ? "on" : "off", eg_rules[r].fires);
      if (eg_rules[r].declines) fprintf(stderr, "(+%" PRId64 " capture-declined)", eg_rules[r].declines);
    }
    fprintf(stderr, "\n");
  }
  free(g.nodes); free(g.classes); free(g.node_cls); free(g.slot);
  free(uses); free(vis); free(cse); free(vals);
  return res ? res : term_copy(t);
}


/* ---------------- .line Binary Container ---------------- */
/* Serializes/deserializes a reduced Net to a self-running .line executable (shebang re-invokes the producing engine) */
static char self_path[4096] = "lin";

void lin_set_self_path(const char *p) {
  if (!p || !*p) return;
  char *rp = realpath(p, NULL);
  snprintf(self_path, sizeof self_path, "%s", rp ? rp : p);
  free(rp);
}

int lin_line_domain = -1;   /* the result's value domain (DT_*), or -1: written by a build, read by a load */
int net_save_line(Net *n, const char *path) {
  FILE *f = fopen(path, "wb"); if (!f) return 0;
  fprintf(f, "#!%s\n", self_path); fwrite("LINE", 1, 4, f);
  /* v6 dropped the per-node NAME TABLE: a net has no carrier labels, so there is nothing to write, and the count word
     stays in the header (as 0) so the metadata keeps its shape -- a v<=5 artifact still loads, its names DISCARDED. */
  uint32_t meta[4] = { 9, (uint32_t)n->nn, (uint32_t)n->nlv, 0 };
  fwrite(meta, sizeof(uint32_t), 4, f);
  fwrite(n->tag, 1, (size_t)n->nn, f); fwrite(n->dead, 1, (size_t)n->nn, f);
  fwrite(n->wire, sizeof(Port) * 3, (size_t)n->nn, f);
  fwrite(n->scope, sizeof(Scope), (size_t)n->nn, f);
  /* the level trie: parents come before children by construction, so ids reload directly */
  if (n->nlv > 0) { fwrite(n->lv_parent + 1, sizeof(int), (size_t)n->nlv, f);
                    fwrite(n->lv_bit + 1, 1, (size_t)n->nlv, f); }
  /* v7: the DEMAND ROOTS.  `act` is not serialized either (a load rebuilds it) and demand is the other half of the same
     scheduling state: without it an artifact re-derives ROOT alone, so no wave can ever fire more than one pair. */
  uint32_t nr = (uint32_t)n->nroot; fwrite(&nr, sizeof nr, 1, f); fwrite(n->root, sizeof(Port), (size_t)n->nroot, f);
  /* v5: one opaque section per driver with state to keep, written and handed back on load, keyed by name -- the container
     never learns what one means (lin.h).  Before v5 this section was the float table itself, hardcoded here: the leak the
     driver ABI exists to close. */
  /* v8: the result's DOMAIN, from the build's type (a float and an integer are both numerals) */
  int32_t dom = lin_line_domain; fwrite(&dom, sizeof dom, 1, f);
  /* v9: the CONSTRUCTOR REGISTRY.  A constructor's marker names it by ID (lin.h); the IDs mean nothing without
     the table, and an artifact runs in a process that never read the declarations. */
  uint32_t nc = 0; while (lin_ctor_info((int64_t)nc + 1)) nc++;
  fwrite(&nc, sizeof nc, 1, f);
  for (uint32_t k = 1; k <= nc; k++) {
    const LinCtor *ci = lin_ctor_info((int64_t)k);
    uint32_t ld = (uint32_t)strlen(ci->dt), ln = (uint32_t)strlen(ci->name); int32_t mik[3] = { ci->m, ci->i, ci->k };
    fwrite(&ld, sizeof ld, 1, f); fwrite(ci->dt, 1, ld, f); fwrite(&ln, sizeof ln, 1, f); fwrite(ci->name, 1, ln, f);
    fwrite(mik, sizeof mik, 1, f);
    uint32_t lf = ci->fdesc ? (uint32_t)strlen(ci->fdesc) + 1 : 0; fwrite(&lf, sizeof lf, 1, f); if (lf) fwrite(ci->fdesc, 1, lf - 1, f);
  }
  uint32_t lr = lin_result_desc ? (uint32_t)strlen(lin_result_desc) + 1 : 0; fwrite(&lr, sizeof lr, 1, f);
  if (lr) fwrite(lin_result_desc, 1, lr - 1, f);
  lin_driver_carry_write(n, f);
  fclose(f); chmod(path, 0755); return 1;
}

int net_load_line(Net *n, const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) return 0;
  /* Skip the shebang, which `net_save_line` writes as `#!<realpath(argv[0])>`, so its length is the *install path's* and
     cannot be assumed.  A fixed-size `fgets` buffer silently fails when the line is at least as long as the buffer: it stops
     mid-line, the newline stays in the stream, the magic read yields "\nLIN" instead of "LINE", the load fails, and main
     falls through to `load_file`, parsing the *binary container* as Lin source (measured: a 33-char shebang works, the
     63-char Nix store one did not -- DESIGN 11.4). */
  int c1 = fgetc(f), c2 = fgetc(f);
  if (c1 == '#' && c2 == '!') { int ch; while ((ch = fgetc(f)) != EOF && ch != '\n') {} }
  else fseek(f, 0, SEEK_SET);
  char magic[4]; uint32_t meta[4];
  /* v3 files predate the float table and are still readable; a v3 file simply has no floats. */
  if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "LINE", 4) || fread(meta, 4, 4, f) != 4 ||
      (meta[0] != 3 && meta[0] != 4 && meta[0] != 5 && meta[0] != 6 && meta[0] != 7 && meta[0] != 8 && meta[0] != 9)) {
    fclose(f); return 0;
  }
  int ver = (int)meta[0];
  int nn = (int)meta[1], nlv = (int)meta[2]; uint32_t nnamed = meta[3];
  net_init(n, nn + 16); n->nn = nn;

  if (fread(n->tag, 1, (size_t)nn, f) != (size_t)nn || fread(n->dead, 1, (size_t)nn, f) != (size_t)nn ||
      fread(n->wire, sizeof(Port) * 3, (size_t)nn, f) != (size_t)nn ||
      fread(n->scope, sizeof(Scope), (size_t)nn, f) != (size_t)nn) { fclose(f); net_free(n); return 0; }
  /* A v<=5 artifact stored a carrier name per node.  Those names are IGNORED, not rejected: the labels never carried
     meaning (the reader's expectation does), so an artifact from a previous build reduces and prints as it did. */
  for (uint32_t k = 0; k < nnamed; k++) {
    uint32_t id = 0; uint8_t len = 0;
    if (fread(&id, 4, 1, f) != 1 || fread(&len, 1, 1, f) != 1) { fclose(f); net_free(n); return 0; }
    char skip[256];
    if (fread(skip, 1, len, f) != len) { fclose(f); net_free(n); return 0; }
  }
  if (nlv > 0) {
    int *par = malloc((size_t)nlv * sizeof(int));
    unsigned char *bit = malloc((size_t)nlv);
    if (!par || !bit || fread(par, sizeof(int), (size_t)nlv, f) != (size_t)nlv ||
        fread(bit, 1, (size_t)nlv, f) != (size_t)nlv) { free(par); free(bit); fclose(f); net_free(n); return 0; }
    net_level_set(n, nlv, par, bit);
    free(par); free(bit);
  }
  if (ver >= 7) { uint32_t nr = 0; Port rp;
    if (fread(&nr, sizeof nr, 1, f) != 1) { fclose(f); net_free(n); return 0; }
    for (uint32_t k = 0; k < nr; k++) { if (fread(&rp, sizeof rp, 1, f) != 1) { fclose(f); net_free(n); return 0; } lin_demand(n, rp); } }
  lin_line_domain = -1;
  if (ver >= 8) { int32_t dom; if (fread(&dom, sizeof dom, 1, f) != 1) { fclose(f); net_free(n); return 0; } lin_line_domain = dom; }
  if (ver >= 9) {   /* the constructor registry, re-registered in order (an identical declaration keeps its ID) */
    uint32_t nc = 0;
    if (fread(&nc, sizeof nc, 1, f) != 1) { fclose(f); net_free(n); return 0; }
    for (uint32_t k = 1; k <= nc; k++) {
      uint32_t ld = 0, ln = 0; int32_t mik[3]; char *dt = NULL, *nm = NULL; int ok = 0;
      if (fread(&ld, sizeof ld, 1, f) == 1 && (dt = calloc(ld + 1, 1)) && fread(dt, 1, ld, f) == ld &&
          fread(&ln, sizeof ln, 1, f) == 1 && (nm = calloc(ln + 1, 1)) && fread(nm, 1, ln, f) == ln &&
          fread(mik, sizeof mik, 1, f) == 1) {
        int64_t id = lin_ctor_register(dt, nm, mik[0], mik[1], mik[2]);
        uint32_t lf = 0; char *fd = NULL;
        if (fread(&lf, sizeof lf, 1, f) == 1 && (!lf || ((fd = calloc(lf, 1)) && fread(fd, 1, lf - 1, f) == lf - 1))) { if (lf) lin_ctor_set_fdesc(id, fd); ok = 1; }
        free(fd);
      }
      free(dt); free(nm);
      if (!ok) { fclose(f); net_free(n); return 0; }
    }
    uint32_t lr = 0; static char *rd; free(rd); rd = NULL; lin_result_desc = NULL;
    if (fread(&lr, sizeof lr, 1, f) != 1) { fclose(f); net_free(n); return 0; }
    if (lr) { rd = calloc(lr, 1); if (!rd || fread(rd, 1, lr - 1, f) != lr - 1) { fclose(f); net_free(n); return 0; } lin_result_desc = rd; }
  }
  if (ver == 4) {
    /* A v4 artifact carried the float table inline.  The core passes it to whoever provides that domain. */
    uint32_t nf = 0;
    if (fread(&nf, sizeof(uint32_t), 1, f) != 1) { fclose(f); net_free(n); return 0; }
    if (nf > 0) {
      double *d = malloc((size_t)nf * sizeof(double));
      if (!d || fread(d, sizeof(double), nf, f) != (size_t)nf) { free(d); fclose(f); net_free(n); return 0; }
      if (!lin_driver_carry_legacy(n, DT_FLOAT, d, (size_t)nf * sizeof(double)))
        fprintf(stderr, "lin: this artifact carries a float table but no driver provides the float "
                        "domain -- load std/drivers/values.lin\n");
      free(d);
    }
  } else if (ver >= 5) {
    uint32_t cnt = 0;
    if (fread(&cnt, sizeof cnt, 1, f) != 1) { fclose(f); net_free(n); return 0; }
    lin_driver_carry_read(n, f, cnt);
  }
  fclose(f);
  /* seed the self-collecting activation queue: the active-redex list is not serialized, so a freshly loaded net has an
     empty queue; reconstruct every live principal pair so it actually reduces.  NOT a pair with ROOT, which is no redex
     (net_link never queues one): a queued entry is a node's only one, so a stale ROOT entry kept the root's value from
     ever being queued against anything else -- measured: an artifact's effect could not be applied by the io runner. */
  for (int i = 0; i < n->nn; i++)
    if (!n->dead[i] && n->wire[i * 3].port == 0 && n->wire[i * 3].node > i && n->tag[i] != ROOT && n->tag[n->wire[i * 3].node] != ROOT)
      lin_enqueue(n, (Port){i, 0}, n->wire[i * 3]);
  return 1;
}
