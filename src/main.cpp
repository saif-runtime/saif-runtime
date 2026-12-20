#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "analytics.h"
#include "devserver.h"
#include "guest.h"
#include "jit.h"
#include "launcher.h"
#include "log.h"
#include "platform.h"

using namespace gta;
namespace gta { void jit_create(Runtime&); Jit* jit_instance(); void gfx_metal_install(); }
static Runtime* g_rt = nullptr;

static void dump_pe(const char* path) {
  PeImage pe;
  std::string err;
  if (!pe.load(path, err)) { fprintf(stderr, "error: %s\n", err.c_str()); exit(1); }
  printf("base 0x%x entry 0x%x size 0x%x\n", pe.image_base, pe.image_base + pe.entry_rva, pe.size_of_image);
  for (auto& s : pe.sections)
    printf("%-10s va 0x%08x vsize 0x%08x raw 0x%08x+0x%x flags 0x%08x\n", s.name.c_str(), pe.image_base + s.va, s.vsize, s.raw_off, s.raw_size, s.flags);
  std::string last;
  for (auto& i : pe.imports) {
    if (i.dll != last) { printf("[%s]\n", i.dll.c_str()); last = i.dll; }
    if (i.name.empty()) printf("  0x%08x #%u\n", i.iat_va, i.ordinal);
    else printf("  0x%08x %s\n", i.iat_va, i.name.c_str());
  }
}

int main(int argc, char** argv) {
  if (argc >= 3 && !strcmp(argv[1], "--dump-pe")) { dump_pe(argv[2]); return 0; }
  std::string home = getenv("HOME") ? getenv("HOME") : ".";
  log_start(home + "/Library/Application Support/saif");
  analytics_start(home + "/Library/Application Support/saif");
  atexit([] { analytics_close("exit", 0); });   // launcher quit, Cmd-Q, exit(); no-op if already closed
  // Started from Finder/Dock (no folder argument; macOS may add -psn_*): show the launcher window.
  std::string game_dir;
  int opt_from = 2;
  if (argc < 2 || !strncmp(argv[1], "-psn", 4) || !strncmp(argv[1], "-NS", 3)) {
    if (!launcher_run(game_dir)) { analytics_close("launcher_closed", 0); return 0; }
    opt_from = argc;
  } else game_dir = argv[1];
  log_game_info(game_dir);
  Runtime rt(game_dir, home + "/Library/Application Support/saif");
  std::string dev_sock = getenv("GTA_DEV_SOCKET") ? getenv("GTA_DEV_SOCKET") : "";   // dev control server, see docs/DEBUGGING.md
  for (int i = opt_from; i < argc; i++) {
    if (!strcmp(argv[i], "--trace")) rt.trace = true;
    if (!strcmp(argv[i], "--watch")) rt.watch = true;
    if (!strcmp(argv[i], "--dev")) dev_sock = "/tmp/saif-dev.sock";
    if (!strncmp(argv[i], "--dev-socket=", 13)) dev_sock = argv[i] + 13;
  }
  if (!dev_sock.empty()) devserver_start(rt, dev_sock);
  gfx_metal_install();
  g_rt = &rt;
  analytics_game_started();
  g_quit_hook = [] { g_rt->jit->dump_stats(); analytics_close("window_close", 0); };
  // The game's own CRT shutdown (exit -> _flushall/_fcloseall, gta_sa.exe 0x823b00-0x824100) walks the stdio table after the game was told to quit and can touch
  // stale entries; on Windows that is invisible. The game is already finished at that point, so end the process normally instead of showing a crash dialog.
  g_fault_filter = [](uint64_t pc) -> bool {
    if (!g_rt || !g_rt->jit) return false;
    uint32_t eip = g_rt->jit->block_eip_at(pc);
    if (eip < 0x823b00 || eip >= 0x824100) return false;
    fprintf(stderr, "[exit] fault at guest 0x%08x during the game's CRT shutdown ignored\n", eip); fflush(stderr);
    analytics_close("exit", 0);
    usleep(100000);
    _exit(0);
  };
  g_crash_hook = [] {
    if (!g_rt || !g_rt->cur) return;
    Thread& t = *g_rt->cur;
    const bool in_jit = g_rt->jit && g_rt->jit->pc_in_cache(g_crash_pc);
    const bool gregs = g_crash_has_regs && in_jit;   // x19-x26 only hold guest registers while generated code runs; in host C++ (e.g. the translator) they are garbage
    if (!in_jit) fprintf(stderr, "fault in host code (not generated code): translating guest eip=0x%08x; guest registers below are from the last block exit\n", g_jit_translating);
    if (g_rt->jit) g_rt->jit->describe_pc(g_crash_pc, gregs ? g_crash_regs : nullptr, g_crash_addr);
    {   // guest call chain: ebp frames, then every return-address-looking stack word that follows a call instruction
      uint32_t bp = gregs ? g_crash_regs[5] : t.cpu->ctx.r[5], sp = gregs ? g_crash_regs[4] : t.cpu->ctx.r[4];
      auto in_stack = [&](uint32_t a) { return a >= sp && a - sp < 0x400000 && !(a & 3); };
      fprintf(stderr, "guest call chain (ebp frames):");
      for (int d = 0; d < 16 && in_stack(bp); d++) { uint32_t ret = g_rt->g.at<uint32_t>(bp + 4); fprintf(stderr, " %x", ret); uint32_t nb = g_rt->g.at<uint32_t>(bp); if (nb <= bp) break; bp = nb; }
      fprintf(stderr, "\n");
      fprintf(stderr, "guest return addresses on stack (preceded by a call):");
      int shown = 0;
      for (int i = 0; i < 256 && shown < 14; i++) {
        uint32_t v = g_rt->g.at<uint32_t>(sp + 4 * i);
        if (v < 0x401006 || v >= 0x857000) continue;
        uint8_t b5 = g_rt->g.at<uint8_t>(v - 5), b2 = g_rt->g.at<uint8_t>(v - 2), b6 = g_rt->g.at<uint8_t>(v - 6);
        if (b5 == 0xe8 || (b2 == 0xff) || (b6 == 0xff)) { fprintf(stderr, " %x", v); shown++; }
      }
      fprintf(stderr, "\n");
    }
    g_rt->dump_recent_apis();
    fprintf(stderr, "guest thread %u: last dispatched block eip=0x%08x\n", t.id, t.cpu->ctx.eip);
    fprintf(stderr, "guest base=%p\n", (void*)g_rt->g.base);
    g_rt->dump_regs(t);
    for (int r : {0, 2}) { uint32_t a = t.cpu->ctx.r[r]; if (a > 0x400000 && a < 0x70000000) { fprintf(stderr, "  mem@%x:", a); for (int i = 0; i < 16; i++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(a + 4 * i)); fprintf(stderr, "\n"); } }
    for (uint32_t a : {0xa9b0c8u, 0x301a2618u}) { fprintf(stderr, "  modelinfo ptrs@%x:", a); for (int i = 0; i < 4; i++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(a + 4 * i)); uint32_t m = g_rt->g.at<uint32_t>(a); if (m > 0x400000 && m < 0x70000000) { fprintf(stderr, " | m0:"); for (int i = 0; i < 12; i++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(m + 4 * i)); } fprintf(stderr, "\n"); }
    for (uint32_t pa : {0xb744a4u, 0xb74490u, 0xb74494u}) { uint32_t pp = g_rt->g.at<uint32_t>(pa); fprintf(stderr, "  pool@%x=%x:", pa, pp); if (pp > 0x400000 && pp < 0x70000000) { for (int i = 0; i < 6; i++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(pp + 4 * i)); uint32_t fl = g_rt->g.at<uint32_t>(pp + 4), sz = g_rt->g.at<uint32_t>(pp + 8); if (fl > 0x400000 && fl < 0x70000000 && sz < 100000) { uint32_t fr = 0; for (uint32_t i = 0; i < sz; i++) if (g_rt->g.at<uint8_t>(fl + i) & 0x80) fr++; fprintf(stderr, " free=%u/%u", fr, sz); } } fprintf(stderr, "\n"); }
    g_rt->g.heap_audit();
    if (uint32_t fl = t.cpu->ctx.r[2]; fl > 0x400000 && fl < 0x70000000) {   // dev: RwFreeList block chain (list head at +0x10: {next, prev}); a corrupt link shows what overwrote the block header
      uint32_t n = g_rt->g.at<uint32_t>(fl + 0x10), last = fl, cnt = 0;
      for (; n > 0x400000 && n < 0x70000000 && cnt < 2000000; cnt++) {
        if (cnt < 3) { fprintf(stderr, "  freelist node %x (heap hdr %08x %08x):", n, g_rt->g.at<uint32_t>(n - 8), g_rt->g.at<uint32_t>(n - 4)); for (int k = 0; k < 8; k++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(n + 4 * k)); fprintf(stderr, "\n"); }
        last = n; n = g_rt->g.at<uint32_t>(n);
      }
      fprintf(stderr, "  freelist: %u good nodes, last good %x, bad link %x\n", cnt, last, n);
      if (last != fl) { fprintf(stderr, "  last good node %x (heap hdr %08x %08x), 40 words before / at / after:", last, g_rt->g.at<uint32_t>(last - 8), g_rt->g.at<uint32_t>(last - 4)); for (int k = -8; k < 32; k++) fprintf(stderr, " %08x", g_rt->g.at<uint32_t>(last + 4 * k)); fprintf(stderr, "\n"); }
    }
    { uint32_t sp = t.cpu->ctx.r[4]; fprintf(stderr, "  code-looking stack words:"); for (int i = 0; i < 400; i++) { uint32_t v = g_rt->g.at<uint32_t>(sp + 4 * i); if (v >= 0x401000 && v < 0x857000) fprintf(stderr, " [%d]%x", i, v); } fprintf(stderr, "\n"); }
    if (const char* dump = getenv("GTA_CRASH_DUMP")) {   // dev: raw guest memory [0x400000, 0x31000000) at the crash, for saif-disasm --raw
      if (FILE* f = fopen(dump, "wb")) { fwrite(g_rt->g.ptr(0x400000), 1, 0x460000, f); fwrite(g_rt->g.ptr(0x30000000), 1, 0x300000, f); fclose(f); }
    }
    fflush(stderr);
  };
  jit_create(rt);
  rt.jit = jit_instance();
  std::string err;
  if (!rt.boot(err)) { fprintf(stderr, "boot failed: %s\n", err.c_str()); analytics_close("boot_failed", 1); return 1; }
  rt.run();
  rt.jit->dump_stats();
  analytics_close(rt.exit_code == 0 ? "exit" : "error_exit", (int)rt.exit_code);
  fprintf(stderr, "exit code 0x%x after %llu API calls\n", rt.exit_code, (unsigned long long)rt.api_calls);
  fflush(stderr);
  usleep(100000);   // _exit would race the log thread that copies the pipe into the log file and the dev ring: the last lines (the reason for the exit) got lost
  _exit(rt.exit_code == 0 ? 0 : 1);   // skip Runtime/guest-heap teardown: destructors fault (SIGBUS) and macOS shows a crash dialog on a normal quit
}
