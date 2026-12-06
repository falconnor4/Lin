/* std/drivers/copy.c: a value copied in one step.

   A fan meeting a lambda copies it one node at a time: the rule makes two copies of the node and two fans on its
   other ports, and those fans go on through the rest.  For a value that is FINISHED -- closed, with nothing left
   to reduce inside -- that walk can only end one way: two copies of the value, each fan made on the way meeting
   its partner and vanishing.  A number is such a value (a chain of bit cells, `\c.\n.((c h) t)` down to its end),
   and so are a boolean, a string and any data built of them, and copying them is most of what the net does with
   numbers.  Measured before this driver, on `(c (sub n 1))` counting down: 363 interactions a call with an 8-bit
   counter, 786 with 20 bits, 1426 with 40 -- about 32 a bit -- and 4 of the 347 core interactions a call were
   beta; the rest were copies.

   This driver claims the pair a fan makes with a lambda.  When the lambda heads a finished value, it builds the
   rule's result at once: two new copies, each under the level the rule gives it (net_commute_scope), one on
   each of the fan's other ports, and the fan and the value retired.
   Anything else -- an open value, a redex inside it, or one past the walk bound below -- goes to the core's own
   rule, as if no driver were loaded.  What is copied is a normal form, which holds no work for sharing to save.

   FINISHED, precisely: walking from the lambda's own ports, every node is a LAM, an APP, an ERA or a DUP; every
   wire leads to another node of the value, except the lambda's principal, which is the fan's; and no two of them
   meet principal to principal.

   A FAN INSIDE THE VALUE (a variable the value uses twice: `\h (h (h false))`) is copied too, and each copy's fans
   get labels of their OWN -- one fresh label per label of the value, per copy.  The core's rule keeps a fan's label
   on both copies, and that is where it goes wrong: the two copies are two different duplications that now share a
   label, and when one copy later meets the other (one applied to the other, `(w (w f))`) their fans annihilate as
   if partners.  Measured: `(let ((w (\g (\x ((if x (\h true) (\h (h (h false)))) g))))) ((w (w (\y false))) false))`
   printed a broken term where the answer is `false` (test/net_copy_labels.sh).
   ONLY A LABEL THE VALUE HOLDS WHOLE is renamed: every live fan of that label in the net (n->lv_ndup) is one of the
   value's.  Being closed is not enough.  A fan of the value can have its partner OUTSIDE, reached later through
   what the value is applied to -- a fan the same duplication left on the other side when it crossed a lambda --
   and renaming one side then parts two fans that had to annihilate.  Measured: renaming every label printed `_`
   for test/tseitin.lin's second formula, where the answer is `false`.  A label the value does not hold whole keeps
   its name on both copies, as the core's rule would.
   Not a fan with a FRESH label (net_fresh_label): that label is one duplication the core retires as a whole, its
   fans are tracked across the net, and a value holding one is left to the rule (measured wrong otherwise:
   test/fuzz_net.py seed 7, a recursion's own fan inside a copied value).
   Not a fan with THE COPIER'S OWN LABEL: the rule's copies of the fan, moving through the value, meet it and
   ANNIHILATE (net_interact: two fans of one label are partners), where a copy would pass through it as if it
   were another duplication's.  Measured: test/fuzz_net.py seed 6 program 113, a `let`-shared number erased on
   one side of an `if` that chose between lambdas, printed `_` where the answer is 0 (test/net_copy_labels.sh). */
#include "../../src/lin.h"
#include <stdlib.h>
#include <string.h>

/* WHAT A DECLINED WALK MAY COST.  A value the driver turns down goes to the core's rule, whose fans reach the value's
   parts one at a time and offer each to the driver again -- so a large open structure would be walked once per
   node it has, quadratic in its size.  So the walks that end in a decline are paid from a CREDIT: what the net has
   done (its interactions) and holds (its nodes) -- which any value it offers was built from -- less what declined
   walks have already spent.  A walk that would overspend stops and declines; the value goes to the rule, as any
   declined one does.  All the wasted walking together then stays within the net's own work: linear, whatever the
   values' sizes, with no size past which a value is refused.  A walk that copies costs what the copy costs.
   WHAT THE NET HAS DONE COUNTS THE COPIES' NODES.  A whole copy is one interaction however large the value, so a
   net whose work is mostly copying numbers did far more than its interactions say -- and the credit, counted in
   interactions alone, ran dry: each walk then spent what was left and declined, every number went to the rule a
   node at a time, and the walks those nodes were offered spent the credit again.  Measured, a loop that forces its
   accumulator each call: 667 interactions a call with the credit empty for good, 102 counting the nodes the copies
   build (which is also what the walks wasted come to, 140 nodes a call -- the credit's own bound, met). */
static int64_t walk_spent;   /* nodes walked by walks that declined */
static int64_t copy_built;   /* nodes the copies built: the work a whole copy does in one interaction */

static int *seen, *copy_of, seen_cap;   /* node -> stamp of the walk that reached it; node -> its copy */
static unsigned stamp;
static int *nodes, ncap;

static void grow(int nn) {
  if (nn <= seen_cap) return;
  int c = nn * 2 + 1024;
  seen = realloc(seen, (size_t)c * sizeof *seen); copy_of = realloc(copy_of, (size_t)c * sizeof *copy_of);
  memset(seen + seen_cap, 0, (size_t)(c - seen_cap) * sizeof *seen);
  seen_cap = c;
}

static inline int nports(int tag) { return tag == ERA ? 1 : 3; }

/* a label of the value -> its label in the copy being made: one fresh label each, the same for every fan of that
   label in this copy (stamped per copy, so nothing is cleared) */
static Scope *lab_new; static unsigned *lab_at; static int lab_cap; static unsigned lab_stamp;
/* a label of the value -> how many of the value's fans carry it (stamped per copied value) */
static int *own_n; static unsigned *own_at; static unsigned own_stamp;
static void lab_grow(int l) {
  if (l < lab_cap) return;
  int c = l * 2 + 256;
  lab_new = realloc(lab_new, (size_t)c * sizeof *lab_new); lab_at = realloc(lab_at, (size_t)c * sizeof *lab_at);
  own_n = realloc(own_n, (size_t)c * sizeof *own_n); own_at = realloc(own_at, (size_t)c * sizeof *own_at);
  memset(lab_at + lab_cap, 0, (size_t)(c - lab_cap) * sizeof *lab_at);
  memset(own_at + lab_cap, 0, (size_t)(c - lab_cap) * sizeof *own_at);
  lab_cap = c;
}
static Scope relabel(Net *n, Scope l) {
  lab_grow((int)l);
  if (own_at[l] != own_stamp || !n->lv_ndup || (int)l >= n->lvcap || own_n[l] != n->lv_ndup[l]) return l;   /* not held whole */
  if (lab_at[l] != lab_stamp) { lab_at[l] = lab_stamp; lab_new[l] = net_fresh_label(n); }
  return lab_new[l];
}

/* The value headed by `lam` (whose principal is the fan `dup`'s), into `nodes`; its size, or 0 when it is not a
   finished value or is larger than the bound. */
static int value_nodes(Net *n, int lam, int dup) {
  grow(n->nn);
  if (++stamp == 0) { memset(seen, 0, (size_t)seen_cap * sizeof *seen); stamp = 1; }
  int cnt = 0;
  int64_t credit = n->steps + n->nn + copy_built - walk_spent;
  if (!ncap) { ncap = 1; nodes = malloc(sizeof *nodes); }
  nodes[cnt++] = lam; seen[lam] = (int)stamp;
  for (int i = 0; i < cnt; i++) {
    int v = nodes[i], t = n->tag[v];
    for (int p = 0; p < nports(t); p++) {
      if (v == lam && p == 0) continue;                       /* the fan's side */
      Port w = n->wire[v * 3 + p];
      if (w.node <= 0 || w.node >= n->nn || n->dead[w.node]) { walk_spent += cnt; return 0; }
      if (w.node == dup) { walk_spent += cnt; return 0; }                            /* the fan's own copies wired back into the value */
      if (p == 0 && w.port == 0) { walk_spent += cnt; return 0; }                    /* a redex: not finished */
      int wt = n->tag[w.node];
      if (wt != LAM && wt != APP && wt != ERA && wt != DUP) { walk_spent += cnt; return 0; }   /* the root */
      if (wt == DUP && !n->lv_parent[n->scope[w.node]] && n->lv_bit[n->scope[w.node]] >= 3) { walk_spent += cnt; return 0; }   /* (fresh: see above) */
      if (wt == DUP && scope_eq(n, n->scope[w.node], n->scope[dup])) { walk_spent += cnt; return 0; }   /* (the copier's own label: see above) */
      if (wt == ERA && w.port != 0) { walk_spent += cnt; return 0; }
      if (seen[w.node] == (int)stamp) continue;
      if (cnt >= credit) { walk_spent += cnt; return 0; }
      if (cnt == ncap) { ncap *= 2; nodes = realloc(nodes, (size_t)ncap * sizeof *nodes); }
      seen[w.node] = (int)stamp; nodes[cnt++] = w.node;
    }
  }
  return cnt;
}

static int copy_claim(const Net *n, Port p1, Port p2) {
  if (p1.port || p2.port) return 0;
  if (p1.node <= 0 || p2.node <= 0 || p1.node >= n->nn || p2.node >= n->nn) return 0;
  if (n->dead[p1.node] || n->dead[p2.node]) return 0;
  int t1 = n->tag[p1.node], t2 = n->tag[p2.node];
  return (t1 == LAM && t2 == DUP) || (t1 == DUP && t2 == LAM);
}

static int64_t copied, declined;   /* LIN_COPY_STATS */
static int stats = -1;
static void report(void) { fprintf(stderr, "copy: %lld values copied whole, %lld left to the rule\n", (long long)copied, (long long)declined); }

static int copy_reduce(Net *n, Port *rx, int nred, int64_t limit, int *changed) {
  if (stats < 0) { stats = getenv("LIN_COPY_STATS") != NULL; if (stats) atexit(report); }
  int done = 0;
  for (int i = 0; i < nred; i++) {
    if (limit > 0 && n->steps >= limit) break;
    Port p1 = rx[2 * i], p2 = rx[2 * i + 1];
    if (n->dead[p1.node] || n->dead[p2.node]) continue;
    int lam = n->tag[p1.node] == LAM ? p1.node : p2.node, dup = lam == p1.node ? p2.node : p1.node;
    Port w0 = n->wire[lam * 3], t1 = n->wire[dup * 3 + 1], t2 = n->wire[dup * 3 + 2];
    int cnt = (w0.node == dup && w0.port == 0 && t1.node != dup && t2.node != dup && t1.node != lam && t2.node != lam)
              ? value_nodes(n, lam, dup) : 0;
    if (!cnt) {                                               /* the core's rule, one node */
      declined++;
      if (net_interact(n, p1, p2)) { (*changed)++; n->steps++; }
      continue;
    }
    Scope sd = n->scope[dup], s[3] = {0, net_commute_scope(n, 1, sd), net_commute_scope(n, 2, sd)};
    /* nodes[] and copy_of[] are this driver's statics: net_alloc may recycle, never re-enter it.  Both copies are
       new nodes and every original is retired, as the core's fans leave it: a demand root on an original (one
       on the pair itself, say) then goes with it, where a reused node would carry it onto copy 1. */
    int *vs = malloc((size_t)cnt * 2 * sizeof *vs), *cp = vs + cnt;
    memcpy(vs, nodes, (size_t)cnt * sizeof *vs);
    if (!++own_stamp) { own_stamp = 1; if (own_at) memset(own_at, 0, (size_t)lab_cap * sizeof *own_at); }
    for (int k = 0; k < cnt; k++)                             /* the value's fans, by label, before any copy adds to the count */
      if (n->tag[vs[k]] == DUP) {
        Scope l = n->scope[vs[k]]; lab_grow((int)l);
        if (own_at[l] != own_stamp) { own_at[l] = own_stamp; own_n[l] = 0; }
        own_n[l]++;
      }
    for (int g = 1; g <= 2; g++) {
      if (!++lab_stamp) { lab_stamp = 1; if (lab_at) memset(lab_at, 0, (size_t)lab_cap * sizeof *lab_at); }
      for (int k = 0; k < cnt; k++) {
        int t = n->tag[vs[k]];
        cp[k] = net_alloc(n, t, t == DUP ? relabel(n, n->scope[vs[k]]) : s[g]).node;
      }
      grow(n->nn);
      for (int k = 0; k < cnt; k++) copy_of[vs[k]] = cp[k];
      for (int k = 0; k < cnt; k++) {                         /* the same wiring among the copies */
        int v = vs[k];
        for (int p = 0; p < nports(n->tag[v]); p++) {
          if (v == lam && p == 0) continue;
          Port w = n->wire[v * 3 + p];
          if (w.node < v || (w.node == v && w.port < p)) continue;   /* each wire once */
          net_link(n, (Port){copy_of[v], p}, (Port){copy_of[w.node], w.port}, 0);
        }
      }
      net_link(n, (Port){copy_of[lam], 0}, g == 1 ? t1 : t2, 1);
    }
    net_retire_pair(n, lam, dup);
    for (int k = 1; k < cnt; k++) net_retire_pair(n, vs[k], vs[k]);   /* (vs[0] is the lambda) */
    free(vs);
    copy_built += 2 * (int64_t)cnt;
    copied++; done++; (*changed)++; n->steps++;
  }
  return done;
}

LinDriver lin_copy_driver;
LIN_PLUGIN_INIT(copy) {
  static int registered = 0;
  if (registered) return;
  registered = 1;
  lin_driver_add(&lin_copy_driver);
}

LinDriver lin_copy_driver = {
  .magic = LIN_DRIVER_MAGIC, .abi = LIN_DRIVER_ABI, .net_size = (uint32_t)sizeof(Net),
  .size = (uint32_t)sizeof(LinDriver),
  .name = "copy", .description = "a finished value copied by a fan in one step",
  .caps = LIN_CAP_COMMUTE | LIN_CAP_PREEMPT, .priority = 4,
  .claim = copy_claim, .reduce = copy_reduce,
};
