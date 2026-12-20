// x86-32 -> ARM64 translator (see jit.h). One basic block per translation; direct chaining; flags live in host NZCV with the
// carry inverted (x86 CF = !C), so cmp/sub + jcc become native subs + b.cond.
#include "jit.h"
#include <unordered_map>
#include <deque>
#include <cmath>

#include <capstone/capstone.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "guest.h"

namespace gta {

uint32_t g_jit_hits[32], g_jit_hit_addr[32]; int g_jit_hit_n = 0;

bool g_x87_single = false;

// ---- Ctx layout contract with generated code ----------------------------------------------------------------
static_assert(offsetof(Ctx, r) == 0 && offsetof(Ctx, eip) == 32 && offsetof(Ctx, nzcv) == 36 && offsetof(Ctx, lastres) == 40 &&
              offsetof(Ctx, fs_base) == 44 && offsetof(Ctx, df) == 48 && offsetof(Ctx, budget) == 52 && offsetof(Ctx, exit_reason) == 56 &&
              offsetof(Ctx, base) == 64 && offsetof(Ctx, tbl) == 72 && offsetof(Ctx, st) == 80 && offsetof(Ctx, xmm) == 160, "Ctx layout");
enum : uint32_t { O_EIP = 32, O_NZCV = 36, O_LASTRES = 40, O_FS = 44, O_DF = 48, O_BUDGET = 52, O_REASON = 56, O_BASE = 64, O_TBL = 72 };

static constexpr int kTblBits = 18;   // direct-mapped eip -> code table (16 bytes/entry); 120k+ blocks collided badly at 14 bits
static constexpr int kBlockMaxInsns = 64;
static constexpr int32_t kSliceBudget = 200000;
static csh g_cs = 0;
static Jit* g_jit = nullptr;
Jit* jit_instance() { return g_jit; }

// x86 flag groups for liveness (F_A is tracked only so "all flags written" can be detected)
enum : uint8_t { F_C = 1, F_Z = 2, F_S = 4, F_O = 8, F_P = 16, F_A = 32, F_ALL = 63 };

static uint8_t flag_reads(const cs_insn* i) {
  uint64_t e = i->detail->x86.eflags; uint8_t m = 0;
  if (e & X86_EFLAGS_TEST_CF) m |= F_C;
  if (e & X86_EFLAGS_TEST_ZF) m |= F_Z;
  if (e & X86_EFLAGS_TEST_SF) m |= F_S;
  if (e & X86_EFLAGS_TEST_OF) m |= F_O;
  if (e & X86_EFLAGS_TEST_PF) m |= F_P;
  if (e & X86_EFLAGS_TEST_AF) m |= F_A;
  switch (i->id) { case X86_INS_PUSHF: case X86_INS_PUSHFD: case X86_INS_LAHF: m = F_ALL; break; default: break; }
  if (e == 0) switch (i->id) { case X86_INS_ADC: case X86_INS_SBB: case X86_INS_RCL: case X86_INS_RCR: case X86_INS_CMC: m |= F_C; break; default: break; }   // capstone omits eflags for some forms
  return m;
}
static uint8_t flag_writes(const cs_insn* i) {
  uint64_t e = i->detail->x86.eflags; uint8_t m = 0;
  if (e & (X86_EFLAGS_MODIFY_CF | X86_EFLAGS_RESET_CF | X86_EFLAGS_SET_CF | X86_EFLAGS_UNDEFINED_CF)) m |= F_C;
  if (e & (X86_EFLAGS_MODIFY_ZF | X86_EFLAGS_RESET_ZF | X86_EFLAGS_SET_ZF | X86_EFLAGS_UNDEFINED_ZF)) m |= F_Z;
  if (e & (X86_EFLAGS_MODIFY_SF | X86_EFLAGS_RESET_SF | X86_EFLAGS_SET_SF | X86_EFLAGS_UNDEFINED_SF)) m |= F_S;
  if (e & (X86_EFLAGS_MODIFY_OF | X86_EFLAGS_RESET_OF | X86_EFLAGS_SET_OF | X86_EFLAGS_UNDEFINED_OF)) m |= F_O;
  if (e & (X86_EFLAGS_MODIFY_PF | X86_EFLAGS_RESET_PF | X86_EFLAGS_SET_PF | X86_EFLAGS_UNDEFINED_PF)) m |= F_P;
  if (e & (X86_EFLAGS_MODIFY_AF | X86_EFLAGS_RESET_AF | X86_EFLAGS_SET_AF | X86_EFLAGS_UNDEFINED_AF)) m |= F_A;
  if (i->id == X86_INS_SAHF) m = F_C | F_Z | F_S | F_P | F_A;
  if (e == 0) switch (i->id) {
    case X86_INS_TEST: case X86_INS_CMP: case X86_INS_AND: case X86_INS_OR: case X86_INS_XOR: case X86_INS_ADD: case X86_INS_SUB: case X86_INS_ADC: case X86_INS_SBB: case X86_INS_NEG: m = F_ALL; break;
    case X86_INS_INC: case X86_INS_DEC: m = F_ALL & ~F_C; break;
    default: break;
  }
  if (i->id == X86_INS_POPF || i->id == X86_INS_POPFD) m = F_ALL;
  return m;
}
static bool is_jcc(unsigned id) {
  switch (id) {
    case X86_INS_JA: case X86_INS_JAE: case X86_INS_JB: case X86_INS_JBE: case X86_INS_JE: case X86_INS_JG: case X86_INS_JGE: case X86_INS_JL:
    case X86_INS_JLE: case X86_INS_JNE: case X86_INS_JNO: case X86_INS_JNP: case X86_INS_JNS: case X86_INS_JO: case X86_INS_JP: case X86_INS_JS: return true;
    default: return false;
  }
}

// ---- register descriptions ---------------------------------------------------------------------------------
struct RI { int g; int size; bool hi; };
static RI reginfo(unsigned r) {
  switch (r) {
    case X86_REG_EAX: return {0, 4, false}; case X86_REG_ECX: return {1, 4, false}; case X86_REG_EDX: return {2, 4, false}; case X86_REG_EBX: return {3, 4, false};
    case X86_REG_ESP: return {4, 4, false}; case X86_REG_EBP: return {5, 4, false}; case X86_REG_ESI: return {6, 4, false}; case X86_REG_EDI: return {7, 4, false};
    case X86_REG_AX: return {0, 2, false}; case X86_REG_CX: return {1, 2, false}; case X86_REG_DX: return {2, 2, false}; case X86_REG_BX: return {3, 2, false};
    case X86_REG_SP: return {4, 2, false}; case X86_REG_BP: return {5, 2, false}; case X86_REG_SI: return {6, 2, false}; case X86_REG_DI: return {7, 2, false};
    case X86_REG_AL: return {0, 1, false}; case X86_REG_CL: return {1, 1, false}; case X86_REG_DL: return {2, 1, false}; case X86_REG_BL: return {3, 1, false};
    case X86_REG_AH: return {0, 1, true}; case X86_REG_CH: return {1, 1, true}; case X86_REG_DH: return {2, 1, true}; case X86_REG_BH: return {3, 1, true};
    default: return {-1, 0, false};
  }
}
static inline int G(int i) { return 19 + i; }   // guest register i -> host w(19+i)
enum { ESP_G = 4 };
static constexpr int XB = 28, XCTX = 27;

// ---- Cpu register access (JIT mode) ------------------------------------------------------------------------
static uint32_t make_eflags(const Ctx& x) {
  uint32_t n = x.nzcv, ef = 0x202;
  if (n & 0x40000000) ef |= 0x40;
  if (n & 0x80000000) ef |= 0x80;
  if (!(n & 0x20000000)) ef |= 1;
  if (n & 0x10000000) ef |= 0x800;
  if (!__builtin_parity(x.lastres & 0xff)) ef |= 4;
  if (x.df) ef |= 0x400;
  return ef;
}
static void set_from_eflags(Ctx& x, uint32_t ef) {
  x.nzcv = ((ef & 0x80) ? 0x80000000u : 0) | ((ef & 0x40) ? 0x40000000u : 0) | ((ef & 1) ? 0 : 0x20000000u) | ((ef & 0x800) ? 0x10000000u : 0);
  x.lastres = (ef & 4) ? 0 : 1;
  x.df = (ef & 0x400) ? 1 : 0;
}
static int ctx_index(int r) {
  switch (r) {
    case UC_X86_REG_EAX: return 0; case UC_X86_REG_ECX: return 1; case UC_X86_REG_EDX: return 2; case UC_X86_REG_EBX: return 3;
    case UC_X86_REG_ESP: return 4; case UC_X86_REG_EBP: return 5; case UC_X86_REG_ESI: return 6; case UC_X86_REG_EDI: return 7;
    default: return -1;
  }
}
uint32_t Cpu::reg(int r) const {
  int i = ctx_index(r);
  if (i >= 0) return ctx.r[i];
  if (r == UC_X86_REG_EIP) return ctx.eip;
  if (r == UC_X86_REG_EFLAGS) return make_eflags(ctx);
  uint32_t v = 0; uc_reg_read(uc, r, &v); return v;
}
void Cpu::set_reg(int r, uint32_t v) {
  int i = ctx_index(r);
  if (i >= 0) { ctx.r[i] = v; return; }
  if (r == UC_X86_REG_EIP) { ctx.eip = v; return; }
  if (r == UC_X86_REG_EFLAGS) { set_from_eflags(ctx, v); return; }
  uc_reg_write(uc, r, &v);
}

// ---- helpers called from generated code ---------------------------------------------------------------------
extern "C" void jit_rep_movs(uint8_t* dst, const uint8_t* src, uint32_t bytes) {
  if (dst + bytes <= src || src + bytes <= dst || dst < src) { if (dst + bytes <= src || src + bytes <= dst) memcpy(dst, src, bytes); else for (uint32_t i = 0; i < bytes; i++) dst[i] = src[i]; }
  else for (uint32_t i = 0; i < bytes; i++) dst[i] = src[i];  // dst inside src range: byte-exact forward semantics
}
extern "C" void jit_rep_stos(uint8_t* dst, uint32_t value, uint32_t count, uint32_t size) {
  if (size == 1) memset(dst, int(value & 0xff), count);
  else if (size == 2) { uint16_t v = uint16_t(value); for (uint32_t i = 0; i < count; i++) memcpy(dst + 2 * i, &v, 2); }
  else { for (uint32_t i = 0; i < count; i++) memcpy(dst + 4 * i, &value, 4); }
}

extern "C" uint32_t jit_pushfd(Ctx* c) { return make_eflags(*c); }
extern "C" void jit_popfd(Ctx* c, uint32_t ef) { set_from_eflags(*c, ef); }
// repne scasb: results go to c->r (edi, ecx); c->pad0 = al | last_mem << 8
extern "C" void jit_repne_scasb(Ctx* c, uint32_t edi, uint32_t ecx, uint32_t al) {
  const uint8_t* m = reinterpret_cast<const uint8_t*>(c->base); uint32_t last = 0;
  while (ecx) { last = m[edi++]; ecx--; if (last == (al & 0xff)) break; }
  c->r[7] = edi; c->r[1] = ecx; c->pad0 = (al & 0xff) | (last << 8);
}
// repe cmpsb: c->pad0 = [esi] | [edi] << 8
extern "C" void jit_repe_cmpsb(Ctx* c, uint32_t esi, uint32_t edi, uint32_t ecx) {
  const uint8_t* m = reinterpret_cast<const uint8_t*>(c->base); uint32_t x = 0, y = 0;
  while (ecx) { x = m[esi++]; y = m[edi++]; ecx--; if (x != y) break; }
  c->r[6] = esi; c->r[7] = edi; c->r[1] = ecx; c->pad0 = x | (y << 8);
}


// ---- SSE/SSE2 operations run on the host over Ctx.xmm (much cheaper than a Unicorn round trip) -------------------------------
struct SseInsn { uint16_t id; uint8_t dk, sk, d, s, imm, msz; uint32_t addr; uint64_t hits; char name[12]; };   // addr/hits/name: profiling (which host-run SSE instructions are hot)
static std::deque<SseInsn> g_sse_pool;   // kinds: 0 none, 1 xmm, 2 memory, 3 general register, 4 immediate
union XV { uint8_t b[16]; int8_t sb[16]; uint16_t w[8]; int16_t sw[8]; uint32_t d[4]; int32_t sd[4]; uint64_t q[2]; float f[4]; double df[2]; };
static uint8_t sse_mem_size(unsigned id) {
  switch (id) {
    case X86_INS_MOVQ: case X86_INS_MOVSD: case X86_INS_ADDSD: case X86_INS_SUBSD: case X86_INS_MULSD: case X86_INS_DIVSD: case X86_INS_MINSD: case X86_INS_MAXSD: case X86_INS_SQRTSD:
    case X86_INS_ROUNDSD: case X86_INS_CVTSD2SS: case X86_INS_CVTTSD2SI: case X86_INS_CVTSD2SI: case X86_INS_MOVLPS: case X86_INS_MOVHPS: case X86_INS_MOVLPD: case X86_INS_MOVHPD: case X86_INS_CVTPS2PD: case X86_INS_CVTDQ2PD: case X86_INS_CMPSD:
      return 8;
    case X86_INS_MOVD: case X86_INS_CVTSS2SD: case X86_INS_CVTSI2SD: case X86_INS_ROUNDSS: return 4;
    default: return 16;
  }
}
extern "C" uint32_t jit_sse2(Ctx* c, const SseInsn* s, uint32_t arg) {
  const_cast<SseInsn*>(s)->hits++;
  uint8_t* m = reinterpret_cast<uint8_t*>(c->base) + arg;
  XV* dst = s->dk == 1 ? reinterpret_cast<XV*>(c->xmm[s->d]) : nullptr;
  XV src{}; uint32_t gsrc = arg;
  if (s->sk == 1) memcpy(&src, c->xmm[s->s], 16);
  else if (s->sk == 2) memcpy(&src, m, s->msz);
  XV d{}; if (dst) memcpy(&d, dst, 16);
  uint32_t imm = s->imm, ret = 0;
  auto each_b = [&](auto f) { for (int i = 0; i < 16; i++) d.b[i] = f(d.b[i], src.b[i], i); };
  auto each_w = [&](auto f) { for (int i = 0; i < 8; i++) d.w[i] = f(d.w[i], src.w[i], i); };
  auto each_d = [&](auto f) { for (int i = 0; i < 4; i++) d.d[i] = f(d.d[i], src.d[i], i); };
  auto each_q = [&](auto f) { for (int i = 0; i < 2; i++) d.q[i] = f(d.q[i], src.q[i], i); };
  auto cnt = [&]() -> uint64_t { return s->sk == 4 ? imm : src.q[0]; };
  switch (s->id) {
    case X86_INS_MOVQ:
      if (s->dk == 2) { memcpy(m, c->xmm[s->s], 8); return 0; }
      d.q[0] = src.q[0]; d.q[1] = 0; break;
    case X86_INS_MOVSD:
      if (s->dk == 2) { memcpy(m, c->xmm[s->s], 8); return 0; }
      d.q[0] = src.q[0]; if (s->sk == 2) d.q[1] = 0; break;
    case X86_INS_MOVLPS: case X86_INS_MOVLPD: if (s->dk == 2) { memcpy(m, c->xmm[s->s], 8); return 0; } d.q[0] = src.q[0]; break;
    case X86_INS_MOVHPS: case X86_INS_MOVHPD: if (s->dk == 2) { memcpy(m, c->xmm[s->s] + 8, 8); return 0; } d.q[1] = src.q[0]; break;
    case X86_INS_MOVD:
      if (s->dk == 3) return reinterpret_cast<XV*>(c->xmm[s->s])->d[0];
      d.q[0] = s->sk == 3 ? gsrc : src.d[0]; d.q[1] = 0; if (s->sk == 2) d.q[0] = src.d[0]; break;
    case X86_INS_PADDB: each_b([](uint8_t a, uint8_t b, int) { return uint8_t(a + b); }); break;
    case X86_INS_PADDW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t(a + b); }); break;
    case X86_INS_PADDD: each_d([](uint32_t a, uint32_t b, int) { return a + b; }); break;
    case X86_INS_PADDQ: each_q([](uint64_t a, uint64_t b, int) { return a + b; }); break;
    case X86_INS_PSUBB: each_b([](uint8_t a, uint8_t b, int) { return uint8_t(a - b); }); break;
    case X86_INS_PSUBW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t(a - b); }); break;
    case X86_INS_PSUBD: each_d([](uint32_t a, uint32_t b, int) { return a - b; }); break;
    case X86_INS_PSUBQ: each_q([](uint64_t a, uint64_t b, int) { return a - b; }); break;
    case X86_INS_PCMPEQB: each_b([](uint8_t a, uint8_t b, int) { return uint8_t(a == b ? 0xff : 0); }); break;
    case X86_INS_PCMPEQW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t(a == b ? 0xffff : 0); }); break;
    case X86_INS_PCMPEQD: each_d([](uint32_t a, uint32_t b, int) { return a == b ? 0xffffffffu : 0u; }); break;
    case X86_INS_PCMPGTB: each_b([](uint8_t a, uint8_t b, int) { return uint8_t(int8_t(a) > int8_t(b) ? 0xff : 0); }); break;
    case X86_INS_PCMPGTW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t(int16_t(a) > int16_t(b) ? 0xffff : 0); }); break;
    case X86_INS_PCMPGTD: each_d([](uint32_t a, uint32_t b, int) { return int32_t(a) > int32_t(b) ? 0xffffffffu : 0u; }); break;
    case X86_INS_PMINUB: each_b([](uint8_t a, uint8_t b, int) { return std::min(a, b); }); break;
    case X86_INS_PMAXUB: each_b([](uint8_t a, uint8_t b, int) { return std::max(a, b); }); break;
    case X86_INS_PSLLW: { uint64_t n = cnt(); for (int i = 0; i < 8; i++) d.w[i] = n > 15 ? 0 : uint16_t(d.w[i] << n); break; }
    case X86_INS_PSLLD: { uint64_t n = cnt(); for (int i = 0; i < 4; i++) d.d[i] = n > 31 ? 0 : d.d[i] << n; break; }
    case X86_INS_PSLLQ: { uint64_t n = cnt(); for (int i = 0; i < 2; i++) d.q[i] = n > 63 ? 0 : d.q[i] << n; break; }
    case X86_INS_PSRLW: { uint64_t n = cnt(); for (int i = 0; i < 8; i++) d.w[i] = n > 15 ? 0 : uint16_t(d.w[i] >> n); break; }
    case X86_INS_PSRLD: { uint64_t n = cnt(); for (int i = 0; i < 4; i++) d.d[i] = n > 31 ? 0 : d.d[i] >> n; break; }
    case X86_INS_PSRLQ: { uint64_t n = cnt(); for (int i = 0; i < 2; i++) d.q[i] = n > 63 ? 0 : d.q[i] >> n; break; }
    case X86_INS_PSRAW: { uint64_t n = std::min<uint64_t>(cnt(), 15); for (int i = 0; i < 8; i++) d.sw[i] = int16_t(d.sw[i] >> n); break; }
    case X86_INS_PSRAD: { uint64_t n = std::min<uint64_t>(cnt(), 31); for (int i = 0; i < 4; i++) d.sd[i] = d.sd[i] >> n; break; }
    case X86_INS_PSLLDQ: { XV t{}; uint32_t n = imm > 16 ? 16 : imm; for (uint32_t i = n; i < 16; i++) t.b[i] = d.b[i - n]; d = t; break; }
    case X86_INS_PSRLDQ: { XV t{}; uint32_t n = imm > 16 ? 16 : imm; for (uint32_t i = 0; i + n < 16; i++) t.b[i] = d.b[i + n]; d = t; break; }
    case X86_INS_PUNPCKLBW: { XV t; for (int i = 0; i < 8; i++) { t.b[2 * i] = d.b[i]; t.b[2 * i + 1] = src.b[i]; } d = t; break; }
    case X86_INS_PUNPCKHBW: { XV t; for (int i = 0; i < 8; i++) { t.b[2 * i] = d.b[8 + i]; t.b[2 * i + 1] = src.b[8 + i]; } d = t; break; }
    case X86_INS_PUNPCKLWD: { XV t; for (int i = 0; i < 4; i++) { t.w[2 * i] = d.w[i]; t.w[2 * i + 1] = src.w[i]; } d = t; break; }
    case X86_INS_PUNPCKHWD: { XV t; for (int i = 0; i < 4; i++) { t.w[2 * i] = d.w[4 + i]; t.w[2 * i + 1] = src.w[4 + i]; } d = t; break; }
    case X86_INS_PUNPCKLDQ: { XV t; t.d[0] = d.d[0]; t.d[1] = src.d[0]; t.d[2] = d.d[1]; t.d[3] = src.d[1]; d = t; break; }
    case X86_INS_PUNPCKHDQ: { XV t; t.d[0] = d.d[2]; t.d[1] = src.d[2]; t.d[2] = d.d[3]; t.d[3] = src.d[3]; d = t; break; }
    case X86_INS_PUNPCKLQDQ: case X86_INS_UNPCKLPD: d.q[1] = src.q[0]; break;
    case X86_INS_PUNPCKHQDQ: case X86_INS_UNPCKHPD: d.q[0] = d.q[1]; d.q[1] = src.q[1]; break;
    case X86_INS_PSHUFD: { XV t; for (int i = 0; i < 4; i++) t.d[i] = src.d[(imm >> (2 * i)) & 3]; d = t; break; }
    case X86_INS_PSHUFLW: { XV t = src; for (int i = 0; i < 4; i++) t.w[i] = src.w[(imm >> (2 * i)) & 3]; d = t; break; }
    case X86_INS_PSHUFHW: { XV t = src; for (int i = 0; i < 4; i++) t.w[4 + i] = src.w[4 + ((imm >> (2 * i)) & 3)]; d = t; break; }
    case X86_INS_SHUFPD: { XV t; t.q[0] = d.q[imm & 1]; t.q[1] = src.q[(imm >> 1) & 1]; d = t; break; }
    case X86_INS_PMOVMSKB: { XV x; memcpy(&x, c->xmm[s->s], 16); uint32_t r = 0; for (int i = 0; i < 16; i++) r |= uint32_t(x.b[i] >> 7) << i; return r; }
    case X86_INS_MOVMSKPS: { XV x; memcpy(&x, c->xmm[s->s], 16); uint32_t r = 0; for (int i = 0; i < 4; i++) r |= (x.d[i] >> 31) << i; return r; }
    case X86_INS_MOVMSKPD: { XV x; memcpy(&x, c->xmm[s->s], 16); return uint32_t((x.q[0] >> 63) | ((x.q[1] >> 63) << 1)); }
    case X86_INS_PEXTRW: { XV x; memcpy(&x, c->xmm[s->s], 16); return x.w[imm & 7]; }
    case X86_INS_PINSRW: d.w[imm & 7] = uint16_t(s->sk == 3 ? gsrc : src.w[0]); break;
    case X86_INS_PMULLW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t(int16_t(a) * int16_t(b)); }); break;
    case X86_INS_PMULHW: each_w([](uint16_t a, uint16_t b, int) { return uint16_t((int32_t(int16_t(a)) * int16_t(b)) >> 16); }); break;
    case X86_INS_PMULUDQ: { XV t; t.q[0] = uint64_t(d.d[0]) * src.d[0]; t.q[1] = uint64_t(d.d[2]) * src.d[2]; d = t; break; }
    case X86_INS_PACKUSWB: { XV t; for (int i = 0; i < 8; i++) { int v = d.sw[i]; t.b[i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); v = src.sw[i]; t.b[8 + i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); } d = t; break; }
    case X86_INS_PACKSSWB: { XV t; for (int i = 0; i < 8; i++) { int v = d.sw[i]; t.sb[i] = int8_t(v < -128 ? -128 : v > 127 ? 127 : v); v = src.sw[i]; t.sb[8 + i] = int8_t(v < -128 ? -128 : v > 127 ? 127 : v); } d = t; break; }
    case X86_INS_PACKSSDW: { XV t; for (int i = 0; i < 4; i++) { int64_t v = d.sd[i]; t.sw[i] = int16_t(v < -32768 ? -32768 : v > 32767 ? 32767 : v); v = src.sd[i]; t.sw[4 + i] = int16_t(v < -32768 ? -32768 : v > 32767 ? 32767 : v); } d = t; break; }
    case X86_INS_ADDSD: d.df[0] += src.df[0]; break;
    case X86_INS_SUBSD: d.df[0] -= src.df[0]; break;
    case X86_INS_MULSD: d.df[0] *= src.df[0]; break;
    case X86_INS_DIVSD: d.df[0] /= src.df[0]; break;
    case X86_INS_MINSD: d.df[0] = d.df[0] < src.df[0] ? d.df[0] : src.df[0]; break;
    case X86_INS_MAXSD: d.df[0] = d.df[0] > src.df[0] ? d.df[0] : src.df[0]; break;
    case X86_INS_SQRTSD: d.df[0] = sqrt(src.df[0]); break;
    case X86_INS_ADDPD: for (int i = 0; i < 2; i++) d.df[i] += src.df[i]; break;
    case X86_INS_SUBPD: for (int i = 0; i < 2; i++) d.df[i] -= src.df[i]; break;
    case X86_INS_MULPD: for (int i = 0; i < 2; i++) d.df[i] *= src.df[i]; break;
    case X86_INS_DIVPD: for (int i = 0; i < 2; i++) d.df[i] /= src.df[i]; break;
    case X86_INS_CMPSD: {
      double a = d.df[0], b = src.df[0]; bool r;
      switch (imm & 7) { case 0: r = a == b; break; case 1: r = a < b; break; case 2: r = a <= b; break; case 3: r = a != a || b != b; break; case 4: r = !(a == b); break; case 5: r = !(a < b); break; case 6: r = !(a <= b); break; default: r = a == a && b == b; }
      d.q[0] = r ? ~0ull : 0; break;
    }
    case X86_INS_CVTSI2SD: d.df[0] = double(int32_t(s->sk == 3 ? gsrc : src.sd[0])); break;
    case X86_INS_CVTTSD2SI: { double v = src.df[0]; return (v >= -2147483648.0 && v < 2147483648.0) ? uint32_t(int32_t(v)) : 0x80000000u; }
    case X86_INS_CVTSD2SI: { double v = nearbyint(src.df[0]); return (v >= -2147483648.0 && v < 2147483648.0) ? uint32_t(int32_t(v)) : 0x80000000u; }
    case X86_INS_CVTSD2SS: d.f[0] = float(src.df[0]); break;
    case X86_INS_ROUNDSD: { double v = src.df[0]; unsigned m = (imm & 4) ? 0 : (imm & 3); d.df[0] = m == 0 ? nearbyint(v) : m == 1 ? floor(v) : m == 2 ? ceil(v) : trunc(v); break; }   // SSE4.1; bit 2 = use MXCSR (always nearest-even here)
    case X86_INS_ROUNDSS: { float v = src.f[0]; unsigned m = (imm & 4) ? 0 : (imm & 3); d.f[0] = m == 0 ? nearbyintf(v) : m == 1 ? floorf(v) : m == 2 ? ceilf(v) : truncf(v); break; }
    case X86_INS_CVTSS2SD: d.df[0] = double(src.f[0]); break;
    case X86_INS_CVTDQ2PS: for (int i = 0; i < 4; i++) d.f[i] = float(src.sd[i]); break;
    case X86_INS_CVTDQ2PD: { XV t; t.df[0] = double(src.sd[0]); t.df[1] = double(src.sd[1]); d = t; break; }
    case 0x1001: case 0x1002: case 0x1003: case 0x1004: {   // cmpss/cmpsd/cmpps/cmppd, predicate in imm
      auto pred = [&](auto x, auto y) -> bool {
        switch (imm & 7) { case 0: return x == y; case 1: return x < y; case 2: return x <= y; case 3: return x != x || y != y; case 4: return !(x == y); case 5: return !(x < y); case 6: return !(x <= y); default: return x == x && y == y; }
      };
      if (s->id == 0x1001) d.d[0] = pred(d.f[0], src.f[0]) ? ~0u : 0u;
      else if (s->id == 0x1002) d.q[0] = pred(d.df[0], src.df[0]) ? ~0ull : 0ull;
      else if (s->id == 0x1003) for (int i = 0; i < 4; i++) d.d[i] = pred(d.f[i], src.f[i]) ? ~0u : 0u;
      else for (int i = 0; i < 2; i++) d.q[i] = pred(d.df[i], src.df[i]) ? ~0ull : 0ull;
      break;
    }
    case X86_INS_CVTTPD2DQ: case X86_INS_CVTPD2DQ: {
      XV t{}; for (int i = 0; i < 2; i++) { double v = s->id == X86_INS_CVTPD2DQ ? nearbyint(src.df[i]) : src.df[i]; t.sd[i] = (v >= -2147483648.0 && v < 2147483648.0) ? int32_t(v) : INT32_MIN; }
      d = t; break;
    }
    case X86_INS_CVTPS2PD: { XV t; t.df[0] = double(src.f[0]); t.df[1] = double(src.f[1]); d = t; break; }
    case X86_INS_CVTPD2PS: { XV t{}; t.f[0] = float(src.df[0]); t.f[1] = float(src.df[1]); d = t; break; }
    case X86_INS_CVTTPS2DQ: for (int i = 0; i < 4; i++) { float v = src.f[i]; d.sd[i] = (v >= -2147483648.f && v < 2147483648.f) ? int32_t(v) : INT32_MIN; } break;
    case X86_INS_CVTPS2DQ: for (int i = 0; i < 4; i++) { float v = nearbyintf(src.f[i]); d.sd[i] = (v >= -2147483648.f && v < 2147483648.f) ? int32_t(v) : INT32_MIN; } break;
    default: break;
  }
  if (dst) memcpy(dst, &d, 16);
  return ret;
}
extern "C" uint32_t jit_lahf_flags(Ctx* c) { return make_eflags(*c); }
extern "C" double jit_fsin(double x) { return sin(x); }
extern "C" double jit_fyl2x(double y, double x) { return y * log2(x); }
extern "C" double jit_f2xm1(double x) { return exp2(x) - 1.0; }
extern "C" double jit_fscale(double x, double y) { return ldexp(x, int(trunc(y))); }
extern "C" double jit_ftan(double x) { return tan(x); }
extern "C" double jit_fcos(double x) { return cos(x); }
// fxam: classify st0 into C3/C2/C0 (+C1 = sign). x87 values are held as doubles, so a double subnormal is still a normal extended number.
extern "C" void jit_fxam(Ctx* c) {
  double v = c->st[(c->ftop >> 3) & 7];
  uint16_t bits = std::signbit(v) ? 0x200 : 0;
  if (std::isnan(v)) bits |= 0x100; else if (std::isinf(v)) bits |= 0x500; else if (v == 0) bits |= 0x4000; else bits |= 0x400;
  c->fsw = uint16_t((c->fsw & ~0x4700) | bits);
}
// fprem (truncating) / fprem1 (IEEE): complete reduction in one step (C2 = 0), quotient bits in C0/C3/C1
extern "C" void jit_fprem(Ctx* c, uint32_t ieee) {
  int t = (c->ftop >> 3) & 7; double a = c->st[t], b = c->st[(t + 1) & 7], r; uint32_t q = 0;
  if (b == 0 || std::isinf(a) || std::isnan(a) || std::isnan(b)) r = std::nan("");
  else if (std::isinf(b)) r = a;
  else { r = ieee ? remainder(a, b) : fmod(a, b); q = uint32_t(uint64_t(fabs(nearbyint((a - r) / b)))); }
  c->st[t] = r;
  c->fsw = uint16_t((c->fsw & ~0x4700) | ((q & 4) ? 0x100 : 0) | ((q & 2) ? 0x4000 : 0) | ((q & 1) ? 0x200 : 0));
}
extern "C" double jit_fatan2(double y, double x) { return atan2(y, x); }

// x87 extended <-> double (only used when syncing with Unicorn for instructions that are interpreted)
static void to_f80(double v, uint8_t* f80) {
  uint64_t bits; memcpy(&bits, &v, 8);
  uint64_t frac = bits & 0xfffffffffffffull, mant = 0; int e = int((bits >> 52) & 0x7ff);
  uint16_t exp80 = uint16_t((bits >> 63) << 15);
  if (e == 0x7ff) { exp80 |= 0x7fff; mant = (1ull << 63) | (frac << 11); }
  else if (e) { exp80 |= uint16_t(e - 1023 + 16383); mant = (1ull << 63) | (frac << 11); }
  memcpy(f80, &mant, 8); memcpy(f80 + 8, &exp80, 2);
}
static double from_f80(const uint8_t* f80) {
  uint64_t mant; uint16_t se; memcpy(&mant, f80, 8); memcpy(&se, f80 + 8, 2);
  int e = se & 0x7fff; uint64_t sign = uint64_t(se >> 15) << 63;
  uint64_t bits;
  if (e == 0) bits = sign;
  else if (e == 0x7fff) bits = sign | (0x7ffull << 52) | ((mant & 0x7fffffffffffffffull) >> 11);
  else { int de = e - 16383 + 1023; if (de >= 0x7ff) bits = sign | (0x7ffull << 52); else if (de <= 0) bits = sign; else bits = sign | (uint64_t(de) << 52) | ((mant & 0x7fffffffffffffffull) >> 11); }
  double d; memcpy(&d, &bits, 8); return d;
}

extern "C" double jit_fld80(const uint8_t* p) { return from_f80(p); }
extern "C" void jit_fst80(double v, uint8_t* p) { to_f80(v, p); }

static bool no_trans(char c) { static const char* e = getenv("GTA_JIT_NO_TRANS"); return e && strchr(e, c); }

// ---- translator ----------------------------------------------------------------------------------------------
struct Tail { Label entry; uint32_t target; bool backward; };

struct Tr {
  Jit& j;
  A64 a;
  const cs_insn* ins = nullptr;
  size_t n = 0, cur = 0;
  std::vector<uint8_t> live;   // flags live after instruction i
  uint32_t start = 0;
  std::vector<Tail*> tails;
  std::vector<uint32_t*> unresolved;  // patchable `b stub` instruction addresses by tail (filled in emit_tails)
  int cur_ea = -1;
  uint32_t block_end = 0;
  bool force_all_flags = false;       // check mode: keep every flag exact

  Tr(Jit& jit) : j(jit) {}

  // ---------- emit helpers ----------
  void imm(int rd, uint32_t v) { a.mov_imm(rd, v); }
  uint8_t live_after() const { return force_all_flags ? uint8_t(F_ALL) : live[cur]; }
  bool live_flag(uint8_t f) const { return (live_after() & f) != 0; }

  // load a 64-bit-safe constant helper address and call it
  void call_host(const void* fn) {   // guest flags (host NZCV) survive the call: the callee clobbers them
    a.mrs_nzcv(16); a.str_w_i(16, XCTX, O_NZCV);
    a.mov_imm64(16, reinterpret_cast<uint64_t>(fn)); a.blr(16);
    a.ldr_w_i(16, XCTX, O_NZCV); a.msr_nzcv(16);
  }

  void goto_dispatch_eip_reg(int w) {  // indirect jump to guest address in w (not w16/w17)
    Label miss;
    a.ldr_w_i(16, XCTX, O_BUDGET); a.sub_imm(16, 16, 1); a.str_w_i(16, XCTX, O_BUDGET);
    // tbnz w16,#31 -> miss
    size_t tb = a.p - a.start; a.emit(0x37000000 | (31 << 19) | 16);  // patched below
    a.logic_imm(0, 10, w, (1u << kTblBits) - 1);
    a.lsl_i(10, 10, 4);
    a.ldr_x_i(11, XCTX, O_TBL);
    a.add_r(10, 10, 11, false, 0, 0, true);
    a.ldr_w_i(11, 10, 0);
    a.eor_r(11, 11, w);
    a.cbz_label(11, miss, true);          // entry eip != target -> miss
    a.ldr_x_i(11, 10, 8);
    a.br(11);
    a.bind(miss);
    size_t mp = a.p - a.start;
    a.str_w_i(w, XCTX, O_EIP);
    a.b_to(j.exit_stub_);
    // patch the tbnz to jump to the miss stub (at index mp)
    a.start[tb] = 0x37000000 | (31 << 19) | ((uint32_t(int(mp) - int(tb)) & 0x3fff) << 5) | 16;
  }

  // exits to guest code: returns a label to branch to (resolved in emit_tails)
  Label* exit_to(uint32_t target, uint32_t from_addr) {
    Tail* t = new Tail; t->target = target; t->backward = target <= from_addr;
    tails.push_back(t);
    return &t->entry;
  }
  // Unconditional exit to guest code, emitted in place (every jump_to ends a block path, so nothing falls through the stub): saves the extra
  // hop through an out-of-line tail on the fall-through edge of conditional branches.
  void jump_to(uint32_t target, uint32_t from_addr) { Tail t{Label(), target, target <= from_addr}; emit_exit(&t); }

  void emit_tails() {
    for (Tail* t : tails) {
      a.bind(t->entry);
      emit_exit(t);
      delete t;
    }
    tails.clear();
  }
  void emit_exit(Tail* t) {
    {
      Block* tb = nullptr;
      bool thunk = t->target >= kThunkBase && t->target < kThunkBase + kThunkSize;
      if (!thunk) { auto it = j.blocks_.find(t->target); if (it != j.blocks_.end()) tb = it->second; }
      Label stub;
      if (t->backward && !thunk) {  // time-slice accounting on loop back-edges
        a.ldr_w_i(16, XCTX, O_BUDGET); a.sub_imm(16, 16, 1); a.str_w_i(16, XCTX, O_BUDGET);
        size_t tbpos = a.p - a.start; a.emit(0);
        if (tb) a.b_to(tb->code); else { j.pending_[t->target].push_back(a.p); a.emit(0x14000001); }  // initially falls into the stub that follows
        size_t sp = a.p - a.start;
        a.start[tbpos] = 0x37000000 | (31 << 19) | ((uint32_t(int(sp) - int(tbpos)) & 0x3fff) << 5) | 16;
        emit_unresolved_stub(t->target);
      } else if (thunk) {
        emit_unresolved_stub(t->target);
      } else if (tb) {
        a.b_to(tb->code);
      } else {
        uint32_t* site = a.p; a.emit(0);  // b stub (patched right below)
        j.pending_[t->target].push_back(site);
        uint32_t* st = a.p;
        emit_unresolved_stub(t->target);
        *site = 0x14000000 | (uint32_t(st - site) & 0x03ffffff);
      }
    }
  }
  void emit_unresolved_stub(uint32_t target) {
    imm(16, target); a.str_w_i(16, XCTX, O_EIP); a.b_to(j.exit_stub_);
  }

  // exit to the dispatcher asking Unicorn to interpret the instruction at `addr`
  void emit_fallback_exit(uint32_t addr) {
    imm(16, addr); a.str_w_i(16, XCTX, O_EIP);
    a.movz(16, 1); a.str_w_i(16, XCTX, O_REASON);
    a.b_to(j.exit_stub_);
  }

  // ---------- operand helpers ----------
  static uint32_t size_mask(int sz) { return sz == 1 ? 0xffu : sz == 2 ? 0xffffu : 0xffffffffu; }

  // add a signed displacement: dst = src + disp
  void add_disp(int dst, int src, int64_t disp) {
    int32_t d = int32_t(disp);
    if (d == 0) { if (dst != src) a.mov_r(dst, src); }
    else if (d > 0 && d < 4096) a.add_imm(dst, src, d);
    else if (d < 0 && d > -4096) a.sub_imm(dst, src, -d);
    else { imm(17, uint32_t(d)); a.add_r(dst, src, 17); }
  }
  // effective address -> returns the host register holding it (guest reg itself when [reg]); `dst` is the scratch used otherwise
  int ea(const cs_x86_op& o, int dst = 9) {
    const x86_op_mem& m = o.mem;
    bool fs = m.segment == X86_REG_FS;
    int base = -1, idx = -1;
    if (m.base != X86_REG_INVALID) { RI r = reginfo(m.base); base = r.g; }
    if (m.index != X86_REG_INVALID) { RI r = reginfo(m.index); idx = r.g; }
    int res;
    if (base >= 0 && idx < 0 && m.disp == 0 && !fs) return G(base);
    if (base >= 0 && idx >= 0) {
      int sh = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
      a.add_r(dst, G(base), G(idx), false, 0, sh);
      add_disp(dst, dst, m.disp); res = dst;
    } else if (base >= 0) { add_disp(dst, G(base), m.disp); res = dst; }
    else if (idx >= 0) {
      int sh = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
      if (sh) a.lsl_i(dst, G(idx), sh); else a.mov_r(dst, G(idx));
      add_disp(dst, dst, m.disp); res = dst;
    } else { imm(dst, uint32_t(m.disp)); res = dst; }
    if (fs) { a.ldr_w_i(17, XCTX, O_FS); a.add_r(dst, res, 17); res = dst; }
    return res;
  }
  void mem_ld(int sz, int rt, int eareg) { if (sz == 4) a.ldr_w(rt, XB, eareg); else if (sz == 2) a.ldrh_w(rt, XB, eareg); else a.ldrb_w(rt, XB, eareg); }
  void mem_st(int sz, int rt, int eareg) { if (sz == 4) a.str_w(rt, XB, eareg); else if (sz == 2) a.strh_w(rt, XB, eareg); else a.strb_w(rt, XB, eareg); }

  // value of operand, zero-extended, in a host register (guest register itself for 32-bit regs; do not modify)
  int ld(const cs_x86_op& o, int tmp) {
    if (o.type == X86_OP_REG) {
      RI r = reginfo(o.reg);
      if (r.size == 4) return G(r.g);
      if (r.size == 2) { a.uxth(tmp, G(r.g)); return tmp; }
      if (r.hi) a.ubfx(tmp, G(r.g), 8, 8); else a.uxtb(tmp, G(r.g));
      return tmp;
    }
    if (o.type == X86_OP_IMM) { imm(tmp, uint32_t(o.imm) & size_mask(o.size)); return tmp; }
    int e = ea(o); cur_ea = e;
    mem_ld(o.size, tmp, e);
    return tmp;
  }
  void write_reg(const RI& r, int val) {
    if (r.size == 4) { if (val != G(r.g)) a.mov_r(G(r.g), val); }
    else if (r.size == 2) a.bfi(G(r.g), val, 0, 16);
    else if (r.hi) a.bfi(G(r.g), val, 8, 8);
    else a.bfi(G(r.g), val, 0, 8);
  }
  void st(const cs_x86_op& o, int val) {
    if (o.type == X86_OP_REG) { write_reg(reginfo(o.reg), val); return; }
    int e = cur_ea >= 0 ? cur_ea : ea(o);
    mem_st(o.size, val, e);
  }
  bool supported_op(const cs_x86_op& o) {
    if (o.type == X86_OP_REG) return reginfo(o.reg).g >= 0;
    if (o.type == X86_OP_MEM) {
      if (o.mem.segment != X86_REG_INVALID && o.mem.segment != X86_REG_FS && o.mem.segment != X86_REG_DS && o.mem.segment != X86_REG_SS && o.mem.segment != X86_REG_ES) return false;
      if (o.mem.base != X86_REG_INVALID && reginfo(o.mem.base).size != 4) return false;
      if (o.mem.index != X86_REG_INVALID && reginfo(o.mem.index).size != 4) return false;
      return true;
    }
    return o.type == X86_OP_IMM;
  }
  void keep_lastres(int res_reg) { if (live_flag(F_P)) a.str_w_i(res_reg, XCTX, O_LASTRES); }

  // ---------- flag-producing ALU ----------
  enum AluOp { ADD, SUB, ADC, SBB, AND, OR, XOR, CMP, TEST };

  bool alu(AluOp op, const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    if (in->detail->x86.op_count != 2) return false;
    if (!supported_op(o[0]) || !supported_op(o[1])) return false;
    int sz = o[0].size;
    if (sz != 1 && sz != 2 && sz != 4) return false;
    if ((op == ADC || op == SBB) && sz != 4 && live_after() != 0) return false;
    bool writes = op != CMP && op != TEST;
    int S, D;
    bool imm_src = o[1].type == X86_OP_IMM;
    uint32_t iv = imm_src ? (uint32_t(o[1].imm) & size_mask(sz)) : 0;
    // 8/16-bit register operands are used as they are (the shifts below drop the upper bits), saving the zero-extension.
    auto raw_small = [&](const cs_x86_op& op) { RI r = reginfo(op.reg); return sz != 4 && op.type == X86_OP_REG && !r.hi && r.size == sz; };
    if (!imm_src) S = raw_small(o[1]) ? G(reginfo(o[1].reg).g) : ld(o[1], 11);
    else S = -1;
    D = raw_small(o[0]) ? G(reginfo(o[0].reg).g) : ld(o[0], 10);
    int res;
    if (sz == 4) {
      res = (o[0].type == X86_OP_REG) ? D : 10;   // destination register (guest reg or loaded temp)
      int rd = writes ? res : (live_flag(F_P) ? 12 : 31);
      bool cf_needs_fix = false;
      switch (op) {
        case ADD:
          if (imm_src && iv < 4096) a.add_imm(rd, D, iv, true);
          else if (imm_src && int32_t(iv) < 0 && int32_t(iv) > -4096) a.sub_imm(rd, D, -int32_t(iv), true);
          else { if (imm_src) { imm(11, iv); S = 11; } a.add_r(rd, D, S, true); }
          cf_needs_fix = true; break;
        case SUB: case CMP:
          if (imm_src && iv < 4096) a.sub_imm(rd, D, iv, true);
          else if (imm_src && int32_t(iv) < 0 && int32_t(iv) > -4096) a.add_imm(rd, D, -int32_t(iv), true);
          else { if (imm_src) { imm(11, iv); S = 11; } a.sub_r(rd, D, S, true); }
          break;
        case ADC:
          if (imm_src) { imm(11, iv); S = 11; }
          a.cfinv(); a.adc_r(rd, D, S, true); cf_needs_fix = true; break;
        case SBB:
          if (imm_src) { imm(11, iv); S = 11; }
          a.sbc_r(rd, D, S, true); break;
        case AND: case TEST: {
          if (imm_src) { if (!a.logic_imm(3, rd, D, iv)) { imm(11, iv); a.and_r(rd, D, 11, true); } }
          else a.and_r(rd, D, S, true);
          cf_needs_fix = true; break;   // logic ops leave C=0 but x86 CF=0 means C must be 1
        }
        case OR: case XOR: {
          int opc = op == OR ? 1 : 2;
          if (imm_src) { if (!a.logic_imm(opc, rd == 31 ? 12 : rd, D, iv)) { imm(11, iv); a.logic_r(opc, rd == 31 ? 12 : rd, D, 11); } }
          else a.logic_r(opc, rd == 31 ? 12 : rd, D, S);
          a.and_r(31, rd == 31 ? 12 : rd, rd == 31 ? 12 : rd, true);   // tst result
          cf_needs_fix = true; break;
        }
      }
      if (cf_needs_fix && (op == ADD || op == ADC)) { if (live_flag(F_C)) a.cfinv(); }
      else if (cf_needs_fix) { if (live_flag(F_C)) a.cfinv(); }   // logic: C 0 -> 1
      if (op == ADD || op == ADC || op == SUB || op == SBB || op == CMP || op == AND || op == TEST || op == OR || op == XOR) keep_lastres(writes ? res : (rd == 31 ? 12 : rd));
      if (writes && o[0].type == X86_OP_MEM) st(o[0], res);
      return true;
    }
    // 8/16-bit: operate on the value shifted to the top of a 32-bit register so NZCV come out right
    if (op == ADC || op == SBB) {   // flags dead: plain arithmetic with CF (= !C) folded in
      if (imm_src) { imm(13, iv); S = 13; }
      a.cset(14, LO);
      if (op == ADC) a.add_r(12, D, S); else a.sub_r(12, D, S);
      if (op == ADC) a.add_r(12, 12, 14); else a.sub_r(12, 12, 14);
      st(o[0], 12);
      return true;
    }
    int sh = sz == 1 ? 24 : 16;
    a.lsl_i(12, D, sh);
    // Register source: fold the shift into the ALU op (shifted-register form) unless the parity result below needs it materialised.
    const bool fold = !imm_src && !live_flag(F_P);
    if (imm_src) imm(13, iv << sh); else if (!fold) a.lsl_i(13, S, sh);
    const int s2 = fold ? S : 13, s2sh = fold ? sh : 0;
    int rd = 12;
    switch (op) {
      case ADD: a.add_r(rd, 12, s2, true, 0, s2sh); if (live_flag(F_C)) a.cfinv(); break;
      case SUB: a.sub_r(rd, 12, s2, true, 0, s2sh); break;
      case CMP: a.sub_r(31, 12, s2, true, 0, s2sh); break;
      case AND: a.logic_r(3, rd, 12, s2, false, 0, s2sh); if (live_flag(F_C)) a.cfinv(); break;
      case TEST: a.logic_r(3, 31, 12, s2, false, 0, s2sh); if (live_flag(F_C)) a.cfinv(); break;
      case OR: a.logic_r(1, rd, 12, s2, false, 0, s2sh); a.and_r(31, rd, rd, true); if (live_flag(F_C)) a.cfinv(); break;
      case XOR: a.logic_r(2, rd, 12, s2, false, 0, s2sh); a.and_r(31, rd, rd, true); if (live_flag(F_C)) a.cfinv(); break;
      default: return false;
    }
    if (live_flag(F_P) && op != CMP && op != TEST) { a.lsr_i(14, rd, sh); a.str_w_i(14, XCTX, O_LASTRES); }
    else if (live_flag(F_P)) { if (op == CMP) a.sub_r(14, 12, 13); else a.and_r(14, 12, 13); a.lsr_i(14, 14, sh); a.str_w_i(14, XCTX, O_LASTRES); }  // result for parity
    if (writes) { a.lsr_i(12, rd, sh); st(o[0], 12); }
    return true;
  }

  // inc/dec/neg/not
  bool unary(unsigned id, const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    if (in->detail->x86.op_count != 1 || !supported_op(o[0])) return false;
    int sz = o[0].size;
    if (sz != 1 && sz != 2 && sz != 4) return false;
    int D = ld(o[0], 10);
    if (id == X86_INS_NOT) {
      int r = (o[0].type == X86_OP_REG && sz == 4) ? D : 10;
      if (sz == 4) { a.mvn_r(r, D); }
      else { a.mvn_r(10, D); }
      st(o[0], r);
      return true;
    }
    bool keep_cf = id != X86_INS_NEG && live_flag(F_C);
    int rd;
    if (sz == 4) {
      rd = (o[0].type == X86_OP_REG) ? D : 10;
      if (keep_cf) a.mrs_nzcv(14);
      if (id == X86_INS_INC) a.add_imm(rd, D, 1, true);
      else if (id == X86_INS_DEC) a.sub_imm(rd, D, 1, true);
      else a.neg_r(rd, D, true);
      if (keep_cf) { a.mrs_nzcv(15); a.ubfx(16, 14, 29, 1); a.bfi(15, 16, 29, 1); a.msr_nzcv(15); }
      keep_lastres(rd);
      if (o[0].type == X86_OP_MEM) st(o[0], rd);
      return true;
    }
    int sh = sz == 1 ? 24 : 16;
    a.lsl_i(12, D, sh);
    if (keep_cf) a.mrs_nzcv(14);
    if (id == X86_INS_INC) { imm(13, 1u << sh); a.add_r(12, 12, 13, true); }
    else if (id == X86_INS_DEC) { imm(13, 1u << sh); a.sub_r(12, 12, 13, true); }
    else a.neg_r(12, 12, true);
    if (keep_cf) { a.mrs_nzcv(15); a.ubfx(16, 14, 29, 1); a.bfi(15, 16, 29, 1); a.msr_nzcv(15); }
    a.lsr_i(12, 12, sh);
    keep_lastres(12);
    st(o[0], 12);
    return true;
  }

  // Jcc/SETcc/CMOVcc condition from the mnemonic suffix. Returns false for parity conditions (handled by fallback).
  static bool cc_from(const char* mn, Cond* out) {
    const char* s = mn;
    if (!strncmp(s, "cmov", 4)) s += 4; else if (!strncmp(s, "set", 3)) s += 3; else if (s[0] == 'j') s += 1; else return false;
    struct E { const char* n; Cond c; };
    static const E t[] = {{"o", VS}, {"no", VC}, {"b", LO}, {"c", LO}, {"ae", HS}, {"nc", HS}, {"e", EQ}, {"z", EQ}, {"ne", NE}, {"nz", NE}, {"be", LS}, {"a", HI},
                          {"s", MI}, {"ns", PL}, {"l", LT}, {"ge", GE}, {"le", LE}, {"g", GT}};
    for (auto& e : t) if (!strcmp(s, e.n)) { *out = e.c; return true; }
    return false;
  }

  // ---------- x87 (native, IEEE double: the game runs the FPU at 53-bit precision) ----------
  bool fp_block = false;   // w7 holds TOP*8 for the whole block
  enum : uint32_t { O_FTOP = 144, O_FCW = 148, O_FSW = 150 };
  void fp_slot(int i) {    // x17 = ctx + physical slot of ST(i) (the +80 st[] displacement is applied by the load/store)
    if (i == 0) a.add_uxtw(17, XCTX, 7);
    else { a.add_imm(16, 7, 8 * i); a.logic_imm(0, 16, 16, 63); a.add_uxtw(17, XCTX, 16); }
  }
  void fp_ld(int d, int i) { fp_slot(i); a.ldr_d_i(d, 17, 80); }
  void fp_st(int d, int i) { fp_slot(i); a.str_d_i(d, 17, 80); }
  void fp_push() { a.sub_imm(7, 7, 8); a.logic_imm(0, 7, 7, 63); a.str_w_i(7, XCTX, O_FTOP); }
  void fp_pop() { a.add_imm(7, 7, 8); a.logic_imm(0, 7, 7, 63); a.str_w_i(7, XCTX, O_FTOP); }
  void fp_reload_top() { a.ldr_w_i(7, XCTX, O_FTOP); }
  // kind: 0 add, 1 mul, 4 a-b, 5 b-a, 6 a/b, 7 b/a
  void fp_arith(int kind, int d, int x, int y) {
    struct R { Tr& t; int d; ~R() { if (g_x87_single) { t.a.fcvt_sd(d, d); t.a.fcvt_ds(d, d); } } } round{*this, d};   // 24-bit precision control
    switch (kind) {
      case 0: a.fadd_d(d, x, y); break; case 1: a.fmul_d(d, x, y); break;
      case 4: a.fsub_d(d, x, y); break; case 5: a.fsub_d(d, y, x); break;
      case 6: a.fdiv_d(d, x, y); break; default: a.fdiv_d(d, y, x); break;
    }
  }
  void fp_set_rounding(int wreg) {   // x87 RC (bits 11:10 of the control word in wreg) -> FPCR.RMode (bits 23:22), swapping bit order
    a.ubfx(16, wreg, 10, 2);
    a.logic_imm(0, 17, 16, 1); a.lsl_i(17, 17, 1); a.lsr_i(16, 16, 1); a.orr_r(16, 16, 17);
    a.lsl_i(16, 16, 22); a.msr_fpcr(16);
  }
  // compare d0 with d1 into the x87 condition bits of FSW (C0 bit 8, C2 bit 10, C3 bit 14); EFLAGS are preserved
  void fp_compare_fsw() {
    bool keep = live_after() != 0;
    if (keep) a.mrs_nzcv(15);
    a.fcmp_d(0, 1);
    a.movz(17, 0x0100); a.csel(16, 17, 31, MI);
    a.movz(17, 0x4000); a.csel(16, 17, 16, EQ);
    a.movz(17, 0x4500); a.csel(16, 17, 16, VS);
    if (keep) a.msr_nzcv(15);
    a.str_imm(1, 16, XCTX, O_FSW);
  }
  // fcomi family: compare d0 with d1 straight into EFLAGS (ZF/PF/CF; OF/SF cleared)
  void fp_compare_eflags() {
    a.fcmp_d(0, 1);
    if (live_flag(F_P)) { a.cset(17, VC); a.str_w_i(17, XCTX, O_LASTRES); }   // lastres=1 -> PF=0 (ordered), 0 -> PF=1 (unordered)
    a.movz(16, 0x2000, 1); a.movz(17, 0x6000, 1); a.csel(16, 17, 16, EQ);
    a.csel(16, 31, 16, MI);
    a.movz(17, 0x4000, 1); a.csel(16, 17, 16, VS);
    a.msr_nzcv(16);
  }
  void fp_const(int d, double v) { uint64_t b; memcpy(&b, &v, 8); a.mov_imm64(16, b); a.fmov_dx(d, 16); }

  static bool is_x87_opcode(const cs_insn* in, uint8_t* op, uint8_t* modrm) {
    const uint8_t* b = in->bytes; size_t k = 0;
    while (k < in->size && (b[k] == 0x66 || b[k] == 0x67 || b[k] == 0xf0 || b[k] == 0xf2 || b[k] == 0xf3 || b[k] == 0x2e || b[k] == 0x36 || b[k] == 0x3e || b[k] == 0x26 || b[k] == 0x64 || b[k] == 0x65)) k++;
    if (k >= in->size) return false;
    *op = b[k]; *modrm = k + 1 < in->size ? b[k + 1] : 0;
    return (*op >= 0xd8 && *op <= 0xdf) || *op == 0x9b;
  }

  bool fpu(const cs_insn* in) {
    uint8_t op, mr;
    if (!is_x87_opcode(in, &op, &mr)) return false;
    if (op == 0x9b) return true;   // fwait
    int mod = mr >> 6, ext = (mr >> 3) & 7, rm = mr & 7;
    bool mem = mod != 3;
    const cs_x86_op* o = in->detail->x86.operands;
    int e = 9;
    if (mem) { if (in->detail->x86.op_count < 1 || o[0].type != X86_OP_MEM || !supported_op(o[0])) return false; e = ea(o[0]); }
    auto cmp_pop = [&](int pops) { for (int i = 0; i < pops; i++) fp_pop(); };
    switch (op) {
      case 0xd8: case 0xdc: {
        if (mem) {
          if (op == 0xd8) { a.ldr_s(0, XB, e); a.fcvt_ds(0, 0); } else a.ldr_d(0, XB, e);
          fp_ld(1, 0);
          if (ext == 2 || ext == 3) { a.fmov_dd(2, 0); a.fmov_dd(0, 1); a.fmov_dd(1, 2); fp_compare_fsw(); if (ext == 3) cmp_pop(1); return true; }
          fp_arith(ext, 1, 1, 0); fp_st(1, 0); return true;
        }
        if (op == 0xd8) {
          fp_ld(0, 0); fp_ld(1, rm);
          if (ext == 2 || ext == 3) { fp_compare_fsw(); if (ext == 3) cmp_pop(1); return true; }
          fp_arith(ext, 0, 0, 1); fp_st(0, 0); return true;
        }
        if (ext == 2 || ext == 3) return false;
        { static const int map[8] = {0, 1, 0, 0, 5, 4, 7, 6};
          fp_ld(0, rm); fp_ld(1, 0);      // a = st(i), b = st0
          fp_arith(map[ext], 0, 0, 1); fp_st(0, rm); }
        return true;
      }
      case 0xd9: {
        if (mem) {
          switch (ext) {
            case 0: a.ldr_s(0, XB, e); a.fcvt_ds(0, 0); fp_push(); fp_st(0, 0); return true;
            case 2: case 3: fp_ld(0, 0); a.fcvt_sd(0, 0); a.str_s(0, XB, e); if (ext == 3) fp_pop(); return true;
            case 5: a.ldrh_w(10, XB, e); a.str_imm(1, 10, XCTX, O_FCW); fp_set_rounding(10); return true;
            case 7: a.ldr_imm(1, 10, XCTX, O_FCW); a.strh_w(10, XB, e); return true;
            default: return false;
          }
        }
        if (mr >= 0xc0 && mr <= 0xc7) { fp_ld(0, rm); fp_push(); fp_st(0, 0); return true; }
        if (mr >= 0xc8 && mr <= 0xcf) { fp_ld(0, 0); fp_ld(1, rm); fp_st(1, 0); fp_st(0, rm); return true; }
        switch (mr) {
          case 0xd0: return true;
          case 0xe0: fp_ld(0, 0); a.fneg_d(0, 0); fp_st(0, 0); return true;
          case 0xe1: fp_ld(0, 0); a.fabs_d(0, 0); fp_st(0, 0); return true;
          case 0xe4: fp_ld(0, 0); a.fmov_dx(1, 31); fp_compare_fsw(); return true;
          case 0xe8: fp_const(0, 1.0); fp_push(); fp_st(0, 0); return true;
          case 0xee: a.fmov_dx(0, 31); fp_push(); fp_st(0, 0); return true;
          case 0xeb: fp_const(0, 3.14159265358979323846); fp_push(); fp_st(0, 0); return true;
          case 0xea: fp_const(0, 1.44269504088896340736); fp_push(); fp_st(0, 0); return true;
          case 0xe9: fp_const(0, 3.32192809488736234787); fp_push(); fp_st(0, 0); return true;
          case 0xec: fp_const(0, 0.30102999566398119521); fp_push(); fp_st(0, 0); return true;
          case 0xed: fp_const(0, 0.69314718055994530942); fp_push(); fp_st(0, 0); return true;
          case 0xfa: fp_ld(0, 0); a.fsqrt_d(0, 0); if (g_x87_single) { a.fcvt_sd(0, 0); a.fcvt_ds(0, 0); } fp_st(0, 0); return true;
          case 0xfc: fp_ld(0, 0); a.frintx_d(0, 0); fp_st(0, 0); return true;
          case 0xfe: fp_ld(0, 0); call_host(reinterpret_cast<const void*>(&jit_fsin)); fp_reload_top(); fp_st(0, 0); return true;
          case 0xff: fp_ld(0, 0); call_host(reinterpret_cast<const void*>(&jit_fcos)); fp_reload_top(); fp_st(0, 0); return true;
          case 0xf3: fp_ld(0, 1); fp_ld(1, 0); call_host(reinterpret_cast<const void*>(&jit_fatan2)); fp_reload_top(); fp_pop(); fp_st(0, 0); return true;
          case 0xf1: if (no_trans('y')) return false; fp_ld(0, 1); fp_ld(1, 0); call_host(reinterpret_cast<const void*>(&jit_fyl2x)); fp_reload_top(); fp_pop(); fp_st(0, 0); return true;
          case 0xf0: if (no_trans('x')) return false; fp_ld(0, 0); call_host(reinterpret_cast<const void*>(&jit_f2xm1)); fp_reload_top(); fp_st(0, 0); return true;
          case 0xfd: if (no_trans('s')) return false; fp_ld(0, 0); fp_ld(1, 1); call_host(reinterpret_cast<const void*>(&jit_fscale)); fp_reload_top(); fp_st(0, 0); return true;
          case 0xf2: if (no_trans('t')) return false; fp_ld(0, 0); call_host(reinterpret_cast<const void*>(&jit_ftan)); fp_reload_top(); fp_st(0, 0); fp_const(0, 1.0); fp_push(); fp_st(0, 0); return true;
          case 0xfb: fp_ld(0, 0); call_host(reinterpret_cast<const void*>(&jit_fcos)); fp_reload_top(); fp_push(); fp_st(0, 0); fp_ld(0, 1); call_host(reinterpret_cast<const void*>(&jit_fsin)); fp_reload_top(); fp_st(0, 1); return true;   // fsincos: st0 = cos, st1 = sin
          case 0xe5: a.mov_r(0, XCTX, true); call_host(reinterpret_cast<const void*>(&jit_fxam)); return true;
          case 0xf5: case 0xf8: a.mov_r(0, XCTX, true); a.mov_imm(1, mr == 0xf5); call_host(reinterpret_cast<const void*>(&jit_fprem)); return true;
          case 0xf6: a.sub_imm(7, 7, 8); a.logic_imm(0, 7, 7, 63); a.str_w_i(7, XCTX, O_FTOP); return true;
          case 0xf7: fp_pop(); return true;
          default: return false;
        }
      }
      case 0xda: case 0xde: {
        if (mem) {
          if (op == 0xda) a.ldr_w(10, XB, e); else a.ldrsh_w(10, XB, e);
          a.scvtf_dw(0, 10);
          fp_ld(1, 0);
          if (ext == 2 || ext == 3) { a.fmov_dd(2, 0); a.fmov_dd(0, 1); a.fmov_dd(1, 2); fp_compare_fsw(); if (ext == 3) cmp_pop(1); return true; }
          fp_arith(ext, 1, 1, 0); fp_st(1, 0); return true;
        }
        if (op == 0xda && mr >= 0xc0 && mr <= 0xdf && ext <= 2) {   // fcmovb/e/be (da), fcmovnb/ne/nbe (db is handled below): st0 = st(i) when the condition holds
          static const Cond dacc[3] = {LO, EQ, LS};
          fp_ld(0, 0); fp_ld(1, rm); a.fcsel_d(0, 1, 0, dacc[ext]); fp_st(0, 0); return true;
        }
        if (op == 0xda) {
          if (mr == 0xe9) { fp_ld(0, 0); fp_ld(1, 1); fp_compare_fsw(); cmp_pop(2); return true; }   // fucompp
          return false;
        }
        if (mr == 0xd9) { fp_ld(0, 0); fp_ld(1, 1); fp_compare_fsw(); cmp_pop(2); return true; }       // fcompp
        if (ext == 2 || ext == 3) return false;
        { static const int map[8] = {0, 1, 0, 0, 5, 4, 7, 6};
          fp_ld(0, rm); fp_ld(1, 0);
          fp_arith(map[ext], 0, 0, 1); fp_st(0, rm); fp_pop(); }
        return true;
      }
      case 0xdb: {
        if (mem) {
          switch (ext) {
            case 0: a.ldr_w(10, XB, e); a.scvtf_dw(0, 10); fp_push(); fp_st(0, 0); return true;
            case 2: case 3: fp_ld(0, 0); a.frintx_d(0, 0); a.fcvtzs_wd(10, 0); a.str_w(10, XB, e); if (ext == 3) fp_pop(); return true;
            case 5: a.add_uxtw(0, XB, e); call_host(reinterpret_cast<const void*>(&jit_fld80)); fp_reload_top(); fp_push(); fp_st(0, 0); return true;
            case 7: fp_ld(0, 0); a.add_uxtw(0, XB, e); call_host(reinterpret_cast<const void*>(&jit_fst80)); fp_reload_top(); fp_pop(); return true;
            default: return false;
          }
        }
        if (mr >= 0xc0 && mr <= 0xdf && ext <= 2) {   // fcmovnb/ne/nbe
          static const Cond dbcc[3] = {HS, NE, HI};
          fp_ld(0, 0); fp_ld(1, rm); a.fcsel_d(0, 1, 0, dbcc[ext]); fp_st(0, 0); return true;
        }
        if ((mr >= 0xe8 && mr <= 0xef) || (mr >= 0xf0 && mr <= 0xf7)) { fp_ld(0, 0); fp_ld(1, rm); fp_compare_eflags(); return true; }   // fucomi / fcomi
        return false;
      }
      case 0xdd: {
        if (mem) {
          switch (ext) {
            case 0: a.ldr_d(0, XB, e); fp_push(); fp_st(0, 0); return true;
            case 2: case 3: fp_ld(0, 0); a.str_d(0, XB, e); if (ext == 3) fp_pop(); return true;
            default: return false;
          }
        }
        if (mr >= 0xd0 && mr <= 0xd7) { fp_ld(0, 0); fp_st(0, rm); return true; }
        if (mr >= 0xd8 && mr <= 0xdf) { fp_ld(0, 0); fp_st(0, rm); fp_pop(); return true; }
        if (mr >= 0xe0 && mr <= 0xe7) { fp_ld(0, 0); fp_ld(1, rm); fp_compare_fsw(); return true; }
        if (mr >= 0xe8 && mr <= 0xef) { fp_ld(0, 0); fp_ld(1, rm); fp_compare_fsw(); fp_pop(); return true; }
        if (mr >= 0xc0 && mr <= 0xc7) return true;   // ffree: tags are not tracked
        return false;
      }
      case 0xdf: {
        if (mem) {
          switch (ext) {
            case 0: a.ldrsh_w(10, XB, e); a.scvtf_dw(0, 10); fp_push(); fp_st(0, 0); return true;
            case 5: a.ldr_x(10, XB, e); a.scvtf_dx(0, 10); fp_push(); fp_st(0, 0); return true;
            case 2: case 3: fp_ld(0, 0); a.frintx_d(0, 0); a.fcvtzs_wd(10, 0); a.strh_w(10, XB, e); if (ext == 3) fp_pop(); return true;
            case 7: fp_ld(0, 0); a.frintx_d(0, 0); a.fcvtzs_xd(10, 0); a.str_x(10, XB, e); fp_pop(); return true;
            default: return false;
          }
        }
        if (mr == 0xe0) {   // fnstsw ax
          a.ldr_imm(1, 16, XCTX, O_FSW); a.lsr_i(17, 7, 3); a.lsl_i(17, 17, 11); a.orr_r(16, 16, 17); a.bfi(G(0), 16, 0, 16);
          return true;
        }
        if ((mr >= 0xe8 && mr <= 0xef) || (mr >= 0xf0 && mr <= 0xf7)) { fp_ld(0, 0); fp_ld(1, rm); fp_compare_eflags(); fp_pop(); return true; }   // fucomip / fcomip
        return false;
      }
      default: return false;
    }
  }

  // parity-flag jumps: PF = even parity of the low byte of the last flag-setting result (ctx.lastres)
  void parity_jump(bool jump_if_pf_set, Label& target) {
    a.ldr_w_i(16, XCTX, O_LASTRES);
    a.logic_imm(0, 16, 16, 0xff);
    a.logic_r(2, 16, 16, 16, false, 1, 4);
    a.logic_r(2, 16, 16, 16, false, 1, 2);
    a.logic_r(2, 16, 16, 16, false, 1, 1);
    a.logic_imm(0, 16, 16, 1);                  // 1 = odd parity (PF clear)
    a.cbz_label(16, target, !jump_if_pf_set);   // PF set <=> bit 0 clear
  }

  // ---------- main per-instruction translation: returns false when the instruction must be interpreted ----------
  bool translate_one(const cs_insn* in, bool* ends_block) {
    const cs_detail* d = in->detail;
    const cs_x86_op* o = d->x86.operands;
    int nops = d->x86.op_count;
    cur_ea = -1;
    if (d->x86.prefix[3] != 0) return false;            // address-size override
    uint32_t next = uint32_t(in->address + in->size);
    { uint8_t xop, xmr; if (is_x87_opcode(in, &xop, &xmr)) return fpu(in); }
    switch (in->id) {
      case X86_INS_NOP: return true;
      case X86_INS_XADD: {   // single host thread, guest threads only switch at API calls: atomic = plain
        if (nops != 2 || o[0].type != X86_OP_MEM || o[1].type != X86_OP_REG || !supported_op(o[0]) || o[0].size != 4 || reginfo(o[1].reg).size != 4 || live_after() != 0) return false;
        int S = G(reginfo(o[1].reg).g);
        int t = ld(o[0], 10); if (t != 10) a.mov_r(10, t);
        a.add_r(12, 10, S);
        st(o[0], 12);
        a.mov_r(S, 10);
        return true;
      }
      case X86_INS_SHRX: case X86_INS_SHLX: case X86_INS_SARX: {   // BMI2: dst = src shift (count & 31), no flags
        if (nops != 3 || o[0].type != X86_OP_REG || o[2].type != X86_OP_REG || reginfo(o[0].reg).size != 4 || reginfo(o[2].reg).size != 4 || !supported_op(o[1]) || o[1].size != 4) return false;
        int sv = ld(o[1], 10), cr = G(reginfo(o[2].reg).g), dr = G(reginfo(o[0].reg).g);
        if (in->id == X86_INS_SHRX) a.lsrv(dr, sv, cr); else if (in->id == X86_INS_SHLX) a.lslv(dr, sv, cr); else a.asrv(dr, sv, cr);
        return true;
      }
      case X86_INS_STC: { a.mrs_nzcv(16); a.logic_imm(0, 16, 16, ~0x20000000u); a.msr_nzcv(16); return true; }   // CF=1 -> C=0
      case X86_INS_CLC: { a.mrs_nzcv(16); a.mov_imm(17, 0x20000000u); a.orr_r(16, 16, 17); a.msr_nzcv(16); return true; }
      case X86_INS_CMC: a.cfinv(); return true;
      case X86_INS_MOV: {
        if (nops != 2 || !supported_op(o[0]) || !supported_op(o[1])) return false;
        int sz = o[0].size;
        if (o[0].type == X86_OP_REG && sz == 4) {
          int dr = G(reginfo(o[0].reg).g);
          if (o[1].type == X86_OP_IMM) imm(dr, uint32_t(o[1].imm));
          else if (o[1].type == X86_OP_REG) { if (G(reginfo(o[1].reg).g) != dr) a.mov_r(dr, G(reginfo(o[1].reg).g)); }
          else { int e = ea(o[1]); a.ldr_w(dr, XB, e); }
          return true;
        }
        int v = ld(o[1], 10);
        st(o[0], v);
        return true;
      }
      case X86_INS_MOVZX: case X86_INS_MOVSX: {
        if (nops != 2 || !supported_op(o[0]) || !supported_op(o[1]) || o[0].type != X86_OP_REG) return false;
        bool sx = in->id == X86_INS_MOVSX;
        int ssz = o[1].size;
        RI dr = reginfo(o[0].reg);
        int v;
        if (o[1].type == X86_OP_MEM) {
          int e = ea(o[1]);
          if (ssz == 1) { if (sx) a.ldrsb_w(10, XB, e); else a.ldrb_w(10, XB, e); }
          else { if (sx) a.ldrsh_w(10, XB, e); else a.ldrh_w(10, XB, e); }
          v = 10;
        } else {
          v = ld(o[1], 10);
          if (sx) { if (ssz == 1) a.sxtb(10, v); else a.sxth(10, v); v = 10; }
        }
        write_reg(dr, v);
        return true;
      }
      case X86_INS_LEA: {
        if (nops != 2 || o[0].type != X86_OP_REG || o[1].type != X86_OP_MEM) return false;
        cs_x86_op m = o[1]; m.mem.segment = X86_REG_INVALID;   // lea never applies a segment (`lea esi, cs:[esi]` is the compilers' padding nop)
        if (!supported_op(m)) return false;
        RI dr = reginfo(o[0].reg);
        if (dr.size != 4) return false;
        int e = ea(m, G(dr.g));
        if (e != G(dr.g)) a.mov_r(G(dr.g), e);
        return true;
      }
      case X86_INS_PUSH: {
        if (nops != 1 || !supported_op(o[0]) || o[0].size != 4) return false;
        if (o[0].type == X86_OP_REG && reginfo(o[0].reg).g == ESP_G) { a.mov_r(10, G(ESP_G)); a.sub_imm(G(ESP_G), G(ESP_G), 4); a.str_w(10, XB, G(ESP_G)); return true; }
        int v = ld(o[0], 10);
        a.sub_imm(G(ESP_G), G(ESP_G), 4);
        a.str_w(v, XB, G(ESP_G));
        return true;
      }
      case X86_INS_POP: {
        if (nops != 1 || !supported_op(o[0]) || o[0].size != 4) return false;
        a.ldr_w(10, XB, G(ESP_G));
        a.add_imm(G(ESP_G), G(ESP_G), 4);
        st(o[0], 10);
        return true;
      }
      case X86_INS_LEAVE: a.mov_r(G(ESP_G), G(5)); a.ldr_w(G(5), XB, G(ESP_G)); a.add_imm(G(ESP_G), G(ESP_G), 4); return true;
      case X86_INS_ADD: return alu(ADD, in);
      case X86_INS_SUB: return alu(SUB, in);
      case X86_INS_ADC: return alu(ADC, in);
      case X86_INS_SBB: return alu(SBB, in);
      case X86_INS_AND: return alu(AND, in);
      case X86_INS_OR: return alu(OR, in);
      case X86_INS_XOR: {
        // xor r,r with dead flags is just a zero
        if (nops == 2 && o[0].type == X86_OP_REG && o[1].type == X86_OP_REG && o[0].reg == o[1].reg && reginfo(o[0].reg).size == 4 && live_after() == 0) { imm(G(reginfo(o[0].reg).g), 0); return true; }
        return alu(XOR, in);
      }
      case X86_INS_CMP: return alu(CMP, in);
      case X86_INS_TEST: return alu(TEST, in);
      case X86_INS_INC: case X86_INS_DEC: case X86_INS_NEG: case X86_INS_NOT: return unary(in->id, in);
      case X86_INS_CDQ: a.asr_i(G(2), G(0), 31); return true;
      case X86_INS_CWDE: a.sxth(G(0), G(0)); return true;
      case X86_INS_CBW: a.sxtb(10, G(0)); a.bfi(G(0), 10, 0, 16); return true;
      case X86_INS_BSWAP: if (nops == 1 && o[0].type == X86_OP_REG && reginfo(o[0].reg).size == 4) { a.rev(G(reginfo(o[0].reg).g), G(reginfo(o[0].reg).g)); return true; } return false;
      case X86_INS_XCHG: {
        if (nops != 2 || !supported_op(o[0]) || !supported_op(o[1])) return false;
        if (o[0].type == X86_OP_MEM && o[1].type == X86_OP_MEM) return false;
        const cs_x86_op& r = o[0].type == X86_OP_REG ? o[0] : o[1];
        const cs_x86_op& m = o[0].type == X86_OP_REG ? o[1] : o[0];
        if (m.type == X86_OP_REG) {   // reg,reg
          int sz = r.size;
          RI x = reginfo(r.reg), y = reginfo(m.reg);
          if (sz != 4) { int vx = ld(r, 10), vy = ld(m, 11); write_reg(x, vy); write_reg(y, vx); return true; }
          if (x.g == y.g) return true;
          a.mov_r(10, G(x.g)); a.mov_r(G(x.g), G(y.g)); a.mov_r(G(y.g), 10);
          return true;
        }
        int e = ea(m, 9);
        if (e != 9) { a.mov_r(9, e); e = 9; }
        cur_ea = e;
        int sz = m.size;
        mem_ld(sz, 10, e);
        int rv = ld(r, 11);
        mem_st(sz, rv, e);
        write_reg(reginfo(r.reg), 10);
        return true;
      }
      case X86_INS_SHL: case X86_INS_SAL: case X86_INS_SHR: case X86_INS_SAR: case X86_INS_ROL: case X86_INS_ROR: return shift(in);
      case X86_INS_SHLD: case X86_INS_SHRD: return shld(in);
      case X86_INS_IMUL: return imul(in);
      case X86_INS_MUL: return mul1(in, false);
      case X86_INS_DIV: return div1(in, false);
      case X86_INS_IDIV: return div1(in, true);
      case X86_INS_CLD: a.str_w_i(31, XCTX, O_DF); return true;
      case X86_INS_JMP: {
        if (nops != 1) return false;
        if (o[0].type == X86_OP_IMM) { jump_to(uint32_t(o[0].imm), uint32_t(in->address)); *ends_block = true; return true; }
        if (!supported_op(o[0]) || o[0].size != 4) return false;
        int v = ld(o[0], 9);
        if (v != 9) a.mov_r(9, v);
        goto_dispatch_eip_reg(9);
        *ends_block = true; return true;
      }
      case X86_INS_CALL: {
        if (nops != 1) return false;
        if (o[0].type == X86_OP_IMM) {
          imm(10, next); a.sub_imm(G(ESP_G), G(ESP_G), 4); a.str_w(10, XB, G(ESP_G));
          jump_to(uint32_t(o[0].imm), uint32_t(in->address)); *ends_block = true; return true;
        }
        if (o[0].type == X86_OP_MEM && o[0].mem.base == X86_REG_INVALID && o[0].mem.index == X86_REG_INVALID && (o[0].mem.segment == X86_REG_INVALID || o[0].mem.segment == X86_REG_DS) && api_intrinsic(uint32_t(o[0].mem.disp))) return true;   // the whole call was emitted inline
        if (!supported_op(o[0]) || o[0].size != 4) return false;
        int v = ld(o[0], 9);
        if (v != 9) a.mov_r(9, v);
        imm(10, next); a.sub_imm(G(ESP_G), G(ESP_G), 4); a.str_w(10, XB, G(ESP_G));
        goto_dispatch_eip_reg(9);
        *ends_block = true; return true;
      }
      case X86_INS_RET: {
        uint32_t extra = (nops == 1 && o[0].type == X86_OP_IMM) ? uint32_t(o[0].imm) & 0xffff : 0;
        a.ldr_w(9, XB, G(ESP_G));
        if (4 + extra < 4096) a.add_imm(G(ESP_G), G(ESP_G), 4 + extra); else { imm(10, 4 + extra); a.add_r(G(ESP_G), G(ESP_G), 10); }
        goto_dispatch_eip_reg(9);
        *ends_block = true; return true;
      }
      default: break;
    }
    if (in->id == X86_INS_JP || in->id == X86_INS_JNP) {
      if (nops != 1 || o[0].type != X86_OP_IMM) return false;
      Label* t = exit_to(uint32_t(o[0].imm), uint32_t(in->address));
      parity_jump(in->id == X86_INS_JP, *t);
      jump_to(next, uint32_t(in->address));
      *ends_block = true; return true;
    }
    if (in->id == X86_INS_JECXZ || in->id == X86_INS_LOOP) {
      if (nops != 1 || o[0].type != X86_OP_IMM) return false;
      Label* t = exit_to(uint32_t(o[0].imm), uint32_t(in->address));
      if (in->id == X86_INS_LOOP) { a.sub_imm(G(1), G(1), 1); a.cbz_label(G(1), *t, true); }
      else a.cbz_label(G(1), *t);
      jump_to(next, uint32_t(in->address));
      *ends_block = true; return true;
    }
    if (is_jcc(in->id)) {
      Cond c;
      if (nops != 1 || o[0].type != X86_OP_IMM || !cc_from(strncmp(in->mnemonic, "bnd ", 4) ? in->mnemonic : in->mnemonic + 4, &c)) return false;   // parity jumps -> interpreter; the MPX `bnd` prefix (MSVC /GS cookie check) is a no-op
      a.bcond_label(c, *exit_to(uint32_t(o[0].imm), uint32_t(in->address)));
      jump_to(next, uint32_t(in->address));
      *ends_block = true; return true;
    }
    {
      Cond c;
      if ((!strcmp(in->mnemonic, "setp") || !strcmp(in->mnemonic, "setnp")) && nops == 1 && supported_op(o[0]) && o[0].size == 1) {
        a.mov_r(0, XCTX, true); call_host(reinterpret_cast<const void*>(&jit_lahf_flags));   // PF is derived from the saved last result: let the host rebuild EFLAGS
        a.ubfx(10, 0, 2, 1);
        if (in->mnemonic[3] == 'n') a.logic_imm(2, 10, 10, 1);
        st(o[0], 10); return true;
      }
      if (!strncmp(in->mnemonic, "set", 3) && cc_from(in->mnemonic, &c) && nops == 1 && supported_op(o[0]) && o[0].size == 1) {
        a.cset(10, c); st(o[0], 10); return true;
      }
      if (!strncmp(in->mnemonic, "cmov", 4) && cc_from(in->mnemonic, &c) && nops == 2 && o[0].type == X86_OP_REG && supported_op(o[1]) && reginfo(o[0].reg).size == 4) {
        int dr = G(reginfo(o[0].reg).g);
        int v = ld(o[1], 10);
        a.csel(dr, v, dr, c);
        return true;
      }
    }
    // string operations (forward direction only; df is checked at run time)
    bool xmm_operand = false;
    for (int i = 0; i < nops; i++) if (o[i].type == X86_OP_REG && o[i].reg >= X86_REG_XMM0 && o[i].reg <= X86_REG_XMM31) xmm_operand = true;   // SSE movsd shares the string-op id
    if (!xmm_operand && (in->id == X86_INS_STOSD || in->id == X86_INS_STOSB || in->id == X86_INS_STOSW || in->id == X86_INS_MOVSD || in->id == X86_INS_MOVSB || in->id == X86_INS_MOVSW)) {
      for (int i = 0; i < nops; i++) if (o[i].type == X86_OP_REG && o[i].reg >= X86_REG_XMM0 && o[i].reg <= X86_REG_XMM31) return false;
      bool stos = in->id == X86_INS_STOSD || in->id == X86_INS_STOSB || in->id == X86_INS_STOSW;
      int sz = (in->id == X86_INS_STOSD || in->id == X86_INS_MOVSD) ? 4 : (in->id == X86_INS_STOSW || in->id == X86_INS_MOVSW) ? 2 : 1;
      bool rep = d->x86.prefix[0] == X86_PREFIX_REP;
      if (d->x86.prefix[0] == X86_PREFIX_REPNE) return false;
      if (d->x86.prefix[1] || d->x86.prefix[2] == X86_PREFIX_OPSIZE && sz != 2) return false;
      // DF must be 0: otherwise let the interpreter do it
      Label ok;
      a.ldr_w_i(16, XCTX, O_DF);
      a.cbz_label(16, ok);
      emit_fallback_exit(uint32_t(in->address));
      a.bind(ok);
      // x0 = host dst, x1 = src / value, x2 = count/bytes
      if (rep) a.mov_r(14, G(1)); else imm(14, 1);              // w14 = count
      a.add_uxtw(0, XB, G(7));
      if (stos) { a.mov_r(1, G(0)); a.mov_r(2, 14); imm(3, sz); call_host(reinterpret_cast<const void*>(&jit_rep_stos)); }
      else { a.add_uxtw(1, XB, G(6)); if (sz == 4) a.lsl_i(2, 14, 2); else if (sz == 2) a.lsl_i(2, 14, 1); else a.mov_r(2, 14); call_host(reinterpret_cast<const void*>(&jit_rep_movs)); }
      if (fp_block) fp_reload_top();
      // advance: edi += count*sz (esi too for movs); ecx = 0 for rep (ecx itself survives the call: guest regs are callee-saved)
      if (rep) { if (sz == 4) a.lsl_i(15, G(1), 2); else if (sz == 2) a.lsl_i(15, G(1), 1); else a.mov_r(15, G(1)); } else imm(15, sz);
      a.add_r(G(7), G(7), 15);
      if (!stos) a.add_r(G(6), G(6), 15);
      if (rep) a.mov_r(G(1), 31);   // ecx = 0
      return true;
    }
    if (sse(in)) return true;
    if (in->id == X86_INS_SAHF) {
      a.ubfx(10, G(0), 8, 8);
      a.mrs_nzcv(13);
      a.logic_imm(0, 13, 13, 0x10000000u);                        // keep V
      a.logic_imm(0, 11, 10, 0xc0); a.lsl_i(11, 11, 24); a.orr_r(13, 13, 11);   // N, Z
      a.logic_imm(0, 11, 10, 1); a.logic_imm(2, 11, 11, 1); a.lsl_i(11, 11, 29); a.orr_r(13, 13, 11);   // C = !CF
      a.msr_nzcv(13);
      a.lsr_i(11, 10, 2); a.logic_imm(0, 11, 11, 1); a.logic_imm(2, 11, 11, 1); a.str_w_i(11, XCTX, O_LASTRES);   // PF
      return true;
    }
    if (in->id == X86_INS_LAHF) {   // AH = SF:ZF:0:AF:0:PF:1:CF
      a.mov_r(0, XCTX, true); call_host(reinterpret_cast<const void*>(&jit_lahf_flags));
      a.ubfx(10, 0, 0, 8); a.bfi(G(0), 10, 8, 8); return true;
    }
    if ((in->id == X86_INS_BSF || in->id == X86_INS_BSR) && nops == 2 && o[0].type == X86_OP_REG && reginfo(o[0].reg).size == 4 && supported_op(o[1]) && o[1].size == 4 && o[1].type != X86_OP_IMM) {
      int dr = G(reginfo(o[0].reg).g);
      int sv = ld(o[1], 10);
      if (in->id == X86_INS_BSF) { a.rbit(11, sv); a.clz(11, 11); }
      else { a.clz(11, sv); a.mov_imm(12, 31); a.sub_r(11, 12, 11); }
      a.and_r(31, sv, sv, true);          // ZF = (source == 0); the destination is left alone then
      a.csel(dr, dr, 11, EQ);
      return true;
    }
    if (in->id == X86_INS_BT && nops == 2 && o[0].size == 4 && ((o[0].type == X86_OP_REG && reginfo(o[0].reg).size == 4) || (o[0].type == X86_OP_MEM && supported_op(o[0]) && o[1].type == X86_OP_IMM))) {
      int D = o[0].type == X86_OP_REG ? G(reginfo(o[0].reg).g) : ld(o[0], 10);   // memory form: only with an immediate bit index (a register index can address beyond the dword)
      if (o[1].type == X86_OP_IMM) a.ubfx(11, D, uint32_t(o[1].imm) & 31, 1);
      else if (o[1].type == X86_OP_REG && reginfo(o[1].reg).size == 4) { a.lsrv(11, D, G(reginfo(o[1].reg).g)); a.logic_imm(0, 11, 11, 1); }
      else return false;
      a.logic_imm(2, 11, 11, 1); a.lsl_i(11, 11, 29);   // C = !CF
      a.mrs_nzcv(13); a.logic_imm(0, 13, 13, ~0x20000000u); a.orr_r(13, 13, 11); a.msr_nzcv(13);
      return true;
    }
    if (in->id == X86_INS_LDMXCSR) return true;
    if (in->id == X86_INS_STMXCSR && nops == 1 && o[0].type == X86_OP_MEM && supported_op(o[0])) {
      int e = ea(o[0]); imm(10, 0x1f80); a.str_w(10, XB, e); return true;
    }
    if (in->id == X86_INS_PUSHFD || in->id == X86_INS_POPFD) {
      if (d->x86.prefix[2] == X86_PREFIX_OPSIZE) return false;
      a.mrs_nzcv(16); a.str_w_i(16, XCTX, O_NZCV);
      a.mov_r(0, XCTX, true);
      if (in->id == X86_INS_PUSHFD) {
        call_host(reinterpret_cast<const void*>(&jit_pushfd));
        a.sub_imm(G(ESP_G), G(ESP_G), 4); a.str_w(0, XB, G(ESP_G));
      } else {
        a.ldr_w(1, XB, G(ESP_G)); a.add_imm(G(ESP_G), G(ESP_G), 4);
        call_host(reinterpret_cast<const void*>(&jit_popfd));
      }
      a.ldr_w_i(16, XCTX, O_NZCV); a.msr_nzcv(16);
      if (fp_block) fp_reload_top();
      return true;
    }
    if ((in->id == X86_INS_SCASB || in->id == X86_INS_CMPSB) && (d->x86.prefix[0] == X86_PREFIX_REPNE || d->x86.prefix[0] == X86_PREFIX_REP) && !d->x86.prefix[1]) {
      bool scas = in->id == X86_INS_SCASB;
      if (scas != (d->x86.prefix[0] == X86_PREFIX_REPNE)) return false;
      Label ok, done;
      a.ldr_w_i(16, XCTX, O_DF);
      a.cbz_label(16, ok);
      emit_fallback_exit(uint32_t(in->address));
      a.bind(ok);
      a.cbz_label(G(1), done);      // ecx == 0: nothing executes, flags unchanged
      a.mov_r(0, XCTX, true);
      if (scas) { a.mov_r(1, G(7)); a.mov_r(2, G(1)); a.logic_imm(0, 3, G(0), 0xff); call_host(reinterpret_cast<const void*>(&jit_repne_scasb)); }
      else { a.mov_r(1, G(6)); a.mov_r(2, G(7)); a.mov_r(3, G(1)); call_host(reinterpret_cast<const void*>(&jit_repe_cmpsb)); }
      if (fp_block) fp_reload_top();
      a.ldr_w_i(G(7), XCTX, 28); a.ldr_w_i(G(1), XCTX, 4);
      if (!scas) a.ldr_w_i(G(6), XCTX, 24);
      a.ldr_w_i(10, XCTX, 60);
      a.logic_imm(0, 11, 10, 0xff); a.lsr_i(10, 10, 8); a.logic_imm(0, 10, 10, 0xff);
      a.sub_r(12, 11, 10); keep_lastres(12);
      a.lsl_i(11, 11, 24); a.lsl_i(10, 10, 24);
      a.sub_r(31, 11, 10, true);
      if (live_flag(F_C)) {}   // cmp leaves C = !CF, which is the convention
      a.bind(done);
      return true;
    }
    return false;
  }

  // ---------- SSE (single precision; xmm0-7 live in Ctx.xmm, NEON v0-v4 are scratch) ----------
  static bool is_xmm(const cs_x86_op& x) { return x.type == X86_OP_REG && x.reg >= X86_REG_XMM0 && x.reg <= X86_REG_XMM7; }
  static uint32_t xoff(const cs_x86_op& x) { return uint32_t(160 + 16 * (x.reg - X86_REG_XMM0)); }
  // load an xmm register or a 16-byte (full = true) / 4-byte memory operand into vector register v
  bool sse_src(int v, const cs_x86_op& x, bool full) {
    if (is_xmm(x)) { a.ldr_q_i(v, XCTX, xoff(x)); return true; }
    if (x.type != X86_OP_MEM || !supported_op(x)) return false;
    int e = ea(x, 9);
    if (full) a.ldr_q(v, XB, e); else a.ldr_s(v, XB, e);
    return true;
  }
  // load an xmm register's low double or a 64-bit memory operand into d(v)
  bool dsrc(int v, const cs_x86_op& x) {
    if (is_xmm(x)) { a.ldr_d_i(v, XCTX, xoff(x)); return true; }
    if (x.type != X86_OP_MEM || !supported_op(x)) return false;
    int e = ea(x, 9); a.ldr_d(v, XB, e); return true;
  }
  bool sse(const cs_insn* in) {
    const cs_detail* d = in->detail;
    const cs_x86_op* o = d->x86.operands;
    int nops = d->x86.op_count;
    unsigned id = in->id;
    switch (id) {
      case X86_INS_MOVAPS: case X86_INS_MOVUPS: case X86_INS_MOVDQA: case X86_INS_MOVDQU: {
        if (nops != 2) return false;
        if (is_xmm(o[0])) { if (!sse_src(0, o[1], true)) return false; a.str_q_i(0, XCTX, xoff(o[0])); return true; }
        if (o[0].type == X86_OP_MEM && supported_op(o[0]) && is_xmm(o[1])) { a.ldr_q_i(0, XCTX, xoff(o[1])); int e = ea(o[0], 9); a.str_q(0, XB, e); return true; }
        return false;
      }
      case X86_INS_MOVSS: {
        if (nops != 2) return false;
        if (is_xmm(o[0]) && is_xmm(o[1])) { a.ldr_q_i(0, XCTX, xoff(o[0])); a.ldr_q_i(1, XCTX, xoff(o[1])); a.ins_s(0, 0, 1, 0); a.str_q_i(0, XCTX, xoff(o[0])); return true; }
        if (is_xmm(o[0])) { if (!sse_src(0, o[1], false)) return false; a.str_q_i(0, XCTX, xoff(o[0])); return true; }   // ldr s zeroes the upper lanes
        if (o[0].type == X86_OP_MEM && supported_op(o[0]) && is_xmm(o[1])) { a.ldr_q_i(0, XCTX, xoff(o[1])); int e = ea(o[0], 9); a.str_s(0, XB, e); return true; }
        return false;
      }
      case X86_INS_ADDPS: case X86_INS_SUBPS: case X86_INS_MULPS: case X86_INS_DIVPS: case X86_INS_MINPS: case X86_INS_MAXPS:
      case X86_INS_ANDPS: case X86_INS_ANDNPS: case X86_INS_ORPS: case X86_INS_XORPS: case X86_INS_PXOR: case X86_INS_PAND: case X86_INS_POR: case X86_INS_PANDN: {
        if (nops != 2 || !is_xmm(o[0])) return false;
        if (!sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        switch (id) {
          case X86_INS_ADDPS: a.fadd_4s(0, 0, 1); break; case X86_INS_SUBPS: a.fsub_4s(0, 0, 1); break;
          case X86_INS_MULPS: a.fmul_4s(0, 0, 1); break; case X86_INS_DIVPS: a.fdiv_4s(0, 0, 1); break;
          case X86_INS_MINPS: a.fmin_4s(0, 0, 1); break; case X86_INS_MAXPS: a.fmax_4s(0, 0, 1); break;
          case X86_INS_ANDPS: case X86_INS_PAND: a.and_v(0, 0, 1); break;
          case X86_INS_ANDNPS: case X86_INS_PANDN: a.bic_v(0, 1, 0); break;   // ~dst & src
          case X86_INS_ORPS: case X86_INS_POR: a.orr_v(0, 0, 1); break;
          default: a.eor_v(0, 0, 1); break;
        }
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_SQRTPS: { if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false; a.fsqrt_4s(0, 1); a.str_q_i(0, XCTX, xoff(o[0])); return true; }
      case X86_INS_ADDSS: case X86_INS_SUBSS: case X86_INS_MULSS: case X86_INS_DIVSS: case X86_INS_MINSS: case X86_INS_MAXSS: case X86_INS_SQRTSS: {
        if (nops != 2 || !is_xmm(o[0])) return false;
        if (!sse_src(1, o[1], false)) return false;
        a.ldr_s_i(0, XCTX, xoff(o[0]));
        switch (id) {
          case X86_INS_ADDSS: a.fadd_s(2, 0, 1); break; case X86_INS_SUBSS: a.fsub_s(2, 0, 1); break;
          case X86_INS_MULSS: a.fmul_s(2, 0, 1); break; case X86_INS_DIVSS: a.fdiv_s(2, 0, 1); break;
          case X86_INS_MINSS: a.fmin_s(2, 0, 1); break; case X86_INS_MAXSS: a.fmax_s(2, 0, 1); break;
          default: a.fsqrt_s(2, 1); break;
        }
        a.str_s_i(2, XCTX, xoff(o[0])); return true;   // only the low 4 bytes change; the other lanes stay in the context
      }
      case X86_INS_SHUFPS: {
        if (nops != 3 || !is_xmm(o[0]) || o[2].type != X86_OP_IMM || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        uint32_t m = uint32_t(o[2].imm) & 0xff;
        int i0 = m & 3, i1 = (m >> 2) & 3, i2 = (m >> 4) & 3, i3 = (m >> 6) & 3;
        if (is_xmm(o[1]) && o[1].reg == o[0].reg && i0 == i1 && i1 == i2 && i2 == i3) a.dup_s(4, 0, i0);
        else { a.ins_s(4, 0, 0, i0); a.ins_s(4, 1, 0, i1); a.ins_s(4, 2, 1, i2); a.ins_s(4, 3, 1, i3); }
        a.str_q_i(4, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_UNPCKLPS: case X86_INS_UNPCKHPS: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        int b = id == X86_INS_UNPCKLPS ? 0 : 2;
        a.ins_s(4, 0, 0, b); a.ins_s(4, 1, 1, b); a.ins_s(4, 2, 0, b + 1); a.ins_s(4, 3, 1, b + 1);
        a.str_q_i(4, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_MOVHLPS: case X86_INS_MOVLHPS: {
        if (nops != 2 || !is_xmm(o[0]) || !is_xmm(o[1])) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0])); a.ldr_q_i(1, XCTX, xoff(o[1]));
        if (id == X86_INS_MOVHLPS) { a.ins_s(0, 0, 1, 2); a.ins_s(0, 1, 1, 3); } else { a.ins_s(0, 2, 1, 0); a.ins_s(0, 3, 1, 1); }
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTSI2SS: {
        if (nops != 2 || !is_xmm(o[0]) || !supported_op(o[1]) || o[1].size != 4 || o[1].type == X86_OP_IMM) return false;
        int w = ld(o[1], 10); a.scvtf_sw(2, w); a.str_s_i(2, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTTSS2SI: case X86_INS_CVTSS2SI: {
        if (nops != 2 || o[0].type != X86_OP_REG || reginfo(o[0].reg).size != 4 || !sse_src(1, o[1], false)) return false;
        if (id == X86_INS_CVTTSS2SI) a.fcvtzs_ws(10, 1); else { a.fcvt_ds(1, 1); a.frintx_d(1, 1); a.fcvtzs_wd(10, 1); }
        write_reg(reginfo(o[0].reg), 10); return true;
      }
      case X86_INS_COMISS: case X86_INS_UCOMISS: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], false)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0])); a.fcvt_ds(0, 0); a.fcvt_ds(1, 1); fp_compare_eflags(); return true;
      }
      case X86_INS_MOVD: {
        if (nops != 2) return false;
        if (is_xmm(o[0]) && supported_op(o[1]) && o[1].size == 4 && o[1].type != X86_OP_IMM) { int w = ld(o[1], 10); a.fmov_sw(0, w); a.str_q_i(0, XCTX, xoff(o[0])); return true; }
        if (is_xmm(o[1]) && supported_op(o[0]) && o[0].size == 4 && o[0].type != X86_OP_IMM) { a.ldr_q_i(0, XCTX, xoff(o[1])); a.fmov_ws(10, 0); st(o[0], 10); return true; }
        return false;
      }
      case X86_INS_XORPD: case X86_INS_ANDPD: case X86_INS_ANDNPD: case X86_INS_ORPD: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        if (id == X86_INS_XORPD) a.eor_v(0, 0, 1); else if (id == X86_INS_ANDPD) a.and_v(0, 0, 1); else if (id == X86_INS_ORPD) a.orr_v(0, 0, 1); else a.bic_v(0, 1, 0);
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_MOVAPD: case X86_INS_MOVUPD: {
        if (nops != 2) return false;
        if (is_xmm(o[0])) { if (!sse_src(0, o[1], true)) return false; a.str_q_i(0, XCTX, xoff(o[0])); return true; }
        if (o[0].type == X86_OP_MEM && supported_op(o[0]) && is_xmm(o[1])) { a.ldr_q_i(0, XCTX, xoff(o[1])); int e = ea(o[0], 9); a.str_q(0, XB, e); return true; }
        return false;
      }
      case X86_INS_COMISD: case X86_INS_UCOMISD: {
        if (nops != 2 || !is_xmm(o[0])) return false;
        if (is_xmm(o[1])) a.ldr_d_i(1, XCTX, xoff(o[1])); else if (o[1].type == X86_OP_MEM && supported_op(o[1])) { int e = ea(o[1], 9); a.ldr_d(1, XB, e); } else return false;
        a.ldr_d_i(0, XCTX, xoff(o[0])); fp_compare_eflags(); return true;
      }
      case X86_INS_MOVQ: case X86_INS_MOVSD: {   // SSE2 forms only (the string movsd has no xmm operand)
        if (nops != 2 || (!is_xmm(o[0]) && !is_xmm(o[1]))) return false;
        if (is_xmm(o[0]) && is_xmm(o[1])) {
          a.ldr_d_i(0, XCTX, xoff(o[1]));
          if (id == X86_INS_MOVQ) a.str_q_i(0, XCTX, xoff(o[0])); else a.str_d_i(0, XCTX, xoff(o[0]));   // movq zeroes the upper half, movsd keeps it
          return true;
        }
        if (is_xmm(o[0])) { if (!dsrc(0, o[1])) return false; a.str_q_i(0, XCTX, xoff(o[0])); return true; }   // load from memory zeroes the upper half (ldr d does too)
        if (o[0].type == X86_OP_MEM && supported_op(o[0])) { a.ldr_d_i(0, XCTX, xoff(o[1])); int e = ea(o[0], 9); a.str_d(0, XB, e); return true; }
        return false;
      }
      case X86_INS_PADDB: case X86_INS_PADDW: case X86_INS_PADDD: case X86_INS_PADDQ: case X86_INS_PSUBB: case X86_INS_PSUBW: case X86_INS_PSUBD: case X86_INS_PSUBQ: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        bool add = id == X86_INS_PADDB || id == X86_INS_PADDW || id == X86_INS_PADDD || id == X86_INS_PADDQ;
        int sz = (id == X86_INS_PADDB || id == X86_INS_PSUBB) ? 0 : (id == X86_INS_PADDW || id == X86_INS_PSUBW) ? 1 : (id == X86_INS_PADDD || id == X86_INS_PSUBD) ? 2 : 3;
        if (add) a.add_vec(sz, 0, 0, 1); else a.sub_vec(sz, 0, 0, 1);
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTDQ2PD: { if (nops != 2 || !is_xmm(o[0]) || !dsrc(1, o[1])) return false; a.sshll_2d(2, 1); a.scvtf_2d(2, 2); a.str_q_i(2, XCTX, xoff(o[0])); return true; }
      case X86_INS_PUNPCKLBW: case X86_INS_PUNPCKHBW: case X86_INS_PUNPCKLWD: case X86_INS_PUNPCKHWD: case X86_INS_PUNPCKLDQ: case X86_INS_PUNPCKHDQ: case X86_INS_PUNPCKLQDQ: case X86_INS_PUNPCKHQDQ: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        bool hi = id == X86_INS_PUNPCKHBW || id == X86_INS_PUNPCKHWD || id == X86_INS_PUNPCKHDQ || id == X86_INS_PUNPCKHQDQ;
        int sz = (id == X86_INS_PUNPCKLBW || id == X86_INS_PUNPCKHBW) ? 0 : (id == X86_INS_PUNPCKLWD || id == X86_INS_PUNPCKHWD) ? 1 : (id == X86_INS_PUNPCKLDQ || id == X86_INS_PUNPCKHDQ) ? 2 : 3;
        if (hi) a.zip2(sz, 0, 0, 1); else a.zip1(sz, 0, 0, 1);
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_PCMPEQB: case X86_INS_PCMPEQW: case X86_INS_PCMPEQD: case X86_INS_PCMPGTB: case X86_INS_PCMPGTW: case X86_INS_PCMPGTD: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false;
        a.ldr_q_i(0, XCTX, xoff(o[0]));
        bool eq = id == X86_INS_PCMPEQB || id == X86_INS_PCMPEQW || id == X86_INS_PCMPEQD;
        int sz = (id == X86_INS_PCMPEQB || id == X86_INS_PCMPGTB) ? 0 : (id == X86_INS_PCMPEQW || id == X86_INS_PCMPGTW) ? 1 : 2;
        if (eq) a.cmeq_vec(sz, 0, 0, 1); else a.cmgt_vec(sz, 0, 0, 1);
        a.str_q_i(0, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_PSHUFD: {
        if (nops != 3 || !is_xmm(o[0]) || o[2].type != X86_OP_IMM || !sse_src(1, o[1], true)) return false;
        uint32_t m = uint32_t(o[2].imm) & 0xff;
        for (int i = 0; i < 4; i++) a.ins_s(2, i, 1, (m >> (2 * i)) & 3);
        a.str_q_i(2, XCTX, xoff(o[0])); return true;
      }
      // scalar double arithmetic and the int/float/double conversions run natively (the host helper costs a call per instruction)
      case X86_INS_ADDSD: case X86_INS_SUBSD: case X86_INS_MULSD: case X86_INS_DIVSD: case X86_INS_SQRTSD: {
        if (nops != 2 || !is_xmm(o[0]) || !dsrc(1, o[1])) return false;
        a.ldr_d_i(0, XCTX, xoff(o[0]));
        switch (id) {
          case X86_INS_ADDSD: a.fadd_d(2, 0, 1); break; case X86_INS_SUBSD: a.fsub_d(2, 0, 1); break;
          case X86_INS_MULSD: a.fmul_d(2, 0, 1); break; case X86_INS_DIVSD: a.fdiv_d(2, 0, 1); break;
          default: a.fsqrt_d(2, 1); break;
        }
        a.str_d_i(2, XCTX, xoff(o[0])); return true;   // only the low 8 bytes are written: the upper lane is kept
      }
      case X86_INS_CVTSI2SD: {
        if (nops != 2 || !is_xmm(o[0]) || !supported_op(o[1]) || o[1].size != 4 || o[1].type == X86_OP_IMM) return false;
        int w = ld(o[1], 10); a.scvtf_dw(2, w); a.str_d_i(2, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTSD2SS: {
        if (nops != 2 || !is_xmm(o[0]) || !dsrc(1, o[1])) return false;
        a.fcvt_sd(2, 1); a.str_s_i(2, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTSS2SD: {
        if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], false)) return false;
        a.fcvt_ds(2, 1); a.str_d_i(2, XCTX, xoff(o[0])); return true;
      }
      case X86_INS_CVTPS2PD: { if (nops != 2 || !is_xmm(o[0]) || !dsrc(1, o[1])) return false; a.fcvtl_2d(2, 1); a.str_q_i(2, XCTX, xoff(o[0])); return true; }
      case X86_INS_CVTPD2PS: { if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false; a.fcvtn_2s(2, 1); a.str_q_i(2, XCTX, xoff(o[0])); return true; }
      case X86_INS_CVTDQ2PS: { if (nops != 2 || !is_xmm(o[0]) || !sse_src(1, o[1], true)) return false; a.scvtf_4s(2, 1); a.str_q_i(2, XCTX, xoff(o[0])); return true; }
      case X86_INS_CVTTSD2SI: case X86_INS_CVTSD2SI: {
        if (nops != 2 || o[0].type != X86_OP_REG || reginfo(o[0].reg).size != 4 || !dsrc(1, o[1])) return false;
        if (id == X86_INS_CVTSD2SI) a.frintx_d(1, 1);
        a.fcvtzs_wd(10, 1); write_reg(reginfo(o[0].reg), 10); return true;
      }
      case X86_INS_ROUNDSD: {   // SSE4.1; imm bit 2 = use the current rounding mode (nearest even)
        if (nops != 3 || !is_xmm(o[0]) || o[2].type != X86_OP_IMM || !dsrc(1, o[1])) return false;
        uint32_t m = uint32_t(o[2].imm);
        if (m & 4) a.frintx_d(2, 1); else switch (m & 3) { case 0: a.frintn_d(2, 1); break; case 1: a.frintm_d(2, 1); break; case 2: a.frintp_d(2, 1); break; default: a.frintz_d(2, 1); }
        a.str_d_i(2, XCTX, xoff(o[0])); return true;
      }
      default: return sse_helper(in);
    }
  }

  // Any other SSE/SSE2 instruction with xmm/memory/general-register/immediate operands runs through jit_sse2.
  bool sse_helper(const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    int nops = in->detail->x86.op_count;
    auto& pool = g_sse_pool;
    // cmpXXss/sd/ps/pd: capstone folds the predicate into the mnemonic (and gives the SS/PS ids to the SD/PD forms), so decode the type from the name and the predicate from the encoding
    int ckind = 0; uint8_t cpred = 0;
    { const char* mn = in->mnemonic; size_t ml = strlen(mn);
      if (ml >= 5 && !strncmp(mn, "cmp", 3) && nops >= 2 && is_xmm(o[0])) {
        const char* sf = mn + ml - 2;
        ckind = !strcmp(sf, "ss") ? 1 : !strcmp(sf, "sd") ? 2 : !strcmp(sf, "ps") ? 3 : !strcmp(sf, "pd") ? 4 : 0;
        cpred = in->bytes[in->size - 1];
      } }
    switch (in->id) {
      case X86_INS_MOVQ: case X86_INS_MOVSD: case X86_INS_MOVLPS: case X86_INS_MOVHPS: case X86_INS_MOVLPD: case X86_INS_MOVHPD: case X86_INS_MOVD:
      case X86_INS_PADDB: case X86_INS_PADDW: case X86_INS_PADDD: case X86_INS_PADDQ: case X86_INS_PSUBB: case X86_INS_PSUBW: case X86_INS_PSUBD: case X86_INS_PSUBQ:
      case X86_INS_PCMPEQB: case X86_INS_PCMPEQW: case X86_INS_PCMPEQD: case X86_INS_PCMPGTB: case X86_INS_PCMPGTW: case X86_INS_PCMPGTD: case X86_INS_PMINUB: case X86_INS_PMAXUB:
      case X86_INS_PSLLW: case X86_INS_PSLLD: case X86_INS_PSLLQ: case X86_INS_PSRLW: case X86_INS_PSRLD: case X86_INS_PSRLQ: case X86_INS_PSRAW: case X86_INS_PSRAD: case X86_INS_PSLLDQ: case X86_INS_PSRLDQ:
      case X86_INS_PUNPCKLBW: case X86_INS_PUNPCKHBW: case X86_INS_PUNPCKLWD: case X86_INS_PUNPCKHWD: case X86_INS_PUNPCKLDQ: case X86_INS_PUNPCKHDQ: case X86_INS_PUNPCKLQDQ: case X86_INS_PUNPCKHQDQ:
      case X86_INS_UNPCKLPD: case X86_INS_UNPCKHPD: case X86_INS_PSHUFD: case X86_INS_PSHUFLW: case X86_INS_PSHUFHW: case X86_INS_SHUFPD: case X86_INS_PMOVMSKB: case X86_INS_MOVMSKPS: case X86_INS_MOVMSKPD:
      case X86_INS_PEXTRW: case X86_INS_PINSRW: case X86_INS_PMULLW: case X86_INS_PMULHW: case X86_INS_PMULUDQ: case X86_INS_PACKUSWB: case X86_INS_PACKSSWB: case X86_INS_PACKSSDW:
      case X86_INS_ADDSD: case X86_INS_SUBSD: case X86_INS_MULSD: case X86_INS_DIVSD: case X86_INS_MINSD: case X86_INS_MAXSD: case X86_INS_SQRTSD: case X86_INS_ADDPD: case X86_INS_SUBPD: case X86_INS_MULPD: case X86_INS_DIVPD:
      case X86_INS_CMPSD: case X86_INS_CVTSI2SD: case X86_INS_CVTTSD2SI: case X86_INS_CVTSD2SI: case X86_INS_CVTSD2SS: case X86_INS_CVTSS2SD: case X86_INS_CVTDQ2PS: case X86_INS_CVTDQ2PD:
      case X86_INS_CVTPS2PD: case X86_INS_CVTPD2PS: case X86_INS_CVTTPS2DQ: case X86_INS_CVTPS2DQ: case X86_INS_ROUNDSD: case X86_INS_ROUNDSS: case X86_INS_CVTTPD2DQ: case X86_INS_CVTPD2DQ: break;
      default: if (ckind) break; return false;
    }
    if (nops < 2 || nops > 3) return false;
    SseInsn si{}; si.id = ckind ? uint16_t(0x1000 + ckind) : uint16_t(in->id); si.msz = ckind ? (ckind == 1 ? 4 : ckind == 2 ? 8 : 16) : sse_mem_size(in->id); si.addr = uint32_t(in->address); snprintf(si.name, sizeof si.name, "%s", in->mnemonic);
    int memop = -1, gpr = -1;
    auto kind = [&](const cs_x86_op& x, uint8_t& k, uint8_t& r, int idx) {
      if (is_xmm(x)) { k = 1; r = uint8_t(x.reg - X86_REG_XMM0); return true; }
      if (x.type == X86_OP_MEM) { if (!supported_op(x) || memop >= 0) return false; k = 2; memop = idx; return true; }
      if (x.type == X86_OP_REG) { if (!supported_op(x) || reginfo(x.reg).size != 4 || gpr >= 0) return false; k = 3; gpr = idx; return true; }
      if (x.type == X86_OP_IMM) { k = 4; r = uint8_t(x.imm); return true; }
      return false;
    };
    if (!kind(o[0], si.dk, si.d, 0) || !kind(o[1], si.sk, si.s, 1)) return false;
    if (nops == 3) { if (o[2].type != X86_OP_IMM) return false; si.imm = uint8_t(o[2].imm); }
    else if (si.sk == 4) si.imm = si.s;
    if (ckind && nops == 2) si.imm = cpred;
    if (si.dk == 2 && si.id != X86_INS_MOVQ && si.id != X86_INS_MOVSD && si.id != X86_INS_MOVLPS && si.id != X86_INS_MOVHPS && si.id != X86_INS_MOVLPD && si.id != X86_INS_MOVHPD) return false;
    if (si.dk == 3 && si.sk != 1) return false;
    pool.push_back(si);
    const SseInsn* ps = &pool.back();
    if (memop >= 0) { int e = ea(o[memop], 9); a.mov_r(2, e); }
    else if (gpr == 1 && si.dk == 1) { int w = ld(o[1], 10); a.mov_r(2, w); }
    else a.mov_imm(2, 0);
    a.mov_r(0, XCTX, true); a.mov_imm64(1, reinterpret_cast<uint64_t>(ps));
    call_host(reinterpret_cast<const void*>(&jit_sse2));
    if (si.dk == 3) write_reg(reginfo(o[0].reg), 0);
    return true;
  }

  // shld/shrd r32, r32, imm: one EXTR when the flags are dead
  // `call [IAT slot]` of a trivial per-thread API (last error, TLS/FLS slots) is emitted inline instead of leaving the generated code for the host handler
  // (the game makes thousands of these calls per frame). The slot is read at translation time; the TEB (fs:[0]) holds the last error at +0x34 and the TLS slots at +0xe10.
  bool api_intrinsic(uint32_t slot) {
    Runtime& r = j.rt_;
    if (slot < 0x1000 || slot > 0x7ffffffc) return false;
    uint32_t target = r.g.at<uint32_t>(slot);
    auto it = r.thunks.find(target);
    if (it == r.thunks.end() || !it->second.fn) return false;
    const std::string& n = it->second.name;
    enum { GLE, SLE, TGV, TSV } k;
    if (n == "kernel32!GetLastError") k = GLE;
    else if (n == "kernel32!SetLastError") k = SLE;
    else if (n == "kernel32!TlsGetValue" || n == "kernel32!FlsGetValue") k = TGV;
    else if (n == "kernel32!TlsSetValue" || n == "kernel32!FlsSetValue") k = TSV;
    else return false;
    auto teb = [&](int rd, uint32_t off) { a.ldr_w_i(rd, XCTX, O_FS); a.add_imm(rd, rd, off); };   // rd = guest address of TEB+off
    switch (k) {
      case GLE: teb(10, 0x34); a.ldr_w(G(0), XB, 10); break;
      case SLE: a.ldr_w(11, XB, G(ESP_G)); teb(10, 0x34); a.str_w(11, XB, 10); a.add_imm(G(ESP_G), G(ESP_G), 4); a.mov_imm(G(0), 0); break;
      case TGV: a.ldr_w(11, XB, G(ESP_G)); a.lsl_i(11, 11, 2); teb(10, 0xe10); a.add_r(10, 10, 11); a.ldr_w(G(0), XB, 10); teb(10, 0x34); a.str_w(31, XB, 10); a.add_imm(G(ESP_G), G(ESP_G), 4); break;
      case TSV: a.ldr_w(11, XB, G(ESP_G)); a.add_imm(12, G(ESP_G), 4); a.ldr_w(12, XB, 12); a.lsl_i(11, 11, 2); teb(10, 0xe10); a.add_r(10, 10, 11); a.str_w(12, XB, 10); a.add_imm(G(ESP_G), G(ESP_G), 8); a.mov_imm(G(0), 1); break;
    }
    return true;
  }

  bool shld(const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    if (in->detail->x86.op_count == 3 && o[0].type == X86_OP_REG && o[1].type == X86_OP_REG && o[2].type == X86_OP_REG && o[2].reg == X86_REG_CL &&
        reginfo(o[0].reg).size == 4 && reginfo(o[1].reg).size == 4 && live_after() == 0) {   // variable count: do it in 64 bits (a count of 0 leaves dst unchanged)
      int D = G(reginfo(o[0].reg).g), S = G(reginfo(o[1].reg).g);
      a.logic_imm(0, 13, G(1), 31);
      if (in->id == X86_INS_SHRD) { a.logic_r(1, 12, D, S, false, 0, 32, true); a.lsrv_x(12, 12, 13); a.mov_r(D, 12); }
      else { a.logic_r(1, 12, S, D, false, 0, 32, true); a.lslv_x(12, 12, 13); a.lsr32_x(D, 12); }
      return true;
    }
    if (in->detail->x86.op_count != 3 || o[0].type != X86_OP_REG || o[1].type != X86_OP_REG || o[2].type != X86_OP_IMM) return false;
    if (reginfo(o[0].reg).size != 4 || reginfo(o[1].reg).size != 4 || live_after() != 0) return false;
    uint32_t cnt = uint32_t(o[2].imm) & 31;
    if (cnt == 0) return true;
    int D = G(reginfo(o[0].reg).g), S = G(reginfo(o[1].reg).g);
    if (in->id == X86_INS_SHLD) a.extr(D, D, S, 32 - cnt); else a.extr(D, S, D, cnt);   // (D:S) >> (32-cnt)  /  (S:D) >> cnt
    return true;
  }

  // ---------- shifts / rotates (32-bit only; flags beyond ZF/SF/PF force the interpreter) ----------
  bool shift(const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    int nops = in->detail->x86.op_count;
    if (nops < 1 || nops > 2 || !supported_op(o[0])) return false;
    bool small = o[0].size != 4;
    // 8/16-bit logical shift right by an immediate keeps its flags: ZF/SF/PF from the zero-extended result, CF from the last bit out (OF would need the operand's own MSB)
    const bool shr_small = small && in->id == X86_INS_SHR && nops == 2 && o[1].type == X86_OP_IMM && (uint32_t(o[1].imm) & 31) != 0 && !live_flag(F_O);
    if (small && !shr_small && (live_after() != 0 || (in->id != X86_INS_SHL && in->id != X86_INS_SAL && in->id != X86_INS_SHR && in->id != X86_INS_SAR))) return false;
    bool by_imm = nops == 2 && o[1].type == X86_OP_IMM;
    bool by_one = nops == 1;
    bool by_cl = nops == 2 && o[1].type == X86_OP_REG && o[1].reg == X86_REG_CL;
    if (!by_imm && !by_one && !by_cl) return false;
    uint32_t cnt = by_one ? 1 : by_imm ? (uint32_t(o[1].imm) & 31) : 0;
    bool rot = in->id == X86_INS_ROL || in->id == X86_INS_ROR;
    static const bool nowide = getenv("GTA_JIT_NO_WIDE"); bool wide = !nowide && !rot && !by_cl && cnt != 0 && live_flag(F_C | F_O);   // CF/OF live: build NZCV by hand
    if (live_flag(F_C | F_O) && !(by_imm && cnt == 0) && !wide) return false;
    if (by_cl && live_after() != 0) return false;
    if (rot && live_after() != 0 && !(by_imm && cnt == 0)) return false;
    if ((by_imm || by_one) && cnt == 0) return true;
    int D = ld(o[0], 10);
    int rd = (o[0].type == X86_OP_REG) ? D : 10;
    if (small && in->id == X86_INS_SAR) { if (o[0].size == 2) a.sxth(11, D); else a.sxtb(11, D); D = 11; rd = 10; }   // arithmetic shift needs the sign-extended value
    if (wide) {
      bool shl = in->id == X86_INS_SHL || in->id == X86_INS_SAL;
      bool sar = in->id == X86_INS_SAR;
      bool wantc = live_flag(F_C), wanto = live_flag(F_O) && cnt == 1;
      if (wantc) { a.lsr_i(11, D, shl ? 32 - cnt : cnt - 1); a.logic_imm(0, 11, 11, 1); a.logic_imm(2, 11, 11, 1); a.lsl_i(11, 11, 29); }   // w11 = (!CF) << 29
      if (wanto && !shl) { if (sar) imm(12, 0); else { a.lsr_i(12, D, 31); } }               // OF: shr = old MSB, sar = 0
      if (wanto && shl) { a.lsr_i(12, D, 32 - cnt); a.logic_imm(0, 12, 12, 1); }              // CF bit, xored with result MSB below
      if (shl) a.lsl_i(rd, D, cnt); else if (sar) a.asr_i(rd, D, cnt); else a.lsr_i(rd, D, cnt);
      if (wanto && shl) { a.lsr_i(13, rd, 31); a.eor_r(12, 12, 13); }
      a.and_r(31, rd, rd, true);
      a.mrs_nzcv(13);
      a.logic_imm(0, 13, 13, 0xc0000000u);            // keep N,Z; C=0, V=0
      if (wantc) a.orr_r(13, 13, 11);
      if (wanto) { a.lsl_i(12, 12, 28); a.orr_r(13, 13, 12); }
      a.msr_nzcv(13);
      keep_lastres(rd);
      if (o[0].type == X86_OP_MEM || small) st(o[0], rd);
      return true;
    }
    if (by_cl) {
      switch (in->id) {
        case X86_INS_SHL: case X86_INS_SAL: a.lslv(rd, D, G(1)); break;
        case X86_INS_SHR: a.lsrv(rd, D, G(1)); break;
        case X86_INS_SAR: a.asrv(rd, D, G(1)); break;
        case X86_INS_ROR: a.rorv(rd, D, G(1)); break;
        case X86_INS_ROL: a.neg_r(11, G(1)); a.rorv(rd, D, 11); break;
        default: return false;
      }
    } else {
      switch (in->id) {
        case X86_INS_SHL: case X86_INS_SAL: a.lsl_i(rd, D, cnt); break;
        case X86_INS_SHR: a.lsr_i(rd, D, cnt); break;
        case X86_INS_SAR: a.asr_i(rd, D, cnt); break;
        case X86_INS_ROR: a.ror_i(rd, D, cnt); break;
        case X86_INS_ROL: a.ror_i(rd, D, (32 - cnt) & 31); break;
        default: return false;
      }
    }
    if (!rot && live_after() != 0 && !by_cl) {   // ZF/SF/PF from the result; CF/OF are dead (checked above)
      a.and_r(31, rd, rd, true);
      if (live_flag(F_C)) a.cfinv();
      keep_lastres(rd);
    }
    if (o[0].type == X86_OP_MEM || small) st(o[0], rd);
    return true;
  }

  // dr = a * b (signed 32-bit); CF = OF = result does not fit; other flags are undefined. b defaults to dr.
  void imul_flags(int dr, int ra, int rb = -1) {
    if (rb < 0) rb = dr;
    a.smull(12, ra, rb);          // x12 = full 64-bit product
    a.sxtw(13, 12);
    a.sub_r(31, 12, 13, true, 0, 0, true);   // 64-bit compare: NE = overflow
    a.mov_r(dr, 12);
    imm(14, 0x10000000); imm(15, 0x20000000);   // overflow: CF=1 (C=0), OF=1 (V=1); else CF=0 (C=1), OF=0
    a.csel(16, 14, 15, NE); a.msr_nzcv(16);
  }

  bool imul(const cs_insn* in) {
    const cs_x86_op* o = in->detail->x86.operands;
    int nops = in->detail->x86.op_count;
    if (nops == 1) return mul1(in, true);
    bool fl = live_flag(F_C | F_O);
    if (nops == 2) {
      if (o[0].type != X86_OP_REG || reginfo(o[0].reg).size != 4 || !supported_op(o[1]) || o[1].size != 4) return false;
      int dr = G(reginfo(o[0].reg).g);
      int s = ld(o[1], 10);
      if (fl) imul_flags(dr, s); else a.mul(dr, dr, s);
      return true;
    }
    if (nops == 3) {
      if (o[0].type != X86_OP_REG || reginfo(o[0].reg).size != 4 || !supported_op(o[1]) || o[1].size != 4 || o[2].type != X86_OP_IMM) return false;
      int dr = G(reginfo(o[0].reg).g);
      int s = ld(o[1], 10);
      imm(11, uint32_t(o[2].imm));
      if (fl) imul_flags(dr, s, 11); else a.mul(dr, s, 11);
      return true;
    }
    return false;
  }
  bool mul1(const cs_insn* in, bool is_signed) {
    const cs_x86_op* o = in->detail->x86.operands;
    if (in->detail->x86.op_count != 1 || !supported_op(o[0]) || o[0].size != 4) return false;
    if (live_flag(F_C | F_O | F_S | F_Z | F_P)) return false;
    int s = ld(o[0], 10);
    if (is_signed) a.smull(12, G(0), s); else a.umull(12, G(0), s);
    a.lsr_x(13, 12, 32);   // x12 = 64-bit product; eax = low, edx = high
    a.mov_r(G(0), 12);
    a.mov_r(G(2), 13);
    return true;
  }
  bool div1(const cs_insn* in, bool is_signed) {
    const cs_x86_op* o = in->detail->x86.operands;
    if (in->detail->x86.op_count == 1 && !is_signed && supported_op(o[0]) && o[0].size == 1) {   // ax / r/m8: al = quotient, ah = remainder (flags undefined)
      int s = ld(o[0], 10); a.mov_r(11, s);
      a.ubfx(12, G(0), 0, 16);
      a.udiv(13, 12, 11); a.msub(14, 13, 11, 12);
      a.logic_imm(0, 13, 13, 0xff); a.logic_imm(0, 14, 14, 0xff); a.lsl_i(14, 14, 8); a.orr_r(13, 13, 14);
      a.bfi(G(0), 13, 0, 16);
      return true;
    }
    if (in->detail->x86.op_count != 1 || !supported_op(o[0]) || o[0].size != 4) return false;
    int s = ld(o[0], 10);
    a.mov_r(11, s);                                   // keep divisor (zero-extends into x11)
    a.logic_r(1, 12, G(0), G(2), false, 0, 32, true); // x12 = eax | edx << 32
    if (is_signed) { a.sxtw(14, 11); a.sdiv(13, 12, 14, true); a.msub(15, 13, 14, 12, true); }
    else { a.udiv(13, 12, 11, true); a.msub(15, 13, 11, 12, true); }
    a.mov_r(G(0), 13);
    a.mov_r(G(2), 15);
    return true;
  }
};

// ---- Jit -----------------------------------------------------------------------------------------------------
void Jit::write_begin() { pthread_jit_write_protect_np(0); }
void Jit::write_end(void* start, size_t bytes) { pthread_jit_write_protect_np(1); sys_icache_invalidate(start, bytes); }

Jit::Jit(Runtime& rt) : rt_(rt) {
  if (!g_cs) { cs_open(CS_ARCH_X86, CS_MODE_32, &g_cs); cs_option(g_cs, CS_OPT_DETAIL, CS_OPT_ON); }
  cache_size_ = 64u << 20;
  void* p = mmap(nullptr, cache_size_, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (p == MAP_FAILED) { perror("mmap jit"); exit(1); }
  cache_ = static_cast<uint8_t*>(p);
  tbl_ = static_cast<TblEntry*>(calloc(size_t(1) << kTblBits, sizeof(TblEntry)));
  verbose_stats_ = getenv("GTA_JIT_STATS") != nullptr;
  check_mode = getenv("GTA_JIT_CHECK") != nullptr;
  emit_stubs();
}

void Jit::emit_stubs() {
  write_begin();
  A64 a; a.reset(cache_, 4096);
  // enter(Ctx* x0, void* code x1): save callee-saved, load guest state, jump into the block
  uint32_t* enter = a.p;
  a.sub_imm(31, 31, 176, false, true);
  a.stp_x(29, 30, 31, 0);
  a.stp_x(19, 20, 31, 16); a.stp_x(21, 22, 31, 32); a.stp_x(23, 24, 31, 48); a.stp_x(25, 26, 31, 64); a.stp_x(27, 28, 31, 80);
  a.stp_d(8, 9, 31, 96); a.stp_d(10, 11, 31, 112); a.stp_d(12, 13, 31, 128); a.stp_d(14, 15, 31, 144);
  a.mov_r(XCTX, 0, true);
  a.ldr_x_i(XB, XCTX, O_BASE);
  a.ldp_w(19, 20, XCTX, 0); a.ldp_w(21, 22, XCTX, 8); a.ldp_w(23, 24, XCTX, 16); a.ldp_w(25, 26, XCTX, 24);
  a.ldr_w_i(16, XCTX, O_NZCV); a.msr_nzcv(16);
  a.br(1);
  // exit stub: spill guest state, restore callee-saved, return to the dispatcher
  exit_stub_ = a.p;
  a.stp_w(19, 20, XCTX, 0); a.stp_w(21, 22, XCTX, 8); a.stp_w(23, 24, XCTX, 16); a.stp_w(25, 26, XCTX, 24);
  a.mrs_nzcv(16); a.str_w_i(16, XCTX, O_NZCV);
  a.ldp_d(14, 15, 31, 144); a.ldp_d(12, 13, 31, 128); a.ldp_d(10, 11, 31, 112); a.ldp_d(8, 9, 31, 96);
  a.ldp_x(27, 28, 31, 80); a.ldp_x(25, 26, 31, 64); a.ldp_x(23, 24, 31, 48); a.ldp_x(21, 22, 31, 32); a.ldp_x(19, 20, 31, 16);
  a.ldp_x(29, 30, 31, 0);
  a.add_imm(31, 31, 176, false, true);
  a.ret();
  enter_ = reinterpret_cast<void (*)(Ctx*, void*)>(enter);
  cache_used_ = (a.size_bytes() + 63) & ~size_t(63);
  stubs_end_ = cache_used_;
  write_end(cache_, cache_used_);
}

Block* Jit::lookup(uint32_t eip) {
  auto it = blocks_.find(eip);
  return it == blocks_.end() ? nullptr : it->second;
}

static std::vector<std::pair<uint32_t, uint32_t>> g_scan_spans;   // guest ranges whose bytes the current translate() looked at for flag liveness
static uint8_t succ_live(Jit* j, Runtime& rt, uint32_t addr, int depth);

volatile uint32_t g_jit_translating = 0;
Block* Jit::translate(uint32_t eip) {
  struct TrMark { TrMark(uint32_t e) { g_jit_translating = e; } ~TrMark() { g_jit_translating = 0; } } trmark(eip);
  Tr tr(*this);
  tr.force_all_flags = check_mode;
  const uint8_t* code = rt_.g.ptr(eip);
  cs_insn* ins = nullptr;
  uint32_t avail = rt_.g.mapped_len(eip);
  if (!avail) {   // a wild guest jump/call: report it like any other guest fault (last block, registers, call chain) instead of a host SIGBUS inside the decoder
    fprintf(stderr, "[jit] BAD-JUMP: guest transferred control to unmapped address 0x%08x\n", eip);
    if (rt_.cur) {   // how it got here: a ret pops the target off the stack (esp-4), a call/jmp through memory leaves the return address at [esp]
      uint32_t sp = rt_.cur->cpu->ctx.r[4];
      fprintf(stderr, "[jit] BAD-JUMP stack: esp=%08x, words from esp-16:", sp);
      for (int i = -4; i < 64; i++) fprintf(stderr, " %08x", rt_.g.mapped_len(sp + 4 * i) ? rt_.g.at<uint32_t>(sp + 4 * i) : 0xdeadbeef);
      fprintf(stderr, "\n");
      for (int r = 0; r < 8; r++) {   // a register holding the bad target is the pointer that was called through; show what it points to
        uint32_t v = rt_.cur->cpu->ctx.r[r];
        if (v > 0x10000 && rt_.g.mapped_len(v) >= 64) { fprintf(stderr, "[jit] BAD-JUMP r%d=%08x ->", r, v); for (int i = 0; i < 16; i++) fprintf(stderr, " %08x", rt_.g.at<uint32_t>(v + 4 * i)); fprintf(stderr, "\n"); }
      }
    }
    abort();
  }
  size_t n = cs_disasm(g_cs, code, std::min<size_t>(kBlockMaxInsns * 15, avail), eip, kBlockMaxInsns, &ins);
  if (n == 0) { fprintf(stderr, "[jit] cannot decode at 0x%08x\n", eip); exit(1); }
  // find the block extent: up to and including the first control transfer
  size_t cnt = 0;
  for (; cnt < n; cnt++) {
    unsigned id = ins[cnt].id;
    if (id == X86_INS_JMP || id == X86_INS_CALL || id == X86_INS_RET || is_jcc(id) || id == X86_INS_JECXZ || id == X86_INS_LOOP || id == X86_INS_INT3 || id == X86_INS_HLT) { cnt++; break; }
  }
  if (cnt > n) cnt = n;
  tr.ins = ins; tr.n = cnt; tr.start = eip;
  // liveness of flags after each instruction (backward pass)
  tr.live.assign(cnt + 1, 0);
  g_scan_spans.clear();
  uint32_t last_end = uint32_t(ins[cnt - 1].address + ins[cnt - 1].size);
  uint8_t out_live = 0;
  {
    const cs_insn& li = ins[cnt - 1];
    if (li.id == X86_INS_RET || li.id == X86_INS_CALL || (li.id == X86_INS_JMP && li.detail->x86.operands[0].type != X86_OP_IMM)) out_live = 0;
    else if (li.id == X86_INS_JMP) out_live = succ_live(this, rt_, uint32_t(li.detail->x86.operands[0].imm), 1);
    else if (is_jcc(li.id) || li.id == X86_INS_JECXZ || li.id == X86_INS_LOOP) out_live = succ_live(this, rt_, uint32_t(li.detail->x86.operands[0].imm), 1) | succ_live(this, rt_, last_end, 1);
    else out_live = succ_live(this, rt_, last_end, 0);
  }
  tr.live[cnt] = out_live;
  for (size_t i = cnt; i-- > 0;) tr.live[i] = uint8_t(flag_reads(&ins[i]) | (tr.live[i + 1] & ~flag_writes(&ins[i])));
  // live[i] above is "live BEFORE i"; the translator wants "live AFTER i"
  std::vector<uint8_t> after(cnt + 1);
  for (size_t i = 0; i < cnt; i++) after[i] = tr.live[i + 1];
  after[cnt] = out_live;
  tr.live = after;

  size_t room = 256 * 1024;
  if (cache_used_ + room > cache_size_) { fprintf(stderr, "[jit] code cache full\n"); exit(1); }
  write_begin();
  tr.a.reset(cache_ + cache_used_, room);
  Block* b = new Block;
  b->eip = eip; b->code = tr.a.p;
  b->deps = g_scan_spans;
  static const bool verify = getenv("GTA_JIT_VERIFY") != nullptr;
  if (verify) { b->snap.clear(); auto add = [&](uint32_t lo, uint32_t hi) { const uint8_t* p = rt_.g.ptr(lo); b->snap.insert(b->snap.end(), p, p + (hi - lo)); }; add(eip, ins[cnt - 1].address + ins[cnt - 1].size); for (auto& d : b->deps) add(d.first, d.second); }
  { static const bool init = [] { if (const char* e = getenv("GTA_JIT_HITS")) while (*e && g_jit_hit_n < 32) { g_jit_hit_addr[g_jit_hit_n++] = uint32_t(strtoul(e, nullptr, 16)); while (*e && *e != ',') e++; if (*e == ',') e++; } return true; }(); (void)init;   // dev: count block entries at the listed guest addresses (see samp_tick)
    for (int k = 0; k < g_jit_hit_n; k++) if (g_jit_hit_addr[k] == eip) { tr.a.mov_imm64(17, uint64_t(uintptr_t(&g_jit_hits[k]))); tr.a.ldr_w_i(16, 17, 0); tr.a.add_imm(16, 16, 1); tr.a.str_w_i(16, 17, 0); } }
  if (!watch_.empty()) {   // self-check: the guest bytes under a client-patched range (own code or flag-liveness lookahead) must still be what we translated
    std::vector<std::pair<uint32_t, uint32_t>> segs;
    auto grab = [&](uint32_t lo, uint32_t hi) { for (auto it = watch_.lower_bound({lo >= 256 ? lo - 256 : 0, 0}); it != watch_.end() && it->first < hi; ++it) { uint32_t l = std::max(lo, it->first), h = std::min(hi, it->second); if (l < h) segs.push_back({l, h}); } };
    grab(eip, last_end); for (auto& d : g_scan_spans) grab(d.first, d.second);
    std::sort(segs.begin(), segs.end());   // merge overlapping spans (several liveness lookahead spans cover the same watched range)
    { size_t w = 0; for (auto& sg : segs) { if (w && sg.first <= segs[w - 1].second) segs[w - 1].second = std::max(segs[w - 1].second, sg.second); else segs[w++] = sg; } segs.resize(w); }
    if (!segs.empty() && segs.size() <= 64) {
      Label ok; bool first = true;
      for (auto& sg : segs) for (uint32_t pos = sg.first; pos < sg.second; pos += 4) {
        uint32_t want; memcpy(&want, rt_.g.ptr(pos), 4); b->chk.push_back({pos, want});
        tr.a.mov_imm64(17, uint64_t(uintptr_t(rt_.g.ptr(pos)))); tr.a.ldr_w_i(16, 17, 0); tr.a.mov_imm(14, want); tr.a.eor_r(first ? 15 : 16, 16, 14);
        if (!first) tr.a.orr_r(15, 15, 16);
        first = false;
      }
      tr.a.cbz_label(15, ok);
      tr.a.mov_imm(16, eip); tr.a.str_w_i(16, XCTX, O_EIP); tr.a.movz(16, 2); tr.a.str_w_i(16, XCTX, O_REASON); tr.a.b_to(exit_stub_);
      tr.a.bind(ok);
    } else if (segs.size() > 64) { for (auto& sg : segs) inval_.push_back(sg); }
  }
  bool ended = false;
  size_t done = 0;
  for (size_t i = 0; i < cnt; i++) { uint8_t xo, xm; if (Tr::is_x87_opcode(&ins[i], &xo, &xm) && xo != 0x9b) tr.fp_block = true; }
  if (tr.fp_block) tr.fp_reload_top();
  for (size_t i = 0; i < cnt; i++) {
    tr.cur = i;
    bool ends = false;
    uint32_t* mark = tr.a.p;
    if (!tr.translate_one(&ins[i], &ends)) {
      tr.a.p = mark;   // discard any partial output for this instruction
      tr.emit_fallback_exit(uint32_t(ins[i].address));
      ended = true; done = i;
      break;
    }
    done = i + 1;
    if (ends) { ended = true; break; }
  }
  if (!ended) {   // ran out of decoded instructions: continue at the next one
    uint32_t next = uint32_t(ins[done - 1].address + ins[done - 1].size);
    tr.jump_to(next, uint32_t(ins[done - 1].address));
  }
  static const bool order_log = getenv("GTA_JIT_ORDER") != nullptr;   // dev: first-execution order of blocks (diff two runs to find where they diverge)
  if (order_log) fprintf(stderr, "[tr] %08x\n", eip);
  b->end = done ? uint32_t(ins[done - 1].address + ins[done - 1].size) : eip;
  b->ninsn = uint32_t(done);
  tr.emit_tails();
  size_t bytes = tr.a.size_bytes();
  cache_used_ += (bytes + 63) & ~size_t(63);
  b->hsize = uint32_t((bytes + 63) & ~size_t(63));
  blocks_[eip] = b;
  all_blocks_.push_back(b);
  if (!b->chk.empty()) variants_[eip].push_back(b);
  { auto idx = [&](uint32_t lo, uint32_t hi) { for (uint32_t k = lo >> 8; k <= (hi - 1) >> 8; k++) { auto& v = buckets_[k]; if (v.empty() || v.back() != b) v.push_back(b); } };
    idx(b->eip, std::max(b->end, b->eip + 1)); for (auto& d : b->deps) idx(d.first, d.second); }
  TblEntry& e = tbl_[eip & ((1u << kTblBits) - 1)];
  e.eip = eip; e.code = reinterpret_cast<uint64_t>(b->code);
  // chain waiting branch sites to this block
  auto pend = pending_.find(eip);
  if (pend != pending_.end()) {
    for (uint32_t* site : pend->second) *site = 0x14000000 | (uint32_t(b->code - site) & 0x03ffffff);
    pending_.erase(pend);
  }
  write_end(b->code, bytes);
  static const char* dump = getenv("GTA_JIT_DUMP");
  if (dump) {   // dev: GTA_JIT_DUMP=<hex guest eip> prints the host code generated for the block starting there
    if (strtoul(dump, nullptr, 16) == eip) {
      csh h; cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &h); cs_insn* hi = nullptr;
      size_t hn = cs_disasm(h, (const uint8_t*)b->code, bytes, uint64_t(uintptr_t(b->code)), 0, &hi);
      fprintf(stderr, "[jit-dump] guest %08x..%08x (%u insns) -> %zu host insns\n", b->eip, b->end, b->ninsn, hn);
      for (size_t k = 0; k < n && k < done; k++) fprintf(stderr, "  x86 %08x %s %s\n", unsigned(ins[k].address), ins[k].mnemonic, ins[k].op_str);
      for (size_t k = 0; k < hn; k++) fprintf(stderr, "  %s %s\n", hi[k].mnemonic, hi[k].op_str);
      cs_free(hi, hn); cs_close(&h);
    }
  }
  cs_free(ins, n);
  stats_blocks_++; stats_insns_ += done;
  return b;
}

struct SuccEntry { uint8_t live; std::vector<std::pair<uint32_t, uint32_t>> spans; };   // spans: every guest range the result depends on
static std::unordered_map<uint32_t, SuccEntry>& succ_cache() { static std::unordered_map<uint32_t, SuccEntry> c; return c; }
static uint8_t succ_live(Jit* j, Runtime& rt, uint32_t addr, int depth) {
  const size_t span0 = g_scan_spans.size();
  g_scan_spans.push_back({addr, addr + 150});
  auto& cache = succ_cache();
  if (depth == 0 || depth == 1) { auto it = cache.find(addr); if (it != cache.end()) { g_scan_spans.insert(g_scan_spans.end(), it->second.spans.begin(), it->second.spans.end()); return it->second.live; } }
  if (addr >= kThunkBase && addr < kThunkBase + kThunkSize) return 0;
  uint32_t avail = rt.g.mapped_len(addr);
  if (!avail) return F_ALL;   // a branch target outside guest memory: keep every flag live (running it is reported as a bad jump)
  cs_insn* ins = nullptr;
  size_t n = cs_disasm(g_cs, rt.g.ptr(addr), std::min<size_t>(10 * 15, avail), addr, 10, &ins);
  uint8_t live = 0, written = 0; bool resolved = false;
  for (size_t i = 0; i < n; i++) {
    uint8_t r = flag_reads(&ins[i]), w = flag_writes(&ins[i]);
    live |= r & ~written; written |= w;
    if ((written & F_ALL) == F_ALL) { resolved = true; break; }
    unsigned id = ins[i].id;
    if (id == X86_INS_RET || id == X86_INS_CALL || id == X86_INS_INT3 || id == X86_INS_HLT || (id == X86_INS_JMP && ins[i].detail->x86.operands[0].type != X86_OP_IMM)) { resolved = true; break; }
    if (id == X86_INS_JMP) { if (depth < 3) live |= succ_live(j, rt, uint32_t(ins[i].detail->x86.operands[0].imm), depth + 1) & ~written; else live |= F_ALL & ~written; resolved = true; break; }
    if (is_jcc(id) || id == X86_INS_JECXZ || id == X86_INS_LOOP) { if (depth < 3) live |= succ_live(j, rt, uint32_t(ins[i].detail->x86.operands[0].imm), depth + 1) & ~written; else live |= F_ALL & ~written; }
  }
  if (!resolved) live |= F_ALL & ~written;
  if (n) cs_free(ins, n);
  if (depth <= 1) cache[addr] = {live, std::vector<std::pair<uint32_t, uint32_t>>(g_scan_spans.begin() + span0, g_scan_spans.end())};
  return live;
}

void Jit::fallback_step(Thread& t) {
  Cpu& c = *t.cpu;
  Ctx& x = c.ctx;
  static const int regs[8] = {UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI};
  for (int i = 0; i < 8; i++) uc_reg_write(c.uc, regs[i], &x.r[i]);
  uint32_t ef = make_eflags(x);
  uc_reg_write(c.uc, UC_X86_REG_EFLAGS, &ef);
  uint32_t eip = x.eip;
  uc_reg_write(c.uc, UC_X86_REG_EIP, &eip);
  if (verbose_stats_) {
    cs_insn* ins = nullptr;
    if (cs_disasm(g_cs, rt_.g.ptr(eip), 15, eip, 1, &ins)) { { char k[64]; snprintf(k, sizeof k, "%s@%x", ins[0].mnemonic, eip); fallback_hist_[k]++; } cs_free(ins, 1); }
  }
  stats_fallbacks_++;
  // What the interpreter needs to hand over for this instruction (x87 stack / XMM0-7) is decoded once per address; the cached entry is only trusted while the code bytes are unchanged.
  struct FbInfo { uint8_t bytes[15]; bool x87, sse; };
  static std::unordered_map<uint32_t, FbInfo> fb_cache;
  FbInfo& fi = fb_cache[eip];
  if (memcmp(fi.bytes, rt_.g.ptr(eip), 15) != 0 || (!fi.x87 && !fi.sse && fi.bytes[0] == 0 && fi.bytes[1] == 0 && fi.bytes[2] == 0)) {
    memcpy(fi.bytes, rt_.g.ptr(eip), 15); fi.x87 = fi.sse = false;
    cs_insn* ins = nullptr;
    if (cs_disasm(g_cs, rt_.g.ptr(eip), 15, eip, 1, &ins)) {
      uint8_t xop = 0, xmr = 0;
      fi.x87 = Tr::is_x87_opcode(&ins[0], &xop, &xmr);
      for (int k = 0; k < ins[0].detail->x86.op_count; k++) { auto& q = ins[0].detail->x86.operands[k]; if (q.type == X86_OP_REG && q.reg >= X86_REG_XMM0 && q.reg <= X86_REG_XMM7) fi.sse = true; }
      cs_free(ins, 1);
    }
  }
  const bool x87 = fi.x87, sse = fi.sse;
  if (x87) {   // hand the x87 state to Unicorn
    uint16_t fpsw = uint16_t((x.fsw & 0x4700) | ((x.ftop >> 3) << 11)), fptag = 0, fpcw = x.fcw;
    uc_reg_write(c.uc, UC_X86_REG_FPSW, &fpsw); uc_reg_write(c.uc, UC_X86_REG_FPCW, &fpcw); uc_reg_write(c.uc, UC_X86_REG_FPTAG, &fptag);
    for (int i = 0; i < 8; i++) { uint8_t f80[10]; to_f80(x.st[((x.ftop >> 3) + i) & 7], f80); uc_reg_write(c.uc, UC_X86_REG_ST0 + i, f80); }
  }
  if (sse) for (int i = 0; i < 8; i++) uc_reg_write(c.uc, UC_X86_REG_XMM0 + i, x.xmm[i]);
  uc_err e = uc_emu_start(c.uc, eip, 0xfffffffe, 0, 1);
  if (sse && e == UC_ERR_OK) for (int i = 0; i < 8; i++) uc_reg_read(c.uc, UC_X86_REG_XMM0 + i, x.xmm[i]);
  if (e != UC_ERR_OK) {
    fprintf(stderr, "\n*** CPU fault in thread %u: %s at eip=0x%08x (interpreted instruction)\n", t.id, uc_strerror(e), eip);
    fprintf(stderr, "[fault] eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n[fault] stack:", x.r[0], x.r[1], x.r[2], x.r[3], x.r[4], x.r[5], x.r[6], x.r[7]);
    for (int i = 0; i < 12 && rt_.g.mapped_len(x.r[4] + 4 * i) >= 4; i++) fprintf(stderr, " %08x", rt_.g.at<uint32_t>(x.r[4] + 4 * i));
    fprintf(stderr, "\n");
    rt_.exiting = true; rt_.exit_code = 0xdead0003;
    // leave registers as they were for the dump
    return;
  }
  if (x87) {
    uint16_t fpsw = 0, fpcw = 0;
    uc_reg_read(c.uc, UC_X86_REG_FPSW, &fpsw); uc_reg_read(c.uc, UC_X86_REG_FPCW, &fpcw);
    x.ftop = ((fpsw >> 11) & 7) << 3; x.fsw = fpsw & 0x4700; x.fcw = fpcw;
    for (int i = 0; i < 8; i++) { uint8_t f80[10]; uc_reg_read(c.uc, UC_X86_REG_ST0 + i, f80); x.st[(((x.ftop >> 3) + i)) & 7] = from_f80(f80); }
  }
  for (int i = 0; i < 8; i++) uc_reg_read(c.uc, regs[i], &x.r[i]);
  uc_reg_read(c.uc, UC_X86_REG_EFLAGS, &ef);
  set_from_eflags(x, ef);
  uc_reg_read(c.uc, UC_X86_REG_EIP, &x.eip);
}

void Jit::flush() {
  for (Block* b : all_blocks_) delete b;
  all_blocks_.clear(); blocks_.clear(); pending_.clear(); variants_.clear(); buckets_.clear();
  memset(tbl_, 0, (size_t(1) << kTblBits) * sizeof(TblEntry));
  succ_cache().clear();
  cache_used_ = stubs_end_;
  flush_pending_ = false;
  stats_flushes_++;
}

uint32_t Jit::block_eip_at(uint64_t pc) const {
  for (const Block* b : all_blocks_) { uint64_t lo = reinterpret_cast<uint64_t>(b->code); if (pc >= lo && pc < lo + b->hsize) return b->eip; }
  return 0;
}

void Jit::describe_pc(uint64_t pc, const uint32_t* gregs, uint64_t fault_host_addr) const {
  for (const Block* b : all_blocks_) {
    uint64_t lo = reinterpret_cast<uint64_t>(b->code);
    if (pc < lo || pc >= lo + b->hsize) continue;
    fprintf(stderr, "faulting JIT block: guest [%08x, %08x) %u insns, host offset +0x%llx of %u bytes\n", b->eip, b->end, b->ninsn, (unsigned long long)(pc - lo), b->hsize);
    if (!gregs) return;
    // Which guest instruction? The one whose effective address (from the registers at the fault) equals the faulting guest address.
    uint64_t gaddr = fault_host_addr - reinterpret_cast<uint64_t>(rt_.g.base);
    static const x86_reg rmap[8] = {X86_REG_EAX, X86_REG_ECX, X86_REG_EDX, X86_REG_EBX, X86_REG_ESP, X86_REG_EBP, X86_REG_ESI, X86_REG_EDI};
    auto rv = [&](x86_reg r, uint32_t& v) { for (int k = 0; k < 8; k++) if (rmap[k] == r) { v = gregs[k]; return true; } return false; };
    csh h; if (cs_open(CS_ARCH_X86, CS_MODE_32, &h) != CS_ERR_OK) return;
    cs_option(h, CS_OPT_DETAIL, CS_OPT_ON);
    cs_insn* in = nullptr; size_t n = cs_disasm(h, rt_.g.ptr(b->eip), b->end - b->eip, b->eip, 0, &in);
    int found = 0;
    for (size_t k = 0; k < n; k++) {
      for (int o = 0; o < in[k].detail->x86.op_count; o++) {
        const cs_x86_op& op = in[k].detail->x86.operands[o];
        if (op.type != X86_OP_MEM || op.mem.segment != X86_REG_INVALID) continue;
        uint32_t ea = (uint32_t)op.mem.disp, v = 0;
        if (op.mem.base != X86_REG_INVALID) { if (!rv(op.mem.base, v)) continue; ea += v; }
        if (op.mem.index != X86_REG_INVALID) { if (!rv(op.mem.index, v)) continue; ea += v * op.mem.scale; }
        if (ea != (uint32_t)gaddr) continue;
        found++;
        fprintf(stderr, "FAULTING GUEST INSN %08x: %s %s  -> %s guest address 0x%08x", in[k].address, in[k].mnemonic, in[k].op_str, o == 0 && in[k].detail->x86.op_count > 1 ? "write to/access of" : "access of", ea);
        if (ea < 0x10000) fprintf(stderr, "  (NULL pointer + 0x%x%s%s)", ea, op.mem.base != X86_REG_INVALID ? ", base " : "", op.mem.base != X86_REG_INVALID ? cs_reg_name(h, op.mem.base) : "");
        fprintf(stderr, "\n");
      }
    }
    if (!found) fprintf(stderr, "no instruction in the block has effective address 0x%08x with the final registers; block disassembly:\n", (uint32_t)gaddr);
    if (!found) for (size_t k = 0; k < n; k++) fprintf(stderr, "  %08x  %s %s\n", in[k].address, in[k].mnemonic, in[k].op_str);
    if (in) cs_free(in, n);
    cs_close(&h);
    return;
  }
  fprintf(stderr, "faulting host pc 0x%llx is not in a JIT block\n", (unsigned long long)pc);
}

// Turn the entry of every cached block overlapping a rewritten range into "re-dispatch at my eip" (branches already chained to it land there) and
// forget it; its code bytes stay in the cache until the next full flush.
void Jit::verify_blocks() {   // dev: any live block whose guest bytes changed since translation was missed by the invalidation
  static const bool on = getenv("GTA_JIT_VERIFY") != nullptr; static int calls = 0; if (!on || ++calls % 50) return;
  int bad = 0;
  for (Block* b : all_blocks_) {
    if (b->snap.empty() || b->dead || !b->chk.empty()) continue;
    size_t off = 0; bool diff = false; uint32_t at = 0;
    auto chk = [&](uint32_t lo, uint32_t hi) { const uint8_t* p = rt_.g.ptr(lo); for (uint32_t i = 0; i < hi - lo && !diff; i++) if (p[i] != b->snap[off + i]) { diff = true; at = lo + i; } off += hi - lo; };
    size_t own = b->snap.size(); for (auto& d : b->deps) own -= d.second - d.first;
    chk(b->eip, b->eip + uint32_t(own));
    for (auto& d : b->deps) if (!diff) chk(d.first, d.second);
    if (diff && bad++ < 8) fprintf(stderr, "[jit-verify] STALE block %08x..%08x: byte at %08x changed without invalidation (watched=%d watch_n=%zu deps=%zu)\n", b->eip, b->end, at, int(watched(at, 1)), watch_.size(), b->deps.size());
  }
  if (bad) fprintf(stderr, "[jit-verify] %d stale blocks\n", bad);
}

void Jit::apply_invalidations() {
  std::vector<Block*> dead;
  for (auto& r : inval_) {
    if (r.second - r.first > (1u << 20)) { flush_pending_ = true; continue; }
    for (uint32_t k = r.first >> 8; k <= (r.second - 1) >> 8; k++) {
      auto it = buckets_.find(k);
      if (it == buckets_.end()) continue;
      for (Block* b : it->second) {
        if (b->dead) continue;
        bool hit = b->eip < r.second && b->end > r.first;   // own bytes, or the successor bytes its flag-liveness analysis read
        for (size_t i = 0; !hit && i < b->deps.size(); i++) hit = b->deps[i].first < r.second && b->deps[i].second > r.first;
        if (hit) { b->dead = true; dead.push_back(b); }
      }
    }
  }
  inval_.clear();
  succ_cache().clear();
  if (dead.empty()) { verify_blocks(); return; }
  std::vector<std::pair<uint32_t*, uint32_t*>> hosts;
  write_begin();
  for (Block* b : dead) {
    A64 as; as.reset(b->code, 64);
    as.mov_imm(16, b->eip); as.str_w_i(16, XCTX, O_EIP); as.b_to(exit_stub_);   // chained branches that still land here re-dispatch at the block's eip
    auto bi = blocks_.find(b->eip);
    if (bi != blocks_.end() && bi->second == b) blocks_.erase(bi);
    TblEntry& e = tbl_[b->eip & ((1u << kTblBits) - 1)];
    if (e.eip == b->eip) { e.eip = 0; e.code = 0; }
    hosts.push_back({b->code, b->code + b->hsize / 4});
  }
  for (auto it = pending_.begin(); it != pending_.end();) {   // branch sites inside dead blocks must not be chained later
    auto& v = it->second;
    v.erase(std::remove_if(v.begin(), v.end(), [&](uint32_t* s) { for (auto& h : hosts) if (s >= h.first && s < h.second) return true; return false; }), v.end());
    it = v.empty() ? pending_.erase(it) : std::next(it);
  }
  pthread_jit_write_protect_np(1);
  for (Block* b : dead) sys_icache_invalidate(b->code, 64);
  stats_flushes_++;
  verify_blocks();
}

// A block's prologue found the watched guest bytes differ from what it was translated from: run the variant that matches, translating one if
// this content has not been seen yet.
void Jit::pick_variant(uint32_t eip) {
  Block* hit = nullptr;
  auto vi = variants_.find(eip);
  if (vi != variants_.end())
    for (Block* v : vi->second) {
      if (v->dead) continue;
      bool ok = true;
      for (auto& c : v->chk) { uint32_t cur; memcpy(&cur, rt_.g.ptr(c.first), 4); if (cur != c.second) { ok = false; break; } }
      if (ok) { hit = v; break; }
    }
  if (!hit) { translate(eip); return; }
  blocks_[eip] = hit;
  TblEntry& e = tbl_[eip & ((1u << kTblBits) - 1)];
  e.eip = eip; e.code = reinterpret_cast<uint64_t>(hit->code);
}

void Jit::run(Thread& t, uint32_t stop_eip) {
  Ctx& c = t.cpu->ctx;
  if (!again_.empty()) { inval_.insert(inval_.end(), again_.begin(), again_.end()); again_.clear(); }
  if (verbose_stats_) { static uint64_t last = 0; uint64_t now = rt_.now_ms(); if (now - last > 10000) { last = now; dump_stats(); } }
  static const bool dump_map = getenv("GTA_JIT_MAP") != nullptr;   // dev: host code address -> guest block table, to symbolise `sample` output
  if (dump_map) {
    static uint64_t last = 0; uint64_t now = rt_.now_ms();
    if (now - last > 8000) {
      last = now;
      if (FILE* f = fopen("/tmp/jitmap.txt", "w")) { for (Block* b : all_blocks_) fprintf(f, "%llx %x %x %u\n", (unsigned long long)(uintptr_t)b->code, b->eip, b->end, b->ninsn); fclose(f); }
    }
  }
  c.budget = kSliceBudget;
  for (;;) {
    if (cache_used_ > (cache_size_ / 4) * 3) flush_pending_ = true;   // selective invalidation leaves dead code behind
    if (flush_pending_) flush();
    else if (!inval_.empty()) apply_invalidations();
    uint32_t eip = c.eip;
    if (stop_eip && eip == stop_eip) return;
    if (eip >= kThunkBase && eip < kThunkBase + kThunkSize) {
      if (rt_.on_thunk(eip)) return;
      continue;
    }
    if (c.exit_reason == 2) {   // a block's prologue found the guest bytes it was translated from have changed (client patch toggled without notice)
      c.exit_reason = 0;
      pick_variant(eip);
      continue;
    }
    if (c.exit_reason == 1) {
      c.exit_reason = 0;
      fallback_step(t);
      if (rt_.exiting) return;
      continue;
    }
    // the direct-mapped table the generated code uses for indirect jumps is also the fast path here (returns from API thunks land on it)
    const TblEntry& te = tbl_[eip & ((1u << kTblBits) - 1)];
    uint32_t* code;
    if (!check_mode && te.eip == eip && te.code) code = reinterpret_cast<uint32_t*>(te.code);
    else {
      Block* b = lookup(eip);
      if (!b) b = translate(eip);
      if (check_mode && !check_block(t, b)) { rt_.exiting = true; rt_.exit_code = 0xdead0005; return; }
      code = b->code;
      if (!check_mode) { TblEntry& ne = tbl_[eip & ((1u << kTblBits) - 1)]; ne.eip = eip; ne.code = reinterpret_cast<uint64_t>(code); }   // refill, so the next indirect jump / thunk return to this address hits
    }
    c.exit_reason = 0;
    enter_(&c, code);
    if (c.budget < 0) { c.budget = kSliceBudget; return; }
  }
}

bool Jit::check_block(Thread&, Block*) { return true; }   // lockstep checker is added separately

void Jit::attach(Ctx& c, uint32_t fs_base) {
  c.base = reinterpret_cast<uint64_t>(rt_.g.base);
  c.tbl = reinterpret_cast<uint64_t>(tbl_);
  c.fs_base = fs_base;
  c.budget = kSliceBudget;
  c.fcw = 0x37f; c.fsw = 0; c.ftag = 0; c.ftop = 0;
}

void Jit::dump_stats() {
  fprintf(stderr, "[jit] blocks=%llu translated-insns=%llu fallbacks=%llu flushes=%llu\n", (unsigned long long)stats_blocks_, (unsigned long long)stats_insns_, (unsigned long long)stats_fallbacks_, (unsigned long long)stats_flushes_);
  if (!fallback_hist_.empty()) {
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto& [m, c] : fallback_hist_) v.push_back({c, m});
    std::sort(v.rbegin(), v.rend());
    fprintf(stderr, "[jit] interpreted instructions:");
    for (size_t i = 0; i < v.size() && i < 25; i++) fprintf(stderr, " %s=%llu", v[i].second.c_str(), (unsigned long long)v[i].first);
    fprintf(stderr, "\n");
  }
}

std::vector<std::pair<uint64_t, std::string>> jit_top_sse(size_t n) {   // the most executed host-run SSE instructions (mnemonic@address)
  std::vector<std::pair<uint64_t, std::string>> v;
  for (auto& x : g_sse_pool) if (x.hits) { char k[40]; snprintf(k, sizeof k, "%s@%x", x.name, x.addr); v.push_back({x.hits, k}); }
  std::sort(v.rbegin(), v.rend());
  if (v.size() > n) v.resize(n);
  return v;
}

void jit_create(Runtime& rt) { g_jit = new Jit(rt); }

}  // namespace gta
