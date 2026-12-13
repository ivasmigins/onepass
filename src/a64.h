/* a64.h - hand-written AArch64 instruction encoder (header-only).
 * Register numbers are 0..31; 31 means XZR/WZR or SP depending on the
 * instruction class (as in the architecture). `sf` selects 64-bit (1) or
 * 32-bit (0) forms; `ty` selects single (0) or double (1) precision. */
#ifndef ONEPASS_A64_H
#define ONEPASS_A64_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint32_t *buf;
  uint32_t len, cap; /* in instructions */
} Asm;

static inline void a64_emit(Asm *a, uint32_t ins) {
  if (a->len == a->cap) {
    a->cap = a->cap ? a->cap * 2 : 1024;
    a->buf = realloc(a->buf, a->cap * sizeof(uint32_t));
  }
  a->buf[a->len++] = ins;
}
static inline uint32_t a64_pos(Asm *a) { return a->len; }

enum { ZR = 31, SP = 31, FP = 29, LR = 30 };
enum Cond { EQ = 0, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
static inline int cond_inv(int c) { return c ^ 1; }

#define R(x) ((uint32_t)(x) & 31)

/* ---- data processing: register ---- */
/* op: 0 add 1 sub; S: set flags; shift: 0 lsl 1 lsr 2 asr */
static inline uint32_t enc_addsub(int sf, int op, int S, int rd, int rn, int rm, int shift, int amt) {
  return ((uint32_t)sf << 31) | ((uint32_t)op << 30) | ((uint32_t)S << 29) | 0x0B000000u |
         ((uint32_t)shift << 22) | (R(rm) << 16) | ((uint32_t)(amt & 63) << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_add(int sf, int rd, int rn, int rm) { return enc_addsub(sf, 0, 0, rd, rn, rm, 0, 0); }
static inline uint32_t a64_sub(int sf, int rd, int rn, int rm) { return enc_addsub(sf, 1, 0, rd, rn, rm, 0, 0); }
static inline uint32_t a64_adds(int sf, int rd, int rn, int rm) { return enc_addsub(sf, 0, 1, rd, rn, rm, 0, 0); }
static inline uint32_t a64_subs(int sf, int rd, int rn, int rm) { return enc_addsub(sf, 1, 1, rd, rn, rm, 0, 0); }
static inline uint32_t a64_cmp(int sf, int rn, int rm) { return enc_addsub(sf, 1, 1, ZR, rn, rm, 0, 0); }
static inline uint32_t a64_neg(int sf, int rd, int rm) { return enc_addsub(sf, 1, 0, rd, ZR, rm, 0, 0); }
static inline uint32_t a64_add_lsl(int sf, int rd, int rn, int rm, int amt) { return enc_addsub(sf, 0, 0, rd, rn, rm, 0, amt); }

/* add/sub extended register: option 2 = UXTW, 6 = SXTW, 3 = UXTX */
static inline uint32_t enc_addsub_ext(int sf, int op, int S, int rd, int rn, int rm, int option, int amt) {
  return ((uint32_t)sf << 31) | ((uint32_t)op << 30) | ((uint32_t)S << 29) | 0x0B200000u |
         (R(rm) << 16) | ((uint32_t)option << 13) | ((uint32_t)amt << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_add_uxtw(int rd, int rn, int rm) { return enc_addsub_ext(1, 0, 0, rd, rn, rm, 2, 0); }
/* cmp xn, wm, sxtw / uxtw (used for float->int range checks) */
static inline uint32_t a64_cmp_sxtw(int rn, int rm) { return enc_addsub_ext(1, 1, 1, ZR, rn, rm, 6, 0); }
static inline uint32_t a64_cmp_uxtw(int rn, int rm) { return enc_addsub_ext(1, 1, 1, ZR, rn, rm, 2, 0); }

/* ---- data processing: immediate ---- */
static inline int a64_addsub_imm_ok(uint64_t imm) { return imm < 4096 || ((imm & 0xFFF) == 0 && imm < (4096u << 12)); }
static inline uint32_t enc_addsub_imm(int sf, int op, int S, int rd, int rn, uint32_t imm) {
  uint32_t sh = 0;
  if (imm >= 4096) { sh = 1; imm >>= 12; }
  return ((uint32_t)sf << 31) | ((uint32_t)op << 30) | ((uint32_t)S << 29) | 0x11000000u |
         (sh << 22) | ((imm & 0xFFF) << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_add_imm(int sf, int rd, int rn, uint32_t imm) { return enc_addsub_imm(sf, 0, 0, rd, rn, imm); }
static inline uint32_t a64_sub_imm(int sf, int rd, int rn, uint32_t imm) { return enc_addsub_imm(sf, 1, 0, rd, rn, imm); }
static inline uint32_t a64_cmp_imm(int sf, int rn, uint32_t imm) { return enc_addsub_imm(sf, 1, 1, ZR, rn, imm); }
static inline uint32_t a64_cmn_imm(int sf, int rn, uint32_t imm) { return enc_addsub_imm(sf, 0, 1, ZR, rn, imm); }
static inline uint32_t a64_mov_sp(int rd, int rn) { return a64_add_imm(1, rd, rn, 0); }

/* logical (shifted register). opc: 0 and, 1 orr, 2 eor, 3 ands; n: invert rm */
static inline uint32_t enc_logic(int sf, int opc, int n, int rd, int rn, int rm) {
  return ((uint32_t)sf << 31) | ((uint32_t)opc << 29) | 0x0A000000u | ((uint32_t)n << 21) |
         (R(rm) << 16) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_and(int sf, int rd, int rn, int rm) { return enc_logic(sf, 0, 0, rd, rn, rm); }
static inline uint32_t a64_orr(int sf, int rd, int rn, int rm) { return enc_logic(sf, 1, 0, rd, rn, rm); }
static inline uint32_t a64_eor(int sf, int rd, int rn, int rm) { return enc_logic(sf, 2, 0, rd, rn, rm); }
static inline uint32_t a64_ands(int sf, int rd, int rn, int rm) { return enc_logic(sf, 3, 0, rd, rn, rm); }
static inline uint32_t a64_tst(int sf, int rn, int rm) { return enc_logic(sf, 3, 0, ZR, rn, rm); }
static inline uint32_t a64_mov(int sf, int rd, int rm) { return enc_logic(sf, 1, 0, rd, ZR, rm); }

/* logical immediate: returns 1 and the 13-bit N:immr:imms field if encodable */
static inline int a64_bitmask_imm(uint64_t imm, int sf, uint32_t *enc) {
  unsigned regsize = sf ? 64 : 32;
  if (!sf) { imm &= 0xFFFFFFFFu; if (imm == 0xFFFFFFFFu) return 0; imm |= imm << 32; }
  if (imm == 0 || imm == ~0ull) return 0;
  unsigned size = 64;
  (void)regsize;
  do {
    size /= 2;
    uint64_t mask = (1ull << size) - 1;
    if ((imm & mask) != ((imm >> size) & mask)) { size *= 2; break; }
  } while (size > 2);
  uint64_t mask = ~0ull >> (64 - size);
  imm &= mask;
  unsigned I, CTO;
#define IS_MASK(v) ((v) && (((v) + 1) & (v)) == 0)
#define IS_SHIFTED_MASK(v) ((v) && IS_MASK(((v) - 1) | (v)))
  if (IS_SHIFTED_MASK(imm)) {
    I = (unsigned)__builtin_ctzll(imm);
    CTO = (unsigned)__builtin_ctzll(~(imm >> I));
  } else {
    imm |= ~mask;
    if (!IS_SHIFTED_MASK(~imm)) return 0;
    unsigned CLO = (unsigned)__builtin_clzll(~imm);
    I = 64 - CLO;
    CTO = CLO + (unsigned)__builtin_ctzll(~imm) - (64 - size);
  }
#undef IS_MASK
#undef IS_SHIFTED_MASK
  unsigned immr = (size - I) & (size - 1);
  uint64_t nimms = ~(uint64_t)(size - 1) << 1;
  nimms |= (CTO - 1);
  unsigned N = ((nimms >> 6) & 1) ^ 1;
  if (!sf && N) return 0;
  *enc = (N << 12) | (immr << 6) | (unsigned)(nimms & 0x3F);
  return 1;
}
static inline uint32_t enc_logic_imm(int sf, int opc, int rd, int rn, uint32_t nimm) {
  return ((uint32_t)sf << 31) | ((uint32_t)opc << 29) | 0x12000000u | (nimm << 10) | (R(rn) << 5) | R(rd);
}

/* move wide */
static inline uint32_t a64_movz(int sf, int rd, uint32_t imm16, int hw) {
  return ((uint32_t)sf << 31) | 0x52800000u | ((uint32_t)hw << 21) | ((imm16 & 0xFFFF) << 5) | R(rd);
}
static inline uint32_t a64_movn(int sf, int rd, uint32_t imm16, int hw) {
  return ((uint32_t)sf << 31) | 0x12800000u | ((uint32_t)hw << 21) | ((imm16 & 0xFFFF) << 5) | R(rd);
}
static inline uint32_t a64_movk(int sf, int rd, uint32_t imm16, int hw) {
  return ((uint32_t)sf << 31) | 0x72800000u | ((uint32_t)hw << 21) | ((imm16 & 0xFFFF) << 5) | R(rd);
}

/* load an arbitrary constant with the shortest movz/movn/movk/orr sequence */
static inline void a64_mov_imm(Asm *a, int sf, int rd, uint64_t v) {
  if (!sf) v &= 0xFFFFFFFFu;
  int nh = sf ? 4 : 2;
  int zeros = 0, ones = 0;
  for (int i = 0; i < nh; i++) {
    uint32_t h = (v >> (16 * i)) & 0xFFFF;
    zeros += h == 0; ones += h == 0xFFFF;
  }
  uint32_t bm;
  if (zeros < nh - 1 && ones < nh - 1 && a64_bitmask_imm(v, sf, &bm)) {
    a64_emit(a, enc_logic_imm(sf, 1, rd, ZR, bm)); /* orr rd, zr, #imm */
    return;
  }
  if (ones > zeros) {
    int first = 1;
    for (int i = 0; i < nh; i++) {
      uint32_t h = (v >> (16 * i)) & 0xFFFF;
      if (h == 0xFFFF) continue;
      if (first) { a64_emit(a, a64_movn(sf, rd, ~h & 0xFFFF, i)); first = 0; }
      else a64_emit(a, a64_movk(sf, rd, h, i));
    }
    if (first) a64_emit(a, a64_movn(sf, rd, 0, 0));
  } else {
    int first = 1;
    for (int i = 0; i < nh; i++) {
      uint32_t h = (v >> (16 * i)) & 0xFFFF;
      if (h == 0) continue;
      if (first) { a64_emit(a, a64_movz(sf, rd, h, i)); first = 0; }
      else a64_emit(a, a64_movk(sf, rd, h, i));
    }
    if (first) a64_emit(a, a64_movz(sf, rd, 0, 0));
  }
}

/* data processing (3 source / 2 source / 1 source) */
static inline uint32_t a64_madd(int sf, int rd, int rn, int rm, int ra) {
  return ((uint32_t)sf << 31) | 0x1B000000u | (R(rm) << 16) | (R(ra) << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_msub(int sf, int rd, int rn, int rm, int ra) {
  return ((uint32_t)sf << 31) | 0x1B008000u | (R(rm) << 16) | (R(ra) << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_mul(int sf, int rd, int rn, int rm) { return a64_madd(sf, rd, rn, rm, ZR); }
static inline uint32_t enc_dp2(int sf, uint32_t opc, int rd, int rn, int rm) {
  return ((uint32_t)sf << 31) | 0x1AC00000u | (R(rm) << 16) | (opc << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_udiv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 2, rd, rn, rm); }
static inline uint32_t a64_sdiv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 3, rd, rn, rm); }
static inline uint32_t a64_lslv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 8, rd, rn, rm); }
static inline uint32_t a64_lsrv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 9, rd, rn, rm); }
static inline uint32_t a64_asrv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 10, rd, rn, rm); }
static inline uint32_t a64_rorv(int sf, int rd, int rn, int rm) { return enc_dp2(sf, 11, rd, rn, rm); }
static inline uint32_t a64_rbit(int sf, int rd, int rn) { return ((uint32_t)sf << 31) | 0x5AC00000u | (R(rn) << 5) | R(rd); }
static inline uint32_t a64_clz(int sf, int rd, int rn) { return ((uint32_t)sf << 31) | 0x5AC01000u | (R(rn) << 5) | R(rd); }

/* bitfield */
static inline uint32_t a64_ubfm(int sf, int rd, int rn, int immr, int imms) {
  return (sf ? 0xD3400000u : 0x53000000u) | ((uint32_t)immr << 16) | ((uint32_t)imms << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_sbfm(int sf, int rd, int rn, int immr, int imms) {
  return (sf ? 0x93400000u : 0x13000000u) | ((uint32_t)immr << 16) | ((uint32_t)imms << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_extr(int sf, int rd, int rn, int rm, int lsb) {
  return (sf ? 0x93C00000u : 0x13800000u) | (R(rm) << 16) | ((uint32_t)lsb << 10) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_lsl_imm(int sf, int rd, int rn, int sh) {
  int n = sf ? 64 : 32; sh &= n - 1;
  return a64_ubfm(sf, rd, rn, (n - sh) & (n - 1), n - 1 - sh);
}
static inline uint32_t a64_lsr_imm(int sf, int rd, int rn, int sh) { int n = sf ? 64 : 32; return a64_ubfm(sf, rd, rn, sh & (n - 1), n - 1); }
static inline uint32_t a64_asr_imm(int sf, int rd, int rn, int sh) { int n = sf ? 64 : 32; return a64_sbfm(sf, rd, rn, sh & (n - 1), n - 1); }
static inline uint32_t a64_ror_imm(int sf, int rd, int rn, int sh) { int n = sf ? 64 : 32; return a64_extr(sf, rd, rn, rn, sh & (n - 1)); }
static inline uint32_t a64_sxtb(int sf, int rd, int rn) { return a64_sbfm(sf, rd, rn, 0, 7); }
static inline uint32_t a64_sxth(int sf, int rd, int rn) { return a64_sbfm(sf, rd, rn, 0, 15); }
static inline uint32_t a64_sxtw(int rd, int rn) { return a64_sbfm(1, rd, rn, 0, 31); }

/* conditional select / compare */
static inline uint32_t a64_csel(int sf, int rd, int rn, int rm, int cond) {
  return ((uint32_t)sf << 31) | 0x1A800000u | (R(rm) << 16) | ((uint32_t)cond << 12) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_csinc(int sf, int rd, int rn, int rm, int cond) {
  return ((uint32_t)sf << 31) | 0x1A800400u | (R(rm) << 16) | ((uint32_t)cond << 12) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_cset(int sf, int rd, int cond) { return a64_csinc(sf, rd, ZR, ZR, cond_inv(cond)); }
static inline uint32_t a64_ccmp_imm(int sf, int rn, uint32_t imm5, uint32_t nzcv, int cond) {
  return ((uint32_t)sf << 31) | 0x7A400800u | ((imm5 & 31) << 16) | ((uint32_t)cond << 12) | (R(rn) << 5) | (nzcv & 15);
}

/* ---- loads / stores ----
 * size: 0 byte, 1 half, 2 word, 3 dword. opc: 0 store, 1 load, 2 load signed->X, 3 load signed->W.
 * v: SIMD&FP register (ldr s/d) */
static inline uint32_t a64_ldst_uimm(int size, int v, int opc, int rt, int rn, uint32_t byteoff) {
  return ((uint32_t)size << 30) | 0x39000000u | ((uint32_t)v << 26) | ((uint32_t)opc << 22) |
         (((byteoff >> size) & 0xFFF) << 10) | (R(rn) << 5) | R(rt);
}
static inline int a64_uimm_ok(int size, uint64_t off) { return (off & ((1u << size) - 1)) == 0 && (off >> size) < 4096; }
/* register offset; option 3 = LSL (X index), 2 = UXTW; s: scale index by size */
static inline uint32_t a64_ldst_reg(int size, int v, int opc, int rt, int rn, int rm, int option, int s) {
  return ((uint32_t)size << 30) | 0x38200800u | ((uint32_t)v << 26) | ((uint32_t)opc << 22) |
         (R(rm) << 16) | ((uint32_t)option << 13) | ((uint32_t)s << 12) | (R(rn) << 5) | R(rt);
}
static inline uint32_t a64_ldst_unscaled(int size, int v, int opc, int rt, int rn, int32_t off) {
  return ((uint32_t)size << 30) | 0x38000000u | ((uint32_t)v << 26) | ((uint32_t)opc << 22) |
         (((uint32_t)off & 0x1FF) << 12) | (R(rn) << 5) | R(rt);
}
static inline uint32_t a64_ldr64(int rt, int rn, uint32_t off) { return a64_ldst_uimm(3, 0, 1, rt, rn, off); }
static inline uint32_t a64_str64(int rt, int rn, uint32_t off) { return a64_ldst_uimm(3, 0, 0, rt, rn, off); }
static inline uint32_t a64_ldr32(int rt, int rn, uint32_t off) { return a64_ldst_uimm(2, 0, 1, rt, rn, off); }

/* pairs: opc 2 = 64-bit GPR (v=0) or 1 = 64-bit FP (v=1); mode: 1 post, 3 pre, 2 offset */
static inline uint32_t a64_ldstp(int x64fp, int mode, int load, int rt, int rt2, int rn, int32_t off) {
  uint32_t base = x64fp ? 0x6C000000u : 0xA8000000u; /* stp d (opc=01,V=1) / stp x (opc=10) */
  return base | ((uint32_t)mode << 23) | ((uint32_t)load << 22) | ((((uint32_t)(off / 8)) & 0x7F) << 15) |
         (R(rt2) << 10) | (R(rn) << 5) | R(rt);
}

/* ---- branches ---- */
static inline uint32_t a64_b(int32_t off_ins) { return 0x14000000u | ((uint32_t)off_ins & 0x3FFFFFF); }
static inline uint32_t a64_bl(int32_t off_ins) { return 0x94000000u | ((uint32_t)off_ins & 0x3FFFFFF); }
static inline uint32_t a64_bcond(int cond, int32_t off_ins) { return 0x54000000u | (((uint32_t)off_ins & 0x7FFFF) << 5) | (uint32_t)cond; }
static inline uint32_t a64_cbz(int sf, int rt, int32_t off_ins) { return ((uint32_t)sf << 31) | 0x34000000u | (((uint32_t)off_ins & 0x7FFFF) << 5) | R(rt); }
static inline uint32_t a64_cbnz(int sf, int rt, int32_t off_ins) { return ((uint32_t)sf << 31) | 0x35000000u | (((uint32_t)off_ins & 0x7FFFF) << 5) | R(rt); }
static inline uint32_t a64_br(int rn) { return 0xD61F0000u | (R(rn) << 5); }
static inline uint32_t a64_blr(int rn) { return 0xD63F0000u | (R(rn) << 5); }
static inline uint32_t a64_ret(void) { return 0xD65F03C0u; }
static inline uint32_t a64_adr(int rd, int32_t off_bytes) {
  return 0x10000000u | (((uint32_t)off_bytes & 3) << 29) | ((((uint32_t)off_bytes >> 2) & 0x7FFFF) << 5) | R(rd);
}
static inline uint32_t a64_brk(uint32_t imm) { return 0xD4200000u | ((imm & 0xFFFF) << 5); }

/* patch helpers: rewrite the displacement of a branch at index `at` to target `to` */
static inline int a64_patch(uint32_t *buf, uint32_t at, uint32_t to) {
  int32_t off = (int32_t)to - (int32_t)at;
  uint32_t ins = buf[at];
  if ((ins & 0x7C000000u) == 0x14000000u) { /* b / bl */
    if (off >= (1 << 25) || off < -(1 << 25)) return 0;
    buf[at] = (ins & 0xFC000000u) | ((uint32_t)off & 0x3FFFFFF);
  } else { /* b.cond / cbz / cbnz: imm19 at bit 5 */
    if (off >= (1 << 18) || off < -(1 << 18)) return 0;
    buf[at] = (ins & 0xFF00001Fu) | (((uint32_t)off & 0x7FFFF) << 5);
  }
  return 1;
}

/* ---- floating point (ty: 0 single, 1 double) ---- */
static inline uint32_t enc_fp2(int ty, uint32_t opc, int rd, int rn, int rm) {
  return 0x1E200800u | ((uint32_t)ty << 22) | (R(rm) << 16) | (opc << 12) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_fmul(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 0, rd, rn, rm); }
static inline uint32_t a64_fdiv(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 1, rd, rn, rm); }
static inline uint32_t a64_fadd(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 2, rd, rn, rm); }
static inline uint32_t a64_fsub(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 3, rd, rn, rm); }
static inline uint32_t a64_fmax(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 4, rd, rn, rm); }
static inline uint32_t a64_fmin(int ty, int rd, int rn, int rm) { return enc_fp2(ty, 5, rd, rn, rm); }
static inline uint32_t enc_fp1(int ty, uint32_t opc, int rd, int rn) {
  return 0x1E204000u | ((uint32_t)ty << 22) | (opc << 15) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_fmov(int ty, int rd, int rn) { return enc_fp1(ty, 0, rd, rn); }
static inline uint32_t a64_fabs(int ty, int rd, int rn) { return enc_fp1(ty, 1, rd, rn); }
static inline uint32_t a64_fneg(int ty, int rd, int rn) { return enc_fp1(ty, 2, rd, rn); }
static inline uint32_t a64_fsqrt(int ty, int rd, int rn) { return enc_fp1(ty, 3, rd, rn); }
static inline uint32_t a64_fcvt_s2d(int rd, int rn) { return enc_fp1(0, 5, rd, rn); }
static inline uint32_t a64_fcvt_d2s(int rd, int rn) { return enc_fp1(1, 4, rd, rn); }
static inline uint32_t a64_frintn(int ty, int rd, int rn) { return enc_fp1(ty, 8, rd, rn); }
static inline uint32_t a64_frintp(int ty, int rd, int rn) { return enc_fp1(ty, 9, rd, rn); }
static inline uint32_t a64_frintm(int ty, int rd, int rn) { return enc_fp1(ty, 10, rd, rn); }
static inline uint32_t a64_frintz(int ty, int rd, int rn) { return enc_fp1(ty, 11, rd, rn); }
static inline uint32_t a64_fcmp(int ty, int rn, int rm) {
  return 0x1E202000u | ((uint32_t)ty << 22) | (R(rm) << 16) | (R(rn) << 5);
}
static inline uint32_t a64_fcsel(int ty, int rd, int rn, int rm, int cond) {
  return 0x1E200C00u | ((uint32_t)ty << 22) | (R(rm) << 16) | ((uint32_t)cond << 12) | (R(rn) << 5) | R(rd);
}
/* int <-> fp conversions: sf = integer width, ty = fp type */
static inline uint32_t enc_fpint(int sf, int ty, uint32_t rmode_opc, int rd, int rn) {
  return ((uint32_t)sf << 31) | 0x1E200000u | ((uint32_t)ty << 22) | (rmode_opc << 16) | (R(rn) << 5) | R(rd);
}
static inline uint32_t a64_scvtf(int sf, int ty, int rd, int rn) { return enc_fpint(sf, ty, 2, rd, rn); }
static inline uint32_t a64_ucvtf(int sf, int ty, int rd, int rn) { return enc_fpint(sf, ty, 3, rd, rn); }
static inline uint32_t a64_fcvtzs(int sf, int ty, int rd, int rn) { return enc_fpint(sf, ty, 0x18, rd, rn); }
static inline uint32_t a64_fcvtzu(int sf, int ty, int rd, int rn) { return enc_fpint(sf, ty, 0x19, rd, rn); }
/* fmov between GPR and FP register of the same width (sf=ty) */
static inline uint32_t a64_fmov_to_gpr(int sf, int rd, int rn) { return enc_fpint(sf, sf, 6, rd, rn); }
static inline uint32_t a64_fmov_from_gpr(int sf, int rd, int rn) { return enc_fpint(sf, sf, 7, rd, rn); }
/* NEON: cnt v.8b and addv b, v.8b (popcount) */
static inline uint32_t a64_cnt8b(int rd, int rn) { return 0x0E205800u | (R(rn) << 5) | R(rd); }
static inline uint32_t a64_addv8b(int rd, int rn) { return 0x0E31B800u | (R(rn) << 5) | R(rd); }

#endif
