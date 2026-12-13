/* fuzz.c - differential fuzzing: interpreter (oracle) vs JIT.
 *
 * Generates random *valid* modules with a typed expression generator
 * (all MVP numeric ops incl. trapping ones, sign-ext, sat-trunc, locals,
 * globals, loads/stores, blocks/loops/if/br_if/br_table, select, direct and
 * indirect calls with up to 11 params so stack-passed args are exercised),
 * instantiates each module on both engines, calls every export with the same
 * random arguments and compares results, trap kinds, globals and memory.
 *
 *   fuzz [iterations] [first_seed]       exits non-zero on the first mismatch
 */
#include "../src/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ rng */
static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }
static uint32_t R(uint32_t n) { return n ? (uint32_t)(rnd() % n) : 0; }
static int chance(int pct) { return (int)R(100) < pct; }

/* ------------------------------------------------------------ bytes */
typedef struct { uint8_t *b; size_t n, cap; } Buf;
static void put(Buf *b, uint8_t v) { if (b->n == b->cap) { b->cap = b->cap ? 2 * b->cap : 256; b->b = realloc(b->b, b->cap); } b->b[b->n++] = v; }
static void putu(Buf *b, uint64_t v) { do { uint8_t x = v & 0x7F; v >>= 7; if (v) x |= 0x80; put(b, x); } while (v); }
static void puts_(Buf *b, int64_t v) {
  for (;;) { uint8_t x = v & 0x7F; v >>= 7;
    if ((v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40))) { put(b, x); return; }
    put(b, x | 0x80); }
}
static void putbuf(Buf *b, Buf *s) { for (size_t i = 0; i < s->n; i++) put(b, s->b[i]); }
static void section(Buf *out, uint8_t id, Buf *s) { put(out, id); putu(out, s->n); putbuf(out, s); free(s->b); memset(s, 0, sizeof *s); }

/* ------------------------------------------------------------ module model */
static const uint8_t TYPES[4] = {T_I32, T_I64, T_F32, T_F64};
#define MAXF 6
#define MAXP 11
typedef struct { int np; uint8_t p[MAXP]; uint8_t r; /* 0 = void */ int nl; uint8_t l[8]; } FSig;
static FSig fs[MAXF]; static int nf;
static uint8_t gtypes[4] = {T_I32, T_I64, T_F32, T_F64};

/* generator state for the current function */
typedef struct { uint8_t type, isloop; } Label;
static Label labels[64]; static int nlab;
static int cur_f, calls_left, loop_depth, depth_budget;
static int nlocals_all; static uint8_t ltypes[MAXP + 8 + 4];
static int ctr_base; /* loop counter locals (i32), not touched by random sets */

static void gen_expr(Buf *b, uint8_t t, int d);
static void gen_stmt(Buf *b, int d);

static uint8_t rtype(void) { return TYPES[R(4)]; }

static void gen_const(Buf *b, uint8_t t) {
  static const uint64_t special[] = {0, 1, 2, 7, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF,
    0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x100000000ull, 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull,
    0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFEull, 4096, 4095, 65535, 65536};
  uint64_t v = chance(50) ? special[R(sizeof special / 8)] : rnd();
  if (chance(20)) v = R(16);
  switch (t) {
  case T_I32: put(b, 0x41); puts_(b, (int32_t)(uint32_t)v); break;
  case T_I64: put(b, 0x42); puts_(b, (int64_t)v); break;
  case T_F32: {
    static const float fv[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 1e10f, -1e10f, 2147483648.0f, -2147483904.0f,
                               4294967296.0f, 9.2233720e18f, 1.5f, -2.5f, 3.4e38f, 1e-40f};
    float f = chance(60) ? fv[R(sizeof fv / 4)] : (float)(int32_t)rnd() / (float)(1 + R(1000));
    if (chance(5)) { uint32_t u = 0x7FC00000u | R(0x3FFFFF); memcpy(&f, &u, 4); }
    put(b, 0x43); uint32_t u; memcpy(&u, &f, 4); for (int i = 0; i < 4; i++) put(b, (uint8_t)(u >> (8 * i)));
    break;
  }
  case T_F64: {
    static const double dv[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1e10, -1e300, 2147483647.5, -2147483648.9,
                                4294967295.9, 9223372036854774784.0, -9223372036854775808.0, 1.8446744073709550e19, 2.5, -3.5};
    double x = chance(60) ? dv[R(sizeof dv / 8)] : (double)(int64_t)rnd() / (double)(1 + R(100000));
    if (chance(5)) { uint64_t u = 0x7FF8000000000000ull | (rnd() & 0xFFFFFFFFFFFFull); memcpy(&x, &u, 8); }
    put(b, 0x44); uint64_t u; memcpy(&u, &x, 8); for (int i = 0; i < 8; i++) put(b, (uint8_t)(u >> (8 * i)));
    break;
  }
  }
}

static int pick_local(uint8_t t, int writable) {
  int c[32], n = 0;
  int lim = writable ? ctr_base : nlocals_all;
  for (int i = 0; i < lim; i++) if (ltypes[i] == t) c[n++] = i;
  return n ? c[R((uint32_t)n)] : -1;
}

/* address expression: mostly in bounds of a 64 KiB memory */
static void gen_addr(Buf *b, int d) {
  if (chance(40)) { put(b, 0x41); puts_(b, (int32_t)(chance(97) ? R(65000) : (uint32_t)rnd())); return; }
  gen_expr(b, T_I32, d);
  if (chance(95)) { put(b, 0x41); puts_(b, 0xFFF0); put(b, 0x71); } /* i32.and */
}

static const uint8_t ld_ops[4][7] = {
  {0x28, 0x2C, 0x2D, 0x2E, 0x2F, 0, 0}, {0x29, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35}, {0x2A}, {0x2B}};
static const uint8_t ld_cnt[4] = {5, 7, 1, 1};
static const uint8_t ld_align[0x40] = {[0x28] = 2, [0x29] = 3, [0x2A] = 2, [0x2B] = 3, [0x2C] = 0, [0x2D] = 0, [0x2E] = 1,
  [0x2F] = 1, [0x30] = 0, [0x31] = 0, [0x32] = 1, [0x33] = 1, [0x34] = 2, [0x35] = 2, [0x36] = 2, [0x37] = 3,
  [0x38] = 2, [0x39] = 3, [0x3A] = 0, [0x3B] = 1, [0x3C] = 0, [0x3D] = 1, [0x3E] = 2};

static void memarg(Buf *b, uint8_t op) {
  putu(b, R((uint32_t)ld_align[op] + 1));
  putu(b, chance(70) ? R(64) : (chance(98) ? R(4000) : (uint32_t)rnd()));
}

static int ti(uint8_t t) { return t == T_I32 ? 0 : t == T_I64 ? 1 : t == T_F32 ? 2 : 3; }

/* ops grouped by (result type): unary, binary, compare-producing, conversions */
static void gen_numeric(Buf *b, uint8_t t, int d) {
  int k = ti(t);
  int what = (int)R(100);
  if (t == T_I32 && what < 15) { /* comparisons */
    uint8_t st = rtype();
    if (chance(15)) { gen_expr(b, st == T_I32 || st == T_I64 ? st : T_I32, d); put(b, st == T_I64 ? 0x50 : 0x45); return; }
    gen_expr(b, st, d); gen_expr(b, st, d);
    switch (st) {
    case T_I32: put(b, (uint8_t)(0x46 + R(10))); break;
    case T_I64: put(b, (uint8_t)(0x51 + R(10))); break;
    case T_F32: put(b, (uint8_t)(0x5B + R(6))); break;
    default: put(b, (uint8_t)(0x61 + R(6))); break;
    }
    return;
  }
  if (what < 30) { /* conversions into t */
    static const uint8_t conv[4][12] = {
      {0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xBC, 0xC0, 0xC1},
      {0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xBD, 0xC2, 0xC3, 0xC4},
      {0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xBE},
      {0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBF}};
    static const int nconv[4] = {8, 10, 6, 6};
    if ((t == T_I32 || t == T_I64) && chance(25)) { /* saturating */
      uint32_t sub = (t == T_I32 ? 0 : 4) + R(4);
      gen_expr(b, fc_sigs[sub].a, d); put(b, 0xFC); putu(b, sub); return;
    }
    uint8_t op = conv[k][R((uint32_t)nconv[k])];
    gen_expr(b, op_sigs[op].a, d); put(b, op); return;
  }
  if (what < 45) { /* unary */
    static const uint8_t un[4][7] = {{0x67, 0x68, 0x69}, {0x79, 0x7A, 0x7B}, {0x8B, 0x8C, 0x8D, 0x8E, 0x8F, 0x90, 0x91},
                                     {0x99, 0x9A, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F}};
    static const int nun[4] = {3, 3, 7, 7};
    gen_expr(b, t, d); put(b, un[k][R((uint32_t)nun[k])]); return;
  }
  /* binary */
  static const uint8_t base[4] = {0x6A, 0x7C, 0x92, 0xA0};
  static const int nbin[4] = {15, 15, 7, 7};
  uint8_t op = (uint8_t)(base[k] + R((uint32_t)nbin[k]));
  gen_expr(b, t, d);
  if (chance(40)) gen_const(b, t); else gen_expr(b, t, d);
  put(b, op);
}

static void gen_call(Buf *b, int target, int d) {
  for (int i = 0; i < fs[target].np; i++) gen_expr(b, fs[target].p[i], d);
  put(b, 0x10); putu(b, (uint32_t)target);
}

static void gen_expr(Buf *b, uint8_t t, int d) {
  if (d <= 0 || depth_budget <= 0) {
    int l;
    if (chance(50) && (l = pick_local(t, 0)) >= 0) { put(b, 0x20); putu(b, (uint32_t)l); }
    else gen_const(b, t);
    return;
  }
  depth_budget--;
  int c = (int)R(100);
  if (c < 12) { gen_const(b, t); return; }
  if (c < 24) { int l = pick_local(t, 0); if (l >= 0) { put(b, 0x20); putu(b, (uint32_t)l); } else gen_const(b, t); return; }
  if (c < 28) { put(b, 0x23); putu(b, (uint32_t)ti(t)); return; }
  if (c < 33) { /* local.tee */
    int l = pick_local(t, 1);
    if (l >= 0) { gen_expr(b, t, d - 1); put(b, 0x22); putu(b, (uint32_t)l); return; }
  }
  if (c < 40) { /* load */
    int k = ti(t);
    uint8_t op = ld_ops[k][R(ld_cnt[k])];
    gen_addr(b, d - 1); put(b, op); memarg(b, op); return;
  }
  if (c < 45) { /* select */
    gen_expr(b, t, d - 1); gen_expr(b, t, d - 1); gen_expr(b, T_I32, d - 1); put(b, 0x1B); return;
  }
  if (c < 50) { /* if/else with result */
    gen_expr(b, T_I32, d - 1);
    put(b, 0x04); put(b, t);
    labels[nlab].isloop = 0; labels[nlab++].type = t;
    if (chance(30)) gen_stmt(b, d - 1);
    gen_expr(b, t, d - 1);
    put(b, 0x05);
    if (chance(30)) gen_stmt(b, d - 1);
    gen_expr(b, t, d - 1);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 55) { /* block with early exit */
    put(b, 0x02); put(b, t);
    labels[nlab].isloop = 0; labels[nlab++].type = t;
    if (chance(50)) gen_stmt(b, d - 1);
    gen_expr(b, t, d - 1);
    if (chance(50)) { gen_expr(b, T_I32, d - 1); put(b, 0x0D); putu(b, 0); }
    else if (chance(30)) { put(b, 0x0C); putu(b, 0); if (chance(50)) gen_stmt(b, d - 1); }
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 60 && calls_left > 0) { /* direct call to a lower function with matching result */
    int cand[MAXF], n = 0;
    for (int i = 0; i < cur_f; i++) if (fs[i].r == t) cand[n++] = i;
    if (n) { calls_left--; gen_call(b, cand[R((uint32_t)n)], d - 1); return; }
  }
  if (c < 63 && calls_left > 0) { /* call_indirect through the table */
    int cand[MAXF], n = 0;
    for (int i = 0; i < cur_f; i++) if (fs[i].r == t) cand[n++] = i;
    if (n) {
      calls_left--;
      int target = cand[R((uint32_t)n)];
      int typ = chance(90) ? target : (int)R((uint32_t)nf); /* sometimes mismatching type */
      for (int i = 0; i < fs[typ].np; i++) gen_expr(b, fs[typ].p[i], d - 1);
      put(b, 0x41); puts_(b, chance(95) ? target : (int)R(12));
      put(b, 0x11); putu(b, (uint32_t)typ); put(b, 0);
      if (fs[typ].r != t) { /* result type mismatch: drop and replace */
        if (fs[typ].r) put(b, 0x1A);
        gen_const(b, t);
      }
      return;
    }
  }
  if (c < 66 && t == T_I32) { put(b, 0x3F); put(b, 0); return; } /* memory.size */
  gen_numeric(b, t, d - 1);
}

static void gen_stmt(Buf *b, int d) {
  if (depth_budget <= 0) d = 0;
  depth_budget--;
  int c = (int)R(100);
  if (c < 25) { /* local.set */
    uint8_t t = rtype(); int l = pick_local(t, 1);
    if (l >= 0) { gen_expr(b, t, d); put(b, 0x21); putu(b, (uint32_t)l); return; }
  }
  if (c < 33) { uint8_t t = rtype(); gen_expr(b, t, d); put(b, 0x24); putu(b, (uint32_t)ti(t)); return; }
  if (c < 48) { /* store */
    static const uint8_t st[4][3] = {{0x36, 0x3A, 0x3B}, {0x37, 0x3C, 0x3D}, {0x38}, {0x39}};
    static const int nst[4] = {3, 3, 1, 1};
    uint8_t t = rtype(); uint8_t op = st[ti(t)][R((uint32_t)nst[ti(t)])];
    if (op == 0x3D && chance(30)) op = 0x3E;
    gen_addr(b, d); gen_expr(b, t, d); put(b, op); memarg(b, op); return;
  }
  if (c < 53) { uint8_t t = rtype(); gen_expr(b, t, d); put(b, 0x1A); return; }
  if (d <= 0) { put(b, 0x01); return; }
  if (c < 62 && loop_depth < 2) { /* counted loop */
    int ctr = ctr_base + loop_depth;
    put(b, 0x41); puts_(b, 1 + (int32_t)R(4)); put(b, 0x21); putu(b, (uint32_t)ctr);
    put(b, 0x03); put(b, T_VOID);
    labels[nlab].isloop = 1; labels[nlab++].type = T_VOID;
    loop_depth++;
    int save = calls_left; calls_left = 0;
    int n = 1 + (int)R(3);
    for (int i = 0; i < n; i++) gen_stmt(b, d - 1);
    calls_left = save;
    loop_depth--;
    put(b, 0x20); putu(b, (uint32_t)ctr); put(b, 0x41); puts_(b, 1); put(b, 0x6B);
    put(b, 0x22); putu(b, (uint32_t)ctr); put(b, 0x0D); putu(b, 0);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 70) { /* if without else */
    gen_expr(b, T_I32, d - 1); put(b, 0x04); put(b, T_VOID);
    labels[nlab].isloop = 0; labels[nlab++].type = T_VOID;
    int n = 1 + (int)R(2);
    for (int i = 0; i < n; i++) gen_stmt(b, d - 1);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 78) { /* block with br_if to a random enclosing void-or-typed label */
    put(b, 0x02); put(b, T_VOID);
    labels[nlab].isloop = 0; labels[nlab++].type = T_VOID;
    gen_stmt(b, d - 1);
    int l;
    do l = (int)R((uint32_t)nlab); while (labels[nlab - 1 - l].isloop);
    uint8_t lt = labels[nlab - 1 - l].type;
    if (lt != T_VOID) gen_expr(b, lt, d - 1);
    gen_expr(b, T_I32, d - 1); put(b, 0x0D); putu(b, (uint32_t)l);
    if (lt != T_VOID) put(b, 0x1A);
    gen_stmt(b, d - 1);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 84) { /* br_table over nested void blocks */
    int k = 1 + (int)R(4);
    for (int i = 0; i < k; i++) { put(b, 0x02); put(b, T_VOID); labels[nlab].isloop = 0; labels[nlab++].type = T_VOID; }
    gen_expr(b, T_I32, d - 1);
    int n = (int)R(5);
    put(b, 0x0E); putu(b, (uint32_t)n);
    for (int i = 0; i <= n; i++) putu(b, R((uint32_t)k));
    for (int i = 0; i < k; i++) { put(b, 0x0B); nlab--; if (chance(50)) gen_stmt(b, d - 1); }
    return;
  }
  if (c < 87) { /* conditional return */
    gen_expr(b, T_I32, d - 1); put(b, 0x04); put(b, T_VOID);
    labels[nlab].isloop = 0; labels[nlab++].type = T_VOID;
    if (fs[cur_f].r) gen_expr(b, fs[cur_f].r, d - 1);
    put(b, 0x0F);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 89) { /* rarely-taken unreachable, followed by dead code */
    gen_expr(b, T_I32, d - 1); put(b, 0x41); puts_(b, (int32_t)R(3)); put(b, 0x46);
    put(b, 0x04); put(b, T_VOID); labels[nlab].isloop = 0; labels[nlab++].type = T_VOID;
    put(b, 0x41); puts_(b, 0); put(b, 0x45); put(b, 0x45); put(b, 0x0D); putu(b, 0); /* br_if on a constant */
    put(b, 0x00);
    if (chance(50)) gen_stmt(b, d - 1);
    nlab--;
    put(b, 0x0B);
    return;
  }
  if (c < 91) { put(b, 0x41); puts_(b, (int32_t)R(2)); put(b, 0x40); put(b, 0); put(b, 0x1A); return; } /* memory.grow */
  { uint8_t t = rtype(); gen_expr(b, t, d); put(b, 0x1A); }
}

static Buf gen_module(void) {
  Buf out = {0}, s = {0};
  put(&out, 0); put(&out, 'a'); put(&out, 's'); put(&out, 'm');
  put(&out, 1); put(&out, 0); put(&out, 0); put(&out, 0);
  nf = 2 + (int)R(MAXF - 1);
  for (int i = 0; i < nf; i++) {
    fs[i].np = chance(20) ? 9 + (int)R(3) : (int)R(5);
    for (int k = 0; k < fs[i].np; k++) fs[i].p[k] = rtype();
    fs[i].r = chance(85) ? rtype() : 0;
    fs[i].nl = (int)R(6);
    for (int k = 0; k < fs[i].nl; k++) fs[i].l[k] = rtype();
  }
  /* types: one per function */
  putu(&s, (uint32_t)nf);
  for (int i = 0; i < nf; i++) {
    put(&s, 0x60); putu(&s, (uint32_t)fs[i].np);
    for (int k = 0; k < fs[i].np; k++) put(&s, fs[i].p[k]);
    if (fs[i].r) { put(&s, 1); put(&s, fs[i].r); } else put(&s, 0);
  }
  section(&out, 1, &s);
  putu(&s, (uint32_t)nf); for (int i = 0; i < nf; i++) putu(&s, (uint32_t)i);
  section(&out, 3, &s);
  putu(&s, 1); put(&s, T_FUNCREF); put(&s, 0); putu(&s, 10); /* table: 10 entries */
  section(&out, 4, &s);
  putu(&s, 1); put(&s, 1); putu(&s, 1); putu(&s, 2); /* memory 1..2 pages */
  section(&out, 5, &s);
  putu(&s, 4);
  for (int g = 0; g < 4; g++) { put(&s, gtypes[g]); put(&s, 1); gen_const(&s, gtypes[g]); put(&s, 0x0B); }
  section(&out, 6, &s);
  putu(&s, (uint32_t)nf + 1);
  for (int i = 0; i < nf; i++) { char nm[8]; snprintf(nm, sizeof nm, "f%d", i); putu(&s, strlen(nm)); for (char *q = nm; *q; q++) put(&s, (uint8_t)*q); put(&s, 0); putu(&s, (uint32_t)i); }
  putu(&s, 3); put(&s, 'm'); put(&s, 'e'); put(&s, 'm'); put(&s, 2); putu(&s, 0);
  section(&out, 7, &s);
  putu(&s, 1); putu(&s, 0); put(&s, 0x41); puts_(&s, 0); put(&s, 0x0B);
  putu(&s, (uint32_t)nf); for (int i = 0; i < nf; i++) putu(&s, (uint32_t)i);
  section(&out, 9, &s);
  putu(&s, (uint32_t)nf);
  for (int i = 0; i < nf; i++) {
    Buf body = {0};
    cur_f = i; nlab = 0; loop_depth = 0; calls_left = 2; depth_budget = 60 + (int)R(80);
    nlocals_all = 0;
    for (int k = 0; k < fs[i].np; k++) ltypes[nlocals_all++] = fs[i].p[k];
    for (int k = 0; k < fs[i].nl; k++) ltypes[nlocals_all++] = fs[i].l[k];
    ctr_base = nlocals_all;
    ltypes[nlocals_all++] = T_I32; ltypes[nlocals_all++] = T_I32;
    int nd = fs[i].nl + 1;
    putu(&body, (uint32_t)nd);
    for (int k = 0; k < fs[i].nl; k++) { putu(&body, 1); put(&body, fs[i].l[k]); }
    putu(&body, 2); put(&body, T_I32);
    labels[nlab].isloop = 0; labels[nlab++].type = fs[i].r ? fs[i].r : T_VOID;
    int ns = 1 + (int)R(6);
    for (int k = 0; k < ns; k++) gen_stmt(&body, 2 + (int)R(3));
    if (fs[i].r) gen_expr(&body, fs[i].r, 3);
    put(&body, 0x0B);
    putu(&s, body.n); putbuf(&s, &body); free(body.b);
  }
  section(&out, 10, &s);
  putu(&s, 1); putu(&s, 0); put(&s, 0x41); puts_(&s, 0); put(&s, 0x0B);
  putu(&s, 256); for (int i = 0; i < 256; i++) put(&s, (uint8_t)rnd());
  section(&out, 11, &s);
  return out;
}

/* ------------------------------------------------------------ harness */
static int resolve_none(void *c, const Import *im, Instance *in, uint32_t i, ExternVal *o) {
  (void)c; (void)im; (void)in; (void)i; (void)o; return 0;
}

static int same_val(uint8_t t, uint64_t a, uint64_t b) {
  if (t == T_F32) {
    uint32_t x = (uint32_t)a, y = (uint32_t)b;
    if ((x & 0x7FFFFFFFu) > 0x7F800000u && (y & 0x7FFFFFFFu) > 0x7F800000u) return 1;
    return x == y;
  }
  if (t == T_F64) {
    if ((a & ~(1ull << 63)) > 0x7FF0000000000000ull && (b & ~(1ull << 63)) > 0x7FF0000000000000ull) return 1;
    return a == b;
  }
  if (t == T_I32) return (uint32_t)a == (uint32_t)b;
  return a == b;
}

typedef struct { long iters; uint64_t seed; int rc; long calls, traps, mods; } FuzzArgs;

static void fuzz_main(void *p) {
  FuzzArgs *fa = p;
  for (long it = 0; it < fa->iters; it++) {
    uint64_t seed = fa->seed + (uint64_t)it;
    rs = seed * 0x9E3779B97F4A7C15ull + 1;
    Buf mb = gen_module();
    char err[256]; int kind;
    Module *m = wasm_decode(mb.b, mb.n, NULL, err, sizeof err, &kind);
    if (!m) {
      fprintf(stderr, "seed %llu: generator produced invalid module: %s\n", (unsigned long long)seed, err);
      FILE *f = fopen("build/fuzz_invalid.wasm", "wb"); fwrite(mb.b, 1, mb.n, f); fclose(f);
      fa->rc = 2; return;
    }
    Instance *a = rt_instantiate(m, ENGINE_INTERP, resolve_none, NULL, err, sizeof err, NULL);
    Instance *b = rt_instantiate(m, ENGINE_JIT, resolve_none, NULL, err, sizeof err, NULL);
    if (!a || !b) { fprintf(stderr, "seed %llu: instantiate failed: %s\n", (unsigned long long)seed, err); fa->rc = 3; return; }
    fa->mods++;
    int bad = 0;
    for (int call = 0; call < 3 * nf && !bad; call++) {
      int f = (int)R((uint32_t)nf);
      uint64_t args[MAXP];
      for (int k = 0; k < fs[f].np; k++) {
        uint64_t v = chance(30) ? R(10) : rnd();
        if (fs[f].p[k] == T_I32 || fs[f].p[k] == T_F32) v = (uint32_t)v;
        args[k] = v;
      }
      uint64_t ra = 0, rb = 0;
      int ta = rt_invoke(a, (uint32_t)f, args, &ra);
      int tb = rt_invoke(b, (uint32_t)f, args, &rb);
      fa->calls++;
      if (ta) fa->traps++;
      if (ta != tb) { fprintf(stderr, "seed %llu f%d: trap mismatch interp=%s jit=%s\n", (unsigned long long)seed, f, trap_names[ta], trap_names[tb]); bad = 1; }
      else if (!ta && fs[f].r && !same_val(fs[f].r, ra, rb)) {
        fprintf(stderr, "seed %llu f%d: result mismatch interp=0x%llx jit=0x%llx\n", (unsigned long long)seed, f, (unsigned long long)ra, (unsigned long long)rb); bad = 1;
      }
      for (int g = 0; g < 4 && !bad; g++)
        if (!same_val(gtypes[g], a->gvals[g], b->gvals[g])) { fprintf(stderr, "seed %llu f%d: global %d mismatch\n", (unsigned long long)seed, f, g); bad = 1; }
      if (!bad && (a->mem->size != b->mem->size || memcmp(a->mem->base, b->mem->base, a->mem->size))) {
        fprintf(stderr, "seed %llu f%d: memory mismatch\n", (unsigned long long)seed, f); bad = 1;
      }
    }
    if (bad) {
      char path[64]; snprintf(path, sizeof path, "build/fuzz_fail_%llu.wasm", (unsigned long long)seed);
      FILE *fo = fopen(path, "wb"); if (fo) { fwrite(mb.b, 1, mb.n, fo); fclose(fo); }
      fprintf(stderr, "wrote %s\n", path);
      fa->rc = 1; return;
    }
    rt_free(a); rt_free(b); wasm_free(m); free(mb.b);
  }
}

int main(int argc, char **argv) {
  FuzzArgs fa = {argc > 1 ? atol(argv[1]) : 1000, argc > 2 ? strtoull(argv[2], NULL, 10) : 1, 0, 0, 0, 0};
  if (getenv("FUZZ_GUARD")) jit_guard_pages = 1;
  rt_run_on_big_stack(fuzz_main, &fa, 64u << 20);
  printf("fuzz: %ld modules, %ld calls (%ld trapped), %s\n", fa.mods, fa.calls, fa.traps,
         fa.rc ? "MISMATCH" : "no mismatches");
  return fa.rc;
}
