//go:build (tsasm_c || !(linux && amd64)) && cgo
// Portable C11 tree-sitter GLR parser runtime matching src/parser.s and tsasm.h.
// Zero writable static data; every mutable field lives inside TsasmParser.
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#endif
#include "tsasm.h"
#include "tsasm_internal.h"

#if defined(__GNUC__) || defined(__clang__)
#define TS_LIKELY(x)      __builtin_expect(!!(x), 1)
#define TS_UNLIKELY(x)    __builtin_expect(!!(x), 0)
#define TS_NOINLINE       __attribute__((noinline))
#define TS_ALWAYS_INLINE  __attribute__((always_inline)) inline
#define TS_PREFETCH(p)    __builtin_prefetch((p), 0, 3)
#else
#define TS_LIKELY(x)      (x)
#define TS_UNLIKELY(x)    (x)
#define TS_NOINLINE
#define TS_ALWAYS_INLINE  inline
#define TS_PREFETCH(p)    ((void)(p))
#endif

#if (defined(__unix__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__)
#define TS_SETJMP(buf)      _setjmp(buf)
#define TS_LONGJMP(buf, v)  _longjmp((buf), (v))
#else
#define TS_SETJMP(buf)      setjmp(buf)
#define TS_LONGJMP(buf, v)  longjmp((buf), (v))
#endif

enum {
  MAP_MIN     = 128u << 10,
  MAXLINKS    = 8u,
  MAXVERSIONS = 6u,
  MAXSLICEVER = 10u,
  MAXITERS    = 64u,
  N_UNITS     = 6u,
  LEAF_UNITS  = 4u,
  NONE_U32    = 0xFFFFFFFFu,
};

// Growable buffer: ptr, used count (optional), capacity (entries).
typedef struct {
  void *ptr;
  uint32_t n;
  uint32_t cap;
} Buf;

// Stack node (24 bytes, identical layout density to src/parser.s).
typedef struct {
  uint16_t state;
  uint8_t nl;
  uint8_t mark;
  int32_t dyn;
  uint32_t l0;    // link 0 target stack node (or next free node on sfree)
  uint32_t l0t;   // link 0 tree id
  uint32_t pos;   // byte offset
  uint32_t ext;   // extension block index (when nl >= 2)
} SNode;

typedef struct { uint32_t node; uint32_t tree; } SLink;

// Extension block (64 bytes): links 1..7 plus free-list next.
typedef struct {
  SLink links[7];
  uint32_t next;
  uint32_t pad;
} XBlock;

typedef struct { uint32_t node; uint32_t dead; } Head;
typedef struct { uint32_t ver; uint32_t off; uint32_t len; uint32_t pad; } Slice;
typedef struct { uint32_t tree; uint32_t prev; } Cell;
typedef struct { uint32_t node; uint32_t count; uint32_t cell; uint32_t pad; } Iter;

typedef struct {
  uint32_t tree;
  uint32_t ci;
  uint8_t si;
  uint8_t inh_field;
  uint16_t pad;
  int32_t parent;
} EmitFrame;

typedef struct {
  uint32_t a, b, c, d;
} EstkFrame;

typedef struct {
  uint32_t self, link_node, link_tree, existing_node, j, pad0, pad1, pad2;
} AddLinkFrame;

// Tree node fields packed in 4-byte units inside nodes[]:
//   [0]: sym (16) | prod (8) << 16 | extra (8) << 24
//   [1]: start
//   [2]: end
//   [3]: cc (child count; 0 for leaves, which stop here -> LEAF_UNITS = 4)
//   [4]: ci (child index in kids[])
//   [5]: dyn (int32_t dynamic precedence)
static inline uint16_t tree_sym(const uint32_t *nodes, uint32_t id) { return (uint16_t)nodes[id]; }
static inline uint8_t  tree_prod(const uint32_t *nodes, uint32_t id) { return (uint8_t)(nodes[id] >> 16); }
static inline uint8_t  tree_extra(const uint32_t *nodes, uint32_t id) { return (uint8_t)(nodes[id] >> 24); }
static inline uint32_t tree_start(const uint32_t *nodes, uint32_t id) { return nodes[id + 1]; }
static inline uint32_t tree_end(const uint32_t *nodes, uint32_t id) { return nodes[id + 2]; }
static inline uint32_t tree_cc(const uint32_t *nodes, uint32_t id) { return nodes[id + 3]; }
static inline uint32_t tree_ci(const uint32_t *nodes, uint32_t id) { return nodes[id + 4]; }
static inline int32_t  tree_dyn(const uint32_t *nodes, uint32_t id) {
  return nodes[id + 3] ? (int32_t)nodes[id + 5] : 0;
}

struct TsasmParser {
  // Hot arenas
  uint32_t *nodes;  uint32_t nn, ncap;
  uint32_t *kids;   uint32_t nk, kcap;
  SNode    *sn;     uint32_t snn, sncap;
  XBlock   *xb;     uint32_t xn, xbcap;
  Head     *heads;  uint32_t nh, hcap;
  Slice    *slices; uint32_t nsl, slcap;
  Cell     *cells;  uint32_t ncell, cellcap;
  uint32_t *slk;    uint32_t nslk, slkcap;
  TsasmNode *out;   uint32_t outn, outcap;
  EstkFrame *estk;  uint32_t estkn, estkcap;

  const uint8_t *src;
  uint32_t srclen;
  int32_t finished;
  uint32_t lastpos;

  // Token cache
  uint32_t tokvalid;
  uint32_t tsym;
  uint32_t tstart;
  uint32_t tend;
  uint32_t tpos;
  uint32_t tkw;
  uint32_t tpstate;

  // Shared last-shifted leaf
  uint32_t leaf;
  uint32_t leafkey;
  uint32_t leafstart;
  uint32_t leafend;

  // Free lists & budgets
  uint32_t sfree;
  uint32_t xfree;
  uint32_t ni;
  uint32_t navail;
  uint32_t nodelim;
  int64_t  steps;
  uint64_t memused;
  uint64_t memlimit;
  uint64_t retain;

  struct TsasmLanguage L;
  Iter iters[MAXITERS];
  jmp_buf abort_jmp;
};

static inline void p_set_navail(TsasmParser *p) {
  p->navail = p->ncap < p->nodelim ? p->ncap : p->nodelim;
}

static TS_NOINLINE void p_abort(TsasmParser *p, int code) {
  TS_LONGJMP(p->abort_jmp, code);
}

static void p_free_buf(void *ptr, uint64_t bytes) {
  if (!ptr) return;
#if defined(__unix__) || defined(__APPLE__)
  if (bytes >= MAP_MIN) {
    munmap(ptr, (size_t)bytes);
    return;
  }
#else
  (void)bytes;
#endif
  free(ptr);
}

static TS_NOINLINE void p_grow_raw(TsasmParser *p, void **ptrp, uint32_t *capp,
                                   uint32_t need, uint64_t elem_size) {
  uint32_t old_cap = *capp;
  uint32_t cap = old_cap < 256u ? 256u : old_cap;
  while (cap < need) {
    if (cap > 0x7FFFFFFFu) p_abort(p, TSASM_ERR_LIMIT);
    cap <<= 1;
  }
  uint64_t add_bytes = (uint64_t)(cap - old_cap) * elem_size;
  if (add_bytes > p->memlimit || p->memused > p->memlimit - add_bytes) {
    p_abort(p, TSASM_ERR_LIMIT);
  }
  uint64_t old_bytes = (uint64_t)old_cap * elem_size;
  uint64_t new_bytes = (uint64_t)cap * elem_size;
  void *old_ptr = *ptrp;
  void *new_ptr = NULL;

#if defined(__unix__) || defined(__APPLE__)
  if (new_bytes < MAP_MIN) {
    new_ptr = realloc(old_ptr, (size_t)new_bytes);
    if (!new_ptr) p_abort(p, TSASM_ERR_NOMEM);
  } else if (old_bytes >= MAP_MIN) {
#if defined(__linux__)
    new_ptr = mremap(old_ptr, (size_t)old_bytes, (size_t)new_bytes, MREMAP_MAYMOVE);
    if (new_ptr == MAP_FAILED) p_abort(p, TSASM_ERR_NOMEM);
#else
    new_ptr = mmap(NULL, (size_t)new_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (new_ptr == MAP_FAILED) p_abort(p, TSASM_ERR_NOMEM);
    if (old_bytes) memcpy(new_ptr, old_ptr, (size_t)old_bytes);
    munmap(old_ptr, (size_t)old_bytes);
#endif
  } else {
    new_ptr = mmap(NULL, (size_t)new_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (new_ptr == MAP_FAILED) p_abort(p, TSASM_ERR_NOMEM);
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    (void)madvise(new_ptr, (size_t)new_bytes, MADV_HUGEPAGE);
#endif
    if (old_bytes) memcpy(new_ptr, old_ptr, (size_t)old_bytes);
    free(old_ptr);
  }
#else
  new_ptr = realloc(old_ptr, (size_t)new_bytes);
  if (!new_ptr) p_abort(p, TSASM_ERR_NOMEM);
#endif

  *ptrp = new_ptr;
  *capp = cap;
  p->memused += add_bytes;
}

#define P_GROW(p, field, capfield, need, esz) \
  p_grow_raw((p), (void **)&(p)->field, &(p)->capfield, (need), (esz))

static void p_release_work(TsasmParser *p) {
#define REL(field, capfield, esz) do { \
    p_free_buf((p)->field, (uint64_t)(p)->capfield * (esz)); \
    (p)->field = NULL; (p)->capfield = 0; \
  } while (0)
  REL(nodes,  ncap,    4u);
  REL(kids,   kcap,    4u);
  REL(estk,   estkcap, sizeof(EstkFrame));
  REL(sn,     sncap,   sizeof(SNode));
  REL(xb,     xbcap,   sizeof(XBlock));
  REL(heads,  hcap,    sizeof(Head));
  REL(slices, slcap,   sizeof(Slice));
  REL(cells,  cellcap, sizeof(Cell));
  REL(slk,    slkcap,  4u);
#undef REL
  p->navail = 0;
  p->memused = (uint64_t)p->outcap * sizeof(TsasmNode);
}

static void p_release(TsasmParser *p) {
  p_release_work(p);
  p_free_buf(p->out, (uint64_t)p->outcap * sizeof(TsasmNode));
  p->out = NULL;
  p->outcap = 0;
  p->memused = 0;
}

static TS_NOINLINE void p_grow_nodes(TsasmParser *p) {
  uint32_t need = p->nn + N_UNITS;
  if (need > p->nodelim) p_abort(p, TSASM_ERR_LIMIT);
  if (need > p->ncap) P_GROW(p, nodes, ncap, need, 4u);
  p_set_navail(p);
}

static TS_ALWAYS_INLINE uint32_t p_alloc_tree(TsasmParser *p, uint32_t units) {
  if (TS_UNLIKELY(p->nn + N_UNITS > p->navail)) p_grow_nodes(p);
  uint32_t id = p->nn;
  p->nn = id + units;
  return id;
}

static TS_NOINLINE void p_grow_kids(TsasmParser *p, uint32_t add) {
  uint32_t need = p->nk + add;
  if (need < p->nk) p_abort(p, TSASM_ERR_LIMIT);
  P_GROW(p, kids, kcap, need, 4u);
}

static TS_NOINLINE void p_grow_estk(TsasmParser *p, uint32_t need) {
  P_GROW(p, estk, estkcap, need, sizeof(EstkFrame));
}

static TS_ALWAYS_INLINE void p_step(TsasmParser *p) {
  if (TS_UNLIKELY(--p->steps < 0)) p_abort(p, TSASM_ERR_LIMIT);
}

// ---------------------------------------------------------------------------
// Lexing & token cache
// ---------------------------------------------------------------------------
static int p_lex(TsasmParser *p, uint32_t state, uint32_t pos) {
  p->tpos = pos;
  p->tpstate = state;
  uint32_t lstate = p->L.lex_state[state];
  TsasmLexToken tok = p->L.lex_main(p->src, pos, p->srclen, lstate);
  if (tok.sym < 0) {
    p->tokvalid = 0;
    return 0;
  }
  uint32_t sym = (uint32_t)tok.sym;
  p->tstart = tok.start;
  p->tend = tok.end;
  p->tkw = 0;
  if (sym == p->L.word && p->L.lex_keyword != NULL) {
    TsasmLexToken kw = p->L.lex_keyword(p->src, tok.start, p->srclen);
    if (kw.sym >= 0) {
      p->tkw = 1;
      if (kw.end == tok.end) {
        uint32_t kwsym = (uint32_t)kw.sym;
        uint16_t ai = p->L.parse_table[(size_t)state * p->L.nsym + kwsym];
        if (ai != 0) {
          sym = kwsym;
        } else {
          uint32_t rset = p->L.reserved_set[state];
          uint64_t bits = p->L.reserved_bits[(size_t)rset * p->L.rwords + (kwsym >> 6)];
          if ((bits >> (kwsym & 63u)) & 1ull) {
            sym = kwsym;
          }
        }
      }
    }
  }
  p->tsym = sym;
  p->tokvalid = 1;
  return 1;
}

static TS_ALWAYS_INLINE int p_can_reuse(const TsasmParser *p, uint32_t state) {
  uint32_t sym = p->tsym;
  uint16_t ai = p->L.parse_table[(size_t)state * p->L.nsym + sym];
  uint64_t hdr = p->L.actions[ai];
  if ((hdr & 0xFFu) != 0) {
    uint32_t ps = p->tpstate;
    if (p->L.lex_state[ps] == p->L.lex_state[state] &&
        p->L.reserved_set[ps] == p->L.reserved_set[state]) {
      if (sym != p->L.word) return 1;
      if (p->tkw == 0 && ps == state) return 1;
    }
  }
  if (p->tend == p->tstart && sym != 0) return 0;
  return (int)((hdr >> 8) & 1u);
}

// ---------------------------------------------------------------------------
// Stack nodes, extension blocks, and mark-and-sweep GC
// ---------------------------------------------------------------------------
static inline void p_gc_mark(TsasmParser *p, uint32_t node, uint32_t *msp) {
  SNode *sn = p->sn;
  if (sn[node].mark) return;
  sn[node].mark = 1;
  uint32_t frames = (*msp + 4u) >> 2;
  if (TS_UNLIKELY(frames > p->estkcap)) p_grow_estk(p, frames);
  uint32_t *mstk = (uint32_t *)p->estk;
  mstk[(*msp)++] = node;
}

static TS_NOINLINE void p_gc(TsasmParser *p) {
  SNode *sn = p->sn;
  sn[0].mark = 1;
  uint32_t msp = 0;
  for (uint32_t d = 0; d < p->nh; d++) {
    p_gc_mark(p, p->heads[d].node, &msp);
    while (msp) {
      uint32_t cur = ((uint32_t *)p->estk)[--msp];
      uint32_t nl = sn[cur].nl;
      if (nl == 0) continue;
      p_gc_mark(p, sn[cur].l0, &msp);
      if (nl > 1) {
        const SLink *ex = p->xb[sn[cur].ext].links;
        for (uint32_t k = 0; k < nl - 1; k++) {
          p_gc_mark(p, ex[k].node, &msp);
        }
      }
    }
  }
  uint32_t fl = 0;
  uint32_t live = 0;
  XBlock *xb = p->xb;
  for (uint32_t i = p->snn; --i > 0;) {
    SNode *s = &sn[i];
    if (s->mark) {
      s->mark = 0;
      live++;
    } else {
      if (s->nl > 1) {
        uint32_t xi = s->ext;
        xb[xi].next = p->xfree;
        p->xfree = xi;
        s->nl = 0;
      }
      s->l0 = fl;
      fl = i;
    }
  }
  sn[0].mark = 0;
  p->sfree = fl;
  uint32_t half = p->snn - (p->snn >> 1);
  if (live + 1u > half) {
    P_GROW(p, sn, sncap, p->sncap + 1u, sizeof(SNode));
  }
}

static TS_NOINLINE uint32_t p_snode_slow(TsasmParser *p) {
  for (;;) {
    if (p->sfree) {
      uint32_t id = p->sfree;
      p->sfree = p->sn[id].l0;
      return id;
    }
    if (p->snn < p->sncap) {
      return p->snn++;
    }
    p_gc(p);
  }
}

static TS_ALWAYS_INLINE uint32_t p_snode_alloc(TsasmParser *p) {
  uint32_t id = p->sfree;
  if (TS_LIKELY(id != 0)) {
    p->sfree = p->sn[id].l0;
    return id;
  }
  return p_snode_slow(p);
}

static uint32_t p_ext_new(TsasmParser *p) {
  if (p->xfree) {
    uint32_t id = p->xfree;
    p->xfree = p->xb[id].next;
    return id;
  }
  if (p->xn >= p->xbcap) P_GROW(p, xb, xbcap, p->xn + 1u, sizeof(XBlock));
  return p->xn++;
}

static inline SLink *p_link_addr(TsasmParser *p, uint32_t node, uint32_t idx) {
  SNode *s = &p->sn[node];
  if (idx == 0) return (SLink *)&s->l0;
  return &p->xb[s->ext].links[idx - 1u];
}

static inline void p_push(TsasmParser *p, uint32_t ver, uint32_t tree, uint16_t state) {
  uint32_t id = p_snode_alloc(p);
  uint32_t prev = p->heads[ver].node;
  p->heads[ver].node = id;
  SNode *sn = p->sn;
  SNode *n = &sn[id];
  n->state = state;
  n->nl = 1;
  n->mark = 0;
  n->l0 = prev;
  n->l0t = tree;
  n->ext = 0;
  const uint32_t *nodes = p->nodes;
  n->pos = tree_end(nodes, tree);
  n->dyn = sn[prev].dyn + tree_dyn(nodes, tree);
}

static TS_ALWAYS_INLINE void p_shift_leaf(TsasmParser *p, uint32_t ver, uint16_t state,
                                          uint32_t sym, uint32_t extra) {
  if (sym == 0) extra = 1;
  uint32_t key = sym | (extra << 24);
  uint32_t tstart = p->tstart;
  uint32_t tend = p->tend;
  uint32_t leaf = p->leaf;
  if (!leaf || p->leafkey != key || p->leafstart != tstart || p->leafend != tend) {
    leaf = p_alloc_tree(p, LEAF_UNITS);
    uint32_t *n = &p->nodes[leaf];
    n[0] = key;
    n[1] = tstart;
    n[2] = tend;
    n[3] = 0;
    p->leaf = leaf;
    p->leafkey = key;
    p->leafstart = tstart;
    p->leafend = tend;
  }
  uint32_t id = p_snode_alloc(p);
  SNode *sn = p->sn;
  uint32_t prev = p->heads[ver].node;
  p->heads[ver].node = id;
  SNode *s = &sn[id];
  s->state = state;
  s->nl = 1;
  s->mark = 0;
  s->l0 = prev;
  s->l0t = leaf;
  s->ext = 0;
  s->pos = tend;
  s->dyn = sn[prev].dyn;
}

static uint32_t p_add_version(TsasmParser *p, uint32_t node) {
  uint32_t v = p->nh;
  if (TS_UNLIKELY(v + 1u > p->hcap)) P_GROW(p, heads, hcap, v + 1u, sizeof(Head));
  p->heads[v].node = node;
  p->heads[v].dead = 0;
  p->nh = v + 1u;
  return v;
}

static inline void p_remove_version(TsasmParser *p, uint32_t v) {
  uint32_t nh = --p->nh;
  Head *h = p->heads;
  for (uint32_t i = v; i < nh; i++) h[i] = h[i + 1u];
}

static inline void p_renumber(TsasmParser *p, uint32_t v1, uint32_t v2) {
  p->heads[v2] = p->heads[v1];
  p_remove_version(p, v1);
}

static inline int p_link_equiv(const TsasmParser *p, uint32_t na, uint32_t ta,
                               uint32_t nb, uint32_t tb) {
  if (ta == tb) return 1;
  const uint32_t *nodes = p->nodes;
  const uint32_t *a = &nodes[ta], *b = &nodes[tb];
  if ((uint16_t)a[0] != (uint16_t)b[0]) return 0;
  if ((a[0] >> 24) != (b[0] >> 24)) return 0;
  if (a[3] != b[3]) return 0;
  if (a[2] - a[1] != b[2] - b[1]) return 0;
  const SNode *sn = p->sn;
  return (a[1] - sn[na].pos) == (b[1] - sn[nb].pos);
}

static int p_subtree_compare(TsasmParser *p, uint32_t a, uint32_t b) {
  uint32_t sp = 0;
  for (;;) {
    p_step(p);
    const uint32_t *nodes = p->nodes;
    const uint32_t *la = &nodes[a], *rb = &nodes[b];
    uint16_t sa = (uint16_t)la[0], sb = (uint16_t)rb[0];
    if (sa != sb) return sa < sb ? -1 : 1;
    uint32_t ca = la[3], cb = rb[3];
    if (ca != cb) return ca < cb ? -1 : 1;
    if (ca != 0) {
      if (TS_UNLIKELY(sp + ca > p->estkcap)) p_grow_estk(p, sp + ca);
      EstkFrame *st = p->estk;
      const uint32_t *kids = p->kids;
      uint32_t cia = la[4], cib = rb[4];
      for (uint32_t k = ca; k-- > 0;) {
        st[sp].a = kids[cia + k];
        st[sp].b = kids[cib + k];
        sp++;
      }
    }
    if (sp == 0) return 0;
    sp--;
    a = p->estk[sp].a;
    b = p->estk[sp].b;
  }
}

static void p_add_link(TsasmParser *p, uint32_t self, uint32_t link_node, uint32_t link_tree) {
  uint32_t depth = 0;
  uint32_t ex_node = 0;
  uint32_t j = 0;

call_entry:
  p_step(p);
  if (link_node == self) goto ret_frame;
  for (uint32_t i = 0;; i++) {
    uint32_t nl = p->sn[self].nl;
    if (i >= nl) {
      if (nl >= MAXLINKS) goto ret_frame;
      if (nl == 1) {
        uint32_t xi = p_ext_new(p);
        p->sn[self].ext = xi;
      }
      SLink *slot = p_link_addr(p, self, nl);
      slot->node = link_node;
      slot->tree = link_tree;
      p->sn[self].nl = (uint8_t)(nl + 1u);
      goto update_dyn;
    }
    SLink *ex = p_link_addr(p, self, i);
    ex_node = ex->node;
    if (!p_link_equiv(p, ex_node, ex->tree, link_node, link_tree)) continue;
    if (ex_node == link_node) {
      int32_t old_d = tree_dyn(p->nodes, ex->tree);
      int32_t new_d = tree_dyn(p->nodes, link_tree);
      if (new_d > old_d) {
        ex->tree = link_tree;
        p->sn[self].dyn = p->sn[link_node].dyn + new_d;
      }
      goto ret_frame;
    }
    if (p->sn[ex_node].pos == p->sn[link_node].pos &&
        p->sn[ex_node].state == p->sn[link_node].state) {
      j = 0;
    rloop:
      if (j >= p->sn[link_node].nl) goto update_dyn;
      if (TS_UNLIKELY(depth * 2u + 2u > p->estkcap)) p_grow_estk(p, depth * 2u + 2u);
      AddLinkFrame *fr = &((AddLinkFrame *)p->estk)[depth++];
      fr->self = self;
      fr->link_node = link_node;
      fr->link_tree = link_tree;
      fr->existing_node = ex_node;
      fr->j = j;
      SLink *sub = p_link_addr(p, link_node, j);
      self = ex_node;
      link_node = sub->node;
      link_tree = sub->tree;
      goto call_entry;
    }
  }

update_dyn: {
    int32_t d = p->sn[link_node].dyn + tree_dyn(p->nodes, link_tree);
    if (d > p->sn[self].dyn) p->sn[self].dyn = d;
  }

ret_frame:
  if (depth == 0) return;
  {
    AddLinkFrame *fr = &((AddLinkFrame *)p->estk)[--depth];
    self = fr->self;
    link_node = fr->link_node;
    link_tree = fr->link_tree;
    ex_node = fr->existing_node;
    j = fr->j + 1u;
    goto rloop;
  }
}

static int p_merge(TsasmParser *p, uint32_t a, uint32_t b) {
  Head *h = p->heads;
  if (h[a].dead || h[b].dead) return 0;
  uint32_t na = h[a].node, nb = h[b].node;
  const SNode *sn = p->sn;
  if (sn[na].pos != sn[nb].pos || sn[na].state != sn[nb].state) return 0;
  for (uint32_t i = 0; i < p->sn[p->heads[b].node].nl; i++) {
    uint32_t cur_b = p->heads[b].node;
    SLink lnk = *p_link_addr(p, cur_b, i);
    p_add_link(p, p->heads[a].node, lnk.node, lnk.tree);
  }
  p_remove_version(p, b);
  return 1;
}

// Place a reduced parent node on base as a new version (or merge into an earlier live head).
// Returns 1 if merged, 0 if a new stack node *out_snode was created.
static int p_rf_place(TsasmParser *p, uint32_t base, uint16_t state, int32_t dyn,
                      uint32_t parent, uint32_t pos, uint32_t ver, uint32_t *out_snode) {
  SNode *sn = p->sn;
  Head *h = p->heads;
  uint32_t nh = p->nh;
  for (uint32_t i = 0; i < nh; i++) {
    if (i == ver || h[i].dead) continue;
    uint32_t hn = h[i].node;
    if (sn[hn].pos == pos && sn[hn].state == state) {
      p_add_link(p, hn, base, parent);
      return 1;
    }
  }
  uint32_t id = p_snode_alloc(p);
  sn = p->sn;
  SNode *s = &sn[id];
  s->state = state;
  s->nl = 1;
  s->mark = 0;
  s->dyn = dyn;
  s->l0 = base;
  s->l0t = parent;
  s->pos = pos;
  s->ext = 0;
  *out_snode = id;
  return 0;
}

// ---------------------------------------------------------------------------
// p_pop / p_pop_slice: stack__iter for general GSS reductions and accept
// ---------------------------------------------------------------------------
static void p_pop_slice(TsasmParser *p, uint32_t node, uint32_t cell) {
  uint32_t len = 0;
  const Cell *cells = p->cells;
  for (uint32_t c = cell; c != 0; c = cells[c].prev) len++;
  uint32_t cost = len >> 4;
  p->steps -= (int64_t)cost;
  if (TS_UNLIKELY(p->steps < 0)) p_abort(p, TSASM_ERR_LIMIT);

  uint32_t off = p->nslk;
  uint32_t end = off + len;
  if (TS_UNLIKELY(end > p->slkcap)) P_GROW(p, slk, slkcap, end, 4u);
  p->nslk = end;
  cells = p->cells;
  uint32_t *slk = p->slk;
  uint32_t w = off;
  for (uint32_t c = cell; c != 0; c = cells[c].prev) slk[w++] = cells[c].tree;

  uint32_t nsl = p->nsl;
  if (TS_UNLIKELY(nsl + 1u > p->slcap)) P_GROW(p, slices, slcap, nsl + 1u, sizeof(Slice));
  Slice *sl = p->slices;
  Head *h = p->heads;
  uint32_t pos = nsl;
  uint32_t ver = 0;
  int found = 0;
  for (uint32_t i = nsl; i-- > 0;) {
    uint32_t v = sl[i].ver;
    if (h[v].node == node) {
      pos = i + 1u;
      ver = v;
      found = 1;
      for (uint32_t k = nsl; k > pos; k--) sl[k] = sl[k - 1u];
      break;
    }
  }
  if (!found) {
    ver = p_add_version(p, node);
    sl = p->slices;
  }
  sl[pos].ver = ver;
  sl[pos].off = off;
  sl[pos].len = len;
  p->nsl = nsl + 1u;
}

static inline void p_pop_step(TsasmParser *p, Iter *it, SLink lnk) {
  it->node = lnk.node;
  uint32_t c = p->ncell;
  if (TS_UNLIKELY(c >= p->cellcap)) P_GROW(p, cells, cellcap, c + 1u, sizeof(Cell));
  p->cells[c].tree = lnk.tree;
  p->cells[c].prev = it->cell;
  it->cell = c;
  p->ncell = c + 1u;
  if (!tree_extra(p->nodes, lnk.tree)) it->count++;
}

static void p_pop(TsasmParser *p, uint32_t ver, int32_t goal) {
  p->nsl = 0;
  p->nslk = 0;
  p->ncell = 1;
  p->iters[0].node = p->heads[ver].node;
  p->iters[0].count = 0;
  p->iters[0].cell = 0;
  p->ni = 1;
  while (p->ni) {
    uint32_t size = p->ni;
    for (uint32_t i = 0; i < size;) {
      p_step(p);
      Iter *it = &p->iters[i];
      uint32_t node = it->node;
      uint32_t nl = p->sn[node].nl;
      int do_pop = (goal >= 0) ? ((int32_t)it->count == goal) : (nl == 0);
      int do_stop = (goal >= 0 && do_pop) || (nl == 0);
      if (do_pop) p_pop_slice(p, node, it->cell);
      if (do_stop) {
        size--;
        uint32_t ni = --p->ni;
        for (uint32_t k = i; k < ni; k++) p->iters[k] = p->iters[k + 1u];
        continue;
      }
      for (uint32_t j = 1; j < nl; j++) {
        if (p->ni >= MAXITERS) continue;
        uint32_t k = p->ni++;
        p->iters[k] = p->iters[i];
        SLink lnk = *p_link_addr(p, node, j);
        p_pop_step(p, &p->iters[k], lnk);
      }
      SLink l0 = *p_link_addr(p, node, 0);
      p_pop_step(p, &p->iters[i], l0);
      i++;
    }
  }
}

static uint32_t p_strip(const TsasmParser *p, uint32_t off, uint32_t len) {
  const uint32_t *slk = p->slk;
  const uint32_t *nodes = p->nodes;
  while (len && tree_extra(nodes, slk[off + len - 1u])) len--;
  return len;
}

static uint32_t p_build(TsasmParser *p, uint32_t off, uint32_t count, uint32_t basepos, uint64_t act) {
  if (TS_UNLIKELY(p->nk + count > p->kcap)) p_grow_kids(p, count);
  uint32_t id = p_alloc_tree(p, N_UNITS);
  uint32_t *nodes = p->nodes;
  uint32_t *n = &nodes[id];
  uint16_t sym = (uint16_t)(act >> 16);
  uint8_t prod = (uint8_t)(act >> 32);
  n[0] = (uint32_t)sym | ((uint32_t)prod << 16);
  n[3] = count;
  uint32_t ci = p->nk;
  n[4] = ci;
  if (count) {
    uint32_t *kids = p->kids;
    const uint32_t *slk = p->slk;
    int32_t d = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t k = slk[off + i];
      kids[ci + i] = k;
      d += tree_dyn(nodes, k);
    }
    n[5] = (uint32_t)d;
    p->nk = ci + count;
    n[1] = tree_start(nodes, kids[ci]);
    n[2] = tree_end(nodes, kids[ci + count - 1u]);
  } else {
    n[5] = 0;
    n[1] = basepos;
    n[2] = basepos;
  }
  return id;
}

static int p_select(TsasmParser *p, uint32_t left, uint32_t off, uint32_t count) {
  const uint32_t *slk = p->slk;
  const uint32_t *nodes = p->nodes;
  int32_t rd = 0;
  for (uint32_t i = 0; i < count; i++) rd += tree_dyn(nodes, slk[off + i]);
  int32_t ld = (int32_t)nodes[left + 5]; // left always built with N_UNITS; if cc==0, dyn==0
  if (rd != ld) return rd > ld;
  uint32_t lcc = nodes[left + 3];
  if (lcc != count) return count < lcc;
  uint32_t lci = nodes[left + 4];
  for (uint32_t i = 0; i < count; i++) {
    int c = p_subtree_compare(p, p->kids[lci + i], p->slk[off + i]);
    if (c != 0) return c > 0;
  }
  return 0;
}

static int32_t p_reduce_gss(TsasmParser *p, uint32_t ver, uint64_t act) {
  uint32_t init_nh = p->nh;
  uint32_t goal = (uint32_t)((act >> 8) & 0xFFu);
  p_pop(p, ver, (int32_t)goal);
  uint32_t removed = 0;
  uint16_t sym = (uint16_t)(act >> 16);
  int32_t adyn = (int16_t)(act >> 48);

  for (uint32_t i = 0; i < p->nsl; i++) {
    Slice sl = p->slices[i];
    uint32_t slver = sl.ver;
    uint32_t sv = slver - removed;
    if (sv > MAXSLICEVER) {
      p_remove_version(p, sv);
      removed++;
      while (i + 1u < p->nsl && p->slices[i + 1u].ver == slver) i++;
      continue;
    }
    uint32_t boff = sl.off, blen = sl.len;
    uint32_t bn = p_strip(p, boff, blen);
    uint32_t basepos = p->sn[p->heads[sv].node].pos;
    uint32_t parent = p_build(p, boff, bn, basepos, act);
    while (i + 1u < p->nsl && p->slices[i + 1u].ver == slver) {
      i++;
      Slice alt = p->slices[i];
      uint32_t an = p_strip(p, alt.off, alt.len);
      if (p_select(p, parent, alt.off, an)) {
        parent = p_build(p, alt.off, an, basepos, act);
        boff = alt.off;
        bn = an;
        blen = alt.len;
      }
    }
    if (p->nodes[parent + 3] != 0) {
      p->nodes[parent + 5] = (uint32_t)((int32_t)p->nodes[parent + 5] + adyn);
    }
    uint16_t bstate = p->sn[p->heads[sv].node].state;
    uint16_t next = p->L.parse_table[(size_t)bstate * p->L.nsym + sym];
    p_push(p, sv, parent, next);
    for (uint32_t k = bn; k < blen; k++) {
      p_push(p, sv, p->slk[boff + k], next);
    }
    for (uint32_t j = 0; j < sv; j++) {
      if (j == ver) continue;
      if (p_merge(p, j, sv)) { removed++; break; }
    }
  }
  return p->nh > init_nh ? (int32_t)init_nh : -1;
}

// ---------------------------------------------------------------------------
// p_reduce_fast: single-link + single-fork fast paths (mirrors src/parser.s)
// Returns: version >= 0, -1 if merged, -2 to fall back to p_reduce_gss.
// ---------------------------------------------------------------------------
static TS_NOINLINE int32_t p_reduce_fast(TsasmParser *p, uint32_t ver, uint64_t act, int single) {
  int inplace = (p->nh == 1) ? single : 0;
  if (p->nh > 1 && p->nh >= MAXSLICEVER) return -2;

  uint32_t cc = (uint32_t)((act >> 8) & 0xFFu);
  uint16_t sym = (uint16_t)(act >> 16);
  uint8_t prod = (uint8_t)(act >> 32);
  int32_t adyn = (int16_t)(act >> 48);

  // Quick path: cc > 0, fits in kids, no extras, 0 or 1 fork node.
  if (cc > 0 && p->nk + cc <= p->kcap) {
    SNode *sn = p->sn;
    uint32_t *nodes = p->nodes;
    uint32_t *kids = p->kids;
    uint32_t head = p->heads[ver].node;
    uint32_t cur = head;
    uint32_t wi = p->nk + cc;
    int32_t cdyn = 0;
    uint32_t rem = cc;
    int saw_extra = 0;
    uint32_t fork_node = NONE_U32;
    uint32_t fork_d = 0;

    if (sn[head].nl > 1) {
      fork_node = head;
      fork_d = 0;
    } else {
      while (rem) {
        if (sn[cur].nl != 1) {
          if (sn[cur].nl > 1) {
            fork_node = cur;
            fork_d = cc - rem;
          } else {
            saw_extra = 1; // 0 links -> general path
          }
          break;
        }
        uint32_t tr = sn[cur].l0t;
        cur = sn[cur].l0;
        if (tree_extra(nodes, tr)) {
          saw_extra = 1;
          break;
        }
        kids[--wi] = tr;
        cdyn += tree_dyn(nodes, tr);
        rem--;
      }
    }

    if (!saw_extra && fork_node == NONE_U32) {
      // Single-link, no-extra path succeeded in one pass; cur = base node.
      uint32_t parent = p_alloc_tree(p, N_UNITS);
      nodes = p->nodes;
      uint32_t *pn = &nodes[parent];
      pn[0] = (uint32_t)sym | ((uint32_t)prod << 16);
      pn[3] = cc;
      pn[4] = wi;
      int32_t pdyn = cdyn + adyn;
      pn[5] = (uint32_t)pdyn;
      pn[1] = tree_start(nodes, kids[wi]);
      p->nk = wi + cc;
      pn[2] = tree_end(nodes, kids[wi + cc - 1u]);
      uint16_t next = p->L.parse_table[(size_t)sn[cur].state * p->L.nsym + sym];
      int32_t sdyn = sn[cur].dyn + pdyn;
      uint32_t pos = sn[head].pos;
      uint32_t snode = 0;
      if (p_rf_place(p, cur, next, sdyn, parent, pos, ver, &snode)) return -1;
      if (single) {
        p->heads[ver].node = snode;
        return (int32_t)ver;
      }
      return (int32_t)p_add_version(p, snode);
    }

    if (!saw_extra && fork_node != NONE_U32) {
      // Single-fork fast path: one fork node whose links lead to distinct bases with no extras.
      uint32_t nl = sn[fork_node].nl;
      if (p->nk + nl * cc <= p->kcap) {
        uint32_t ends[MAXLINKS];
        int ok = 1;
        for (uint32_t li = 0; li < nl && ok; li++) {
          SLink lnk = *p_link_addr(p, fork_node, li);
          if (tree_extra(nodes, lnk.tree)) { ok = 0; break; }
          uint32_t c2 = lnk.node;
          uint32_t r2 = cc - fork_d - 1u;
          while (r2--) {
            if (sn[c2].nl != 1) { ok = 0; break; }
            uint32_t t2 = sn[c2].l0t;
            c2 = sn[c2].l0;
            if (tree_extra(nodes, t2)) { ok = 0; break; }
          }
          if (!ok) break;
          for (uint32_t prev = 0; prev < li; prev++) {
            if (ends[prev] == c2) { ok = 0; break; }
          }
          ends[li] = c2;
        }
        if (ok) {
          uint32_t init_nh = p->nh;
          for (uint32_t li = 0; li < nl; li++) {
            if (p->nh > MAXSLICEVER) continue;
            uint32_t parent = p_alloc_tree(p, N_UNITS);
            SLink lnk = *p_link_addr(p, fork_node, li);
            sn = p->sn;
            nodes = p->nodes;
            kids = p->kids;
            uint32_t w = p->nk + cc;
            int32_t td = 0;
            uint32_t c2 = head;
            for (uint32_t d = 0; d < fork_d; d++) {
              uint32_t t2 = sn[c2].l0t;
              c2 = sn[c2].l0;
              kids[--w] = t2;
              td += tree_dyn(nodes, t2);
            }
            kids[--w] = lnk.tree;
            td += tree_dyn(nodes, lnk.tree);
            c2 = lnk.node;
            for (uint32_t r2 = cc - fork_d - 1u; r2-- > 0;) {
              uint32_t t2 = sn[c2].l0t;
              c2 = sn[c2].l0;
              kids[--w] = t2;
              td += tree_dyn(nodes, t2);
            }
            uint32_t *pn = &nodes[parent];
            pn[0] = (uint32_t)sym | ((uint32_t)prod << 16);
            pn[3] = cc;
            pn[4] = w;
            int32_t pdyn = td + adyn;
            pn[5] = (uint32_t)pdyn;
            pn[1] = tree_start(nodes, kids[w]);
            p->nk = w + cc;
            pn[2] = tree_end(nodes, kids[w + cc - 1u]);
            uint16_t next = p->L.parse_table[(size_t)sn[c2].state * p->L.nsym + sym];
            int32_t sdyn = sn[c2].dyn + pdyn;
            uint32_t pos = sn[head].pos;
            uint32_t snode = 0;
            if (!p_rf_place(p, c2, next, sdyn, parent, pos, ver, &snode)) {
              p_add_version(p, snode);
            }
          }
          return p->nh > init_nh ? (int32_t)init_nh : -1;
        }
      }
    }
  }

  // General single-link path (handles cc == 0, extras, kids grow).
  SNode *sn = p->sn;
  uint32_t *nodes = p->nodes;
  uint32_t head = p->heads[ver].node;
  uint32_t cur = head;
  uint32_t seen_non_extra = 0;
  uint32_t total = 0;
  uint32_t trailing = 0;
  while (seen_non_extra < cc) {
    if (sn[cur].nl != 1) return -2;
    uint32_t tr = sn[cur].l0t;
    cur = sn[cur].l0;
    total++;
    if (!tree_extra(nodes, tr)) {
      seen_non_extra++;
    } else if (seen_non_extra == 0) {
      trailing++;
    }
  }
  uint32_t base = cur;
  uint32_t nkids = total - trailing;
  if (TS_UNLIKELY(p->nk + nkids > p->kcap)) p_grow_kids(p, nkids);
  if (TS_UNLIKELY(trailing > p->slkcap)) P_GROW(p, slk, slkcap, trailing, 4u);
  uint32_t parent = p_alloc_tree(p, N_UNITS);
  sn = p->sn;
  nodes = p->nodes;
  uint32_t *kids = p->kids;
  uint32_t *slk = p->slk;
  uint32_t wi = p->nk + nkids;
  int32_t cdyn = 0;
  uint32_t fl = p->sfree;
  cur = head;
  for (uint32_t k = 0; k < total; k++) {
    uint32_t prev = sn[cur].l0;
    uint32_t tr = sn[cur].l0t;
    if (inplace) {
      sn[cur].l0 = fl;
      fl = cur;
    }
    cur = prev;
    if (k < trailing) {
      slk[k] = tr;
    } else {
      kids[--wi] = tr;
      cdyn += tree_dyn(nodes, tr);
    }
  }
  uint32_t res_ver = ver;
  if (inplace) {
    p->sfree = fl;
    p->heads[ver].node = base;
  } else {
    res_ver = p_add_version(p, base);
  }
  uint32_t *pn = &nodes[parent];
  pn[0] = (uint32_t)sym | ((uint32_t)prod << 16);
  pn[3] = nkids;
  pn[4] = p->nk;
  if (nkids) {
    pn[5] = (uint32_t)(cdyn + adyn);
    pn[1] = tree_start(nodes, kids[p->nk]);
    p->nk += nkids;
    pn[2] = tree_end(nodes, kids[p->nk - 1u]);
  } else {
    pn[5] = 0;
    pn[1] = sn[base].pos;
    pn[2] = sn[base].pos;
  }
  uint16_t next = p->L.parse_table[(size_t)sn[base].state * p->L.nsym + sym];
  p_push(p, res_ver, parent, next);
  for (uint32_t k = trailing; k-- > 0;) {
    p_push(p, res_ver, p->slk[k], next);
  }
  if (!inplace) {
    for (uint32_t j = 0; j < res_ver; j++) {
      if (j == ver) continue;
      if (p_merge(p, j, res_ver)) return -1;
    }
  }
  return (int32_t)res_ver;
}

static void p_accept(TsasmParser *p, uint32_t ver) {
  p_shift_leaf(p, ver, 1, 0, 1);
  p_pop(p, ver, -1);
  for (uint32_t i = 0; i < p->nsl; i++) {
    uint32_t off = p->slices[i].off;
    uint32_t len = p->slices[i].len;
    const uint32_t *slk = p->slk;
    const uint32_t *nodes = p->nodes;
    uint32_t root_pos = len;
    while (root_pos > 0) {
      root_pos--;
      uint32_t tr = slk[off + root_pos];
      if (!tree_extra(nodes, tr)) {
        uint32_t old_cc = tree_cc(nodes, tr);
        uint32_t new_cc = old_cc + len - 1u;
        if (TS_UNLIKELY(p->nk + new_cc > p->kcap)) p_grow_kids(p, new_cc);
        uint32_t nroot = p_alloc_tree(p, N_UNITS);
        nodes = p->nodes;
        slk = p->slk;
        uint32_t *kids = p->kids;
        uint32_t ci0 = p->nk;
        uint32_t wi = ci0;
        int32_t dyn = 0;
        for (uint32_t k = 0; k < root_pos; k++) {
          uint32_t t = slk[off + k];
          kids[wi++] = t;
          dyn += tree_dyn(nodes, t);
        }
        uint32_t old_ci = tree_ci(nodes, tr);
        for (uint32_t k = 0; k < old_cc; k++) {
          uint32_t t = kids[old_ci + k];
          kids[wi++] = t;
          dyn += tree_dyn(nodes, t);
        }
        for (uint32_t k = root_pos + 1u; k < len; k++) {
          uint32_t t = slk[off + k];
          kids[wi++] = t;
          dyn += tree_dyn(nodes, t);
        }
        uint32_t *nr = &p->nodes[nroot];
        nr[0] = nodes[tr] & 0x00FFFFFFu;
        nr[4] = ci0;
        nr[3] = wi - ci0;
        nr[5] = (uint32_t)dyn;
        nr[1] = tree_start(nodes, kids[ci0]);
        nr[2] = tree_end(nodes, kids[wi - 1u]);
        p->nk = wi;
        if (p->finished < 0) {
          p->finished = (int32_t)nroot;
        } else {
          int32_t fd = (int32_t)p->nodes[(uint32_t)p->finished + 5];
          if (dyn > fd || (dyn == fd && p_subtree_compare(p, (uint32_t)p->finished, nroot) > 0)) {
            p->finished = (int32_t)nroot;
          }
        }
        break;
      }
    }
  }
  p_remove_version(p, p->slices[0].ver);
  p->heads[ver].dead = 1;
}

// ---------------------------------------------------------------------------
// p_advance: hot-path version step (mirrors ADVANCE macro in src/parser.s)
// ---------------------------------------------------------------------------
static TS_ALWAYS_INLINE void p_advance(TsasmParser *restrict p, uint32_t ver) {
  p_step(p);
  SNode *hn = &p->sn[p->heads[ver].node];
  uint32_t state = hn->state;
  uint32_t pos = hn->pos;
  if (!p->tokvalid || p->tpos != pos || !p_can_reuse(p, state)) {
    if (TS_UNLIKELY(!p_lex(p, state, pos))) {
      p->heads[ver].dead = 1;
      return;
    }
  }
  uint32_t sym = p->tsym;
  const uint16_t *const restrict pt = p->L.parse_table;
  const uint64_t *const restrict acts = p->L.actions;
  const uint32_t nsym = p->L.nsym;

lookup:;
  uint16_t ai = pt[(size_t)state * nsym + sym];
entry:;
  uint32_t count = (uint32_t)(acts[ai] & 0xFFu);
  if (TS_LIKELY(count == 1)) {
    uint64_t a = acts[ai + 1u];
    uint32_t kind = (uint32_t)(a & 3u);
    if (kind == 0) {
      uint32_t extra = (uint32_t)((a >> 2) & 1u);
      uint16_t next = extra ? (uint16_t)state : (uint16_t)(a >> 16);
      p_shift_leaf(p, ver, next, sym, extra);
      return;
    }
    if (TS_LIKELY(kind == 1)) {
      uint32_t cc = (uint32_t)((a >> 8) & 0xFFu);
      // Inline in-place reduction hot path (mirrors .Lad_inplace in src/parser.s).
      if (TS_LIKELY(p->nh < MAXSLICEVER && cc > 0 && p->nk + cc <= p->kcap)) {
        SNode *sn = p->sn;
        uint32_t *nodes = p->nodes;
        uint32_t *kids = p->kids;
        uint32_t cur = p->heads[ver].node;
        uint32_t lowest = cur;
        uint32_t wi = p->nk + cc;
        int32_t cdyn = 0;
        uint32_t rem = cc;
        int ok = 1;
        while (rem) {
          if (TS_UNLIKELY(sn[cur].nl != 1)) { ok = 0; break; }
          uint32_t tr = sn[cur].l0t;
          lowest = cur;
          cur = sn[cur].l0;
          if (TS_UNLIKELY(tree_extra(nodes, tr))) { ok = 0; break; }
          kids[--wi] = tr;
          cdyn += tree_dyn(nodes, tr);
          rem--;
        }
        if (TS_LIKELY(ok)) {
          uint16_t rsym = (uint16_t)(a >> 16);
          uint8_t prod = (uint8_t)(a >> 32);
          int32_t adyn = (int16_t)(a >> 48);
          uint16_t next = pt[(size_t)sn[cur].state * nsym + rsym];
          uint32_t parent = p_alloc_tree(p, N_UNITS);
          nodes = p->nodes;
          uint32_t *pn = &nodes[parent];
          pn[0] = (uint32_t)rsym | ((uint32_t)prod << 16);
          pn[3] = cc;
          pn[4] = wi;
          pn[1] = tree_start(nodes, kids[wi]);
          p->nk = wi + cc;
          pn[2] = tree_end(nodes, kids[wi + cc - 1u]);
          int32_t pdyn = cdyn + adyn;
          pn[5] = (uint32_t)pdyn;
          int32_t sdyn = sn[cur].dyn + pdyn;
          if (TS_LIKELY(p->nh == 1)) {
            uint32_t head = p->heads[0].node;
            if (lowest != head) {
              sn[lowest].l0 = p->sfree;
              p->sfree = sn[head].l0;
            }
            SNode *hs = &sn[head];
            hs->state = next;
            hs->nl = 1;
            hs->mark = 0;
            hs->dyn = sdyn;
            hs->l0 = cur;
            hs->l0t = parent;
            state = next;
            goto lookup;
          } else {
            uint32_t hpos = sn[p->heads[ver].node].pos;
            uint32_t snode = 0;
            if (p_rf_place(p, cur, next, sdyn, parent, hpos, ver, &snode)) {
              state = p->sn[p->heads[ver].node].state;
              goto noaction;
            }
            p->heads[ver].node = snode;
            state = p->sn[snode].state;
            goto lookup;
          }
        }
        state = p->sn[p->heads[ver].node].state;
      }
      int32_t r = p_reduce_fast(p, ver, a, 1);
      if (r == -2) r = p_reduce_gss(p, ver, a);
      if (r < 0) goto noaction;
      if ((uint32_t)r != ver) p_renumber(p, (uint32_t)r, ver);
      state = p->sn[p->heads[ver].node].state;
      goto lookup;
    }
    if (kind == 2) {
      p_accept(p, ver);
      return;
    }
    p->heads[ver].dead = 1;
    return;
  }

  if (count == 0) goto noaction;
  int32_t last = -1;
  for (uint32_t k = 0; k < count; k++) {
    uint64_t a = acts[ai + 1u + k];
    uint32_t kind = (uint32_t)(a & 3u);
    if (kind == 0) {
      uint32_t extra = (uint32_t)((a >> 2) & 1u);
      uint16_t next = extra ? (uint16_t)state : (uint16_t)(a >> 16);
      p_shift_leaf(p, ver, next, sym, extra);
      return;
    }
    if (kind == 1) {
      int32_t r = p_reduce_fast(p, ver, a, 0);
      if (r == -2) r = p_reduce_gss(p, ver, a);
      if (r >= 0) last = r;
    } else if (kind == 2) {
      p_accept(p, ver);
      return;
    } else {
      p->heads[ver].dead = 1;
      return;
    }
  }
  if (last >= 0) {
    p_renumber(p, (uint32_t)last, ver);
    state = p->sn[p->heads[ver].node].state;
    goto lookup;
  }

noaction:
  if (p->tkw && sym != p->L.word) {
    uint32_t rset = p->L.reserved_set[state];
    uint64_t bits = p->L.reserved_bits[(size_t)rset * p->L.rwords + (sym >> 6)];
    if (!((bits >> (sym & 63u)) & 1ull)) {
      uint16_t wi = pt[(size_t)state * nsym + p->L.word];
      if ((acts[wi] & 0xFFu) != 0) {
        sym = p->L.word;
        ai = wi;
        goto entry;
      }
    }
  }
  p->heads[ver].dead = 1;
}

// ---------------------------------------------------------------------------
// p_emit: iterative preorder walk with alias & hidden-ancestor field rules
// ---------------------------------------------------------------------------
static int64_t p_emit(TsasmParser *restrict p) {
  if (TS_UNLIKELY(p->outcap < 1u)) P_GROW(p, out, outcap, 1u, sizeof(TsasmNode));
  if (TS_UNLIKELY(p->estkcap < 1u)) p_grow_estk(p, 1u);

  const uint32_t *const restrict nodes = p->nodes;
  const uint32_t *const restrict kids = p->kids;
  const uint32_t *const restrict sym_out = p->L.symbol_out;
  const uint16_t *const restrict alias_seq = p->L.alias_seq;
  const uint8_t *const restrict field_seq = p->L.field_seq;
  TsasmNode *restrict out = p->out;
  uint32_t outcap = p->outcap;

  uint32_t root = (uint32_t)p->finished;
  uint32_t rw = sym_out[tree_sym(nodes, root)];
  out[0].symbol = (uint16_t)rw;
  out[0].named = (uint8_t)((rw >> 16) & 1u);
  out[0].field = 0;
  out[0].start_byte = tree_start(nodes, root);
  out[0].end_byte = tree_end(nodes, root);
  out[0].parent = -1;
  uint32_t n = 1;

  EmitFrame *st = (EmitFrame *)p->estk;
  uint32_t stcap = p->estkcap;
  uint32_t sp = 1;
  st[0] = (EmitFrame){ root, 0, 0, 0, 0, 0 };

  while (sp) {
    EmitFrame *fr = &st[sp - 1u];
    const uint32_t *par = &nodes[fr->tree];
    uint32_t ci = fr->ci;
    uint32_t cc = par[3];
    if (ci >= cc) { sp--; continue; }
    fr->ci = ci + 1u;
    uint32_t ki = par[4] + ci;
    uint32_t c = kids[ki];
    if (ci + 1u < cc) TS_PREFETCH(&nodes[kids[ki + 1u]]);

    const uint32_t *ch = &nodes[c];
    uint16_t alias = 0;
    uint8_t field = 0;
    if (!((ch[0] >> 24) & 0xFFu)) {
      uint32_t idx = (((par[0] >> 16) & 0xFFu) << 4) + fr->si++;
      field = field_seq[idx];
      if (!field) field = fr->inh_field;
      alias = alias_seq[idx];
    }
    uint32_t s = alias ? alias : (uint16_t)ch[0];
    uint32_t w = sym_out[s];
    int32_t parent = fr->parent;
    if ((w >> 31) || alias) {
      if (TS_UNLIKELY(n >= outcap)) {
        P_GROW(p, out, outcap, n + 1u, sizeof(TsasmNode));
        out = p->out;
        outcap = p->outcap;
      }
      TsasmNode *dst = &out[n];
      dst->symbol = (uint16_t)w;
      dst->named = (uint8_t)((w >> 16) & 1u);
      dst->field = field;
      dst->start_byte = ch[1];
      dst->end_byte = ch[2];
      dst->parent = parent;
      parent = (int32_t)n;
      n++;
      field = 0;
    }
    if (ch[3] != 0) {
      if (TS_UNLIKELY(sp >= stcap)) {
        p_grow_estk(p, sp + 1u);
        st = (EmitFrame *)p->estk;
        stcap = p->estkcap;
      }
      st[sp++] = (EmitFrame){ c, 0, 0, field, 0, parent };
    }
  }
  return (int64_t)n;
}

// ---------------------------------------------------------------------------
// Public API (tsasm.h)
// ---------------------------------------------------------------------------
int64_t tsasm_parse(TsasmParser *p, const TsasmLanguage *lang, const uint8_t *src, uint64_t len,
                    const TsasmNode **nodes) {
  int64_t ret;
  p->L = *lang;
  if (p->ncap == 0 && p->outcap != 0) p_release(p);

  p->steps = (int64_t)((len << 6) + 10000ull);
  uint64_t nlim = (len << 5) + 100000ull;
  if (nlim > 0x7FFFFFFull) nlim = 0x7FFFFFFull;
  p->nodelim = (uint32_t)(nlim * N_UNITS);
  p_set_navail(p);

  if (len >= 0xFFFFFFF0ull) {
    ret = TSASM_ERR_LIMIT;
    goto done;
  }

  int ab = TS_SETJMP(p->abort_jmp);
  if (TS_UNLIKELY(ab != 0)) {
    ret = ab;
    goto done;
  }

  p->src = src;
  p->srclen = (uint32_t)len;
  p->nn = 0;
  p->nk = 0;
  p->leaf = 0;
  p->tokvalid = 0;
  p->lastpos = 0;
  p->sfree = 0;
  p->xfree = 0;
  p->finished = -1;
  p->snn = 1;
  p->xn = 1;

  // Tree 0: zeroed placeholder under base stack node.
  (void)p_alloc_tree(p, N_UNITS);
  memset(p->nodes, 0, N_UNITS * sizeof(uint32_t));

  if (p->sncap == 0) P_GROW(p, sn, sncap, 1u, sizeof(SNode));
  memset(&p->sn[0], 0, sizeof(SNode));
  p->sn[0].state = 1;

  if (p->hcap == 0) P_GROW(p, heads, hcap, 8u, sizeof(Head));
  p->heads[0].node = 0;
  p->heads[0].dead = 0;
  p->nh = 1;

  while (p->nh > 0) {
    for (uint32_t v = 0; v < p->nh; v++) {
      for (;;) {
        if (p->heads[v].dead) break;
        p_advance(p, v);
        if (p->heads[v].dead) break;
        uint32_t pos = p->sn[p->heads[v].node].pos;
        if (pos > p->lastpos || (pos == p->lastpos && v > 0)) {
          p->lastpos = pos;
          if (p->nh == 1) continue;
          break;
        }
      }
    }
    // Condense stack: drop dead versions, merge matching live heads, sort by dyn desc, cap at MAXVERSIONS.
    for (uint32_t i = 0; i < p->nh;) {
      p_step(p);
      if (p->heads[i].dead) {
        p_remove_version(p, i);
        continue;
      }
      int merged = 0;
      for (uint32_t j = 0; j < i; j++) {
        SNode *sj = &p->sn[p->heads[j].node];
        SNode *si = &p->sn[p->heads[i].node];
        if (sj->pos == si->pos && sj->state == si->state) {
          p_merge(p, j, i);
          merged = 1;
          break;
        }
        if (sj->dyn < si->dyn) {
          Head tmp = p->heads[i];
          p->heads[i] = p->heads[j];
          p->heads[j] = tmp;
        }
      }
      if (!merged) i++;
    }
    while (p->nh > MAXVERSIONS) p_remove_version(p, MAXVERSIONS);
  }

  if (p->finished < 0) {
    ret = TSASM_ERR_SYNTAX;
    goto done;
  }
  ret = p_emit(p);

done:
  if (p->memused > p->retain) {
    if (ret >= 0) p_release_work(p);
    else p_release(p);
  }
  if (nodes) *nodes = (ret >= 0) ? p->out : NULL;
  return ret;
}

TsasmParser *tsasm_parser_new(void) {
  size_t sz = (sizeof(TsasmParser) + 63u) & ~(size_t)63u;
  TsasmParser *p = NULL;
#if defined(__unix__) || defined(__APPLE__)
  if (posix_memalign((void **)&p, 64, sz) != 0) return NULL;
#else
  p = (TsasmParser *)malloc(sz);
  if (!p) return NULL;
#endif
  memset(p, 0, sz);
  p->memlimit = TSASM_DEFAULT_MEMORY_LIMIT;
  p->retain = TSASM_DEFAULT_RETAIN;
  return p;
}

void tsasm_parser_free(TsasmParser *p) {
  if (!p) return;
  p_release(p);
  free(p);
}

void tsasm_parser_set_memory_limit(TsasmParser *p, uint64_t bytes) {
  p->memlimit = bytes;
  if (p->memused > bytes) p_release(p);
}

void tsasm_parser_set_retain(TsasmParser *p, uint64_t bytes) {
  p->retain = bytes;
  if (p->memused > bytes) p_release(p);
}

const char *tsasm_language_symbol_name(const TsasmLanguage *lang, uint16_t symbol) {
  if ((uint32_t)symbol >= lang->total_syms) return "";
  return lang->symbol_names[symbol];
}

uint32_t tsasm_language_symbol_count(const TsasmLanguage *lang) {
  return lang->total_syms;
}

const char *tsasm_language_field_name(const TsasmLanguage *lang, uint8_t field) {
  if ((uint32_t)field > lang->nfields) return "";
  return lang->field_names[field];
}

uint32_t tsasm_language_field_count(const TsasmLanguage *lang) {
  return lang->nfields;
}
