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
   Anything else -- an open value, a fan inside it, a redex inside it, or one past the walk bound below -- goes to
   the core's own rule, as if no driver were loaded.  So nothing changes but how many steps it takes: what is
   copied is a normal form, which holds no work for sharing to save.

   FINISHED, precisely: walking from the lambda's own ports, every node is a LAM, an APP or an ERA; every wire
   leads to another node of the value, except the lambda's principal, which is the fan's; and no two of them meet
   principal to principal.  No DUP: a fan inside the value has a label of its own, and what it does when the copy
   passes it depends on that label, so the core decides it. */
#include "../../src/lin.h"
#include <stdlib.h>
#include <string.h>

/* THE WALK'S BOUND: how much a DECLINED copy may cost.  A value the driver turns down goes to the core's rule,
   whose fans reach the value's parts one at a time and offer each to the driver again -- so a large open
   structure would be walked once per node it has.  Past this many nodes the value is copied the old way, at the
   old cost, and the walk wasted is at most this much each time.  A 64-bit number is under 400 nodes; this takes
   strings and small data whole. */
#define COPY_WALK_MAX 4096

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

/* The value headed by `lam` (whose principal is the fan `dup`'s), into `nodes`; its size, or 0 when it is not a
   finished value or is larger than the bound. */
static int value_nodes(Net *n, int lam, int dup) {
  grow(n->nn);
  if (++stamp == 0) { memset(seen, 0, (size_t)seen_cap * sizeof *seen); stamp = 1; }
  int cnt = 0;
  if (ncap < COPY_WALK_MAX) { ncap = COPY_WALK_MAX; nodes = realloc(nodes, (size_t)ncap * sizeof *nodes); }
  nodes[cnt++] = lam; seen[lam] = (int)stamp;
  for (int i = 0; i < cnt; i++) {
    int v = nodes[i], t = n->tag[v];
    for (int p = 0; p < nports(t); p++) {
      if (v == lam && p == 0) continue;                       /* the fan's side */
      Port w = n->wire[v * 3 + p];
      if (w.node <= 0 || w.node >= n->nn || n->dead[w.node]) return 0;
      if (w.node == dup) return 0;                            /* the fan's own copies wired back into the value */
      if (p == 0 && w.port == 0) return 0;                    /* a redex: not finished */
      int wt = n->tag[w.node];
      if (wt != LAM && wt != APP && wt != ERA) return 0;      /* a fan inside, or the root */
      if (wt == ERA && w.port != 0) return 0;
      if (seen[w.node] == (int)stamp) continue;
      if (cnt >= COPY_WALK_MAX) return 0;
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
    for (int g = 1; g <= 2; g++) {
      for (int k = 0; k < cnt; k++) cp[k] = net_alloc(n, n->tag[vs[k]], s[g]).node;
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
