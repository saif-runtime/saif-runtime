// Guest CPU context shared between the JIT's generated code, the dispatcher and the API handlers.
#pragma once
#include <cstddef>
#include <cstdint>

namespace gta {

constexpr uint32_t kThunkBase = 0x7f000000, kThunkSize = 0x100000;

// Generated code addresses these fields by offset (see static_asserts in jit.cpp).
struct alignas(64) Ctx {
  uint32_t r[8];         // 0   eax ecx edx ebx esp ebp esi edi (valid whenever generated code is not running)
  uint32_t eip;          // 32  next guest eip when generated code returns to the dispatcher
  uint32_t nzcv;         // 36  host NZCV (bits 31..28): N=SF Z=ZF C=!CF V=OF
  uint32_t lastres;      // 40  result of the last flag-setting op (PF = even parity of its low byte)
  uint32_t fs_base;      // 44  TEB address
  uint32_t df;           // 48
  int32_t budget;        // 52  decremented on backward edges / indirect jumps; <0 = time slice over
  uint32_t exit_reason;  // 56  0 = just dispatch eip, 1 = interpret the instruction at eip with Unicorn
  uint32_t pad0;         // 60
  uint64_t base;         // 64  guest memory base
  uint64_t tbl;          // 72  block lookup table (see jit.cpp)
  double st[8];          // 80  x87 registers (physical, indexed by (top + i) & 7)
  uint32_t ftop;         // 144 x87 TOP * 8 (byte offset into st[])
  uint16_t fcw, fsw;     // 148, 150
  uint32_t ftag;         // 152 bit i set = physical register i is valid
  uint32_t pad1;         // 156
  alignas(16) uint8_t xmm[8][16];  // 160 SSE registers
};

}  // namespace gta
