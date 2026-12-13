/* interp.c - a plain switch interpreter over the raw bytecode.
 * It is the differential-testing oracle for the JIT, so it favours
 * obviously-correct code over speed. */
#include "runtime.h"
#include <math.h>
#include <string.h>
#include <sys/mman.h>

#define VSTACK_SLOTS (64u << 20) /* 512 MiB of virtual space per thread */
static _Thread_local uint64_t *t_vbase, *t_vtop, *t_vend;
void interp_reset_stack(void) { t_vtop = t_vbase; }

static inline uint32_t leb_u32(const uint8_t **pp) {
  const uint8_t *p = *pp; uint32_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; r |= (uint32_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  *pp = p; return r;
}
static inline int32_t leb_s32(const uint8_t **pp) {
  const uint8_t *p = *pp; uint32_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; if (s < 32) r |= (uint32_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  if (s < 32 && (b & 0x40)) r |= ~0u << s;
  *pp = p; return (int32_t)r;
}
static inline int64_t leb_s64(const uint8_t **pp) {
  const uint8_t *p = *pp; uint64_t r = 0; int s = 0; uint8_t b;
  do { b = *p++; if (s < 64) r |= (uint64_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
  if (s < 64 && (b & 0x40)) r |= ~0ull << s;
  *pp = p; return (int64_t)r;
}

static inline float f32of(uint64_t v) { float f; uint32_t u = (uint32_t)v; memcpy(&f, &u, 4); return f; }
static inline double f64of(uint64_t v) { double d; memcpy(&d, &v, 8); return d; }
static inline uint64_t bf32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline uint64_t bf64(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

static float wmin32(float a, float b) {
  if (a != a || b != b) return a + b; /* propagate NaN */
  if (a == 0 && b == 0) return signbit(a) ? a : b;
  return a < b ? a : b;
}
static float wmax32(float a, float b) {
  if (a != a || b != b) return a + b;
  if (a == 0 && b == 0) return signbit(a) ? b : a;
  return a > b ? a : b;
}
static double wmin64(double a, double b) {
  if (a != a || b != b) return a + b;
  if (a == 0 && b == 0) return signbit(a) ? a : b;
  return a < b ? a : b;
}
static double wmax64(double a, double b) {
  if (a != a || b != b) return a + b;
  if (a == 0 && b == 0) return signbit(a) ? b : a;
  return a > b ? a : b;
}

/* trapping float->int: lo/hi exclusive bounds on the truncated value */
static int64_t trunc_s(double x, double lo, double hi) {
  if (x != x) rt_trap(TRAP_INVALID_CONV);
  double t = trunc(x);
  if (!(t > lo && t < hi)) rt_trap(TRAP_INT_OVERFLOW);
  return (int64_t)t;
}
static uint64_t trunc_u(double x, double hi) {
  if (x != x) rt_trap(TRAP_INVALID_CONV);
  double t = trunc(x);
  if (!(t > -1.0 && t < hi)) rt_trap(TRAP_INT_OVERFLOW);
  return (uint64_t)t;
}
/* f32 sources go through double exactly (f32 -> f64 is exact) */

static int32_t sat_i32(double x) {
  if (x != x) return 0;
  if (x <= -2147483648.0) return INT32_MIN;
  if (x >= 2147483648.0) return INT32_MAX;
  return (int32_t)x;
}
static uint32_t sat_u32(double x) {
  if (x != x || x <= -1.0) return 0;
  if (x >= 4294967296.0) return UINT32_MAX;
  return (uint32_t)x;
}
static int64_t sat_i64(double x) {
  if (x != x) return 0;
  if (x <= -9223372036854775808.0) return INT64_MIN;
  if (x >= 9223372036854775808.0) return INT64_MAX;
  return (int64_t)x;
}
static uint64_t sat_u64(double x) {
  if (x != x || x <= -1.0) return 0;
  if (x >= 18446744073709551616.0) return UINT64_MAX;
  return (uint64_t)x;
}

typedef struct { uint64_t *height; const uint8_t *cont; uint8_t arity, loop; } Label;

uint64_t interp_call(Instance *inst, uint32_t fidx, uint64_t *args) {
  char probe;
  if ((uint64_t)&probe < rt_stack_limit) rt_trap(TRAP_STACK_OVERFLOW);
  if (!t_vbase) {
    void *p = mmap(NULL, VSTACK_SLOTS * 8ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) rt_trap(TRAP_STACK_OVERFLOW);
    t_vbase = t_vtop = p; t_vend = t_vbase + VSTACK_SLOTS;
  }
  Module *m = inst->mod;
  Func *f = &m->funcs[fidx];
  FuncType *ft = &m->types[f->type_idx];
  uint64_t *locals = t_vtop;
  if (locals + f->nlocals + f->max_stack + 8 > t_vend) rt_trap(TRAP_STACK_OVERFLOW);
  if (args != locals) memmove(locals, args, ft->nparams * sizeof(uint64_t));
  memset(locals + ft->nparams, 0, (f->nlocals - ft->nparams) * sizeof(uint64_t));
  uint64_t *sp = locals + f->nlocals;
  Label labels[f->max_ctl + 1];
  int nl = 0;
  labels[nl++] = (Label){sp, f->end - 1, ft->nresults, 0};
  const uint8_t *pc = f->code;
  const uint8_t *base = m->bytes;
  const uint32_t *map = m->ctl_map;
  Memory *mem = inst->mem;
  uint32_t brl;

#define PUSH(v) (*sp++ = (uint64_t)(v))
#define POP() (*--sp)
#define TOP() (sp[-1])
#define I32A ((uint32_t)sp[-2])
#define I32B ((uint32_t)sp[-1])
#define I64A (sp[-2])
#define I64B (sp[-1])
#define BIN32(expr) do { uint32_t a = I32A, b = I32B; (void)a; (void)b; sp--; sp[-1] = (uint32_t)(expr); } while (0)
#define BIN64(expr) do { uint64_t a = I64A, b = I64B; (void)a; (void)b; sp--; sp[-1] = (uint64_t)(expr); } while (0)
#define CMP32(expr) BIN32(expr)
#define CMP64(expr) do { uint64_t a = I64A, b = I64B; sp--; sp[-1] = (uint32_t)(expr); } while (0)
#define FBIN32(expr) do { float a = f32of(sp[-2]), b = f32of(sp[-1]); sp--; sp[-1] = bf32(expr); } while (0)
#define FBIN64(expr) do { double a = f64of(sp[-2]), b = f64of(sp[-1]); sp--; sp[-1] = bf64(expr); } while (0)
#define FCMP32(expr) do { float a = f32of(sp[-2]), b = f32of(sp[-1]); sp--; sp[-1] = (uint32_t)(expr); } while (0)
#define FCMP64(expr) do { double a = f64of(sp[-2]), b = f64of(sp[-1]); sp--; sp[-1] = (uint32_t)(expr); } while (0)
#define EA(SZ) ({ uint32_t al_ = leb_u32(&pc); (void)al_; uint64_t off_ = leb_u32(&pc); \
    uint64_t ea_ = (uint64_t)(uint32_t)POP() + off_; \
    if (ea_ + (SZ) > mem->size) rt_trap(TRAP_MEM_OOB); mem->base + ea_; })
#define LOAD(T, SZ, conv) do { uint8_t *p_ = EA(SZ); T v_; memcpy(&v_, p_, SZ); PUSH(conv); } while (0)
#define STORE(T, SZ) do { uint64_t v_ = POP(); uint8_t *p_ = EA(SZ); T t_ = (T)v_; memcpy(p_, &t_, SZ); } while (0)

  for (;;) {
    uint8_t op = *pc++;
    switch (op) {
    case 0x00: rt_trap(TRAP_UNREACHABLE);
    case 0x01: break;
    case 0x02: {
      uint8_t bt = *pc;
      labels[nl++] = (Label){sp, base + map[pc - 1 - base], bt != T_VOID, 0};
      pc++;
      break;
    }
    case 0x03: {
      pc++;
      labels[nl++] = (Label){sp, pc, 0, 1};
      break;
    }
    case 0x04: {
      uint8_t bt = *pc;
      const uint8_t *ip = pc - 1;
      uint32_t c = (uint32_t)POP();
      const uint8_t *tgt = base + map[ip - base]; /* else or end */
      const uint8_t *endp = *tgt == 0x05 ? base + map[tgt - base] : tgt;
      pc++;
      if (c) labels[nl++] = (Label){sp, endp, bt != T_VOID, 0};
      else if (*tgt == 0x05) { labels[nl++] = (Label){sp, endp, bt != T_VOID, 0}; pc = tgt + 1; }
      else pc = tgt + 1;
      break;
    }
    case 0x05: /* end of then-branch: skip else part */
      pc = labels[nl - 1].cont + 1; nl--;
      break;
    case 0x0B:
      nl--;
      if (nl == 0) goto ret;
      break;
    case 0x0C: {
      brl = leb_u32(&pc);
    do_br:;
      uint32_t l = brl;
      Label *L = &labels[nl - 1 - l];
      if (L->loop) { sp = L->height; pc = L->cont; nl -= l; }
      else {
        if (L->arity) { uint64_t v = sp[-1]; sp = L->height; *sp++ = v; } else sp = L->height;
        nl -= l + 1;
        if (nl == 0) goto ret;
        pc = L->cont + 1;
      }
      break;
    }
    case 0x0D: {
      brl = leb_u32(&pc);
      if ((uint32_t)POP()) goto do_br;
      break;
    }
    case 0x0E: {
      uint32_t n = leb_u32(&pc);
      uint32_t i = (uint32_t)POP();
      brl = 0;
      for (uint32_t k = 0; k <= n; k++) {
        uint32_t t = leb_u32(&pc);
        if (k == i || k == n) { brl = t; if (k == i) break; }
      }
      goto do_br;
    }
    case 0x0F:
      if (ft->nresults) { uint64_t v = sp[-1]; sp = locals + f->nlocals; *sp++ = v; }
      goto ret;
    case 0x10: {
      uint32_t ci = leb_u32(&pc);
      FuncType *ct = &m->types[m->funcs[ci].type_idx];
      sp -= ct->nparams;
      t_vtop = sp;
      uint64_t r = rt_call(inst, ci, sp);
      if (ct->nresults) *sp++ = r;
      mem = inst->mem;
      break;
    }
    case 0x11: {
      uint32_t ti = leb_u32(&pc);
      leb_u32(&pc);
      uint32_t i = (uint32_t)POP();
      Table *tab = inst->table;
      if (i >= tab->size) rt_trap(TRAP_UNDEF_ELEM);
      TableEntry *e = &tab->entries[i];
      if (e->sig == UINT32_MAX) rt_trap(TRAP_UNINIT_ELEM);
      if (e->sig != inst->sig_ids[ti]) rt_trap(TRAP_SIG_MISMATCH);
      FuncType *ct = &m->types[ti];
      sp -= ct->nparams;
      t_vtop = sp;
      uint64_t r = rt_call(e->inst, e->fidx, sp);
      if (ct->nresults) *sp++ = r;
      mem = inst->mem;
      break;
    }
    case 0x1A: sp--; break;
    case 0x1B: { uint32_t c = (uint32_t)POP(); uint64_t b = POP(); if (!c) sp[-1] = b; break; }
    case 0x20: PUSH(locals[leb_u32(&pc)]); break;
    case 0x21: locals[leb_u32(&pc)] = POP(); break;
    case 0x22: locals[leb_u32(&pc)] = TOP(); break;
    case 0x23: PUSH(*inst->global_ptrs[leb_u32(&pc)]); break;
    case 0x24: *inst->global_ptrs[leb_u32(&pc)] = POP(); break;
    case 0x28: LOAD(uint32_t, 4, v_); break;
    case 0x29: LOAD(uint64_t, 8, v_); break;
    case 0x2A: LOAD(uint32_t, 4, v_); break;
    case 0x2B: LOAD(uint64_t, 8, v_); break;
    case 0x2C: LOAD(int8_t, 1, (uint32_t)(int32_t)v_); break;
    case 0x2D: LOAD(uint8_t, 1, v_); break;
    case 0x2E: LOAD(int16_t, 2, (uint32_t)(int32_t)v_); break;
    case 0x2F: LOAD(uint16_t, 2, v_); break;
    case 0x30: LOAD(int8_t, 1, (uint64_t)(int64_t)v_); break;
    case 0x31: LOAD(uint8_t, 1, v_); break;
    case 0x32: LOAD(int16_t, 2, (uint64_t)(int64_t)v_); break;
    case 0x33: LOAD(uint16_t, 2, v_); break;
    case 0x34: LOAD(int32_t, 4, (uint64_t)(int64_t)v_); break;
    case 0x35: LOAD(uint32_t, 4, v_); break;
    case 0x36: STORE(uint32_t, 4); break;
    case 0x37: STORE(uint64_t, 8); break;
    case 0x38: STORE(uint32_t, 4); break;
    case 0x39: STORE(uint64_t, 8); break;
    case 0x3A: STORE(uint8_t, 1); break;
    case 0x3B: STORE(uint16_t, 2); break;
    case 0x3C: STORE(uint8_t, 1); break;
    case 0x3D: STORE(uint16_t, 2); break;
    case 0x3E: STORE(uint32_t, 4); break;
    case 0x3F: leb_u32(&pc); PUSH(mem->pages); break;
    case 0x40: { leb_u32(&pc); uint32_t d = (uint32_t)POP(); PUSH(rt_memory_grow(inst, d)); mem = inst->mem; break; }
    case 0x41: PUSH((uint32_t)leb_s32(&pc)); break;
    case 0x42: PUSH((uint64_t)leb_s64(&pc)); break;
    case 0x43: { uint32_t v; memcpy(&v, pc, 4); pc += 4; PUSH(v); break; }
    case 0x44: { uint64_t v; memcpy(&v, pc, 8); pc += 8; PUSH(v); break; }
    case 0x45: sp[-1] = (uint32_t)sp[-1] == 0; break;
    case 0x46: CMP32(a == b); break;
    case 0x47: CMP32(a != b); break;
    case 0x48: CMP32((int32_t)a < (int32_t)b); break;
    case 0x49: CMP32(a < b); break;
    case 0x4A: CMP32((int32_t)a > (int32_t)b); break;
    case 0x4B: CMP32(a > b); break;
    case 0x4C: CMP32((int32_t)a <= (int32_t)b); break;
    case 0x4D: CMP32(a <= b); break;
    case 0x4E: CMP32((int32_t)a >= (int32_t)b); break;
    case 0x4F: CMP32(a >= b); break;
    case 0x50: sp[-1] = sp[-1] == 0; break;
    case 0x51: CMP64(a == b); break;
    case 0x52: CMP64(a != b); break;
    case 0x53: CMP64((int64_t)a < (int64_t)b); break;
    case 0x54: CMP64(a < b); break;
    case 0x55: CMP64((int64_t)a > (int64_t)b); break;
    case 0x56: CMP64(a > b); break;
    case 0x57: CMP64((int64_t)a <= (int64_t)b); break;
    case 0x58: CMP64(a <= b); break;
    case 0x59: CMP64((int64_t)a >= (int64_t)b); break;
    case 0x5A: CMP64(a >= b); break;
    case 0x5B: FCMP32(a == b); break;
    case 0x5C: FCMP32(a != b); break;
    case 0x5D: FCMP32(a < b); break;
    case 0x5E: FCMP32(a > b); break;
    case 0x5F: FCMP32(a <= b); break;
    case 0x60: FCMP32(a >= b); break;
    case 0x61: FCMP64(a == b); break;
    case 0x62: FCMP64(a != b); break;
    case 0x63: FCMP64(a < b); break;
    case 0x64: FCMP64(a > b); break;
    case 0x65: FCMP64(a <= b); break;
    case 0x66: FCMP64(a >= b); break;
    case 0x67: { uint32_t a = (uint32_t)sp[-1]; sp[-1] = a ? __builtin_clz(a) : 32; break; }
    case 0x68: { uint32_t a = (uint32_t)sp[-1]; sp[-1] = a ? __builtin_ctz(a) : 32; break; }
    case 0x69: sp[-1] = __builtin_popcount((uint32_t)sp[-1]); break;
    case 0x6A: BIN32(a + b); break;
    case 0x6B: BIN32(a - b); break;
    case 0x6C: BIN32(a * b); break;
    case 0x6D: {
      int32_t a = (int32_t)I32A, b = (int32_t)I32B;
      if (b == 0) rt_trap(TRAP_DIV_ZERO);
      if (a == INT32_MIN && b == -1) rt_trap(TRAP_INT_OVERFLOW);
      sp--; sp[-1] = (uint32_t)(a / b); break;
    }
    case 0x6E: { if (I32B == 0) rt_trap(TRAP_DIV_ZERO); BIN32(a / b); break; }
    case 0x6F: {
      int32_t a = (int32_t)I32A, b = (int32_t)I32B;
      if (b == 0) rt_trap(TRAP_DIV_ZERO);
      sp--; sp[-1] = (uint32_t)(b == -1 ? 0 : a % b); break;
    }
    case 0x70: { if (I32B == 0) rt_trap(TRAP_DIV_ZERO); BIN32(a % b); break; }
    case 0x71: BIN32(a & b); break;
    case 0x72: BIN32(a | b); break;
    case 0x73: BIN32(a ^ b); break;
    case 0x74: BIN32(a << (b & 31)); break;
    case 0x75: BIN32((int32_t)a >> (b & 31)); break;
    case 0x76: BIN32(a >> (b & 31)); break;
    case 0x77: BIN32((a << (b & 31)) | (a >> ((32 - (b & 31)) & 31))); break;
    case 0x78: BIN32((a >> (b & 31)) | (a << ((32 - (b & 31)) & 31))); break;
    case 0x79: { uint64_t a = sp[-1]; sp[-1] = a ? __builtin_clzll(a) : 64; break; }
    case 0x7A: { uint64_t a = sp[-1]; sp[-1] = a ? __builtin_ctzll(a) : 64; break; }
    case 0x7B: sp[-1] = __builtin_popcountll(sp[-1]); break;
    case 0x7C: BIN64(a + b); break;
    case 0x7D: BIN64(a - b); break;
    case 0x7E: BIN64(a * b); break;
    case 0x7F: {
      int64_t a = (int64_t)I64A, b = (int64_t)I64B;
      if (b == 0) rt_trap(TRAP_DIV_ZERO);
      if (a == INT64_MIN && b == -1) rt_trap(TRAP_INT_OVERFLOW);
      sp--; sp[-1] = (uint64_t)(a / b); break;
    }
    case 0x80: { if (I64B == 0) rt_trap(TRAP_DIV_ZERO); BIN64(a / b); break; }
    case 0x81: {
      int64_t a = (int64_t)I64A, b = (int64_t)I64B;
      if (b == 0) rt_trap(TRAP_DIV_ZERO);
      sp--; sp[-1] = (uint64_t)(b == -1 ? 0 : a % b); break;
    }
    case 0x82: { if (I64B == 0) rt_trap(TRAP_DIV_ZERO); BIN64(a % b); break; }
    case 0x83: BIN64(a & b); break;
    case 0x84: BIN64(a | b); break;
    case 0x85: BIN64(a ^ b); break;
    case 0x86: BIN64(a << (b & 63)); break;
    case 0x87: BIN64((int64_t)a >> (b & 63)); break;
    case 0x88: BIN64(a >> (b & 63)); break;
    case 0x89: BIN64((a << (b & 63)) | (a >> ((64 - (b & 63)) & 63))); break;
    case 0x8A: BIN64((a >> (b & 63)) | (a << ((64 - (b & 63)) & 63))); break;
    case 0x8B: sp[-1] = (uint32_t)sp[-1] & 0x7FFFFFFFu; break;
    case 0x8C: sp[-1] = (uint32_t)sp[-1] ^ 0x80000000u; break;
    case 0x8D: sp[-1] = bf32(ceilf(f32of(sp[-1]))); break;
    case 0x8E: sp[-1] = bf32(floorf(f32of(sp[-1]))); break;
    case 0x8F: sp[-1] = bf32(truncf(f32of(sp[-1]))); break;
    case 0x90: sp[-1] = bf32(rintf(f32of(sp[-1]))); break;
    case 0x91: sp[-1] = bf32(sqrtf(f32of(sp[-1]))); break;
    case 0x92: FBIN32(a + b); break;
    case 0x93: FBIN32(a - b); break;
    case 0x94: FBIN32(a * b); break;
    case 0x95: FBIN32(a / b); break;
    case 0x96: FBIN32(wmin32(a, b)); break;
    case 0x97: FBIN32(wmax32(a, b)); break;
    case 0x98: { uint32_t a = (uint32_t)sp[-2], b = (uint32_t)sp[-1]; sp--; sp[-1] = (a & 0x7FFFFFFFu) | (b & 0x80000000u); break; }
    case 0x99: sp[-1] &= 0x7FFFFFFFFFFFFFFFull; break;
    case 0x9A: sp[-1] ^= 0x8000000000000000ull; break;
    case 0x9B: sp[-1] = bf64(ceil(f64of(sp[-1]))); break;
    case 0x9C: sp[-1] = bf64(floor(f64of(sp[-1]))); break;
    case 0x9D: sp[-1] = bf64(trunc(f64of(sp[-1]))); break;
    case 0x9E: sp[-1] = bf64(rint(f64of(sp[-1]))); break;
    case 0x9F: sp[-1] = bf64(sqrt(f64of(sp[-1]))); break;
    case 0xA0: FBIN64(a + b); break;
    case 0xA1: FBIN64(a - b); break;
    case 0xA2: FBIN64(a * b); break;
    case 0xA3: FBIN64(a / b); break;
    case 0xA4: FBIN64(wmin64(a, b)); break;
    case 0xA5: FBIN64(wmax64(a, b)); break;
    case 0xA6: { uint64_t a = sp[-2], b = sp[-1]; sp--; sp[-1] = (a & 0x7FFFFFFFFFFFFFFFull) | (b & 0x8000000000000000ull); break; }
    case 0xA7: sp[-1] = (uint32_t)sp[-1]; break;
    case 0xA8: sp[-1] = (uint32_t)(int32_t)trunc_s(f32of(sp[-1]), -2147483649.0, 2147483648.0); break;
    case 0xA9: sp[-1] = (uint32_t)trunc_u(f32of(sp[-1]), 4294967296.0); break;
    case 0xAA: sp[-1] = (uint32_t)(int32_t)trunc_s(f64of(sp[-1]), -2147483649.0, 2147483648.0); break;
    case 0xAB: sp[-1] = (uint32_t)trunc_u(f64of(sp[-1]), 4294967296.0); break;
    case 0xAC: sp[-1] = (uint64_t)(int64_t)(int32_t)sp[-1]; break;
    case 0xAD: sp[-1] = (uint32_t)sp[-1]; break;
    case 0xAE: case 0xB0: {
      double x = op == 0xAE ? (double)f32of(sp[-1]) : f64of(sp[-1]);
      if (x != x) rt_trap(TRAP_INVALID_CONV);
      if (!(x >= -9223372036854775808.0 && x < 9223372036854775808.0)) rt_trap(TRAP_INT_OVERFLOW);
      sp[-1] = (uint64_t)(int64_t)x; break;
    }
    case 0xAF: case 0xB1: {
      double x = op == 0xAF ? (double)f32of(sp[-1]) : f64of(sp[-1]);
      if (x != x) rt_trap(TRAP_INVALID_CONV);
      if (!(x > -1.0 && x < 18446744073709551616.0)) rt_trap(TRAP_INT_OVERFLOW);
      sp[-1] = (uint64_t)x; break;
    }
    case 0xB2: sp[-1] = bf32((float)(int32_t)sp[-1]); break;
    case 0xB3: sp[-1] = bf32((float)(uint32_t)sp[-1]); break;
    case 0xB4: sp[-1] = bf32((float)(int64_t)sp[-1]); break;
    case 0xB5: sp[-1] = bf32((float)sp[-1]); break;
    case 0xB6: sp[-1] = bf32((float)f64of(sp[-1])); break;
    case 0xB7: sp[-1] = bf64((double)(int32_t)sp[-1]); break;
    case 0xB8: sp[-1] = bf64((double)(uint32_t)sp[-1]); break;
    case 0xB9: sp[-1] = bf64((double)(int64_t)sp[-1]); break;
    case 0xBA: sp[-1] = bf64((double)sp[-1]); break;
    case 0xBB: sp[-1] = bf64((double)f32of(sp[-1])); break;
    case 0xBC: case 0xBD: case 0xBE: case 0xBF: break; /* reinterpret: same bits */
    case 0xC0: sp[-1] = (uint32_t)(int32_t)(int8_t)sp[-1]; break;
    case 0xC1: sp[-1] = (uint32_t)(int32_t)(int16_t)sp[-1]; break;
    case 0xC2: sp[-1] = (uint64_t)(int64_t)(int8_t)sp[-1]; break;
    case 0xC3: sp[-1] = (uint64_t)(int64_t)(int16_t)sp[-1]; break;
    case 0xC4: sp[-1] = (uint64_t)(int64_t)(int32_t)sp[-1]; break;
    case 0xFC: {
      uint32_t sub = leb_u32(&pc);
      switch (sub) {
      case 0: sp[-1] = (uint32_t)sat_i32(f32of(sp[-1])); break;
      case 1: sp[-1] = sat_u32(f32of(sp[-1])); break;
      case 2: sp[-1] = (uint32_t)sat_i32(f64of(sp[-1])); break;
      case 3: sp[-1] = sat_u32(f64of(sp[-1])); break;
      case 4: sp[-1] = (uint64_t)sat_i64(f32of(sp[-1])); break;
      case 5: sp[-1] = sat_u64(f32of(sp[-1])); break;
      case 6: sp[-1] = (uint64_t)sat_i64(f64of(sp[-1])); break;
      case 7: sp[-1] = sat_u64(f64of(sp[-1])); break;
      case 10: {
        leb_u32(&pc); leb_u32(&pc);
        uint32_t n = (uint32_t)POP(), s = (uint32_t)POP(), d = (uint32_t)POP();
        if ((uint64_t)d + n > mem->size || (uint64_t)s + n > mem->size) rt_trap(TRAP_MEM_OOB);
        memmove(mem->base + d, mem->base + s, n);
        break;
      }
      case 11: {
        leb_u32(&pc);
        uint32_t n = (uint32_t)POP(), v = (uint32_t)POP(), d = (uint32_t)POP();
        if ((uint64_t)d + n > mem->size) rt_trap(TRAP_MEM_OOB);
        memset(mem->base + d, (int)v, n);
        break;
      }
      }
      break;
    }
    default:
      rt_trap(TRAP_UNREACHABLE);
    }
  }
ret:
  return ft->nresults ? sp[-1] : 0;
}
