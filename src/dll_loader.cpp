// Loads extra 32-bit PE DLLs into the guest before the exe starts (used for the SA-MP client, docs/MULTIPLAYER.md).
// The image is relocated into the VirtualAlloc area, imports are bound to HLE thunks (or to exports of other guest DLLs),
// and DllMain(DLL_PROCESS_ATTACH) runs on the main thread ahead of the exe entry point, like an injected LoadLibrary would.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "guest.h"
#include "win32.h"

namespace gta {

static std::vector<std::unique_ptr<GuestModule>>& mods() { static std::vector<std::unique_ptr<GuestModule>> m; return m; }

// wsock32.dll numbers its first exports differently from ws2_32.dll (10 inet_addr, 11 inet_ntoa, 12 ioctlsocket): map its ordinals to names.
static const char* wsock32_name(unsigned ord) {
  static const char* low[] = {nullptr, "accept", "bind", "closesocket", "connect", "getpeername", "getsockname", "getsockopt", "htonl", "htons",
                              "inet_addr", "inet_ntoa", "ioctlsocket", "listen", "ntohl", "ntohs", "recv", "recvfrom", "select", "send", "sendto",
                              "setsockopt", "shutdown", "socket"};
  if (ord < sizeof low / sizeof *low) return low[ord];
  switch (ord) {
    case 51: return "gethostbyaddr"; case 52: return "gethostbyname"; case 53: return "getprotobyname"; case 54: return "getprotobynumber";
    case 55: return "getservbyname"; case 56: return "getservbyport"; case 57: return "gethostname";
    case 111: return "WSAGetLastError"; case 112: return "WSASetLastError"; case 115: return "WSAStartup"; case 116: return "WSACleanup";
    case 151: return "__WSAFDIsSet";
  }
  return nullptr;
}

static std::string mod_key(std::string n) {
  n = lower(n);
  auto slash = n.find_last_of("\\/");
  if (slash != std::string::npos) n = n.substr(slash + 1);
  for (const char* ext : {".dll", ".asi", ".cleo"}) {
    size_t l = strlen(ext);
    if (n.size() > l && n.compare(n.size() - l, l, ext) == 0) { n.resize(n.size() - l); break; }
  }
  return n;
}

// Implicit TLS (__declspec(thread), the MSVC CRT's own per-thread state): fs:[0x2c] points at an array of per-module blocks, one slot per module's TLS index.
struct TlsBlock { uint32_t start, init_size, total, index; };
static std::vector<TlsBlock>& tls_blocks() { static std::vector<TlsBlock> v; return v; }
static void tls_populate(Runtime& rt, uint32_t teb, const TlsBlock& tb) {
  uint32_t block = rt.g.heap_alloc(tb.total ? tb.total : 4);
  memcpy(rt.g.ptr(block), rt.g.ptr(tb.start), tb.init_size);
  rt.g.at<uint32_t>(teb + kTlsArrayOffset + 4 * tb.index) = block;
}
void tls_init_thread(Runtime& rt, uint32_t teb) {
  rt.g.at<uint32_t>(teb + 0x2c) = teb + kTlsArrayOffset;
  for (auto& tb : tls_blocks()) tls_populate(rt, teb, tb);
}

bool code_may_change() { return !mods().empty(); }

GuestModule* guest_module_find(const std::string& name) {
  std::string k = mod_key(name), l = lower(name);
  bool want_dll = l.size() > 4 && l.compare(l.size() - 4, 4, ".dll") == 0;
  for (auto& m : mods()) {
    if (m->name != k) continue;
    std::string g = lower(m->guest_path);
    bool is_plugin = (g.size() > 4 && g.compare(g.size() - 4, 4, ".asi") == 0) || (g.size() > 5 && g.compare(g.size() - 5, 5, ".cleo") == 0);
    if (want_dll && is_plugin) continue;   // audio.dll is not audio.asi
    return m.get();
  }
  return nullptr;
}
GuestModule* guest_module_at_address(uint32_t a) { for (auto& m : mods()) if (a >= m->base && a < m->base + m->size) return m.get(); return nullptr; }
std::vector<uint32_t> guest_module_bases() { std::vector<uint32_t> v; for (auto& m : mods()) v.push_back(m->base); return v; }
GuestModule* guest_module_at(uint32_t base) {
  for (auto& m : mods()) if (m->base == base) return m.get();
  return nullptr;
}

uint32_t guest_proc(Runtime& rt, GuestModule& m, const std::string& name) {
  uint32_t ed = m.pe.export_rva;
  if (!ed) return 0;
  uint8_t* b = rt.g.ptr(m.base);
  auto u32 = [&](uint32_t rva) { uint32_t v; memcpy(&v, b + rva, 4); return v; };
  auto u16 = [&](uint32_t rva) { uint16_t v; memcpy(&v, b + rva, 2); return v; };
  uint32_t ord_base = u32(ed + 16), nfunc = u32(ed + 20), nnames = u32(ed + 24);
  uint32_t funcs = u32(ed + 28), names = u32(ed + 32), ords = u32(ed + 36);
  uint32_t idx = 0xffffffff;
  if (!name.empty() && name[0] == '#') idx = uint32_t(atoi(name.c_str() + 1)) - ord_base;
  else for (uint32_t i = 0; i < nnames; i++)
    if (name == (const char*)(b + u32(names + 4 * i))) { idx = u16(ords + 2 * i); break; }
  if (idx >= nfunc) return 0;
  return m.base + u32(funcs + 4 * idx);
}

bool guest_dll_load(Runtime& rt, const std::string& path, std::string& err) {
  auto m = std::make_unique<GuestModule>();
  if (!m->pe.load(path, err)) return false;
  PeImage& pe = m->pe;
  if (!pe.is_dll) { err = path + " is not a DLL"; return false; }
  size_t slash = path.find_last_of('/');
  m->name = mod_key(slash == std::string::npos ? path : path.substr(slash + 1));
  m->size = pe.size_of_image;
  {   // C:\GTA\<path below the game dir>, like the file would have on a Windows install
    const std::string& gd = rt.vfs.game_dir_;
    const std::string ov = rt.vfs.overlay_path("/GTA");   // a file the guest wrote itself (a mod's live copy of its own DLL) lives in the overlay but is still C:\GTA\... to the guest
    std::string rel = path.compare(0, gd.size(), gd) == 0 ? path.substr(gd.size()) : path.compare(0, ov.size(), ov) == 0 ? path.substr(ov.size()) : "/" + path.substr(slash == std::string::npos ? 0 : slash + 1);
    for (char& c : rel) if (c == '/') c = '\\';
    m->guest_path = Vfs::kRoot + rel;
  }
  m->base = rt.g.virtual_alloc(0, pe.size_of_image);
  m->entry = pe.entry_rva ? m->base + pe.entry_rva : 0;
  pe.map_into(rt.g.ptr(m->base));

  // base relocations
  uint32_t delta = m->base - pe.image_base;
  if (delta && pe.reloc_rva) {
    uint8_t* b = rt.g.ptr(m->base);
    uint32_t off = 0, n = 0;
    while (off + 8 <= pe.reloc_size) {
      uint32_t page, blk;
      memcpy(&page, b + pe.reloc_rva + off, 4); memcpy(&blk, b + pe.reloc_rva + off + 4, 4);
      if (blk < 8) break;
      for (uint32_t i = 8; i + 2 <= blk; i += 2) {
        uint16_t e; memcpy(&e, b + pe.reloc_rva + off + i, 2);
        if ((e >> 12) == 3) { uint32_t v; memcpy(&v, b + page + (e & 0xfff), 4); v += delta; memcpy(b + page + (e & 0xfff), &v, 4); n++; }
      }
      off += blk;
    }
    fprintf(stderr, "[dll] %s: base 0x%08x, %u relocations\n", m->name.c_str(), m->base, n);
  } else if (delta) { err = "image needs relocation but has none"; return false; }

  if (pe.tls_dir_rva) {
    uint8_t* b = rt.g.ptr(m->base);
    auto u32 = [&](uint32_t off) { uint32_t v; memcpy(&v, b + pe.tls_dir_rva + off, 4); return v; };
    uint32_t start = u32(0), end = u32(4), index_va = u32(8), zero = u32(16);
    if (tls_blocks().size() >= kTlsSlots) { err = "too many TLS modules"; return false; }
    TlsBlock tb{start, end - start, end - start + zero, uint32_t(tls_blocks().size())};
    rt.g.at<uint32_t>(index_va) = tb.index;
    tls_blocks().push_back(tb);
    for (auto& t : rt.threads) tls_populate(rt, t->teb, tb);
  }

  // imports
  for (auto& im : pe.imports) {
    std::string dll = mod_key(im.dll);
    std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
    if (dll == "wsock32") {   // same implementation as ws2_32, different ordinals
      dll = "ws2_32";
      if (im.name.empty()) { const char* n = wsock32_name(im.ordinal); if (n) name = n; }
    }
    if (dll == "bass" && name == "BASS_Init" && m->name == "samp") name = "BASS_Init@samp";   // see win32_extra.cpp
    uint32_t slot = m->base + (im.iat_va - pe.image_base), target = 0;
    if (dll == "msvcrt") target = msvcrt_data(rt, name);   // data imports (_iob, __mb_cur_max, ...) point at variables, not code
    if (!target) if (GuestModule* other = guest_module_find(dll)) target = guest_proc(rt, *other, name);
    if (!target) target = rt.make_thunk(dll, name);
    rt.g.at<uint32_t>(slot) = target;
  }
  fprintf(stderr, "[dll] loaded %s at 0x%08x (%u imports, entry 0x%08x)\n", m->name.c_str(), m->base, (unsigned)pe.imports.size(), m->entry);
  mods().push_back(std::move(m));
  return true;
}

// DllMain(hinst, DLL_PROCESS_ATTACH, 0) for module `i`, returning into the DllInitNext thunk.
static uint32_t g_init_stub = 0;
static size_t g_init_idx = 0;
static void push_dllmain(Runtime& rt, Thread& t, uint32_t esp, GuestModule& m) {
  uint32_t sp = esp;
  sp -= 4; rt.g.at<uint32_t>(sp) = 0;
  sp -= 4; rt.g.at<uint32_t>(sp) = 1;
  sp -= 4; rt.g.at<uint32_t>(sp) = m.base;
  sp -= 4; rt.g.at<uint32_t>(sp) = g_init_stub;
  t.cpu->set_reg(UC_X86_REG_ESP, sp);
  t.cpu->set_reg(UC_X86_REG_EIP, m.entry);
}

// Modules loaded before the exe starts; DLLs that these load later (CLEO's plugins) get their DllMain from LoadLibrary, not from this chain.
static std::vector<GuestModule*> g_init_todo;

void guest_dlls_prestart(Runtime& rt, Thread& main) {
  std::vector<GuestModule*>& todo = g_init_todo;
  for (auto& m : mods()) if (m->entry) todo.push_back(m.get());
  // On Windows the ASI loader runs inside the exe's import chain, so every ASI's DllMain (and its code patches) happens before the SA-MP launcher injects
  // samp.dll. samp.dll's own patches must therefore be applied last: it overwrites ranges that mods also patch (the Widescreen Fix's jump at 0x745b96 inside
  // the NOPed 0x745b87-0x745bca block), and in the other order the mod's opcode byte lands on a NOP operand and the video-mode loop jumps backwards forever.
  std::stable_partition(todo.begin(), todo.end(), [](GuestModule* m) { return m->name != "samp"; });
  if (todo.empty()) return;
  g_init_stub = rt.make_thunk("internal", "DllInitNext");
  rt.thunks[g_init_stub].fn = [](Runtime& rt) -> uint32_t {
    std::vector<GuestModule*>& todo = g_init_todo;
    uint32_t eax = rt.cpu().reg(UC_X86_REG_EAX), esp = rt.cpu().esp();   // esp is back at [exitThunk][param]
    fprintf(stderr, "[dll] DllMain(%s) returned %u\n", todo[g_init_idx]->name.c_str(), eax);
    if (++g_init_idx < todo.size()) {
      GuestModule& m = *todo[g_init_idx];
      uint32_t sp = esp - 16;
      rt.g.at<uint32_t>(sp) = g_init_stub; rt.g.at<uint32_t>(sp + 4) = m.base; rt.g.at<uint32_t>(sp + 8) = 1; rt.g.at<uint32_t>(sp + 12) = 0;
      rt.jump_to(m.entry, sp);
    } else rt.jump_to(rt.pe.image_base + rt.pe.entry_rva, esp);
    return 0;
  };
  rt.thunks[g_init_stub].nargs = 0;
  g_init_idx = 0;
  push_dllmain(rt, main, main.cpu->esp(), *todo[0]);
}

}  // namespace gta
