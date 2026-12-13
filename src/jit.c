/* jit.c - single-pass WebAssembly -> AArch64 compiler.
 *
 * One forward pass over each function body. The compiler keeps an abstract
 * operand stack whose entries are lazily materialized:
 *   K_REG    value lives in a caller-saved temp register
 *   K_CONST  compile-time constant (folded into immediates where possible)
 *   K_LOCAL  a not-yet-copied read of a local (locals live in callee-saved
 *            registers when hot, else in the frame)
 *   K_MEM    value spilled to its fixed frame slot
 *   K_FLAGS  an i32 boolean still sitting in NZCV (compare+branch fusion)
 * At control-flow merges the state is canonical: everything below the block
 * base is in memory or constant, and a block result lives in x0 / d0.
 *
 * Register convention (internal ABI):
 *   x19 instance, x20 memory base, x21 memory size (bytes)
 *   x22-x28 / d8-d15 register-allocated locals (callee-saved)
 *   x0-x15 / d0-d7,d16-d29 operand-stack temps, x16/x17/d30/d31 scratch
 *   args in x0-x7 / d0-d7 then stack, result in x0 / d0.
 */
#include "runtime.h"
#include "a64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>

int jit_guard_pages = 0;
unsigned jit_flags = JF_ALL;

enum { K_REG, K_CONST, K_LOCAL, K_MEM, K_FLAGS };
typedef struct { uint8_t kind, type, reg, cond; uint32_t idx; uint64_t c; } Val;

typedef struct {
  uint8_t kind, rtype, reachable_end;
  uint32_t height, loop_pos, else_fix, fix_start;
} Ctl;

typedef struct { uint32_t at, depth; } Fix;
typedef struct { uint32_t at, callee; } CallFix;
typedef struct { uint32_t at; uint32_t type_idx; } ThunkFix;

typedef struct JitCode {
  uint8_t *mem; size_t size, code_bytes, func_bytes;
  uint32_t entry_off, oob_off;
  uint32_t *func_off;
} JitCode;

#define X16 16
#define X17 17
#define D30 30
#define D31 31
#define NO_REG 0xFF

typedef struct {
  Instance *inst; Module *m; Func *f; FuncType *ft;
  Asm *a;
  Val *vs; uint32_t nv, cap;
  int32_t gown[32], fown[32];
  int8_t *home;      /* local -> register, or -1 */
  uint32_t *mslot;   /* local -> memory slot index */
  uint32_t *refs;    /* number of K_LOCAL entries per local */
  uint32_t spill_base, local_base, frame, save_off;
  Ctl *ctl; uint32_t nctl, ctlcap;
  Fix *fix; uint32_t nfix, fixcap;
  uint32_t *trapfix[TRAP_COUNT]; uint32_t ntrapfix[TRAP_COUNT], trapcap[TRAP_COUNT];
  uint32_t *sigfix; uint32_t nsigfix, sigcap; /* call_indirect signature traps */
  CallFix *calls; uint32_t ncalls, callcap;
  ThunkFix *tfix; uint32_t ntfix, tfixcap;
  int dead; uint32_t dead_depth;
  char *err; size_t errlen;
  int failed;
} C;

/* ---------------------------------------------------------------- utils */
static void E(C *c, uint32_t ins) { a64_emit(c->a, ins); }
static uint32_t POS(C *c) { return c->a->len; }

#define GROW(arr, n, cap) do { if ((n) == (cap)) { (cap) = (cap) ? (cap) * 2 : 16; (arr) = realloc((arr), sizeof(*(arr)) * (cap)); } } while (0)

static int isfp(uint8_t t) { return t == T_F32 || t == T_F64; }
static int sf(uint8_t t) { return t == T_I64 || t == T_F64; }
static int fty(uint8_t t) { return t == T_F64; }

static void cfail(C *c, const char *msg) {
  if (!c->failed) snprintf(c->err, c->errlen, "jit: %s", msg);
  c->failed = 1;
}

static void ldst_sp(C *c, int load, int fp, int reg, uint32_t off) {
  if (!a64_uimm_ok(3, off)) { cfail(c, "frame too large"); return; }
  E(c, a64_ldst_uimm(3, fp, load, reg, SP, off));
}
static uint32_t slot(C *c, uint32_t i) { return c->spill_base + 8 * i; }

static void trap_branch(C *c, int trap, int cond /* -1: b */) {
  GROW(c->trapfix[trap], c->ntrapfix[trap], c->trapcap[trap]);
  c->trapfix[trap][c->ntrapfix[trap]++] = POS(c);
  E(c, cond < 0 ? a64_b(0) : a64_bcond(cond, 0));
}
static void trap_cbz(C *c, int trap, int sfv, int reg) {
  GROW(c->trapfix[trap], c->ntrapfix[trap], c->trapcap[trap]);
  c->trapfix[trap][c->ntrapfix[trap]++] = POS(c);
  E(c, a64_cbz(sfv, reg, 0));
}

static void mov_imm(C *c, int sfv, int rd, uint64_t v) { a64_mov_imm(c->a, sfv, rd, v); }
static void fmov_imm(C *c, uint8_t t, int fd, uint64_t bits) {
  if (bits == 0) { E(c, a64_fmov_from_gpr(fty(t), fd, ZR)); return; }
  mov_imm(c, sf(t), X16, bits);
  E(c, a64_fmov_from_gpr(fty(t), fd, X16));
}

/* --------------------------------------------------- register allocator */
static const int gpool[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static const int fpool[] = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
#define NG (int)(sizeof gpool / sizeof gpool[0])
#define NF (int)(sizeof fpool / sizeof fpool[0])

static void spill(C *c, uint32_t i);

static int alloc_reg(C *c, int fp) {
  int32_t *own = fp ? c->fown : c->gown;
  const int *pool = fp ? fpool : gpool; int n = fp ? NF : NG;
  for (int k = 0; k < n; k++) if (own[pool[k]] < 0) return pool[k];
  /* spill the deepest register-resident entry of this class */
  for (uint32_t i = 0; i < c->nv; i++) {
    Val *v = &c->vs[i];
    if (v->kind == K_REG && isfp(v->type) == fp) { int r = v->reg; spill(c, i); return r; }
  }
  cfail(c, "out of registers");
  return 0;
}
static void own_reg(C *c, int fp, int r, int32_t idx) { (fp ? c->fown : c->gown)[r] = idx; }
static void free_reg(C *c, int fp, int r) { (fp ? c->fown : c->gown)[r] = -1; }

static void push(C *c, Val v) {
  GROW(c->vs, c->nv, c->cap);
  c->vs[c->nv] = v;
  if (v.kind == K_REG) own_reg(c, isfp(v.type), v.reg, (int32_t)c->nv);
  if (v.kind == K_LOCAL) c->refs[v.idx]++;
  c->nv++;
}
static void push_reg(C *c, uint8_t t, int r) { push(c, (Val){K_REG, t, (uint8_t)r, 0, 0, 0}); }
static void push_const(C *c, uint8_t t, uint64_t v) { push(c, (Val){K_CONST, t, NO_REG, 0, 0, v}); }
static void push_flags(C *c, int cond) { push(c, (Val){K_FLAGS, T_I32, NO_REG, (uint8_t)cond, 0, 0}); }

static Val pop(C *c) {
  Val v = c->vs[--c->nv];
  if (v.kind == K_REG) free_reg(c, isfp(v.type), v.reg);
  if (v.kind == K_LOCAL) c->refs[v.idx]--;
  return v;
}

/* load local j into register r (fp or gpr) */
static void load_local(C *c, uint32_t j, int r) {
  uint8_t t = c->f->local_types[j];
  if (c->home[j] >= 0) {
    if (c->home[j] != r) E(c, isfp(t) ? a64_fmov(1, r, c->home[j]) : a64_mov(1, r, c->home[j]));
  } else ldst_sp(c, 1, isfp(t), r, c->local_base + 8 * c->mslot[j]);
}

/* emit the value of entry i into register r (does not change the entry) */
static void emit_to(C *c, uint32_t i, int r) {
  Val *v = &c->vs[i];
  int fp = isfp(v->type);
  switch (v->kind) {
  case K_REG: if (v->reg != r) E(c, fp ? a64_fmov(1, r, v->reg) : a64_mov(1, r, v->reg)); break;
  case K_CONST: if (fp) fmov_imm(c, v->type, r, v->c); else mov_imm(c, sf(v->type), r, v->c); break;
  case K_LOCAL: load_local(c, v->idx, r); break;
  case K_MEM: ldst_sp(c, 1, fp, r, slot(c, i)); break;
  case K_FLAGS: E(c, a64_cset(0, r, v->cond)); break;
  }
}

static void spill(C *c, uint32_t i) {
  Val *v = &c->vs[i];
  int fp = isfp(v->type);
  switch (v->kind) {
  case K_MEM: return;
  case K_REG: ldst_sp(c, 0, fp, v->reg, slot(c, i)); free_reg(c, fp, v->reg); break;
  case K_LOCAL:
    if (c->home[v->idx] >= 0) ldst_sp(c, 0, fp, c->home[v->idx], slot(c, i));
    else { int s = fp ? D31 : X16; load_local(c, v->idx, s); ldst_sp(c, 0, fp, s, slot(c, i)); }
    c->refs[v->idx]--;
    break;
  case K_CONST:
    if (v->c == 0) { ldst_sp(c, 0, 0, ZR, slot(c, i)); break; }
    mov_imm(c, 1, X16, v->c); ldst_sp(c, 0, 0, X16, slot(c, i));
    break;
  case K_FLAGS: E(c, a64_cset(0, X16, v->cond)); ldst_sp(c, 0, 0, X16, slot(c, i)); break;
  }
  v->kind = K_MEM; v->reg = NO_REG;
}

/* make entry i live in an owned temp register */
static int force_reg(C *c, uint32_t i) {
  Val *v = &c->vs[i];
  if (v->kind == K_REG) return v->reg;
  int fp = isfp(v->type);
  int r = alloc_reg(c, fp);
  v = &c->vs[i];
  emit_to(c, i, r);
  if (v->kind == K_LOCAL) c->refs[v->idx]--;
  v->kind = K_REG; v->reg = (uint8_t)r;
  own_reg(c, fp, r, (int32_t)i);
  return r;
}

/* register holding entry i for reading; may load into scratch `scr` */
static int use(C *c, uint32_t i, int scr) {
  Val *v = &c->vs[i];
  if (v->kind == K_REG) return v->reg;
  if (v->kind == K_LOCAL && c->home[v->idx] >= 0) return c->home[v->idx];
  emit_to(c, i, scr);
  return scr;
}
static int in_reg(C *c, uint32_t i) {
  Val *v = &c->vs[i];
  return v->kind == K_REG || (v->kind == K_LOCAL && c->home[v->idx] >= 0);
}

static void materialize_flags(C *c) {
  if (c->nv && c->vs[c->nv - 1].kind == K_FLAGS) force_reg(c, c->nv - 1);
}

/* move whatever occupies temp register r elsewhere */
static void evict(C *c, int fp, int r) {
  int32_t *own = fp ? c->fown : c->gown;
  int32_t i = own[r];
  if (i < 0) return;
  const int *pool = fp ? fpool : gpool; int n = fp ? NF : NG;
  for (int k = 0; k < n; k++) if (own[pool[k]] < 0 && pool[k] != r) {
    int nr = pool[k];
    E(c, fp ? a64_fmov(1, nr, r) : a64_mov(1, nr, r));
    c->vs[i].reg = (uint8_t)nr; own[nr] = i; own[r] = -1;
    return;
  }
  spill(c, (uint32_t)i);
}

static void flush_all(C *c) {
  for (uint32_t i = 0; i < c->nv; i++) if (c->vs[i].kind != K_CONST) spill(c, i);
}

/* materialize any lazy reads of local j (before it is overwritten) */
static void detach_local(C *c, uint32_t j) {
  if (!c->refs[j]) return;
  for (uint32_t i = 0; i < c->nv && c->refs[j]; i++)
    if (c->vs[i].kind == K_LOCAL && c->vs[i].idx == j) force_reg(c, i);
}

/* ------------------------------------------------------- control flow */
static void add_fix(C *c, uint32_t at, uint32_t depth) {
  GROW(c->fix, c->nfix, c->fixcap);
  c->fix[c->nfix++] = (Fix){at, depth};
}

/* emit a (conditional) jump to label `l` (relative depth). ins has a 0 offset */
static void jump_label(C *c, uint32_t l, uint32_t ins) {
  uint32_t d = c->nctl - 1 - l;
  Ctl *t = &c->ctl[d];
  uint32_t at = POS(c);
  E(c, ins);
  if (t->kind == 0x03) {
    if (!a64_patch(c->a->buf, at, t->loop_pos)) cfail(c, "branch out of range");
  } else {
    add_fix(c, at, d);
    t->reachable_end = 1;
  }
}

static uint8_t label_rtype(Ctl *t) { return t->kind == 0x03 ? T_VOID : t->rtype; }

/* copy top of stack into the canonical result register (x0 / d0) */
static void result_to_canon(C *c, uint8_t rt, int keep) {
  if (rt == T_VOID) return;
  int fp = isfp(rt);
  uint32_t i = c->nv - 1;
  Val *v = &c->vs[i];
  if (v->kind == K_REG && v->reg == 0) return;
  if (keep) evict(c, fp, 0);
  emit_to(c, i, 0);
}

static void push_ctl(C *c, uint8_t kind, uint8_t rt) {
  GROW(c->ctl, c->nctl, c->ctlcap);
  c->ctl[c->nctl++] = (Ctl){kind, rt, 0, c->nv, 0, UINT32_MAX, c->nfix};
}

static void resolve_fixes(C *c, uint32_t depth, uint32_t to) {
  Ctl *t = &c->ctl[depth];
  uint32_t w = t->fix_start;
  for (uint32_t k = t->fix_start; k < c->nfix; k++) {
    if (c->fix[k].depth == depth) { if (!a64_patch(c->a->buf, c->fix[k].at, to)) cfail(c, "branch out of range"); }
    else c->fix[w++] = c->fix[k];
  }
  c->nfix = w;
}

/* reset abstract stack to height h with all temps free (merge point) */
static void reset_stack(C *c, uint32_t h) {
  while (c->nv > h) pop(c);
  for (int k = 0; k < 32; k++) { c->gown[k] = -1; c->fown[k] = -1; }
}

/* ------------------------------------------------------------ skipping */
static uint32_t rleb(const uint8_t **pp) {
  const uint8_t *p = *pp; uint32_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; if (s < 32) r |= (uint32_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  *pp = p; return r;
}
static int32_t rsleb32(const uint8_t **pp) {
  const uint8_t *p = *pp; uint32_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; if (s < 32) r |= (uint32_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  if (s < 32 && (b & 0x40)) r |= ~0u << s;
  *pp = p; return (int32_t)r;
}
static int64_t rsleb64(const uint8_t **pp) {
  const uint8_t *p = *pp; uint64_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; if (s < 64) r |= (uint64_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  if (s < 64 && (b & 0x40)) r |= ~0ull << s;
  *pp = p; return (int64_t)r;
}
static void skip_imm(uint8_t op, const uint8_t **pp) {
  switch (op) {
  case 0x02: case 0x03: case 0x04: (*pp)++; break;
  case 0x0C: case 0x0D: case 0x10: case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: rleb(pp); break;
  case 0x0E: { uint32_t n = rleb(pp); for (uint32_t i = 0; i <= n; i++) rleb(pp); break; }
  case 0x11: rleb(pp); rleb(pp); break;
  case 0x28 ... 0x3E: rleb(pp); rleb(pp); break;
  case 0x3F: case 0x40: rleb(pp); break;
  case 0x41: rsleb32(pp); break;
  case 0x42: rsleb64(pp); break;
  case 0x43: *pp += 4; break;
  case 0x44: *pp += 8; break;
  case 0xFC: { uint32_t s = rleb(pp); if (s == 10) { rleb(pp); rleb(pp); } else if (s == 11) rleb(pp); break; }
  default: break;
  }
}

/* --------------------------------------------------------------- calls */
typedef struct { int fp; int reg; int stack; } ArgLoc;

static void arg_locs(const FuncType *t, ArgLoc *locs, uint32_t *nstack) {
  int ni = 0, nf = 0; uint32_t ns = 0;
  for (uint32_t i = 0; i < t->nparams; i++) {
    int fp = isfp(t->params[i]);
    locs[i].fp = fp; locs[i].stack = -1; locs[i].reg = -1;
    if (fp) { if (nf < 8) locs[i].reg = nf++; else locs[i].stack = (int)ns++; }
    else { if (ni < 8) locs[i].reg = ni++; else locs[i].stack = (int)ns++; }
  }
  if (nstack) *nstack = ns;
}

static void reload_memsize(C *c) {
  if (!c->m->has_mem || jit_guard_pages) return;
  E(c, a64_ldr64(X16, 19, offsetof(Instance, mem)));
  E(c, a64_ldr64(21, X16, offsetof(Memory, size)));
}

/* Prepare arguments for a call of type t whose args are the top entries.
 * Afterwards all temps are free and args sit in ABI registers / stack.
 * Uses only x16 / d31 as scratch (x17 survives). */
static void setup_args(C *c, const FuncType *t) {
  uint32_t np = t->nparams;
  materialize_flags(c);
  uint32_t base = c->nv - np;
  /* spill everything below the arguments that lives in caller-saved regs */
  for (uint32_t i = 0; i < base; i++) if (c->vs[i].kind == K_REG) spill(c, i);
  ArgLoc locs[np + 1];
  arg_locs(t, locs, NULL);
  /* stack args first (they only read sources) */
  for (uint32_t k = 0; k < np; k++) if (locs[k].stack >= 0) {
    uint32_t i = base + k; int fp = locs[k].fp;
    int r = use(c, i, fp ? D31 : X16);
    E(c, a64_ldst_uimm(3, fp, 0, r, SP, 8u * (uint32_t)locs[k].stack));
  }
  /* parallel register moves: REG sources may overlap ABI destinations */
  for (int fp = 0; fp < 2; fp++) {
    int pending[16]; int npend = 0;
    for (uint32_t k = 0; k < np; k++)
      if (locs[k].stack < 0 && locs[k].fp == fp && c->vs[base + k].kind == K_REG) pending[npend++] = (int)k;
    while (npend) {
      int progress = 0;
      for (int q = 0; q < npend; q++) {
        int k = pending[q];
        int dst = locs[k].reg;
        int blocked = 0;
        for (int q2 = 0; q2 < npend; q2++)
          if (q2 != q && c->vs[base + pending[q2]].reg == dst) { blocked = 1; break; }
        if (blocked) continue;
        int src = c->vs[base + k].reg;
        if (src != dst) E(c, fp ? a64_fmov(1, dst, src) : a64_mov(1, dst, src));
        pending[q] = pending[--npend];
        progress = 1;
        break;
      }
      if (!progress) { /* cycle: park one source in scratch */
        int k = pending[0];
        int src = c->vs[base + k].reg;
        int scr = fp ? D31 : X16;
        E(c, fp ? a64_fmov(1, scr, src) : a64_mov(1, scr, src));
        c->vs[base + k].reg = (uint8_t)scr;
      }
    }
  }
  /* remaining sources: locals, constants, memory (never read ABI regs) */
  for (uint32_t k = 0; k < np; k++) {
    if (locs[k].stack >= 0 || c->vs[base + k].kind == K_REG) continue;
    emit_to(c, base + k, locs[k].reg);
  }
  for (uint32_t k = 0; k < np; k++) pop(c);
  for (int k = 0; k < 32; k++) { c->gown[k] = -1; c->fown[k] = -1; }
}

static void push_result(C *c, const FuncType *t) {
  if (t->nresults) push_reg(c, t->result, 0);
}

static void emit_call(C *c, uint32_t fidx) {
  const FuncType *t = &c->m->types[c->m->funcs[fidx].type_idx];
  setup_args(c, t);
  GROW(c->calls, c->ncalls, c->callcap);
  c->calls[c->ncalls++] = (CallFix){POS(c), fidx};
  E(c, a64_bl(0));
  reload_memsize(c);
  push_result(c, t);
}

static void emit_call_indirect(C *c, uint32_t ti) {
  const FuncType *t = &c->m->types[ti];
  materialize_flags(c);
  int ri = use(c, c->nv - 1, X17);
  if (ri != X17) E(c, a64_mov(1, X17, ri));
  pop(c);
  setup_args(c, t); /* x17 (table index) survives */
  E(c, a64_ldr64(X16, 19, offsetof(Instance, table)));
  E(c, a64_ldst_uimm(2, 0, 1, 9, X16, offsetof(Table, size)));
  E(c, a64_cmp(0, X17, 9));
  trap_branch(c, TRAP_UNDEF_ELEM, HS);
  E(c, a64_ldr64(X16, X16, offsetof(Table, entries)));
  E(c, a64_add_lsl(1, X16, X16, X17, 5));
  E(c, a64_ldst_uimm(2, 0, 1, 9, X16, offsetof(TableEntry, sig)));
  uint32_t sig = c->inst->sig_ids[ti];
  if (sig >= (1u << 24)) { cfail(c, "too many signatures"); return; }
  if (sig >= 4096) E(c, a64_sub_imm(0, 9, 9, sig & 0xFFF000u));
  E(c, a64_cmp_imm(0, 9, sig & 0xFFF));
  GROW(c->sigfix, c->nsigfix, c->sigcap);
  c->sigfix[c->nsigfix++] = POS(c);
  E(c, a64_bcond(NE, 0));
  /* same instance: direct call through the table's code pointer */
  E(c, a64_ldr64(9, X16, offsetof(TableEntry, inst)));
  E(c, a64_cmp(1, 9, 19));
  uint32_t bne = POS(c); E(c, a64_bcond(NE, 0));
  E(c, a64_ldr64(X16, X16, offsetof(TableEntry, code)));
  E(c, a64_blr(X16));
  uint32_t bdone = POS(c); E(c, a64_b(0));
  a64_patch(c->a->buf, bne, POS(c));
  GROW(c->tfix, c->ntfix, c->tfixcap);
  c->tfix[c->ntfix++] = (ThunkFix){POS(c), ti};
  E(c, a64_bl(0));
  a64_patch(c->a->buf, bdone, POS(c));
  reload_memsize(c);
  push_result(c, t);
}

/* call a C helper: x0 = instance, w1.. = args already in place */
static void call_helper(C *c, size_t field) {
  E(c, a64_mov(1, 0, 19));
  E(c, a64_ldr64(X16, 19, (uint32_t)field));
  E(c, a64_blr(X16));
}

/* ------------------------------------------------------------- memory */
static const uint8_t ld_size[14] = {2, 3, 2, 3, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2};
static const uint8_t ld_opc[14]  = {1, 1, 1, 1, 3, 1, 3, 1, 2, 1, 2, 1, 2, 1};
static const uint8_t ld_type[14] = {T_I32, T_I64, T_F32, T_F64, T_I32, T_I32, T_I32, T_I32,
                                    T_I64, T_I64, T_I64, T_I64, T_I64, T_I64};
static const uint8_t st_size[9] = {2, 3, 2, 3, 0, 1, 0, 1, 2};

typedef struct { int base, idx; uint32_t imm; int regoff; } Addr;

/* bounds-check (unless guard pages) and form the address of a memory access.
 * Address operand uses x17 as scratch, the check uses x16. */
static Addr mem_addr(C *c, uint32_t ai, uint64_t off, int size) {
  Addr ad = {0};
  uint32_t bytes = 1u << size;
  Val *v = &c->vs[ai];
  if (v->kind == K_CONST && (jit_flags & JF_IMM)) {
    uint64_t ea = (uint64_t)(uint32_t)v->c + off;
    if (!jit_guard_pages) {
      mov_imm(c, 1, X16, ea + bytes);
      E(c, a64_cmp(1, X16, 21));
      trap_branch(c, TRAP_MEM_OOB, HI);
    }
    if (a64_uimm_ok(size, ea)) { ad.base = 20; ad.imm = (uint32_t)ea; ad.regoff = 0; }
    else { mov_imm(c, 1, X16, ea); ad.base = 20; ad.idx = X16; ad.regoff = 1; }
    return ad;
  }
  int ra = use(c, ai, X17);
  if (!jit_guard_pages) {
    uint64_t end = off + bytes;
    if (end < 4096) E(c, a64_add_imm(1, X16, ra, (uint32_t)end));
    else { mov_imm(c, 1, X16, end); E(c, a64_add(1, X16, ra, X16)); }
    E(c, a64_cmp(1, X16, 21));
    trap_branch(c, TRAP_MEM_OOB, HI);
  }
  if (off == 0) { ad.base = 20; ad.idx = ra; ad.regoff = 1; }
  else if (a64_uimm_ok(size, off)) { E(c, a64_add(1, X16, 20, ra)); ad.base = X16; ad.imm = (uint32_t)off; ad.regoff = 0; }
  else {
    mov_imm(c, 1, X16, off);
    E(c, a64_add(1, X16, ra, X16));
    ad.base = 20; ad.idx = X16; ad.regoff = 1;
  }
  return ad;
}

static void emit_ldst(C *c, Addr ad, int size, int v, int opc, int rt) {
  if (ad.regoff) E(c, a64_ldst_reg(size, v, opc, rt, ad.base, ad.idx, 3, 0));
  else E(c, a64_ldst_uimm(size, v, opc, rt, ad.base, ad.imm));
}

static void emit_load(C *c, uint8_t op, uint64_t off) {
  int k = op - 0x28;
  int size = ld_size[k]; uint8_t t = ld_type[k]; int fp = isfp(t);
  Addr ad = mem_addr(c, c->nv - 1, off, size);
  pop(c);
  int rd = alloc_reg(c, fp);
  emit_ldst(c, ad, size, fp, ld_opc[k], rd);
  push_reg(c, t, rd);
}

static void emit_store(C *c, uint8_t op, uint64_t off) {
  int k = op - 0x36;
  int size = st_size[k];
  Val *val = &c->vs[c->nv - 1];
  int fp = isfp(val->type);
  int rv;
  if (val->kind == K_CONST && val->c == 0 && !fp) rv = ZR;
  else if (in_reg(c, c->nv - 1)) rv = use(c, c->nv - 1, 0);
  else rv = force_reg(c, c->nv - 1);
  Addr ad = mem_addr(c, c->nv - 2, off, size);
  emit_ldst(c, ad, size, fp, 0, rv);
  pop(c); pop(c);
}

/* -------------------------------------------------------- arithmetic */
static int imm_ok(C *c, uint32_t i) { return (jit_flags & JF_IMM) && c->vs[i].kind == K_CONST; }

static void swap_top2(C *c) {
  uint32_t ia = c->nv - 2, ib = c->nv - 1;
  Val tmp = c->vs[ia]; c->vs[ia] = c->vs[ib]; c->vs[ib] = tmp;
  if (c->vs[ia].kind == K_REG) own_reg(c, isfp(c->vs[ia].type), c->vs[ia].reg, (int32_t)ia);
  if (c->vs[ib].kind == K_REG) own_reg(c, isfp(c->vs[ib].type), c->vs[ib].reg, (int32_t)ib);
}

/* pick a temp for rem's quotient distinct from ra, rb (rd itself if possible) */
static int rem_tmp(int rd, int ra, int rb) {
  if (rd != ra && rd != rb) return rd;
  if (ra != X16 && rb != X16) return X16;
  return X17;
}

static void int_binop(C *c, uint8_t op, uint8_t t) {
  int s = sf(t);
  int k = op - (t == T_I32 ? 0x6A : 0x7C);
  /* 0 add 1 sub 2 mul 3 div_s 4 div_u 5 rem_s 6 rem_u 7 and 8 or 9 xor 10 shl 11 shr_s 12 shr_u 13 rotl 14 rotr */
  uint32_t ia = c->nv - 2, ib = c->nv - 1;
  uint64_t mask = s ? ~0ull : 0xFFFFFFFFull;
  int bits = s ? 64 : 32;
  if ((k == 0 || k == 2 || k == 7 || k == 8 || k == 9) && imm_ok(c, ia) && !imm_ok(c, ib)) swap_top2(c);
  if (imm_ok(c, ib)) {
    uint64_t imm = c->vs[ib].c & mask;
    uint32_t bm;
    int ra, rd;
    switch (k) {
    case 0: case 1: {
      uint64_t neg = (-imm) & mask;
      int sub = k == 1;
      if (a64_addsub_imm_ok(imm)) {}
      else if (a64_addsub_imm_ok(neg)) { imm = neg; sub = !sub; }
      else break;
      ra = use(c, ia, X16); pop(c); pop(c);
      rd = alloc_reg(c, 0);
      E(c, sub ? a64_sub_imm(s, rd, ra, (uint32_t)imm) : a64_add_imm(s, rd, ra, (uint32_t)imm));
      push_reg(c, t, rd);
      return;
    }
    case 7: case 8: case 9:
      if (!a64_bitmask_imm(imm, s, &bm)) break;
      ra = use(c, ia, X16); pop(c); pop(c);
      rd = alloc_reg(c, 0);
      E(c, enc_logic_imm(s, k == 7 ? 0 : k == 8 ? 1 : 2, rd, ra, bm));
      push_reg(c, t, rd);
      return;
    case 10: case 11: case 12: case 13: case 14: {
      int sh = (int)(imm & (uint64_t)(bits - 1));
      ra = use(c, ia, X16); pop(c); pop(c);
      rd = alloc_reg(c, 0);
      if (k == 10) E(c, a64_lsl_imm(s, rd, ra, sh));
      else if (k == 11) E(c, a64_asr_imm(s, rd, ra, sh));
      else if (k == 12) E(c, a64_lsr_imm(s, rd, ra, sh));
      else if (k == 13) E(c, a64_ror_imm(s, rd, ra, (bits - sh) & (bits - 1)));
      else E(c, a64_ror_imm(s, rd, ra, sh));
      push_reg(c, t, rd);
      return;
    }
    case 3: case 4: case 5: case 6: {
      /* constant divisor: skip the zero / overflow checks when provably safe */
      int64_t dv = s ? (int64_t)imm : (int64_t)(int32_t)(uint32_t)imm;
      if (imm == 0 || (k == 3 && dv == -1)) break;
      ra = use(c, ia, X16);
      pop(c); pop(c);
      rd = alloc_reg(c, 0);
      if (k == 5 && dv == -1) { E(c, a64_mov(s, rd, ZR)); push_reg(c, t, rd); return; }
      mov_imm(c, s, X17, imm);
      if (k == 3) E(c, a64_sdiv(s, rd, ra, X17));
      else if (k == 4) E(c, a64_udiv(s, rd, ra, X17));
      else {
        int tmp = rem_tmp(rd, ra, X17);
        E(c, k == 5 ? a64_sdiv(s, tmp, ra, X17) : a64_udiv(s, tmp, ra, X17));
        E(c, a64_msub(s, rd, tmp, X17, ra));
      }
      push_reg(c, t, rd);
      return;
    }
    default: break;
    }
  }
  /* general register-register form */
  int rb = use(c, ib, X17);
  int ra = use(c, ia, X16);
  pop(c); pop(c);
  int rd = alloc_reg(c, 0);
  switch (k) {
  case 0: E(c, a64_add(s, rd, ra, rb)); break;
  case 1: E(c, a64_sub(s, rd, ra, rb)); break;
  case 2: E(c, a64_mul(s, rd, ra, rb)); break;
  case 3: case 4: case 5: case 6:
    trap_cbz(c, TRAP_DIV_ZERO, s, rb);
    if (k == 3) {
      E(c, a64_cmn_imm(s, rb, 1));
      E(c, a64_ccmp_imm(s, ra, 1, 0, EQ));
      trap_branch(c, TRAP_INT_OVERFLOW, VS);
      E(c, a64_sdiv(s, rd, ra, rb));
    } else if (k == 4) E(c, a64_udiv(s, rd, ra, rb));
    else {
      int tmp = rem_tmp(rd, ra, rb);
      E(c, k == 5 ? a64_sdiv(s, tmp, ra, rb) : a64_udiv(s, tmp, ra, rb));
      E(c, a64_msub(s, rd, tmp, rb, ra));
    }
    break;
  case 7: E(c, a64_and(s, rd, ra, rb)); break;
  case 8: E(c, a64_orr(s, rd, ra, rb)); break;
  case 9: E(c, a64_eor(s, rd, ra, rb)); break;
  case 10: E(c, a64_lslv(s, rd, ra, rb)); break;
  case 11: E(c, a64_asrv(s, rd, ra, rb)); break;
  case 12: E(c, a64_lsrv(s, rd, ra, rb)); break;
  case 13: E(c, a64_neg(s, X17, rb)); E(c, a64_rorv(s, rd, ra, X17)); break;
  case 14: E(c, a64_rorv(s, rd, ra, rb)); break;
  }
  push_reg(c, t, rd);
}

static const uint8_t icmp_cond[10] = {EQ, NE, LT, LO, GT, HI, LE, LS, GE, HS};
static const uint8_t fcmp_cond[6] = {EQ, NE, MI, GT, LS, GE};

static void finish_cond(C *c, int cond) {
  if (jit_flags & JF_FUSE) push_flags(c, cond);
  else { int rd = alloc_reg(c, 0); E(c, a64_cset(0, rd, cond)); push_reg(c, T_I32, rd); }
}

static void int_cmp(C *c, uint8_t op, uint8_t t) {
  int s = sf(t);
  int k = op - (t == T_I32 ? 0x46 : 0x51);
  int cond = icmp_cond[k];
  uint32_t ia = c->nv - 2, ib = c->nv - 1;
  uint64_t mask = s ? ~0ull : 0xFFFFFFFFull;
  if (imm_ok(c, ia) && !imm_ok(c, ib)) {
    static const uint8_t mirror[15] = {[EQ] = EQ, [NE] = NE, [LT] = GT, [GT] = LT, [LE] = GE, [GE] = LE,
                                       [LO] = HI, [HI] = LO, [LS] = HS, [HS] = LS};
    swap_top2(c);
    cond = mirror[cond];
  }
  if (imm_ok(c, ib)) {
    uint64_t imm = c->vs[ib].c & mask;
    uint64_t neg = (-imm) & mask;
    if (imm < 4096 || (neg < 4096 && neg != 0)) {
      int ra = use(c, ia, X16);
      pop(c); pop(c);
      if (imm < 4096) E(c, a64_cmp_imm(s, ra, (uint32_t)imm));
      else E(c, a64_cmn_imm(s, ra, (uint32_t)neg));
      finish_cond(c, cond);
      return;
    }
  }
  int rb = use(c, ib, X17);
  int ra = use(c, ia, X16);
  pop(c); pop(c);
  E(c, a64_cmp(s, ra, rb));
  finish_cond(c, cond);
}

static void float_cmp(C *c, uint8_t op, uint8_t t) {
  int k = op - (t == T_F32 ? 0x5B : 0x61);
  int rb = use(c, c->nv - 1, D31);
  int ra = use(c, c->nv - 2, D30);
  pop(c); pop(c);
  E(c, a64_fcmp(fty(t), ra, rb));
  finish_cond(c, fcmp_cond[k]);
}

static void float_binop(C *c, uint8_t op, uint8_t t) {
  int k = op - (t == T_F32 ? 0x92 : 0xA0); /* add sub mul div min max copysign */
  int ty = fty(t);
  int rb = use(c, c->nv - 1, D31);
  int ra = use(c, c->nv - 2, D30);
  pop(c); pop(c);
  int rd = alloc_reg(c, 1);
  switch (k) {
  case 0: E(c, a64_fadd(ty, rd, ra, rb)); break;
  case 1: E(c, a64_fsub(ty, rd, ra, rb)); break;
  case 2: E(c, a64_fmul(ty, rd, ra, rb)); break;
  case 3: E(c, a64_fdiv(ty, rd, ra, rb)); break;
  case 4: E(c, a64_fmin(ty, rd, ra, rb)); break;
  case 5: E(c, a64_fmax(ty, rd, ra, rb)); break;
  case 6: {
    uint32_t bm1, bm2;
    a64_bitmask_imm(ty ? 0x7FFFFFFFFFFFFFFFull : 0x7FFFFFFFu, ty, &bm1);
    a64_bitmask_imm(ty ? 0x8000000000000000ull : 0x80000000u, ty, &bm2);
    E(c, a64_fmov_to_gpr(ty, X16, ra));
    E(c, a64_fmov_to_gpr(ty, X17, rb));
    E(c, enc_logic_imm(ty, 0, X16, X16, bm1));
    E(c, enc_logic_imm(ty, 0, X17, X17, bm2));
    E(c, a64_orr(ty, X16, X16, X17));
    E(c, a64_fmov_from_gpr(ty, rd, X16));
    break;
  }
  }
  push_reg(c, t, rd);
}

static void float_unop(C *c, uint8_t op, uint8_t t) {
  int k = op - (t == T_F32 ? 0x8B : 0x99); /* abs neg ceil floor trunc nearest sqrt */
  int ty = fty(t);
  int ra = use(c, c->nv - 1, D31);
  pop(c);
  int rd = alloc_reg(c, 1);
  switch (k) {
  case 0: E(c, a64_fabs(ty, rd, ra)); break;
  case 1: E(c, a64_fneg(ty, rd, ra)); break;
  case 2: E(c, a64_frintp(ty, rd, ra)); break;
  case 3: E(c, a64_frintm(ty, rd, ra)); break;
  case 4: E(c, a64_frintz(ty, rd, ra)); break;
  case 5: E(c, a64_frintn(ty, rd, ra)); break;
  case 6: E(c, a64_fsqrt(ty, rd, ra)); break;
  }
  push_reg(c, t, rd);
}

static void int_unop(C *c, uint8_t op, uint8_t t) {
  int s = sf(t);
  int k = op - (t == T_I32 ? 0x67 : 0x79); /* clz ctz popcnt */
  int ra = use(c, c->nv - 1, X16);
  pop(c);
  int rd = alloc_reg(c, 0);
  if (k == 0) E(c, a64_clz(s, rd, ra));
  else if (k == 1) { E(c, a64_rbit(s, X16, ra)); E(c, a64_clz(s, rd, X16)); }
  else {
    E(c, a64_fmov_from_gpr(1, D31, ra));
    E(c, a64_cnt8b(D31, D31));
    E(c, a64_addv8b(D31, D31));
    E(c, a64_fmov_to_gpr(0, rd, D31));
  }
  push_reg(c, t, rd);
}

/* float -> int trapping truncation */
static void trunc_trap(C *c, int is64, int sgn, uint8_t ft) {
  int ty = fty(ft);
  int ra = use(c, c->nv - 1, D30);
  pop(c);
  int rd = alloc_reg(c, 0);
  E(c, a64_fcmp(ty, ra, ra));
  trap_branch(c, TRAP_INVALID_CONV, VS);
  if (!is64) {
    /* exact: truncate to 64 bits (saturating), then check it fits 32 bits */
    E(c, a64_fcvtzs(1, ty, X16, ra));
    E(c, sgn ? a64_cmp_sxtw(X16, X16) : a64_cmp_uxtw(X16, X16));
    trap_branch(c, TRAP_INT_OVERFLOW, NE);
    E(c, a64_mov(0, rd, X16));
  } else {
    double hi = sgn ? 9223372036854775808.0 : 18446744073709551616.0;
    double lo = sgn ? -9223372036854775808.0 : -1.0;
    uint64_t hb, lb;
    if (ty) { memcpy(&hb, &hi, 8); memcpy(&lb, &lo, 8); }
    else { float h = (float)hi, l = (float)lo; uint32_t u; memcpy(&u, &h, 4); hb = u; memcpy(&u, &l, 4); lb = u; }
    fmov_imm(c, ft, D31, hb);
    E(c, a64_fcmp(ty, ra, D31));
    trap_branch(c, TRAP_INT_OVERFLOW, GE);
    fmov_imm(c, ft, D31, lb);
    E(c, a64_fcmp(ty, ra, D31));
    trap_branch(c, TRAP_INT_OVERFLOW, sgn ? LT : LS);
    E(c, sgn ? a64_fcvtzs(1, ty, rd, ra) : a64_fcvtzu(1, ty, rd, ra));
  }
  push_reg(c, is64 ? T_I64 : T_I32, rd);
}

static void convert(C *c, uint8_t op) {
  const OpSig *g = &op_sigs[op];
  switch (op) {
  case 0xA7: { /* wrap: must clear the upper half */
    int ra = use(c, c->nv - 1, X16); pop(c);
    int rd = alloc_reg(c, 0); E(c, a64_mov(0, rd, ra)); push_reg(c, T_I32, rd); return;
  }
  case 0xA8: trunc_trap(c, 0, 1, T_F32); return;
  case 0xA9: trunc_trap(c, 0, 0, T_F32); return;
  case 0xAA: trunc_trap(c, 0, 1, T_F64); return;
  case 0xAB: trunc_trap(c, 0, 0, T_F64); return;
  case 0xAE: trunc_trap(c, 1, 1, T_F32); return;
  case 0xAF: trunc_trap(c, 1, 0, T_F32); return;
  case 0xB0: trunc_trap(c, 1, 1, T_F64); return;
  case 0xB1: trunc_trap(c, 1, 0, T_F64); return;
  case 0xAC: case 0xC4: {
    int ra = use(c, c->nv - 1, X16); pop(c);
    int rd = alloc_reg(c, 0); E(c, a64_sxtw(rd, ra)); push_reg(c, T_I64, rd); return;
  }
  case 0xAD: { /* extend_u: i32 values are kept zero-extended, so just retype */
    Val *v = &c->vs[c->nv - 1];
    if (v->kind == K_CONST) { v->type = T_I64; v->c = (uint32_t)v->c; return; }
    force_reg(c, c->nv - 1);
    c->vs[c->nv - 1].type = T_I64;
    return;
  }
  case 0xC0: case 0xC1: case 0xC2: case 0xC3: {
    int s = op >= 0xC2;
    int ra = use(c, c->nv - 1, X16); pop(c);
    int rd = alloc_reg(c, 0);
    E(c, (op & 1) ? a64_sxth(s, rd, ra) : a64_sxtb(s, rd, ra));
    push_reg(c, s ? T_I64 : T_I32, rd); return;
  }
  case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB7: case 0xB8: case 0xB9: case 0xBA: {
    int ra = use(c, c->nv - 1, X16); pop(c);
    int rd = alloc_reg(c, 1);
    int s = g->a == T_I64, ty = g->r == T_F64;
    int sgn = (op == 0xB2 || op == 0xB4 || op == 0xB7 || op == 0xB9);
    E(c, sgn ? a64_scvtf(s, ty, rd, ra) : a64_ucvtf(s, ty, rd, ra));
    push_reg(c, g->r, rd); return;
  }
  case 0xB6: case 0xBB: {
    int ra = use(c, c->nv - 1, D31); pop(c);
    int rd = alloc_reg(c, 1);
    E(c, op == 0xB6 ? a64_fcvt_d2s(rd, ra) : a64_fcvt_s2d(rd, ra));
    push_reg(c, g->r, rd); return;
  }
  case 0xBC: case 0xBD: { /* float bits -> int */
    Val *v = &c->vs[c->nv - 1];
    if (v->kind == K_CONST || v->kind == K_MEM) { v->type = g->r; return; }
    int ra = use(c, c->nv - 1, D31); pop(c);
    int rd = alloc_reg(c, 0);
    E(c, a64_fmov_to_gpr(op == 0xBD, rd, ra));
    push_reg(c, g->r, rd); return;
  }
  case 0xBE: case 0xBF: {
    Val *v = &c->vs[c->nv - 1];
    if (v->kind == K_CONST || v->kind == K_MEM) { v->type = g->r; return; }
    int ra = use(c, c->nv - 1, X16); pop(c);
    int rd = alloc_reg(c, 1);
    E(c, a64_fmov_from_gpr(op == 0xBF, rd, ra));
    push_reg(c, g->r, rd); return;
  }
  }
}

static void sat_trunc(C *c, uint32_t sub) {
  const OpSig *g = &fc_sigs[sub];
  int ty = g->a == T_F64, s = g->r == T_I64, sgn = !(sub & 1);
  int ra = use(c, c->nv - 1, D31); pop(c);
  int rd = alloc_reg(c, 0);
  E(c, sgn ? a64_fcvtzs(s, ty, rd, ra) : a64_fcvtzu(s, ty, rd, ra));
  push_reg(c, g->r, rd);
}

/* ------------------------------------------------------- local / global */
static void set_local(C *c, uint32_t j, int tee) {
  uint32_t i = c->nv - 1;
  Val *v = &c->vs[i];
  uint8_t t = c->f->local_types[j];
  if (v->kind == K_LOCAL && v->idx == j) { if (!tee) pop(c); return; }
  detach_local(c, j);
  v = &c->vs[i];
  int fp = isfp(t);
  if (c->home[j] >= 0) emit_to(c, i, c->home[j]);
  else {
    int r;
    if (v->kind == K_CONST && v->c == 0) { r = ZR; fp = 0; }
    else r = use(c, i, fp ? D31 : X16);
    ldst_sp(c, 0, fp, r, c->local_base + 8 * c->mslot[j]);
  }
  pop(c);
  if (tee) push(c, (Val){K_LOCAL, t, NO_REG, 0, j, 0});
}

static void global_addr(C *c, uint32_t g, int *base, uint32_t *off) {
  if (!c->m->globals[g].imported) {
    uint32_t o = (uint32_t)(offsetof(Instance, gvals) + 8 * g);
    if (a64_uimm_ok(3, o)) { *base = 19; *off = o; return; }
    mov_imm(c, 1, X16, o);
    E(c, a64_add(1, X16, 19, X16));
  } else {
    E(c, a64_ldr64(X16, 19, offsetof(Instance, global_ptrs)));
    E(c, a64_ldr64(X16, X16, 8 * g));
  }
  *base = X16; *off = 0;
}

static void global_get(C *c, uint32_t g) {
  uint8_t t = c->m->globals[g].type;
  int fp = isfp(t);
  int rd = alloc_reg(c, fp);
  int base; uint32_t off;
  global_addr(c, g, &base, &off);
  E(c, a64_ldst_uimm(3, fp, 1, rd, base, off));
  push_reg(c, t, rd);
}

static void global_set(C *c, uint32_t g) {
  uint8_t t = c->m->globals[g].type;
  int fp = isfp(t);
  int rv = use(c, c->nv - 1, fp ? D31 : X17);
  int base; uint32_t off;
  global_addr(c, g, &base, &off);
  E(c, a64_ldst_uimm(3, fp, 0, rv, base, off));
  pop(c);
}

/* ------------------------------------------------------------ select */
static void emit_select(C *c) {
  uint32_t ic = c->nv - 1;
  uint8_t t = c->vs[c->nv - 2].type;
  int fp = isfp(t);
  if (c->vs[ic].kind != K_FLAGS && !in_reg(c, ic)) force_reg(c, ic);
  int rb = use(c, c->nv - 2, fp ? D31 : X17);
  int ra = use(c, c->nv - 3, fp ? D30 : X16);
  int cond;
  Val cv = c->vs[ic];
  if (cv.kind == K_FLAGS) cond = cv.cond;
  else { E(c, a64_cmp_imm(0, use(c, ic, 0), 0)); cond = NE; }
  pop(c); pop(c); pop(c);
  int rd = alloc_reg(c, fp);
  E(c, fp ? a64_fcsel(fty(t), rd, ra, rb, cond) : a64_csel(sf(t), rd, ra, rb, cond));
  push_reg(c, t, rd);
}

/* ------------------------------------------------------------ function */
static void compile_func(C *c, uint32_t fidx) {
  Module *m = c->m;
  Func *f = &m->funcs[fidx];
  FuncType *ft = &m->types[f->type_idx];
  c->f = f; c->ft = ft;
  c->nv = 0; c->nctl = 0; c->nfix = 0; c->dead = 0; c->dead_depth = 0; c->nsigfix = 0;
  for (int k = 0; k < TRAP_COUNT; k++) c->ntrapfix[k] = 0;
  for (int k = 0; k < 32; k++) { c->gown[k] = -1; c->fown[k] = -1; }
  uint32_t nl = f->nlocals;
  c->home = malloc(nl + 1); c->mslot = malloc(sizeof(uint32_t) * (nl + 1));
  c->refs = calloc(nl + 1, sizeof(uint32_t));

  /* register-allocate the hottest locals (use counts weighted by loop depth,
   * collected by the validator) into callee-saved registers */
  for (uint32_t j = 0; j < nl; j++) c->home[j] = -1;
  int nx = 0, nd = 0;
  if (jit_flags & JF_REGLOCALS) {
    for (int fpc = 0; fpc < 2; fpc++) {
      int limit = fpc ? 8 : 7;
      for (int got = 0; got < limit; got++) {
        int best = -1; uint32_t bu = 0;
        for (uint32_t j = 0; j < nl; j++)
          if (c->home[j] < 0 && isfp(f->local_types[j]) == fpc && f->local_uses[j] > bu) { bu = f->local_uses[j]; best = (int)j; }
        if (best < 0) break;
        c->home[best] = (int8_t)(fpc ? 8 + nd++ : 22 + nx++);
      }
    }
  }
  uint32_t nmem = 0;
  for (uint32_t j = 0; j < nl; j++) if (c->home[j] < 0) c->mslot[j] = nmem++;

  uint32_t out_sz = f->max_out * 8;
  c->spill_base = out_sz;
  c->local_base = out_sz + 8 * (f->max_stack + 1);
  uint32_t save_sz = 8 * ((uint32_t)nx + (uint32_t)nd);
  c->save_off = c->local_base + 8 * nmem;
  c->frame = (c->save_off + save_sz + 15) & ~15u;
  if (c->frame + 64 >= 32760) { cfail(c, "frame too large"); return; }

  /* prologue */
  E(c, a64_ldstp(0, 3, 0, FP, LR, SP, -16));
  E(c, a64_mov_sp(FP, SP));
  if (c->frame >= 4096) E(c, a64_sub_imm(1, SP, SP, c->frame & ~0xFFFu));
  if (c->frame & 0xFFF) E(c, a64_sub_imm(1, SP, SP, c->frame & 0xFFF));
  E(c, a64_mov_sp(X16, SP));
  E(c, a64_ldr64(X17, 19, offsetof(Instance, stack_limit)));
  E(c, a64_cmp(1, X16, X17));
  trap_branch(c, TRAP_STACK_OVERFLOW, LO);
  for (int k = 0; k < nx; k++) ldst_sp(c, 0, 0, 22 + k, c->save_off + 8 * (uint32_t)k);
  for (int k = 0; k < nd; k++) ldst_sp(c, 0, 1, 8 + k, c->save_off + 8 * (uint32_t)(nx + k));
  ArgLoc locs[ft->nparams + 1];
  arg_locs(ft, locs, NULL);
  for (uint32_t j = 0; j < ft->nparams; j++) {
    int fp = locs[j].fp;
    int src;
    if (locs[j].stack >= 0) {
      src = fp ? D31 : X16;
      ldst_sp(c, 1, fp, src, c->frame + 16 + 8 * (uint32_t)locs[j].stack);
    } else src = locs[j].reg;
    if (c->home[j] >= 0) E(c, fp ? a64_fmov(1, c->home[j], src) : a64_mov(1, c->home[j], src));
    else ldst_sp(c, 0, fp, src, c->local_base + 8 * c->mslot[j]);
  }
  for (uint32_t j = ft->nparams; j < nl; j++) {
    int fp = isfp(f->local_types[j]);
    if (c->home[j] >= 0) E(c, fp ? a64_fmov_from_gpr(1, c->home[j], ZR) : a64_mov(1, c->home[j], ZR));
    else ldst_sp(c, 0, 0, ZR, c->local_base + 8 * c->mslot[j]);
  }

  push_ctl(c, 0x00, ft->nresults ? ft->result : T_VOID);
  const uint8_t *p = f->code;
  while (!c->failed) {
    uint8_t op = *p++;
    if (c->dead) {
      /* skip unreachable code, tracking nesting */
      if (op == 0x02 || op == 0x03 || op == 0x04) { c->dead_depth++; skip_imm(op, &p); continue; }
      if (op == 0x05 && c->dead_depth == 0) {
        Ctl *t = &c->ctl[c->nctl - 1];
        if (t->else_fix != UINT32_MAX) a64_patch(c->a->buf, t->else_fix, POS(c));
        t->else_fix = UINT32_MAX; t->kind = 0x05;
        reset_stack(c, t->height);
        c->dead = 0;
        continue;
      }
      if (op == 0x0B) { if (c->dead_depth) { c->dead_depth--; continue; } }
      else { skip_imm(op, &p); continue; }
    }
    if (op != 0x0D && op != 0x04 && op != 0x1B && op != 0x45 && op != 0x0B && op != 0x1A)
      materialize_flags(c);
    switch (op) {
    case 0x00: trap_branch(c, TRAP_UNREACHABLE, -1); c->dead = 1; break;
    case 0x01: break;
    case 0x02: case 0x03: {
      uint8_t bt = *p++;
      flush_all(c);
      push_ctl(c, op, bt);
      if (op == 0x03) c->ctl[c->nctl - 1].loop_pos = POS(c);
      break;
    }
    case 0x04: {
      uint8_t bt = *p++;
      Val cv = c->vs[c->nv - 1];
      uint32_t at;
      if (cv.kind == K_FLAGS) {
        pop(c);
        flush_all(c); /* stores and moves only: flags survive */
        at = POS(c); E(c, a64_bcond(cond_inv(cv.cond), 0));
      } else {
        int r = use(c, c->nv - 1, X17);
        pop(c);
        flush_all(c); /* uses only x16/d31 scratch and never writes temps */
        at = POS(c); E(c, a64_cbz(0, r, 0));
      }
      push_ctl(c, 0x04, bt);
      c->ctl[c->nctl - 1].else_fix = at;
      break;
    }
    case 0x05: {
      Ctl *t = &c->ctl[c->nctl - 1];
      if (!c->dead) {
        result_to_canon(c, t->rtype, 0);
        add_fix(c, POS(c), c->nctl - 1);
        t->reachable_end = 1;
        E(c, a64_b(0));
      }
      a64_patch(c->a->buf, t->else_fix, POS(c));
      t->else_fix = UINT32_MAX; t->kind = 0x05;
      reset_stack(c, t->height);
      c->dead = 0;
      break;
    }
    case 0x0B: {
      Ctl *t = &c->ctl[c->nctl - 1];
      uint32_t d = c->nctl - 1;
      if (!c->dead) { materialize_flags(c); result_to_canon(c, t->rtype, 0); }
      int reachable = !c->dead || t->reachable_end || t->else_fix != UINT32_MAX;
      if (t->else_fix != UINT32_MAX) a64_patch(c->a->buf, t->else_fix, POS(c));
      resolve_fixes(c, d, POS(c));
      uint8_t rt = t->rtype; uint32_t h = t->height;
      int is_func = t->kind == 0x00;
      c->nctl--;
      reset_stack(c, h);
      c->dead = !reachable;
      if (is_func) goto done;
      if (reachable && rt != T_VOID) push_reg(c, rt, 0);
      break;
    }
    case 0x0C: {
      uint32_t l = rleb(&p);
      result_to_canon(c, label_rtype(&c->ctl[c->nctl - 1 - l]), 0);
      jump_label(c, l, a64_b(0));
      c->dead = 1;
      break;
    }
    case 0x0D: {
      uint32_t l = rleb(&p);
      uint8_t rt = label_rtype(&c->ctl[c->nctl - 1 - l]);
      Val cv = c->vs[c->nv - 1];
      if (cv.kind == K_FLAGS) {
        pop(c);
        result_to_canon(c, rt, 1); /* moves/stores only: flags survive */
        jump_label(c, l, a64_bcond(cv.cond, 0));
      } else if (cv.kind == K_CONST) {
        pop(c);
        if ((uint32_t)cv.c) { result_to_canon(c, rt, 1); jump_label(c, l, a64_b(0)); c->dead = 1; }
      } else {
        int r = use(c, c->nv - 1, X17);
        if (rt != T_VOID && r != X17 && cv.kind == K_REG) { E(c, a64_mov(1, X17, r)); r = X17; }
        pop(c);
        result_to_canon(c, rt, 1); /* only x16/d31 scratch: x17 survives */
        jump_label(c, l, a64_cbnz(0, r, 0));
      }
      break;
    }
    case 0x0E: {
      uint32_t n = rleb(&p);
      uint32_t *ls = malloc(sizeof(uint32_t) * (n + 1));
      for (uint32_t k = 0; k <= n; k++) ls[k] = rleb(&p);
      uint8_t rt = label_rtype(&c->ctl[c->nctl - 1 - ls[n]]);
      Val iv = c->vs[c->nv - 1];
      if (iv.kind == K_CONST) {
        pop(c);
        uint32_t k = (uint32_t)iv.c < n ? (uint32_t)iv.c : n;
        result_to_canon(c, rt, 0);
        jump_label(c, ls[k], a64_b(0));
      } else {
        int r = use(c, c->nv - 1, X17);
        if (r != X17) E(c, a64_mov(1, X17, r));
        pop(c);
        result_to_canon(c, rt, 0);
        if (n < 4096) E(c, a64_cmp_imm(0, X17, n));
        else { mov_imm(c, 0, X16, n); E(c, a64_cmp(0, X17, X16)); }
        jump_label(c, ls[n], a64_bcond(HS, 0));
        E(c, a64_adr(X16, 12));
        E(c, a64_add_lsl(1, X16, X16, X17, 2));
        E(c, a64_br(X16));
        for (uint32_t k = 0; k < n; k++) jump_label(c, ls[k], a64_b(0));
      }
      free(ls);
      c->dead = 1;
      break;
    }
    case 0x0F:
      result_to_canon(c, ft->nresults ? ft->result : T_VOID, 0);
      add_fix(c, POS(c), 0);
      c->ctl[0].reachable_end = 1;
      E(c, a64_b(0));
      c->dead = 1;
      break;
    case 0x10: emit_call(c, rleb(&p)); break;
    case 0x11: { uint32_t ti = rleb(&p); rleb(&p); emit_call_indirect(c, ti); break; }
    case 0x1A: pop(c); break;
    case 0x1B: emit_select(c); break;
    case 0x20: { uint32_t j = rleb(&p); push(c, (Val){K_LOCAL, f->local_types[j], NO_REG, 0, j, 0}); break; }
    case 0x21: set_local(c, rleb(&p), 0); break;
    case 0x22: set_local(c, rleb(&p), 1); break;
    case 0x23: global_get(c, rleb(&p)); break;
    case 0x24: global_set(c, rleb(&p)); break;
    case 0x28 ... 0x35: { rleb(&p); uint64_t off = rleb(&p); emit_load(c, op, off); break; }
    case 0x36 ... 0x3E: { rleb(&p); uint64_t off = rleb(&p); emit_store(c, op, off); break; }
    case 0x3F: {
      rleb(&p);
      int rd = alloc_reg(c, 0);
      if (jit_guard_pages) {
        E(c, a64_ldr64(X16, 19, offsetof(Instance, mem)));
        E(c, a64_ldr64(X16, X16, offsetof(Memory, size)));
        E(c, a64_lsr_imm(1, rd, X16, 16));
      } else E(c, a64_lsr_imm(1, rd, 21, 16));
      push_reg(c, T_I32, rd);
      break;
    }
    case 0x40: {
      rleb(&p);
      uint8_t pt[1] = {T_I32};
      FuncType gt = {.nparams = 1, .params = pt, .nresults = 1, .result = T_I32};
      setup_args(c, &gt); /* delta -> w0 */
      E(c, a64_mov(0, 1, 0));
      call_helper(c, offsetof(Instance, grow_fn));
      E(c, a64_mov(0, 0, 0)); /* C returns uint32_t: clear upper half */
      reload_memsize(c);
      push_reg(c, T_I32, 0);
      break;
    }
    case 0x41: push_const(c, T_I32, (uint32_t)rsleb32(&p)); break;
    case 0x42: push_const(c, T_I64, (uint64_t)rsleb64(&p)); break;
    case 0x43: { uint32_t v; memcpy(&v, p, 4); p += 4; push_const(c, T_F32, v); break; }
    case 0x44: { uint64_t v; memcpy(&v, p, 8); p += 8; push_const(c, T_F64, v); break; }
    case 0x45: case 0x50: {
      Val *v = &c->vs[c->nv - 1];
      if (v->kind == K_FLAGS) { v->cond = (uint8_t)cond_inv(v->cond); break; }
      int r = use(c, c->nv - 1, X16);
      pop(c);
      E(c, a64_cmp_imm(op == 0x50, r, 0));
      finish_cond(c, EQ);
      break;
    }
    case 0x46 ... 0x4F: int_cmp(c, op, T_I32); break;
    case 0x51 ... 0x5A: int_cmp(c, op, T_I64); break;
    case 0x5B ... 0x60: float_cmp(c, op, T_F32); break;
    case 0x61 ... 0x66: float_cmp(c, op, T_F64); break;
    case 0x67 ... 0x69: int_unop(c, op, T_I32); break;
    case 0x6A ... 0x78: int_binop(c, op, T_I32); break;
    case 0x79 ... 0x7B: int_unop(c, op, T_I64); break;
    case 0x7C ... 0x8A: int_binop(c, op, T_I64); break;
    case 0x8B ... 0x91: float_unop(c, op, T_F32); break;
    case 0x92 ... 0x98: float_binop(c, op, T_F32); break;
    case 0x99 ... 0x9F: float_unop(c, op, T_F64); break;
    case 0xA0 ... 0xA6: float_binop(c, op, T_F64); break;
    case 0xA7 ... 0xC4: convert(c, op); break;
    case 0xFC: {
      uint32_t sub = rleb(&p);
      if (sub < 8) { sat_trunc(c, sub); break; }
      if (sub == 10) rleb(&p);
      rleb(&p);
      uint8_t pt[3] = {T_I32, T_I32, T_I32};
      FuncType gt = {.nparams = 3, .params = pt, .nresults = 0};
      setup_args(c, &gt); /* w0,w1,w2 -> w1,w2,w3 */
      E(c, a64_mov(0, 3, 2)); E(c, a64_mov(0, 2, 1)); E(c, a64_mov(0, 1, 0));
      call_helper(c, sub == 10 ? offsetof(Instance, memcpy_fn) : offsetof(Instance, memfill_fn));
      reload_memsize(c);
      break;
    }
    default: cfail(c, "unsupported opcode"); break;
    }
  }
done:
  /* epilogue (result already in x0 / d0) */
  for (int k = 0; k < nx; k++) ldst_sp(c, 1, 0, 22 + k, c->save_off + 8 * (uint32_t)k);
  for (int k = 0; k < nd; k++) ldst_sp(c, 1, 1, 8 + k, c->save_off + 8 * (uint32_t)(nx + k));
  E(c, a64_mov_sp(SP, FP));
  E(c, a64_ldstp(0, 1, 1, FP, LR, SP, 16));
  E(c, a64_ret());
  /* out-of-line trap stubs */
  uint32_t common_fix[TRAP_COUNT + 2]; int ncf = 0;
  for (int k = 1; k < TRAP_COUNT; k++) {
    if (!c->ntrapfix[k]) continue;
    for (uint32_t q = 0; q < c->ntrapfix[k]; q++)
      if (!a64_patch(c->a->buf, c->trapfix[k][q], POS(c))) cfail(c, "trap branch out of range");
    E(c, a64_movz(0, 1, (uint32_t)k, 0));
    common_fix[ncf++] = POS(c); E(c, a64_b(0));
  }
  if (c->nsigfix) {
    /* x16 = table entry: distinguish null entry from signature mismatch */
    for (uint32_t q = 0; q < c->nsigfix; q++)
      if (!a64_patch(c->a->buf, c->sigfix[q], POS(c))) cfail(c, "trap branch out of range");
    E(c, a64_ldst_uimm(2, 0, 1, X17, X16, offsetof(TableEntry, sig)));
    E(c, a64_cmn_imm(0, X17, 1));
    E(c, a64_movz(0, 1, TRAP_SIG_MISMATCH, 0));
    common_fix[ncf++] = POS(c); E(c, a64_bcond(NE, 0));
    E(c, a64_movz(0, 1, TRAP_UNINIT_ELEM, 0));
    common_fix[ncf++] = POS(c); E(c, a64_b(0));
  }
  if (ncf) {
    uint32_t common = POS(c);
    for (int q = 0; q < ncf; q++) a64_patch(c->a->buf, common_fix[q], common);
    call_helper(c, offsetof(Instance, trap_fn));
    E(c, a64_brk(1));
  }
  free(c->home); free(c->mslot); free(c->refs);
}

/* ------------------------------------------------------------ thunks */
/* Entry from C: void entry(void *code, Instance *inst, ArgBlock *blk) */
typedef struct { uint64_t x[8], d[8], nstack, res_x, res_d, stack[]; } ArgBlock;

static void emit_entry(Asm *a) {
  a64_emit(a, a64_ldstp(0, 3, 0, FP, LR, SP, -16));
  a64_emit(a, a64_mov_sp(FP, SP));
  a64_emit(a, a64_sub_imm(1, SP, SP, 160));
  for (int k = 0; k < 5; k++) a64_emit(a, a64_ldstp(0, 2, 0, 19 + 2 * k, 20 + 2 * k, SP, 16 * k));
  for (int k = 0; k < 4; k++) a64_emit(a, a64_ldstp(1, 2, 0, 8 + 2 * k, 9 + 2 * k, SP, 80 + 16 * k));
  a64_emit(a, a64_mov(1, 19, 1));
  a64_emit(a, a64_mov(1, 22, 2));
  a64_emit(a, a64_mov(1, 23, 0));
  a64_emit(a, a64_ldr64(20, 19, offsetof(Instance, mem_base)));
  a64_emit(a, a64_ldr64(9, 19, offsetof(Instance, mem)));
  a64_emit(a, a64_ldr64(21, 9, offsetof(Memory, size)));
  /* copy stack-passed args */
  a64_emit(a, a64_ldr64(9, 22, offsetof(ArgBlock, nstack)));
  a64_emit(a, a64_lsl_imm(1, 10, 9, 3));
  a64_emit(a, a64_add_imm(1, 10, 10, 15));
  uint32_t bm; a64_bitmask_imm(~15ull, 1, &bm);
  a64_emit(a, enc_logic_imm(1, 0, 10, 10, bm));
  a64_emit(a, enc_addsub_ext(1, 1, 0, SP, SP, 10, 3, 0)); /* sub sp, sp, x10 */
  a64_emit(a, a64_add_imm(1, 11, 22, offsetof(ArgBlock, stack)));
  a64_emit(a, a64_movz(1, 12, 0, 0));
  uint32_t loop = a->len;
  a64_emit(a, a64_cmp(1, 12, 9));
  uint32_t bexit = a->len; a64_emit(a, a64_bcond(HS, 0));
  a64_emit(a, a64_ldst_reg(3, 0, 1, 13, 11, 12, 3, 1));
  a64_emit(a, a64_ldst_reg(3, 0, 0, 13, SP, 12, 3, 1));
  a64_emit(a, a64_add_imm(1, 12, 12, 1));
  a64_emit(a, a64_b((int32_t)loop - (int32_t)a->len));
  a64_patch(a->buf, bexit, a->len);
  for (int k = 0; k < 4; k++) a64_emit(a, a64_ldstp(0, 2, 1, 2 * k, 2 * k + 1, 22, 16 * k));
  for (int k = 0; k < 4; k++) a64_emit(a, a64_ldstp(1, 2, 1, 2 * k, 2 * k + 1, 22, 64 + 16 * k));
  a64_emit(a, a64_blr(23));
  a64_emit(a, a64_str64(0, 22, offsetof(ArgBlock, res_x)));
  a64_emit(a, a64_ldst_uimm(3, 1, 0, 0, 22, offsetof(ArgBlock, res_d)));
  a64_emit(a, a64_sub_imm(1, SP, FP, 160));
  for (int k = 0; k < 5; k++) a64_emit(a, a64_ldstp(0, 2, 1, 19 + 2 * k, 20 + 2 * k, SP, 16 * k));
  for (int k = 0; k < 4; k++) a64_emit(a, a64_ldstp(1, 2, 1, 8 + 2 * k, 9 + 2 * k, SP, 80 + 16 * k));
  a64_emit(a, a64_mov_sp(SP, FP));
  a64_emit(a, a64_ldstp(0, 1, 1, FP, LR, SP, 16));
  a64_emit(a, a64_ret());
}

/* internal ABI -> C: spill args to a buffer and call
 *   host_call_fn(inst, fidx, buf)            (kind 0: import thunk)
 *   call_slow_fn(inst, entry(x16), buf)      (kind 1: cross-instance thunk) */
static void emit_marshal_thunk(Asm *a, const FuncType *t, int kind, uint32_t fidx, int has_mem) {
  uint32_t np = t->nparams;
  uint32_t sz = (8 * np + 15) & ~15u;
  if (kind == 1) a64_emit(a, a64_mov(1, 9, X16));
  a64_emit(a, a64_ldstp(0, 3, 0, FP, LR, SP, -16));
  a64_emit(a, a64_mov_sp(FP, SP));
  if (sz) a64_emit(a, a64_sub_imm(1, SP, SP, sz));
  ArgLoc locs[np + 1];
  arg_locs(t, locs, NULL);
  for (uint32_t k = 0; k < np; k++) {
    int fp = locs[k].fp, r;
    if (locs[k].stack >= 0) {
      r = fp ? D31 : 10;
      a64_emit(a, a64_ldst_uimm(3, fp, 1, r, FP, 16 + 8 * (uint32_t)locs[k].stack));
    } else r = locs[k].reg;
    a64_emit(a, a64_ldst_uimm(3, fp, 0, r, SP, 8 * k));
  }
  a64_emit(a, a64_mov(1, 0, 19));
  if (kind == 0) a64_mov_imm(a, 0, 1, fidx);
  else a64_emit(a, a64_mov(1, 1, 9));
  a64_emit(a, a64_mov_sp(2, SP));
  a64_emit(a, a64_ldr64(X16, 19, kind == 0 ? offsetof(Instance, host_call_fn) : offsetof(Instance, call_slow_fn)));
  a64_emit(a, a64_blr(X16));
  if (t->nresults && isfp(t->result)) a64_emit(a, a64_fmov_from_gpr(t->result == T_F64, 0, 0));
  if (t->nresults && t->result == T_I32) a64_emit(a, a64_mov(0, 0, 0));
  if (has_mem && !jit_guard_pages) {
    a64_emit(a, a64_ldr64(X16, 19, offsetof(Instance, mem)));
    a64_emit(a, a64_ldr64(21, X16, offsetof(Memory, size)));
  }
  a64_emit(a, a64_mov_sp(SP, FP));
  a64_emit(a, a64_ldstp(0, 1, 1, FP, LR, SP, 16));
  a64_emit(a, a64_ret());
}

/* ------------------------------------------------------------ guard pages */
/* Registry of live code regions, read by the fault handler. Faults inside
 * JIT code (an access into the PROT_NONE part of a memory reservation) are
 * turned into a "out of bounds memory access" trap by rewriting the pc to
 * the module's landing pad; the handler itself never longjmps. */
#define MAX_CODE 4096
static JitCode *volatile g_code[MAX_CODE];
static pthread_mutex_t g_code_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_handler_installed;

static void fault_handler(int sig, siginfo_t *si, void *ctx) {
  ucontext_t *uc = ctx;
  uint64_t pc = uc->uc_mcontext->__ss.__pc;
  for (int i = 0; i < MAX_CODE; i++) {
    JitCode *jc = g_code[i];
    if (jc && pc >= (uint64_t)jc->mem && pc < (uint64_t)jc->mem + jc->code_bytes) {
      uc->uc_mcontext->__ss.__pc = (uint64_t)(jc->mem + 4 * (size_t)jc->oob_off);
      return;
    }
  }
  (void)si;
  signal(sig, SIG_DFL); /* not ours: re-raise with default action */
}

static void register_code(JitCode *jc) {
  pthread_mutex_lock(&g_code_lock);
  if (!g_handler_installed) {
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault_handler; sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    g_handler_installed = 1;
  }
  for (int i = 0; i < MAX_CODE; i++) if (!g_code[i]) { g_code[i] = jc; break; }
  pthread_mutex_unlock(&g_code_lock);
}
static void unregister_code(JitCode *jc) {
  pthread_mutex_lock(&g_code_lock);
  for (int i = 0; i < MAX_CODE; i++) if (g_code[i] == jc) g_code[i] = NULL;
  pthread_mutex_unlock(&g_code_lock);
}

/* ------------------------------------------------------------ driver */
static Memory g_nomem;

int jit_compile(Instance *inst, char *err, size_t errlen) {
  Module *m = inst->mod;
  if (!inst->mem) inst->mem = &g_nomem;
  Asm a = {0};
  C c = {0};
  c.inst = inst; c.m = m; c.a = &a; c.err = err; c.errlen = errlen;
  JitCode *jc = calloc(1, sizeof(JitCode));
  jc->func_off = calloc(m->nfuncs + 1, sizeof(uint32_t));
  jc->entry_off = 0;
  emit_entry(&a);
  /* guard-page fault landing pad: the signal handler redirects pc here */
  jc->oob_off = a.len;
  a64_emit(&a, a64_movz(0, 1, TRAP_MEM_OOB, 0));
  a64_emit(&a, a64_mov(1, 0, 19));
  a64_emit(&a, a64_ldr64(X16, 19, offsetof(Instance, trap_fn)));
  a64_emit(&a, a64_blr(X16));
  a64_emit(&a, a64_brk(2));
  for (uint32_t i = 0; i < m->nimported_funcs; i++) {
    jc->func_off[i] = a.len;
    emit_marshal_thunk(&a, &m->types[m->funcs[i].type_idx], 0, i, m->has_mem);
  }
  for (uint32_t i = m->nimported_funcs; i < m->nfuncs && !c.failed; i++) {
    while (a.len & 3) a64_emit(&a, 0xD503201Fu); /* nop-align functions to 16 bytes */
    jc->func_off[i] = a.len;
    compile_func(&c, i);
    jc->func_bytes += 4 * (size_t)(a.len - jc->func_off[i]);
  }
  /* cross-instance thunks for call_indirect, one per type used */
  uint32_t *xthunk = malloc(sizeof(uint32_t) * (m->ntypes + 1));
  for (uint32_t i = 0; i < m->ntypes; i++) xthunk[i] = UINT32_MAX;
  for (uint32_t k = 0; k < c.ntfix && !c.failed; k++) {
    uint32_t ti = c.tfix[k].type_idx;
    if (xthunk[ti] == UINT32_MAX) { xthunk[ti] = a.len; emit_marshal_thunk(&a, &m->types[ti], 1, 0, m->has_mem); }
    if (!a64_patch(a.buf, c.tfix[k].at, xthunk[ti])) cfail(&c, "call out of range");
  }
  for (uint32_t k = 0; k < c.ncalls && !c.failed; k++)
    if (!a64_patch(a.buf, c.calls[k].at, jc->func_off[c.calls[k].callee])) cfail(&c, "call out of range");
  free(xthunk);
  free(c.vs); free(c.ctl); free(c.fix); free(c.calls); free(c.tfix); free(c.sigfix);
  for (int k = 0; k < TRAP_COUNT; k++) free(c.trapfix[k]);
  if (c.failed) { free(a.buf); free(jc->func_off); free(jc); return 1; }

  size_t bytes = (size_t)a.len * 4;
  size_t pg = 16384;
  jc->code_bytes = bytes;
  jc->size = (bytes + pg - 1) & ~(pg - 1);
  jc->mem = mmap(NULL, jc->size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (jc->mem == MAP_FAILED) { snprintf(err, errlen, "jit: mmap failed"); free(a.buf); free(jc->func_off); free(jc); return 1; }
  pthread_jit_write_protect_np(0);
  memcpy(jc->mem, a.buf, bytes);
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(jc->mem, bytes);
  free(a.buf);
  inst->jit = jc;
  /* only guard-page code may fault on purpose; in explicit-check mode a fault
   * is a compiler bug and must crash loudly instead of becoming a wasm trap */
  if (jit_guard_pages) register_code(jc);
  inst->func_code = calloc(m->nfuncs + 1, sizeof(void *));
  for (uint32_t i = 0; i < m->nfuncs; i++) inst->func_code[i] = jc->mem + 4 * (size_t)jc->func_off[i];
  return 0;
}

size_t jit_code_size(Instance *inst) {
  JitCode *jc = inst->jit;
  return jc ? jc->code_bytes : 0;
}

const uint8_t *jit_code_base(Instance *inst) {
  JitCode *jc = inst->jit;
  return jc ? jc->mem : NULL;
}

size_t jit_func_code_size(Instance *inst) {
  JitCode *jc = inst->jit;
  return jc ? jc->func_bytes : 0;
}

uint64_t jit_call(Instance *inst, uint32_t fidx, uint64_t *args) {
  JitCode *jc = inst->jit;
  const FuncType *t = &inst->mod->types[inst->mod->funcs[fidx].type_idx];
  ArgLoc locs[t->nparams + 1];
  uint32_t ns;
  arg_locs(t, locs, &ns);
  uint64_t raw[sizeof(ArgBlock) / 8 + ns + 1];
  ArgBlock *b = (ArgBlock *)raw;
  memset(b, 0, sizeof(ArgBlock));
  b->nstack = ns;
  for (uint32_t i = 0; i < t->nparams; i++) {
    if (locs[i].stack >= 0) b->stack[locs[i].stack] = args[i];
    else if (locs[i].fp) b->d[locs[i].reg] = args[i];
    else b->x[locs[i].reg] = args[i];
  }
  inst->stack_limit = rt_stack_limit;
  void (*entry)(void *, Instance *, ArgBlock *) =
      (void (*)(void *, Instance *, ArgBlock *))(void *)(jc->mem + 4 * (size_t)jc->entry_off);
  entry(inst->func_code[fidx], inst, b);
  if (!t->nresults) return 0;
  if (t->result == T_F32) return (uint32_t)b->res_d;
  if (t->result == T_F64) return b->res_d;
  if (t->result == T_I32) return (uint32_t)b->res_x;
  return b->res_x;
}

void jit_free(JitCode *jc) {
  if (!jc) return;
  unregister_code(jc);
  munmap(jc->mem, jc->size);
  free(jc->func_off);
  free(jc);
}
