#include "lin.h"
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static jmp_buf TJB; static jmp_buf *TJ = &TJB;   /* a pointer: a deferred def check runs INSIDE another check */
static char TMSG[512];
static int next_id;

static void tfail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(TMSG, sizeof TMSG, fmt, ap);
  va_end(ap);
  longjmp(*TJ, 1);
}

/* nominal-type registry: a declared user data type (ADT/struct), optionally with a fixed number of type
   parameters (its arity).  parse_type_atom resolves a registered name to a TNOM head with arity arg
   chains, so two values of the same declared type unify (parameter-wise) and different types do not. */
typedef struct { const char *name; int arity; } NomDecl;
static NomDecl *noms; static int n_nom = 0, nom_cap = 0;
int nominal_arity(const char *name) { for (int i = 0; i < n_nom; i++) if (!strcmp(noms[i].name, name)) return noms[i].arity; return -1; }
int nominal_lookup(const char *name) { return nominal_arity(name) >= 0; }
int nominal_register(const char *name, int arity) {
  if (nominal_lookup(name)) return 0;
  if (n_nom == nom_cap) noms = realloc(noms, (size_t)(nom_cap = nom_cap ? nom_cap * 2 : 64) * sizeof *noms);
  char *p = malloc(strlen(name) + 1); strcpy(p, name); noms[n_nom++] = (NomDecl){.name = p, .arity = arity}; return 1;
}

static Type *tvar(void) { Type *t = malloc(sizeof *t); *t = (Type){.kind = TVR, .id = next_id++}; return t; }
static Type *tarrow(Type *a, Type *b) { Type *t = malloc(sizeof *t); *t = (Type){.kind = TARROW, .id = -1, .a = a, .b = b}; return t; }
/* type-argument chain node: {a = the arg type, b = next TARG or NULL} */
static Type *targ(Type *arg, Type *next) { Type *t = malloc(sizeof *t); *t = (Type){.kind = TARG, .id = -1, .a = arg, .b = next}; return t; }
static Type *tnom(const char *name, Type *args) {
  char *p = malloc(strlen(name) + 1); strcpy(p, name); Type *t = malloc(sizeof *t); *t = (Type){.kind = TNOM, .id = -1, .name = p, .a = args}; return t;
}
static Type *tnom0(const char *name) { return tnom(name, NULL); }
/* transient reference to a datatype's k-th type parameter (only used while
   building constructor field types; resolved to the head's param var in
   process_datatype).  `id` = parameter index. */
static Type *tparam(int idx) { Type *t = malloc(sizeof *t); *t = (Type){.kind = TPARAM, .id = idx}; return t; }

static Type *find(Type *t) { while (t->kind == TLINK) { if (t->a->kind == TLINK) t->a = t->a->a; t = t->a; } return t; }

static int occurs(Type *v, Type *t) {
  t = find(t); if (t == v) return 1;
  if (t->kind == TARROW) return occurs(v, t->a) || occurs(v, t->b);
  if (t->kind == TNOM) return t->a && occurs(v, t->a);     /* arg chain */
  return (t->kind == TARG) && (occurs(v, t->a) || (t->b && occurs(v, t->b)));
}


/* ---- what a type error says: the two types that clash (variables renamed a, b, .. in order of appearance)
   and the expression whose typing found the clash, both as text */
typedef struct { char *b; size_t n, cap; int *ids, nid; } TBuf;
static void tb_put(TBuf *t, const char *s) {
  size_t l = strlen(s);
  if (t->n + l + 1 > t->cap) { t->cap = (t->n + l + 1) * 2; t->b = realloc(t->b, t->cap); }
  memcpy(t->b + t->n, s, l + 1); t->n += l;
}
static Type *find(Type *t);
static void tb_type(TBuf *t, Type *y, int par) {
  y = find(y);
  if (y->kind == TVR) {
    int i = 0; while (i < t->nid && t->ids[i] != y->id) i++;
    if (i == t->nid) { t->ids = realloc(t->ids, (size_t)(t->nid + 1) * sizeof *t->ids); t->ids[t->nid++] = y->id; }
    char tmp[32]; if (i < 26) snprintf(tmp, sizeof tmp, "%c", 'a' + i); else snprintf(tmp, sizeof tmp, "t%d", i);
    tb_put(t, tmp); return;
  }
  if (y->kind == TARROW) { if (par) tb_put(t, "("); tb_type(t, y->a, 1); tb_put(t, " -> "); tb_type(t, y->b, 0); if (par) tb_put(t, ")"); return; }
  if (y->kind == TNOM) {
    if (par == 2 && y->a) tb_put(t, "(");
    tb_put(t, y->name ? y->name : "?");
    for (Type *k = y->a; k; k = k->b) { tb_put(t, " "); tb_type(t, k->a, 2); }
    if (par == 2 && y->a) tb_put(t, ")");
    return;
  }
  if (y->kind == TARG) { tb_type(t, y->a, par); return; }
  tb_put(t, "?");
}
/* a term as (shortened) source text: what the reader wrote, give or take the sugar */
static void tb_term(TBuf *t, const Term *e, int depth);
static void tb_spine(TBuf *t, const Term *e, int depth) {   /* ((f a) b) as `f a b` */
  if (e->type == TAPP && !(e->name && e->name[0])) { tb_spine(t, e->l, depth); tb_put(t, " "); if (depth > 3) tb_put(t, ".."); else tb_term(t, e->r, depth + 1); return; }
  tb_term(t, e, depth + 1);
}
static void tb_term(TBuf *t, const Term *e, int depth) {
  if (!e) return;
  if (t->n > 90) { tb_put(t, " .."); return; }
  switch (e->type) {
  case TVAR: case TNUM: case TFLOAT: tb_put(t, e->name[0] == ' ' ? "_" : e->name); return;
  case TLAM: tb_put(t, "(\\"); tb_put(t, e->name[0] == ' ' ? "_" : e->name); tb_put(t, " "); tb_term(t, e->l, depth + 1); tb_put(t, ")"); return;
  case TLET: tb_put(t, "(let (("); tb_put(t, e->name); tb_put(t, " "); tb_term(t, e->l, depth + 1); tb_put(t, ")) "); tb_term(t, e->r, depth + 1); tb_put(t, ")"); return;
  case TAPP: {
    if (e->name && !strcmp(e->name, "if") && e->l && e->l->type == TAPP) {
      tb_put(t, "(if "); tb_term(t, e->l->l, depth + 1); tb_put(t, " "); tb_term(t, e->l->r, depth + 1); tb_put(t, " "); tb_term(t, e->r, depth + 1); tb_put(t, ")"); return;
    }
    if (e->name && !strncmp(e->name, "match:", 6)) { tb_put(t, "(match .. ("); tb_put(t, e->name + 6); tb_put(t, " ..))"); return; }
    tb_put(t, "("); tb_spine(t, e, depth); tb_put(t, ")"); return;
  }
  default: tb_put(t, ".."); return;
  }
}
static const Term *tctx;   /* the expression being typed when a unification runs: what an error names */
static const Term *terr;   /* the expression the last failure names (its position: lin_type_where) */
const char *lin_type_where(char *buf, size_t n, int form_line) {
  if (terr && terr->line && terr->file) snprintf(buf, n, "%s:%d:%d", terr->file, terr->line, terr->col);
  else if (terr && terr->line) snprintf(buf, n, "line %d:%d", terr->line, terr->col);
  else lin_where(buf, n, form_line);
  return buf;
}
static void tmismatch(Type *x, Type *y) {
  terr = tctx;
  TBuf t = {0}; tb_put(&t, "type mismatch: ");
  tb_type(&t, x, 0); tb_put(&t, " vs "); tb_type(&t, y, 0);
  if (tctx) { tb_put(&t, " in "); size_t at = t.n; tb_term(&t, tctx, 0); (void)at; }
  char m[sizeof TMSG]; snprintf(m, sizeof m, "%s", t.b); free(t.b); free(t.ids);
  tfail("%s", m);
}

static void unify(Type *x, Type *y) {
  x = find(x); y = find(y); if (x == y) return;
  if (x->kind == TARROW && y->kind == TARROW) { unify(x->a, y->a); unify(x->b, y->b); return; }
  /* nominal: equal only when both are the SAME declared type; then unify type
     arguments pairwise.  A nominal value may also be APPLIED as its
     Scott-encoded dispatch (match desugars scrut to application). */
  if (x->kind == TNOM && y->kind == TNOM) {
    if (strcmp(x->name, y->name)) tmismatch(x, y);
    for (Type *xa = x->a, *ya = y->a; xa && ya; xa = xa->b, ya = ya->b) unify(xa->a, ya->a);
    return;
  }
  if (x->kind == TNOM || y->kind == TNOM) {
    if (x->kind == TVR) { x->kind = TLINK; x->a = y; return; }
    if (y->kind == TVR) { y->kind = TLINK; y->a = x; return; }
    /* A nominal unifies with an arrow for Scott dispatch (match scrut) and
       for polymorphic values -- EXCEPT structured containers `list`/`string`,
       which must reject a raw numeral/arrow ((head 5), (cons 1 2) stay errors). */
    if (x->kind == TARROW || y->kind == TARROW) {
      Type *nom = (x->kind == TNOM) ? x : y, *arr = (x->kind == TNOM) ? y : x;
      if (arr->name && nom->name && (!strcmp(nom->name, "num") || !strcmp(nom->name, "float") || !strcmp(nom->name, "bool")
                                     || !strcmp(nom->name, "list") || !strcmp(nom->name, "string"))) {   /* (see A WRONG ARGUMENT COUNT) */
        terr = tctx; tfail("`%s` takes %d arguments, given %d: a function where a %s is needed", arr->name, arr->id >> 16, arr->id & 0xffff, nom->name);
      }
      if (nom->name && (!strcmp(nom->name, "list") || !strcmp(nom->name, "string"))) tmismatch(x, y);
      return;
    }
    tmismatch(x, y);
  }
  if (x->kind == TVR) { if (occurs(x, y)) { terr = tctx; tfail("infinite type"); } x->kind = TLINK; x->a = y; return; }
  if (y->kind == TVR) { if (occurs(y, x)) { terr = tctx; tfail("infinite type"); } y->kind = TLINK; y->a = x; return; }
  tmismatch(x, y);
}

/* ONLY binders live here (`\x.` and the self-recursive `f : a` slot): such an entry is a fresh variable
   unification may LINK LATER, so it cannot be cached at push time.  A def's scheme is closed, is reached
   through `def_find`'s hash, and has its free variables counted once in `envrc` (below). */
typedef struct { const char *name; Scheme s; } TEnv;
static TEnv *env;
static int envn, envcap;

static void env_push(const char *name, Scheme s) {
  if (envn >= envcap) env = realloc(env, (size_t)(envcap = envcap ? envcap * 2 : 128) * sizeof(TEnv));
  env[envn++] = (TEnv){name, s};
}

static void def_type(Def *d);
static int env_local(const char *name) { for (int i = envn - 1; i >= 0; i--) if (!strcmp(env[i].name, name)) return 1; return 0; }
static Scheme *env_find(const char *name) {
  for (int i = envn - 1; i >= 0; i--) if (!strcmp(env[i].name, name)) return &env[i].s;
  Def *d = def_find(name);
  /* MUTUAL RECURSION: a definition reached again while its own type is being inferred is a monomorphic hole,
     as in letrec -- its uses inside the cycle constrain it instead of re-entering the inference for ever. */
  if (d && d->typing) return &d->hole;
  if (d && !d->typed) def_type(d);             /* lazily: the first reference is what types a def */
  return (d && d->typed) ? &d->sch : NULL;
}

typedef struct { int *v; int n, cap; } IL;   /* growable like the refcount table above: a fixed one silently DROPS a free variable past its bound, and a dropped free variable is a wrong type -- the failure mode the datatype arity scope had */
static void il_push(IL *l, int id) { if (l->n == l->cap) l->v = realloc(l->v, (size_t)(l->cap = l->cap ? l->cap * 2 : 64) * sizeof(int)); l->v[l->n++] = id; }

static void fv(Type *t, IL *f) {
  t = find(t);
  if (t->kind == TVR) {
    for (int i = 0; i < f->n; i++) if (f->v[i] == t->id) return;
    il_push(f, t->id); return;
  }
  if (t->kind == TARROW) { fv(t->a, f); fv(t->b, f); }
  if (t->kind == TNOM && t->a) fv(t->a, f);
  if (t->kind == TARG) { fv(t->a, f); if (t->b) fv(t->b, f); }
}

/* ---- environment free-variable set (see the TEnv comment): membership is a refcount
   lookup, so `generalize` never iterates the environment and its answer depends on the
   environment as a *set*, not on the order entries were pushed. ---- */
static int *envrc; static int envrc_cap;
static void rc_grow(int id) {
  if (id < envrc_cap) return;
  int nc = envrc_cap ? envrc_cap : 1024;
  while (nc <= id) nc *= 2;
  envrc = realloc(envrc, (size_t)nc * sizeof(int));
  memset(envrc + envrc_cap, 0, (size_t)(nc - envrc_cap) * sizeof(int));
  envrc_cap = nc;
}
static int rc_has(int id) { return id < envrc_cap && envrc[id] > 0; }

static int *mid;
static Type **mty;
static int mn, mcap;

static Type *inst_rec(Type *t) {
  t = find(t);
  if (t->kind == TVR) {
    for (int i = 0; i < mn; i++)
      if (mid[i] == t->id) return mty[i];
    return t;
  }
  if (t->kind == TARROW) return tarrow(inst_rec(t->a), inst_rec(t->b));
  if (t->kind == TARG) return targ(inst_rec(t->a), t->b ? inst_rec(t->b) : NULL);
  if (t->kind == TNOM) { Type *n = tnom0(t->name); Type **cur = &n->a; for (Type *k = t->a; k; k = k->b) { *cur = targ(inst_rec(k->a), NULL); cur = &(*cur)->b; } return n; }
  return t;
}

static Type *instantiate(Scheme *s) {
  mn = 0; if (s->nq > mcap) { mcap = s->nq; mid = realloc(mid, (size_t)mcap * sizeof(int)); mty = realloc(mty, (size_t)mcap * sizeof *mty); }
  for (int i = 0; i < s->nq; i++) { mid[mn] = s->q[i]; mty[mn++] = tvar(); }
  return inst_rec(s->t);
}

static Scheme generalize(Type *t) {
  IL f = {0}; fv(t, &f);
  IL dyn = {0};   /* binder entries first: O(1) each while the pushed variable is still bare, so only an entry whose variable was linked needs the walk */
  for (int i = 0; i < envn; i++) {
    Type *u = find(env[i].s.t);
    if (u->kind == TVR) il_push(&dyn, u->id);
    else fv(env[i].s.t, &dyn);
  }
  int qn = 0;
  for (int j = 0; j < f.n; j++) {
    int esc = rc_has(f.v[j]);                         /* free in a def scheme's type, so never quantified here */
    for (int k = 0; !esc && k < dyn.n; k++) esc = dyn.v[k] == f.v[j];
    if (!esc) f.v[qn++] = f.v[j];                     /* compact in place: f's buffer becomes the scheme's own */
  }
  free(dyn.v);
  Scheme s; s.nq = qn; s.q = f.v; s.t = t; return s;
}

static Type *infer(Term *t);
/* A MATCH OVER A DATATYPE.  `(match s (C1 ..) (C2 x y) ..)` is the positional Scott dispatch `((s b1) b2) ..`,
   and typed as that application a recursive datatype could not be traversed recursively: the scrutinee's
   type would have to be an arrow mentioning itself (an infinite type).  Each branch application names its
   constructor (the parser writes `match:<Ctor>`), so the scrutinee is that datatype -- the constructor's
   nominal result type -- each branch is "the constructor's fields -> the result", and all branches share
   the result.  A branch whose pattern names no constructor (`_`, a variable) is typed loosely. */
static int is_match_app(const Term *t) { return t && t->type == TAPP && t->name && !strncmp(t->name, "match:", 6); }
/* (the links of ONE match: as many as its datatype has constructors -- the outermost arm's id names it -- so a
   scrutinee that is itself a match is typed as one, not taken for more arms; left: -1 when the arms carry no id) */
static int match_links(const Term *t) {
  const Term *a = t->r;
  if (!(a && a->type == TAPP && a->l && a->l->type == TLAM && a->l->name && !strcmp(a->l->name, "_m") && a->r && a->r->type == TNUM)) return -1;
  const LinCtor *ci = lin_ctor_info(strtoll(a->r->name, NULL, 10));
  return ci ? ci->m : -1;
}
static Type *infer_match_n(Term *t, Type **scrut, int left);
static Type *infer_match(Term *t, Type **scrut) { return infer_match_n(t, scrut, match_links(t)); }
static Type *infer_match_n(Term *t, Type **scrut, int left) {
  Type *r;
  if (is_match_app(t->l) && left != 1) r = infer_match_n(t->l, scrut, left > 0 ? left - 1 : -1);
  else { *scrut = infer(t->l); r = tvar(); }
  Scheme *cs = env_find(t->name + 6);
  Type *b = infer(t->r);
  if (!cs) return r;
  Type *ct = instantiate(cs), *exp = r;
  Type *fields[64]; int nf = 0;                      /* (a constructor's fields; more than this types loosely) */
  for (Type *k = find(ct); k->kind == TARROW && nf < 64; k = find(k->b)) { fields[nf++] = k->a; ct = k->b; }
  ct = find(ct);
  if (ct->kind != TNOM) return r;                    /* not a datatype constructor: loose */
  tctx = t; unify(*scrut, ct);
  for (int i = nf - 1; i >= 0; i--) exp = tarrow(fields[i], exp);
  tctx = t; unify(b, exp);
  return r;
}
static Type *infer(Term *t) {
  switch (t->type) {
  case TVAR: {
    Scheme *s = env_find(t->name);
    if (!s) { terr = t; tfail("unbound variable '%s'", t->name); }
    return instantiate(s);
  }
  case TLAM: {
    if (t->annot) return instantiate(&(Scheme){.nq = 0, .t = t->annot});   /* a literal states its own type */
    Type *a = tvar(); env_push(t->name, (Scheme){.nq = 0, .t = a});
    Type *b = infer(t->l); envn--; return tarrow(a, b);
  }
  case TAPP: {
    /* The `if` form ((c a) b), marked by the parser: c is a bool, both branches one type, and that is the
       result.  Without the rule the boolean only unifies loosely with an arrow and the result is untyped. */
    if (t->name && !strcmp(t->name, "if") && t->l && t->l->type == TAPP) {
      Type *c = infer(t->l->l); tctx = t; unify(c, tnom0("bool"));
      Type *a = infer(t->l->r), *b = infer(t->r);
      tctx = t; unify(a, b); return a;
    }
    if (is_match_app(t)) { Type *sc = NULL; return infer_match(t, &sc); }
    if (t->l && t->l->type == TLAM) {
      env_push(t->l->name, generalize(infer(t->r)));
      Type *b = infer(t->l->l); envn--; return b;
    }
    Type *f = infer(t->l), *x = infer(t->r), *r = tvar();
    /* A WRONG ARGUMENT COUNT.  Application is curried, and a number may be applied or a function stand for one (a
       numeral IS a function), so the types alone let `(add s (f 1))` through, `f` taking two, and the program prints a
       page of lambdas.  A call of a definition with fewer arguments than it has lambdas is marked on its type, and a
       number, boolean, list or string needed there is an error that says so; more arguments than it takes, where what
       it returns is a number, is one too. */
    int given = 1; const Term *h = t->l; while (h && h->type == TAPP && h->l && h->l->type != TLAM) { given++; h = h->l; }
    Def *d = h && h->type == TVAR && !env_local(h->name) ? def_find(h->name) : NULL;
    int arity = 0; if (d) for (const Term *b = d->term; b && b->type == TLAM && arity < 0x7fff; b = b->l) arity++;
    if (arity && given == arity + 1) {
      Type *ft = find(f);
      if (ft->kind == TNOM && ft->name && (!strcmp(ft->name, "num") || !strcmp(ft->name, "float"))) {
        terr = t; tfail("`%s` takes %d argument%s, given more", h->name, arity, arity == 1 ? "" : "s");
      }
    }
    tctx = t; unify(f, tarrow(x, r));
    if (given < arity && given <= 0xffff) {
      Type *rt = find(r);
      if (rt->kind == TARROW) { Type *part = tarrow(rt->a, rt->b); part->name = h->name; part->id = arity << 16 | given; return part; }
    }
    return r;
  }
  case TLET: {
    if (env_find(t->name)) {
      env_push(t->name, generalize(infer(t->l)));
      Type *b = infer(t->r); envn--; return b;
    }
    Type *a = tvar();
    env_push(t->name, (Scheme){.nq = 0, .t = a});
    unify(a, infer(t->l)); envn--;
    env_push(t->name, generalize(a));
    Type *b = infer(t->r); envn--; return b;
  }
  case TDEFX: return infer(t->l);
  case TFLOAT: return tnom0("float");   /* a float literal: its bits are a numeral, its TYPE says float */
  case TNUM: return tvar();   /* numeral literal: fresh polymorphic type, as TFLOAT */
  }
  return NULL;
}

/* A def scheme's free variables are counted ONCE PER DEF, not once per check: walking every scheme on every
   check rediscovered an unchanging answer (160k walks), and the lookup must go through `def_find`'s hash --
   pushing the defs into a scan array made it a linear strcmp walk (9.4M entries scanned for the prelude). */
static void count_free(Scheme *s) {
  IL f = {0}; fv(s->t, &f);
  for (int j = 0; j < f.n; j++) { rc_grow(f.v[j]); envrc[f.v[j]]++; }
  free(f.v);
}
static void env_load_defs(int top) {
  static int reg_n = 0;                     /* defs whose free variables are already counted */
  for (int i = reg_n; i < ndefs; i++) if (defs[i].typed) count_free(&defs[i].sch);
  reg_n = ndefs;
  if (top) envn = 0;                        /* the reset is leak recovery, and only the outermost check may do it */
}

/* DEFERRED to the first reference: defs precede their uses, so the graph is a DAG; typing the 591 prelude defs is
   28.7ms of the 61.6ms startup and a program touches a fraction of them.  A scheme typed after `env_load_defs`' watermark has gone by is counted here. */
static void def_type(Def *d) {
  char err[512]; Scheme sch; int sav = envn; const char *nm = strrchr(d->name, '.'); Term *b = d->raw ? d->raw : d->term;
  d->typing = 1; d->hole = (Scheme){ .nq = 0, .t = tvar() };
  int ok = d->rec ? type_check_rec(nm ? nm + 1 : d->name, b, &sch, err, sizeof err) : type_check(b, &sch, err, sizeof err);
  d->typing = 0;
  envn = sav;
  if (!ok) {   /* an ill-typed def reports at its first use, naming itself and where it is */
    char wb[400]; lin_errors++;
    if (terr && terr->line) printf("error: %s (in '%s' at %s)\n", err, d->name, lin_type_where(wb, sizeof wb, d->line));
    else if (d->file) printf("error: %s (in '%s' at %s:%d)\n", err, d->name, d->file, d->line);
    else printf("error: %s (in '%s' at line %d)\n", err, d->name, d->line);
    return;
  }
  d->sch = sch; d->typed = 1; count_free(&sch);
}

/* A `define!` STATES its type; this checks the body against it.  A concrete contradiction -- the body makes a
   number where the annotation says bool, takes one argument where it says two of a datatype -- is an error.
   A type VARIABLE in the annotation stands for whatever the body has there, so `(define! x a ...)` is still
   how a program says "trust this": the annotation is then the abstraction, and the checker only confirms the
   two can agree.  A body written in the net's own protocol (a name starting with `_`: _op, _ffi, _cl_cons ..)
   has no type the checker can derive -- that is what its annotation is FOR -- and stays trusted. */
static int protocol_body(const Term *t) {
  if (!t) return 0;
  if (t->type == TVAR) { const char *b = strrchr(t->name, '.'); b = b ? b + 1 : t->name; return b[0] == '_'; }
  if (t->type == TLAM && t->name[0] == '_') return 1;
  return protocol_body(t->l) || protocol_body(t->r);
}
int type_check_annot(const char *name, int rec, Term *body, Type *annot, char *err, int errsz) {
  if (protocol_body(body)) return 1;
  jmp_buf jb, *sav = TJ; int top = TJ == &TJB; TJ = &jb;
  if (setjmp(jb)) { TJ = sav; snprintf(err, errsz, "%s", TMSG); return 0; }
  env_load_defs(top);
  Scheme sc = scheme_all(annot);
  if (rec) env_push(name, sc);
  Type *bt = infer(body);
  if (rec) envn--;
  tctx = NULL; unify(bt, instantiate(&sc));
  TJ = sav; return 1;
}

int type_check(Term *t, Scheme *out, char *err, int errsz) {
  jmp_buf jb, *sav = TJ; int top = TJ == &TJB; TJ = &jb; terr = NULL;   /* only the OUTERMOST check may reset the binder stack */
  if (setjmp(jb)) { TJ = sav; snprintf(err, errsz, "%s", TMSG); return 0; }
  env_load_defs(top); *out = generalize(infer(t)); TJ = sav; return 1;
}

int type_check_rec(const char *name, Term *body, Scheme *out, char *err, int errsz) {
  jmp_buf jb, *sav = TJ; int top = TJ == &TJB; TJ = &jb; terr = NULL;   /* only the OUTERMOST check may reset the binder stack */
  if (setjmp(jb)) { TJ = sav; snprintf(err, errsz, "%s", TMSG); return 0; }
  env_load_defs(top); Type *a = tvar(); env_push(name, (Scheme){.nq = 0, .t = a});
  unify(a, infer(body)); envn--; *out = generalize(a); TJ = sav; return 1;
}

static void print_rec(Type *t, int par) {
  t = find(t);
  if (t->kind == TVR) {
    if (t->id < 26) putchar('a' + t->id); else printf("t%d", t->id);
    return;
  }
  if (t->kind == TARROW) {
    if (par) putchar('(');
    print_rec(t->a, 1); printf(" -> "); print_rec(t->b, 0);
    if (par) putchar(')');
    return;
  }
  if (t->kind == TNOM) { fputs(t->name ? t->name : "?", stdout); for (Type *k = t->a; k; k = k->b) { putchar(' '); print_rec(k->a, 2); } return; }
  if (t->kind == TARG) { print_rec(t->a, 2); return; }
  putchar('?');
}

void scheme_print(Scheme *s) { print_rec(s->t, 0); }

/* A TYPE AS A READER'S DESCRIPTOR (lin.h): what readback needs to print a value of it, as text a driver can
   parse.  N num, B bool, F float, L<elem> list (the cell encoding), P<i>; a datatype parameter, D<name>(<args>) a
   datatype, ? anything else (a variable, an arrow). */
static void desc_rec(Type *t, char **b, size_t *len, size_t *cap) {
#define DPUT(str) do { size_t l_ = strlen(str); while (*len + l_ + 1 > *cap) { *cap = *cap ? *cap * 2 : 64; *b = realloc(*b, *cap); } memcpy(*b + *len, (str), l_ + 1); *len += l_; } while (0)
  if (t && t->kind != TPARAM) t = find(t);
  if (!t) { DPUT("?"); return; }
  if (t->kind == TPARAM) { char tmp[32]; snprintf(tmp, sizeof tmp, "P%d;", t->id); DPUT(tmp); return; }
  if (t->kind == TARG) { desc_rec(t->a, b, len, cap); return; }
  if (t->kind != TNOM || !t->name) { DPUT("?"); return; }
  if (!strcmp(t->name, "num")) { DPUT("N"); return; }
  if (!strcmp(t->name, "bool")) { DPUT("B"); return; }
  if (!strcmp(t->name, "float")) { DPUT("F"); return; }
  if (!strcmp(t->name, "list")) { DPUT("L"); if (t->a) desc_rec(t->a->kind == TARG ? t->a->a : t->a, b, len, cap); else DPUT("?"); return; }
  DPUT("D"); DPUT(t->name); DPUT("(");
  for (Type *k = t->a; k; k = k->b) desc_rec(k->kind == TARG ? k->a : k, b, len, cap);
  DPUT(")");
#undef DPUT
}
char *type_desc(Type *t) { char *b = NULL; size_t len = 0, cap = 0; desc_rec(t, &b, &len, &cap); if (!b) { b = malloc(2); strcpy(b, "?"); } return b; }
Type *type_var(void) { return tvar(); }
Type *type_arrow(Type *a, Type *b) { return tarrow(a, b); }
Type *type_nominal(const char *name) { return tnom0(name); }
Type *type_arg(Type *arg) { return targ(arg, NULL); }
Type *type_param(int idx) { return tparam(idx); }

Scheme scheme_all(Type *t) {
  IL f = {0}; fv(t, &f);
  Scheme s; s.nq = f.n; s.q = f.v; s.t = t; return s;
}
