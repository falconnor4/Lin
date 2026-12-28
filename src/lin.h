#ifndef LIN_H
#define LIN_H
#define _GNU_SOURCE
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stddef.h>

/* ---------------- core terms (pure untyped lambda) ---------------- */
enum { TVAR, TLAM, TAPP, TDEF, TDEFX, TLOAD, TNS, TOPEN, TDATATYPE, TFLOAT, TEXPORT,
       /* (let ((n v)) b): ONE net shared by every use of `n`, value included, so a use of
          `n` inside `v` closes a cycle.  That is recursion, and it needs no unrolling. */
       TLET , TNUM };
typedef struct Type { int kind, id; struct Type *a, *b; const char *name; } Type;
/* type-kinds (shared: type.c and the datatype processor in main.c use these) */
enum { TVR, TARROW, TLINK, TNOM, TARG, TPARAM };
typedef struct Term {
  int type;
  const char *name;
  struct Term *l, *r;
  Type *annot;
  unsigned char nl;   /* (shrinking: this lambda's binder is known to occur more than once) */
  unsigned char occ;  /* (shrinking: 1 + how often this binder occurs free in its scope, 255 = many; 0 = not counted) */
  unsigned char closed;  /* (shrinking: nothing in here names anything outside it -- intrinsic to the subterm) */
  const char *file; int line, col;   /* where the reader found it (line 0: made by a rewrite, not read) -- for errors */
} Term;
/* A type scheme, declared here because the driver ABI hands a pass the inferred types and that hook
   is defined long before the type interface below. */
typedef struct { int nq; int *q; Type *t; } Scheme;

/* ---------------- interaction net ---------------- */
enum { LAM, APP, DUP, ERA, ROOT };

typedef struct { int node:30; unsigned int port:2; } Port;
/* A gauge is a LEVEL: an id into the net's level trie (0 = the term root).  Interning makes equal
   paths equal ids net-wide, so equality is an integer compare, the meet is the lowest common
   ancestor, and "nested inside" is a walk up -- a 300-step path costs what a 3-step one does. */
typedef uint32_t Scope;

/* ---- claiming: a lease on STRUCTURE, not on values ----
   A driver identifies structure it can optimize and asks the core to reserve it: a set of redexes plus
   the region's EXITS, validated before the driver may touch it.  Nothing here knows what a driver matches
   or why (tags, ports, wiring only), so a loop compiler, a fusion pass and a scalar folder share one
   protocol.  Every exit must be at an AUXILIARY port: a redex is two mutually wired principal ports, so
   such a boundary cannot be crossed by one -- the whole safety argument for rewriting in isolation. */
/* a spin-wait's hint to the core it runs on (none where the target has no such instruction: wasm) */
#if defined(__x86_64__) || defined(__i386__)
#define LIN_PAUSE() __asm__ __volatile__("pause")
#elif defined(__aarch64__) || defined(__arm__)
#define LIN_PAUSE() __asm__ __volatile__("yield")
#else
#define LIN_PAUSE() ((void)0)
#endif
#define N_OF(a) ((int)(sizeof (a) / sizeof *(a)))   /* how many the STORAGE holds: every bound is `what fits`, never a number chosen separately, so a region and its guard cannot drift apart */
#define LIN_MAX_CLAIM_PAIRS 32      /* the region's own size (see LinClaim below) */
#define LIN_MAX_CLAIM_EXITS 16      /* the region's own size */
#define LIN_CLAIM_NODES     128     /* the region's own size: the core walks it per claim */
#define LIN_CLAIM_REGION 0x01u      /* validate the closure and reserve every redex inside it */
#define LIN_CLAIM_HELD   0x02u      /* keep this claim across waves (see revalidate) */

typedef struct {
  uint32_t flags;
  Port pairs[2 * LIN_MAX_CLAIM_PAIRS];
  int  npairs;                      /* redexes this claim consumes */
  Port exits[LIN_MAX_CLAIM_EXITS];
  int  nexits;                      /* the region's frontier: auxiliary ports, exhaustively */
  int  nodes[LIN_CLAIM_NODES];      /* filled by lin_claim_check: the reserved region */
  int  nnodes;
} LinClaim;

/* What a driver is offered in the match phase: this wave's unclaimed redexes.  A driver is
   consulted ONCE per wave, not once per pair, which keeps dispatch from growing with the number of
   drivers.  What it OWNS is the region it proposes ITSELF -- redexes plus the exits it declares --
   and the core validates that claim before the driver may touch the structure.  The offer is
   this-wave scratch and read-only: read it, never keep it. */
typedef struct { Port *pairs; int npairs; } LinView;

/* Per-net state slots, one per registered driver: where a driver keeps its own tables.  The
   core only allocates, releases and copies them; it never looks inside. */
#define LIN_DRV_SLOTS 8

struct LinDriver;                  /* defined below: a net holds the claims a driver asked to keep */
typedef struct LinDriver LinDriver;

typedef struct {
  int cap, nn; unsigned char *tag; Port *wire; Scope *scope;
  Port *act; int atop, actcap; unsigned char *dead;
  /* level trie: lv_parent[l]/lv_bit[l] are the trie edge into level l; nlv is its size.  Branches
     are {1, 0}: scope_app masks `bit & 1` (net.c), and the compiler passes 1 for a function
     position / lambda body and 2 for an argument, so branch 2 folds onto branch 0.  There is no
     separate "knot namespace" — node dumps put argument-position nodes at paths like `0` and `01`. */
  int *lv_parent, *lv_depth, *lv_hash, nlv, lvcap, lv_hcap;
  unsigned char *lv_bit;
  /* Needed order: demand roots are the ports a value is observed at.  ROOT is always one; net_force
     and lin_demand add the rest.  `dem[i] == dem_stamp` means node i is on a demand path, so marks
     are invalidated by bumping the stamp (no O(nn) clear, and compaction needs no remap). */
  Port *root; int nroot, rootcap;
  /* Reclaimed node slots, threaded through their own port 0.  Reclamation never moves a node, so
     every index stays valid and an external handle (a memo key, a port readback holds) is safe. */
  int free_head, nfree;
  int pend_head;   /* unused since ABI 7 (see `pend` below); kept so no later field moves */
  /* Nonzero while readback is walking the net holding ports.  A reclaimed slot is REUSED, so a
     cursor held across a reuse would silently name a different node; readback therefore pins, and
     neither erasure nor slot reuse runs while pinned. */
  int pins;
  unsigned int *dem, dem_stamp; unsigned char *vport;
  /* A driver's tables for THIS net: kept here so their lifetime is the net's -- created lazily,
     released with it, copied with it.  A table keyed by node index is only meaningful beside its
     net, and node slots are RECYCLED, so a stale index names a different node. */
  void *drv[LIN_DRV_SLOTS];
  /* Claims to keep across waves.  The core holds them because the core enforces exclusivity: a
     held region stays reserved while the driver builds what it will optimize. */
  LinClaim held[4];
  LinDriver *held_drv[4];
  int nheld;
  int64_t steps;
  /* APPEND-ONLY TAIL.  A plugin reads the Net it is handed directly, so a field beside its kin would
     shift every later offset and misdirect every plugin; appended here it shifts nothing.  `act_of[i]` =
     node i's queued-pair index in `act` or -1; `dem_out`/`dem_cnt`/`dem_cap` = this wave's emitted pairs. */
  int *act_of; Port *dem_out; int dem_cnt, dem_cap;
  /* ERASERS WAITING TO ACT: every ERA whose principal port was just wired.  Erasure is the calculus's
     own memory management -- an eraser meeting a principal consumes that node and erases what it held --
     so there is no collector: a node is freed by the rule that consumes it, or by the eraser that reaches
     it.  Erasure is not demand-filtered (garbage is never demanded, and must still be reclaimed). */
  int *era; int era_top, era_cap;
  int *ann; int ann_top, ann_cap;   /* queued pairs that only cancel (src/net.c, ann_drain) */
  /* Slots freed and not yet reusable (see net_flush_free).  A pending node keeps its tag and its wires:
     a reader that held a port into a pair a rule just consumed follows the consumed node's old wire one
     hop to where the value went (net_force_val), so wiping it at once would lose the value. */
  int *pend; int pend_top, pend_cap;
  /* How many demand roots name each node (`root` holds the ports).  Forces nest as deep as the value they
     read -- a lazy accumulator is a chain as long as its list -- and each adds a root, so a free that
     searched the whole root list to drop a dead node's entries made every step cost the depth (measured:
     a fold over 2000 cells, 878k steps in 32 s, quadratic).  A free now looks only when the node IS one. */
  unsigned char *rootn;
  /* FRESH LABELS (net_fresh_label): the fans of each, and the labels to look at again.  Core-private. */
  struct LinFresh *fx;
  /* lv_ndup[l]: live fans (DUP) labelled l, sized with the trie (lvcap).  Counted at net_alloc and node_free,
     recounted at a load or copy (net_level_set).  It may OVERCOUNT (a fan turned eraser in place, one marked
     dead and not yet freed), never undercount: a reader asking "are these all the l-fans?" errs towards no.
     Appended last, so no earlier field moves. */
  int *lv_ndup;
  /* lv_jump[l]: an ancestor of level l, chosen so that net_level_within finds any ancestor of l in steps
     logarithmic in l's depth (see net.c, lv_set_jump).  Sized and kept with lv_parent.  Appended last. */
  int *lv_jump;
} Net;

/* wire of a port (drivers read the graph directly) */
static inline Port net_wire(const Net *n, Port p) { return n->wire[p.node * 3 + p.port]; }

/* `tag`, wiring and gauge: a node has NO name.  A carrier label is not structure -- Scott zero and
   Church TRUE are one net -- so anything that needs to know what a node MEANS states the encoding it
   expects (LIN_ENC_* above, and the readers that take one). */
Port net_alloc(Net *n, int tag, Scope sc);
/* A LABEL NO OTHER FAN HAS, for one act of duplication a driver introduces (a recursive call's copy of its
   definition, say).  Every fan that ever carries it descends from that one duplication, which is what lets the
   core retire it: once every fan of the label either has one copy cut or erased, or is a fan-in whose copy on
   that side only brings a value in, that copy can never be observed, and the fans become wires to the other
   copy (the values they held for the dead copy get erasers).  Interning never produces this level, so no
   position-derived label can coincide with it; a level is reused only when no fan carries it any more. */
Scope net_fresh_label(Net *n);
/* A FRESH LABEL FOR ONE CALL: net_fresh_label's kind, for the fan that copies a recursive definition at a call
   (fn.c, y_expand).  When one of its fans commutes with a fan of a program label M, the copy left on the call's
   own side takes M's INSTANCE in that call -- M's path, interned under the call's label -- so the fans of one
   call's copy of M meet only each other, never another call's (the trie keeps it: it survives copies and
   artifacts).  Its level's bit is 4; a fresh label's is 3. */
Scope net_call_label(Net *n);
/* M IS A RECURSIVE DEFINITION'S OWN: every live fan labelled M lies in a closed definition that is about to be copied
   call by call (fn.c, y_expand), so a call's copy of M may take an instance label (above).  Marked in the trie (a
   level under M with bit 7, which no position has), so the mark travels with the net into copies and artifacts.
   A label whose fans are not all the definition's must not be marked: renaming one side of a pair parts it. */
void net_label_private(Net *n, Scope M);
/* Follow fans from a copy port to what each principal faces, until arriving anywhere but a fan's copy port;
   `hops` (may be NULL) gets the number of wires followed.  Answers are kept and forgotten when a port they
   were read through is rewired (net.c, descending through waiting fans).  net_descend_forget drops them all:
   for code that writes wires without net_link. */
Port net_descend(Net *n, Port p, int64_t *hops);
void net_descend_forget(void);
/* is level `a` level `at` or one of its ancestors?  Logarithmic in `at`'s depth (lv_jump). */
int net_level_within(const Net *n, Scope a, Scope at);
/* the label of the program an instance label stands for (net_call_label); any other label is its own */
Scope net_instance_of(const Net *n, Scope s);
void net_link(Net *n, Port a, Port b, int enqueue);
/* Cut the wire at `p` at both ends and ERASE what was on the other side: the partner end gets an eraser,
   so the subgraph behind it is reclaimed by the erasure rules (a shared one, behind a DUP, survives for its
   other user -- the eraser only collapses the fan).  `p`'s own end is left unconnected. */
void net_sever(Net *n, Port p);
Scope net_commute_scope(Net *n, int gen, Scope dup);   /* the level the LAM|APP x DUP rule gives copy `gen` (1, 2) */
void net_retire_pair(Net *n, int a, int b);   /* the two nodes a rule consumed, retired as the core's rules retire them */
/* Consume node `v`: free it and erase every live neighbour still wired to it.  What a driver uses to
   dispose of structure it rewrote; mark the nodes of a group dead FIRST and their mutual wires are skipped. */
void net_drop(Net *n, int v);
/* Readback holds ports across nested reductions, so it pins the net: no reclamation while pinned. */
void lin_pin(Net *n); void lin_unpin(Net *n);
void net_init(Net *n, int cap); void net_free(Net *n); int net_interact(Net *n, Port a, Port b);
int64_t net_reduce(Net *n, int64_t limit);
/* Evaluate the spine from `p` to a weak head normal form (or the step budget), by registering `p`
   as a demand root and running the needed-order reducer.  Re-entrant and local. */
int64_t net_force(Net *n, Port p);
/* Force `p` to WHNF and return a port that still names the value: what readback needs, and the reason
   the core owns it (the caller would otherwise hold a port the rule it fired consumed). */
Port net_force_val(Net *n, Port p);
/* Force the value a consumer's port leads to AS DATA: the value, and if it is a constructor (any Scott-encoded
   datatype, list, number) each field, to the end; a function is left as it is.  `limit`: the step count to stop
   at (0: none) -- what is left then stays lazy.  1: forced to the end, and the value is a constructor (data). */
/* A PURE FOREIGN CALL IN DATA IS ITS VALUE: a float parsed from a literal, an int made a float -- what forcing data
   to its values meets (net_force_data) is folded to the number it computes, by the provider that knows the calls
   (std/drivers/readback.c sets it): 1 when the value at `use` was replaced. */
extern int (*lin_data_fold)(Net *n, Port use);
int net_force_data(Net *n, Port use, int64_t limit);
int net_reify_data(Net *n, Port use);
/* Free what no ROOT and no demand root reaches (net.c: WHAT NOTHING CAN REACH).  A safepoint operation. */
int64_t net_sweep(Net *n);
/* Register an extra demand root: a port whose weak head normal form the caller is about to observe. */
void lin_demand(Net *n, Port p);
Net *net_copy(const Net *n); Scope scope_nil(void);
int scope_eq(const Net *n, Scope a, Scope b);
Scope scope_app(Net *n, Scope s, int bit);   /* one step deeper */
Scope scope_meet(Net *n, Scope a, Scope b);   /* lowest common ancestor */
/* place `s` (a level in `src`) under `lvl` in `n`: what a spliced clone's gauges need */
Scope scope_rebase(Net *n, const Net *src, Scope lvl, Scope s);
void scope_rebase_begin(void);   /* before each splice: its fresh labels are new ones, not an earlier splice's */
int net_level_count(const Net *n);
void net_level_set(Net *n, int nlv, const int *parent, const unsigned char *bit);

/* A decoded value: the ABI's common currency between the core's readers and a driver's storage.
   kind: 0 none, 1 int, 2 str, 3 bool, 4 float (iv carries IEEE-754 bits). */
typedef struct { int kind; int64_t iv; const char *sv; } Val;   /* sv points into the core's identifier arena: a value carries the WHOLE string, and nobody states its length */

/* ---------------- value ENCODINGS: the SHAPE a value is written in ----------------
   A value DOMAIN (DT_*) is what a value MEANS; an ENCODING (LIN_ENC_*) is the net STRUCTURE it is
   written in.  Those are different questions: Scott zero (`\sz.\ss.sz`), Church TRUE and the empty list
   are ONE net, so nobody may recover a node's meaning from the node -- the EXPECTATION is the reader's,
   and one given none (a raw net from anywhere) must decline rather than guess.  DT_FLOAT is where this
   bites: its values are a BOXED INDEX (LIN_ENC_BOX) into a provider's table, so the domain -- or the
   table's bounds -- is what says "2.5" rather than "2". */
enum { LIN_ENC_NUM, LIN_ENC_BOOL, LIN_ENC_CONS, LIN_ENC_STR, LIN_ENC_OP, LIN_ENC_FFI,
       LIN_ENC_EFF, LIN_ENC_BOX };

/* ---------------- driver ABI ---------------- */
#define LIN_DRIVER_MAGIC 0x4C494E44u            /* 'LIND' */
/* ABI 4 adds `net_size`: a plugin reads the Net it is handed DIRECTLY (n->tag, n->wire, n->dead), so a
   field added to Net shifts every offset and it silently reads the wrong memory -- measured, a `fold`
   that simply stopped firing with the plugin still passing every ABI check.  ABI 6 is the ENCODING
   change: a net carries no carrier names, so `read_value`/`print` take the encoding (LIN_ENC_*) /
   the domain (DT_*) the caller expects, and the number moves.  ABI 7 is ERASURE: there is no collector,
   so `net_sever` now ERASES what it cuts loose and `net_drop` consumes a node, and a driver that disposed
   of structure by cutting it and waiting for a sweep would now leak.  ABI 8 is FRESH LABELS: a duplication
   given a label of its own (net_fresh_label) is retired by the core once one of its copies can no longer be
   observed -- its fans become wires without interacting -- so a driver must not hold a port into such a fan
   across a safepoint expecting the fan to still be there.  ABI 9 is CALL LABELS: a fresh label's level has bit 3
   or 4 (net_call_label), and a label under a call's (parent not 0, its top level fresh) is an instance's -- a
   driver testing for a fresh label checks `lv_parent == 0 && lv_bit >= 3`. */
#define LIN_DRIVER_ABI   9u
#define LIN_CAP_NATIVE_NUM 0x01u                 /* satur `_ffi` arithmetic */
#define LIN_CAP_FIXED      0x02u                 /* beta / annihilate / erase */
#define LIN_CAP_COMMUTE    0x04u                 /* LAM|APP x DUP (allocating) */
#define LIN_CAP_PREEMPT    0x08u
/* Supplies storage or semantics the runtime depends on (a value domain's table, an encoding).
   Like a pre-emptor it is not a *strategy*, so `(set_driver ...)` must not drop it. */
#define LIN_CAP_PROVIDER   0x10u
#define LIN_CAP_FOLD       0x20u   /* claims only what a registered fold-shape predicate accepts */

/* Hooks a driver cannot work without.  A `wants` bit the core cannot satisfy -- including one it
   does not know -- refuses the plugin rather than running it without it: the ABI-4 lesson applied
   to capabilities instead of layout. */
#define LIN_WANT_STATE    0x01u   /* per-net state, released with the net */
#define LIN_WANT_RECYCLE  0x02u   /* node_recycled */
#define LIN_WANT_CARRY    0x04u   /* carry_save / carry_load */
#define LIN_WANT_VALUES   0x08u   /* val_box / val_unbox for a DT_* domain */
#define LIN_WANT_MATCH    0x10u   /* match / act: claim by shape, once per wave */
#define LIN_WANT_HELD     0x20u   /* revalidate / release_claim: claims across waves */
#define LIN_WANT_READBACK 0x40u   /* read_value / print / run_io: observing a reduced net */
#define LIN_WANT_AOT      0x80u   /* aot: a build-time pass this driver owns */
#define LIN_WANT_ALL      (LIN_WANT_STATE | LIN_WANT_RECYCLE | LIN_WANT_CARRY | LIN_WANT_VALUES | \
                           LIN_WANT_MATCH | LIN_WANT_HELD | LIN_WANT_READBACK | LIN_WANT_AOT)

/* The interface is EXTENSIBLE BY SIZE (the point of this ABI): a plugin sets `size` to the struct as it was
   built, the core reads only fields that fit, so appending a hook is not a break.  The ABI number moves only
   when an existing field's MEANING changes. */

struct LinDriver {
  uint32_t magic;                                /* must be LIN_DRIVER_MAGIC  */
  uint32_t abi;                                  /* must be LIN_DRIVER_ABI    */
  uint32_t net_size;                             /* must be sizeof(Net); see above */
  const char *name, *description;
  uint64_t caps;                                 /* OR of LIN_CAP_* bits      */
  int priority;                                  /* lower runs earlier        */
  int (*claim)(const Net *n, Port p1, Port p2);  /* pure: can this driver handle this redex? */
  int (*reduce)(Net *n, Port *redexes, int nred, int64_t limit, int *changed); /* consume claimed slice */
  /* ---- ABI 5, append-only; every field optional ---- */
  uint32_t size;                                 /* sizeof(LinDriver); bounds what the core reads */
  uint64_t wants;                                /* LIN_WANT_* this driver requires */
  uint64_t domains;                              /* bitmask of DT_* whose storage it holds */
  int slot;                                      /* assigned by the core at registration */
  void *(*state_new)(Net *n);                    /* a net's tables for this driver, or NULL */
  void  (*state_free)(Net *n, void *st);
  /* net_copy: fill `dst_st` from `st`.  Optional -- state is a derivation of the net, so a driver
     that cannot copy simply starts empty in the copy, which is safe and never authoritative. */
  void  (*state_copy)(Net *n, void *st, Net *dst, void *dst_st);
  /* A freed slot has been handed out again: any table entry keyed by `node` is about a node that
     no longer exists.  This is the one event only the core knows, and it is why a driver may key
     tables by node index at all. */
  void  (*node_recycled)(Net *n, void *st, int node);
  /* Value storage for the domains in `domains`.  A box stays net STRUCTURE (the shape is the
     registry's business, above), so the core keeps no value, no table and no arithmetic; it only
     asks the provider that declared the domain. */
  Port  (*val_box)(Net *n, void *st, const Val *v);
  int   (*val_unbox)(Net *n, void *st, Port p, Val *v);
  /* Opaque artifact sections: whatever the driver needs carried through a .line round trip, so
     the container never learns what a table means. */
  int   (*carry_save)(Net *n, void *st, void **blob, size_t *len);
  int   (*carry_load)(Net *n, void *st, const void *blob, size_t len);
  /* `match` runs once per wave BEFORE any slice exists, which is what makes a claim exact: it may
     inspect and force (how a shape behind a thunk becomes readable) and claims only what it can act
     on.  `act` rewrites inside the region the core validated. */
  int   (*match)(Net *n, void *st, LinView *view, LinClaim *out);
  int   (*act)(Net *n, void *st, LinClaim *owned);
  int   (*revalidate)(Net *n, void *st, LinClaim *held);   /* 1 keep, 0 drop */
  void  (*release_claim)(Net *n, void *st, LinClaim *c);
  /* Observing the net: what the core does NOT do, because turning a reduced net back into a value --
     decoding a port, printing it, running its effects and dispatching the FFI those need -- is not
     reduction.  The core keeps thin dispatchers (net_print / net_run_io / net_read_value, src/io.c)
     that hand the work to whichever driver declares LIN_WANT_READBACK. */
  int  (*read_value)(Net *n, void *st, Port p, int domain, Val *v); /* decode one value, as `domain` */
  int  (*print)(Net *n, void *st, int domain);             /* walk the net and write the result */
  int64_t (*run_io)(Net *n, void *st, int64_t limit);            /* run the net's effects */
  /* ---- ABI 6, append-only: the AOT PASS POINT.  The compiler OFFERS it, the driver OWNS the pass:
     called once per AOT build in priority order with the expanded term, the types inferred for it, the
     net, and a term -> port map as a CALLBACK that is compile-time only -- never serialised, never
     stored, so a pass cannot smuggle the compiler's knowledge of meaning past the build.  It may emit a
     rewrite of the term or the net, or its own opaque section (carry_save/carry_load), and nothing else.
     A pass that declines leaves the net as it found it, every pass is OPTIONAL (LIN_NO_PASS), and at
     runtime a section is a DERIVATION of the net (node_recycled invalidates it), never the authority. */
  int  (*aot)(Net *n, void *st, const Term *t, const Scheme *sch,
              Port (*node_of)(void *ctx, const Term *t), void *ctx);
};

/* Validate a claim and fill in `nodes`: every exit auxiliary and on the frontier, every pair live,
   the region bounded.  0 = refused, with the reason in `why`.  A driver PROPOSES its region (the
   pairs it wants and the exits it declares) and this is the whole of the core's part: structure,
   never meaning -- so the caller states its own boundary and the exit rule is what it must satisfy. */
int lin_claim_check(Net *n, LinClaim *c, char *why, int whysz);

/* Is this port's node on the demand path?  A matcher prefers demanded structure: firing undemanded
   work is what unrolls a Y-knot, so it defers instead (LIN_CLAIM_HELD). */
int lin_demanded(const Net *n, Port p);

/* Register a driver: 1 accepted, 0 REFUSED (reason on stderr), so a caller asking for an accelerator never reports a driver the core dropped. */
int lin_driver_add(LinDriver *d); void lin_driver_clear(void); LinDriver *lin_get_driver(void);
/* The first registered driver providing `want`, or NULL: found by the HOOK the want names, never by a
   driver's name, so the core can reach a capability without knowing who supplies it. */
LinDriver *lin_driver_wanting(uint64_t want);
/* dlopen a driver plugin by name (idempotent); an artifact's sections use this to load whoever
   wrote them, so a container is self-describing without the core knowing any driver. */
int lin_driver_load(const char *name);
/* PLUGINS, LOADED OR LINKED.  A plugin's start-up is LIN_PLUGIN_INIT(name) { ... }: where plugins are shared
   objects it runs when the object is opened (a constructor), and in a STATIC build (LIN_STATIC: a target with
   no dlopen, such as WebAssembly) the plugins are linked in and it runs when a program first asks for the
   plugin by name -- the same moment, so a program sees the same drivers either way.  A static build lists
   its plugins in `lin_static_plugins` (see web/plugins.c), ended by an entry with no name. */
#ifdef LIN_STATIC
#define LIN_PLUGIN_INIT(name) void lin_plugin_init_##name(void)
typedef struct { const char *name; void (*init)(void); LinDriver *driver; } LinStaticPlugin;
extern const LinStaticPlugin lin_static_plugins[];
const LinStaticPlugin *lin_static_plugin(const char *name);   /* started on first ask; NULL: not in this build */
#else
#define LIN_PLUGIN_INIT(name) static void __attribute__((constructor)) lin_plugin_init_##name(void)
#endif
/* This driver's tables for `n`, created on first use and released with the net. */
void *lin_driver_state(Net *n, LinDriver *d);
/* Storage for a value domain, resolved to whichever driver declared it (NONE / 0 if none). */
Port net_box_value(Net *n, int domain, const Val *v);
int  net_unbox_value(Net *n, int domain, Port p, Val *v);
/* Opaque artifact sections: one per driver that has state to carry, tagged with its name and
   handed back on load (a section whose driver is absent is loaded on demand, so an artifact is
   self-describing).  The container never learns what a section means. */
void lin_driver_carry_write(Net *n, FILE *f);
void lin_driver_carry_read(Net *n, FILE *f, uint32_t count);
int  lin_driver_carry_legacy(Net *n, int domain, const void *blob, size_t len);
/* A BOXED INDEX (LIN_ENC_BOX): the shape a domain whose value is an ENTRY IN A TABLE writes, which is
   the generic primitive a value provider builds its own boxes with.  Net structure, not policy. */
Port net_box_index(Net *n, int64_t i);
int64_t net_peel_index(Net *n, Port p);
int wave_snapshot(Net *n, Port **out, int *cap);  /* this wave's DEMANDED pairs; the rest stay queued */
void lin_reduce_wave_parallel(Net *n, Port *curr, int wave_cnt, int *changed);
void lin_enqueue(Net *n, Port a, Port b); /* push an active redex pair (plugin hook) */
void lin_fold_bump(void);  int64_t lin_fold_total(void); /* driver native-fold accounting */
/* ---- the program cache ----
   A program whose every top-level expression was answered by ONE compiled call on constants need not be parsed,
   checked and compiled again while nothing it depends on has changed: the core derives a KEY from the source
   text, the library and the binaries, and a driver that folds such a call records which compiled unit, on which
   arguments, answered expression `lin_form_idx`.  The next run asks the driver to RUN those units (never to
   remember their answers).  The core knows nothing of what a unit is: two hooks, registered by the driver. */
extern uint64_t lin_form_key; extern int lin_form_idx, lin_form_domain; extern void *lin_form_net;
typedef int (*LinFormRecall)(uint64_t key, int idx, int threads, int64_t *word, int *kind, int *domain);   /* 1 ran, 0 no more, -1 cannot */
typedef void (*LinFormCommit)(uint64_t key, int count);   /* the file's `count` expressions are all evaluated */
void lin_form_register(LinFormRecall recall, LinFormCommit commit);
typedef int (*ScalarOpFn)(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind);
/* A provider of callables DECLARES, where it registers, whether calling it observes the world: `pure`
   means every call it supplies is a function of its operands alone.  That is a CAPABILITY, never a naming
   convention -- a pure callable need not be `lin_`-prefixed, and an `lin_`-prefixed one may observe the
   reduction or the process -- and a provider that does not declare it is treated as observing, the sound
   default for code the core cannot see.  `argc < 0` is the OWNERSHIP QUERY: answer 1 if this provider
   supplies `fn` AND declared those calls pure, and compute NOTHING.  A provider that ignores the query is
   never pre-approved, so its calls are made at run time instead. */
void lin_scalar_ops_add(ScalarOpFn f, int pure);
void lin_scalar_ops_load(const char *sym);
/* Hand `fn` to the registered providers (first that owns it supplies the result); 1 on success.  The
   registry is the core's because plugins register into it, so whoever dispatches, it stays here.
   Under a build marker only a provider that DECLARED purity is consulted at all (src/io.c). */
int lin_scalar_ops_run(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind);
int lin_arith_scalar(const char *fn, int argc, const int64_t *args, int64_t *out, int *outkind);
/* A QUERY: a call whose answer is a function of its operands and of a world that only EFFECTS change -- never the
   reduction (Linden's collision questions: the world is built by effects before the game runs).  Within one
   reduction its answer is fixed, so a compiled unit may make it where the net would, and gets what the net gets.
   `argc == LIN_OPS_QUERY` asks a provider: answer 1, with the answer's kind in *outkind (1 int, 3 bool, 4 float
   bits), if it supplies `fn` as a query; compute nothing.  `lin_scalar_ops_query` asks every provider (0: not a
   query; a provider that answers without a kind is not counted).  `lin_fn_ask` is what a compiled unit calls at
   run time: the answer, or -- under a build or a precompile, where no call is made (lin_build_gate), or when no
   provider answers -- *aborted set, so the unit is abandoned and the net computes it. */
#define LIN_OPS_QUERY (-2)
int lin_scalar_ops_query(const char *fn, int *outkind);
int64_t lin_fn_ask(const char *fn, int argc, const int64_t *args, int *aborted);

/* ---------------- parser ---------------- */
typedef void (*FormFn)(Term *, const char *, void *);
void parse_forms(const char *src, FormFn fn, void *ud);
extern const char *lin_parse_file; extern int lin_form_line;   /* where the form being handled is */
const char *lin_where(char *buf, size_t n, int line);           /* "file:line" (or "line N") */
/* where the last failed type check found its fault: "file:line:col" of the expression it names, or else
   "file:line" of the form (lin_where); `form_line` is the form's own line */
const char *lin_type_where(char *buf, size_t n, int form_line);
Term *term_new(int type, const char *name, Term *l, Term *r); Term *term_copy(Term *t);
const char *lin_intern(const char *s, size_t n); const char *lin_internf(const char *fmt, ...);
void term_free(Term *t); int term_refs(Term *t, const char *name);
void term_release(Term *t);   /* one node back to the pool (not its children) */
Term *term_fix(const char *name, Term *body);

/* ---------------- types ---------------- */
int type_check_annot(const char *name, int rec, Term *body, Type *annot, char *err, int errsz);   /* a define!'s body against its stated type */
int type_check(Term *t, Scheme *out, char *err, int errsz);
int type_check_rec(const char *name, Term *body, Scheme *out, char *err, int errsz);
void scheme_print(Scheme *s);
char *type_desc(Type *t);   /* the type as a reader's descriptor (type.c): malloc'd */
Type *type_var(void); Type *type_arrow(Type *a, Type *b); Type *type_nominal(const char *name); Type *type_arg(Type *arg); Type *type_param(int idx);
int nominal_lookup(const char *name); int nominal_register(const char *name, int arity);
int nominal_arity(const char *name);
Scheme scheme_all(Type *t);

/* ---------------- compile & aot & .line ---------------- */
int compile(Term *t, Net *n, char *err, int errsz);
Term *egraph_optimize(Term *t);
/* THE PASS POINT.  Offer every registered driver its AOT pass (LIN_WANT_AOT), in priority order, on
   the compilation of `t`.  Every pass is OPTIONAL (LIN_NO_PASS skips them all): a skipped one must
   leave a net that still runs correctly, and the interpreter path never runs one.  A build that ships
   its program UNREDUCED makes no offer at all: a pass's subject is the value a build EVALUATED, and
   such a build has none by the caller's own decision (src/main.c, the pass point). */
int lin_driver_aot(Net *n, const Term *t, const Scheme *sch);
/* The term -> port map the core hands a pass: {-1,0} for a term it did not compile itself. */
Port lin_node_of(void *ctx, const Term *t);
int net_save_line(Net *n, const char *path); int net_load_line(Net *n, const char *path);
extern int lin_line_domain;   /* an artifact's result domain (DT_*, or -1): set by a build before saving, by a load */
void lin_set_self_path(const char *p); /* .line shebang = this absolute path */

/* ---------------- the ENCODING REGISTRY: domain -> the shape it is written in ----------------
   A driver's `domains` mask names MEANINGS (DT_*) because that is what a provider holds storage
   for; the shape behind each is the registry's business, and it is keyed by ENCODING, never by a
   carrier string: nothing about a node says which domain it belongs to (see LIN_ENC_* above). */
enum { DT_NUM, DT_BOOL, DT_STR, DT_FFI, DT_FLOAT, DT_OP, DT_MAX };
/* Not a value domain but an expectation: the result is a user DATATYPE's value (its constructors name it;
   no numeral or string reading applies). */
#define LIN_DOM_DATA (DT_MAX + 1)
/* Register the builtin domains.  A `datatype` form registers its own (main.c): a user constructor
   gets no encoding of its own -- it is a pure-Lin term, and whoever reads it reads the term. */
void lin_domains_init(void);
/* The core's readers.  EVERY one takes the encoding it expects; none of them consults a node's
   label, so a raw net reads exactly as a compiled one does.  A value that is not in the expected
   encoding -- including one that is still an unreduced thunk -- is DECLINED, never guessed. */
int64_t net_read_int(Net *n, Port p, int enc);          /* layers: a numeral's value, a list's length,
                                                        a BOOL's 1/0; -1 when `p` is not that encoding */
/* The integer width: a numeral's value is a `long`, so the width is the type's, never a number chosen here. */
#define LIN_INT_BITS ((int)(sizeof(int64_t) * 8))
/* A numeral's VALUE as a 64-bit two's complement integer: 1 and *out on success, 0 when `p` is not a
   numeral.  (net_read_int's -1 "not this encoding" cannot tell a failure from the number -1.) */
int  net_read_i64(Net *n, Port p, int64_t *out);
int  net_read_string_arena(Net *n, Port p, int pay_enc, const char **out); /* cell chain into the arena; pay_enc = the char-code encoding */
/* One cell of the language's cons encoding: `*head`/`*tail` when `p` is a cell, 0 otherwise.  The
   cell shape is the one every spine walk agrees on, so it is exported once (readback walks it to
   check a payload, a driver to read an operand list). */
int  net_read_cell(Net *n, Port p, Port *head, Port *tail);
int  net_read_float(Net *n, Port p, double *out);    /* the DT_FLOAT provider's table, via its index */
int64_t net_run_io(Net *n, int64_t limit);   /* 0 no effect, 1 effects ran, LIN_IO_SUSPENDED (below) */
/* THE HOST'S TURN.  A host that cannot block -- a browser page, whose own loop must run for anything to be
   shown or any key to arrive -- needs the program's effect loop to give way between two effects.  A call made
   from an effect (an FFI provider: a game engine's frame) sets `lin_io_yield`; the runner then stops after
   that effect, with the continuation already applied, and answers LIN_IO_SUSPENDED.  The net is the whole
   state, so the host resumes by running the same net's effects again (src/main.c, lin_resume). */
extern int lin_io_yield;
/* Forms whose outcome was an error (a form that did not parse, a file that could not be read, a type error,
   a reduction out of budget).  The program still runs form by form, as the REPL does; the count only decides
   the run's exit status, so a script or CI can tell a broken program from a working one. */
extern int lin_errors;
#define LIN_IO_SUSPENDED 2
/* A LOOP IS RUNNING (`io_loop`).  Its state is new every turn, so a driver must not fold the state's values
   into what it caches by content -- a native unit with the data compiled in is a new unit, compiled, each
   turn (measured: one `cc` per frame).  Set by the effects runner while a loop's turns run. */
extern int lin_io_looping;
/* Write the observed result.  `domain` is what the program's TYPE says the result means (a DT_*,
   or -1 when the type is unknown), so readback decodes with the meaning the compiler computed
   instead of guessing one off a node. */
int net_print(Net *n, int domain);
/* One value observed at `p`, whose DOMAIN the caller states (num / bool / float / string / closure): the
   registry above says what shape that is, and the decoder is the READBACK provider's. */
int net_read_value(Net *n, Port p, int domain, Val *v);
/* where readback writes; NULL = stdout.  A prelude load points it at a sink so that the effects its
   top-level forms perform still run (FFI dispatch happens in readback) without joining the output. */
extern FILE *lin_out;
/* ---- Fold machinery does NOT live here: the `_ffi`/`_op` native fold, its saturation guards and its
   deferral policy all belong to std/drivers/arith.so (a LIN_CAP_PREEMPT driver), reached through
   LinDriver.{claim,reduce}.  A driver that needs a concrete operand forces it with net_force.  The core keeps
   the four correct rules and the mechanisms a driver needs to pre-empt them; with no driver loaded the same
   programs still reduce exactly, by plain β of the pure-Lin fallback bodies. ---- */
/* ---- Shared on-net FFI decoder (std/runtime/decoder.c): driver plugins reuse the one arg-spine / DUP-hop walker for the `_ffi` `_cl`-spine decode ---- */
Port net_dhop(Net *n, Port p);                          /* deref a DUP(port0) chain */
/* How many times a reader arrived at a fan's PRINCIPAL and had to pick a copy (src/io.c).  A fold whose operand
   reads moved it read a value that is one per copy, not one value, and must not compute a shared result. */
/* THE CONSTRUCTOR REGISTRY.  A datatype's constructor states which it is in the net -- its body is
   `((\_c (d_i f1..fk)) ID)` and a match branch for it `((\_m BRANCH) ID)`, redexes that beta away -- and ID
   names an entry here: the datatype, the constructor, its index among the m constructors and its k fields.
   Drivers and readback ask by ID; nothing in the core's reduction depends on it. */
typedef struct { const char *dt, *name; int m, i, k; const char *fdesc; int prog; } LinCtor;   /* prog: declared by the program, not the library */
int64_t lin_ctor_register(const char *dt, const char *name, int m, int i, int k);   /* its ID, >= 1 */
const LinCtor *lin_ctor_info(int64_t id);                                          /* NULL: no such ID */
int64_t lin_ctor_lookup(const char *name);
extern int lin_ctor_prog;   /* set by the loader: a constructor registered now is the program's (it wins a lookup by name) */
extern int lin_ctor_std;    /* set by the loader: the library is being read, and a constructor name there is the library's */
/* The core's own list datatype (src/main.c, builtin_list): its constructors' IDs, 0 before it is declared. */
extern int64_t lin_list_cons_id, lin_list_nil_id;
/* The constructor's FIELD TYPES as descriptors (type_desc), concatenated: what lets a reader print a value of a
   declared datatype by its type alone, markers or not.  NULL until stated. */
void lin_ctor_set_fdesc(int64_t id, const char *fdesc);
/* The observed result's type as a descriptor (NULL: none): set beside the domain (main.c, an artifact's load). */
extern const char *lin_result_desc;
/* One layer of a value of an m-constructor datatype, `\d0..\d(m-1). (d_i f1..fk)`, read with forcing: writes i
   and up to kmax fields (in order) and returns k, or -1 when `p` is not such a layer. */
int net_read_scott(Net *n, Port p, int m, int *idx, Port *fields, int kmax);
/* Called by the reader for a match pattern naming no declared constructor yet: a module that declares it is
   loaded then (main.c's lazy modules), so the branch states its constructor as it would have. */
extern void (*lin_ctor_demand)(const char *name);                                         /* 0: not a constructor */
extern int64_t lin_fan_ambiguous;
extern int lin_fan_undecided;            /* the first un-chosen fan whose principal a crossing walk reached (-1: none) */
void lin_fan_choose(int node, int port);  /* read the superposition at `node` as its copy `port` (1 or 2) */
void lin_fan_unchoose_all(void);
/* follow the copy a walk came down (src/io.c, FOLLOWING THE COPY A WALK CAME DOWN): on between begin and end */
void lin_fan_follow_begin(void);
void lin_fan_follow_end(void);
int  lin_fan_follow_mark(void);
void lin_fan_follow_cut(int mark);
/* A READ THAT MUST NOT SPECULATE (src/io.c, CHOOSING A COPY).  `lin_read_at` is the level of the redex whose operands
   are being read (-1: no such read).  A crossing walk that reaches the principal of a fan nobody chose, from a fan
   whose sharing point does not enclose that level, sets `lin_read_crossed`, and the read forces nothing from then on:
   the value there is one per copy, and copy 1 may be a copy no one needs -- whose computation need not end.  That
   walk also STOPS at the fan (it returns the fan's principal, which reads as no value). */
extern int lin_read_at, lin_read_crossed;
Port net_dup_hop(Net *n, Port p);                       /* deref it the way an arriving port implies */
int  net_ffi_fn(Net *n, Port p, char *fn, int fnmax);   /* fn name of a _ffi closure */
int  net_ffi_header(Net *n, Port lam, Port *fnp, Port *argp); /* dig \_ffi.\_ret.((_ffi fn) args) */
void lin_pair_fold_register(uint32_t (*shape)(const Net *n, Port p1, Port p2)); /* a fold driver's own notion, so `_op`/`_ffi` shapes stay out of the core */
/* The operand list of a saturated closure.  `doms[i]` is the DOMAIN slot i is expected to be (the last
   entry repeats): the caller states it, and a slot that is not in that domain -- including one that is
   not concrete YET -- is left undecoded, which is how a fold tells "not ready" from "not my redex".  The
   CELL shape is the language's one cons encoding (LIN_ENC_CONS), so what varies is what slots MEAN. */
int  net_ffi_args(Net *n, Port lam, const int *doms, int ndoms, Val *vals, int max);
int  net_spine_args(Net *n, Port argp, const int *doms, int ndoms, Val *vals, int max);
/* A LIST'S REST, HANDED OVER FLAT.  While the spine walk above forces a list's tail it names the cell slot the tail
   hangs from (lin_flat_use); a driver that computes that tail as a list of words -- the function compiler, whose
   unit already holds them in a block chain -- may give the walk the words themselves (lin_flat_put) and the tail
   the list's end, instead of building every element in the net for the walk to read straight back.  Only a walk
   that holds the list alone asks (nothing else can see the end it is given).  A frame of pixels for an FFI call
   is the case it is for: 64k numerals a frame, each a chain of bit cells, is most of what drawing one cost. */
extern Port lin_flat_use;
void lin_flat_put(Port use, int64_t *vals, int64_t n);   /* takes vals (malloc'd) */
int  net_spine_slots(Net *n, Port argp); /* operand count of a cell-spine (-1: not a cons spine) */
/* !=0 while def_precompile reduces an open body: a driver must not fold there, since the operands are free vars
   that never become concrete and a baked closure would capture a stale value */
extern int lin_precompile_depth;
int lin_reduce_nested(void);   /* inside a force made from within a reduction: someone above holds ports of this net */
/* !=0 while the AOT build is partially evaluating: a driver must not bake anything the
   program would observe at RUN time (e.g. a (lin_folds) probe) into the artifact */
extern int lin_build_depth;
/* !=0 while net_print observes the result (src/io.c).  What it forces under a binder of the function it prints is
   stuck on that binder for good -- nothing will ever apply the function -- so a driver must not trade a fold that
   waits for the variable for its pure-Lin body there: that body is a recursion on the variable, whose normal form
   is infinite, and the printer would unfold it for ever (std/drivers/arith.c, operands_open). */
extern int lin_readback_depth;
/* THE ONE BUILD-PURITY GATE (src/io.c), asked by every dispatch path before PERFORMING a call: while a
   build marker is up it refuses any call the caller did not declare pure and no declared-pure provider
   supplies -- the environment (`getenv`), the file system, the process, the DRIVER SET (`(get_driver)`:
   an artifact runs prelude-free, so the build host's strategies must never be baked into it), the
   REDUCTION (`lin_folds`), or a foreign symbol nobody declared.  The call is not made, its redex stays in
   the net for the artifact to make at run time from its own environment, and `lin_build_observed` counts
   the refusals: non-zero means the build observed something, and the FIRST one was reported on stderr,
   naming the symbol. */
int lin_build_gate(const char *fn, int pure);
extern int lin_build_observed;
Port net_alloc_scott(Net *n, int64_t k); Port net_alloc_scott_at(Net *n, int64_t k, Scope lvl); Port net_alloc_bool(Net *n, int v);
Port net_alloc_list_nil(Net *n);   /* the end of a list (the core's list datatype's `nil`) */
Port net_alloc_float(Net *n, double d);
/* Float boxes are net structure like any other; the TABLE behind the index is a driver's
   (std/drivers/values.c, the DT_FLOAT provider), reached through net_box_value /
   net_unbox_value.  net_alloc_float / net_read_float below are thin calls into it. */

/* ---------------- goi ---------------- */
long long goi_det(Net *n);

/* ---------------- main / defs ---------------- */
typedef struct { const char *name; Term *term, *expanded, *raw; Scheme sch; int typed, rec;
                 Net *compiled; int comp_tried;
                 int typing; Scheme hole;           /* typing: its type is being inferred (mutual recursion reaches it) */
                 Term *expanded_sh;
                 const char *file; int line;        /* where it was defined, for its errors */
                int std;                           /* the standard library's own (see LIBRARY NAMES) */
                int prog; } Def;                   /* made by the program, not the library (a lazy module's export never shadows it) */          /* its expansion inside an operator's MEANING (main.c: in_meaning) */
extern Def *defs;
extern int ndefs, lin_threads;
Def *def_find(const char *name);
void set_namespace(const char *name); void open_namespace(const char *name);
Term *expand_defs(Term *t);
void eval_form(Term *t);

#endif
