// Encoding self-test for a64.h: every emitter is disassembled with Capstone (AArch64) and compared against the expected text.
#include <capstone/capstone.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "a64.h"
using namespace gta;

static int fails = 0, total = 0;
static csh g_cs;
static void check(const char* what, uint32_t word, const char* expect) {
  cs_insn* insn; size_t n = cs_disasm(g_cs, reinterpret_cast<const uint8_t*>(&word), 4, 0, 1, &insn);
  std::string got = n ? std::string(insn[0].mnemonic) + " " + insn[0].op_str : "<invalid>";
  while (!got.empty() && got.back() == ' ') got.pop_back();  // Capstone leaves a trailing space on operand-less instructions (ret, cfinv)
  if (n) cs_free(insn, n);
  total++;
  if (got != expect) { fails++; printf("MISMATCH %-14s got '%s' expected '%s' (0x%08x)\n", what, got.c_str(), expect, word); }
}
#define T(name, expr, expect) do { uint32_t buf[8]; A64 a; a.reset(buf, sizeof buf); a.expr; check(name, buf[0], expect); } while (0)

int main() {
  cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &g_cs);
  T("add_imm", add_imm(1, 2, 5), "add w1, w2, #5");
  T("adds_imm", add_imm(1, 2, 5, true), "adds w1, w2, #5");
  T("sub_imm", sub_imm(1, 2, 7), "sub w1, w2, #7");
  T("cmp_imm", cmp_imm(3, 9), "cmp w3, #9");
  T("add_x", add_imm(1, 2, 8, false, true), "add x1, x2, #8");
  T("movz", movz(4, 0x1234), "mov w4, #0x1234");
  T("movk", movk(4, 0xabcd, 1), "movk w4, #0xabcd, lsl #16");
  T("movn", movn(4, 0x00ff), "mov w4, #-0x100");
  T("movz_x", movz(4, 1, 0, true), "mov x4, #1");
  T("add_r", add_r(1, 2, 3), "add w1, w2, w3");
  T("adds_r", add_r(1, 2, 3, true), "adds w1, w2, w3");
  T("add_lsl", add_r(1, 2, 3, false, 0, 2), "add w1, w2, w3, lsl #2");
  T("sub_r", sub_r(1, 2, 3), "sub w1, w2, w3");
  T("cmp_r", cmp_r(2, 3), "cmp w2, w3");
  T("neg", neg_r(1, 2, true), "negs w1, w2");
  T("adc", adc_r(1, 2, 3, true), "adcs w1, w2, w3");
  T("sbc", sbc_r(1, 2, 3, true), "sbcs w1, w2, w3");
  T("and", and_r(1, 2, 3), "and w1, w2, w3");
  T("ands", and_r(1, 2, 3, true), "ands w1, w2, w3");
  T("orr", orr_r(1, 2, 3), "orr w1, w2, w3");
  T("eor", eor_r(1, 2, 3), "eor w1, w2, w3");
  T("tst", tst_r(2, 3), "tst w2, w3");
  T("bic", bic_r(1, 2, 3), "bic w1, w2, w3");
  T("mvn", mvn_r(1, 2), "mvn w1, w2");
  T("mov_r", mov_r(1, 2), "mov w1, w2");
  T("logic_imm", logic_imm(0, 1, 2, 0xff), "and w1, w2, #0xff");
  T("logic_imm_orr", logic_imm(1, 1, 2, 0x80000000), "orr w1, w2, #0x80000000");
  T("lslv", lslv(1, 2, 3), "lsl w1, w2, w3");
  T("lsrv", lsrv(1, 2, 3), "lsr w1, w2, w3");
  T("asrv", asrv(1, 2, 3), "asr w1, w2, w3");
  T("rorv", rorv(1, 2, 3), "ror w1, w2, w3");
  T("lsl_i", lsl_i(1, 2, 4), "lsl w1, w2, #4");
  T("lsr_i", lsr_i(1, 2, 4), "lsr w1, w2, #4");
  T("asr_i", asr_i(1, 2, 4), "asr w1, w2, #4");
  T("uxtb", uxtb(1, 2), "uxtb w1, w2");
  T("uxth", uxth(1, 2), "uxth w1, w2");
  T("sxtb", sxtb(1, 2), "sxtb w1, w2");
  T("sxth", sxth(1, 2), "sxth w1, w2");
  T("ubfx", ubfx(1, 2, 8, 8), "ubfx w1, w2, #8, #8");
  T("bfi", bfi(1, 2, 8, 8), "bfi w1, w2, #8, #8");
  T("ror_i", ror_i(1, 2, 5), "ror w1, w2, #5");
  T("mul", mul(1, 2, 3), "mul w1, w2, w3");
  T("madd", madd(1, 2, 3, 4), "madd w1, w2, w3, w4");
  T("msub", msub(1, 2, 3, 4), "msub w1, w2, w3, w4");
  T("umull", umull(1, 2, 3), "umull x1, w2, w3");
  T("smull", smull(1, 2, 3), "smull x1, w2, w3");
  T("udiv", udiv(1, 2, 3), "udiv w1, w2, w3");
  T("sdiv", sdiv(1, 2, 3), "sdiv w1, w2, w3");
  T("udiv_x", udiv(1, 2, 3, true), "udiv x1, x2, x3");
  T("rbit", rbit(1, 2), "rbit w1, w2");
  T("clz", clz(1, 2), "clz w1, w2");
  T("rev", rev(1, 2), "rev w1, w2");
  T("csel", csel(1, 2, 3, EQ), "csel w1, w2, w3, eq");
  T("cset", cset(1, LO), "cset w1, lo");
  T("csetm", csetm(1, NE), "csetm w1, ne");
  T("mrs", mrs_nzcv(5), "mrs x5, nzcv");
  T("msr", msr_nzcv(5), "msr nzcv, x5");
  T("cfinv", cfinv(), "cfinv");
  T("ldr_w", ldr_w(1, 28, 2), "ldr w1, [x28, w2, uxtw]");
  T("ldrh_w", ldrh_w(1, 28, 2), "ldrh w1, [x28, w2, uxtw]");
  T("ldrb_w", ldrb_w(1, 28, 2), "ldrb w1, [x28, w2, uxtw]");
  T("ldrsh_w", ldrsh_w(1, 28, 2), "ldrsh w1, [x28, w2, uxtw]");
  T("ldrsb_w", ldrsb_w(1, 28, 2), "ldrsb w1, [x28, w2, uxtw]");
  T("str_w", str_w(1, 28, 2), "str w1, [x28, w2, uxtw]");
  T("strh_w", strh_w(1, 28, 2), "strh w1, [x28, w2, uxtw]");
  T("strb_w", strb_w(1, 28, 2), "strb w1, [x28, w2, uxtw]");
  T("ldr_d", ldr_d(1, 28, 2), "ldr d1, [x28, w2, uxtw]");
  T("ldr_s", ldr_s(1, 28, 2), "ldr s1, [x28, w2, uxtw]");
  T("str_d", str_d(1, 28, 2), "str d1, [x28, w2, uxtw]");
  T("str_s", str_s(1, 28, 2), "str s1, [x28, w2, uxtw]");
  T("ldr_w_i", ldr_w_i(1, 27, 44), "ldr w1, [x27, #0x2c]");
  T("str_w_i", str_w_i(1, 27, 44), "str w1, [x27, #0x2c]");
  T("ldr_x_i", ldr_x_i(1, 27, 64), "ldr x1, [x27, #0x40]");
  T("ldr_d_i", ldr_d_i(1, 27, 64), "ldr d1, [x27, #0x40]");
  T("str_d_i", str_d_i(1, 27, 64), "str d1, [x27, #0x40]");
  T("stp_w", stp_w(19, 20, 27, 8), "stp w19, w20, [x27, #8]");
  T("ldp_w", ldp_w(19, 20, 27, 8), "ldp w19, w20, [x27, #8]");
  T("stp_pre", stp_x_pre(19, 20, 31, -16), "stp x19, x20, [sp, #-0x10]!");
  T("ldp_post", ldp_x_post(19, 20, 31, 16), "ldp x19, x20, [sp], #0x10");
  T("stp_d_pre", stp_d_pre(8, 9, 31, -16), "stp d8, d9, [sp, #-0x10]!");
  T("ldp_d_post", ldp_d_post(8, 9, 31, 16), "ldp d8, d9, [sp], #0x10");
  T("br", br(16), "br x16");
  T("blr", blr(16), "blr x16");
  T("ret", ret(), "ret");
  T("fadd", fadd_d(1, 2, 3), "fadd d1, d2, d3");
  T("fsub", fsub_d(1, 2, 3), "fsub d1, d2, d3");
  T("fmul", fmul_d(1, 2, 3), "fmul d1, d2, d3");
  T("fdiv", fdiv_d(1, 2, 3), "fdiv d1, d2, d3");
  T("fsqrt", fsqrt_d(1, 2), "fsqrt d1, d2");
  T("fabs", fabs_d(1, 2), "fabs d1, d2");
  T("fneg", fneg_d(1, 2), "fneg d1, d2");
  T("fcmp", fcmp_d(1, 2), "fcmp d1, d2");
  T("fcvt_sd", fcvt_sd(1, 2), "fcvt s1, d2");
  T("fcvt_ds", fcvt_ds(1, 2), "fcvt d1, s2");
  T("scvtf_dw", scvtf_dw(1, 2), "scvtf d1, w2");
  T("scvtf_dx", scvtf_dx(1, 2), "scvtf d1, x2");
  T("fcvtzs_wd", fcvtzs_wd(1, 2), "fcvtzs w1, d2");
  T("fcvtzs_xd", fcvtzs_xd(1, 2), "fcvtzs x1, d2");
  T("frintx", frintx_d(1, 2), "frintx d1, d2");
  T("frintz", frintz_d(1, 2), "frintz d1, d2");
  T("fmov_dx", fmov_dx(1, 2), "fmov d1, x2");
  T("fmov_xd", fmov_xd(1, 2), "fmov x1, d2");
  T("fmov_dd", fmov_dd(1, 2), "fmov d1, d2");
  { uint32_t buf[8]; A64 a; a.reset(buf, sizeof buf); Label l; a.cbz_label(3, l); a.nop(); a.bind(l); check("cbz_label", buf[0], "cbz w3, #8"); }
  { uint32_t buf[8]; A64 a; a.reset(buf, sizeof buf); Label l; a.bcond_label(NE, l); a.nop(); a.nop(); a.bind(l); check("bcond_label", buf[0], "b.ne #0xc"); }
  { uint32_t buf[8]; A64 a; a.reset(buf, sizeof buf); Label l; a.b_label(l); a.nop(); a.bind(l); check("b_label", buf[0], "b #8"); }
  T("ldr_q_i", ldr_q_i(1, 27, 176), "ldr q1, [x27, #0xb0]");
  T("str_q_i", str_q_i(1, 27, 176), "str q1, [x27, #0xb0]");
  T("ldr_q", ldr_q(2, 28, 9), "ldr q2, [x28, w9, uxtw]");
  T("str_q", str_q(2, 28, 9), "str q2, [x28, w9, uxtw]");
  T("fadd_4s", fadd_4s(0, 1, 2), "fadd v0.4s, v1.4s, v2.4s");
  T("fsub_4s", fsub_4s(0, 1, 2), "fsub v0.4s, v1.4s, v2.4s");
  T("fmul_4s", fmul_4s(0, 1, 2), "fmul v0.4s, v1.4s, v2.4s");
  T("fdiv_4s", fdiv_4s(0, 1, 2), "fdiv v0.4s, v1.4s, v2.4s");
  T("fmax_4s", fmax_4s(0, 1, 2), "fmax v0.4s, v1.4s, v2.4s");
  T("fmin_4s", fmin_4s(0, 1, 2), "fmin v0.4s, v1.4s, v2.4s");
  T("fsqrt_4s", fsqrt_4s(0, 1), "fsqrt v0.4s, v1.4s");
  T("and_v", and_v(0, 1, 2), "and v0.16b, v1.16b, v2.16b");
  T("bic_v", bic_v(0, 1, 2), "bic v0.16b, v1.16b, v2.16b");
  T("orr_v", orr_v(0, 1, 2), "orr v0.16b, v1.16b, v2.16b");
  T("eor_v", eor_v(0, 1, 2), "eor v0.16b, v1.16b, v2.16b");
  T("ins_s", ins_s(4, 2, 1, 3), "mov v4.s[2], v1.s[3]");
  T("dup_s", dup_s(4, 0, 1), "dup v4.4s, v0.s[1]");
  T("fadd_s", fadd_s(2, 0, 1), "fadd s2, s0, s1");
  T("fsub_s", fsub_s(2, 0, 1), "fsub s2, s0, s1");
  T("fmul_s", fmul_s(2, 0, 1), "fmul s2, s0, s1");
  T("fdiv_s", fdiv_s(2, 0, 1), "fdiv s2, s0, s1");
  T("fmax_s", fmax_s(2, 0, 1), "fmax s2, s0, s1");
  T("fmin_s", fmin_s(2, 0, 1), "fmin s2, s0, s1");
  T("fsqrt_s", fsqrt_s(2, 1), "fsqrt s2, s1");
  T("scvtf_sw", scvtf_sw(2, 10), "scvtf s2, w10");
  T("fcvtzs_ws", fcvtzs_ws(10, 1), "fcvtzs w10, s1");
  T("fmov_ws", fmov_ws(10, 0), "fmov w10, s0");
  T("fmov_sw", fmov_sw(0, 10), "fmov s0, w10");
  printf("%d/%d encodings ok\n", total - fails, total);
  return fails ? 1 : 0;
}
