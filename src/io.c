#include "lin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef LIN_STATIC
#include <dlfcn.h>
#endif

/* The core's value readers: net STRUCTURE in, a value out -- under an encoding the CALLER states (lin.h's
   value-ENCODINGS block says why a node cannot say which value it holds).  The source of meaning is the type
   the compiler computed, a domain a driver declared, or a slot's FFI signature; a reader given NONE must
   DECLINE (readback then prints the structure) rather than guess.  What a value MEANS beyond its shape -- the
   table behind a float box, FFI dispatch -- is never the core's: the core keeps the encoding WALKS (below), the
   box builders, the arg-spine decoder and the dispatchers to whoever declares LIN_WANT_READBACK. */
static Net *N;
/* Where readback's VALUE is written.  Loading the prelude must still EVALUATE its top-level forms
   -- FFI dispatch happens in readback, so `(set_driver "arith")` in std/drivers/arith.lin only runs
   when the value is observed -- but it must not land in the program's own output, which a `; expect`
   line would then be one line off from.  The prelude therefore points this at a sink, and the READBACK
   driver (std/drivers/readback.c) is who writes into it. */
FILE *lin_out = NULL;

static inline int live(const Net *n, Port p) { return p.node >= 0 && p.node < n->nn && !n->dead[p.node]; }
static inline Port wr(const Net *n, Port p) { return n->wire[p.node * 3 + p.port]; }
void lin_domains_init(void) {
  /* The builtin domains are nominal TYPES too: nothing here is keyed by a carrier name any more. */
  nominal_register("bool", 0);
  nominal_register("num", 0);
  nominal_register("float", 0);
  nominal_register("list", 1);
  nominal_register("vec", 1);    /* (std/array.lin: a vector's type, whatever stores it) */
  /* An EFFECT's type (std/io.lin).  Its encoding applies the effect's own binder to a continuation that is
     itself an effect, so as a structural type it is infinite and a program that loops through effects could
     not be typed at all ("infinite type").  Named, it is one type: what `io_wait`, `io_print`, `io_loop` and
     `io_done` build. */
  nominal_register("io", 0);
}

/* ---------------- fan walks ----------------  Fan chains: `dup_hop` is the crossing walk, `skip_dup` the plain one.  A CHAIN MAY CYCLE and the bound
   is the net's size, so one such walk used to cost the whole net (7.7k walks = 17.7 of 18.6s); Floyd
   finds the cycle and the walk takes the same last step by arithmetic, so the port is unchanged. */
/* A crossing walk that ARRIVES AT A FAN'S PRINCIPAL has to choose a copy: the value behind a fan-in is not one
   value but one per copy, and the walk takes copy 1.  That is right for a reader that only wants a shape, and
   wrong for one that wants THE value -- so every such choice is counted, and a fold whose operands needed one
   knows its value is not the same for every copy (std/drivers/arith.c). */
static LinCtor *ctors; static int64_t nctors, cctors;
int64_t lin_ctor_register(const char *dt, const char *name, int m, int i, int k) {
  for (int64_t j = nctors; j-- > 0; )                   /* a reloaded declaration keeps its ID */
    if (!strcmp(ctors[j].dt, dt) && !strcmp(ctors[j].name, name) && ctors[j].m == m && ctors[j].i == i && ctors[j].k == k) return j + 1;
  if (nctors >= cctors) ctors = realloc(ctors, (size_t)(cctors = cctors ? cctors * 2 : 32) * sizeof *ctors);
  ctors[nctors] = (LinCtor){ lin_intern(dt, strlen(dt)), lin_intern(name, strlen(name)), m, i, k, NULL, lin_ctor_prog };
  return ++nctors;
}
int lin_ctor_prog, lin_ctor_std;
void lin_ctor_set_fdesc(int64_t id, const char *fdesc) { if (id >= 1 && id <= nctors && fdesc) ctors[id - 1].fdesc = lin_intern(fdesc, strlen(fdesc)); }
const char *lin_result_desc;
const LinCtor *lin_ctor_info(int64_t id) { return id >= 1 && id <= nctors ? &ctors[id - 1] : NULL; }
/* The latest declaration of that name wins, as a definition does -- the PROGRAM's before the library's: a library
   module loaded lazily, after the program declared a constructor of the same name, stands for one loaded before
   it (main.c, def_find, says the same of definitions). */
int64_t lin_ctor_lookup(const char *name) {
  const char *dot = strrchr(name, '.');
  if (lin_ctor_std) {                                  /* the library's own code means the library's */
    for (int64_t j = nctors; j-- > 0; ) {
      const char *cn = ctors[j].name, *cd = strrchr(cn, '.');
      if (!ctors[j].prog && (!strcmp(cn, name) || (cd && !strcmp(cd + 1, name)) || (dot && !strcmp(dot + 1, cd ? cd + 1 : cn)))) return j + 1;
    }
    return 0;                                          /* (not loaded yet: ctor_find asks for it) */
  }
  if (dot) for (int64_t j = nctors; j-- > 0; ) if (!strcmp(ctors[j].name, name)) return j + 1;   /* a qualified name means that one */
  for (int pass = 1; pass >= 0; pass--)
    for (int64_t j = nctors; j-- > 0; ) {
      if (pass && !ctors[j].prog) continue;
      const char *cn = ctors[j].name, *cd = strrchr(cn, '.');
      if (!strcmp(cn, name) || (cd && !strcmp(cd + 1, name)) || (dot && !strcmp(dot + 1, cd ? cd + 1 : cn))) return j + 1;
    }
  return 0;
}
int64_t lin_fan_ambiguous;
/* CHOOSING A COPY.  A reader that stands for ONE copy of a superposition (a fold driver reading a redex it
   split per copy) says which: fan node -> the auxiliary port of that copy.  A crossing walk arriving at a
   chosen fan's principal takes that port, and that is not ambiguous; arriving at any other fan's principal
   it takes copy 1 as always, counts the choice, and names the first such fan in `lin_fan_undecided`. */
int lin_fan_undecided = -1;
int lin_read_at = -1, lin_read_crossed;
static int *fch_node, *fch_port, fch_n, fch_cap;
void lin_fan_choose(int node, int port) {
  if (fch_n >= fch_cap) { fch_cap = fch_cap ? fch_cap * 2 : 16; fch_node = realloc(fch_node, (size_t)fch_cap * sizeof *fch_node);
                          fch_port = realloc(fch_port, (size_t)fch_cap * sizeof *fch_port); }
  fch_node[fch_n] = node; fch_port[fch_n] = port; fch_n++;
}
void lin_fan_unchoose_all(void) { fch_n = 0; }
/* FOLLOWING THE COPY A WALK CAME DOWN.  A walk that enters a fan by a copy port stands, from then on, for that copy
   of what the fan shares: a fan of the same label met later from its principal is that copy's way back out, and
   the walk leaves by the same port -- the pairing of fans that interaction itself makes, and the one net_reify_data
   (rd_term) rebuilds a value by.  A reader that needs it -- the effect runner reading a world call's operands, which
   a recursion's body holds one per copy -- turns it on (lin_fan_follow_begin) and every walk records the copy ports
   it enters by; the record is cut back to a mark where a read branches off (each operand from the spine). */
/* Each entry is a way in (a fan entered by copy port aux) or a way out (a fan left from its principal, by aux).
   A read walks the same stretch more than once -- a shape probe, then the read -- so both are kept per NODE: a fan
   entered again by the same port is not a second way in, and a fan left once is left the same way every time. */
static Scope *ffl_lab; static int *ffl_aux, *ffl_node; static char *ffl_out; static int ffl_n, ffl_cap, ffl_on;
void lin_fan_follow_begin(void) { ffl_on++; if (ffl_on == 1) ffl_n = 0; }
void lin_fan_follow_end(void) { if (ffl_on > 0 && --ffl_on == 0) ffl_n = 0; }
int  lin_fan_follow_mark(void) { return ffl_n; }
void lin_fan_follow_cut(int mark) { if (mark >= 0 && mark <= ffl_n) ffl_n = mark; }
static void ffl_push(const Net *n, Port q, int out) {
  for (int i = ffl_n - 1; i >= 0; i--) if (ffl_node[i] == q.node && ffl_out[i] == out && (out || ffl_aux[i] == q.port)) return;
  if (ffl_n >= ffl_cap) { ffl_cap = ffl_cap ? ffl_cap * 2 : 32; ffl_lab = realloc(ffl_lab, (size_t)ffl_cap * sizeof *ffl_lab);
                          ffl_aux = realloc(ffl_aux, (size_t)ffl_cap * sizeof *ffl_aux); ffl_node = realloc(ffl_node, (size_t)ffl_cap * sizeof *ffl_node);
                          ffl_out = realloc(ffl_out, (size_t)ffl_cap); }
  ffl_lab[ffl_n] = n->scope[q.node]; ffl_aux[ffl_n] = q.port; ffl_node[ffl_n] = q.node; ffl_out[ffl_n] = (char)out; ffl_n++;
}
/* The copy port a walk came down a fan of this label by (0: none).  Fans of one label NEST -- a recursion's calls
   are copies of copies of its body -- so a way out closes the latest way in NOT YET CLOSED, as brackets do: each
   way out met going back down the record skips one way in. */
static int ffl_find(Net *n, int fan) {
  for (int i = ffl_n - 1; i >= 0; i--) if (ffl_out[i] && ffl_node[i] == fan) return ffl_aux[i];   /* (left before) */
  int skip = 0;
  for (int i = ffl_n - 1; i >= 0; i--) {
    if (!scope_eq(n, ffl_lab[i], n->scope[fan])) continue;
    if (ffl_out[i]) { skip++; continue; }
    if (skip) { skip--; continue; }
    ffl_push(n, (Port){fan, ffl_aux[i]}, 1);
    return ffl_aux[i];
  }
  return 0;
}
/* WHEN COPY 1 IS NOT A GUESS.  A fan's label is its sharing point.  One that ENCLOSES the reader's position shares
   a value bound around it -- a variable used more than once -- and every copy of it is that one value, so copy 1
   reads as well as copy 2.  Any other fan arrived at from its principal joins copies that differ -- the instances of a function body that recursion or
   a shared closure made -- and which one the reader stands for is not known here.  Measured: tri, choosing its next
   step with `if`, run three times through one closure.  The `add` of the results read the first through a fan of
   the closure's body, took copy 1 and forced it: that copy was the recursive call of a call that had already
   stopped at n = 0, and its `sub n 1` went to -1, -2, ... for good, its label two branches off the reader's path.
   A label ONE branch off -- a child of a level on the path, on the other side of that application -- is the
   sharing point at the root of what the application passes across: the reader receives that whole, and reads it
   as well through either copy.  Measured: wisps.lin's floats cross only such fans (about 20 reads a frame, the
   same picture as the compiled turn's); stopping them sent its turn to an uncompilable split, 5 s -> no frame in
   10 min.  A Linden scene (three.lin) crosses only enclosing fans, many thousands of times a frame.
   A FRESH label (net_fresh_label) is not one of these: no path names it, and it is the label a declined recursive
   call is copied under (fn.c, y_expand), so its fan-ins join this call's copy of the body with the next call's.
   Measured (test/fuzz_net.py): r2 passing r1's result on as r1's counter, (r2 3 3), read r1's `eq n 0` through
   such a fan-in, took the wrong call's copy and never stopped; it stops at the fan now, and answers 12. */
static int fan_encloses(const Net *n, int fan, int at) {
  int l = (int)net_instance_of(n, n->scope[fan]);                /* (a call's instance reads as its program label) */
  if (!l) return 1;                                               /* the root's sharing point */
  if (!n->lv_parent[l] && n->lv_bit[l] >= 3) return 0;            /* a fresh label: one call's copy or the next's */
  int lp = n->lv_parent[l];                                       /* (one branch off: what an application passes) */
  return (l && net_level_within(n, (Scope)l, (Scope)at)) || (lp && net_level_within(n, (Scope)lp, (Scope)at));
}
/* A read under lin_read_at that reaches the principal of a fan whose copies differ STOPS THERE: the walk returns
   that fan's principal, which reads as no value.  Copy 1 beyond it is a guess the read may not act on, and
   walking on to see it cost the walk every fan behind: a call's binder shared by every later call is one
   fan-in per call, and a lazy left fold read across all of them on each addition (#43). */
static int fw_stop;
/* A CHOSEN COPY IS CHOSEN FOR EVERY WALK.  The plain walk does not cross a fan -- a spine reached through one stands
   for one value (cell_layer) -- but a fan the reader has CHOSEN is no guess, and the plain walk takes that copy as
   the crossing walk does.  Measured: `(fmul (fcos (i2f i)) K)` in a loop body the recursion copies.  The fold split
   the fmul per copy (op_split) and read each copy's operand under its choice, but the operand list's cell, at the
   chosen fan-in, was read by the plain walk, which went back out of the fan: no value, so the fold went to the soft
   float's pure-Lin body, and one copy's `(add X X)` gave X + 0 where the compiled code gives 2X.  An unchosen fan is
   still not crossed, and not named here either: naming it split redexes the plain readers had always left whole
   (measured: test/fuzz_net.py's program 45 then read a discarded node). */
static inline Port fstep(Net *n, Port q, int cross) {
  if (q.port != 0) { if (ffl_on) ffl_push(n, q, 0); return wr(n, (Port){q.node, 0}); }
  for (int i = fch_n - 1; i >= 0; i--) if (fch_node[i] == q.node) return wr(n, (Port){q.node, fch_port[i]});
  if (ffl_on) { int a = ffl_find(n, q.node); if (a) return wr(n, (Port){q.node, a}); }
  if (!cross) return wr(n, (Port){q.node, 0});
  lin_fan_ambiguous++;
  if (lin_fan_undecided < 0) lin_fan_undecided = q.node;
  if (lin_read_at >= 0 && !fan_encloses(n, q.node, lin_read_at)) { lin_read_crossed = 1; fw_stop = 1; return q; }
  return wr(n, (Port){q.node, 1});
}
#define FSTEP(q) fstep(n, (q), cross)
static inline Port fan_walk_from(Net *n, Port p, int cross, int64_t lim) {
  Port a = p, b = p; int64_t st = 0, L = 1; int chase = 1;
  for (; st < lim && live(n, a) && n->tag[a.node] == DUP; st++) {
    fw_stop = 0; a = FSTEP(a);
    if (fw_stop) return a;
    if (!live(n, a) || n->tag[a.node] != DUP) break;
    if (!chase) continue;          /* (the chaser left the fans: no cycle, and the walk goes on to the end alone --
                                      measured: a walk across four fans stopped ON the second, a fan, not a value) */
    if (!live(n, b) || n->tag[b.node] != DUP) { chase = 0; continue; }
    b = FSTEP(b);
    if (!live(n, b) || n->tag[b.node] != DUP) { chase = 0; continue; }
    b = FSTEP(b);
    if (a.node == b.node && a.port == b.port) break;
  }
  if (!chase || !live(n, a) || n->tag[a.node] != DUP || a.node != b.node || a.port != b.port) return a;
  for (Port c = FSTEP(a); (c.node != a.node || c.port != a.port) && L < lim; L++) c = FSTEP(c);
  for (int64_t r = (lim - st - 1) % L; r > 0 && live(n, a) && n->tag[a.node] == DUP; r--) a = FSTEP(a);
  return a;
}
/* The walk's copy-to-principal stretches are net_descend's, whose answers are kept: a reader crossing the same
   waiting fans again pays one step for all of them.  The rest of the walk -- at principals, where a crossing
   walk chooses a copy -- is as before, given what remains of its budget, so it ends where it always did. */
Port net_force_val(Net *n, Port p);
/* FOLLOWING, A WALK FORCES WHERE IT ARRIVES.  A read forces its value and then walks to it; past a fan it took by the
   copy it came down, it can arrive at a computation of that copy that nothing has forced (a reduction stops at the
   fan).  So the walk forces what it arrives at and walks on from the value, until it arrives at a value. */
static inline Port fan_walk_follow(Net *n, Port p, int cross) {
  Port a = fan_walk_from(n, p, cross, (int64_t)n->nn);
  for (int64_t i = 0; i < n->nn && live(n, a) && (n->tag[a.node] == APP && a.port == 1); i++) {
    Port v = net_force_val(n, a);
    if (v.node == a.node && v.port == a.port) break;
    a = live(n, v) && n->tag[v.node] == DUP ? fan_walk_from(n, v, cross, (int64_t)n->nn) : v;
  }
  return a;
}
static inline Port fan_walk(Net *n, Port p, int cross) {
  int64_t lim = (int64_t)n->nn, h = 0;
  if (!live(n, p) || n->tag[p.node] != DUP) return p;
  if (ffl_on) return fan_walk_follow(n, p, cross);                    /* (following: every fan entered is recorded) */
  if (p.port == 0) return fan_walk_from(n, p, cross, lim);
  Port a = net_descend(n, p, &h);
  if (live(n, a) && n->tag[a.node] == DUP && a.port != 0) return fan_walk_from(n, p, cross, lim);   /* (a ring of fans: walked as before) */
  if (!live(n, a) || n->tag[a.node] != DUP) return a;
  return fan_walk_from(n, a, cross, lim - h);
}
static inline Port dup_hop(Net *n, Port p) { return fan_walk(n, p, 1); }
static inline Port skip_dup(Net *n, Port p) { return fan_walk(n, p, 0); }
/* Deref a DUP chain to the underlying wire; pure. */
Port net_dhop(Net *n, Port p) { return skip_dup(n, p); }
/* Exported so a driver reading a shared subterm reaches it exactly as the core does. */
Port net_dup_hop(Net *n, Port p) { N = n; return dup_hop(n, p); }

/* Force the value at `p` and return a port that still names it.
   Readback holds the VALUE end of a wire, and forcing fires the redex that end may itself name; β then
   consumes BOTH nodes of the pair and `p` dies with them, so every later read sees a discarded node and
   the value prints as `_`.  pair_boundary joins the pair's body port to the port its RESULT was wired
   to, so the value is one hop past the consumer's end -- which the rule never touches -- and that is
   where the port is re-aimed; without this, forcing during readback destroyed what it was forcing.
   FORCING IS REDUCTION, which is why the primitive is the core's. */
Port net_force_val(Net *n, Port p) {
  for (int i = 0; i < n->nn; i++) {   /* a walk of DISTINCT nodes: the net's own count is the only bound, and the p==v check closes a cycle */
    if (p.node < 0 || p.node >= n->nn) return p;
    Port s = wr(n, p);
    if (lin_read_crossed) return p;                  /* (past a fan whose copies differ: see lin_read_at) */
    if (!n->dead[p.node]) {                         /* (the reduction it runs reads for itself, under no read's rule) */
      int at = lin_read_at, fo = ffl_on; lin_read_at = -1; ffl_on = 0; net_force(n, p); lin_read_at = at; ffl_on = fo;
    }
    if (!n->dead[p.node]) return p;
    if (s.node < 0 || s.node >= n->nn || n->dead[s.node]) return p;
    Port v = wr(n, s);
    if (v.node < 0 || v.node >= n->nn || n->dead[v.node]) return p;
    if (v.node == p.node && v.port == p.port) return p;
    p = v;
  }
  return p;
}

/* A VALUE FORCED AS DATA (the io loop's state, std/drivers/readback.c; a constant definition, main.c's
   def_precompile).  Under needed order a part of a value that nothing looks at is never evaluated; forced as
   data, the value is forced, and if it is a constructor -- a chain of abstractions whose body applies one of the
   chain's own variables (the Scott encoding every datatype, list, number and boolean has) -- so is each field.  Anything else (a function) is left as it is: entering it could
   unfold a recursion forever.  Each node is visited once, so shared data is forced once. */
static Port *df_stk; static size_t df_cap; static unsigned *df_seen; static size_t df_seen_cap; static unsigned df_gen;
int (*lin_data_fold)(Net *n, Port use);
static void df_grow(Net *n) {                     /* the seen marks cover every node: forcing allocates */
  if (df_seen_cap >= (size_t)n->nn) return;
  size_t o = df_seen_cap; df_seen_cap = (size_t)n->nn * 2;
  df_seen = realloc(df_seen, df_seen_cap * sizeof *df_seen); memset(df_seen + o, 0, (df_seen_cap - o) * sizeof *df_seen);
}
int net_force_data(Net *n, Port use, int64_t limit) {   /* use: the consumer's end of the value's wire */
  size_t sp = 0; int top_ctor = -1;
  if (++df_gen == 0) { memset(df_seen, 0, df_seen_cap * sizeof *df_seen); df_gen = 1; }
#define DF_PUSH(x) do { if (sp == df_cap) df_stk = realloc(df_stk, sizeof *df_stk * (df_cap = df_cap ? df_cap * 2 : 64)); \
                        df_stk[sp++] = (x); } while (0)
  /* the stack holds CONSUMER ends (a port whose wire leads to the term): forcing re-aims wires, and these stay */
  DF_PUSH(use);
  while (sp) {
    if (limit > 0 && n->steps > limit) return 0;   /* (the budget: what is left is left lazy) */
    Port at = df_stk[--sp];
    if (at.node < 0 || at.node >= n->nn || n->dead[at.node]) continue;
    Port v = net_force_val(n, wr(n, at));
    if (v.node < 0 || v.node >= n->nn || n->dead[v.node] || n->tag[v.node] != LAM || v.port != 0) continue;
    if (lin_data_fold && lin_data_fold(n, at)) continue;   /* (a pure foreign call: its value, see lin.h) */
    df_grow(n);
    if (df_seen[v.node] == df_gen) continue;
    df_seen[v.node] = df_gen;
    /* the chain of binders: each body forced in turn, while it is another abstraction */
    int lam = v.node, nchain = 0, chain_top = lam;
    Port body;
    for (;;) {
      nchain++;
      /* a constructor's MARKER, `((\_c (d_i f1..fk)) ID)`, is how a value says which constructor it is (the fn
         driver reads it to take data in; printing, to name it): forcing the body would fire it, so it is stepped
         over, to the application inside */
      { Port m = wr(n, (Port){lam, 2});
        if (m.node >= 0 && !n->dead[m.node] && n->tag[m.node] == APP && m.port == 1) {
          Port fl = wr(n, (Port){m.node, 0});
          if (fl.node >= 0 && n->tag[fl.node] == LAM && fl.port == 0) {
            Port bd = wr(n, (Port){fl.node, 1});
            if (bd.node >= 0 && n->tag[bd.node] == ERA) { body = net_force_val(n, wr(n, (Port){fl.node, 2})); df_grow(n); break; }
          }
        }
      }
      body = net_force_val(n, wr(n, (Port){lam, 2}));
      df_grow(n);                                  /* (forcing can grow the net) */
      if (body.node < 0 || body.node >= n->nn || n->dead[body.node] || n->tag[body.node] != LAM || body.port != 0) break;
      lam = body.node;
      if (df_seen[lam] == df_gen) break;
      df_seen[lam] = df_gen;
    }
    /* the body: a spine of applications whose head is one of the chain's variables, or that variable alone */
    Port hd = body; int nargs = 0;
    while (hd.node >= 0 && hd.node < n->nn && !n->dead[hd.node] && n->tag[hd.node] == APP && hd.port == 1) { nargs++; hd = wr(n, (Port){hd.node, 0}); }
    int is_ctor = 0;
    if (hd.node >= 0 && hd.node < n->nn && !n->dead[hd.node] && n->tag[hd.node] == LAM && hd.port == 1) {
      for (int x = chain_top, k = 0; k < nchain; k++) {
        if (x == hd.node) { is_ctor = 1; break; }
        Port b = wr(n, (Port){x, 2});
        if (b.node < 0 || n->tag[b.node] != LAM || b.port != 0) break;
        x = b.node;
      }
    }
    if (top_ctor < 0) top_ctor = is_ctor;
    if (!is_ctor) continue;
    for (Port a = body; nargs-- > 0; a = wr(n, (Port){a.node, 0})) DF_PUSH(((Port){a.node, 2}));   /* (each field) */
  }
#undef DF_PUSH
  return top_ctor == 1;
}


/* A VALUE REBUILT AS DATA OF ITS OWN (the io loop's state, std/drivers/readback.c).  A value computed by sharing
   is reached through fans: its parts sit behind the duplications the computation made, and those duplications also
   hang from whatever else shared the code -- a loop's step, for one, whose next copy then cannot be taken without
   taking the state along (copy_closed).  Once the value is data (net_force_data), it is read through its fans --
   down a fan's copy port to what it shares, and back up a fan's principal by the copy it came down -- and built
   again as plain nodes; the old one is erased.  Only a closed term of abstractions and applications is rebuilt,
   each variable used once; anything else (a free variable, a variable used twice, a fan the walk cannot place, a
   value too large) leaves the value as it is.  1: rebuilt. */
typedef struct { Scope lab; int aux; } RdFan;
typedef struct { int old, neu, used; } RdVar;
static RdFan *rd_fan; static size_t rd_nfan, rd_cfan;
static RdVar *rd_var; static size_t rd_nvar, rd_cvar;
static int64_t rd_count, rd_cap; static int rd_build, rd_depth;
/* IS IT A NUMERAL -- asked of the structure only.  Reading one forces each layer, and forcing a constructor's value
   fires its MARKER (`\d0..((\_c ..) ID)`): the value would no longer say which constructor it is.  So the reader is
   asked only of a value already shaped as a numeral's cell, `\c.\n.((c h) t)` -- never of a bare terminal, which is a
   list's end as much as a zero (rebuilt as the numeral it would be a CELL). */
static int rd_numeral(Net *n, Port q) {
  Port c = net_dhop(n, q);
  if (!live(n, c) || n->tag[c.node] != LAM || c.port != 0) return 0;
  Port nn = net_dhop(n, wr(n, (Port){c.node, 2}));
  if (!live(n, nn) || n->tag[nn.node] != LAM || nn.port != 0) return 0;
  Port b = net_dhop(n, wr(n, (Port){nn.node, 2}));
  if (!live(n, b) || n->tag[b.node] != APP || b.port != 1) return 0;
  Port ia = net_dhop(n, wr(n, (Port){b.node, 0}));
  if (!live(n, ia) || n->tag[ia.node] != APP || ia.port != 1) return 0;
  Port hd = net_dhop(n, wr(n, (Port){ia.node, 0}));
  return hd.node == c.node && hd.port == 1;
}
static Port rd_term(Net *n, Port q) {              /* q: the value's end; builds (rd_build) or counts; {-1}: not data */
  Port bad = {-1, 0};
  if (++rd_depth > 20000 || ++rd_count > rd_cap) { rd_depth--; return bad; }
  size_t fan0 = rd_nfan;
  { int64_t v;                                      /* a numeral: its value, read as every reader reads one (across its fans) */
    Port c = live(n, q) ? wr(n, q) : q;              /* (not in a function's place: reading a redex would fire it) */
    if (live(n, q) && !(live(n, c) && n->tag[c.node] == APP && c.port == 0) &&
        ((n->tag[q.node] == LAM && q.port == 0) || (n->tag[q.node] == DUP && q.port != 0)) && rd_numeral(n, q) && net_read_i64(n, q, &v)) {
      /* (not a bare terminal: that is a list's end as much as a zero, and rebuilt as the numeral it is a CELL --
         walked as it stands, it stays both) */
      rd_count += 2 * LIN_INT_BITS; rd_depth--;
      return rd_build ? net_alloc_scott(n, v) : (Port){0, 0};
    } }
  for (int64_t k = 0; live(n, q) && n->tag[q.node] == DUP; k++) {
    if (k > n->nn) { q = bad; break; }
    if (q.port != 0) {                               /* down a copy: remember which */
      if (rd_nfan == rd_cfan) rd_fan = realloc(rd_fan, sizeof *rd_fan * (rd_cfan = rd_cfan ? rd_cfan * 2 : 64));
      rd_fan[rd_nfan++] = (RdFan){ n->scope[q.node], q.port };
      q = wr(n, (Port){q.node, 0});
    } else {                                         /* up a principal: the copy this path came down */
      int aux = 0;
      for (size_t i = rd_nfan; i-- > 0; ) if (scope_eq(n, rd_fan[i].lab, n->scope[q.node])) { aux = rd_fan[i].aux; break; }
      if (!aux) { q = bad; break; }
      q = wr(n, (Port){q.node, aux});
    }
  }
  Port res = bad;
  if (!live(n, q)) goto out;
  int t = n->tag[q.node];
  if (t == LAM && q.port == 0) {
    Port b = wr(n, (Port){q.node, 1});
    int erased = live(n, b) && n->tag[b.node] == ERA;
    Port L = rd_build ? net_alloc(n, LAM, scope_nil()) : (Port){0, 0};
    if (rd_nvar == rd_cvar) rd_var = realloc(rd_var, sizeof *rd_var * (rd_cvar = rd_cvar ? rd_cvar * 2 : 64));
    size_t vi = rd_nvar++; rd_var[vi] = (RdVar){ q.node, L.node, 0 };
    Port body = rd_term(n, wr(n, (Port){q.node, 2}));
    int used = rd_var[vi].used; rd_nvar = vi;
    if (body.node < 0 || (!used && !erased)) goto out;
    if (rd_build) {
      if (!used) net_link(n, (Port){L.node, 1}, net_alloc(n, ERA, scope_nil()), 1);
      net_link(n, (Port){L.node, 2}, body, 1);
    }
    res = (Port){L.node, 0};
  } else if (t == APP && q.port == 1) {
    Port A = rd_build ? net_alloc(n, APP, scope_nil()) : (Port){0, 0};
    Port f = rd_term(n, wr(n, (Port){q.node, 0}));
    if (f.node < 0) goto out;
    Port a = rd_term(n, wr(n, (Port){q.node, 2}));
    if (a.node < 0) goto out;
    if (rd_build) { net_link(n, (Port){A.node, 0}, f, 1); net_link(n, (Port){A.node, 2}, a, 1); }
    res = (Port){A.node, 1};
  } else if (t == LAM && q.port == 1) {              /* a variable: its binder must be in the term, and used once */
    for (size_t i = rd_nvar; i-- > 0; )
      if (rd_var[i].old == q.node) { if (!rd_var[i].used) { rd_var[i].used = 1; res = (Port){rd_var[i].neu, 1}; } break; }
  }
out:
  rd_nfan = fan0; rd_depth--;
  return res;
}
int net_reify_data(Net *n, Port use) {              /* use: the consumer's end of the value's wire */
  Port q = wr(n, use);
  rd_cap = (int64_t)(n->nn - n->nfree) + 4096;      /* (no larger than the net it came from, give or take) */
  rd_build = 0; rd_count = 0; rd_nfan = rd_nvar = 0; rd_depth = 0;
  if (rd_term(n, q).node < 0) return 0;
  rd_build = 1; rd_count = 0; rd_nfan = rd_nvar = 0; rd_depth = 0;
  Port v = rd_term(n, q);
  if (v.node < 0) return 0;                          /* (cannot happen: the same walk counted it) */
  net_link(n, q, net_alloc(n, ERA, scope_nil()), 1); /* the old value, erased */
  net_link(n, use, v, 1);
  return 1;
}
/* ---------------- the encoding walks ----------------
   Every layer is FORCED before it is read: under needed order a cell can still hold an unreduced
   thunk, and reading it is what demands it (readback is the consumer, so readback forces).  A layer
   that is not the expected encoding's -- or not a normal form yet -- DECLINES; nothing is guessed.
     NUM   `\b0.\b1.b0` ZERO     `\b0.\b1.(b1 tail)` successor    (BOOL: the same two, read as
     CONS  `\c.\n.<value>` NIL   `\h.\t.\c.\n.((c h) t)` cell       TRUE/FALSE; STR: cells with a payload) */
enum { L_TERMINAL, L_INDUCTIVE, L_FALSE };
typedef struct { int layer; Port head, tail; } Layer;

/* `\b0.\b1.b0` (first) / `\b0.\b1.b1` (second): the shape ZERO, TRUE and NIL share with FALSE. */
/* One spine step (the fan walk is explained in cell_layer below): hop the fan, insist the result is a LAM's wire. */
static int hop_lam(Net *n, Port *p, int cross) {
  *p = cross ? dup_hop(n, net_force_val(n, *p)) : skip_dup(n, net_force_val(n, *p)); return live(n, *p) && n->tag[p->node] == LAM;
}
static int sel_layer(Net *n, Port p, int second) {
  if (!hop_lam(n, &p, 1)) return 0;
  Port w = dup_hop(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (w.port != 0 || !live(n, w) || n->tag[w.node] != LAM) return 0;
  Port b = dup_hop(n, net_force_val(n, wr(n, (Port){w.node, 2})));
  if (b.node != (second ? w.node : p.node) || b.port != 1) return 0;
  return 1;
}

/* `\b0.\b1.(b1 tail)`: a successor layer.  The LAYER APPLIES ITS OWN SECOND BINDER, which is what
   makes this shape a numeral and not a cell (a cell applies an inner LAM). */
static int succ_layer(Net *n, Port p, Port *tail) {
  if (!hop_lam(n, &p, 1)) return 0;
  Port w = dup_hop(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (w.port != 0 || !live(n, w) || n->tag[w.node] != LAM) return 0;
  Port body = dup_hop(n, net_force_val(n, wr(n, (Port){w.node, 2})));
  if (!live(n, body) || n->tag[body.node] != APP) return 0;
  Port fn = dup_hop(n, net_force_val(n, wr(n, (Port){body.node, 0})));
  if (fn.node != w.node || fn.port != 1) return 0;
  if (tail) *tail = wr(n, (Port){body.node, 2});
  return 1;
}

/* `\h.\t.\c.\n.((c h) t)`: one cell.  `\c.\n.<value>` / `\b0.\b1.b1`: the terminal (nil), which is
   the same test for num.lin's `_cl_nil` and list.lin's `\c.\n.true` nil. */
static int cell_layer(Net *n, Port p, Port *head, Port *tail) {
  /* THE PLAIN FAN WALK, not the crossing one: a SPINE reached through a fan stands for one value, and
     `dup_hop` (which reads whichever auxiliary the arriving port implies) is for the binder wiring a
     NUMERAL needs.  Measuring the difference: a shared closure `(let ((f (\x (add x 1)))) (add (f 1)
     (f 2)))` folded with the FIRST use's operand twice -- 4 where 5 is right. */
  if (!hop_lam(n, &p, 0)) return 0;
  Port c = skip_dup(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (c.port != 0 || !live(n, c) || n->tag[c.node] != LAM) return 0;
  Port body = skip_dup(n, net_force_val(n, wr(n, (Port){c.node, 2})));
  if (!live(n, body) || n->tag[body.node] != APP) return 0;
  Port ia = skip_dup(n, net_force_val(n, wr(n, (Port){body.node, 0})));
  if (!live(n, ia) || n->tag[ia.node] != APP) return 0;
  /* ...and the cell applies its OWN first binder (or a copy of it): `\l.\n.((n x) y)` or `\l.\n.(((n x) y) z)`
     (a datatype's constructors) have the same spine and are not cells */
  Port hd = skip_dup(n, net_force_val(n, wr(n, (Port){ia.node, 0})));
  if (!live(n, hd) || (n->tag[hd.node] == LAM ? hd.port != 1 || hd.node != p.node : n->tag[hd.node] != DUP)) return 0;
  if (head) *head = wr(n, (Port){ia.node, 2});
  if (tail) *tail = wr(n, (Port){body.node, 2});
  return 1;
}
int net_read_cell(Net *n, Port p, Port *head, Port *tail) { return cell_layer(n, p, head, tail); }
/* A datatype's layer: the m dispatch binders, then the spine (forced as it is walked, so a constructor's own
   marker -- a redex under its binders -- reduces away on the way), whose head is one of those binders.  The
   plain fan walk throughout, as cell_layer: a spine reached through a fan stands for one value. */
int net_read_scott(Net *n, Port p, int m, int *idx, Port *fields, int kmax) {
  if (m <= 0) return -1;
  int *lams = malloc(sizeof *lams * (size_t)m), k = 0, ok = 1;
  for (int j = 0; j < m && ok; j++) {
    if (!hop_lam(n, &p, 0) || p.port != 0) { ok = 0; break; }
    lams[j] = p.node; p = wr(n, (Port){p.node, 2});
  }
  Port x = ok ? skip_dup(n, net_force_val(n, p)) : p;
  while (ok && live(n, x) && n->tag[x.node] == APP && x.port == 1) {
    if (k >= kmax || k > n->nn) { ok = 0; break; }
    fields[k++] = wr(n, (Port){x.node, 2});
    x = skip_dup(n, net_force_val(n, wr(n, (Port){x.node, 0})));
  }
  int i = -1;
  if (ok && live(n, x) && n->tag[x.node] == LAM && x.port == 1) for (int j = 0; j < m; j++) if (lams[j] == x.node) i = j;
  free(lams);
  if (i < 0) return -1;
  for (int a = 0, b = k - 1; a < b; a++, b--) { Port t = fields[a]; fields[a] = fields[b]; fields[b] = t; }   /* (the spine reads them last first) */
  *idx = i; return k;
}
/* The end: the list datatype's `\c.\n.n` (its body the second binder, once its marker has reduced away), or the
   raw terminal `\c.\n.<a value>` the operand lists (num.lin's `_cl_nil`) and the numerals still end in. */
static int nil_layer(Net *n, Port p) {
  if (!hop_lam(n, &p, 0)) return 0;
  Port c = skip_dup(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (c.port != 0 || !live(n, c) || n->tag[c.node] != LAM) return 0;
  Port body = skip_dup(n, net_force_val(n, wr(n, (Port){c.node, 2})));
  return live(n, body) && n->tag[body.node] == LAM;   /* (a binder's wire is a LAM's port too: `n` itself) */
}
static int cons_layer(Net *n, Port p, Layer *out) {
  Port h, t;
  if (cell_layer(n, p, &h, &t)) { out->layer = L_INDUCTIVE; out->head = h; out->tail = t; return 1; }
  if (nil_layer(n, p)) { out->layer = L_TERMINAL; out->head = out->tail = (Port){-1, 0}; return 1; }
  return 0;
}

/* One layer of the expected encoding at `p`.  0 = `p` is not that encoding's layer (or not a
   normal form yet). */
static int enc_layer(Net *n, Port p, int enc, Layer *out) {
  out->head = out->tail = (Port){-1, 0};
  switch (enc) {
  case LIN_ENC_NUM:
    if (sel_layer(n, p, 0)) { out->layer = L_TERMINAL; return 1; }
    if (succ_layer(n, p, &out->tail)) { out->layer = L_INDUCTIVE; return 1; }
    return 0;
  case LIN_ENC_BOOL:
    if (sel_layer(n, p, 0)) { out->layer = L_TERMINAL; return 1; }
    if (sel_layer(n, p, 1)) { out->layer = L_FALSE; return 1; }
    return 0;
  case LIN_ENC_CONS:
  case LIN_ENC_STR:
    return cons_layer(n, p, out);
  default:
    return 0;                       /* OP/FFI/EFF are headers, not layer chains: see below */
  }
}

/* How many INDUCTIVE layers from `p` down to the encoding's terminal: a numeral's value, a list's
   length, and for BOOL 1 (select-first, TRUE) or 0 (select-second).  -1 when `p` is not that encoding. */
/* A numeral is one of two ways, told by structure: a cons spine of raw booleans (a bit-chain, O(log n)) or a lambda tower (the Scott numeral, O(n)). Cells mean bits. */
/* THE 64-BIT INTEGER.  A numeral is a cell chain of bits, least significant first, ended by a terminal that
   carries the SIGN: `\c.\n.true` means every further bit is 0, `\c.\n.false` that every further bit is 1.
   So the chain is a two's complement number, sign-extended to 64 bits; the arithmetic over it (std/num.lin)
   wraps at 64 bits, exactly as int64_t does in the drivers.  Net structure only -- no payload, no node kind. */
static int64_t read_layers(Net *n, Port p, int enc);
static int nil_sign(Net *n, Port p) {               /* 1 non-negative, 0 negative, -1 not a numeral terminal */
  if (!hop_lam(n, &p, 0)) return -1;
  Port c = skip_dup(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (c.port != 0 || !live(n, c) || n->tag[c.node] != LAM) return -1;
  int64_t b = net_read_int(n, wr(n, (Port){c.node, 2}), LIN_ENC_BOOL);
  return b < 0 ? 1 : (int)b;                        /* a terminal with no sign (a plain nil) reads as 0-extended */
}
int net_read_i64(Net *n, Port p, int64_t *out) {
  uint64_t a = 0; int k = 0; Layer L;
  for (;;) {
    if (!cons_layer(n, p, &L)) break;
    if (L.layer == L_TERMINAL) {
      if (k == 0) break;                            /* a bare terminal is a list, not a numeral */
      if (nil_sign(n, p) == 0 && k < LIN_INT_BITS) a |= ~(uint64_t)0 << k;
      *out = (int64_t)a; return 1;
    }
    int64_t b = net_read_int(n, L.head, LIN_ENC_BOOL);
    if (b < 0 || k > n->nn) break;                 /* a chain of distinct cells: the net's size bounds it */
    if (k < LIN_INT_BITS) a |= (uint64_t)(b & 1) << k;
    k++; p = L.tail;
  }
  int64_t v = read_layers(n, p, LIN_ENC_NUM);          /* the other numeral: a Scott successor tower (non-negative) */
  if (k == 0 && v >= 0) { *out = v; return 1; }
  return 0;
}
int64_t net_read_bits(Net *n, Port p) { int64_t v; return net_read_i64(n, p, &v) && v >= 0 ? v : -1; }
int64_t net_read_int(Net *n, Port p, int enc) {
  if (enc == LIN_ENC_NUM) { int64_t b = net_read_bits(n, p); if (b >= 0) return b; }
  return read_layers(n, p, enc);
}
static int64_t read_layers(Net *n, Port p, int enc) {
  int64_t count = 0;
  for (int step = 0; step < n->nn; step++) {
    Layer L;
    if (!enc_layer(n, p, enc, &L)) {
      if (enc == LIN_ENC_NUM && count > 0) { int64_t base = net_read_bits(n, p); if (base >= 0) return count + base; }
      return -1;
    }
    if (enc == LIN_ENC_BOOL) return L.layer == L_TERMINAL;
    if (L.layer != L_INDUCTIVE) return (enc == LIN_ENC_NUM && count == 0) ? -1 : count;
    count++; p = L.tail;
  }
  return -1;
}

/* A cell chain whose PAYLOAD is in `pay_enc` -- a string is this with a numeral (char code) payload.  The
   payload's encoding is an argument for the same reason every other one is: a list of lists is the same cell.
   THE WHOLE STRING, never a prefix: the scratch grows with what it reads and the arena keeps the result. */
int net_read_string_arena(Net *n, Port p, int pay_enc, const char **out) {
  char *buf = NULL; size_t len = 0, cap = 0;
  Port cur = p;
  for (size_t step = 0; step < (size_t)n->nn; step++) {                    /* a chain longer than the net has nodes has REPEATED itself: that is where a string ends, and it is the net's own size, not a length */
    Layer L;
    if (!cons_layer(n, cur, &L)) break;
    if (L.layer != L_INDUCTIVE) { *out = len ? lin_intern(buf, len) : lin_intern("", 0); free(buf); return (int)len; }   /* the nil terminal: an EMPTY string is still a string, and 0 is how a caller tells it from -1 (not a string at all) */
    /* A payload must be a NUMBER the structure determines ON ITS OWN -- one layer or more.  The bare
       terminal (`\b0.\b1.b0`) is also TRUE and nil, so reading it as a character would be a guess; a
       payload that is itself a CELL is a 1-element list whose "cell" is an `_ffi` closure's header (the
       two ARE one net: `\c.\n.((c h) t)` and `\_ffi.\_ret.((_ffi fn) args)`).  Both are skipped. */
    int64_t ch = net_read_int(n, L.head, pay_enc);
    if (ch > 0 && ch < 256) { if (len == cap) buf = realloc(buf, cap = cap ? cap * 2 : 64); buf[len++] = (char)ch; }
    cur = L.tail;
  }
  if (len) { *out = lin_intern(buf, len); free(buf); return (int)len; }
  free(buf); return -1;
}

/* A FLOAT IS A NUMERAL: its 64-bit IEEE-754 pattern, the same net structure as an integer (std/softfloat.lin
   gives the operations their pure meanings).  So decoding one is reading the numeral; what says "float"
   is the TYPE, which the caller knows -- the structure alone never claims a numeral is a float. */
int net_read_float(Net *n, Port p, double *out) {
  int64_t bits;
  if (!net_read_i64(n, p, &bits)) return 0;
  memcpy(out, &bits, 8);
  return 1;
}

/* ---------------- the encodings' builders (net structure, not policy) ---------------- */
static Port alloc_scott(Net *n, int64_t k, Scope lvl) {
  Scope bl = scope_app(n, lvl, 1);
  Port nl = net_alloc(n, LAM, lvl), n2 = net_alloc(n, LAM, bl), cur;
  net_link(n, (Port){nl.node, 2}, (Port){n2.node, 0}, 0); cur = (Port){nl.node, 0};
  /* bits, least significant first, until what remains is all sign: at least one cell, so a numeral is never a
     bare terminal (that is the empty list) */
  int bits[LIN_INT_BITS], w = 0; int64_t r = k;
  do { bits[w++] = (int)(r & 1); r >>= 1; } while (w < LIN_INT_BITS && !(r == 0 || r == -1));
  net_link(n, (Port){n2.node, 2}, net_alloc_bool(n, r == 0), 0);   /* the terminal's SIGN: true = 0-extended */
  net_link(n, (Port){nl.node, 1}, net_alloc(n, ERA, lvl), 0); net_link(n, (Port){n2.node, 1}, net_alloc(n, ERA, lvl), 0);
  for (int b = w - 1; b >= 0; b--) {
    Scope f = scope_app(n, lvl, 1), a = scope_app(n, lvl, 2);
    Port bit = net_alloc_bool(n, bits[b]);
    Port c = net_alloc(n, LAM, f), nn = net_alloc(n, LAM, scope_app(n, f, 1));
    Port in = net_alloc(n, APP, f), ou = net_alloc(n, APP, a);
    net_link(n, (Port){c.node, 2}, (Port){nn.node, 0}, 0);   net_link(n, (Port){nn.node, 2}, (Port){ou.node, 1}, 0);
    net_link(n, (Port){ou.node, 0}, (Port){in.node, 1}, 0);  net_link(n, (Port){ou.node, 2}, cur, 0);
    net_link(n, (Port){in.node, 0}, (Port){c.node, 1}, 0);   net_link(n, (Port){in.node, 2}, bit, 0);
    net_link(n, (Port){nn.node, 1}, net_alloc(n, ERA, lvl), 0);   /* the cell ignores the nil case */
    cur = (Port){c.node, 0};
  }
  return cur;
}
Port net_alloc_scott_at(Net *n, int64_t k, Scope lvl) { return alloc_scott(n, k, lvl); }
Port net_alloc_scott(Net *n, int64_t k) { return alloc_scott(n, k, scope_nil()); }

/* A BOXED INDEX: `\b0.\b1.(b0 (b1 i))` -- deliberately NOT the number encoding, which is what makes a
   box readable with no expectation at all (a numeral applies ONE binder per layer, a box BOTH). */
Port net_box_index(Net *n, int64_t i) {
  Scope sc = scope_nil();
  Port a = net_alloc(n, LAM, sc), b = net_alloc(n, LAM, sc);
  Port ia = net_alloc(n, APP, sc), oa = net_alloc(n, APP, sc);
  Port idx = alloc_scott(n, i, scope_nil());
  net_link(n, (Port){a.node, 2}, (Port){b.node, 0}, 0);      /* a's body IS the second binder */
  net_link(n, (Port){b.node, 2}, (Port){oa.node, 1}, 0);     /* b's body is the outer application */
  net_link(n, (Port){oa.node, 0}, (Port){a.node, 1}, 0);     /* ... whose function is a's binder */
  net_link(n, (Port){oa.node, 2}, (Port){ia.node, 1}, 0);    /* ... applied to the inner one */
  net_link(n, (Port){ia.node, 0}, (Port){b.node, 1}, 0);
  net_link(n, (Port){ia.node, 2}, idx, 0);                   /* ... which is applied to the index */
  return (Port){a.node, 0};
}
static int box_layer(Net *n, Port p, Port *idx) {
  if (!hop_lam(n, &p, 1)) return 0;
  Port b = dup_hop(n, net_force_val(n, wr(n, (Port){p.node, 2})));
  if (b.port != 0 || !live(n, b) || n->tag[b.node] != LAM) return 0;
  Port oa = dup_hop(n, net_force_val(n, wr(n, (Port){b.node, 2})));
  if (oa.port != 1 || !live(n, oa) || n->tag[oa.node] != APP) return 0;
  Port f1 = dup_hop(n, net_force_val(n, wr(n, (Port){oa.node, 0})));
  if (f1.node != p.node || f1.port != 1) return 0;           /* the FIRST binder, applied */
  Port ia = dup_hop(n, net_force_val(n, wr(n, (Port){oa.node, 2})));
  if (ia.port != 1 || !live(n, ia) || n->tag[ia.node] != APP) return 0;
  Port f2 = dup_hop(n, net_force_val(n, wr(n, (Port){ia.node, 0})));
  if (f2.node != b.node || f2.port != 1) return 0;           /* the SECOND binder, applied */
  if (idx) *idx = wr(n, (Port){ia.node, 2});
  return 1;
}
int64_t net_peel_index(Net *n, Port p) {
  Port idx;
  if (!box_layer(n, p, &idx)) return -1;
  return net_read_int(n, idx, LIN_ENC_NUM);
}

Port net_alloc_bool(Net *n, int val) {
  Scope sc = scope_nil(); Port bt = net_alloc(n, LAM, sc), bf = net_alloc(n, LAM, sc);
  net_link(n, (Port){bt.node, 2}, (Port){bf.node, 0}, 0); net_link(n, (Port){bf.node, 2}, (Port){val ? bt.node : bf.node, 1}, 0);
  net_link(n, (Port){val ? bf.node : bt.node, 1}, net_alloc(n, ERA, sc), 0);   /* the branch not taken is erased */
  return (Port){bt.node, 0};
}

/* The end of a list, as the core's list datatype builds it: `\c.\n.((\_c n) NIL)`.  It keeps its constructor
   marker: without it `\c.\n.n` is exactly the boolean false, and a reader could not tell the two apart. */
Port net_alloc_list_nil(Net *n) {
  Scope sc = scope_nil();
  Port c = net_alloc(n, LAM, sc), nn = net_alloc(n, LAM, sc), ma = net_alloc(n, APP, sc), lc = net_alloc(n, LAM, sc);
  net_link(n, (Port){c.node, 2}, (Port){nn.node, 0}, 0);
  net_link(n, (Port){c.node, 1}, net_alloc(n, ERA, sc), 0);
  net_link(n, (Port){nn.node, 2}, (Port){ma.node, 1}, 0);
  net_link(n, (Port){ma.node, 0}, (Port){lc.node, 0}, 1);   /* (the marker is a redex, as a constructor's is: queued) */
  net_link(n, (Port){ma.node, 2}, alloc_scott(n, lin_list_nil_id, sc), 0);
  net_link(n, (Port){lc.node, 1}, net_alloc(n, ERA, sc), 0);
  net_link(n, (Port){lc.node, 2}, (Port){nn.node, 1}, 0);
  return (Port){c.node, 0};
}

/* ...and building one is building the numeral of its bits. */
Port net_alloc_float(Net *n, double d) {
  int64_t bits; memcpy(&bits, &d, 8);
  return net_alloc_scott(n, bits);
}

/* ---------------- the closure headers ----------------
   Neither says its operator: an `_op`'s is the first slot of its operand list (an index into the
   language's vocabulary, std/num.lin) and an `_ffi` closure names its symbol in its argument list.
   See std/num.lin and pattern.h for the shapes a driver tells apart. */

/* dig the `_ffi`-closure header at LAM `lam` (shape \_ffi.\_ret. ((_ffi <fn>) <args>)) into `*a1` (fn
   APP) and `*argp` (arg-spine).  PURE: wires and tags are read and nothing is forced, because forcing
   here would run the reducer from inside a reader -- and the reader is reached FROM the reducer (a
   driver decoding an operand calls this through net_read_value), so the re-entry lands on the same
   closure and repeats for ever.  A caller that needs the body reduced says so itself, where reduction
   is legal (`reduce`, `match`).  Through `dup_hop`: a SHARED closure is reached through a fan, so its
   body wire leads to a DUP auxiliary whose principal is the body. */
int net_ffi_header(Net *n, Port lam, Port *a1, Port *argp) {
  Port r = dup_hop(n, wr(n, (Port){lam.node, 2}));
  if (r.node < 0 || r.port != 0 || n->tag[r.node] != LAM) return 0;
  Port a2 = dup_hop(n, wr(n, (Port){r.node, 2}));
  if (a2.node < 0 || a2.port != 1 || n->tag[a2.node] != APP) return 0;
  Port fn = wr(n, (Port){a2.node, 0});                  /* the `<fn>` application */
  if (fn.port != 1 || n->tag[fn.node] != APP) return 0;
  /* THE WIRING THAT MAKES IT AN `_ffi` CLOSURE: the fn application applies THE CLOSURE'S OWN BINDER.
     Without this test every `\x.\y.((f y) x)`-shaped net -- std/ffi.lin's own `ffi` is one -- walks
     the same three wires and would be dispatched as a closure whose "argument list" is the closure
     itself: measured, an infinite regress (each dispatch re-enters the same node). */
  /* The occurrence must be bound by THIS closure's own binder, and a SHARED closure is reached
     through fans on BOTH sides of that binder: a copy's binder port leads to a fan whose crossing
     walk lands on the ORIGINAL occurrence, while that occurrence still names the original binder.
     So the two sides are compared where they RESOLVE, never by the node they are entered at.  That
     is also what keeps the `\x.\y.((f y) x)` regress out: there the closure's binder is the
     ARGUMENT of the body's application (port 2), not the function the fn application applies. */
  Port a = dup_hop(n, wr(n, (Port){lam.node, 1}));    /* this closure's own binder, fans resolved */
  Port b = dup_hop(n, wr(n, (Port){fn.node, 0}));     /* the binder the fn occurrence applies */
  if (a.node != fn.node || a.port != 0) return 0;
  if (!live(n, b) || b.port != 1 || n->tag[b.node] != LAM) return 0;
  if (a1) *a1 = fn;
  if (argp) *argp = wr(n, (Port){a2.node, 2});
  return 1;
}

/* Read the fn name of the `_ffi` closure rooted at port p (port 0): a string, so the payload of its
   cells is the number encoding (a char code). */
int net_ffi_fn(Net *n, Port p, char *fn, int fnmax) {
  Port a1;
  if (!net_ffi_header(n, p, &a1, 0)) return 0;
  if (a1.node < 0 || a1.port != 1 || n->tag[a1.node] != APP) return 0;
  const char *s;
  if (net_read_string_arena(n, wr(n, (Port){a1.node, 2}), LIN_ENC_NUM, &s) <= 0) return 0;
  snprintf(fn, (size_t)fnmax, "%s", s);
  return 1;
}

/* ---------------- the one arg-spine walk ----------------
   EXPORTED so driver plugins reuse it: the CELL is the language's one cons encoding, and the caller
   states what each slot MEANS (`doms`).  A slot that is not decodable is left undecoded, which is how
   a fold tells "an operand is not concrete YET" from "this is not my redex". */
static int spine_entry(Net *n, Port argp) {
  Layer L;
  return cons_layer(n, argp, &L);
}

/* Operand count of a cell-spine; -1 means it is not one, so only an empty list reads as concrete.
   The ONE authority on whether a spine is fully present: fewer decoded values than slots means an
   operand is not concrete YET, and a fold must be declined rather than guessed. */
/* (see A LIST'S REST, HANDED OVER FLAT in lin.h) the words a driver gave for the tail at a cell slot, until the walk
   that reads the arguments takes them */
Port lin_flat_use = { -1, 0 };
typedef struct { Port use; int64_t *v, n; } FlatRest;
static FlatRest *flats; static int nflats, cflats;
void lin_flat_put(Port use, int64_t *vals, int64_t k) {
  if (nflats == cflats) flats = realloc(flats, sizeof *flats * (size_t)(cflats = cflats ? cflats * 2 : 4));
  flats[nflats++] = (FlatRest){ use, vals, k };
}
static FlatRest *flat_at(Port use) {
  for (int i = nflats - 1; i >= 0; i--) if (flats[i].use.node == use.node && flats[i].use.port == use.port) return &flats[i];
  return NULL;
}
static void flat_drop(FlatRest *f) { free(f->v); *f = flats[--nflats]; }
/* force the tail at value port t, letting a driver hand it over flat when the walk is its only reader */
static Port flat_force(Net *n, Port t, int alone) {
  Port su = lin_flat_use;
  lin_flat_use = alone ? wr(n, t) : (Port){ -1, 0 };
  Port v = net_force_val(n, t);
  lin_flat_use = su;
  return v;
}
int net_spine_slots(Net *n, Port argp) {
  Port c0 = net_force_val(n, argp), cur = skip_dup(n, c0);
  if (!spine_entry(n, cur)) return -1;
  int slots = 0, alone = c0.node == cur.node;            /* (a list reached through a fan has another reader) */
  for (int step = 0; step < n->nn; step++) {
    Layer L;
    if (!cons_layer(n, cur, &L)) break;
    if (L.layer != L_INDUCTIVE) break;
    slots++;
    Port use = wr(n, L.tail);
    cur = flat_force(n, L.tail, alone);
    alone = alone && n->tag[cur.node] != DUP;
    FlatRest *f = flat_at(use);
    if (f) { slots += (int)f->n; break; }
  }
  return slots;
}

/* Decode one slot into a Val.  `dom` is the EXPECTATION the caller states (a symbol's signature, a driver's own
   operand domain), tried first because it is the only thing that can decide a shape TWO domains claim
   (`\b0.\b1.b0` is zero, TRUE and nil at once).  Where it does not hold, the slot's structure may still
   determine the value ON ITS OWN: a box is not a numeral, a numbered chain is not a cell, and a cons chain of
   numbers is not either.  One shape IS excluded outright: the UNSATURATED `_ffi` CLOSURE, whose header IS the
   language's cons cell (`\c.\n.((c h) t)` and `\_ffi.\_ret.((_ffi fn) args)` are one net), so a shape read of
   one is a MISREAD -- measured, `(add (ccall1 "lin_parse_float" (ffi.getenv "N")) 1)` read the closure's
   fn-name CELL where a number belongs and the fold fired on that garbage.  So: dispatch-or-decline. */
static int dec_arg(Net *n, Port p, int dom, Val *v) {
  /* A BUILD MUST NOT FOLD WHAT IT CANNOT VERIFY: leave string operands to the ARTIFACT (measured: interp 7, artifact 1). */
  if (dom == DT_STR && (lin_precompile_depth > 0 || lin_build_depth > 0)) return 0;
  /* A NESTED CLOSURE comes first: what a slot's expectation is about is the VALUE, and a closure's
     value is what dispatching it produces -- `(fadd (float "2.5") (float "3.5"))` has closures where
     floats belong, and `(lin_parse_float (getenv "N"))` has one where a string belongs.  Dispatching
     is the readback provider's, and its own shape test is pure, so a slot that already IS a value
     pays only a walk of two wires. */
  int64_t amb = lin_fan_ambiguous;                      /* the closure test below is a SHAPE probe: its fan choices read no value */
  int und = lin_fan_undecided, crossed = lin_read_crossed;
  lin_fan_undecided = -1; lin_read_crossed = 0;
  if (net_read_value(n, p, DT_FFI, v) && v->kind) {
    /* THE CALL'S OWN OPERANDS ARE READS TOO.  Dispatching reads them, and a read that met a fan whose copies differ
       (or stopped at one) read some copy's operand, not this one's: measured, a recursive fall asking l3.clip of
       its own y sent every level's call the first level's y, and fell through the floor.  So the dispatch's
       answer stands only if its reads were sure; otherwise there is no value, and the fan stays named, so the
       reader splits the redex per copy -- as it does for an operand it reads itself (arith.c, op_eval). */
    if (!lin_read_crossed) { lin_fan_ambiguous = amb; lin_fan_undecided = und; lin_read_crossed = crossed; return 1; }
    int fu = lin_fan_undecided, fc = lin_read_crossed;
    v->kind = 0; lin_fan_undecided = und >= 0 ? und : fu; lin_read_crossed = crossed || fc; return 0;
  }
  {
    char fnb[2];                                     /* a sink: only the name's PRESENCE is tested, and any buffer over one byte reports one */
    Port q = net_dhop(n, p);
    if (q.port == 0 && net_ffi_fn(n, q, fnb, sizeof fnb)) return 0;
  }
  lin_fan_ambiguous = amb; lin_fan_undecided = und; lin_read_crossed = crossed;
  switch (dom) {
  case DT_NUM: {
    int64_t x;
    if (net_read_i64(n, p, &x)) { v->iv = x; v->kind = 1; return 1; }
    break;
  }
  case DT_BOOL: {
    int64_t b = net_read_int(n, p, LIN_ENC_BOOL);
    if (b >= 0) { v->iv = b; v->kind = 3; return 1; }
    break;
  }
  case DT_STR:
    if (net_read_string_arena(n, p, LIN_ENC_NUM, &v->sv) >= 0) { v->kind = 2; return 1; }
    break;
  case DT_FLOAT: {
    double d;
    if (net_read_float(n, p, &d)) { memcpy(&v->iv, &d, 8); v->kind = 4; return 1; }
    break;
  }
  case DT_FFI:
    if (net_read_value(n, p, DT_FFI, v)) return 1;
    break;
  default:
    break;                        /* an OP/EFF closure is not a scalar operand */
  }
  /* what the STRUCTURE determines by itself (see above): a float is a numeral, so only its type says so */
  int64_t x = net_read_int(n, p, LIN_ENC_NUM);
  if (x > 0) { v->iv = x; v->kind = 1; return 1; }
  if (net_read_string_arena(n, p, LIN_ENC_NUM, &v->sv) > 0) { v->kind = 2; return 1; }
  return 0;
}

/* Decode a spine's slots, each under `doms[i]` (the last entry repeats; a caller with a single
   expectation passes one).  Returns the number of slots decoded, which the caller compares against
   net_spine_slots: fewer means a PRESENT slot is not (yet) decodable -- a nested closure that has
   not folded, an operand that is still a thunk -- so the caller defers instead of folding garbage.
   A single non-spine argument is decoded too: an `_ffi` arg list of one element is sometimes passed
   unwrapped. */
int net_spine_args(Net *n, Port argp, const int *doms, int ndoms, Val *vals, int max) {
  int argc = 0;
  Port cur = skip_dup(n, net_force_val(n, argp));
  if (ndoms <= 0) return 0;
  if (!spine_entry(n, cur)) return dec_arg(n, argp, doms[0], &vals[0]) ? 1 : 0;
  for (int step = 0; step < n->nn && argc < max; step++) {
    Layer L;
    if (step) {                                       /* (a rest handed over flat: its words are the slots) */
      FlatRest *f = flat_at(wr(n, cur));
      if (f) {
        int dom = doms[step < ndoms ? step : ndoms - 1];
        for (int64_t i = 0; i < f->n && argc < max; i++) { vals[argc].iv = f->v[i]; vals[argc].kind = dom == DT_FLOAT ? 4 : 1; argc++; }
        flat_drop(f); break;
      }
    }
    if (!cons_layer(n, cur, &L)) break;
    if (L.layer != L_INDUCTIVE) break;
    int dom = doms[step < ndoms ? step : ndoms - 1];
    int fmark = lin_fan_follow_mark();
    if (dec_arg(n, L.head, dom, &vals[argc])) argc++;
    lin_fan_follow_cut(fmark);
    /* THE TAIL IS RE-READ FROM THE LIVE CELL: decoding a slot FORCES it, and a force can rebuild the
       very cell the walk is standing on (the list of a compiled closure is a chain of applications
       until something walks it).  Carrying the tail across the decode hands the next slot a port
       into structure that no longer exists -- measured: an `add` folded with its OPERATOR INDEX as
       an operand.  The core's own walker re-read it for the same reason. */
    Port h2, t2;
    if (!cell_layer(n, cur, &h2, &t2)) break;
    cur = t2;
  }
  return argc;
}

/* walk the arg list of the `_ffi` closure rooted at `lam` (same shape as net_ffi_fn) */
int net_ffi_args(Net *n, Port lam, const int *doms, int ndoms, Val *vals, int max) {
  Port argp;
  if (!net_ffi_header(n, lam, 0, &argp)) return 0;
  return net_spine_args(n, argp, doms, ndoms, vals, max);
}

/* One value observed at `p`, of the DOMAIN the caller states, by the READBACK provider: the ONE place
   the core's own decoders ask for an observation they cannot make themselves (the spine walk meets an
   `_ffi` closure as an operand).  The core keeps no FFI dispatch and no policy about what a value is. */
int net_read_value(Net *n, Port p, int domain, Val *v) {
  LinDriver *d = lin_driver_wanting(LIN_WANT_READBACK);
  return d ? d->read_value(n, lin_driver_state(n, d), p, domain, v) : 0;
}

/* dlopen a driver plugin by name (idempotent): how a self-describing artifact reaches whoever wrote
   it.  `<name>_driver` is the symbol every plugin exports, which makes a NAME-only section enough. */
#ifdef LIN_STATIC
const LinStaticPlugin *lin_static_plugin(const char *name) {
  static unsigned char *started; static int nplug = -1;
  if (nplug < 0) { for (nplug = 0; lin_static_plugins[nplug].name; nplug++) {} started = calloc((size_t)nplug + 1, 1); }
  for (int i = 0; i < nplug; i++)
    if (!strcmp(lin_static_plugins[i].name, name)) {
      if (!started[i]) { started[i] = 1; if (lin_static_plugins[i].init) lin_static_plugins[i].init(); }
      return &lin_static_plugins[i];
    }
  return NULL;
}
#endif
int lin_driver_load(const char *name) {
  if (!name || !name[0]) return 0;
#ifdef LIN_STATIC
  if (lin_static_plugin(name)) return 1;
  static const char *said_s; const char *nm_s = lin_intern(name, strlen(name));
  if (said_s != nm_s) { said_s = nm_s; fprintf(stderr, "warning: driver plugin '%s' is not in this build\n", name); }
  return 0;
#else
  const char *sym = lin_internf("lin_%s_driver", name);
  if (dlsym(RTLD_DEFAULT, sym)) return 1;               /* already loaded */
  const char *dir = getenv("LIN_STD_DIR");
  const char *path = lin_internf("%s/drivers/%s.so", dir ? dir : "std", name);
  if (dlopen(path, RTLD_NOW | RTLD_GLOBAL) && dlsym(RTLD_DEFAULT, sym)) return 1;
  /* An absent driver must SAY so -- a program asked for an accelerator and ran on the base engine in silence
     -- and only once per NAME, because a reader asks again at every observation it makes. */
  static const char *said; const char *nm = lin_intern(name, strlen(name));
  if (said != nm) { said = nm; fprintf(stderr, "warning: driver plugin '%s' not available (looked for '%s')\n", name, path); }
  return 0;
#endif
}

/* The native scalar table is a REGISTRY the plugins write into (arith.so registers lin_arith_scalar at
   construction), so it is the core's however the dispatch is packaged.  Dispatch is *open*: the first
   provider that owns `fn` supplies it.  outkind 1=int, 2=string (a C string the provider keeps), 3=bool, 4=float-bits.  A provider DECLARES its own
   purity where it registers (lin.h), because only it can; the core classifies a call by that declaration,
   never by the symbol's name, and while a build marker is up a provider that declared nothing is not
   consulted at all -- so a call nobody vouched for cannot happen. */
typedef struct { ScalarOpFn f; int pure; } ScalarProvider;
static ScalarProvider *scalar_ops; static int n_scalar_ops = 0, scalar_ops_cap = 0;
void lin_scalar_ops_add(ScalarOpFn f, int pure) {
  if (n_scalar_ops == scalar_ops_cap) scalar_ops = realloc(scalar_ops, (size_t)(scalar_ops_cap = scalar_ops_cap ? scalar_ops_cap * 2 : 8) * sizeof *scalar_ops);
  scalar_ops[n_scalar_ops++] = (ScalarProvider){f, pure};
}

/* !=0 once a build-time reduction reached an observation it may not make, and how many it was asked
   for: the gate reports the FIRST one, naming it (see lin_build_gate). */
int lin_build_observed = 0;

/* THE ONE GATE (lin.h): every dispatch path asks it before PERFORMING a call, and it answers by
   CAPABILITY -- the caller's own declaration, or a declared-pure provider's, because one call can be
   reached two ways (a driver's own row, or the registry's ownership query). */
int lin_build_gate(const char *fn, int pure) {
  int64_t out; int okind = 0;
  if (!lin_build_depth && !lin_precompile_depth) return 1;      /* run time: every call is performed */
  if (pure || lin_scalar_ops_run(fn, -1, NULL, &out, &okind)) return 1;
  if (!lin_build_observed++)                                     /* the first one is the one reported */
    fprintf(stderr, "lin: build stopped at `%s`: no provider DECLARED it a function of its operands, so "
                    "the artifact makes that call at run time, from its own environment\n", fn);
  return 0;
}

/* dlopen a std/drivers plugin by its `<sym>_driver` symbol (idempotent); its constructor registers providers. */
void lin_scalar_ops_load(const char *sym) {
  if (!sym || !sym[0]) return;
#ifdef LIN_STATIC
  if (!lin_static_plugin(sym)) fprintf(stderr, "warning: driver plugin '%s' is not in this build\n", sym);
#else
  const char *dir = getenv("LIN_STD_DIR"); if (!dir) dir = "std";
  size_t n = strlen(dir) + strlen(sym) + 16;   /* sized from the PARTS, not a constant: a longer path would be silently truncated, and a truncated path names a different file -- or none */
  char sfx[n], path[n];
  snprintf(sfx, n, "%s_driver", sym);
  if (dlsym(RTLD_DEFAULT, sfx)) return;                 /* already loaded */
  snprintf(path, n, "%s/drivers/%s.so", dir, sym);
  if (dlopen(path, RTLD_NOW | RTLD_GLOBAL)) return;
  fprintf(stderr, "warning: driver plugin '%s' not found (looked for '%s')\n", sym, path);
#endif
}

/* The native scalar ops the std's float and ffi modules reach for come from std/drivers/arith.so.  The
   core loads NO driver by default, so the first program that asks for one pulls the plugin in here.
   `argc < 0` is the OWNERSHIP QUERY (lin.h): answered without operands and without computing, because
   the caller has read none yet and must not read any to find out -- a def being precompiled has FREE
   VARIABLES for operands, and forcing one walks a knot that never becomes a value (measured: a fold that
   decoded every closure's spine to classify it took test/sat_verify.lin from 295 ms to 82 s).  Only a
   provider that DECLARED purity is ever asked, and one that cannot answer is not pre-approved either --
   the sound direction, since the artifact makes such calls at run time; a plain query never loads one. */
int lin_scalar_ops_run(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind) {
  if (n_scalar_ops == 0 && argc >= 0) lin_scalar_ops_load("arith");
  int build = argc < 0 || lin_build_depth > 0 || lin_precompile_depth > 0;
  for (int s = 0; s < n_scalar_ops; s++) {
    if (build && !scalar_ops[s].pure) continue;   /* a build performs only DECLARED-pure calls */
    if (scalar_ops[s].f(fn, argc, args, out, outkind)) return 1;
  }
  return 0;
}

int lin_scalar_ops_query(const char *fn, int *outkind) {
  for (int s = 0; s < n_scalar_ops; s++) {
    int64_t out = 0; int k = 0;
    if (scalar_ops[s].f(fn, LIN_OPS_QUERY, NULL, &out, &k) && (k == 1 || k == 3 || k == 4)) { *outkind = k; return 1; }
  }
  return 0;
}
int64_t lin_fn_ask(const char *fn, int argc, const int64_t *args, int *aborted) {
  int64_t out = 0; int k = 0;
  if (lin_build_depth > 0 || lin_precompile_depth > 0 || !lin_scalar_ops_run(fn, argc, args, &out, &k)) { *aborted = 1; return 0; }
  return out;
}

/* ---------------- readback dispatch ----------------
   Printing, running effects and dispatching FFI OBSERVE a net rather than reduce it, so they live in a
   driver and the core keeps only these dispatchers (found by CAPABILITY: whoever declares
   LIN_WANT_READBACK supplies the hooks).  What the core DOES decide, because the type checker is here,
   is the DOMAIN of the observed result: `net_print` is handed the meaning the compiler computed. */
/* WHICH readback provider is a DEFAULT, not something the core knows: `LIN_READBACK` names it, so an
   embedder supplies its own, and a container names its own explicitly through its section (and wins,
   because a section carries the name the artifact was built with).  The core decides nothing about
   how a value is written; it only knows that SOME driver declares the capability. */
static const char *readback_name(void) {
  const char *n = getenv("LIN_READBACK");
  return (n && n[0]) ? n : "readback";
}

static LinDriver *readback_driver(void) {
  static LinDriver *found;
  if (found) return found;
  found = lin_driver_wanting(LIN_WANT_READBACK);
  if (found) return found;
  /* Bootstrap, exactly as the scalar table does (`lin_scalar_ops_load`): a `.line` artifact runs with
     NO prelude, so no `(set_driver ...)` form is ever evaluated, and its zero-length named section is
     what names the driver to load (net.c lin_driver_carry_read).  Without that, and without this, an
     artifact would reduce correctly and print nothing. */
  const char *want = readback_name();
  lin_driver_load(want);
  found = lin_driver_wanting(LIN_WANT_READBACK);
  if (!found) {
    static int warned;
    if (!warned++)
      fprintf(stderr, "lin: no readback driver: cannot print or run effects -- load "
                      "std/drivers/%s.lin (`(set_driver \"%s\")`), or point LIN_READBACK at "
                      "another provider\n", want, want);
  }
  return found;
}

int lin_readback_depth;
int net_print(Net *n, int domain) {
  LinDriver *d = readback_driver();
  if (!d) return 0;
  lin_readback_depth++;
  int rc = d->print(n, lin_driver_state(n, d), domain);
  lin_readback_depth--;
  return rc;
}

int lin_io_yield;
int lin_io_looping;
int64_t net_run_io(Net *n, int64_t limit) {
  LinDriver *d = readback_driver();
  return d ? d->run_io(n, lin_driver_state(n, d), limit) : 0;
}
