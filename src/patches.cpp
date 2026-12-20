// Small in-memory patches applied to the guest image after it is loaded (the game install is never modified on disk).
// Every patch checks the original bytes first, so a different gta_sa.exe build is left alone.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <vector>

#include "guest.h"
#include "win32.h"

namespace gta {

// Native version of the game's edge-pair set toggle (gta_sa.exe 0x70fa70, ~10% of main-thread time through its O(n) scan under the JIT).
// Register convention of the original: ecx = pair array (uint16 a,b), edx = &uint16 count, edi = a, [esp+4] = b, caller cleans the stack.
// If the pair (a,b)/(b,a) is present it is removed (replaced by the last pair), otherwise appended. Returns the index found / old count in eax.
API("saif", EdgeToggle, -1) {
  Cpu& c = rt.cpu();
  uint32_t arr = c.reg(UC_X86_REG_ECX), cnt_p = c.reg(UC_X86_REG_EDX);
  uint16_t a = uint16_t(c.reg(UC_X86_REG_EDI)), b = uint16_t(rt.arg(0));
  if (!arr || cnt_p < 0x10000) return 0;   // null-page guard like the other handlers
  uint16_t* cnt = (uint16_t*)rt.g.ptr(cnt_p);
  uint16_t* p = (uint16_t*)rt.g.ptr(arr);
  uint32_t n = *cnt;
  for (uint32_t i = 0; i < n; i++) {
    if ((p[2 * i] == a && p[2 * i + 1] == b) || (p[2 * i] == b && p[2 * i + 1] == a)) {
      if (n > 1) { p[2 * i] = p[2 * n - 2]; p[2 * i + 1] = p[2 * n - 1]; }
      (*cnt)--;
      return i;
    }
  }
  p[2 * n] = a; p[2 * n + 1] = b;
  (*cnt)++;
  return n;
});

// Native version of the CRT's _stricmp core (gta_sa.exe 0x82abc0, cdecl a, b; ASCII fold; returns -1/0/1). The game's name lookups (animation
// blocks, models, TXDs) run it thousands of times in a row, which froze the main thread for seconds when spawning on SA-MP servers.
API("saif", StrICmp, -2) {
  uint32_t pa = rt.arg(0), pb = rt.arg(1);
  if (pa < 0x10000 || pb < 0x10000) return 0;
  const uint8_t* a = rt.g.ptr(pa); const uint8_t* b = rt.g.ptr(pb);
  for (;; a++, b++) {
    uint8_t x = *a, y = *b;
    if (x != y) {
      uint8_t lx = uint8_t(x - 'A') < 26 ? x + 0x20 : x, ly = uint8_t(y - 'A') < 26 ? y + 0x20 : y;
      if (lx != ly) return lx < ly ? uint32_t(-1) : 1;
    }
    if (!y) return 0;
  }
});

// Native CAnimManager::GetAnimationBlock(const char* name) (gta_sa.exe 0x4d3940): linear search of the 0x20-byte block records at 0xb5d4a0 (count at
// 0xb4ea30) by case-insensitive name; the script opcodes REQUEST_ANIMATION/HAS_ANIMATION_LOADED call it per poll. Returns the record or null.
API("saif", GetAnimBlock, -1) {
  uint32_t name_p = rt.arg(0), n = rt.g.at<uint32_t>(0xb4ea30);
  if (name_p < 0x10000) return 0;
  const char* name = reinterpret_cast<const char*>(rt.g.ptr(name_p));
  for (uint32_t i = 0; i < n && i < 4096; i++) {
    uint32_t rec = 0xb5d4a0 + i * 0x20;
    if (!strcasecmp(reinterpret_cast<const char*>(rt.g.ptr(rec)), name)) return rec;
  }
  return 0;
});

struct GuestPatch { uint32_t va; std::vector<uint8_t> expect, replace; const char* what; };

void apply_guest_patches(Runtime& rt) {
  // The front-end draws its own arrow/hand cursor sprite at its internal mouse position; the host shows the real macOS cursor
  // instead (platform_sdl.mm), so the game's sprite would be a second, differently-scaled cursor. Skip both draw variants:
  // jump straight to the function epilogue at 0x57c12d (hand variant) / 0x57c12d via 0x57c135 (arrow variant).
  static const GuestPatch patches[] = {
    {0x57c043, {0xdb, 0x44, 0x24, 0x10, 0x68}, {0xe9, 0xe5, 0x00, 0x00, 0x00}, "front-end hand cursor"},   // jmp 0x57c12d
    {0x57c135, {0xdb, 0x86, 0xbc, 0x00, 0x00, 0x00}, {0xeb, 0xf6, 0x90, 0x90, 0x90, 0x90}, "front-end arrow cursor"},   // jmp 0x57c12d
  };
  if (getenv("GTA_UNCAP")) {   // benchmarking: drop the game's 14 ms minimum frame time (the spin in 0x53e920) to expose real capacity
    uint8_t* m = rt.g.ptr(0x53e94a);
    if (m[0] == 0x83 && m[1] == 0xf8 && m[2] == 0x0e && m[3] == 0x72) m[2] = 0;
    else fprintf(stderr, "[patch] GTA_UNCAP: bytes differ, not applied\n");
  }
  if (!getenv("GTA_NO_INTRINSICS")) {   // hot guest functions replaced by native handlers (byte-checked like the other patches)
    static const uint8_t edge_fn[] = {0x53, 0x0f, 0xb7, 0x1a, 0x55, 0x66, 0x8b, 0x6c, 0x24, 0x0c, 0x33, 0xc0};   // push ebx; movzx ebx,[edx]; push ebp; mov bp,[esp+0xc]; xor eax,eax
    uint8_t* m = rt.g.ptr(0x70fa70);
    if (!memcmp(m, edge_fn, sizeof edge_fn)) {
      uint32_t t = rt.make_thunk("saif", "EdgeToggle");
      m[0] = 0xe9; uint32_t rel = t - (0x70fa70 + 5); memcpy(m + 1, &rel, 4);
    } else fprintf(stderr, "[patch] edge toggle intrinsic: bytes differ, not applied\n");
  }
  if (!getenv("GTA_NO_INTRINSICS")) {
    static const uint8_t cmp_fn[] = {0x55, 0x8b, 0xec, 0x57, 0x56, 0x53, 0x8b, 0x75, 0x0c, 0x8b, 0x7d, 0x08, 0xb0, 0xff};   // push ebp; mov ebp,esp; push edi/esi/ebx; mov esi,[ebp+c]; mov edi,[ebp+8]; mov al,ff
    uint8_t* m = rt.g.ptr(0x82abc0);
    if (!memcmp(m, cmp_fn, sizeof cmp_fn)) {
      uint32_t t = rt.make_thunk("saif", "StrICmp");
      m[0] = 0xe9; uint32_t rel = t - (0x82abc0 + 5); memcpy(m + 1, &rel, 4);
    } else fprintf(stderr, "[patch] stricmp intrinsic: bytes differ, not applied\n");
  }
  if (!getenv("GTA_NO_INTRINSICS")) {
    // The first 5 bytes at 0x4d3940 (jmp 4017fa, a trampoline) must stay intact: a stub at 0x156f044 reads the dword at
    // 0x4d3940 to compute a return target (searchlight creation, 0x493420), so patching there sent "Reuniting the Families" to 0xc03f4000.
    // Hook the real body at 0x4d3945 instead (the trampoline enters it with a normal stack).
    static const uint8_t blk_fn[] = {0x53, 0x56, 0x33, 0xf6, 0x85, 0xc0, 0x57, 0x7e, 0x24};   // push ebx; push esi; xor esi,esi; test eax,eax; push edi; jle
    uint8_t* m = rt.g.ptr(0x4d3945);
    if (!memcmp(m, blk_fn, sizeof blk_fn)) {
      uint32_t t = rt.make_thunk("saif", "GetAnimBlock");
      m[0] = 0xe9; uint32_t rel = t - (0x4d3945 + 5); memcpy(m + 1, &rel, 4);
    } else fprintf(stderr, "[patch] anim block lookup intrinsic: bytes differ, not applied\n");
  }
  for (auto& p : patches) {
    uint8_t* m = rt.g.ptr(p.va);
    if (memcmp(m, p.expect.data(), p.expect.size()) != 0) { fprintf(stderr, "[patch] %s: bytes at 0x%x differ, not applied\n", p.what, p.va); continue; }
    memcpy(m, p.replace.data(), p.replace.size());
  }
}

}  // namespace gta
