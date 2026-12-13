/* test_a64.c - golden tests for the AArch64 encoder.
 * Writes two assembly files: ref.s (mnemonics, assembled by clang) and
 * ours.s (.inst words produced by a64.h). tests/test_a64.sh assembles both
 * with `clang -c` and diffs `otool -tv` disassembly line by line. */
#include "../src/a64.h"
#include <stdio.h>

typedef struct { const char *text; uint32_t word; } Case;

#define C(t, w) {t, w}
static uint32_t bm(uint64_t imm, int sf, int opc, int rd, int rn) {
  uint32_t e = 0;
  if (!a64_bitmask_imm(imm, sf, &e)) return 0xFFFFFFFF;
  return enc_logic_imm(sf, opc, rd, rn, e);
}

int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : ".";
  Case cases[] = {
    C("add x1, x2, x3", a64_add(1, 1, 2, 3)),
    C("add w1, w2, w3", a64_add(0, 1, 2, 3)),
    C("sub x0, x29, x30", a64_sub(1, 0, 29, 30)),
    C("subs w5, w6, w7", a64_subs(0, 5, 6, 7)),
    C("adds x5, x6, x7", a64_adds(1, 5, 6, 7)),
    C("cmp w1, w2", a64_cmp(0, 1, 2)),
    C("cmp x1, x2", a64_cmp(1, 1, 2)),
    C("neg w3, w4", a64_neg(0, 3, 4)),
    C("add x0, x1, x2, lsl #4", a64_add_lsl(1, 0, 1, 2, 4)),
    C("add x16, x20, w1, uxtw", a64_add_uxtw(16, 20, 1)),
    C("cmp x16, w16, sxtw", a64_cmp_sxtw(16, 16)),
    C("cmp x16, w16, uxtw", a64_cmp_uxtw(16, 16)),
    C("add x0, x1, #4095", a64_add_imm(1, 0, 1, 4095)),
    C("add w0, w1, #0x5000", a64_add_imm(0, 0, 1, 0x5000)),
    C("sub sp, sp, #64", a64_sub_imm(1, SP, SP, 64)),
    C("cmp w3, #12", a64_cmp_imm(0, 3, 12)),
    C("cmn w3, #1", a64_cmn_imm(0, 3, 1)),
    C("mov x29, sp", a64_mov_sp(29, SP)),
    C("and w1, w2, w3", a64_and(0, 1, 2, 3)),
    C("orr x1, x2, x3", a64_orr(1, 1, 2, 3)),
    C("eor w9, w10, w11", a64_eor(0, 9, 10, 11)),
    C("tst x4, x5", a64_tst(1, 4, 5)),
    C("mov w0, w15", a64_mov(0, 0, 15)),
    C("mov x0, x15", a64_mov(1, 0, 15)),
    C("and w0, w1, #0xff", bm(0xff, 0, 0, 0, 1)),
    C("and x0, x1, #0xffffffff00000000", bm(0xffffffff00000000ull, 1, 0, 0, 1)),
    C("orr w2, w3, #0x80000000", bm(0x80000000u, 0, 1, 2, 3)),
    C("eor x2, x3, #0x5555555555555555", bm(0x5555555555555555ull, 1, 2, 2, 3)),
    C("and x7, x8, #0x7ffffffffffffff", bm(0x7ffffffffffffffull, 1, 0, 7, 8)),
    C("tst w1, #0x1", bm(1, 0, 3, ZR, 1)),
    C("movz w0, #0x1234", a64_movz(0, 0, 0x1234, 0)),
    C("movz x0, #0x1234, lsl #48", a64_movz(1, 0, 0x1234, 3)),
    C("movk x5, #0xbeef, lsl #16", a64_movk(1, 5, 0xbeef, 1)),
    C("movn w5, #0x0", a64_movn(0, 5, 0, 0)),
    C("mul w1, w2, w3", a64_mul(0, 1, 2, 3)),
    C("madd x1, x2, x3, x4", a64_madd(1, 1, 2, 3, 4)),
    C("msub w1, w2, w3, w4", a64_msub(0, 1, 2, 3, 4)),
    C("sdiv x1, x2, x3", a64_sdiv(1, 1, 2, 3)),
    C("udiv w1, w2, w3", a64_udiv(0, 1, 2, 3)),
    C("lsl w1, w2, w3", a64_lslv(0, 1, 2, 3)),
    C("lsr x1, x2, x3", a64_lsrv(1, 1, 2, 3)),
    C("asr w1, w2, w3", a64_asrv(0, 1, 2, 3)),
    C("ror x1, x2, x3", a64_rorv(1, 1, 2, 3)),
    C("rbit w1, w2", a64_rbit(0, 1, 2)),
    C("clz x1, x2", a64_clz(1, 1, 2)),
    C("lsl w1, w2, #5", a64_lsl_imm(0, 1, 2, 5)),
    C("lsl x1, x2, #63", a64_lsl_imm(1, 1, 2, 63)),
    C("lsr w1, w2, #31", a64_lsr_imm(0, 1, 2, 31)),
    C("asr x1, x2, #7", a64_asr_imm(1, 1, 2, 7)),
    C("ror w1, w2, #9", a64_ror_imm(0, 1, 2, 9)),
    C("ror x1, x2, #40", a64_ror_imm(1, 1, 2, 40)),
    C("sxtb w1, w2", a64_sxtb(0, 1, 2)),
    C("sxth x1, w2", a64_sxth(1, 1, 2)),
    C("sxtw x1, w2", a64_sxtw(1, 2)),
    C("csel w1, w2, w3, lt", a64_csel(0, 1, 2, 3, LT)),
    C("cset w1, eq", a64_cset(0, 1, EQ)),
    C("cset x1, hi", a64_cset(1, 1, HI)),
    C("ccmp w2, #1, #0, eq", a64_ccmp_imm(0, 2, 1, 0, EQ)),
    C("ldr x1, [x2, #8]", a64_ldr64(1, 2, 8)),
    C("str x1, [sp, #32760]", a64_str64(1, SP, 32760)),
    C("ldr w1, [x19, #4]", a64_ldr32(1, 19, 4)),
    C("ldrb w1, [x2, #4095]", a64_ldst_uimm(0, 0, 1, 1, 2, 4095)),
    C("ldrsb w1, [x2]", a64_ldst_uimm(0, 0, 3, 1, 2, 0)),
    C("ldrsb x1, [x2]", a64_ldst_uimm(0, 0, 2, 1, 2, 0)),
    C("ldrh w1, [x2, #2]", a64_ldst_uimm(1, 0, 1, 1, 2, 2)),
    C("ldrsh x1, [x2, #6]", a64_ldst_uimm(1, 0, 2, 1, 2, 6)),
    C("ldrsw x1, [x2, #12]", a64_ldst_uimm(2, 0, 2, 1, 2, 12)),
    C("strb w1, [x2, #1]", a64_ldst_uimm(0, 0, 0, 1, 2, 1)),
    C("strh w1, [x2, #2]", a64_ldst_uimm(1, 0, 0, 1, 2, 2)),
    C("ldr s1, [x2, #4]", a64_ldst_uimm(2, 1, 1, 1, 2, 4)),
    C("str d1, [x2, #16]", a64_ldst_uimm(3, 1, 0, 1, 2, 16)),
    C("ldr w1, [x20, x2]", a64_ldst_reg(2, 0, 1, 1, 20, 2, 3, 0)),
    C("ldr x1, [x20, w2, uxtw]", a64_ldst_reg(3, 0, 1, 1, 20, 2, 2, 0)),
    C("strb w1, [x20, x2]", a64_ldst_reg(0, 0, 0, 1, 20, 2, 3, 0)),
    C("ldr d3, [x20, x2]", a64_ldst_reg(3, 1, 1, 3, 20, 2, 3, 0)),
    C("ldr w17, [x16, x9, lsl #2]", a64_ldst_reg(2, 0, 1, 17, 16, 9, 3, 1)),
    C("ldur x1, [x29, #-8]", a64_ldst_unscaled(3, 0, 1, 1, 29, -8)),
    C("stp x29, x30, [sp, #-16]!", a64_ldstp(0, 3, 0, 29, 30, SP, -16)),
    C("ldp x29, x30, [sp], #16", a64_ldstp(0, 1, 1, 29, 30, SP, 16)),
    C("stp x19, x20, [sp, #16]", a64_ldstp(0, 2, 0, 19, 20, SP, 16)),
    C("ldp d8, d9, [sp, #32]", a64_ldstp(1, 2, 1, 8, 9, SP, 32)),
    C("b #8", a64_b(2)),
    C("b #-4", a64_b(-1)),
    C("bl #400", a64_bl(100)),
    C("b.ne #16", a64_bcond(NE, 4)),
    C("b.hi #-32", a64_bcond(HI, -8)),
    C("cbz w3, #12", a64_cbz(0, 3, 3)),
    C("cbnz x3, #-12", a64_cbnz(1, 3, -3)),
    C("br x16", a64_br(16)),
    C("blr x17", a64_blr(17)),
    C("ret", a64_ret()),
    C("adr x16, #20", a64_adr(16, 20)),
    C("brk #0x1", a64_brk(1)),
    C("fadd s0, s1, s2", a64_fadd(0, 0, 1, 2)),
    C("fadd d0, d1, d2", a64_fadd(1, 0, 1, 2)),
    C("fsub d3, d4, d5", a64_fsub(1, 3, 4, 5)),
    C("fmul s3, s4, s5", a64_fmul(0, 3, 4, 5)),
    C("fdiv d3, d4, d5", a64_fdiv(1, 3, 4, 5)),
    C("fmin d3, d4, d5", a64_fmin(1, 3, 4, 5)),
    C("fmax s3, s4, s5", a64_fmax(0, 3, 4, 5)),
    C("fmov d8, d9", a64_fmov(1, 8, 9)),
    C("fabs s1, s2", a64_fabs(0, 1, 2)),
    C("fneg d1, d2", a64_fneg(1, 1, 2)),
    C("fsqrt d1, d2", a64_fsqrt(1, 1, 2)),
    C("fcvt d1, s2", a64_fcvt_s2d(1, 2)),
    C("fcvt s1, d2", a64_fcvt_d2s(1, 2)),
    C("frintn s1, s2", a64_frintn(0, 1, 2)),
    C("frintp d1, d2", a64_frintp(1, 1, 2)),
    C("frintm d1, d2", a64_frintm(1, 1, 2)),
    C("frintz s1, s2", a64_frintz(0, 1, 2)),
    C("fcmp d1, d2", a64_fcmp(1, 1, 2)),
    C("fcmp s30, s31", a64_fcmp(0, 30, 31)),
    C("fcsel d1, d2, d3, ne", a64_fcsel(1, 1, 2, 3, NE)),
    C("scvtf d1, w2", a64_scvtf(0, 1, 1, 2)),
    C("scvtf s1, x2", a64_scvtf(1, 0, 1, 2)),
    C("ucvtf d1, x2", a64_ucvtf(1, 1, 1, 2)),
    C("fcvtzs w1, d2", a64_fcvtzs(0, 1, 1, 2)),
    C("fcvtzs x1, s2", a64_fcvtzs(1, 0, 1, 2)),
    C("fcvtzu x1, d2", a64_fcvtzu(1, 1, 1, 2)),
    C("fmov w1, s2", a64_fmov_to_gpr(0, 1, 2)),
    C("fmov x1, d2", a64_fmov_to_gpr(1, 1, 2)),
    C("fmov s1, w2", a64_fmov_from_gpr(0, 1, 2)),
    C("fmov d1, x2", a64_fmov_from_gpr(1, 1, 2)),
    C("cnt v31.8b, v31.8b", a64_cnt8b(31, 31)),
    C("addv b31, v31.8b", a64_addv8b(31, 31)),
  };
  int n = (int)(sizeof cases / sizeof cases[0]);
  char path[1024];
  snprintf(path, sizeof path, "%s/ref.s", dir);
  FILE *r = fopen(path, "w");
  snprintf(path, sizeof path, "%s/ours.s", dir);
  FILE *o = fopen(path, "w");
  if (!r || !o) { perror("fopen"); return 1; }
  fprintf(r, ".text\n.globl _t\n_t:\n");
  fprintf(o, ".text\n.globl _t\n_t:\n");
  for (int i = 0; i < n; i++) {
    fprintf(r, "  %s\n", cases[i].text);
    fprintf(o, "  .inst 0x%08x\n", cases[i].word);
  }
  fclose(r); fclose(o);
  /* also self-check a few mov_imm sequences for length */
  Asm a = {0};
  a64_mov_imm(&a, 1, 0, 0xFFFFFFFFFFFFFFFFull);
  a64_mov_imm(&a, 0, 0, 0x7FFFFFFF);
  a64_mov_imm(&a, 1, 0, 0x123456789ABCDEF0ull);
  int ok = a.len == 1 + 1 + 4;
  printf("%d encoder cases written; mov_imm sequence lengths %s\n", n, ok ? "ok" : "WRONG");
  free(a.buf);
  return ok ? 0 : 1;
}
