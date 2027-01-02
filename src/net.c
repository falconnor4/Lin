#include "lin.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _OPENMP
#include <omp.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include <sched.h>

#define WIRE(n, p) ((n)->wire[(p).node * 3 + (p).port])
#define NONE ((Port){-1, 0})
#define NAT_IN(n, i) ((i) >= 0 && (i) < (n)->nn)

Scope scope_nil(void) { return 0; }
static int in_parallel;   /* a wave is running threaded: no interning there (see below) */
static void fx_note(Net *n, int fan);        /* fresh labels: below, beside the erasure rules */
static void fx_free(Net *n);
static void fx_alloc_note(Net *n, int id);
static void fx_rebuild(Net *n);
static int net_derive_step(Net *n, int at, int bit);
static void fx_dirty_fan(Net *n, int fan);
static inline int lv_is_fresh(const Net *n, Scope s);
static inline int fx_tracked(const Net *n, Scope s);
static void fx_call_done(Net *n, Scope call);
static Scope call_new_level(Net *n, int call);
static int inst_name_call(Net *n, int cur, int c);
static int reduce_depth;  /* how deep the reducer is; only the outermost may publish or reclaim */
int lin_reduce_nested(void) { return reduce_depth > 1; }   /* (inside a force made from within a reduction: someone above holds ports of this net) */
static int nested_reduce; /* a driver's reducer ran inside the wave being dispatched (see net_flush_free) */

/* The driver table, here because net_alloc/net_free consult it: as long as it has drivers, priority-ordered, lower pre-empts. */
static LinDriver **drv; static int ndrv, drvcap;
static uint32_t (*pair_fold_shape)(const Net *, Port, Port);
void lin_pair_fold_register(uint32_t (*f)(const Net *, Port, Port)) { pair_fold_shape = f; }
#define DN(d) ((d)->name ? (d)->name : "?")   /* every rejection prints the name the plugin registered under */
/* Slot ownership is permanent: a cleared driver keeps its slot, so nets holding its state can
   still release it. */
static LinDriver *dslot[N_OF(((Net *)0)->drv)];   /* as many slots as a net can hold driver states -- derived from the net, not chosen */
static int any_recycle;    /* some driver wants node_recycled: keep the hot path free of the loop */
static int any_state;      /* some driver keeps per-net state (so net_free/net_copy must sweep) */

/* Read only fields that fit inside `size`: this is what makes appending a hook not a break. */
#define DRV_HAS(d, field) ((d)->size >= (uint32_t)(offsetof(LinDriver, field) + sizeof((d)->field)))

/* ---------------- the level trie ----------------
   A level is a position in the term: the branches taken from the root.  Interning that sequence
   makes equality an int compare, the meet the lowest common ancestor, nesting a walk up, and
   extension an intern -- and representation free: one int per node, one edge per distinct path. */
static void lv_ensure(Net *n, int need) {
  if (need <= n->lvcap) return;
  int nc = n->lvcap ? n->lvcap * 2 : 256;
  while (nc < need) nc *= 2;
  n->lv_parent = realloc(n->lv_parent, (size_t)nc * sizeof(int));
  n->lv_depth = realloc(n->lv_depth, (size_t)nc * sizeof(int));
  n->lv_jump = realloc(n->lv_jump, (size_t)nc * sizeof(int));
  n->lv_bit = realloc(n->lv_bit, (size_t)nc);
  n->lv_ndup = realloc(n->lv_ndup, (size_t)nc * sizeof(int));
  memset(n->lv_ndup + n->lvcap, 0, (size_t)(nc - n->lvcap) * sizeof(int));
  n->lvcap = nc;
}
/* the table must stay at most half full, or the probe below never finds an empty slot */
static int lv_hcap_for(int entries) {
  int cap = 1024;
  while (cap < (entries + 1) * 2) { if (cap > (1 << 30)) break; cap *= 2; }
  return cap;
}
static void lv_rehash(Net *n, int cap) {
  n->lv_hcap = cap;
  n->lv_hash = realloc(n->lv_hash, (size_t)cap * sizeof(int));
  memset(n->lv_hash, 0, (size_t)cap * sizeof(int));
  /* ids are 1..nlv: `l < nlv` left the LAST live level out of the table, so looking its path up
     again interned a second id for a path that already had one. */
  for (int l = 1; l <= n->nlv; l++) {
    if (!n->lv_parent[l] && n->lv_bit[l] >= 3) continue;   /* a fresh label (or a call's): no path names it (net_fresh_label) */
    unsigned h = ((unsigned)n->lv_parent[l] * 2654435761u + (unsigned)n->lv_bit[l]) & (unsigned)(cap - 1);
    while (n->lv_hash[h]) h = (h + 1) & (unsigned)(cap - 1);
    n->lv_hash[h] = l; }

}
/* SKIP POINTERS (Myers' skew-binary jumps).  A level's jump is its parent, or -- when the parent's jump and the
   jump's own jump span equal depths -- the jump's jump, so the spans along any path are 1, 1, 3, 1, 1, 3, 7, ...
   and reaching an ancestor at a given depth takes steps logarithmic in the distance.  A reader that asks whether
   a fan's label encloses its position (io.c, fan_encloses) asked it by walking parents, and a position inside
   a recursion is as deep as the calls made so far: a lazy left fold of N additions spent 38 % of its time in that
   walk at N = 1000, quadrupling with each doubling of N (#43).  Set whenever lv_parent is. */
static void lv_set_jump(Net *n, int l) {
  int p = n->lv_parent[l];
  if (!p) { n->lv_jump[l] = 0; return; }
  int j = n->lv_jump[p], jj = j ? n->lv_jump[j] : 0;
  int dp = n->lv_depth[p], dj = j ? n->lv_depth[j] : 0, djj = jj ? n->lv_depth[jj] : 0;
  n->lv_jump[l] = (j && dp - dj == dj - djj) ? jj : p;
}
int net_level_within(const Net *n, Scope a, Scope at) {
  int l = (int)at, d = a ? n->lv_depth[a] : 0;
  if (!a) return 1;
  while (l && n->lv_depth[l] > d) {
    int j = n->lv_jump[l];
    l = (j && n->lv_depth[j] >= d) ? j : n->lv_parent[l];
  }
  return l == (int)a;
}
static int lv_intern(Net *n, int parent, int bit) {
  if (!n->lv_hcap) lv_rehash(n, lv_hcap_for(n->nlv));
  if ((n->nlv + 1) * 2 > n->lv_hcap) lv_rehash(n, n->lv_hcap * 2);
  unsigned h = ((unsigned)parent * 2654435761u + (unsigned)bit) & (unsigned)(n->lv_hcap - 1);
  while (n->lv_hash[h]) {
    int l = n->lv_hash[h];
    if (n->lv_parent[l] == parent && n->lv_bit[l] == (unsigned char)bit) return l;
    h = (h + 1) & (unsigned)(n->lv_hcap - 1);
  }
  if (n->nlv + 2 > n->lvcap) lv_ensure(n, n->nlv + 2);   /* l = nlv+1 indexes entry l, so the
                                                            arrays need nlv+2 entries, not nlv+1 */
  int l = ++n->nlv;                    /* ids start at 1; 0 is the root */
  n->lv_parent[l] = parent; n->lv_bit[l] = (unsigned char)bit;
  n->lv_depth[l] = parent ? n->lv_depth[parent] + 1 : 1;
  lv_set_jump(n, l);
  n->lv_hash[h] = l;
  return l;
}
static int lv_find(const Net *n, int parent, int bit) {   /* the level of (parent, bit) if interned, else 0 */
  if (!n->lv_hcap) return 0;
  unsigned h = ((unsigned)parent * 2654435761u + (unsigned)bit) & (unsigned)(n->lv_hcap - 1);
  for (int l; (l = n->lv_hash[h]); h = (h + 1) & (unsigned)(n->lv_hcap - 1))
    if (n->lv_parent[l] == parent && n->lv_bit[l] == (unsigned char)bit) return l;
  return 0;
}
static int lv_depth(Net *n, int l) { return l ? n->lv_depth[l] : 0; }
static int lv_up(Net *n, int l) { return l ? n->lv_parent[l] : 0; }

Scope scope_app(Net *n, Scope s, int bit) { return (Scope)lv_intern(n, (int)s, bit & 1); }
/* is `a` a proper ancestor of `b`?  Used only for the nested-level case below. */
/* A deliberate divergence from `wave-opt-reduction`: main.hs labels a commuting copy with the two
   paths CONCATENATED, where this trie takes their lowest common ancestor.  Porting the concatenation
   changed no result and inflated the .line artifacts to 656 KB and 1.76 MB against their 300 KB bound
   -- concatenated paths grow with every commutation.  The compact trie keeps paths short. */
Scope scope_meet(Net *n, Scope a, Scope b) {
  int guard = n->nlv + 2;
  while (lv_depth(n, a) > lv_depth(n, b)) { a = (Scope)lv_up(n, a); if (--guard < 0) goto bad; }
  while (lv_depth(n, b) > lv_depth(n, a)) { b = (Scope)lv_up(n, b); if (--guard < 0) goto bad; }
  while (a != b) { a = (Scope)lv_up(n, a); b = (Scope)lv_up(n, b); if (--guard < 0) goto bad; }
  return a;
bad:
  return 0;
}

int scope_eq(const Net *n, Scope a, Scope b) { (void)n; return a == b; }

/* a grow-only path buffer: the steps from the root down to a level */
static unsigned char *lv_path; static int lv_pathcap;
static unsigned char *lv_path_reserve(int d) {
  if (d > lv_pathcap) { lv_pathcap = d * 2 + 16; lv_path = realloc(lv_path, (size_t)lv_pathcap); }
  return lv_path;
}

static Scope *mf; static int mfcap;               /* scope_rebase's fresh labels: source level -> level here */
void scope_rebase_begin(void) { if (mf) memset(mf, 0, (size_t)mfcap * sizeof *mf); }
Scope scope_rebase(Net *n, const Net *src, Scope lvl, Scope s) {
  /* A level id is local to its net's trie, so a clone's levels must always be re-interned into
     the target -- even when the clone sits at the root level.  (Bit-words could be copied
     across nets verbatim; ids cannot, and doing so silently produced ids that do not exist in
     the target trie.)  result = lvl ++ path_of(s) */
  int cur = (int)lvl;
  if (!s) return (Scope)cur;
  int d = src->lv_depth[s];
  unsigned char *p = lv_path_reserve(d);
  int l = (int)s, top = 0;
  for (int i = d - 1; i >= 0; i--) { p[i] = src->lv_bit[l]; top = l; l = src->lv_parent[l]; }
  if (src->lv_bit[top] >= 3) {   /* a fresh label, or one under a call's (an instance's): a new one here, one per source label */
    /* one map per SPLICE (scope_rebase_begin): two splices of one definition are two duplications, and sharing a
       fresh label between them would let one's fans annihilate the other's.  (Keyed by source, target and level it
       was shared by every top-level splice of a definition -- all at level 0 -- and a label recycled between two
       forms was then found again in the map: a level of the trie under its own descendant, and the walk up from
       it never ended -- test/stream.lin under the native driver, after a form that failed.) */
#define MF(t) ((t) >= mfcap ? (mf = realloc(mf, (size_t)((t) * 2 + 64) * sizeof *mf), memset(mf + mfcap, 0, (size_t)((t) * 2 + 64 - mfcap) * sizeof *mf), mfcap = (t) * 2 + 64) : 0, \
               mf[t] ? mf[t] : (mf[t] = call_new_level(n, src->lv_bit[t] == 4)))
    cur = (int)MF(top);
    for (int i = 1; i < d; i++) {
      if (p[i] != 5) { cur = net_derive_step(n, cur, p[i]); continue; }
      int c = 0, sh = 0;                             /* a call named by an instance's path: its level here */
      for (i++; i < d && p[i] >= 128; i++, sh += 7) c |= (p[i] & 127) << sh;
      cur = inst_name_call(n, cur, (int)MF(c));      /* (p[i] is the 6) */
    }
#undef MF
    return (Scope)cur;
  }
  for (int i = 0; i < d; i++) cur = lv_intern(n, cur, p[i]);
  if (cur && lv_find(src, (int)s, 7)) lv_intern(n, cur, 7);   /* (its mark: net_label_private) */
  return (Scope)cur;
}

/* Install a level trie: level 0 is the root, levels 1..nlv come in id order (parents precede
   children), so depths follow from parents.  nlv == 0 is a valid net. */
static void lvl_prefix_forget(const Net *n);
void net_level_set(Net *n, int nlv, const int *parent, const unsigned char *bit) {
  lvl_prefix_forget(n);
  lv_ensure(n, nlv + 1);
  n->nlv = nlv;
  n->lv_parent[0] = 0; n->lv_bit[0] = 0; n->lv_depth[0] = 0; n->lv_jump[0] = 0;
  for (int l = 1; l <= nlv; l++) {
    n->lv_parent[l] = parent[l - 1]; n->lv_bit[l] = bit[l - 1];
    n->lv_depth[l] = n->lv_parent[l] ? n->lv_depth[n->lv_parent[l]] + 1 : 1;
    lv_set_jump(n, l);
  }
  lv_rehash(n, lv_hcap_for(nlv));
  memset(n->lv_ndup, 0, (size_t)n->lvcap * sizeof(int));   /* the nodes are in place: count their fans again */
  for (int i = 1; i < n->nn; i++)
    if (!n->dead[i] && n->tag[i] == DUP && (int)n->scope[i] < n->lvcap) n->lv_ndup[n->scope[i]]++;
  fx_rebuild(n);                        /* the nodes are in place (a load, a copy): their fresh fans, found again */
}

int net_level_count(const Net *n) { return n->nlv; }

/* ---------------- descending through waiting fans ----------------
   Entered at a copy port, a fan leads to whatever its principal faces; a reader looking for a value through
   sharing follows that until it arrives somewhere other than a fan's copy port (net_descend).  Where a
   duplication waits -- at a redex that has not fired, inside a recursion's definition, say -- every call that
   copies past it leaves one fan more on that path, and the path grows with the calls made: a lazy left fold
   of N additions read across N fans per operation and was quadratic (#43).
   So what a walk learns is kept.  The fans it crossed form a CLASS whose LAST fan is the one whose principal
   arrived somewhere else; each fan keeps its class and its distance to that last fan.  What the last fan's
   principal faces is read afresh every time, so the far end may change freely.  The hops inside a class are
   MARKED (a member's principal and the copy port it arrives at), and rewiring a marked port, or freeing or
   remaking its node, is seen (net_link, net_sever, node_free, net_alloc):
     - the hop into the last fan: its predecessor becomes the last fan, for the whole class at once -- a chain
       consumed from its far end, one fan per step, costs one step per fan;
     - any other hop: the fans above it forget, back up the marked hops (a class cannot be split in place).
   A fan attached to the free copy port at a chain's top, or an eraser reaching a copy nobody wanted, touches
   no marked port.  Serial only: a threaded wave neither reads nor keeps, and forgets everything it touches. */
static const Net *dc_net; static int dc_cap;
static int *dc_cls; static int64_t *dc_len; static unsigned *dc_ep, *mk_ep, *dc_vis; static unsigned char *mk_bits;
typedef struct { int lf, c; int64_t sub; } DcClass;    /* last fan, the copy port its members arrive at (-1: both), hops it moved up */
static DcClass *dcc; static int ndcc, cdcc;
static unsigned dc_epoch = 1, dc_vstamp;
static int64_t dc_walked;   /* fans net_descend crossed one by one (not from what it kept): LIN_WAVE_STATS `descended=` */
static int *dc_stk; static int dc_scap;
static inline void dc_bump(void) { __atomic_add_fetch(&dc_epoch, 1, __ATOMIC_RELAXED); }
static inline int dc_marked(const Net *n, Port p) {
  return n == dc_net && p.node >= 0 && p.node < dc_cap && p.port >= 0 && p.port < 3 &&
         mk_ep[p.node] == dc_epoch && ((mk_bits[p.node] >> p.port) & 1);
}
static inline void dc_mark(Port p, unsigned ep) {
  if (p.node < 0 || p.node >= dc_cap || p.port < 0 || p.port > 2) return;
  if (mk_ep[p.node] != ep) { mk_ep[p.node] = ep; mk_bits[p.node] = 0; }
  mk_bits[p.node] |= (unsigned char)(1u << p.port);
}
static inline void dc_unmark(Port p) { if (mk_ep[p.node] == dc_epoch) mk_bits[p.node] &= (unsigned char)~(1u << p.port); }
static inline int dc_kept(int u) { return dc_ep[u] == dc_epoch; }
/* fan x forgets, and every fan above it */
static int *dc_up_stk; static int dc_up_cap;
static void dc_up(const Net *n, int x) {
  if (!dc_kept(x)) return;
  int top = 0;
  dc_ep[x] = 0;
  if (top == dc_up_cap) dc_up_stk = realloc(dc_up_stk, (size_t)(dc_up_cap = dc_up_cap ? dc_up_cap * 2 : 64) * sizeof *dc_up_stk);
  dc_up_stk[top++] = x;
  while (top) {
    int u = dc_up_stk[--top];
    for (int c = 1; c <= 2; c++) {
      Port a = {u, c};
      if (!dc_marked(n, a)) continue;
      dc_unmark(a);
      Port q = WIRE(n, a);
      if (q.port != 0 || q.node < 0 || q.node >= dc_cap || !dc_kept(q.node)) continue;
      dc_unmark(q);
      dc_ep[q.node] = 0;
      if (top == dc_up_cap) dc_up_stk = realloc(dc_up_stk, (size_t)(dc_up_cap = dc_up_cap * 2) * sizeof *dc_up_stk);
      dc_up_stk[top++] = q.node;
    }
  }
}
/* the marked hop x.0 -- y.c is about to change */
static void dc_hop(const Net *n, int x, int y, int c) {
  dc_unmark((Port){x, 0}); dc_unmark((Port){y, c});
  if (x < 0 || x >= dc_cap || !dc_kept(x)) return;
  DcClass *k = &dcc[dc_cls[x]];
  if (k->lf == y && k->c == c) {                       /* into the last fan: x is the last fan now */
    if (y < dc_cap && dc_kept(y) && dc_cls[y] == dc_cls[x]) dc_ep[y] = 0;   /* (y is below it) */
    k->lf = x; k->sub++;
    int m1 = dc_marked(n, (Port){x, 1}), m2 = dc_marked(n, (Port){x, 2});
    k->c = m1 && m2 ? -1 : m1 ? 1 : m2 ? 2 : 0;
    return;
  }
  dc_up(n, x);
}
static void dc_change_slow(const Net *n, Port p) {
  if (in_parallel) { dc_bump(); return; }            /* (a wave forgets everything) */
  Port q = WIRE(n, p);
  if (n->tag[p.node] == DUP && p.port == 0) {         /* a member's principal: the hop it leaves by */
    if (q.node >= 0 && q.node < n->nn && q.port != 0 && dc_marked(n, q)) dc_hop(n, p.node, q.node, q.port);
    else { dc_unmark(p); dc_up(n, p.node); }
    return;
  }
  /* a copy port some member arrives at */
  if (q.node >= 0 && q.node < n->nn && q.port == 0 && dc_marked(n, q)) dc_hop(n, q.node, p.node, p.port);
  else dc_unmark(p);
}
static inline void dc_change(const Net *n, Port p) { if (dc_marked(n, p)) dc_change_slow(n, p); }
/* node v is freed, reused or remade: its marked hops change, and it keeps nothing */
static inline void dc_touch_node(const Net *n, int v) {
  if (n != dc_net || v < 0 || v >= dc_cap) return;
  if (mk_ep[v] == dc_epoch && mk_bits[v]) for (int k = 0; k < 3; k++) dc_change(n, (Port){v, k});
  if (dc_kept(v)) { if (in_parallel) dc_bump(); else dc_up(n, v); }
}
void net_descend_forget(void) { dc_bump(); }
static Port descend_plain(const Net *n, Port p, int64_t *hops) {
  int k = 0;
  for (; k < n->nn && p.node >= 0 && p.node < n->nn && !n->dead[p.node] && n->tag[p.node] == DUP && p.port != 0; k++)
    p = WIRE(n, ((Port){p.node, 0}));
  if (hops) *hops = k;
  return p;
}
static inline int at_copy(const Net *n, Port q) {
  return q.node >= 0 && q.node < n->nn && !n->dead[q.node] && n->tag[q.node] == DUP && q.port != 0;
}
Port net_descend(Net *n, Port p, int64_t *hops) {
  if (in_parallel) return descend_plain(n, p, hops);
  if (dc_net != n || dc_cap < n->nn) {
    int c = n->cap > n->nn ? n->cap : n->nn;
    if (c > dc_cap) {
      dc_cls = realloc(dc_cls, (size_t)c * sizeof *dc_cls); dc_len = realloc(dc_len, (size_t)c * sizeof *dc_len);
      dc_ep = realloc(dc_ep, (size_t)c * sizeof *dc_ep); mk_ep = realloc(mk_ep, (size_t)c * sizeof *mk_ep);
      dc_vis = realloc(dc_vis, (size_t)c * sizeof *dc_vis); mk_bits = realloc(mk_bits, (size_t)c);
      memset(dc_ep + dc_cap, 0, (size_t)(c - dc_cap) * sizeof *dc_ep); memset(mk_ep + dc_cap, 0, (size_t)(c - dc_cap) * sizeof *mk_ep);
      memset(dc_vis + dc_cap, 0, (size_t)(c - dc_cap) * sizeof *dc_vis); memset(mk_bits + dc_cap, 0, (size_t)(c - dc_cap));
      dc_cap = c;
    }
    if (dc_net != n) { dc_net = n; dc_bump(); }
  }
  static unsigned cls_ep;
  if (dc_epoch == 0) {                                  /* (wrapped: nothing kept may read as current) */
    memset(dc_ep, 0, (size_t)dc_cap * sizeof *dc_ep); memset(mk_ep, 0, (size_t)dc_cap * sizeof *mk_ep); dc_epoch = 1;
  }
  if (cls_ep != dc_epoch) { cls_ep = dc_epoch; ndcc = 0; }   /* (classes live as long as the epoch) */
  if (++dc_vstamp == 0) { memset(dc_vis, 0, (size_t)dc_cap * sizeof *dc_vis); dc_vstamp = 1; }
  unsigned ep = dc_epoch;
  int64_t total = 0;
  Port q = p;
  while (at_copy(n, q)) {                               /* one class (kept or new) per round */
    int top = 0; Port prev = NONE;
    for (;;) {
      int u = q.node;
      if (prev.node >= 0) { dc_mark(prev, ep); dc_mark(q, ep); }   /* (the hop from the member before) */
      if (dc_kept(u)) {                                 /* the rest of this class is known: join it */
        int ci = dc_cls[u]; DcClass *k = &dcc[ci];
        int lf = k->lf;
        if (lf < 0 || lf >= n->nn || n->dead[lf] || n->tag[lf] != DUP) { dc_up(n, u); return descend_plain(n, p, hops); }
        int64_t h = dc_len[u] - k->sub;
        if (u == lf && top) k->c = k->c == 0 || k->c == q.port ? q.port : -1;   /* (members now arrive at it by this port too) */
        for (int i = 0; i < top; i++) { dc_cls[dc_stk[i]] = ci; dc_len[dc_stk[i]] = (top - i) + h + k->sub; dc_ep[dc_stk[i]] = ep; }
        total += top + h + 1;
        q = WIRE(n, ((Port){lf, 0}));
        break;
      }
      if (dc_vis[u] == dc_vstamp || total + top >= n->nn) return descend_plain(n, p, hops);   /* (fans in a ring: walked as before) */
      dc_vis[u] = dc_vstamp; dc_walked++;
      if (top == dc_scap) dc_stk = realloc(dc_stk, (size_t)(dc_scap = dc_scap ? dc_scap * 2 : 64) * sizeof *dc_stk);
      dc_stk[top++] = u;
      Port arr = q;
      prev = (Port){u, 0};
      q = WIRE(n, prev);
      if (!at_copy(n, q)) {                             /* u is the last fan: a new class */
        if (ndcc == cdcc) dcc = realloc(dcc, (size_t)(cdcc = cdcc ? cdcc * 2 : 256) * sizeof *dcc);
        int ci = ndcc++;
        dcc[ci] = (DcClass){u, top > 1 ? arr.port : 0, 0};
        for (int i = 0; i < top; i++) { dc_cls[dc_stk[i]] = ci; dc_len[dc_stk[i]] = top - 1 - i; dc_ep[dc_stk[i]] = ep; }
        total += top;
        break;
      }
    }
    if (total >= n->nn) return descend_plain(n, p, hops);
  }
  if (hops) *hops = total;
  return q;
}

void net_init(Net *n, int cap) {
  lvl_prefix_forget(n);
  dc_bump();
  n->cap = cap; n->tag = malloc(cap); n->wire = malloc(cap * 3 * sizeof(Port));
  n->scope = malloc(cap * sizeof(Scope));
  n->act = NULL; n->atop = 0; n->actcap = 0; n->dead = calloc(cap, 1);
  n->act_of = malloc((size_t)cap * sizeof(int)); memset(n->act_of, 0xff, (size_t)cap * sizeof(int)); n->dem_out = NULL; n->dem_cnt = n->dem_cap = 0;
  n->lv_parent = NULL; n->lv_depth = NULL; n->lv_bit = NULL; n->lv_hash = NULL; n->lv_ndup = NULL; n->lv_jump = NULL;
  n->nlv = 0; n->lvcap = 0; n->lv_hcap = 0;
  lv_ensure(n, 1);                      /* the root level always exists */
  n->lv_parent[0] = 0; n->lv_bit[0] = 0; n->lv_depth[0] = 0; n->lv_jump[0] = 0;
  n->nn = 0; n->steps = 0;
  n->root = NULL; n->nroot = 0; n->rootcap = 0; n->free_head = -1; n->nfree = 0; n->pend_head = -1; n->pins = 0;
  n->dem = calloc((size_t)cap, sizeof(unsigned int)); n->dem_stamp = 0;
  n->vport = calloc((size_t)cap, 1); n->rootn = calloc((size_t)cap, 1);
  memset(n->drv, 0, sizeof n->drv);
  n->nheld = 0;
  n->era = NULL; n->era_top = n->era_cap = 0;
  n->ann = NULL; n->ann_top = n->ann_cap = 0;
  n->pend = NULL; n->pend_top = n->pend_cap = 0;
  n->fx = NULL;
  net_alloc(n, ROOT, scope_nil());
}

void net_free(Net *n) {
  lvl_prefix_forget(n);
  dc_bump(); if (dc_net == n) dc_net = NULL;
  for (int i = 0; i < n->nheld; i++) {
    LinDriver *d = n->held_drv[i];
    if (d && DRV_HAS(d, release_claim) && d->release_claim)
      d->release_claim(n, d->slot >= 0 && d->slot < N_OF(n->drv) ? n->drv[d->slot] : NULL, &n->held[i]);
  }
  n->nheld = 0;
  for (int i = 0; i < N_OF(dslot); i++)
    if (n->drv[i] && dslot[i] && DRV_HAS(dslot[i], state_free) && dslot[i]->state_free)
      dslot[i]->state_free(n, n->drv[i]);
  memset(n->drv, 0, sizeof n->drv);
  free(n->tag); free(n->wire); free(n->scope); free(n->act); free(n->dead); free(n->dem); free(n->vport); free(n->rootn); free(n->act_of); free(n->dem_out);
  free(n->lv_parent); free(n->lv_depth); free(n->lv_bit); free(n->lv_hash); free(n->lv_ndup); free(n->lv_jump);
  free(n->root); free(n->era); free(n->ann); free(n->pend);
  fx_free(n);
}

void lin_demand(Net *n, Port p) {
  if (p.node < 0 || p.node >= n->nn) return;
  if (n->rootn[p.node]) for (int i = 0; i < n->nroot; i++) if (n->root[i].node == p.node && n->root[i].port == p.port) return;
  if (n->nroot >= n->rootcap) {
    n->rootcap = n->rootcap ? n->rootcap * 2 : 8;
    n->root = realloc(n->root, (size_t)n->rootcap * sizeof(Port));
  }
  n->root[n->nroot++] = p; n->rootn[p.node]++;   /* (at most a node's 3 ports: no wrap) */
}
/* drop the roots past `keep` (the most recent), keeping the per-node counts */
static void roots_truncate(Net *n, int keep) {
  for (int i = keep; i < n->nroot; i++) n->rootn[n->root[i].node]--;
  n->nroot = keep;
}

static void net_ensure_cap(Net *n, int need) {
  if (need <= n->cap) return;
  int nc = n->cap ? n->cap * 2 : 256;
  while (nc < need && nc > 0) nc *= 2;
  if (nc <= 0) nc = need;
  n->tag = realloc(n->tag, (size_t)nc); n->wire = realloc(n->wire, (size_t)nc * 3 * sizeof(Port));
  n->scope = realloc(n->scope, (size_t)nc * sizeof(Scope));
  n->dead = realloc(n->dead, (size_t)nc); memset(n->dead + n->cap, 0, (size_t)(nc - n->cap));
  n->dem = realloc(n->dem, (size_t)nc * sizeof(unsigned int));
  memset(n->dem + n->cap, 0, (size_t)(nc - n->cap) * sizeof(unsigned int));   /* 0 = never marked */
  n->vport = realloc(n->vport, (size_t)nc); memset(n->vport + n->cap, 0, (size_t)(nc - n->cap));
  n->rootn = realloc(n->rootn, (size_t)nc); memset(n->rootn + n->cap, 0, (size_t)(nc - n->cap));
  n->act_of = realloc(n->act_of, (size_t)nc * sizeof(int)); memset(n->act_of + n->cap, 0xff, (size_t)(nc - n->cap) * sizeof(int));
  n->cap = nc;
}

Port net_alloc(Net *n, int tag, Scope sc) {
  int id = -1;
  /* Reuse a reclaimed slot.  NOT inside a wave: the parallel path reserves room by growing `nn` and every
     worker holds raw pointers into the arrays, so two of them must not race for one free slot.  THIS is why
     reclaiming a consumed pair does not yet save memory: rules allocate inside the wave, so the pop below is
     never taken there and `nn` grows regardless (measured: sudoku 14106 vs 14178 slots, 11510 vs 11854 on
     nqueens -- 0.5-3%, correct and cheap but dormant; making it pay needs a PRIVATE slice per worker). */
  
  if (!in_parallel && n->free_head >= 0) {
    id = n->free_head;
    n->free_head = n->wire[id * 3].node;
    n->nfree--;
    n->dem[id] = 0; n->vport[id] = 0;        /* a reused slot is not the node that was marked */
    /* Recycling: the one event a driver cannot observe, and what makes a node-keyed table sound.
       Off unless a driver asks. */
    if (any_recycle)
      for (int i = 0; i < ndrv; i++) {
        LinDriver *d = drv[i];
        if (!DRV_HAS(d, node_recycled) || !d->node_recycled) continue;
        d->node_recycled(n, n->drv[d->slot], id);
      }
  } else {
    if (!in_parallel) net_ensure_cap(n, n->nn + 1);
    id = __atomic_fetch_add(&n->nn, 1, __ATOMIC_RELAXED);
  }
  /* While a wave is threaded, growth is skipped: `realloc` would move the arrays out from under every
     worker holding raw pointers into them.  The wave reserves up front, and this check makes breaking
     that reservation loud instead of writing past the arrays.  Drivers never run in that region. */
  if (id >= n->cap) {
    fprintf(stderr, "lin: fatal: allocation past the wave's reservation (node %d, cap %d).\n",
            id, n->cap);
    fflush(stderr);
    abort();
  }
  dc_touch_node(n, id);
  n->tag[id] = tag; n->dead[id] = 0; n->scope[id] = sc;
  if (tag == DUP && (int)sc < n->lvcap) __atomic_fetch_add(&n->lv_ndup[sc], 1, __ATOMIC_RELAXED);   /* (no interning in a wave: lvcap holds) */
  if (tag == DUP && sc && fx_tracked(n, sc)) fx_alloc_note(n, id);
  for (int i = 0; i < 3; i++) n->wire[id * 3 + i] = NONE;
  return (Port){id, 0};
}

static void era_note(Net *n, int e);
static void act_push(Net *n, Port a, Port b) {
  if (n->tag[a.node] == ERA) { era_note(n, a.node); return; }   /* an eraser is never a queued redex: it acts eagerly */
  if (n->tag[b.node] == ERA) { era_note(n, b.node); return; }
  if (n->act_of[a.node] >= 0 || n->act_of[b.node] >= 0) return;   /* a principal faces ONE other: this pair is already queued; a second entry would outlive its act_of slot and name a recycled node */
  if (n->atop + 2 > n->actcap)
    n->act = realloc(n->act, (size_t)(n->actcap = n->actcap ? n->actcap * 2 : 256) * sizeof(Port));
  n->act[n->atop++] = a; n->act[n->atop++] = b;
  n->act_of[a.node] = n->act_of[b.node] = n->atop - 2;
  if (n->tag[a.node] == DUP && n->tag[b.node] == DUP && n->scope[a.node] == n->scope[b.node]) {   /* (see ann_drain) */
    if (n->ann_top >= n->ann_cap) n->ann = realloc(n->ann, (size_t)(n->ann_cap = n->ann_cap ? n->ann_cap * 2 : 256) * sizeof(int));
    n->ann[n->ann_top++] = a.node;
  }
}

/* Take node v's queued pair out of `act` (swap the last pair into the hole).  A pair leaves the queue
   only here, and it MUST leave when demanded: one the wave cannot fire would be re-selected every wave,
   pinning the progress signal, and the reduce would exit with the observed ports unconverged. */
static void act_drop(Net *n, int v) {
  int i = n->act_of[v]; if (i < 0 || in_parallel) return;
  int p = i + (n->act[i].node == v); n->act_of[v] = n->act_of[n->act[p].node] = -1;
  if (i != n->atop - 2) { n->act[i] = n->act[n->atop-2]; n->act[i+1] = n->act[n->atop-1];
    n->act_of[n->act[i].node] = n->act_of[n->act[i+1].node] = i; }
  n->atop -= 2;
}

/* Plugin hook: enqueue an active redex pair; used by drivers that commit link-rewrites and rebuild the continuation set. */
void lin_enqueue(Net *n, Port a, Port b) { act_push(n, a, b); }

/* Driver native-fold accounting: drivers bump this when folding natively; exposed so tests can assert folding fires. */
static int64_t fold_count;
void lin_fold_bump(void) { __atomic_add_fetch(&fold_count, 1, __ATOMIC_RELAXED); }
int64_t lin_fold_total(void) { return fold_count; }

typedef struct { Port *p; int top, cap; } ActBuf;
typedef struct { int *v; int top, cap; } IntBuf;
static IntBuf *t_fr, *t_er, *t_fx;      /* per-worker freed nodes / noted erasers / fresh-labelled fans, merged after a wave */
static __thread int my_tid;   /* 0 = a caller thread, i = pool worker i (the pool is not OpenMP) */
static ActBuf *t_act;
static int n_tact;

/* THE DISPATCH WIDTH: OpenMP when the build has it, else the -t setting, else one thread (the same
   default OpenMP takes).  Pool, queue and atomics are pthreads: only the WIDTH was OpenMP's. */
static int wave_threads(void) {
#ifdef _OPENMP
  return omp_get_max_threads();
#else
  /* Latched: this is asked twice per WAVE, and getenv scans the whole environment -- measured 29% of a
     recursive fib's instructions.  -t sets lin_threads before the first reduction. */
  extern int lin_threads; static int env_w = -1;
  if (env_w < 0) { const char *e = getenv("OMP_NUM_THREADS"); env_w = e ? atoi(e) : 1; }
  return lin_threads > 0 ? lin_threads : env_w;
#endif
}
static void ensure_tact(void) {
  int m = wave_threads();
  if (m > n_tact) {
    t_act = realloc(t_act, (size_t)m * sizeof(ActBuf));
    t_fr = realloc(t_fr, (size_t)m * sizeof(IntBuf)); t_er = realloc(t_er, (size_t)m * sizeof(IntBuf));
    t_fx = realloc(t_fx, (size_t)m * sizeof(IntBuf));
    for (int i = n_tact; i < m; i++) { t_act[i] = (ActBuf){0}; t_fr[i] = t_er[i] = t_fx[i] = (IntBuf){0}; }
    n_tact = m;
  }
}
void lin_pin(Net *n) { n->pins++; }
void lin_unpin(Net *n) { if (n->pins > 0) n->pins--; }

/* ---------------- reclamation: the rules free what they consume ----------------
   There is no collector.  A node leaves the net in exactly two ways: an interaction consumes it (its
   pair is retired), or an ERASER reaches it.  Both are local and both are the calculus's own rules, so
   memory is managed by reduction itself -- no tracing, no reachability, no pause.

   A freed slot is not reusable at once: an index a wave's snapshot, a driver slice or a readback cursor
   still names would otherwise be revived as a different node.  Freed slots therefore wait on a PENDING
   list, published to the free list only at the safepoint (net_flush_free). */
static void ib_push(IntBuf *b, int v) {
  if (b->top >= b->cap) b->v = realloc(b->v, (size_t)(b->cap = b->cap ? b->cap * 2 : 256) * sizeof(int));
  b->v[b->top++] = v;
}
static void fx_alloc_note(Net *n, int id) { if (in_parallel) ib_push(&t_fx[my_tid], id); else fx_note(n, id); }

/* Put `v` on the pending list.  Serial only.  `dead == 2` means "already on a list". */
static void node_free(Net *n, int v) {
  if (v <= 0 || v >= n->nn || n->dead[v] == 2) return;
  dc_touch_node(n, v);
  if (n->tag[v] == DUP && (int)n->scope[v] < n->lvcap && !--n->lv_ndup[n->scope[v]] && n->fx) fx_call_done(n, n->scope[v]);
  if (n->tag[v] == DUP && n->fx) fx_dirty_fan(n, v);
  act_drop(n, v);
  /* its demand roots go (in order): searched from the top, where a force's root is, and only as far as the
     count says -- a free that scanned every root cost the depth of the forces nested around it */
  for (int k = n->rootn[v], i = n->nroot - 1; k && i >= 0; i--)
    if (n->root[i].node == v) { memmove(&n->root[i], &n->root[i + 1], (size_t)(n->nroot - i - 1) * sizeof(Port)); n->nroot--; k--; }
  n->rootn[v] = 0;
  n->dead[v] = 2;
  if (n->pend_top >= n->pend_cap) n->pend = realloc(n->pend, (size_t)(n->pend_cap = n->pend_cap ? n->pend_cap * 2 : 256) * sizeof(int));
  n->pend[n->pend_top++] = v; n->nfree++;
}

/* An eraser's principal was wired: note it, so it acts whether or not anything demands it. */
static void era_note(Net *n, int e) {
  if (in_parallel) { ib_push(&t_er[my_tid], e); return; }
  if (n->era_top >= n->era_cap) n->era = realloc(n->era, (size_t)(n->era_cap = n->era_cap ? n->era_cap * 2 : 256) * sizeof(int));
  n->era[n->era_top++] = e;
}

static inline int mutual(const Net *n, Port q, Port from) {
  if (q.node < 0 || q.node >= n->nn || n->dead[q.node]) return 0;
  Port b = WIRE(n, q); return b.node == from.node && b.port == from.port;
}
/* `q` was wired to `from`, which is going away: give `q` an eraser (or reuse node `reuse` as it). */
static void era_attach(Net *n, Port q, Port from, int reuse) {
  if (!mutual(n, q, from)) { if (reuse > 0) node_free(n, reuse); return; }
  int e;
  if (reuse > 0) { e = reuse; act_drop(n, e); dc_touch_node(n, e);
                   if (n->tag[e] == DUP && (int)n->scope[e] < n->lvcap) n->lv_ndup[n->scope[e]]--;
                   n->tag[e] = ERA; n->dead[e] = 0;
                   n->wire[e * 3 + 1] = n->wire[e * 3 + 2] = NONE; }
  else e = net_alloc(n, ERA, scope_nil()).node;
  net_link(n, (Port){e, 0}, q, 1);
}

/* THE ERASURE RULES (no new node kinds -- ERA is one of the calculus's own):
     ERA x ERA                  both vanish
     ERA x LAM|APP|DUP (port 0) the node is consumed; its two other ports each get an eraser
     ERA at an APP result port  the application is discarded: its function and argument are erased
   An eraser at a LAM's binder is an unused variable and simply stays.  Erasers at BOTH of a DUP's copy
   ports erase its input.  An eraser at ONE copy port WAITS: the fan erases that copy when it next interacts (its copy lands on the eraser).  Collapsing
   the fan to a wire on the spot -- the classic "garbage fan" rule -- is NOT sound in this gauge calculus:
   a fan's partner is found by its label, and removing one fan of a pair let the other meet the wrong one
   (measured: `fib 2` read 2, `fib 3` never terminated, and either rule alone was fine).  Every rule removes one non-ERA
   node or two erasers, so erasure terminates on any net, cyclic ones included. */
static void era_drain(Net *n) {
  /* The same safepoint as slot reuse: a nested reduce runs under a wave or a readback that holds ports,
     and readers follow a consumed node's wires one hop -- erasing there rewires nodes they are walking. */
  if (in_parallel || reduce_depth > 1 || n->pins) return;
  while (n->era_top > 0) {
    int e = n->era[--n->era_top];
    if (e <= 0 || e >= n->nn || n->dead[e] || n->tag[e] != ERA) continue;
    Port w = WIRE(n, ((Port){e, 0}));
    if (w.node < 0) continue;                           /* an eraser on nothing yet: wait to be wired */
    if (!mutual(n, w, (Port){e, 0})) {
      if (w.node >= n->nn || n->dead[w.node]) { n->dead[e] = 1; node_free(n, e); }
      continue;
    }
    int x = w.node, t = n->tag[x];
    if (w.port == 0) {
      if (t == ROOT) continue;
      if (t == ERA) { n->dead[e] = n->dead[x] = 1; node_free(n, e); node_free(n, x); continue; }
      Port q1 = WIRE(n, ((Port){x, 1})), q2 = WIRE(n, ((Port){x, 2}));
      n->dead[x] = n->dead[e] = 1;
      era_attach(n, q1, (Port){x, 1}, x);
      era_attach(n, q2, (Port){x, 2}, e);
    } else if (t == APP && w.port == 1) {
      Port f = WIRE(n, ((Port){x, 0})), a = WIRE(n, ((Port){x, 2}));
      n->dead[x] = n->dead[e] = 1;
      era_attach(n, f, (Port){x, 0}, x);
      era_attach(n, a, (Port){x, 2}, e);
    } else if (t == DUP) {
      if (n->fx) fx_dirty_fan(n, x);                    /* a fresh label's copy may have just died (net_fresh_label) */
      /* BOTH copies erased: nobody needs what the fan copies, so its input is erased instead -- the
         outcome of the fan meeting an eraser at its principal, reached from the other side.  (One copy
         erased still WAITS: see the rules above.) */
      Port o = WIRE(n, ((Port){x, 3 - w.port}));
      if (o.node > 0 && o.node < n->nn && !n->dead[o.node] && n->tag[o.node] == ERA && o.port == 0 &&
          mutual(n, o, (Port){x, 3 - w.port})) {
        Port in = WIRE(n, ((Port){x, 0}));
        n->dead[x] = n->dead[e] = n->dead[o.node] = 1;
        node_free(n, o.node); node_free(n, e);
        era_attach(n, in, (Port){x, 0}, x);
      }
    }
  }
}

/* WHAT NOTHING CAN REACH.  Erasure reclaims what an eraser reaches, but some garbage is closed to it: a fan
   with one copy erased waits for its next interaction (the rules above), and when the rest of its world was
   discarded too there is none -- an island of nodes wired only to each other, no ROOT and no demand reaching
   it.  Nothing in it can ever be observed (every observation starts at a root), so it is freed the way an
   eraser frees, node by node.  A long-running program needs this: a game's loop left ~3k such nodes per frame
   (examples/linden/leaves.lin, measured 887k of 921k live nodes unreachable after 150 frames).  It is a
   safepoint operation -- no wave, no nested reduction, no pinned reader, no held claim -- and the caller
   decides when (net_sweep is O(net)); returns the number of nodes freed. */
int64_t net_sweep(Net *n) {
  if (in_parallel || reduce_depth > 0 || n->pins || n->nheld) return 0;
  unsigned char *mk = calloc((size_t)n->nn, 1); int *st = malloc(sizeof *st * (size_t)(n->nn + 1)); int sp = 0;
  if (!mk || !st) { free(mk); free(st); return 0; }
  for (int i = 0; i < n->nn; i++) if (!n->dead[i] && n->tag[i] == ROOT) { mk[i] = 1; st[sp++] = i; }
  for (int r = 0; r < n->nroot; r++) { int v = n->root[r].node; if (v >= 0 && v < n->nn && !n->dead[v] && !mk[v]) { mk[v] = 1; st[sp++] = v; } }
  while (sp) {
    int i = st[--sp], ar = n->tag[i] == ERA || n->tag[i] == ROOT ? 1 : 3;
    for (int p = 0; p < ar; p++) {
      Port w = n->wire[i * 3 + p];
      if (w.node >= 0 && w.node < n->nn && !n->dead[w.node] && !mk[w.node]) { mk[w.node] = 1; st[sp++] = w.node; }
    }
  }
  int64_t freed = 0;
  for (int i = 1; i < n->nn; i++) if (!n->dead[i] && !mk[i]) { node_free(n, i); freed++; }
  free(mk); free(st);
  return freed;
}

/* ---------------- fresh labels: a duplication retired when one copy can no longer be observed ----------------
   A fan waits when an eraser reaches ONE of its copy ports (see the erasure rules): collapsing it there is
   unsound, because a fan's partner is found by its label and the partner may still be on its way.  A label that
   ONE act of duplication owns (net_fresh_label) lets the core decide it for the whole duplication at once.  Each
   fan of the label is a copying fan (its copy ports lead to the copies' consumers) or a fan-in (its copy ports
   bring the copies' values in: the binder or the result of something duplicated).  The two copies are worlds
   that meet only through the label's own fans, and a copy's world is observed only through a copying fan's copy
   port on that side.  So when, on one side, every fan's copy port is cut or erased or is a fan-in's -- a value
   coming IN -- nothing on that side can ever reach an observer: annihilating such fans or commuting one gives
   exactly what wires to the other side give.  The rule then retires the whole label: every fan becomes the wire
   principal -- other copy, and the values the fan-ins held for the dead side get erasers.  Local in what it
   rewrites (each fan and its own ports), decided at the safepoint, and only for labels no position can name. */
typedef struct { int *v; int n, cap; Scope lab; unsigned char dirty; } FxSet;
struct LinFresh {
  int *slot_of;  int slotcap;               /* level -> set + 1 (0: not a live fresh label) */
  FxSet *set;    int nset, cset;
  int *freeset;  int nfreeset, cfreeset;    /* sets whose label died: reused */
  Scope *freelv; int nfreelv, cfreelv;      /* fresh levels no fan carries: reused */
  int *dirty;    int ndirty, cdirty;
  int *dhead, *dnext; int dcap;             /* level -> its first / next level interned under the same call (net_call_label) */
  int *wait;     int nwait, cwait;          /* sets of call labels with no fan left whose instances still have fans */
  unsigned char *pin; int pincap;           /* level -> 1: a call label some instance's path names (never reused) */
  Scope *base;   int bcap;                  /* level -> its program label + 1 (net_instance_of), 0: not yet asked */
};
static inline int lv_is_fresh(const Net *n, Scope s) { return s && (int)s <= n->nlv && !n->lv_parent[s] && n->lv_bit[s] >= 3; }
static inline int lv_is_call(const Net *n, Scope s) { return s && (int)s <= n->nlv && !n->lv_parent[s] && n->lv_bit[s] == 4; }
/* A duplication the core may retire as a whole: a fresh label's, or an INSTANCE's -- a label under a call's, made
   when the call's fan crossed a fan of the definition (inst_derive) -- which becomes one once the call has no fan
   left: an instance's fans are copies of instance fans or are derived through the call's fan, so then no new one
   can appear (fx_check).  Without it a function handed along a recursion and applied kept, on the net, one such
   duplication a step for ever (the operator folded in a half-copied body leaves it one dead side). */
static inline int lv_call_of(const Net *n, Scope s) {
  if (!s || (int)s > n->nlv || !n->lv_parent[s]) return 0;
  int t = (int)s; while (n->lv_parent[t]) t = n->lv_parent[t];
  return n->lv_bit[t] == 4 ? t : 0;
}
static inline int fx_tracked(const Net *n, Scope s) { return lv_is_fresh(n, s) || lv_call_of(n, s); }
static struct LinFresh *fx_get(Net *n) { if (!n->fx) n->fx = calloc(1, sizeof *n->fx); return n->fx; }
static int fx_set_of(Net *n, Scope lab, int make) {
  struct LinFresh *f = fx_get(n);
  if ((int)lab < f->slotcap && f->slot_of[lab]) return f->slot_of[lab] - 1;
  if (!make) return -1;
  if ((int)lab >= f->slotcap) {
    int c = (int)lab * 2 + 64; f->slot_of = realloc(f->slot_of, (size_t)c * sizeof(int));
    memset(f->slot_of + f->slotcap, 0, (size_t)(c - f->slotcap) * sizeof(int)); f->slotcap = c;
  }
  int k;
  if (f->nfreeset) k = f->freeset[--f->nfreeset];
  else {
    if (f->nset == f->cset) f->set = realloc(f->set, (size_t)(f->cset = f->cset ? f->cset * 2 : 64) * sizeof(FxSet));
    k = f->nset++; f->set[k] = (FxSet){0};
  }
  f->set[k].n = 0; f->set[k].lab = lab; f->set[k].dirty = 0;
  f->slot_of[lab] = k + 1;
  return k;
}
static Scope call_new_level(Net *n, int call) {
  struct LinFresh *f = fx_get(n);
  int l;
  if (f->nfreelv) l = (int)f->freelv[--f->nfreelv];
  else {
    if (n->nlv + 2 > n->lvcap) lv_ensure(n, n->nlv + 2);
    l = ++n->nlv;                                   /* not interned: no path reaches it */
    n->lv_parent[l] = 0; n->lv_depth[l] = 1; n->lv_jump[l] = 0;
  }
  n->lv_bit[l] = call ? 4 : 3;                      /* (a reused level may have been the other kind) */
  fx_set_of(n, (Scope)l, 1);
  return (Scope)l;
}
Scope net_fresh_label(Net *n) { return call_new_level(n, 0); }
Scope net_call_label(Net *n) { return call_new_level(n, 1); }
/* one level under a call's label (or under one of its instances), remembered with the call */
static int net_derive_step(Net *n, int at, int bit) {
  int before = n->nlv, l = lv_intern(n, at, bit);
  if (n->nlv != before) {
    int c = at; while (n->lv_parent[c]) c = n->lv_parent[c];
    struct LinFresh *f = fx_get(n);
    if (l >= f->dcap || c >= f->dcap) {
      int m = (l > c ? l : c) * 2 + 64;
      f->dhead = realloc(f->dhead, (size_t)m * sizeof(int)); f->dnext = realloc(f->dnext, (size_t)m * sizeof(int));
      memset(f->dhead + f->dcap, 0, (size_t)(m - f->dcap) * sizeof(int)); memset(f->dnext + f->dcap, 0, (size_t)(m - f->dcap) * sizeof(int));
      f->dcap = m;
    }
    f->dnext[l] = f->dhead[c]; f->dhead[c] = l;
  }
  return l;
}
static int lv_top(const Net *n, int l) { while (l && n->lv_parent[l]) l = n->lv_parent[l]; return l; }
static void call_pin(Net *n, int c) {
  struct LinFresh *f = fx_get(n);
  if (c >= f->pincap) { int m = c * 2 + 64; f->pin = realloc(f->pin, (size_t)m); memset(f->pin + f->pincap, 0, (size_t)(m - f->pincap)); f->pincap = m; }
  f->pin[c] = 1;
}
/* An instance's path names another call by its level id: [5], the id in 7-bit groups (128 | bits, low group first),
   [6], then the rest of that instance's path.  Bits 5, 6 and >= 128 are no position's, so the path reads back. */
static int inst_name_call(Net *n, int cur, int c) {
  cur = net_derive_step(n, cur, 5);
  for (int t = c; t; t >>= 7) cur = net_derive_step(n, cur, 128 | (t & 127));
  call_pin(n, c);                                   /* (its id is in a path now: the level is never reused) */
  return net_derive_step(n, cur, 6);
}
/* can a fan labelled M have an instance?  A label of the program that a recursive definition holds whole
   (net_label_private), or an instance (under a call's label); not a fresh label or anything under one */
static int inst_ok(const Net *n, Scope M) {
  int t = lv_top(n, (int)M);
  if (t && n->lv_bit[t] >= 3) return n->lv_bit[t] == 4 && t != (int)M;
  return M && lv_find(n, (int)M, 7);
}
/* The program label an instance stands for (inst_derive): the path after the call's label and after any call
   named in it, looked up from the root; the label itself when it is no instance, 0 when the path is not one. */
static Scope instance_of_path(const Net *n, Scope s);
Scope net_instance_of(const Net *n, Scope s) {
  if (!s || !n->lv_parent[s] || !n->fx) return s;   /* (no instance without a call label, and none at the top) */
  struct LinFresh *f = n->fx;                        /* remembered per level: a level's path never changes */
  if ((int)s >= f->bcap) {
    int m = n->nlv * 2 + 64; if (m <= (int)s) m = (int)s * 2 + 64;
    f->base = realloc(f->base, (size_t)m * sizeof(Scope)); memset(f->base + f->bcap, 0, (size_t)(m - f->bcap) * sizeof(Scope)); f->bcap = m;
  }
  if (!f->base[s]) f->base[s] = instance_of_path(n, s) + 1;
  return f->base[s] - 1;
}
static Scope instance_of_path(const Net *n, Scope s) {
  int t = lv_top(n, (int)s);
  if (!t || t == (int)s || n->lv_bit[t] != 4) return s;
  int d = n->lv_depth[s], k = d;
  unsigned char *p = lv_path_reserve(d);
  for (int i = d - 1, l = (int)s; i >= 0; i--) { p[i] = n->lv_bit[l]; l = n->lv_parent[l]; }
  for (int i = 1; i < d; i++) if (p[i] == 6) k = i;
  int from = k < d ? k + 1 : 1, cur = 0;
  for (int i = from; i < d; i++) if (!(cur = lv_find(n, cur, p[i]))) return 0;
  return (Scope)cur;
}
void net_label_private(Net *n, Scope M) {
  if (!M || (int)M > n->nlv || n->lv_bit[lv_top(n, (int)M)] >= 3) return;
  lv_intern(n, (int)M, 7);
}
/* M's instance in call L: M's path, interned under L (an instance's own call named by inst_name_call) */
static Scope inst_derive(Net *n, Scope L, Scope M) {
  int d = n->lv_depth[M];
  unsigned char *p = lv_path_reserve(d);
  int l = (int)M, top = 0;
  for (int i = d - 1; i >= 0; i--) { p[i] = n->lv_bit[l]; top = l; l = n->lv_parent[l]; }
  int cur = (int)L, i = 0;
  if (p[0] >= 3) { cur = inst_name_call(n, cur, top); i = 1; }
  for (; i < d; i++) cur = net_derive_step(n, cur, p[i]);
  return (Scope)cur;
}
static void dup_rescope(Net *n, int v, Scope s) {
  Scope o = n->scope[v];
  if ((int)o < n->lvcap) n->lv_ndup[o]--;
  n->scope[v] = s;
  if ((int)s < n->lvcap) n->lv_ndup[s]++;
  if (fx_tracked(n, s)) fx_alloc_note(n, v);
}
/* does any instance level of call label L still label a fan? */
static int call_instances_live(Net *n, int L) {
  struct LinFresh *f = n->fx;
  if (!f || L >= f->dcap) return 0;
  for (int l = f->dhead[L]; l; l = f->dnext[l]) if (l < n->lvcap && n->lv_ndup[l] > 0) return 1;
  return 0;
}
static void fx_note(Net *n, int fan) {
  int k = fx_set_of(n, n->scope[fan], 1);
  FxSet *x = &n->fx->set[k];
  if (x->n == x->cap) x->v = realloc(x->v, (size_t)(x->cap = x->cap ? x->cap * 2 : 8) * sizeof(int));
  x->v[x->n++] = fan;
}
static void fx_dirty_set(Net *n, int k) {
  struct LinFresh *f = n->fx;
  if (f->set[k].dirty) return;
  f->set[k].dirty = 1;
  if (f->ndirty == f->cdirty) f->dirty = realloc(f->dirty, (size_t)(f->cdirty = f->cdirty ? f->cdirty * 2 : 64) * sizeof(int));
  f->dirty[f->ndirty++] = k;
}
static void fx_dirty_fan(Net *n, int fan) {
  if (!fx_tracked(n, n->scope[fan])) return;
  int k = fx_set_of(n, n->scope[fan], 0);
  if (k >= 0) fx_dirty_set(n, k);
}
/* the last fan of call label `call` is gone: its instances' duplications are closed now -- look at each */
static void fx_call_done(Net *n, Scope call) {
  struct LinFresh *f = n->fx;
  if (in_parallel || !lv_is_call(n, call) || (int)call >= f->dcap) return;
  for (int l = f->dhead[call]; l; l = f->dnext[l]) { int k = fx_set_of(n, (Scope)l, 0); if (k >= 0) fx_dirty_set(n, k); }
}
/* flow at a port: 1 an OUTPUT (a value leaves it), 0 an INPUT, -1 not decided here (a fan, a root) */
static int fx_flow(const Net *n, Port q) {
  int t = n->tag[q.node];
  if (t == LAM) return q.port != 2;
  if (t == APP) return q.port == 1;
  if (t == ERA) return 0;
  return -1;
}
static int fx_wired(const Net *n, int f, int k) { Port q = WIRE(n, ((Port){f, k})); return mutual(n, q, (Port){f, k}); }
/* 1 copying fan, 2 fan-in, 0 not decided by its neighbours */
static int fx_role(const Net *n, int f) {
  if (fx_wired(n, f, 0)) { int o = fx_flow(n, WIRE(n, ((Port){f, 0}))); if (o >= 0) return o ? 1 : 2; }
  for (int k = 1; k <= 2; k++) if (fx_wired(n, f, k)) { int o = fx_flow(n, WIRE(n, ((Port){f, k}))); if (o >= 0) return o ? 2 : 1; }
  return 0;
}
static int fx_gone(const Net *n, int f, int k) {
  if (!fx_wired(n, f, k)) return 1;
  Port q = WIRE(n, ((Port){f, k})); return n->tag[q.node] == ERA && q.port == 0;
}
static int64_t fx_retired;
int64_t net_fresh_retired(void) { return fx_retired; }
/* look at set k: drop fans that left; retire the label if one side is dead; free it if no fan is left */
static void fx_check(Net *n, int k) {
  struct LinFresh *f = n->fx; FxSet *x = &f->set[k];
  x->dirty = 0;
  int m = 0;
  for (int i = 0; i < x->n; i++) {
    int v = x->v[i];
    if (v > 0 && v < n->nn && !n->dead[v] && n->tag[v] == DUP && n->scope[v] == x->lab) x->v[m++] = v;
  }
  x->n = m;
  if (m) { int c = lv_call_of(n, x->lab); if (c && n->lv_ndup[c]) return; }   /* (its call may yet make more: fx_call_done) */
  if (!m) {                                         /* the duplication is over: its label and set are reused */
    if (lv_is_call(n, x->lab) && call_instances_live(n, (int)x->lab)) {   /* not while an instance of it is live */
      if (f->nwait == f->cwait) f->wait = realloc(f->wait, (size_t)(f->cwait = f->cwait ? f->cwait * 2 : 64) * sizeof(int));
      f->wait[f->nwait++] = k;
      return;
    }
    f->slot_of[x->lab] = 0;
    if (n->lv_parent[x->lab]) goto pinned;          /* (an instance's level is a path's: never handed out again) */
    if ((int)x->lab < f->pincap && f->pin[x->lab]) goto pinned;
    if (f->nfreelv == f->cfreelv) f->freelv = realloc(f->freelv, (size_t)(f->cfreelv = f->cfreelv ? f->cfreelv * 2 : 64) * sizeof(Scope));
    f->freelv[f->nfreelv++] = x->lab;
  pinned:
    if (f->nfreeset == f->cfreeset) f->freeset = realloc(f->freeset, (size_t)(f->cfreeset = f->cfreeset ? f->cfreeset * 2 : 64) * sizeof(int));
    f->freeset[f->nfreeset++] = k;
    return;
  }
  for (int dead = 1; dead <= 2; dead++) {
    int keep = 3 - dead, ok = 1;
    for (int i = 0; i < m && ok; i++) {
      int v = x->v[i];
      if (!fx_wired(n, v, 0) || !fx_wired(n, v, keep)) { ok = 0; break; }   /* (a cut principal or kept side: undecided) */
      if (fx_gone(n, v, dead)) continue;
      Port q = WIRE(n, ((Port){v, dead}));
      if (fx_role(n, v) != 2 || (n->tag[q.node] == DUP && n->scope[q.node] == x->lab)) ok = 0;   /* a live copy, or not plainly a value */
    }
    if (!ok) continue;
    for (int i = 0; i < m; i++) {                   /* the dead side: erasers dropped, values erased */
      int v = x->v[i]; Port q = WIRE(n, ((Port){v, dead})); int w = fx_wired(n, v, dead);
      WIRE(n, ((Port){v, dead})) = NONE;
      if (!w) continue;
      WIRE(n, q) = NONE;
      if (n->tag[q.node] == ERA && q.port == 0) { n->dead[q.node] = 1; node_free(n, q.node); }
      else { int e = net_alloc(n, ERA, scope_nil()).node; net_link(n, (Port){e, 0}, q, 1); }
    }
    for (int i = 0; i < m; i++) {                   /* each fan: the wire principal -- kept copy */
      int v = x->v[i]; Port a = WIRE(n, ((Port){v, 0})), b = WIRE(n, ((Port){v, keep}));
      WIRE(n, ((Port){v, 0})) = WIRE(n, ((Port){v, keep})) = NONE;
      n->dead[v] = 1; node_free(n, v);
      net_link(n, a, b, 1);
      fx_retired++;
    }
    x->n = 0;
    fx_check(n, k);                                 /* (now empty: frees the label) */
    return;
  }
}
/* The safepoint: no wave in flight, nothing pinned, no claim held over the structure. */
static void fx_process(Net *n) {
  struct LinFresh *f = n->fx;
  if (!f || !f->ndirty || in_parallel || n->pins || n->nheld) return;
  while (f->ndirty) { int k = f->dirty[--f->ndirty]; if (k < f->nset && f->set[k].dirty) fx_check(n, k); }
  if (f->nwait) {                                   /* call labels waiting on their instances: look again */
    int w = f->nwait; f->nwait = 0;
    int *ws = malloc((size_t)w * sizeof(int)); memcpy(ws, f->wait, (size_t)w * sizeof(int));
    for (int i = 0; i < w; i++) fx_check(n, ws[i]);
    free(ws);
  }
}
static void fx_free(Net *n) {
  struct LinFresh *f = n->fx; if (!f) return;
  for (int i = 0; i < f->nset; i++) free(f->set[i].v);
  free(f->set); free(f->slot_of); free(f->freeset); free(f->freelv); free(f->dirty); free(f->dhead); free(f->dnext); free(f->wait); free(f->pin); free(f->base); free(f); n->fx = NULL;
}
/* a net made from another's arrays (a copy, a load): its fresh fans, found again */
static void fx_rebuild(Net *n) {
  fx_free(n);
  for (int i = 1; i < n->nn; i++) if (!n->dead[i] && n->tag[i] == DUP && fx_tracked(n, n->scope[i])) fx_note(n, i);
  int *top = calloc((size_t)n->nlv + 1, sizeof(int));   /* each call's instance levels (parents precede children) */
  for (int l = 1; l <= n->nlv; l++) {
    top[l] = n->lv_parent[l] ? top[n->lv_parent[l]] : l;
    if (!n->lv_parent[l] || n->lv_bit[top[l]] != 4) continue;
    struct LinFresh *f = fx_get(n);
    if (f->dcap <= n->nlv) {
      int m = n->nlv * 2 + 64;
      f->dhead = realloc(f->dhead, (size_t)m * sizeof(int)); f->dnext = realloc(f->dnext, (size_t)m * sizeof(int));
      memset(f->dhead + f->dcap, 0, (size_t)(m - f->dcap) * sizeof(int)); memset(f->dnext + f->dcap, 0, (size_t)(m - f->dcap) * sizeof(int));
      f->dcap = m;
    }
    f->dnext[l] = f->dhead[top[l]]; f->dhead[top[l]] = l;
    if (n->lv_bit[l] == 6) {                         /* the end of a call's name (inst_name_call): pin it */
      int c = 0, a = n->lv_parent[l];
      for (; a && n->lv_bit[a] >= 128; a = n->lv_parent[a]) c = (c << 7) | (n->lv_bit[a] & 127);
      if (a && n->lv_bit[a] == 5 && c > 0 && c <= n->nlv) call_pin(n, c);
    }
    if (fx_set_of(n, (Scope)top[l], 0) < 0) {        /* a call with no fan left: free once its instances are */
      int k = fx_set_of(n, (Scope)top[l], 1);
      if (f->nwait == f->cwait) f->wait = realloc(f->wait, (size_t)(f->cwait = f->cwait ? f->cwait * 2 : 64) * sizeof(int));
      f->wait[f->nwait++] = k;
    }
  }
  free(top);
}

void net_sever(Net *n, Port p) {
  if (p.node < 0 || p.node >= n->nn) return;
  Port w = WIRE(n, p);
  dc_change(n, p); dc_change(n, w);
  WIRE(n, p) = NONE;
  if (w.node >= 0 && w.node < n->nn && !n->dead[w.node] && WIRE(n, w).node == p.node && WIRE(n, w).port == p.port) {
    WIRE(n, w) = NONE;
    int e = net_alloc(n, ERA, scope_nil()).node;
    net_link(n, (Port){e, 0}, w, 1);
  }
}

/* Erasure follows the FLOW of values.  Every wire carries a value from a producer's OUTPUT port to a
   consumer's INPUT port: LAM outputs its value (0) and its argument at the binder (1) and consumes its body
   (2); APP consumes its function (0) and argument (2) and outputs its result (1).  An eraser is a consumer
   that discards, so it may only ever sit on an OUTPUT; dropping a node erases the producers of its INPUTS
   and merely cuts its outputs (their consumers are live, and in a sharing graph may lie outside anything
   being discarded).  A fan's direction is not local, so a dropped fan erases nothing. */
static int is_input(int tag, int port) { return (tag == LAM && port == 2) || (tag == APP && port != 1); }
void net_drop(Net *n, int v) {
  if (v <= 0 || v >= n->nn || n->dead[v] == 2 || n->tag[v] == ROOT) return;
  n->dead[v] = 1;
  for (int p = 0; p < 3; p++) if (is_input(n->tag[v], p)) era_attach(n, WIRE(n, ((Port){v, p})), (Port){v, p}, 0);
  else if (n->fx) { Port c = WIRE(n, ((Port){v, p})); if (c.node > 0 && c.node < n->nn && !n->dead[c.node] && n->tag[c.node] == DUP) fx_dirty_fan(n, c.node); }
  node_free(n, v);
}

/* Publish the pending slots.  Only at the outermost, unpinned boundary: a nested reduce runs inside a
   wave whose snapshot still names this wave's indices, and a pinned readback walk holds ports. */
static void net_flush_free(Net *n) {
  if (reduce_depth > 1 || n->pins) return;
  fx_process(n);
  while (n->pend_top > 0) {
    int v = n->pend[--n->pend_top];
    n->tag[v] = ERA;
    n->wire[v * 3 + 1] = n->wire[v * 3 + 2] = NONE;
    n->wire[v * 3] = (Port){n->free_head, 0};
    n->free_head = v;
  }
}

/* Retire the two nodes a rule consumed.  Both are marked dead together (neither owns the other). */
static void retire(Net *n, int a, int b) {
  n->dead[a] = 1; n->dead[b] = 1;
  if (in_parallel) { ib_push(&t_fr[my_tid], a); ib_push(&t_fr[my_tid], b); return; }
  node_free(n, a); node_free(n, b);
}
void net_retire_pair(Net *n, int a, int b) { retire(n, a, b); }   /* (a device driver's rules: std/drivers/gpu.c) */

void net_link(Net *n, Port a, Port b, int enqueue) {
  if (a.node < 0 || b.node < 0) return;
  dc_change(n, a); dc_change(n, b);
  WIRE(n, a) = b; WIRE(n, b) = a;
  if (a.port == 0 && n->tag[a.node] == ERA) { era_note(n, a.node); return; }
  if (b.port == 0 && n->tag[b.node] == ERA) { era_note(n, b.node); return; }
  if (enqueue && a.port == 0 && b.port == 0 && n->tag[a.node] != ROOT && n->tag[b.node] != ROOT) {
    if (in_parallel) {
      int tid = my_tid;
      if (t_act[tid].top + 2 > t_act[tid].cap)
        t_act[tid].p = realloc(t_act[tid].p, (size_t)(t_act[tid].cap = t_act[tid].cap ? t_act[tid].cap * 2 : 256) * sizeof(Port));
      t_act[tid].p[t_act[tid].top++] = a; t_act[tid].p[t_act[tid].top++] = b;
      return;
    }
    act_push(n, a, b);
  }
}

/* The external boundary of an interacting pair.  Union the pair's six ports, {n1.0,n1.1,n1.2,n2.0,n2.1,
   n2.2} as 0..5, along every wire that stays inside the pair and along the rule's correspondence
   `ca[k]~cb[k]`; each class then presents the ports it leads to OUTSIDE the pair, and presents exactly
   two -- join them.  A class presenting none is a wire closed inside the pair (beta on `\x.x`) and needs
   nothing.  No case analysis at all, which is what the hand-written per-shape branches got wrong. */
static int pfind(int *u, int x) { while (u[x] != x) { u[x] = u[u[x]]; x = u[x]; } return x; }
static void punion(int *u, int a, int b) { a = pfind(u, a); b = pfind(u, b); if (a != b) u[b] = a; }
static void pair_boundary(Net *n, int n1, int n2, const int *ca, const int *cb, int ncor, int link, Port *tgt) {
  Port p[6]; int u[6];
  for (int i = 0; i < 6; i++) {
    p[i] = (Port){i < 3 ? n1 : n2, i % 3}; u[i] = i;
    if (tgt) tgt[i] = (Port){-1, 0};
  }
  for (int i = 0; i < 6; i++) {
    Port w = WIRE(n, p[i]);
    if (w.node == n1) punion(u, i, w.port);
    else if (w.node == n2) punion(u, i, 3 + w.port);
  }
  for (int k = 0; k < ncor; k++) punion(u, ca[k], cb[k]);
  for (int i = 0; i < 6; i++) {
    if (pfind(u, i) != i) continue;
    Port e[2]; int ne = 0, ix[2] = {-1, -1};
    for (int j = 0; j < 6; j++) {
      if (pfind(u, j) != i) continue;
      Port w = WIRE(n, p[j]);
      if (w.node == n1 || w.node == n2) continue;   /* the wire stays inside the pair */
      if (w.node < 0) continue;                     /* an UNCONNECTED port is not an outside end */
      if (ne < 2) { e[ne] = w; ix[ne] = j; }
      ne++;
    }
    /* ONE connected end: the class's other port was never wired -- an unused binder, which the compiler
       leaves unconnected -- so the value the class carries goes NOWHERE.  That is erasure, and
       disconnecting it is what erases: the subgraph it led to becomes unreachable and reclaimable.
       Counting the unconnected end as a real end (the old behaviour) made net_link a silent no-op,
       leaving the surviving end pointing at a node this rule had just killed: measured, 889 such wires on
       test/map.lin and 581 on sudoku, EVERY one a beta, and the whole of the collector's unsoundness. */
    if (ne == 1) {
      if (link) net_sever(n, e[0]);
      continue;
    }
    if (ne != 2) continue;                          /* closed inside, or not a two-ended class */
    /* Join them, with no case for the two ports belonging to one node.  Skipping that case (which this
       did, on the grounds that a fan two of whose ports meet is "already represented by that fan") left a
       port pointing at a node the rule had just killed: measured on `((\x (x x)) c2)`, which then read
       back as `_` -- a DISCARDED node, not a value -- where the general join reads back as a knot whose
       value applying it recovers.  It is also what the reference does: its beta is exactly the two
       linkings, with no case analysis at all. */
    if (tgt) { tgt[ix[0]] = e[1]; tgt[ix[1]] = e[0]; }
    if (link && ix[0] < ix[1]) net_link(n, e[0], e[1], 1);
  }
}

/* The 2x2 split both duplication rules perform: two copies of each interacting node, cross-connected
   so copy i of the first meets copy j of the second.  One description, so the two cannot drift. */
static void split2(Net *n, int t1, Scope s1a, Scope s1b,
                   int t2, Scope s2, int *m1, int *m2, int *d1, int *d2) {
  *m1 = net_alloc(n, t1, s1a).node; *m2 = net_alloc(n, t1, s1b).node;
  *d1 = net_alloc(n, t2, s2).node; *d2 = net_alloc(n, t2, s2).node;
  net_link(n, (Port){*d1, 1}, (Port){*m1, 1}, 0); net_link(n, (Port){*d1, 2}, (Port){*m2, 1}, 0);
  net_link(n, (Port){*d2, 1}, (Port){*m1, 2}, 0); net_link(n, (Port){*d2, 2}, (Port){*m2, 2}, 0);
}

/* Hand the pair's four auxiliaries to the four copies a duplication rule just made.  Each copy takes the
   place of one auxiliary -- UNLESS two are shorted to EACH OTHER (their class is closed inside the pair):
   there the two copies are joined to each other, since wiring one onto a port of a node the rule has
   already killed leaves a live node pointing at a discarded one, which readback reports as `_` (measured
   on a nested Y-knot: a DUP's aux2 wired to its partner's aux2, and the copy for it landed on the dead
   node's port). */
static void link_copies(Net *n, int n1, int n2, const Port *t, const int *cp) {
  int inside[4] = {0, 0, 0, 0};
  for (int k = 0; k < 4; k++) {
    int m = t[k].node == n1 ? (t[k].port == 1 ? 0 : 1)
          : t[k].node == n2 ? (t[k].port == 1 ? 2 : 3) : -1;
    if (m < 0 || m <= k || inside[k]) continue;
    inside[k] = inside[m] = 1;
    net_link(n, (Port){cp[k], 0}, (Port){cp[m], 0}, 1);
  }
  for (int k = 0; k < 4; k++) if (!inside[k]) net_link(n, (Port){cp[k], 0}, t[k], 1);
}

/* The reference's commutation labels: path = [gen] ++ path(node) ++ path(dup), i.e. `1 : sLam ++ sDup`. */
/* A commutation's copies are labelled INSIDE THE FAN: `[gen] ++ path(dup)`.  Concatenating the node's
   path too makes a level's depth the SUM of its parents' -- doubling per generation: measured path
   length 385 and 21.5 M `lv_intern` calls (72 % of a 20-step recursive countdown).  The generation bit
   still separates the two copies and the node's path adds nothing for well-nesting (see above). */
/* [gen] ++ path(b) depends on (gen, b) only, and it is built one step from its parent's:
   f(gen, 0) = intern(0, gen), f(gen, b) = intern(f(gen, up(b)), bit(b)).  Remembered per level (ids are
   append-only within a net), so a commutation costs one lookup instead of re-interning the whole path. */
static const Net *pf_net; static int *pf_memo[2], pf_cap, pf_nlv;
static void lvl_prefix_forget(const Net *n) { if (pf_net == n) pf_net = NULL; }   /* its trie is being replaced */
static int lvl_prefix_rec(Net *n, int gen, int b) {
  if (!b) return lv_intern(n, 0, gen);
  int *m = pf_memo[gen - 1];
  if (b < pf_cap && m[b]) return m[b];
  int r = lv_intern(n, lvl_prefix_rec(n, gen, lv_up(n, b)), n->lv_bit[b]);
  if (b < pf_cap) m[b] = r;
  return r;
}
static int lvl_prefix2(Net *n, int gen, Scope a, Scope b) {
  (void)a;
  if (pf_net != n || n->nlv < pf_nlv) {               /* another net, or a trie that was replaced */
    for (int g = 0; g < 2; g++) if (pf_memo[g]) memset(pf_memo[g], 0, (size_t)pf_cap * sizeof(int));
    pf_net = n;
  }
  pf_nlv = n->nlv;
  if (pf_cap <= n->nlv) {
    int c = n->nlv * 2 + 256;
    for (int g = 0; g < 2; g++) { pf_memo[g] = realloc(pf_memo[g], (size_t)c * sizeof(int));
                                  memset(pf_memo[g] + pf_cap, 0, (size_t)(c - pf_cap) * sizeof(int)); }
    pf_cap = c;
  }
  return lvl_prefix_rec(n, gen, (int)b);
}
/* The level a commutation gives copy `gen` (1 or 2) of a node a fan labelled `dup` passes: what a driver that
   copies a whole value at once (std/drivers/copy.c) gives its copies, so they carry the labels the rule's own
   copies would. */
Scope net_commute_scope(Net *n, int gen, Scope dup) { return (Scope)lvl_prefix2(n, gen, 0, dup); }
/* the four rules of the scope-gauge calculus; ERA is inert (era pairs are dropped) */
static int lin_trace = -1; static int64_t dump_at = -2; static const char *dump_path;   /* LIN_TRACE; LIN_DUMP_AT_STEP x LIN_DUMP_NET dumps mid-reduction */

/* Driver pipeline: sorted by priority (ascending); core waves fan out to each in priority order, each
   *claiming* the redexes it handles, so drivers compose.  A driver only ever pre-empts a redex class;
   every rule the core keeps (β, δ⋈δ, γ⋈δ, ε) is complete without one. */
int net_interact(Net *n, Port p1, Port p2) {
  int t1 = n->tag[p1.node], t2 = n->tag[p2.node];
  if (t1 > t2) { Port t = p1; p1 = p2; p2 = t; int u = t1; t1 = t2; t2 = u; }
  int n1 = p1.node, n2 = p2.node;
  if (lin_trace < 0) lin_trace = getenv("LIN_TRACE") != NULL;
  if (lin_trace)
    fprintf(stderr, "step %" PRId64 ": %d.%d x %d.%d\n", n->steps, t1, n1, t2, n2);
  if (dump_at == -2) { dump_at = getenv("LIN_DUMP_AT_STEP") ? atoll(getenv("LIN_DUMP_AT_STEP")) : -1; dump_path = getenv("LIN_DUMP_AT_PATH"); }
  if (dump_at >= 0 && n->steps == dump_at && dump_path) net_save_line(n, dump_path);

  if (t1 == LAM && t2 == APP) {
    const int cor_a[2] = {1, 2}, cor_b[2] = {5, 4};
    pair_boundary(n, n1, n2, cor_a, cor_b, 2, 1, NULL);
    retire(n, n1, n2);            /* AFTER the boundary: it reads both nodes' wires */
    return 1;
  }

  if (t1 == DUP && t2 == DUP) {
    if (!scope_eq(n, n->scope[n1], n->scope[n2])) {
      Scope sa = n->scope[n1], sb = n->scope[n2];
      Port t[4] = { WIRE(n, ((Port){n1, 1})), WIRE(n, ((Port){n1, 2})),
                    WIRE(n, ((Port){n2, 1})), WIRE(n, ((Port){n2, 2})) };
      int m1, m2, d1, d2;
      split2(n, DUP, sa, sa, DUP, sb, &m1, &m2, &d1, &d2);
      if (lv_is_call(n, sa) && inst_ok(n, sb)) dup_rescope(n, d1, inst_derive(n, sa, sb));        /* d1: n2's copy on n1's first (the call's) side */
      else if (lv_is_call(n, sb) && inst_ok(n, sa)) dup_rescope(n, m1, inst_derive(n, sb, sa));   /* m1: n1's copy on n2's first side */
      const int cp[4] = {d1, d2, m1, m2};
      link_copies(n, n1, n2, t, cp);
      retire(n, n1, n2);
      return 1;
    }
    const int cor_a[2] = {1, 2}, cor_b[2] = {4, 5};
    pair_boundary(n, n1, n2, cor_a, cor_b, 2, 1, NULL);
    retire(n, n1, n2);
    return 1;
  }

  if ((t1 == LAM || t1 == APP) && t2 == DUP) {
    Scope sn = n->scope[n1], sd = n->scope[n2];
    /* No side condition (as main.hs): copies are labelled INSIDE the fan, so they are well nested
       wherever the node sat.  Requiring it to be lexically inside (measured) stranded every ARGUMENT. */
    Port t[4] = { WIRE(n, ((Port){n1, 1})), WIRE(n, ((Port){n1, 2})),
                  WIRE(n, ((Port){n2, 1})), WIRE(n, ((Port){n2, 2})) };
    int m1, m2, d1, d2;
    split2(n, t1, lvl_prefix2(n, 1, sn, sd), lvl_prefix2(n, 2, sn, sd), DUP, sd, &m1, &m2, &d1, &d2);
    const int cp[4] = {d1, d2, m1, m2};
    link_copies(n, n1, n2, t, cp);
    retire(n, n1, n2);
    return 1;
  }
  return 0; /* era or stuck gauge pair: dropped, as in the reference */
}

typedef struct { Port p1, p2; } Pair;
/* Driver registration; the table is declared near the top of this file.  1 = accepted, 0 = refused. */
int lin_driver_add(LinDriver *d) {
  if (!d) return 0;
  if (d->magic != LIN_DRIVER_MAGIC || d->abi != LIN_DRIVER_ABI) {
    fprintf(stderr, "driver '%s': rejected (bad ABI magic 0x%x/abi %u, core wants %u)\n", DN(d), d->magic, d->abi, LIN_DRIVER_ABI);
    return 0;
  }
  /* What the plugin was BUILT with, both ways: `net_size` sizes the layout it reads, `size` says its struct
     reaches its own fields (the core WRITES `slot` in there); both grow by APPENDING (lin.h), so an older
     plugin reads what it knows.  A LARGER Net would name the wrong fields, and a `size` short of the hooks
     it registers means the field was never set -- measured: gpu.c, hooks ABSENT, driver reported ACTIVE. */
  if (d->net_size > (uint32_t)sizeof(Net) || d->size < (uint32_t)(offsetof(LinDriver, slot) + sizeof d->slot)) {
    fprintf(stderr, "driver '%s': rejected (net %u/%u, driver %u/needs %u) -- rebuild the plugin with `.size = sizeof(LinDriver)`\n", DN(d), d->net_size, (unsigned)sizeof(Net), d->size, (unsigned)(offsetof(LinDriver, slot) + sizeof d->slot));
    return 0;
  }
  /* What the plugin was built with, and what it cannot do without.  A `wants` bit the core does
     not know is refused: running a plugin without the capability it asked for is exactly the
     silent-misbehaviour class this check exists to prevent. */
  uint64_t unknown = d->wants & ~(uint64_t)LIN_WANT_ALL;
  if (unknown) { fprintf(stderr, "driver '%s': rejected (requires capability 0x%llx, core has 0x%x) -- rebuild plugin or core\n", DN(d), (unsigned long long)unknown, (unsigned)LIN_WANT_ALL); return 0; }
  if ((d->wants & LIN_WANT_STATE) && (!DRV_HAS(d, state_new) || !d->state_new)) goto missing;
  if ((d->wants & LIN_WANT_RECYCLE) && (!DRV_HAS(d, node_recycled) || !d->node_recycled)) goto missing;
  if ((d->wants & LIN_WANT_CARRY) && (!DRV_HAS(d, carry_save) || !d->carry_save)) goto missing;
  if ((d->wants & LIN_WANT_AOT) && (!DRV_HAS(d, aot) || !d->aot)) goto missing;
  if ((d->wants & LIN_WANT_VALUES) && (!DRV_HAS(d, val_box) || !d->val_box ||
                                       !DRV_HAS(d, val_unbox) || !d->val_unbox)) goto missing;
  if ((d->wants & LIN_WANT_READBACK) && (!DRV_HAS(d, read_value) || !d->read_value ||
                                         !DRV_HAS(d, print) || !d->print ||
                                         !DRV_HAS(d, run_io) || !d->run_io)) goto missing;
  /* A driver keeps one slot for the whole process (its state may already exist in live nets). */
  {
    int slot = -1;
    for (int i = 0; i < N_OF(dslot); i++) if (dslot[i] == d) { slot = i; break; }
    if (slot < 0) for (int i = 0; i < N_OF(dslot); i++) if (!dslot[i]) { slot = i; break; }
    if (slot < 0) { fprintf(stderr, "driver '%s': rejected (no free state slot; the net holds %d)\n", DN(d), N_OF(dslot)); return 0; }
    d->slot = slot; dslot[slot] = d;
    if (DRV_HAS(d, node_recycled) && d->node_recycled) any_recycle = 1;
    if (DRV_HAS(d, state_new) && d->state_new) any_state = 1;
  }
  /* already dispatching: registration is idempotent, because a plugin's constructor registers it
     when the .so is dlopen'd and `(set_driver "<its own name>")` would add it again -- leaving the
     same reducer to claim every wave twice. */
  for (int i = 0; i < ndrv; i++) if (drv[i] == d) return 1;
  if (ndrv >= drvcap) drv = realloc(drv, (size_t)(drvcap = drvcap ? drvcap * 2 : 8) * sizeof *drv);   /* as long as it has drivers */
  int i = ndrv;
  while (i > 0 && drv[i-1]->priority > d->priority) { drv[i] = drv[i-1]; i--; }
  drv[i] = d; ndrv++;
  return 1;
missing:
  fprintf(stderr, "driver '%s': rejected (wants 0x%llx, does not implement it: size %u)\n", DN(d), (unsigned long long)d->wants, d->size);
  return 0;
}
/* `(set_driver ...)`/`driver_clear` selects a *strategy*; pre-emptors are a reduction pre-pass that
   composes with whichever strategy is chosen, so clearing must not silently disable native folding.
   Compacting in place keeps the priority order intact.  Idempotent, because a plugin's constructor
   registers its driver when the .so is dlopen'd and `(set_driver "<its own name>")` would add it
   again, leaving the same reducer to claim every wave twice. */
void lin_driver_clear(void) {
  int w = 0;
  for (int i = 0; i < ndrv; i++)
    if (drv[i]->caps & (LIN_CAP_PREEMPT | LIN_CAP_PROVIDER)) drv[w++] = drv[i];
  ndrv = w;
}
static inline int demanded(const Net *n, Port p);
static inline int redex_live(Net *n, Port p1, Port p2);

/* ---- the claim protocol: a lease on STRUCTURE ------------------------------------------
   A claim is redexes plus the region's EXITS.  Validation is the whole of the core's part and it
   never interprets what a driver matched -- tags, ports and wiring only.  The safety rule is the
   exit rule: a redex is two mutually wired PRINCIPAL ports, so an auxiliary-only boundary cannot
   be crossed by one, and that is what makes a region safe to rewrite in isolation. */
static int claim_in_set(const LinClaim *c, int v) {
  for (int i = 0; i < c->nnodes; i++) if (c->nodes[i] == v) return 1;
  return 0;
}
static int claim_is_exit(const LinClaim *c, int node, int port) {
  for (int i = 0; i < c->nexits; i++)
    if (c->exits[i].node == node && c->exits[i].port == (unsigned)port) return 1;
  return 0;
}
/* Both ends of a redex inside the region: what exclusivity is decided on. */
static int claim_covers(const LinClaim *c, Port a, Port b) {
  return c->nnodes > 0 && claim_in_set(c, a.node) && claim_in_set(c, b.node);
}

int lin_claim_check(Net *n, LinClaim *c, char *why, int whysz) {
  c->nnodes = 0;
  if (c->npairs <= 0 || c->npairs > N_OF(c->pairs) / 2 || c->nexits > N_OF(c->exits)) {
    snprintf(why, (size_t)whysz, "claim shape out of range (%d pairs, %d exits)", c->npairs, c->nexits);
    return 0;
  }
  for (int i = 0; i < c->npairs; i++) {
    Port a = c->pairs[2 * i], b = c->pairs[2 * i + 1];
    if (!redex_live(n, a, b)) { snprintf(why, (size_t)whysz, "claimed pair %d is not a live redex", i); return 0; }
  }
  /* An exit at an auxiliary port cannot be crossed by a redex (which needs two principals). */
  if (c->flags & LIN_CLAIM_REGION)
    for (int i = 0; i < c->nexits; i++) {
      Port e = c->exits[i];
      if (e.port == 0) { snprintf(why, (size_t)whysz, "exit %d is at a principal port", i); return 0; }
      if (!NAT_IN(n, e.node) || n->dead[e.node]) { snprintf(why, (size_t)whysz, "exit %d is not live", i); return 0; }
    }
  /* Without LIN_CLAIM_REGION the claim is just its pairs -- a driver that has not enumerated its
     exits has not defined a region.  With it, the region is the closure stopping at the exits, and
     the exits must be exactly its frontier: what the driver owns is a walk, not a promise. */
  if (!(c->flags & LIN_CLAIM_REGION)) {
    if (c->nexits) { snprintf(why, (size_t)whysz, "exits declared without LIN_CLAIM_REGION"); return 0; }
    for (int i = 0; i < c->npairs; i++)
      for (int k = 0; k < 2; k++) {
        int v = c->pairs[2 * i + k].node;
        if (claim_in_set(c, v)) continue;
        if (c->nnodes >= N_OF(c->nodes)) { snprintf(why, (size_t)whysz, "claim too large"); return 0; }
        c->nodes[c->nnodes++] = v;
      }
    return 1;
  }
  for (int i = 0; i < c->npairs; i++)
    for (int k = 0; k < 2; k++) {
      int v = c->pairs[2 * i + k].node;
      if (claim_in_set(c, v)) continue;
      if (c->nnodes >= N_OF(c->nodes)) { snprintf(why, (size_t)whysz, "region exceeds %d nodes", N_OF(c->nodes)); return 0; }
      c->nodes[c->nnodes++] = v;
    }
  for (int qi = 0; qi < c->nnodes; qi++) {
    int u = c->nodes[qi];
    for (int p = 0; p < 3; p++) {
      if (claim_is_exit(c, u, p)) continue;
      Port w = WIRE(n, ((Port){u, p}));
      if (!NAT_IN(n, w.node) || n->dead[w.node]) continue;
      if (claim_in_set(c, w.node)) continue;
      if (c->nnodes >= N_OF(c->nodes)) { snprintf(why, (size_t)whysz, "region exceeds %d nodes", N_OF(c->nodes)); return 0; }
      c->nodes[c->nnodes++] = w.node;
    }
  }
  for (int i = 0; i < c->nexits; i++) {
    Port e = c->exits[i];
    if (!claim_in_set(c, e.node)) { snprintf(why, (size_t)whysz, "exit %d is outside the region", i); return 0; }
    Port w = WIRE(n, e);
    if (NAT_IN(n, w.node) && !n->dead[w.node] && claim_in_set(c, w.node)) {
      snprintf(why, (size_t)whysz, "exit %d is internal: it does not leave the region", i);
      return 0;
    }
  }
  return 1;
}

int lin_demanded(const Net *n, Port p) { return demanded((Net *)n, p); }

/* Lazy: a driver may be registered after the net exists (the prelude loads plugins). */
void *lin_driver_state(Net *n, LinDriver *d) {
  if (!n || !d || d->slot < 0 || d->slot >= N_OF(n->drv)) return NULL;
  if (!n->drv[d->slot] && DRV_HAS(d, state_new) && d->state_new) {
    n->drv[d->slot] = d->state_new(n);
  }
  return n->drv[d->slot];
}

/* The core knows the DOMAIN (the registry declares its carriers, since a box is net structure) and
   nothing else: not the encoding, not the table, not the arithmetic. */
static LinDriver *domain_provider(int domain) {
  if (domain < 0 || domain >= 64) return NULL;
  for (int i = 0; i < ndrv; i++) {
    LinDriver *d = drv[i];
    if (!DRV_HAS(d, val_box) || !d->val_box) continue;
    if ((d->domains >> domain) & 1u) return d;
  }
  return NULL;
}

Port net_box_value(Net *n, int domain, const Val *v) {
  LinDriver *d = domain_provider(domain);
  if (!d) return NONE;
  return d->val_box(n, lin_driver_state(n, d), v);
}

int net_unbox_value(Net *n, int domain, Port p, Val *v) {
  LinDriver *d = domain_provider(domain);
  if (!d) return 0;
  return d->val_unbox(n, lin_driver_state(n, d), p, v);
}

/* ---- artifact sections: one opaque blob per driver, tagged with its NAME.  Nothing here knows
   what a blob means, and a section whose driver is absent is loaded on demand: an artifact is
   self-describing, which is what let the float table leave the core safely. */
static LinDriver *driver_by_name(const char *name) {
  for (int i = 0; i < N_OF(dslot); i++)
    if (dslot[i] && dslot[i]->name && !strcmp(dslot[i]->name, name)) return dslot[i];
  return NULL;
}

/* Is this driver's PRESENCE part of what the net means?  One that supplies SEMANTICS -- a fold
   pre-emptor, the scalar table behind it, a value domain's storage -- is not an accelerator: with it
   gone the same net is a different program (measured: a runtime `getenv` fold only `arith` can take).
   The caps `lin_driver_clear` refuses to drop; a PURE STRATEGY (e.g. gpu) is NOT carried: a container
   runs prelude-free, so naming one would bake the host's choice in. */
static int carries_presence(const LinDriver *d) {
  return (d->caps & (LIN_CAP_PREEMPT | LIN_CAP_PROVIDER | LIN_CAP_NATIVE_NUM)) != 0;
}

void lin_driver_carry_write(Net *n, FILE *f) {
  struct { LinDriver *d; void *blob; size_t len; } sec[N_OF(((Net *)0)->drv)];
  uint32_t count = 0;
  for (int i = 0; i < N_OF(dslot); i++) {
    LinDriver *d = dslot[i];
    if (!d) continue;
    /* Storage may be process-wide rather than per net (the float table must be), so a section
       depends on the driver having something to carry, not on this net having state.  Its NAME is
       written either way: a section is the driver's PRESENCE as much as its payload, and the reader
       needs nothing more than the name to dlopen whoever supplied it (net_load_line). */
    void *blob = NULL; size_t len = 0;
    int state = DRV_HAS(d, carry_save) && d->carry_save;
    if (state && !d->carry_save(n, n->drv[i], &blob, &len)) { state = 0; blob = NULL; len = 0; }
    if (!state && !carries_presence(d)) continue;   /* a pure strategy with nothing to carry: not ours */
    sec[count].d = d; sec[count].blob = blob; sec[count].len = len;
    count++;
  }
  fwrite(&count, sizeof count, 1, f);
  for (uint32_t k = 0; k < count; k++) {
    size_t nlen = strlen(sec[k].d->name);
    if (nlen > UINT8_MAX) { fprintf(stderr, "driver '%s': section name longer than the format's one-byte length\n", sec[k].d->name); free(sec[k].blob); continue; }
    uint8_t nl = (uint8_t)nlen;
    uint32_t l32 = (uint32_t)sec[k].len;
    fwrite(&nl, 1, 1, f);
    fwrite(sec[k].d->name, 1, nl, f);
    fwrite(&l32, sizeof l32, 1, f);
    if (l32) fwrite(sec[k].blob, 1, l32, f);
    free(sec[k].blob);
  }
}

void lin_driver_carry_read(Net *n, FILE *f, uint32_t count) {
  for (uint32_t k = 0; k < count; k++) {
    uint8_t nl = 0;
    char name[UINT8_MAX + 2] = {0};
    uint32_t l32 = 0;
    if (fread(&nl, 1, 1, f) != 1) return;   /* the name's length is one byte, so this is the format's own bound */
    if (fread(name, 1, nl, f) != nl) return;
    name[nl] = 0;
    if (fread(&l32, sizeof l32, 1, f) != 1) return;
    char *blob = malloc(l32 ? l32 : 1);
    if (!blob || (l32 && fread(blob, 1, l32, f) != (size_t)l32)) { free(blob); return; }
    LinDriver *d = driver_by_name(name);
    if (!d) { lin_driver_load(name); d = driver_by_name(name); }   /* the section names its author */
    if (d && DRV_HAS(d, carry_load) && d->carry_load)
      d->carry_load(n, lin_driver_state(n, d), blob, l32);
    free(blob);   /* an unknown section is skipped: an artifact from a newer build still runs */
  }
}

/* A v4 artifact carried the float table inline, before sections existed.  The core knows only that
   v4 meant the DT_FLOAT domain; whoever provides it decides the layout. */
int lin_driver_carry_legacy(Net *n, int domain, const void *blob, size_t len) {
  LinDriver *d = domain_provider(domain);
  if (!d || !DRV_HAS(d, carry_load) || !d->carry_load) return 0;
  return d->carry_load(n, lin_driver_state(n, d), blob, len);
}

/* the active *strategy* (never a pre-emptor or a provider), so `(get_driver)` still reports cpu/simd/gpu */
LinDriver *lin_get_driver(void) {
  for (int i = ndrv - 1; i >= 0; i--)
    if (!(drv[i]->caps & (LIN_CAP_PREEMPT | LIN_CAP_PROVIDER))) return drv[i];
  return NULL;
}

/* Does `d` provide `want`?  Answered from the HOOK the want names -- never from the driver's name --
   which is what keeps a capability replaceable: any driver that implements it is a candidate. */
static int provides(const LinDriver *d, uint64_t want) {
  switch (want) {
  case LIN_WANT_STATE:    return DRV_HAS(d, state_new) && d->state_new;
  case LIN_WANT_RECYCLE:  return DRV_HAS(d, node_recycled) && d->node_recycled;
  case LIN_WANT_CARRY:    return DRV_HAS(d, carry_save) && d->carry_save;
  case LIN_WANT_VALUES:   return DRV_HAS(d, val_box) && d->val_box;
  case LIN_WANT_MATCH:    return DRV_HAS(d, match) && d->match;
  case LIN_WANT_HELD:     return DRV_HAS(d, revalidate) && d->revalidate;
  case LIN_WANT_READBACK: return DRV_HAS(d, print) && d->print && DRV_HAS(d, run_io) && d->run_io;
  default: return 0;
  }
}

LinDriver *lin_driver_wanting(uint64_t want) {
  for (int i = 0; i < ndrv; i++) if (provides(drv[i], want)) return drv[i];
  return NULL;
}

/* The AOT pass point.  The core OFFERS and the driver OWNS: `drv[]` is in priority order, so the
   passes run in it and each sees what the ones before it wrote -- the arbitration the runtime uses.
   LIN_NO_PASS skips every pass, which is what makes each optional: a skipped pass leaves a VALID net,
   and the interpreter path never runs one at all. */
int lin_driver_aot(Net *n, const Term *t, const Scheme *sch) {
  if (!n || !t || getenv("LIN_NO_PASS")) return 0;
  int ran = 0;
  for (int i = 0; i < ndrv; i++)
    if (DRV_HAS(drv[i], aot) && drv[i]->aot && (drv[i]->wants & LIN_WANT_AOT)) {
      drv[i]->aot(n, lin_driver_state(n, drv[i]), t, sch, lin_node_of, NULL); ran++;
    }
  return ran;
}

/* ---------------- needed order ----------------
   A redex is reduced only when the value the caller observes needs it: `net_mark_demand` walks from the demand
   roots (ROOT plus every port lin_demand/net_force registered) along the paths a weak head normal form of
   those ports runs through: APP 1->0 and 2->its wire; DUP 1/2->0; LAM/APP/DUP port 0 stops unless a principal
   faces it (that facing pair is the redex).  No rule changes: a pair off the demand path stays queued in
   `act`, which is what makes a cycle reduce when the recursive call is demanded. */
/* `v` just became marked: if the pair it is queued in has its other end marked too, this wave demands it -- emit
   it out of `act`.  MUST be queued: the walk reaches thunk interiors, where firing a never-enqueued pair unrolls a knot. */
static void dem_put(Net *n, int v) {
  int i = n->act_of[v];
  if (i < 0 || n->dem[n->act[i + (n->act[i].node == v)].node] != n->dem_stamp) return;
  if (n->dem_cnt + 2 > n->dem_cap) n->dem_out = realloc(n->dem_out, (size_t)(n->dem_cap = n->dem_cap ? n->dem_cap * 2 : 256) * sizeof(Port));
  n->dem_out[n->dem_cnt++] = n->act[i]; n->dem_out[n->dem_cnt++] = n->act[i+1]; act_drop(n, v);
}

/* THE RESUMABLE WALK.  Under needed order a wave usually fires ONE pair, at the tip of the spine, and a rule
   rewrites only that pair and the wires of its neighbours -- so everything the walk crossed above the tip is
   unchanged, and walking it again from the root every wave made each step cost the spine's depth (measured:
   55% of a recursive fib).  The walk remembers the last arrival above the redex; the next wave resumes there,
   with the same stamp, so the marks above stay valid.  Only when the previous wave was exactly that: one base
   pair, no driver claim/slice, no nested reduce, ROOT the only demand root (`res_net` is cleared otherwise). */
static const Net *res_net; static Port res_at;
/* A FORCE WALKS ITS OWN ROOT.  net_force(p) exists to bring p to a value, and forces nest -- a fold reading
   an operand forces it, that reduction meets another fold, which forces again -- so a walk from EVERY root on
   every wave re-walked each enclosing force's spine for nothing (measured: 20 roots deep on a binary tree, 59M
   of 63M walk steps, 200 per interaction fired).  Inside a force only its root is walked: everything fired is
   still needed (it is needed by p, which is needed), and what the enclosing demands want waits until the
   force returns -- which is when they would see it anyway.  No force: the top-level reduction, ROOT and all roots.
   The force's root is named by its PORT, not its index: a node freed mid-reduction drops its root entries and
   the array closes up, so an index goes stale -- and a stale one past the end fell back to walking every root,
   which made each wave of a force cost the depth of the forces around it (measured: a lazy fold over 2000
   cells, 878k steps in 32 s, quadratic).  It is found from the top: inner forces' roots are gone when it runs. */
static const Net *floor_net; static Port floor_port;
static int64_t walk_steps;   /* demand-walk steps, for LIN_WAVE_STATS (`walked=`): what test/net_walk.sh holds down */
static void net_mark_demand(Net *n) {
  int first = -1;
  if (floor_net == n) {
    if (n->rootn[floor_port.node])   /* (no root names the node: consumed, known without a search) */
      for (int i = n->nroot - 1; i >= 0; i--) if (n->root[i].node == floor_port.node && n->root[i].port == floor_port.port) { first = i; break; }
    if (first < 0) { res_net = NULL; n->dem_cnt = 0; ++n->dem_stamp; if (!n->dem_stamp) n->dem_stamp = 1; return; }   /* its node was consumed: the value moved on, and the reader that forced it follows the wire (net_force_val) */
  }
  int resume = res_net == n && n->nroot == first + 1 && NAT_IN(n, res_at.node) && !n->dead[res_at.node];
  res_net = NULL;
  unsigned int stamp;
  if (resume) { stamp = n->dem_stamp; n->vport[res_at.node] &= (unsigned char)~(1u << res_at.port); }
  else { stamp = ++n->dem_stamp; if (!stamp) { for (int i = 0; i < n->cap; i++) n->dem[i] = 0; stamp = n->dem_stamp = 1; } }
  n->dem_cnt = 0;
  /* One walk per root, ROOT first: the walk below never pushes, so the seeds need no stack. */
  for (int r = first; r < n->nroot; r++) {
    Port p = r == first && resume ? res_at : r < 0 ? (Port){0, 0} : n->root[r];
    Port arr[3] = {NONE, NONE, NONE};   /* the last arrivals: the resume point is the newest outside the redex */
    for (;;) {
      int u = p.node;
      if (u < 0 || u >= n->nn || n->dead[u]) break;
      walk_steps++;
      if (r == first) { arr[2] = arr[1]; arr[1] = arr[0]; arr[0] = p; }
      /* Visited PER PORT, not per node: an APP reached at its result and at its argument continues
         differently, so a node-level mark would cut the second path off and leave the redexes it
         leads to permanently un-demanded (measured: a Y-knot that stops reducing at depth 4). */
      unsigned char bit = (unsigned char)(1u << p.port);
      if (n->dem[u] == stamp) { if (n->vport[u] & bit) break; n->vport[u] |= bit; }
      /* dem_put's own first test is `act_of[u] < 0`: hoisting it here skips 99.86M of 99.95M calls on map.lin */
      else { n->dem[u] = stamp; n->vport[u] = bit; if (n->act_of[u] >= 0) dem_put(n, u); }
      int t = n->tag[u];
      if (t == ROOT) { p = WIRE(n, p); continue; }
      if (t == ERA) break;
      if (t == LAM && p.port != 0) break;               /* binder / body: a thunk until applied */
      if (t == APP && p.port != 0) { p = WIRE(n, ((Port){u, 0})); continue; }  /* result -> function */
      if (t == DUP && p.port != 0) {                     /* aux -> sharing point, a stretch of fans at once (net_descend):
                                                            no fan entered at a copy port is in a queued pair, and a later
                                                            walk reaching one descends to the same, marked, arrival */
        Port d = net_descend(n, p, NULL);
        p = at_copy(n, d) ? WIRE(n, ((Port){u, 0})) : d;
        continue;
      }
      /* At a principal port: WHNF if nothing faces it, a redex pair if a principal does.  Marking
         the facing node is enough -- the wave fires the pair, and the next walk continues past it. */
      Port q = WIRE(n, p);
      if (q.node >= 0 && q.node < n->nn && q.port == 0 && !n->dead[q.node]) {
        int qt = n->tag[q.node];
        if ((t == LAM && (qt == APP || qt == DUP)) || (t != LAM && (qt == LAM || qt == DUP))) {
          if (n->dem[q.node] != stamp) { n->vport[q.node] = 0; if (n->act_of[q.node] >= 0) dem_put(n, q.node); }
          n->dem[q.node] = stamp;
          if (r == first) {                                /* the walk's tip: remember where to resume */
            Port a = arr[1].node == q.node ? arr[2] : arr[1];
            if (a.node > 0 && a.node != u && a.node != q.node) { res_net = n; res_at = a; }
          }
        }
      }
      break;
    }
  }
}

static inline int demanded(const Net *n, Port p) {
  return p.node >= 0 && p.node < n->nn && n->dem[p.node] == n->dem_stamp;
}

/* Is `p` a bare, unreducible lambda -- a value already?  This is the ONE cheap case, and it is the
   common one: readback forces once per port it prints, and most ports of a reduced value ARE such
   lambdas.  Anything else gets a real (wave-wide) reduction: guessing "already in WHNF" more
   aggressively than this is what silently skipped the reductions readback needed. */
static int port_whnf(Net *n, Port p) {
  if (p.node < 0 || p.node >= n->nn || n->dead[p.node]) return 1;
  if (n->tag[p.node] != LAM || p.port != 0) return 0;   /* not a bare lambda: let the reducer decide */
  Port q = WIRE(n, p);
  return !(q.node >= 0 && q.node < n->nn && q.port == 0 && !n->dead[q.node] &&
           (n->tag[q.node] == APP || n->tag[q.node] == DUP));
}

/* Would the demand walk from p reach a redex?  The walk's own rules (net_mark_demand), followed without marking:
   a force whose port reaches none has nothing to do, and skipping the reducer's whole wave machinery for it is
   what makes reading a value cheap (readers force every layer they read). */
static int walk_reaches_redex(Net *n, Port p) {
  for (int i = 0; i < n->nn; i++) {
    int u = p.node;
    if (u < 0 || u >= n->nn || n->dead[u]) return 0;
    int t = n->tag[u];
    if (t == ROOT) { p = WIRE(n, p); continue; }
    if (t == ERA) return 1;                          /* (the walk marks it, and a queued pair of marked ends fires) */
    if (t == LAM && p.port != 0) return 0;
    if (t == DUP && p.port != 0) { Port d = net_descend(n, p, NULL); p = at_copy(n, d) ? WIRE(n, ((Port){u, 0})) : d; continue; }   /* (as the walk) */
    if (t == APP && p.port != 0) { p = WIRE(n, ((Port){u, 0})); continue; }
    Port q = WIRE(n, p);
    if (q.node < 0 || q.node >= n->nn || q.port != 0 || n->dead[q.node]) return 0;
    int qt = n->tag[q.node];
    /* any interacting pair at the tip (conservative: the walk also fires a queued pair whose ends it passed) */
    return !((t == LAM && qt == LAM) || (t == APP && qt == APP) || (t == ROOT || qt == ROOT));
  }
  return 1;                                          /* (a cycle the walk cannot settle: let the reducer decide) */
}

int64_t net_force(Net *n, Port p) {
  if (p.node < 0 || p.node >= n->nn || n->dead[p.node] || port_whnf(n, p)) return n->steps;
  /* (only for a port that is not a root already: forcing an existing root walks every demand, as before) */
  { int is_root = 0; if (n->rootn[p.node]) for (int i = 0; i < n->nroot; i++) if (n->root[i].node == p.node && n->root[i].port == p.port) { is_root = 1; break; }
    if (!is_root && !walk_reaches_redex(n, p)) {
      res_net = NULL;
      if (reduce_depth) nested_reduce = 1;          /* what a force inside a wave means for reclaiming (net_reduce) */
      return n->steps;
    } }   /* (a force is where an outside
       rewrite -- a driver reading, then folding -- invalidates the walk's resume point, as the reducer itself does) */
  int save = n->nroot;
  lin_demand(n, p);
  const Net *sfn = floor_net; Port sfp = floor_port;
  if (n->nroot > save) { floor_net = n; floor_port = p; }   /* (an existing root: walk as before) */
  int64_t s = net_reduce(n, n->steps + (1L << 22));
  floor_net = sfn; floor_port = sfp;
  /* Only ever TRUNCATE.  A reduction here can reclaim, which rewrites the root array and can drop
     the root this call added; restoring the old COUNT would then claim entries that no longer name
     anything, and the next demand walk would seed itself from stale indices. */
  if (n->nroot > save) roots_truncate(n, save);
  return s;
}

/* Is (p1,p2) still one live redex?  Both ends alive and still wired principal-to-principal: an earlier
   interaction in the same wave can invalidate a later pair. */
static inline int redex_live(Net *n, Port p1, Port p2) {
  if (p1.node < 0 || p2.node < 0 || p1.node >= n->nn || p2.node >= n->nn || p1.port || p2.port) return 0;
  if (n->dead[p1.node] || n->dead[p2.node]) return 0;
  return WIRE(n, p1).node == p2.node && WIRE(n, p1).port == p2.port &&
         WIRE(n, p2).node == p1.node && WIRE(n, p2).port == p1.port;
}

/* Frontier scratch: grown, never freed per wave (a driver may hold a wave for a long time). */
static Pair *inter, *bound;
static int fw_cap;

/* A PERSISTENT pool for the wave's vetted-disjoint pairs: the footprint test still picks mutually disjoint
   pairs, so no two workers touch a node -- it IS the node claim.  Started only when a wave passes the gate. */
static pthread_t *wpool; static int wpool_n;
static Pair *wq; static int wq_cap; static Net *wq_net;
static atomic_int wq_n, wq_tail, wq_done, wq_changed, wq_gen;

/* GRAIN, DERIVED: one slice per consumer, oversubscribed so an early finisher can steal; a batch
   shorter than the consumers drains pair by pair, which the atomic tail costs anyway. */
static int wq_grain(int n_int) { int g = n_int / ((wpool_n + 1) * 2); return g > 0 ? g : 1; }
static int wq_drain(Net *n, int chunk) {
  int changed = 0, n_int = atomic_load_explicit(&wq_n, memory_order_relaxed);
  for (;;) {
    int idx = atomic_fetch_add_explicit(&wq_tail, chunk, memory_order_relaxed);
    if (idx >= n_int) break;
    int end = idx + chunk < n_int ? idx + chunk : n_int;
    for (int i = idx; i < end; i++)
      if (redex_live(n, wq[i].p1, wq[i].p2) && net_interact(n, wq[i].p1, wq[i].p2)) changed++;
    atomic_fetch_add_explicit(&wq_done, end - idx, memory_order_release);
  }
  return changed;
}

static void *wave_worker(void *arg) {
  my_tid = (int)(intptr_t)arg;
  int seen = 0;
  for (;;) {
    if (atomic_load_explicit(&wq_gen, memory_order_acquire) == seen) {
      /* The published batch's own length is the spin budget: a big batch keeps the worker hot. */
      for (int r = 0, spin = atomic_load_explicit(&wq_n, memory_order_relaxed); r < spin; r++) {
        LIN_PAUSE(); if (atomic_load_explicit(&wq_gen, memory_order_acquire) != seen) break; }
      if (atomic_load_explicit(&wq_gen, memory_order_acquire) == seen) sched_yield();
      continue;
    }
    seen = atomic_load_explicit(&wq_gen, memory_order_acquire);
    int n_int = atomic_load_explicit(&wq_n, memory_order_relaxed), chunk = wq_grain(n_int);
    int c = wq_drain(wq_net, chunk);
    if (c) atomic_fetch_add_explicit(&wq_changed, c, memory_order_relaxed);
  }
  return NULL;
}
static void wave_pool_start(int want) {
  if (wpool_n || want < 2) return;
  wpool_n = want - 1; ensure_tact(); wpool = calloc((size_t)wpool_n, sizeof *wpool);
  for (int i = 0; i < wpool_n; i++) pthread_create(&wpool[i], NULL, wave_worker, (void *)(intptr_t)(i + 1));
}
static int lin_wstats = -1; static int64_t wv_waves, wv_fired, wv_max, wv_batch, wv_par, wv_width, wv_walked;
static void wv_report(void) {
  wv_walked = walk_steps;
  fprintf(stderr, "[wave] waves=%" PRId64 " fired=%" PRId64 " max=%" PRId64 " par_batches=%" PRId64 " par_pairs=%" PRId64 " width=%" PRId64 " walked=%" PRId64 " descended=%" PRId64 "\n", wv_waves, wv_fired, wv_max, wv_batch, wv_par, wv_width, wv_walked, dc_walked);
}

static int *fw_tkey; static unsigned *fw_tgen; static int fw_tcap; static unsigned fw_gen;
static void fw_reset(int entries) {
  int need = 8; while (need < entries * 8) need *= 2;
  if (need > fw_tcap) {
    fw_tcap = need; fw_tkey = realloc(fw_tkey, (size_t)need * sizeof(int));
    fw_tgen = realloc(fw_tgen, (size_t)need * sizeof(unsigned));
    memset(fw_tgen, 0, (size_t)need * sizeof(unsigned)); fw_gen = 1;
  }
  if (++fw_gen == 0) { memset(fw_tgen, 0, (size_t)fw_tcap * sizeof(unsigned)); fw_gen = 1; }
}
static int fw_has(int v) {
  unsigned h = ((unsigned)v * 2654435761u) & (unsigned)(fw_tcap - 1);
  while (fw_tgen[h] == fw_gen) { if (fw_tkey[h] == v) return 1; h = (h + 1) & (unsigned)(fw_tcap - 1); }
  return 0;
}
static void fw_put(int v) {
  unsigned h = ((unsigned)v * 2654435761u) & (unsigned)(fw_tcap - 1);
  while (fw_tgen[h] == fw_gen) { if (fw_tkey[h] == v) return; h = (h + 1) & (unsigned)(fw_tcap - 1); }
  fw_tgen[h] = fw_gen; fw_tkey[h] = v;
}

static int pair_nb(const Net *n, Port p1, Port p2, int *o) {
  int m = 0; o[m++] = p1.node; o[m++] = p2.node;
  for (int k = 1; k <= 2; k++) { Port w = WIRE(n, ((Port){p1.node, k})); if (NAT_IN(n, w.node)) o[m++] = w.node; }
  for (int k = 1; k <= 2; k++) { Port w = WIRE(n, ((Port){p2.node, k})); if (NAT_IN(n, w.node)) o[m++] = w.node; }
  return m;
}

void lin_reduce_wave_parallel(Net *n, Port *curr, int wave_cnt, int *changed) {
  ensure_tact();
  int want = wave_threads();
  int nth = wpool_n ? wpool_n + 1 : want, np = wave_cnt / 2;

  if (nth > 1 && np >= 4 * nth) {
    wave_pool_start(want); nth = wpool_n ? wpool_n + 1 : nth;
    if (np > fw_cap) {
      fw_cap = np; inter = realloc(inter, (size_t)np * sizeof(Pair)); bound = realloc(bound, (size_t)np * sizeof(Pair));
    }
    fw_reset(np * 6);            /* <= 0.75 full: at most six ids a pair */
    int n_int = 0, n_bnd = 0;
    for (int i = 0; i < wave_cnt; i += 2) {
      Port p1 = curr[i], p2 = curr[i + 1];
      if (!redex_live(n, p1, p2)) continue;
      /* gamma-delta allocates level ids, and interning writes the net's shared trie, so those pairs
         run in the serial phase; the rest of the batch stays parallel. */
      int ok = (n->tag[p1.node] == DUP) == (n->tag[p2.node] == DUP);
      int nodes[6], m = 0;
      if (ok) {
        m = pair_nb(n, p1, p2, nodes);
        for (int k = 0; k < m && ok; k++) if (fw_has(nodes[k])) ok = 0;
      }
      if (ok && n->tag[p1.node] == DUP && (lv_is_call(n, n->scope[p1.node]) || lv_is_call(n, n->scope[p2.node]))) ok = 0;   /* (may intern an instance's label: serial) */
      if (!ok) { bound[n_bnd++] = (Pair){p1, p2}; continue; }
      for (int k = 0; k < m; k++) fw_put(nodes[k]);
      inter[n_int++] = (Pair){p1, p2};
    }
    if (n_int > 0) {
      net_ensure_cap(n, n->nn + n_int * 4);
      in_parallel = 1; int batch_changed = 0;
      /* Disjoint pairs: any schedule is correct -- publish, take the next index (caller included), drain. */
      if (n_int > wq_cap) { wq_cap = n_int; wq = realloc(wq, (size_t)wq_cap * sizeof *wq); }
      memcpy(wq, inter, (size_t)n_int * sizeof *wq);
      wq_net = n; atomic_store_explicit(&wq_n, n_int, memory_order_relaxed);
      atomic_store_explicit(&wq_changed, 0, memory_order_relaxed); atomic_store_explicit(&wq_done, 0, memory_order_relaxed);
      atomic_store_explicit(&wq_tail, 0, memory_order_relaxed);
      atomic_fetch_add_explicit(&wq_gen, 1, memory_order_release);
      int chunk = wq_grain(n_int);
      batch_changed = wq_drain(n, chunk);
      for (int spin = 0; atomic_load_explicit(&wq_done, memory_order_acquire) < n_int; spin++) {
        if (spin < wpool_n + 1) LIN_PAUSE(); else { sched_yield(); spin = 0; }
      }
      in_parallel = 0; n->steps += n_int; *changed += batch_changed + atomic_load_explicit(&wq_changed, memory_order_relaxed);
      for (int t = 0; t < nth; t++) {
        for (int j = 0; j < t_act[t].top; j += 2) act_push(n, t_act[t].p[j], t_act[t].p[j + 1]);
        t_act[t].top = 0;
        for (int j = 0; j < t_fr[t].top; j++) node_free(n, t_fr[t].v[j]);
        for (int j = 0; j < t_er[t].top; j++) era_note(n, t_er[t].v[j]);
        for (int j = 0; j < t_fx[t].top; j++) fx_note(n, t_fx[t].v[j]);
        t_fr[t].top = t_er[t].top = t_fx[t].top = 0;
      }
      if (lin_wstats) { wv_batch++; wv_par += n_int; }
    }
    for (int i = 0; i < n_bnd; i++) {
      Port p1 = bound[i].p1, p2 = bound[i].p2;
      if (redex_live(n, p1, p2)) { if (net_interact(n, p1, p2)) *changed += 1; else if (!n->dead[p1.node] && !n->dead[p2.node]) act_push(n, p1, p2); n->steps++; }
    }
    return;
  }
  for (int i = 0; i < wave_cnt; i += 2) {
    Port p1 = curr[i], p2 = curr[i + 1];
    if (!redex_live(n, p1, p2)) continue;
    if (net_interact(n, p1, p2)) *changed += 1;
    else if (!n->dead[p1.node] && !n->dead[p2.node]) act_push(n, p1, p2);   /* a rule that declined leaves the pair queued: it is a redex that cannot fire YET, not one to discard */
    n->steps++;
  }
}

/* The wave's pairs: the demanded ones `net_mark_demand` emitted and took out of `act`, not a scan of the queue. */
int wave_snapshot(Net *n, Port **out, int *cap) {
  int cnt = n->dem_cnt;
  if (cnt > *cap) { if (*out) free(*out); *out = malloc((size_t)(*cap = cnt) * sizeof(Port)); }
  memcpy(*out, n->dem_out, (size_t)cnt * sizeof(Port));
  return cnt;
}

static int64_t net_reduce_body(Net *n, int64_t limit);

/* PARTNERS THAT MEET are cancelled at once, demanded or not.  Two fans of one label, principal to principal, can
   only annihilate: nothing else can reach either first, so when it is done changes no result, and it allocates
   nothing, so it cannot unroll a definition the way firing a copy out of turn would.  Left to demand it was a
   leak: a value a recursion passes along unread gathered one fan per call above such a pair, and the duplications
   those fans belong to were never retired (measured: `(loop (sub n 1) f)` kept 185 nodes a step, now none). */
static void ann_drain(Net *n) {
  if (in_parallel || n->pins) return;   /* (a pinned reader holds ports into the net: as era_drain) */
  while (n->ann_top > 0) {
    int v = n->ann[--n->ann_top], i = v < n->nn && !n->dead[v] ? n->act_of[v] : -1;
    if (i < 0) continue;
    Port a = n->act[i], b = n->act[i + 1];
    if (n->tag[a.node] != DUP || n->tag[b.node] != DUP || n->scope[a.node] != n->scope[b.node] || !redex_live(n, a, b)) continue;
    act_drop(n, v);
    if (net_interact(n, a, b)) n->steps++;
  }
}

/* Only the OUTERMOST call may reclaim or publish: a nested call is entered from a driver's reducer
   or from net_force, and readback holds ports of its own while net_force runs. */

int64_t net_reduce(Net *n, int64_t limit) {
  if (reduce_depth) nested_reduce = 1;
  reduce_depth++;
  int64_t done = net_reduce_body(n, limit);
  reduce_depth--;
  return done;
}

static int64_t net_reduce_body(Net *n, int64_t limit) {
  res_net = NULL;   /* the net may have been rewritten since the last reduce (a driver, readback, the compiler) */
  /* Each wave re-marks demand and fires only the pairs the walk reached; one off that path never leaves
     `act`, so it is still there when something needs it.  A wave firing nothing means WHNF: stop. */
  Port *curr = NULL, *base_rx = NULL; int curr_cap = 0, base_cap = 0;
  if (lin_wstats < 0) { lin_wstats = getenv("LIN_WAVE_STATS") != NULL; if (lin_wstats) atexit(wv_report); }
  int nsl = ndrv > 0 ? ndrv : 1;   /* the pipeline's OWN size: one scratch slot per registered driver, never a fixed table */
  Port *slices[nsl]; int scaps[nsl], scnts[nsl]; unsigned char have[nsl];
  memset(slices, 0, sizeof slices); memset(scaps, 0, sizeof scaps); memset(have, 0, sizeof have);
  Port *cand = NULL; int cand_cap = 0, cand_cnt = 0; int *owned = NULL; int own_cap = 0;   /* offered / per-pair ownership */
  LinClaim claimed[nsl];   /* a VLA like its neighbours: a force enters here once per observation (net_force), so a malloc/free per force is pure per-entry cost, and `have[]` already gates every read of it */
  while (n->steps < limit) {
    int changed = 0;
    era_drain(n);
    while (n->atop > 0 && n->steps < limit) {
      int before = changed;
      if (reduce_depth == 1) nested_reduce = 0;
      ann_drain(n);
      era_drain(n);
      net_mark_demand(n); unsigned int dsnap = n->dem_stamp;   /* the snapshot's stamp: a driver's force bumps the live one */
      int cnt = n->dem_cnt ? wave_snapshot(n, &curr, &curr_cap) : 0;   /* 98% of waves emit nothing: skip the (exported, un-inlinable) call */
      int np = cnt / 2, base_cnt = 0; cand_cnt = 0; memset(scnts, 0, sizeof scnts);

      if (np > own_cap) { own_cap = np * 2 + 64; owned = realloc(owned, (size_t)own_cap * sizeof(int)); }
      for (int i = 0; i < np; i++) owned[i] = -1;
      char why[160];

      /* Held claims first: structure reserved across waves is re-validated and re-reserved before
         anything is offered to anyone, or holding it would mean nothing. */
      for (int h = 0; h < n->nheld; ) {
        LinDriver *d = n->held_drv[h];
        LinClaim *hc = &n->held[h];
        void *st = d->slot >= 0 && d->slot < N_OF(n->drv) ? n->drv[d->slot] : NULL;
        if (DRV_HAS(d, revalidate) && d->revalidate && !d->revalidate(n, st, hc)) hc->npairs = -1;
        if (hc->npairs < 0 || !lin_claim_check(n, hc, why, sizeof why)) {
          if (DRV_HAS(d, release_claim) && d->release_claim) d->release_claim(n, st, hc);
          n->held[h] = n->held[--n->nheld];
          n->held_drv[h] = n->held_drv[n->nheld];
          continue;
        }
        /* Reserve every redex inside, and KEEP it queued: reserving is not consuming. */
        for (int i = 0; i < np; i++)
          if (owned[i] < 0 && claim_covers(hc, curr[2 * i], curr[2 * i + 1])) {
            owned[i] = 0;
            act_push(n, curr[2 * i], curr[2 * i + 1]);
          }
        for (int di = 0; di < ndrv; di++) if (drv[di] == d) { claimed[di] = *hc; have[di] = 1; }
        h++;
      }

      /* Undemanded work never left `act`, so `curr` is exactly the demanded, unowned pairs. */
      for (int i = 0; i < np; i++) {
        if (owned[i] >= 0) continue;
        if (cand_cnt + 2 > cand_cap) { cand_cap = cand_cap ? cand_cap * 2 : 256; cand = realloc(cand, (size_t)cand_cap * sizeof(Port)); }
        cand[cand_cnt++] = curr[i * 2]; cand[cand_cnt++] = curr[i * 2 + 1];
      }

      /* ONE CALL PER DRIVER, before any slice exists -- which is what lets a claim be exact: a matcher may
         inspect and force what it must read, where a per-pair predicate could not.  Nothing offered and
         nothing held means no driver can claim or act. */
      int offer = cand_cnt > 0 || n->nheld > 0, steps_before = n->steps;
      Port root_before = n->wire[0];
      for (int di = 0; offer && di < ndrv; di++) {
        LinDriver *d = drv[di];
        if (!DRV_HAS(d, match) || !d->match) continue;
        LinClaim c;
        memset(&c, 0, sizeof c);
        LinView view;
        view.pairs = cand;
        view.npairs = cand_cnt / 2;      /* pairs, not ports: `pairs` holds 2*npairs ports */
        if (!d->match(n, n->drv[d->slot], &view, &c)) continue;
        if (!lin_claim_check(n, &c, why, sizeof why)) {
          static int warned;
          if (!warned) { warned = 1; fprintf(stderr, "driver '%s': claim refused (%s)\n", d->name ? d->name : "?", why); }
          continue;
        }
        int clash = 0;
        for (int i = 0; i < np && !clash; i++)
          if (owned[i] >= 0 && claim_covers(&c, curr[2 * i], curr[2 * i + 1])) clash = 1;
        if (clash) continue;                      /* a higher-priority driver owns it: try next wave */
        if ((c.flags & LIN_CLAIM_HELD) && n->nheld < N_OF(n->held)) {
          n->held[n->nheld] = c;
          n->held_drv[n->nheld] = d;
          n->nheld++;
        }
        /* Reserve every redex INSIDE, not just the listed ones: the region was certified closed, so
           it is the driver's -- exclusion as an invariant, not an ordering accident. */
        for (int i = 0; i < np; i++)
          if (owned[i] < 0 && claim_covers(&c, curr[2 * i], curr[2 * i + 1])) owned[i] = di + 1;
        claimed[di] = c;
        have[di] = 1;
      }
      changed += (int)(n->steps - steps_before);   /* a match that forced made real progress */
      /* ...and a match that REPLACED WHAT IS OBSERVED (a driver may answer the whole expression at once) left
         this wave's snapshot describing an expression already dropped: take the next wave from what is there
         now, rather than offer anyone its pairs. */
      { Port r1 = n->wire[0]; if (r1.node != root_before.node || r1.port != root_before.port) continue; }

      /* Legacy drivers (a pure per-pair predicate) are consulted over what is left. */
      for (int i = 0; offer && i < np; i++) {
        if (owned[i] >= 0) continue;
        Port p1 = curr[i * 2], p2 = curr[i * 2 + 1];
        if (n->dem[p1.node] < dsnap || n->dem[p2.node] < dsnap) continue;   /* demanded AS OF the snapshot */
        int assigned = 0;
        uint32_t fold_shape = pair_fold_shape ? pair_fold_shape(n, p1, p2) : LIN_CAP_FOLD;   /* classified once, not per driver */
        for (int di = 0; di < ndrv && !assigned; di++) {
          LinDriver *d = drv[di];
          if ((d->caps & LIN_CAP_FOLD) && !fold_shape) continue;
          if (have[di] || !DRV_HAS(d, claim) || !d->claim || !d->claim(n, p1, p2)) continue;
          if (scnts[di] + 2 > scaps[di]) { scaps[di] = scaps[di] ? scaps[di]*2 : 256; slices[di] = realloc(slices[di], (size_t)scaps[di]*sizeof(Port)); }
          slices[di][scnts[di]++] = p1; slices[di][scnts[di]++] = p2;
          assigned = 1;
        }
        if (!assigned) {
          if (base_cnt + 2 > base_cap) { base_cap = base_cap ? base_cap*2 : 256; base_rx = realloc(base_rx, (size_t)base_cap*sizeof(Port)); }
          base_rx[base_cnt++] = p1; base_rx[base_cnt++] = p2;
        }
      }

      int real_base = 0;
      for (int i = 0; i < base_cnt; i += 2)
        if (n->tag[base_rx[i].node] != ROOT && n->tag[base_rx[i+1].node] != ROOT) real_base++;
      int wtotal = real_base;   /* what this wave CONSUMED: base + every driver slice + every claim acted on (`max` above is the BASE share only, so a driver's width was invisible) */
      /* a claim owns a region, so it acts; a legacy driver consumes its slice; base gets the rest */
      for (int di = 0; di < ndrv; di++) {
        LinDriver *d = drv[di];
        if (have[di]) {
          have[di] = 0;
          if (DRV_HAS(d, act) && d->act) changed += d->act(n, n->drv[d->slot], &claimed[di]);
          wtotal += claimed[di].npairs;
          claimed[di].npairs = 0;
        }
        if (scnts[di]) { wtotal += scnts[di] / 2; d->reduce(n, slices[di], scnts[di] / 2, limit, &changed); }
      }
      /* base engine handles the unclaimed remainder */
      if (base_cnt) lin_reduce_wave_parallel(n, base_rx, base_cnt, &changed);
      /* Resume needs the wave to have been one LOCAL rewrite at the tip by the base engine, with no reduction
         nested inside it that might have rewritten the spine above.  (Not after a driver: a split re-aims the
         result's consumer, and resuming above it was measured wrong.) */
      if (cnt != 2 || base_cnt != 2 || wtotal != 1 || n->nheld || nested_reduce) res_net = NULL;
      if (lin_wstats) { wv_waves++; wv_fired += base_cnt / 2 + (wtotal - real_base); if (real_base > wv_max) wv_max = real_base; if (wtotal > wv_width) wv_width = wtotal; }
      /* The snapshot and slices are consumed; their slots become reusable only now. */
      if (!nested_reduce) net_flush_free(n);
      if (changed == before) break;
    }
    era_drain(n);
    if (changed == 0) break;
  }
  if (reduce_depth == 1) {
    LinView view = {0}; LinClaim c;
    for (int di = 0; di < ndrv; di++) {
      LinDriver *d = drv[di];
      if ((d->wants & LIN_WANT_STATE) && DRV_HAS(d, match) && d->match)
        d->match(n, n->drv[d->slot], &view, &c);
    }
  }
  net_flush_free(n);
  res_net = NULL;
  /* EVERY buffer this body owns: net_force enters here once per readback force, so one left behind leaks per observation
     (measured: 47x the resident memory on queue.lin).  Each free is GUARDED -- 98% of waves emit no pair, so nearly all are free(NULL). */
  void *heap[] = {curr, base_rx, cand, owned};
  for (int i = 0; i < N_OF(heap); i++) if (heap[i]) free(heap[i]);
  for (int di = 0; di < ndrv; di++) if (slices[di]) free(slices[di]);
  return n->steps;
}

Net *net_copy(const Net *n) {
  Net *c = malloc(sizeof(Net)); *c = *n;
  c->fx = NULL;                       /* (rebuilt from the copied nodes by net_level_set) */
  c->tag = malloc(c->cap); memcpy(c->tag, n->tag, c->cap);
  c->wire = malloc(c->cap * 3 * sizeof(Port)); memcpy(c->wire, n->wire, c->cap * 3 * sizeof(Port));
  c->scope = malloc(c->cap * sizeof(Scope)); memcpy(c->scope, n->scope, c->cap * sizeof(Scope));
  c->dead = malloc(c->cap); memcpy(c->dead, n->dead, c->cap);
  c->dem = calloc(c->cap, sizeof(unsigned int)); c->dem_stamp = 0;
  c->vport = calloc(c->cap, 1); c->rootn = calloc(c->cap, 1);
  c->nlv = 0; c->lvcap = 0; c->lv_hcap = 0; c->lv_hash = NULL;
  c->lv_parent = NULL; c->lv_depth = NULL; c->lv_bit = NULL; c->lv_ndup = NULL; c->lv_jump = NULL;
  net_level_set(c, n->nlv, n->lv_parent + 1, n->lv_bit + 1);   /* rebuild the trie: parents precede children, ids reload directly */
  c->act = NULL; c->actcap = c->atop = 0; c->steps = 0; c->dem_out = NULL; c->dem_cnt = c->dem_cap = 0; c->act_of = malloc((size_t)c->cap * sizeof(int)); memset(c->act_of, 0xff, (size_t)c->cap * sizeof(int));
  c->root = NULL; c->nroot = 0; c->rootcap = 0; c->free_head = -1; c->nfree = 0; c->pend_head = -1; c->pins = 0;
  c->ann = NULL; c->ann_top = c->ann_cap = 0;
  c->era = NULL; c->era_top = c->era_cap = 0; c->pend = NULL; c->pend_top = c->pend_cap = 0;
  for (int i = 0; i < n->era_top; i++) era_note(c, n->era[i]);
  /* The copy starts with its own state: a table keyed by node index belongs to the net it came
     from.  A driver that cannot copy starts empty, which is safe because state is always a
     derivation of the net and never the authority. */
  memset(c->drv, 0, sizeof c->drv);
  c->nheld = 0;                       /* a held claim is a lease on ONE net's structure */
  if (any_state)
    for (int i = 0; i < N_OF(dslot); i++) {
      LinDriver *d = dslot[i];
      if (!d || !n->drv[i]) continue;
      void *st = lin_driver_state(c, d);
      if (st && DRV_HAS(d, state_copy) && d->state_copy) d->state_copy((Net *)n, n->drv[i], c, st);
    }
  return c;
}
