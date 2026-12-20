// Minimal AArch64 instruction emitter for the x86 JIT. Emits straight into the code cache (RW while writing).
// 32-bit (W) forms are the default; X forms are marked. Register 31 means WZR/XZR (or SP where noted).
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace gta {

enum Cond : uint32_t { EQ = 0, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
inline Cond invert(Cond c) { return Cond(uint32_t(c) ^ 1); }

struct Label { int pos = -1; std::vector<int> fixups; };

class A64 {
 public:
  uint32_t* p = nullptr;       // cursor
  uint32_t* start = nullptr;
  uint32_t* limit = nullptr;

  void reset(void* at, size_t bytes) { p = start = static_cast<uint32_t*>(at); limit = p + bytes / 4; }
  uint32_t* pc() const { return p; }
  size_t size_bytes() const { return (p - start) * 4; }
  bool room(size_t words) const { return p + words < limit; }
  void emit(uint32_t w) { *p++ = w; }

  // ---- labels (relative branches inside a block) ----
  void bind(Label& l) {
    l.pos = int(p - start);
    for (int f : l.fixups) patch_branch(start + f, start + l.pos, branch_kind(start[f]));
    l.fixups.clear();
  }

  // ---- data processing: immediate ----
  void add_imm(int rd, int rn, uint32_t imm12, bool s = false, bool x = false) { emit((x ? 1u << 31 : 0) | (s ? 1u << 29 : 0) | 0x11000000 | (imm12 << 10) | (rn << 5) | rd); }
  void sub_imm(int rd, int rn, uint32_t imm12, bool s = false, bool x = false) { emit((x ? 1u << 31 : 0) | 0x40000000 | (s ? 1u << 29 : 0) | 0x11000000 | (imm12 << 10) | (rn << 5) | rd); }
  void cmp_imm(int rn, uint32_t imm12) { sub_imm(31, rn, imm12, true); }
  void cmn_imm(int rn, uint32_t imm12) { add_imm(31, rn, imm12, true); }
  void movz(int rd, uint32_t imm16, int hw = 0, bool x = false) { emit((x ? 1u << 31 : 0) | 0x52800000 | (hw << 21) | (imm16 << 5) | rd); }
  void movn(int rd, uint32_t imm16, int hw = 0, bool x = false) { emit((x ? 1u << 31 : 0) | 0x12800000 | (hw << 21) | (imm16 << 5) | rd); }
  void movk(int rd, uint32_t imm16, int hw = 0, bool x = false) { emit((x ? 1u << 31 : 0) | 0x72800000 | (hw << 21) | (imm16 << 5) | rd); }
  void mov_imm(int rd, uint32_t v) {
    if ((v >> 16) == 0) movz(rd, v);
    else if ((v >> 16) == 0xffff) movn(rd, ~v & 0xffff);
    else { movz(rd, v & 0xffff); movk(rd, v >> 16, 1); }
  }
  void mov_imm64(int rd, uint64_t v) {
    movz(rd, v & 0xffff, 0, true);
    for (int hw = 1; hw < 4; hw++) if ((v >> (16 * hw)) & 0xffff) movk(rd, (v >> (16 * hw)) & 0xffff, hw, true);
  }

  // ---- data processing: register ----
  void add_r(int rd, int rn, int rm, bool s = false, int shift = 0, int imm6 = 0, bool x = false) { emit((x ? 1u << 31 : 0) | (s ? 1u << 29 : 0) | 0x0B000000 | (shift << 22) | (rm << 16) | (imm6 << 10) | (rn << 5) | rd); }
  void sub_r(int rd, int rn, int rm, bool s = false, int shift = 0, int imm6 = 0, bool x = false) { emit((x ? 1u << 31 : 0) | 0x40000000 | (s ? 1u << 29 : 0) | 0x0B000000 | (shift << 22) | (rm << 16) | (imm6 << 10) | (rn << 5) | rd); }
  void cmp_r(int rn, int rm) { sub_r(31, rn, rm, true); }
  void cmn_r(int rn, int rm) { add_r(31, rn, rm, true); }
  void adc_r(int rd, int rn, int rm, bool s = false) { emit(0x1A000000 | (s ? 1u << 29 : 0) | (rm << 16) | (rn << 5) | rd); }
  void sbc_r(int rd, int rn, int rm, bool s = false) { emit(0x5A000000 | (s ? 1u << 29 : 0) | (rm << 16) | (rn << 5) | rd); }
  // logical (shifted register): opc 0 and, 1 orr, 2 eor, 3 ands; n inverts rm
  void logic_r(int opc, int rd, int rn, int rm, bool n = false, int shift = 0, int imm6 = 0, bool x = false) { emit((x ? 1u << 31 : 0) | (opc << 29) | 0x0A000000 | (shift << 22) | (n ? 1u << 21 : 0) | (rm << 16) | (imm6 << 10) | (rn << 5) | rd); }
  void and_r(int rd, int rn, int rm, bool s = false) { logic_r(s ? 3 : 0, rd, rn, rm); }
  void orr_r(int rd, int rn, int rm) { logic_r(1, rd, rn, rm); }
  void eor_r(int rd, int rn, int rm) { logic_r(2, rd, rn, rm); }
  void tst_r(int rn, int rm) { logic_r(3, 31, rn, rm); }
  void bic_r(int rd, int rn, int rm, bool s = false) { logic_r(s ? 3 : 0, rd, rn, rm, true); }
  void mvn_r(int rd, int rm) { logic_r(1, rd, 31, rm, true); }
  void mov_r(int rd, int rm, bool x = false) { logic_r(1, rd, 31, rm, false, 0, 0, x); }
  void neg_r(int rd, int rm, bool s = false) { sub_r(rd, 31, rm, s); }
  // logical immediate (bitmask) — returns false if not encodable
  static bool shifted_mask(uint64_t v) { if (!v) return false; uint64_t t = (v - 1) | v; return ((t + 1) & t) == 0; }
  // 32-bit logical-immediate encoding (N is always 0): result = immr << 6 | imms
  static bool encode_bitmask(uint32_t v, uint32_t* out) {
    if (v == 0 || v == 0xffffffffu) return false;
    uint64_t imm = v;
    unsigned size = 32;
    do {
      size >>= 1;
      uint64_t m = (1ull << size) - 1;
      if ((imm & m) != ((imm >> size) & m)) { size <<= 1; break; }
    } while (size > 2);
    uint64_t mask = size == 64 ? ~0ull : ((1ull << size) - 1);
    imm &= mask;
    unsigned cto, i;
    if (shifted_mask(imm)) { i = __builtin_ctzll(imm); cto = __builtin_ctzll(~(imm >> i)); }
    else {
      imm |= ~mask;
      if (!shifted_mask(~imm)) return false;
      unsigned clo = __builtin_clzll(~imm);   // leading ones of imm
      i = 64 - clo;
      cto = clo + __builtin_ctzll(~imm) - (64 - size);
    }
    uint32_t immr = (size - i) & (size - 1);
    uint64_t nimms = (~uint64_t(size - 1)) << 1;
    nimms |= (cto - 1);
    *out = (immr << 6) | uint32_t(nimms & 0x3f);
    return ((nimms >> 6) & 1) == 1;  // N must be 0 for the W form (bit 6 set means N == 0)
  }
  bool logic_imm(int opc, int rd, int rn, uint32_t v) {
    uint32_t enc;
    if (!encode_bitmask(v, &enc)) return false;
    emit((opc << 29) | 0x12000000 | (enc << 10) | (rn << 5) | rd);  // W form: N=0
    return true;
  }

  // ---- shifts / bitfield ----
  void lslv(int rd, int rn, int rm) { emit(0x1AC02000 | (rm << 16) | (rn << 5) | rd); }
  void lsrv_x(int rd, int rn, int rm) { emit(0x9AC02400 | (rm << 16) | (rn << 5) | rd); }
  void lslv_x(int rd, int rn, int rm) { emit(0x9AC02000 | (rm << 16) | (rn << 5) | rd); }
  void lsr32_x(int rd, int rn) { emit(0xD3400000 | (32 << 16) | (63 << 10) | (rn << 5) | rd); }   // rd = rn >> 32 (64-bit)
  void lsrv(int rd, int rn, int rm) { emit(0x1AC02400 | (rm << 16) | (rn << 5) | rd); }
  void asrv(int rd, int rn, int rm) { emit(0x1AC02800 | (rm << 16) | (rn << 5) | rd); }
  void rorv(int rd, int rn, int rm) { emit(0x1AC02C00 | (rm << 16) | (rn << 5) | rd); }
  void ubfm(int rd, int rn, int immr, int imms) { emit(0x53000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
  void sbfm(int rd, int rn, int immr, int imms) { emit(0x13000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
  void bfm(int rd, int rn, int immr, int imms) { emit(0x33000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
  void lsl_i(int rd, int rn, int sh) { ubfm(rd, rn, (32 - sh) & 31, 31 - sh); }
  void lsr_i(int rd, int rn, int sh) { ubfm(rd, rn, sh, 31); }
  void asr_i(int rd, int rn, int sh) { sbfm(rd, rn, sh, 31); }
  void uxtb(int rd, int rn) { ubfm(rd, rn, 0, 7); }
  void uxth(int rd, int rn) { ubfm(rd, rn, 0, 15); }
  void sxtb(int rd, int rn) { sbfm(rd, rn, 0, 7); }
  void sxth(int rd, int rn) { sbfm(rd, rn, 0, 15); }
  void ubfx(int rd, int rn, int lsb, int w) { ubfm(rd, rn, lsb, lsb + w - 1); }
  void sbfx(int rd, int rn, int lsb, int w) { sbfm(rd, rn, lsb, lsb + w - 1); }
  void bfi(int rd, int rn, int lsb, int w) { bfm(rd, rn, (32 - lsb) & 31, w - 1); }
  void extr(int rd, int rn, int rm, int lsb) { emit(0x13800000 | (rm << 16) | (lsb << 10) | (rn << 5) | rd); }
  void ror_i(int rd, int rn, int sh) { extr(rd, rn, rn, sh); }

  // ---- multiply / divide / misc ----
  void mul(int rd, int rn, int rm) { emit(0x1B007C00 | (rm << 16) | (rn << 5) | rd); }
  void madd(int rd, int rn, int rm, int ra, bool x = false) { emit((x ? 1u << 31 : 0) | 0x1B000000 | (rm << 16) | (ra << 10) | (rn << 5) | rd); }
  void msub(int rd, int rn, int rm, int ra, bool x = false) { emit((x ? 1u << 31 : 0) | 0x1B008000 | (rm << 16) | (ra << 10) | (rn << 5) | rd); }
  void lsr_x(int rd, int rn, int sh) { emit(0xD3400000 | (sh << 16) | (63 << 10) | (rn << 5) | rd); }
  void umull(int rd, int rn, int rm) { emit(0x9BA07C00 | (rm << 16) | (rn << 5) | rd); }   // X = W*W
  void smull(int rd, int rn, int rm) { emit(0x9B207C00 | (rm << 16) | (rn << 5) | rd); }
  void udiv(int rd, int rn, int rm, bool x = false) { emit((x ? 1u << 31 : 0) | 0x1AC00800 | (rm << 16) | (rn << 5) | rd); }
  void sdiv(int rd, int rn, int rm, bool x = false) { emit((x ? 1u << 31 : 0) | 0x1AC00C00 | (rm << 16) | (rn << 5) | rd); }
  void rbit(int rd, int rn) { emit(0x5AC00000 | (rn << 5) | rd); }
  void clz(int rd, int rn) { emit(0x5AC01000 | (rn << 5) | rd); }
  void rev(int rd, int rn) { emit(0x5AC00800 | (rn << 5) | rd); }
  void cnt_parity_byte(int rd, int rn, int tmp);  // rd = 1 if parity of low byte of rn is even (defined in jit.cpp helpers)
  void csel(int rd, int rn, int rm, Cond c, bool x = false) { emit((x ? 1u << 31 : 0) | 0x1A800000 | (rm << 16) | (c << 12) | (rn << 5) | rd); }
  void csinc(int rd, int rn, int rm, Cond c) { emit(0x1A800400 | (rm << 16) | (c << 12) | (rn << 5) | rd); }
  void cset(int rd, Cond c) { csinc(rd, 31, 31, invert(c)); }
  void csetm(int rd, Cond c) { emit(0x5A800000 | (31 << 16) | (invert(c) << 12) | (31 << 5) | rd); }  // csinv rd, wzr, wzr, !c
  void mrs_nzcv(int rt) { emit(0xD53B4200 | rt); }
  void msr_nzcv(int rt) { emit(0xD51B4200 | rt); }
  void cfinv() { emit(0xD500401F); }
  void mrs_fpcr(int rt) { emit(0xD53B4400 | rt); }
  void msr_fpcr(int rt) { emit(0xD51B4400 | rt); }
  void nop() { emit(0xD503201F); }
  void brk(int imm = 0) { emit(0xD4200000 | (imm << 5)); }

  // ---- loads / stores ----
  // register offset with UXTW: [xbase, wm, uxtw]; size 0=b 1=h 2=w 3=x; ld_kind: 0 store, 1 load zx, 2 load sx->x, 3 load sx->w
  void mem_rr(int size, int opc, int rt, int xbase, int wm) { emit((size << 30) | 0x38200800 | (opc << 22) | (wm << 16) | (2 << 13) | (xbase << 5) | rt); }
  void ldr_w(int rt, int xbase, int wm) { mem_rr(2, 1, rt, xbase, wm); }
  void ldrh_w(int rt, int xbase, int wm) { mem_rr(1, 1, rt, xbase, wm); }
  void ldrb_w(int rt, int xbase, int wm) { mem_rr(0, 1, rt, xbase, wm); }
  void ldrsh_w(int rt, int xbase, int wm) { mem_rr(1, 3, rt, xbase, wm); }
  void ldrsb_w(int rt, int xbase, int wm) { mem_rr(0, 3, rt, xbase, wm); }
  void str_w(int rt, int xbase, int wm) { mem_rr(2, 0, rt, xbase, wm); }
  void ldr_x(int rt, int xbase, int wm) { mem_rr(3, 1, rt, xbase, wm); }
  void str_x(int rt, int xbase, int wm) { mem_rr(3, 0, rt, xbase, wm); }
  void strh_w(int rt, int xbase, int wm) { mem_rr(1, 0, rt, xbase, wm); }
  void strb_w(int rt, int xbase, int wm) { mem_rr(0, 0, rt, xbase, wm); }
  void ldr_d(int dt, int xbase, int wm) { emit((3u << 30) | 0x3C200800 | (1 << 22) | (wm << 16) | (2 << 13) | (xbase << 5) | dt); }   // 64-bit FP load
  void ldr_s(int st, int xbase, int wm) { emit((2u << 30) | 0x3C200800 | (1 << 22) | (wm << 16) | (2 << 13) | (xbase << 5) | st); }
  void str_d(int dt, int xbase, int wm) { emit((3u << 30) | 0x3C200800 | (wm << 16) | (2 << 13) | (xbase << 5) | dt); }
  void str_s(int st, int xbase, int wm) { emit((2u << 30) | 0x3C200800 | (wm << 16) | (2 << 13) | (xbase << 5) | st); }
  // unsigned scaled immediate offset (byte offset must be a multiple of the access size)
  void ldr_imm(int size, int rt, int rn, uint32_t byte_off, bool x = false) { (void)x; emit((size << 30) | 0x39400000 | ((byte_off >> size) << 10) | (rn << 5) | rt); }
  void str_imm(int size, int rt, int rn, uint32_t byte_off) { emit((size << 30) | 0x39000000 | ((byte_off >> size) << 10) | (rn << 5) | rt); }
  void ldr_w_i(int rt, int rn, uint32_t off) { ldr_imm(2, rt, rn, off); }
  void str_w_i(int rt, int rn, uint32_t off) { str_imm(2, rt, rn, off); }
  void ldr_x_i(int rt, int rn, uint32_t off) { ldr_imm(3, rt, rn, off); }
  void str_x_i(int rt, int rn, uint32_t off) { str_imm(3, rt, rn, off); }
  void ldr_d_i(int dt, int rn, uint32_t off) { emit((3u << 30) | 0x3D400000 | ((off >> 3) << 10) | (rn << 5) | dt); }
  void str_d_i(int dt, int rn, uint32_t off) { emit((3u << 30) | 0x3D000000 | ((off >> 3) << 10) | (rn << 5) | dt); }
  void stp_w(int rt, int rt2, int rn, int byte_off) { emit(0x29000000 | (((byte_off / 4) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }   // signed offset
  void ldp_w(int rt, int rt2, int rn, int byte_off) { emit(0x29400000 | (((byte_off / 4) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void stp_x(int rt, int rt2, int rn, int byte_off) { emit(0xA9000000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void ldp_x(int rt, int rt2, int rn, int byte_off) { emit(0xA9400000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void stp_d(int rt, int rt2, int rn, int byte_off) { emit(0x6D000000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void ldp_d(int rt, int rt2, int rn, int byte_off) { emit(0x6D400000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void add_uxtw(int xd, int xn, int wm) { emit(0x8B200000 | (wm << 16) | (2 << 13) | (xn << 5) | xd); }   // xd = xn + zext(wm)
  void sxtw(int xd, int wn) { emit(0x93407C00 | (wn << 5) | xd); }
  void tbnz_to(int rt, int bit, uint32_t* target) { emit(0x37000000 | (bit << 19) | ((uint32_t(target - p) & 0x3fff) << 5) | rt); }
  void tbz_to(int rt, int bit, uint32_t* target) { emit(0x36000000 | (bit << 19) | ((uint32_t(target - p) & 0x3fff) << 5) | rt); }
  void stp_x_pre(int rt, int rt2, int rn, int byte_off) { emit(0xA9800000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void ldp_x_post(int rt, int rt2, int rn, int byte_off) { emit(0xA8C00000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void stp_d_pre(int rt, int rt2, int rn, int byte_off) { emit(0x6D800000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }
  void ldp_d_post(int rt, int rt2, int rn, int byte_off) { emit(0x6CC00000 | (((byte_off / 8) & 0x7f) << 15) | (rt2 << 10) | (rn << 5) | rt); }

  // ---- branches ----
  static int branch_kind(uint32_t w) { if ((w & 0x7c000000) == 0x14000000) return 0; if ((w & 0xff000010) == 0x54000000) return 1; return 2; }  // 0 b/bl imm26, 1 b.cond imm19, 2 cbz/cbnz imm19
  static void patch_branch(uint32_t* at, uint32_t* target, int kind) {
    int64_t d = target - at;
    if (kind == 0) *at = (*at & 0xfc000000) | (uint32_t(d) & 0x03ffffff);
    else *at = (*at & 0xff00001f) | ((uint32_t(d) & 0x7ffff) << 5);
  }
  void b_to(uint32_t* target) { emit(0x14000000 | (uint32_t(target - p) & 0x03ffffff)); }
  void bl_to(uint32_t* target) { emit(0x94000000 | (uint32_t(target - p) & 0x03ffffff)); }
  void b_label(Label& l) { if (l.pos >= 0) emit(0x14000000 | (uint32_t(l.pos - int(p - start)) & 0x03ffffff)); else { l.fixups.push_back(int(p - start)); emit(0x14000000); } }
  void bcond_label(Cond c, Label& l) { if (l.pos >= 0) emit(0x54000000 | ((uint32_t(l.pos - int(p - start)) & 0x7ffff) << 5) | c); else { l.fixups.push_back(int(p - start)); emit(0x54000000 | c); } }
  void bcond_to(Cond c, uint32_t* target) { emit(0x54000000 | ((uint32_t(target - p) & 0x7ffff) << 5) | c); }
  void cbz_label(int rt, Label& l, bool nz = false) { l.fixups.push_back(int(p - start)); emit(0x34000000 | (nz ? 1u << 24 : 0) | rt); }
  void cbz_to(int rt, uint32_t* target, bool nz = false) { emit(0x34000000 | (nz ? 1u << 24 : 0) | ((uint32_t(target - p) & 0x7ffff) << 5) | rt); }
  void br(int rn) { emit(0xD61F0000 | (rn << 5)); }
  void blr(int rn) { emit(0xD63F0000 | (rn << 5)); }
  void ret() { emit(0xD65F03C0); }

  // ---- floating point (double) ----
  void fmov_dd(int dd, int dn) { emit(0x1E604000 | (dn << 5) | dd); }
  void fadd_d(int d, int n, int m) { emit(0x1E602800 | (m << 16) | (n << 5) | d); }
  void fsub_d(int d, int n, int m) { emit(0x1E603800 | (m << 16) | (n << 5) | d); }
  void fmul_d(int d, int n, int m) { emit(0x1E600800 | (m << 16) | (n << 5) | d); }
  void fdiv_d(int d, int n, int m) { emit(0x1E601800 | (m << 16) | (n << 5) | d); }
  void fsqrt_d(int d, int n) { emit(0x1E61C000 | (n << 5) | d); }
  void fabs_d(int d, int n) { emit(0x1E60C000 | (n << 5) | d); }
  void fneg_d(int d, int n) { emit(0x1E614000 | (n << 5) | d); }
  void fcsel_d(int d, int n, int m, Cond c) { emit(0x1E600C00 | (m << 16) | (c << 12) | (n << 5) | d); }
  void fcmp_d(int n, int m) { emit(0x1E602000 | (m << 16) | (n << 5)); }
  void fcvt_sd(int d_single, int n_double) { emit(0x1E624000 | (n_double << 5) | d_single); }  // double -> single
  void fcvt_ds(int d_double, int n_single) { emit(0x1E22C000 | (n_single << 5) | d_double); }  // single -> double
  void scvtf_dw(int d, int wn) { emit(0x1E620000 | (wn << 5) | d); }
  void scvtf_dx(int d, int xn) { emit(0x9E620000 | (xn << 5) | d); }
  void fcvtzs_wd(int wd, int n) { emit(0x1E780000 | (n << 5) | wd); }
  void fcvtzs_xd(int xd, int n) { emit(0x9E780000 | (n << 5) | xd); }
  void frintx_d(int d, int n) { emit(0x1E674000 | (n << 5) | d); }  // round using FPCR mode
  void frintz_d(int d, int n) { emit(0x1E65C000 | (n << 5) | d); }
  void frintn_d(int d, int n) { emit(0x1E644000 | (n << 5) | d); }   // to nearest, ties to even
  void frintp_d(int d, int n) { emit(0x1E64C000 | (n << 5) | d); }   // toward +inf
  void frintm_d(int d, int n) { emit(0x1E654000 | (n << 5) | d); }   // toward -inf
  void add_vec(int sz, int d, int n, int m) { emit(0x4E208400 | (sz << 22) | (m << 16) | (n << 5) | d); }   // sz 0..3 = 16b / 8h / 4s / 2d
  void sub_vec(int sz, int d, int n, int m) { emit(0x6E208400 | (sz << 22) | (m << 16) | (n << 5) | d); }
  void sshll_2d(int d, int n) { emit(0x0F20A400 | (n << 5) | d); }   // 2 x int32 (low half) -> 2 x int64
  void scvtf_2d(int d, int n) { emit(0x4E61D800 | (n << 5) | d); }   // 2 x int64 -> 2 x double
  void zip1(int sz, int d, int n, int m) { emit(0x4E003800 | (sz << 22) | (m << 16) | (n << 5) | d); }   // interleave low halves; sz 0..3 = 16b / 8h / 4s / 2d
  void zip2(int sz, int d, int n, int m) { emit(0x4E007800 | (sz << 22) | (m << 16) | (n << 5) | d); }   // interleave high halves
  void cmeq_vec(int sz, int d, int n, int m) { emit(0x6E208C00 | (sz << 22) | (m << 16) | (n << 5) | d); }
  void cmgt_vec(int sz, int d, int n, int m) { emit(0x4E203400 | (sz << 22) | (m << 16) | (n << 5) | d); }   // signed >
  void ldr_s_i(int st, int rn, uint32_t off) { emit(0xBD400000 | ((off >> 2) << 10) | (rn << 5) | st); }
  void str_s_i(int st, int rn, uint32_t off) { emit(0xBD000000 | ((off >> 2) << 10) | (rn << 5) | st); }
  void scvtf_4s(int d, int n) { emit(0x4E21D800 | (n << 5) | d); }   // 4 x int32 -> 4 x float
  void fcvtl_2d(int d, int n) { emit(0x0E617800 | (n << 5) | d); }   // 2 x float (low half of n) -> 2 x double
  void fcvtn_2s(int d, int n) { emit(0x0E616800 | (n << 5) | d); }   // 2 x double -> 2 x float in the low half, upper half zeroed
  void fmov_dx(int d, int xn) { emit(0x9E670000 | (xn << 5) | d); }
  void fmov_xd(int xd, int n) { emit(0x9E660000 | (n << 5) | xd); }
  void fmov_d_imm(int d, uint32_t imm8) { emit(0x1E601000 | (imm8 << 13) | d); }
  // ---- NEON (128-bit vectors; single-precision lanes) ----
  void ldr_q_i(int qt, int rn, uint32_t off) { emit(0x3DC00000 | ((off >> 4) << 10) | (rn << 5) | qt); }
  void str_q_i(int qt, int rn, uint32_t off) { emit(0x3D800000 | ((off >> 4) << 10) | (rn << 5) | qt); }
  void ldr_q(int qt, int xbase, int wm) { emit(0x3CE00800 | (wm << 16) | (2 << 13) | (xbase << 5) | qt); }
  void str_q(int qt, int xbase, int wm) { emit(0x3CA00800 | (wm << 16) | (2 << 13) | (xbase << 5) | qt); }
  void fadd_4s(int d, int n, int m) { emit(0x4E20D400 | (m << 16) | (n << 5) | d); }
  void fsub_4s(int d, int n, int m) { emit(0x4EA0D400 | (m << 16) | (n << 5) | d); }
  void fmul_4s(int d, int n, int m) { emit(0x6E20DC00 | (m << 16) | (n << 5) | d); }
  void fdiv_4s(int d, int n, int m) { emit(0x6E20FC00 | (m << 16) | (n << 5) | d); }
  void fmax_4s(int d, int n, int m) { emit(0x4E20F400 | (m << 16) | (n << 5) | d); }
  void fmin_4s(int d, int n, int m) { emit(0x4EA0F400 | (m << 16) | (n << 5) | d); }
  void fsqrt_4s(int d, int n) { emit(0x6EA1F800 | (n << 5) | d); }
  void and_v(int d, int n, int m) { emit(0x4E201C00 | (m << 16) | (n << 5) | d); }
  void bic_v(int d, int n, int m) { emit(0x4E601C00 | (m << 16) | (n << 5) | d); }   // d = n & ~m
  void orr_v(int d, int n, int m) { emit(0x4EA01C00 | (m << 16) | (n << 5) | d); }
  void eor_v(int d, int n, int m) { emit(0x6E201C00 | (m << 16) | (n << 5) | d); }
  void mov_v(int d, int n) { orr_v(d, n, n); }
  void ins_s(int d, int di, int n, int ni) { emit(0x6E000400 | (((di << 3) | 4) << 16) | ((ni << 2) << 11) | (n << 5) | d); }   // d.s[di] = n.s[ni]
  void dup_s(int d, int n, int idx) { emit(0x4E000400 | (((idx << 3) | 4) << 16) | (n << 5) | d); }                           // d.4s = n.s[idx]
  void fadd_s(int d, int n, int m) { emit(0x1E202800 | (m << 16) | (n << 5) | d); }
  void fsub_s(int d, int n, int m) { emit(0x1E203800 | (m << 16) | (n << 5) | d); }
  void fmul_s(int d, int n, int m) { emit(0x1E200800 | (m << 16) | (n << 5) | d); }
  void fdiv_s(int d, int n, int m) { emit(0x1E201800 | (m << 16) | (n << 5) | d); }
  void fmax_s(int d, int n, int m) { emit(0x1E204800 | (m << 16) | (n << 5) | d); }
  void fmin_s(int d, int n, int m) { emit(0x1E205800 | (m << 16) | (n << 5) | d); }
  void fsqrt_s(int d, int n) { emit(0x1E21C000 | (n << 5) | d); }
  void scvtf_sw(int d, int wn) { emit(0x1E220000 | (wn << 5) | d); }
  void fcvtzs_ws(int wd, int n) { emit(0x1E380000 | (n << 5) | wd); }
  void fmov_ws(int wd, int sn) { emit(0x1E260000 | (sn << 5) | wd); }
  void fmov_sw(int sd, int wn) { emit(0x1E270000 | (wn << 5) | sd); }
};

}  // namespace gta
