// kernel32 high-level emulation.
#include <dirent.h>
#include <cerrno>
#include <strings.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "codepage.h"
#include "jit.h"
#include <set>
#include "win32.h"

namespace gta {

W32& w32() { static W32 w; return w; }
std::string lower(const std::string& s) { std::string r = s; for (auto& c : r) c = tolower((unsigned char)c); return r; }

static constexpr uint32_t INVALID_HANDLE = 0xffffffff;
static constexpr uint32_t WAIT_TIMEOUT_ = 0x102;
static constexpr uint32_t kProcessHeap = 0x10000000;

uint64_t host_mono_ns();
static uint64_t qpc() { return host_mono_ns() / 100; }
static uint64_t filetime_now() {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t(ts.tv_sec) + 11644473600ull) * 10000000ull + ts.tv_nsec / 100;
}

// ---- memory ---------------------------------------------------------------------------
API("kernel32", HeapCreate, 3) { return kProcessHeap; });
API("kernel32", HeapDestroy, 1) { return 1; });
API("kernel32", HeapAlloc, 3) { return rt.g.heap_alloc(rt.arg(2), rt.arg(1) & 8); });
API("kernel32", HeapFree, 3) { rt.g.heap_free(rt.arg(2)); return 1; });
API("kernel32", HeapReAlloc, 4) { return rt.g.heap_realloc(rt.arg(2), rt.arg(3)); });
API("kernel32", HeapSize, 3) { return rt.g.heap_size(rt.arg(2)); });
API("kernel32", LocalAlloc, 2) { return rt.g.heap_alloc(rt.arg(1), rt.arg(0) & 0x40); });
API("kernel32", LocalFree, 1) { rt.g.heap_free(rt.arg(0)); return 0; });
API("kernel32", VirtualAlloc, 4) { return rt.g.virtual_alloc(rt.arg(0), rt.arg(1)); });
API("kernel32", VirtualFree, 3) { return 1; });
API("kernel32", VirtualProtect, 4) {
  static const bool vp_log = getenv("GTA_VP_LOG") != nullptr;
  if (vp_log) fprintf(stderr, "[vp] 0x%08x size 0x%x prot 0x%x (thread %u, from 0x%08x)\n", rt.arg(0), rt.arg(1), rt.arg(2), rt.cur->id, rt.g.at<uint32_t>(rt.cpu().esp()));
  if (vp_log) { uint32_t sp = rt.cpu().esp(); fprintf(stderr, "[vp]   stack:"); for (int i = 1; i < 14; i++) fprintf(stderr, " %08x", rt.g.at<uint32_t>(sp + 4 * i)); fprintf(stderr, "\n"); }
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0x40; if (code_may_change()) rt.jit->invalidate_range(rt.arg(0), rt.arg(1)); return 1; });
API("kernel32", VirtualQuery, 3) {
  uint32_t a = rt.arg(0), p = rt.arg(1);
  uint32_t base = a & ~0xfffu, size = 0x1000;
  uint32_t type = 0x20000;
  if (a >= rt.pe.image_base && a < rt.pe.image_base + rt.pe.size_of_image) {
    base = rt.pe.image_base; size = rt.pe.size_of_image; type = 0x1000000;
  } else if (GuestModule* m = guest_module_at_address(a)) {
    base = m->base; size = m->size; type = 0x1000000;
  } else if (a >= 0x10000000 && a < 0x70000000) {   // heap / VirtualAlloc area: one big committed region to the end of the area, as mods that range-check pointers expect
    size = (a < 0x30000000 ? 0x30000000 : 0x70000000) - base;
  }
  memset(rt.g.ptr(p), 0, 28);
  rt.g.at<uint32_t>(p) = base; rt.g.at<uint32_t>(p + 4) = base; rt.g.at<uint32_t>(p + 8) = 0x40;
  rt.g.at<uint32_t>(p + 12) = size; rt.g.at<uint32_t>(p + 16) = 0x1000; rt.g.at<uint32_t>(p + 20) = 0x40;
  rt.g.at<uint32_t>(p + 24) = type;
  return 28;
});
API("kernel32", IsBadCodePtr, 1) { return 0; });
API("kernel32", IsBadReadPtr, 2) { return 0; });
API("kernel32", IsBadWritePtr, 2) { return 0; });
API("kernel32", GlobalMemoryStatus, 1) {
  uint32_t p = rt.arg(0);
  rt.g.at<uint32_t>(p) = 32; rt.g.at<uint32_t>(p + 4) = 30;
  rt.g.at<uint32_t>(p + 8) = 0x80000000; rt.g.at<uint32_t>(p + 12) = 0x60000000;
  rt.g.at<uint32_t>(p + 16) = 0x80000000; rt.g.at<uint32_t>(p + 20) = 0x60000000;
  rt.g.at<uint32_t>(p + 24) = 0x7ffe0000; rt.g.at<uint32_t>(p + 28) = 0x60000000;
  return 0;
});

// ---- strings / locale -----------------------------------------------------------------
API("kernel32", GetOEMCP, 0) { return 437; });
API("kernel32", GetACP, 0) { return ansi_codepage(); });
API("kernel32", IsValidCodePage, 1) { return 1; });
API("kernel32", IsValidLocale, 2) { return 1; });
API("kernel32", EnumSystemLocalesA, 2) { return 1; });
API("kernel32", GetUserDefaultLCID, 0) { return 0x409; });
API("kernel32", GetSystemDefaultLCID, 0) { return 0x409; });
API("kernel32", GetCPInfo, 2) {
  uint32_t p = rt.arg(1);
  memset(rt.g.ptr(p), 0, 18);
  rt.g.at<uint32_t>(p) = 1; rt.g.at<uint8_t>(p + 4) = '?';
  return 1;
});
static uint16_t ctype1(uint32_t c) {
  uint16_t r = 0;
  if (c > 0xff) return 0x100 | (wide_isupper(c) ? 0x1 : 0) | (wide_islower(c) ? 0x2 : 0);  // approximate: treat as alpha
  if (wide_isupper(c)) r |= 0x1 | 0x100;
  if (wide_islower(c)) r |= 0x2 | 0x100;
  if (isdigit(c)) r |= 0x4;
  if (isspace(c)) r |= 0x8;
  if (ispunct(c)) r |= 0x10;
  if (iscntrl(c)) r |= 0x20;
  if (c == ' ' || c == '\t') r |= 0x40;
  if (isxdigit(c)) r |= 0x80;
  return r;
}
API("kernel32", GetStringTypeW, 4) {   // (infoType, src, cch, dst)
  uint32_t src = rt.arg(1), n = rt.arg(2), dst = rt.arg(3);
  if (n == 0xffffffffu) { n = 0; while (rt.g.at<uint16_t>(src + 2 * n)) n++; }
  for (uint32_t i = 0; i < n; i++) rt.g.at<uint16_t>(dst + 2 * i) = ctype1(rt.g.at<uint16_t>(src + 2 * i));
  return 1;
});
API("kernel32", GetStringTypeA, 5) {
  uint32_t src = rt.arg(2), n = rt.arg(3), dst = rt.arg(4);
  if (n == 0xffffffffu) { n = strlen((char*)rt.g.ptr(src)); }
  for (uint32_t i = 0; i < n; i++) rt.g.at<uint16_t>(dst + 2 * i) = ctype1(ansi_to_wide(rt.g.at<uint8_t>(src + i)));
  return 1;
});
API("kernel32", GetLocaleInfoA, 4) { return 0; });
API("kernel32", GetLocaleInfoW, 4) { return 0; });
API("kernel32", GetDateFormatA, 6) {
  const char* s = "1/1/2005"; uint32_t d = rt.arg(4), n = rt.arg(5);
  if (!n) return strlen(s) + 1;
  strncpy((char*)rt.g.ptr(d), s, n); return strlen(s) + 1;
});
API("kernel32", GetTimeFormatA, 6) {
  const char* s = "12:00:00"; uint32_t d = rt.arg(4), n = rt.arg(5);
  if (!n) return strlen(s) + 1;
  strncpy((char*)rt.g.ptr(d), s, n); return strlen(s) + 1;
});
API("kernel32", MultiByteToWideChar, 6) {
  uint32_t src = rt.arg(2), n = rt.arg(3), dst = rt.arg(4), dn = rt.arg(5);
  if ((int32_t)n < 0) n = strlen((char*)rt.g.ptr(src)) + 1;
  if (dn == 0) return n;
  uint32_t m = std::min(n, dn);
  for (uint32_t i = 0; i < m; i++) rt.g.at<uint16_t>(dst + 2 * i) = ansi_to_wide(rt.g.at<uint8_t>(src + i));
  return m;
});
API("kernel32", WideCharToMultiByte, 8) {
  uint32_t src = rt.arg(2), n = rt.arg(3), dst = rt.arg(4), dn = rt.arg(5);
  if ((int32_t)n < 0) { n = 0; while (rt.g.at<uint16_t>(src + 2 * n)) n++; n++; }
  if (dn == 0) return n;
  uint32_t m = std::min(n, dn);
  for (uint32_t i = 0; i < m; i++) { uint16_t c = rt.g.at<uint16_t>(src + 2 * i); rt.g.at<uint8_t>(dst + i) = wide_to_ansi(c); }
  return m;
});
static uint32_t lcmap(Runtime& rt, bool wide) {
  uint32_t flags = rt.arg(1), src = rt.arg(2), n = rt.arg(3), dst = rt.arg(4), dn = rt.arg(5);
  if ((int32_t)n < 0) { n = 0; while (wide ? rt.g.at<uint16_t>(src + 2 * n) : rt.g.at<uint8_t>(src + n)) n++; n++; }
  if (dn == 0) return n;
  uint32_t m = std::min(n, dn);
  for (uint32_t i = 0; i < m; i++) {
    uint32_t c = wide ? rt.g.at<uint16_t>(src + 2 * i) : rt.g.at<uint8_t>(src + i);
    if (flags & 0x300) {   // LCMAP_UPPERCASE / LCMAP_LOWERCASE
      uint32_t u = wide ? c : ansi_to_wide(uint8_t(c));
      u = flags & 0x200 ? wide_upper(u) : wide_lower(u);
      c = wide ? u : wide_to_ansi(u);
    }
    if (wide) rt.g.at<uint16_t>(dst + 2 * i) = c; else rt.g.at<uint8_t>(dst + i) = c;
  }
  return m;
}
API("kernel32", LCMapStringA, 6) { return lcmap(rt, false); });
API("kernel32", LCMapStringW, 6) { return lcmap(rt, true); });
static uint32_t cmpstr(Runtime& rt, bool wide) {
  uint32_t flags = rt.arg(1), s1 = rt.arg(2), n1 = rt.arg(3), s2 = rt.arg(4), n2 = rt.arg(5);
  auto get = [&](uint32_t s, int32_t n) {
    std::u32string r;
    for (int32_t i = 0; n < 0 || i < n; i++) {
      uint32_t c = wide ? rt.g.at<uint16_t>(s + 2 * i) : rt.g.at<uint8_t>(s + i);
      if (n < 0 && !c) break;
      if (flags & 1) c = c < 0x80 ? tolower(c) : c;
      r += c;
    }
    return r;
  };
  auto a = get(s1, n1), b = get(s2, n2);
  return a < b ? 1 : a == b ? 2 : 3;
}
API("kernel32", CompareStringA, 6) { return cmpstr(rt, false); });
API("kernel32", CompareStringW, 6) { return cmpstr(rt, true); });
API("kernel32", lstrlenA, 1) { return rt.arg(0) ? strlen((char*)rt.g.ptr(rt.arg(0))) : 0; });
API("kernel32", lstrcpyA, 2) { strcpy((char*)rt.g.ptr(rt.arg(0)), (char*)rt.g.ptr(rt.arg(1))); return rt.arg(0); });
API("kernel32", lstrcatA, 2) { strcat((char*)rt.g.ptr(rt.arg(0)), (char*)rt.g.ptr(rt.arg(1))); return rt.arg(0); });
API("kernel32", lstrcmpiA, 2) { return strcasecmp((char*)rt.g.ptr(rt.arg(0)), (char*)rt.g.ptr(rt.arg(1))); });

// ---- modules / process ------------------------------------------------------------------
static std::map<uint32_t, std::string>& modules() { static std::map<uint32_t, std::string> m; return m; }
static uint32_t module_handle(const std::string& name) {
  std::string n = lower(name);
  auto slash = n.find_last_of("\\/");
  if (slash != std::string::npos) n = n.substr(slash + 1);
  if (n.size() > 4 && n.substr(n.size() - 4) == ".dll") n.resize(n.size() - 4);
  uint32_t h = 0x7e000000;
  for (auto& [k, v] : modules()) { if (v == n) return k; h = std::max(h, k + 0x10000); }
  if (modules().empty()) h = 0x7e000000;
  modules()[h] = n;
  return h;
}
static bool known_module(const std::string& n) {
  static const char* k[] = {"kernel32", "user32", "gdi32", "advapi32", "ole32", "winmm", "ws2_32", "ntdll", "shell32",
                            "ddraw", "d3d8", "dpnhpast", "dpnet", "dplayx", "dmusic", "quartz", "amstream", "d3d9", "dinput8", "dsound", "dxdiag", "eax", "vorbisfile", "ogg", "vorbis", "version", "comctl32", "msvcrt", "usp10", "shlwapi", "bass", "bassmix", "d3dcompiler_47", "hid", "setupapi", "imm32", "oleaut32"};
  std::string x = lower(n);
  auto slash = x.find_last_of("\\/"); if (slash != std::string::npos) x = x.substr(slash + 1);
  if (x.size() > 4 && x.substr(x.size() - 4) == ".dll") x.resize(x.size() - 4);
  for (auto s : k) if (x == s) return true;
  return false;
}
API("kernel32", GetModuleHandleA, 1) {
  if (!rt.arg(0)) return rt.pe.image_base;
  std::string n = rt.str(rt.arg(0));
  if (GuestModule* m = guest_module_find(n)) return m->base;
  if (!known_module(n)) return 0;
  return module_handle(n);
});
API("kernel32", LoadLibraryA, 1) {
  std::string n = rt.str(rt.arg(0));
  if (GuestModule* m = guest_module_find(n)) return m->base;
  if (!known_module(n)) {
    if (uint32_t h = mod_load_library(rt, n)) return h;
    fprintf(stderr, "[win32] LoadLibraryA(%s) -> not found\n", n.c_str()); set_err(rt, 126); return 0; }
  return module_handle(n);
});
API("kernel32", FreeLibrary, 1) { return 1; });
API("kernel32", GetProcAddress, 2) {
  uint32_t h = rt.arg(0), n = rt.arg(1);
  if (GuestModule* gm = guest_module_at(h)) {
    uint32_t a = guest_proc(rt, *gm, n < 0x10000 ? "#" + std::to_string(n) : rt.str(n));
    if (!a) set_err(rt, 127);
    return a;
  }
  auto it = modules().find(h);
  if (it == modules().end()) { set_err(rt, 127); return 0; }
  std::string name = n < 0x10000 ? "#" + std::to_string(n) : rt.str(n);
  uint32_t a = rt.make_thunk(it->second, name);
  if (!rt.thunks[a].fn) fprintf(stderr, "[win32] GetProcAddress(%s!%s) -> unimplemented thunk\n", it->second.c_str(), name.c_str());
  return a;
});
API("kernel32", GetModuleFileNameA, 3) {
  std::string p = "C:\\GTA\\gta_sa.exe"; uint32_t n = rt.arg(2);
  if (GuestModule* gm = guest_module_at(rt.arg(0))) p = gm->guest_path;
  strncpy((char*)rt.g.ptr(rt.arg(1)), p.c_str(), n); return p.size();
});
API("kernel32", GetCommandLineA, 0) {
  auto& w = w32();
  if (!w.cmdline) { w.cmdline = rt.g.heap_alloc(guest_cmdline().size() + 1); strcpy((char*)rt.g.ptr(w.cmdline), guest_cmdline().c_str()); }
  return w.cmdline;
});
API("kernel32", GetStartupInfoA, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 68); rt.g.at<uint32_t>(rt.arg(0)) = 68; return 0; });
static uint32_t env_block(Runtime& rt, bool wide) {
  auto& w = w32(); uint32_t& slot = wide ? w.env_w : w.env_a;
  if (!slot) slot = rt.g.heap_alloc(16);
  return slot;
}
API("kernel32", GetEnvironmentStrings, 0) { return env_block(rt, false); });
API("kernel32", GetEnvironmentStringsW, 0) { return env_block(rt, true); });
API("kernel32", FreeEnvironmentStringsA, 1) { return 1; });
API("kernel32", FreeEnvironmentStringsW, 1) { return 1; });
API("kernel32", SetEnvironmentVariableA, 2) { return 1; });
API("kernel32", GetSystemInfo, 1) {
  uint32_t p = rt.arg(0);
  memset(rt.g.ptr(p), 0, 36);
  rt.g.at<uint32_t>(p + 4) = 4096; rt.g.at<uint32_t>(p + 8) = 0x10000; rt.g.at<uint32_t>(p + 12) = 0x7ffeffff;
  rt.g.at<uint32_t>(p + 16) = 1; rt.g.at<uint32_t>(p + 20) = 4; rt.g.at<uint32_t>(p + 24) = 586;
  rt.g.at<uint32_t>(p + 28) = 0x10000; rt.g.at<uint16_t>(p + 32) = 6;
  return 0;
});
API("kernel32", IsProcessorFeaturePresent, 1) { uint32_t f = rt.arg(0); return f == 3 || f == 6 || f == 10; });
API("kernel32", GetVersionExA, 1) {
  uint32_t p = rt.arg(0);
  memset(rt.g.ptr(p + 4), 0, rt.g.at<uint32_t>(p) - 4);
  rt.g.at<uint32_t>(p + 4) = 5; rt.g.at<uint32_t>(p + 8) = 1; rt.g.at<uint32_t>(p + 12) = 2600; rt.g.at<uint32_t>(p + 16) = 2;
  return 1;
});
API("kernel32", GetCurrentProcessId, 0) { return 4; });
// INIT_ONCE is one pointer-sized word: low 2 bits = state (0 untouched, 1 running, 2 done), the rest = the context the initializer stored.
API("kernel32", InitOnceBeginInitialize, 4) {
  uint32_t once = rt.arg(0), flags = rt.arg(1), pending = rt.arg(2), ctx = rt.arg(3);
  if (once < 0x10000) return 0;
  uint32_t v = rt.g.at<uint32_t>(once);
  if ((v & 3) == 2) { if (pending) rt.g.at<uint32_t>(pending) = 0; if (ctx) rt.g.at<uint32_t>(ctx) = v & ~3u; return 1; }
  if (flags & 1) { if (pending) rt.g.at<uint32_t>(pending) = 1; return 1; }   // INIT_ONCE_CHECK_ONLY
  rt.g.at<uint32_t>(once) = 1;
  if (pending) rt.g.at<uint32_t>(pending) = 1;
  return 1;
});
API("kernel32", InitOnceComplete, 3) {
  uint32_t once = rt.arg(0), flags = rt.arg(1), ctx = rt.arg(2);
  if (once < 0x10000) return 0;
  rt.g.at<uint32_t>(once) = (flags & 4) ? 0 : ((ctx & ~3u) | 2);   // INIT_ONCE_INIT_FAILED resets
  return 1;
});
API("kernel32", InitOnceExecuteOnce, 4) {
  uint32_t once = rt.arg(0), fn = rt.arg(1), param = rt.arg(2), ctxp = rt.arg(3);
  if (once < 0x10000) return 0;
  uint32_t v = rt.g.at<uint32_t>(once);
  if ((v & 3) == 2) { if (ctxp) rt.g.at<uint32_t>(ctxp) = v & ~3u; return 1; }
  rt.g.at<uint32_t>(once) = 1;
  uint32_t slot = ctxp ? rt.g.at<uint32_t>(ctxp) : 0;
  uint32_t ok = rt.call_guest(fn, {once, param, ctxp});
  v = ctxp ? rt.g.at<uint32_t>(ctxp) : slot;
  rt.g.at<uint32_t>(once) = ok ? ((v & ~3u) | 2) : 0;
  return ok ? 1 : 0;
});
API("kernel32", RtlCaptureStackBackTrace, 4) { if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0; return 0; });   // no host unwinding: report zero frames
API("kernel32", GetCurrentProcess, 0) { return 0xffffffff; });
API("kernel32", GetCurrentThread, 0) { return 0xfffffffe; });
API("kernel32", GetCurrentThreadId, 0) { return rt.cur->id; });
API("kernel32", ExitProcess, 1) { rt.exiting = true; rt.exit_code = rt.arg(0); rt.yield(); return 0; });
API("kernel32", TerminateProcess, 2) { rt.exiting = true; rt.exit_code = rt.arg(1); rt.yield(); return 0; });
API("kernel32", FatalAppExitA, 2) { fprintf(stderr, "[FatalAppExit] %s\n", rt.str(rt.arg(1)).c_str()); rt.exiting = true; rt.exit_code = 1; rt.yield(); return 0; });
API("kernel32", SetUnhandledExceptionFilter, 1) { return 0; });
// Vectored handlers are never dispatched (a guest fault ends in the host fault report); hooking libraries only need a non-null cookie.
API("kernel32", AddVectoredExceptionHandler, 2) { return 0x7e570001; });
API("kernel32", RemoveVectoredExceptionHandler, 1) { return 1; });
API("kernel32", SwitchToThread, 0) { rt.yield(); return 1; });
API("kernel32", UnhandledExceptionFilter, 1) { return 0; });
API("kernel32", SetErrorMode, 1) { return 0; });
API("kernel32", SetHandleCount, 1) { return rt.arg(0); });
API("kernel32", SetConsoleCtrlHandler, 2) { return 1; });
API("kernel32", OutputDebugStringA, 1) { fprintf(stderr, "[dbg] %s\n", rt.str(rt.arg(0)).c_str()); return 0; });
API("kernel32", GetLastError, 0) { return rt.last_error(); });
API("kernel32", SetLastError, 1) { rt.last_error() = rt.arg(0); return 0; });

// ---- time ---------------------------------------------------------------------------------
API("kernel32", GetTickCount, 0) { rt.maybe_yield(); return uint32_t(rt.now_ms()) + 600000; });
API("kernel32", GetTickCount64, 0) { rt.maybe_yield(); uint64_t t = rt.now_ms() + 600000; rt.cpu().set_reg(UC_X86_REG_EDX, uint32_t(t >> 32)); return uint32_t(t); });
API("kernel32", QueryPerformanceCounter, 1) { rt.maybe_yield(); rt.g.at<uint64_t>(rt.arg(0)) = qpc(); return 1; });
API("kernel32", QueryPerformanceFrequency, 1) { rt.g.at<uint64_t>(rt.arg(0)) = 10000000; return 1; });
API("kernel32", GetSystemTimeAsFileTime, 1) { rt.g.at<uint64_t>(rt.arg(0)) = filetime_now(); return 0; });
API("kernel32", GetSystemTimePreciseAsFileTime, 1) { rt.g.at<uint64_t>(rt.arg(0)) = filetime_now(); return 0; });
API("kernel32", GetLocalTime, 1) {
  time_t t = time(nullptr); struct tm tmv; localtime_r(&t, &tmv);
  uint32_t p = rt.arg(0);
  uint16_t v[8] = {uint16_t(tmv.tm_year + 1900), uint16_t(tmv.tm_mon + 1), uint16_t(tmv.tm_wday), uint16_t(tmv.tm_mday),
                   uint16_t(tmv.tm_hour), uint16_t(tmv.tm_min), uint16_t(tmv.tm_sec), 0};
  memcpy(rt.g.ptr(p), v, 16);
  return 0;
});
API("kernel32", GetTimeZoneInformation, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 172); return 0; });
API("kernel32", Sleep, 1) {
  uint32_t ms = rt.arg(0);
  if (rt.cur->timed_out) { rt.cur->timed_out = false; return 0; }
  if (ms == 0) { rt.yield(); return 0; }
  // The streaming sync loop (CdStreamSync-style poll at 0x4eeeb1, `while (busy) Sleep(1)`) would cost >=1 ms per poll here; the streaming thread
  // runs in the same cooperative scheduler, so yielding gets it the CPU right away (spawning on SA-MP servers spent ~2 s in ~5000 such polls).
  { static const bool dbg = getenv("GTA_SLEEP_LOG") != nullptr; if (dbg && rt.cur->id == 1000) fprintf(stderr, "[sleep-main] %u from 0x%08x\n", ms, rt.g.at<uint32_t>(rt.cpu().esp())); }
  if (ms == 1 && (rt.g.at<uint32_t>(rt.cpu().esp()) == 0x4eeeb1 || rt.g.at<uint32_t>(rt.cpu().esp()) == 0x300ad2a7)) { rt.yield(); return 0; }
  if (ms >= 0x80000000u) fprintf(stderr, "[win32] Sleep(0x%x) in thread %u from 0x%08x\n", ms, rt.cur->id, rt.g.at<uint32_t>(rt.cpu().esp()));
  rt.block_until([] { return false; }, ms);
  return 0;
});

// ---- TLS / sync -----------------------------------------------------------------------------
API("kernel32", TlsAlloc, 0) { return w32().tls_next < 64 ? w32().tls_next++ : 0xffffffff; });
API("kernel32", TlsFree, 1) { return 1; });
API("kernel32", TlsGetValue, 1) { rt.last_error() = 0; return rt.g.at<uint32_t>(rt.cur->teb + 0xe10 + 4 * rt.arg(0)); });
API("kernel32", TlsSetValue, 2) { rt.g.at<uint32_t>(rt.cur->teb + 0xe10 + 4 * rt.arg(0)) = rt.arg(1); return 1; });
API("kernel32", InterlockedIncrement, 1) { return ++rt.g.at<int32_t>(rt.arg(0)); });
API("kernel32", InterlockedDecrement, 1) { return --rt.g.at<int32_t>(rt.arg(0)); });
API("kernel32", InterlockedExchange, 2) { uint32_t old = rt.g.at<uint32_t>(rt.arg(0)); rt.g.at<uint32_t>(rt.arg(0)) = rt.arg(1); return old; });
// CRITICAL_SECTION: +4 LockCount, +8 RecursionCount, +12 OwningThread
// A guest passing a null-page pointer to a handler would fault on Windows; stop with a diagnostic instead of crashing the host.
static bool null_page(Runtime& rt, uint32_t p, const char* api) {
  if (p >= 0x10000) return false;
  fprintf(stderr, "\n*** %s(0x%x) on a null-page pointer, caller 0x%08x\n", api, p, rt.g.at<uint32_t>(rt.cpu().esp()));
  rt.exiting = true; rt.exit_code = 0xdead0004; rt.yield();
  return true;
}
API("kernel32", InitializeCriticalSection, 1) {
  if (null_page(rt, rt.arg(0), "InitializeCriticalSection")) return 0;
  uint32_t p = rt.arg(0); memset(rt.g.ptr(p), 0, 24); rt.g.at<int32_t>(p + 4) = -1; return 0;
});
API("kernel32", DeleteCriticalSection, 1) { return 0; });
API("kernel32", EnterCriticalSection, 1) {
  if (null_page(rt, rt.arg(0), "EnterCriticalSection")) return 0;
  uint32_t p = rt.arg(0); uint32_t me = rt.cur->id;
  uint32_t& owner = rt.g.at<uint32_t>(p + 12);
  if (owner == 0 || owner == me) { owner = me; rt.g.at<int32_t>(p + 8)++; return 0; }
  rt.block_until([&rt, p] { return rt.g.at<uint32_t>(p + 12) == 0; });
  return 0;
});
API("kernel32", LeaveCriticalSection, 1) {
  if (null_page(rt, rt.arg(0), "LeaveCriticalSection")) return 0;
  uint32_t p = rt.arg(0);
  if (--rt.g.at<int32_t>(p + 8) <= 0) { rt.g.at<int32_t>(p + 8) = 0; rt.g.at<uint32_t>(p + 12) = 0; }
  return 0;
});
API("kernel32", CreateEventA, 4) {
  KObj o; o.type = KObj::Event; o.manual = rt.arg(1); o.signaled = rt.arg(2); return w32().new_handle(o);
});
API("kernel32", OpenEventA, 3) {   // named events are not shared between handles: report "not found" like an event nobody created
  fprintf(stderr, "[win32] OpenEventA(%s) -> not found\n", rt.arg(2) ? rt.str(rt.arg(2)).c_str() : "");
  set_err(rt, 2); return 0;
});
API("kernel32", CreateSemaphoreA, 4) {
  KObj o; o.type = KObj::Semaphore; o.count = rt.arg(1); o.max = rt.arg(2); return w32().new_handle(o);
});
API("kernel32", ReleaseSemaphore, 3) {
  KObj* o = w32().get(rt.arg(0)); if (!o) return 0;
  if (rt.arg(2)) rt.g.at<int32_t>(rt.arg(2)) = o->count;
  o->count += rt.arg(1); return 1;
});
API("kernel32", CreateMutexA, 3) {
  KObj o; o.type = KObj::Mutex; if (rt.arg(1)) { o.owner = rt.cur->id; o.rec = 1; } return w32().new_handle(o);
});
API("kernel32", ReleaseMutex, 1) {
  KObj* o = w32().get(rt.arg(0)); if (!o || o->owner != rt.cur->id) return 0;
  if (--o->rec == 0) o->owner = 0; return 1;
});
static void timer_poll(Runtime& rt, KObj& o) {
  if (o.type != KObj::Timer || !o.due || rt.now_ms() < o.due) return;
  o.signaled = true;
  o.due = o.period ? rt.now_ms() + o.period : 0;
}
static bool try_acquire(Runtime& rt, KObj& o) {
  switch (o.type) {
    case KObj::Timer: timer_poll(rt, o); if (o.signaled) { if (!o.manual) o.signaled = false; return true; } return false;
    case KObj::Event: if (o.signaled) { if (!o.manual) o.signaled = false; return true; } return false;
    case KObj::Semaphore: if (o.count > 0) { o.count--; return true; } return false;
    case KObj::Mutex: if (o.owner == 0 || o.owner == rt.cur->id) { o.owner = rt.cur->id; o.rec++; return true; } return false;
    case KObj::ThreadObj: return o.thread && o.thread->state == Thread::Done;
    default: return true;
  }
}
// Non-consuming "would a wait on this succeed" (a closed handle counts as ready, like before), and how long until a timer among `hs` fires.
static bool obj_ready(Runtime& rt, KObj* x) {
  if (!x) return true;
  switch (x->type) {
    case KObj::Event: return x->signaled;
    case KObj::Semaphore: return x->count > 0;
    case KObj::Mutex: return x->owner == 0 || x->owner == rt.cur->id;
    case KObj::ThreadObj: return x->thread && x->thread->state == Thread::Done;
    case KObj::Timer: timer_poll(rt, *x); return x->signaled;
    default: return true;
  }
}
static int64_t wait_cap(Runtime& rt, const std::vector<uint32_t>& hs, int64_t ms) {   // timers have no scheduler wake-up of their own: cap the block at the earliest due time
  for (uint32_t h : hs) {
    KObj* x = w32().get(h);
    if (!x || x->type != KObj::Timer || !x->due) continue;
    int64_t c = std::max<int64_t>(1, int64_t(x->due) - int64_t(rt.now_ms()));
    if (ms < 0 || c < ms) ms = c;
  }
  return ms;
}
static uint32_t wait_single(Runtime& rt, uint32_t h, uint32_t ms) {
  KObj* o = w32().get(h);
  if (!o) return 0xffffffff;
  if (try_acquire(rt, *o)) { rt.cur->timed_out = false; return 0; }
  if (rt.cur->timed_out) { rt.cur->timed_out = false; return WAIT_TIMEOUT_; }
  if (ms == 0) return WAIT_TIMEOUT_;
  rt.block_until([&rt, h] { return obj_ready(rt, w32().get(h)); }, wait_cap(rt, {h}, ms == 0xffffffff ? -1 : ms));
  return 0;
}
// DWORD WaitForMultipleObjects(n, handles, waitAll, ms)
static uint32_t wait_multi(Runtime& rt, uint32_t n, uint32_t hp, bool all, uint32_t ms) {
  if (n == 0 || n > 64) return 0xffffffff;
  std::vector<uint32_t> hs(n);
  for (uint32_t i = 0; i < n; i++) hs[i] = rt.g.at<uint32_t>(hp + 4 * i);
  auto scan = [&rt, hs, all]() -> int {
    for (size_t i = 0; i < hs.size(); i++) { bool r = obj_ready(rt, w32().get(hs[i])); if (all ? !r : r) return all ? -1 : int(i); }
    return all ? 0 : -1;
  };
  int i = scan();
  if (i >= 0) {
    for (size_t k = all ? 0 : i; k < (all ? hs.size() : size_t(i) + 1); k++) if (KObj* o = w32().get(hs[k])) try_acquire(rt, *o);
    rt.cur->timed_out = false;
    return i;
  }
  if (rt.cur->timed_out) { rt.cur->timed_out = false; return WAIT_TIMEOUT_; }
  if (ms == 0) return WAIT_TIMEOUT_;
  rt.block_until([scan] { return scan() >= 0; }, wait_cap(rt, hs, ms == 0xffffffff ? -1 : ms));
  return 0;
}
API("kernel32", WaitForSingleObject, 2) { return wait_single(rt, rt.arg(0), rt.arg(1)); });
API("kernel32", WaitForSingleObjectEx, 3) { return wait_single(rt, rt.arg(0), rt.arg(1)); });
API("kernel32", WaitForMultipleObjects, 4) { return wait_multi(rt, rt.arg(0), rt.arg(1), rt.arg(2), rt.arg(3)); });
API("kernel32", WaitForMultipleObjectsEx, 5) { return wait_multi(rt, rt.arg(0), rt.arg(1), rt.arg(2), rt.arg(3)); });
API("kernel32", CreateWaitableTimerA, 3) { KObj o; o.type = KObj::Timer; o.manual = rt.arg(1); return w32().new_handle(o); });   // (attrs, manualReset, name)
API("kernel32", CreateWaitableTimerW, 3) { KObj o; o.type = KObj::Timer; o.manual = rt.arg(1); return w32().new_handle(o); });   // (attrs, manualReset, name)
API("kernel32", SetWaitableTimer, 6) {   // (timer, LARGE_INTEGER* due (negative = relative, 100 ns), period ms, completion, arg, resume)
  KObj* o = w32().get(rt.arg(0)); if (!o || o->type != KObj::Timer) { set_err(rt, 6); return 0; }
  int64_t due = rt.arg(1) ? rt.g.at<int64_t>(rt.arg(1)) : 0;
  o->signaled = false; o->period = rt.arg(2);
  o->due = rt.now_ms() + (due < 0 ? uint64_t(-due) / 10000 : 0);   // absolute due times are not used by the callers we have seen: fire at once
  if (!o->due) o->due = 1;
  return 1;
});
API("kernel32", SetWaitableTimerEx, 7) {   // (timer, due, period ms, completion, arg, wake context, tolerable delay)
  KObj* o = w32().get(rt.arg(0)); if (!o || o->type != KObj::Timer) { set_err(rt, 6); return 0; }
  int64_t due = rt.arg(1) ? rt.g.at<int64_t>(rt.arg(1)) : 0;
  o->signaled = false; o->period = rt.arg(2);
  o->due = rt.now_ms() + (due < 0 ? uint64_t(-due) / 10000 : 0);
  if (!o->due) o->due = 1;
  return 1;
});
API("kernel32", CancelWaitableTimer, 1) { KObj* o = w32().get(rt.arg(0)); if (!o) return 0; o->due = 0; o->signaled = false; return 1; });
// QueueUserAPC only has to wake an alertable SleepEx here (the APC routine itself is not run): the callers use it as a wake-up.
static std::set<uint32_t>& apc_pending() { static std::set<uint32_t> s; return s; }
API("kernel32", QueueUserAPC, 3) { Thread* t = nullptr; if (KObj* o = w32().get(rt.arg(1))) t = o->thread; if (!t) return 0; apc_pending().insert(t->id); return 1; });
API("kernel32", SleepEx, 2) {
  uint32_t me = rt.cur->id;
  if (rt.arg(1) && apc_pending().erase(me)) { rt.cur->timed_out = false; return 192; }   // WAIT_IO_COMPLETION
  if (rt.arg(1) && rt.arg(0) && !rt.cur->timed_out) { rt.block_until([me] { return apc_pending().count(me) != 0; }, rt.arg(0) == 0xffffffff ? -1 : rt.arg(0)); return 0; }
  return api_table().at("kernel32!Sleep").fn(rt);
});
API("kernel32", InterlockedExchangeAdd, 2) { uint32_t p = rt.arg(0), old = rt.g.at<uint32_t>(p); rt.g.at<uint32_t>(p) = old + rt.arg(1); return old; });
API("kernel32", InterlockedCompareExchange, 3) { uint32_t p = rt.arg(0), old = rt.g.at<uint32_t>(p); if (old == rt.arg(2)) rt.g.at<uint32_t>(p) = rt.arg(1); return old; });
API("kernel32", SystemTimeToFileTime, 2) {
  uint8_t* st = rt.g.ptr(rt.arg(0)); uint16_t w[8]; memcpy(w, st, 16);   // year, month, dow, day, hour, minute, second, ms
  struct tm tm{}; tm.tm_year = w[0] - 1900; tm.tm_mon = w[1] - 1; tm.tm_mday = w[3]; tm.tm_hour = w[4]; tm.tm_min = w[5]; tm.tm_sec = w[6];
  uint64_t ft = (uint64_t(timegm(&tm)) + 11644473600ull) * 10000000ull + uint64_t(w[7]) * 10000;
  memcpy(rt.g.ptr(rt.arg(1)), &ft, 8); return 1;
});
API("kernel32", SetDllDirectoryW, 1) {
  std::string d;
  for (uint32_t a = rt.arg(0); a; a += 2) { uint16_t c = rt.g.at<uint16_t>(a); if (!c) break; d += c < 0x80 ? char(c) : '?'; }
  mod_dll_directory() = d; return 1;
});
API("kernel32", GetConsoleCP, 0) { return 437; });
API("kernel32", CreateThread, 6) {
  uint32_t ss = rt.arg(1) ? rt.arg(1) : 0x100000;
  Thread* t = rt.new_thread(rt.arg(2), rt.arg(3), ss, rt.arg(4) & 4);
  t->start_eip = rt.arg(2);
  KObj o; o.type = KObj::ThreadObj; o.thread = t;
  t->handle = w32().new_handle(o);
  if (rt.arg(5)) rt.g.at<uint32_t>(rt.arg(5)) = t->id;
  return t->handle;
});
static Thread* thread_of(Runtime& rt, uint32_t h) {
  if (h == 0xfffffffe) return rt.cur;
  KObj* o = w32().get(h); return o ? o->thread : nullptr;
}
API("kernel32", ResumeThread, 1) { Thread* t = thread_of(rt, rt.arg(0)); if (!t) return 0xffffffff; bool was = t->suspended; t->suspended = false; return was; });
API("kernel32", SuspendThread, 1) { Thread* t = thread_of(rt, rt.arg(0)); if (!t) return 0xffffffff; bool was = t->suspended; t->suspended = true; return was; });
API("kernel32", SetThreadPriority, 2) { return 1; });
API("kernel32", GetThreadPriority, 1) { return 0; });
API("kernel32", TerminateThread, 2) { Thread* t = thread_of(rt, rt.arg(0)); if (t) t->state = Thread::Done; return 1; });
API("kernel32", CloseHandle, 1) {
  KObj* o = w32().get(rt.arg(0));
  if (o && o->fd >= 0) close(o->fd);
  w32().handles.erase(rt.arg(0)); return 1;
});

// ---- files -------------------------------------------------------------------------------------
API("kernel32", CreateFileA, 7) {
  std::string name = rt.str(rt.arg(0));
  uint32_t access = rt.arg(1), disp = rt.arg(4);
  bool write = access & 0x40000000;
  std::string host;
  if (!write && disp == 3) host = rt.vfs.resolve_read(name);
  else if (!write && disp == 4) host = rt.vfs.resolve_read(name);
  if (write || (host.empty() && (disp == 1 || disp == 2 || disp == 4))) {
    std::string r = rt.vfs.resolve_read(name);
    if (disp == 1 && !r.empty()) { set_err(rt, 80); return INVALID_HANDLE; }
    if (disp == 3 && r.empty()) { set_err(rt, 2); return INVALID_HANDLE; }
    host = rt.vfs.resolve_write(name, disp != 2 && disp != 5);
  }
  if (host.empty()) { set_err(rt, 2); if (getenv("GTA_TRACE_FILES")) fprintf(stderr, "[file] open FAIL %s\n", name.c_str()); return INVALID_HANDLE; }
  int flags = write ? O_RDWR : O_RDONLY;
  if (disp == 2 || disp == 5) flags |= O_TRUNC;
  if (disp == 1 || disp == 2 || disp == 4) flags |= O_CREAT;
  int fd = open(host.c_str(), flags, 0644);
  if (fd < 0 && write) fd = open(host.c_str(), (flags & ~O_RDWR) | O_RDONLY, 0644);
  if (fd < 0) { set_err(rt, 5); return INVALID_HANDLE; }
  struct stat st; fstat(fd, &st);
  if (S_ISDIR(st.st_mode)) { close(fd); set_err(rt, 5); return INVALID_HANDLE; }
  if (getenv("GTA_TRACE_FILES")) fprintf(stderr, "[file] open %s -> %s (%s)\n", name.c_str(), host.c_str(), write ? "rw" : "ro");
  if (const char* sf = getenv("GTA_STACK_ON_FILE"); sf && name.find(sf) != std::string::npos) {   // dev: guest return addresses on the stack at this open
    uint32_t sp = rt.cpu().esp(); fprintf(stderr, "[file]   stack:");
    for (int i = 0; i < 300; i++) { uint32_t v = rt.g.at<uint32_t>(sp + 4 * i); if (v >= 0x401000 && v < 0x857000) fprintf(stderr, " %x", v); }
    fprintf(stderr, "\n");
  }
  KObj o; o.type = KObj::File; o.fd = fd; o.path = host;
  return w32().new_handle(o);
});
API("kernel32", ReadFile, 5) {
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  uint32_t buf = rt.arg(1), n = rt.arg(2), rp = rt.arg(3), ov = rt.arg(4);
  ssize_t r;
  static const bool alog = getenv("GTA_AUDIO_LOG") != nullptr;
  if (alog && o->path.find("/SFX/") != std::string::npos) {
    off_t at = ov ? (off_t)rt.g.at<uint32_t>(ov + 8) | ((off_t)rt.g.at<uint32_t>(ov + 12) << 32) : lseek(o->fd, 0, SEEK_CUR);
    fprintf(stderr, "[audio] read %s off=%lld n=%u\n", o->path.c_str() + o->path.rfind('/') + 1, (long long)at, n);
  }
  if (ov) {
    off_t off = (off_t)rt.g.at<uint32_t>(ov + 8) | ((off_t)rt.g.at<uint32_t>(ov + 12) << 32);
    r = pread(o->fd, rt.g.ptr(buf), n, off);
    if (r < 0) r = 0;
    rt.g.at<uint32_t>(ov) = 0; rt.g.at<uint32_t>(ov + 4) = r;
    uint32_t ev = rt.g.at<uint32_t>(ov + 16);
    if (KObj* e = w32().get(ev)) e->signaled = true;
    lseek(o->fd, off + r, SEEK_SET);
  } else {
    r = read(o->fd, rt.g.ptr(buf), n);
    if (r < 0) { set_err(rt, 5); return 0; }
  }
  if (uint32_t end = rt.g.big_chunk_end(buf); end && r > 0 && buf + uint32_t(r) > end)   // dev: a read running past the end of a big heap chunk (streaming buffer) corrupts the next one
    fprintf(stderr, "[readfile] OVERRUN: %s read %zd bytes into %x, chunk ends at %x (%u bytes over), offset %lld\n", o->path.c_str(), r, buf, end, buf + uint32_t(r) - end, ov ? (long long)(rt.g.at<uint32_t>(ov + 8) | ((uint64_t)rt.g.at<uint32_t>(ov + 12) << 32)) : -1LL);
  if (static bool shown = false; !shown && rt.g.big_chunk_end(buf) && r > 0 && buf + uint32_t(r) > rt.g.big_chunk_end(buf)) {   // dev: who asked, and which streaming entries claim this size
    shown = true;
    uint32_t sp = rt.cpu().esp(); fprintf(stderr, "[readfile]   guest return addresses:");
    for (int i = 0; i < 300; i++) { uint32_t v = rt.g.at<uint32_t>(sp + 4 * i); if (v >= 0x401000 && v < 0x857000) fprintf(stderr, " %x", v); }
    { uint32_t head = rt.g.at<uint32_t>(0x8e3ff0), ring = rt.g.at<uint32_t>(0x8e3fec), tab = rt.g.at<uint32_t>(0x8e3ffc);   // CdStream thread's queue entry (48 bytes: sector, count, buffer, ...)
      if (ring > 0x400000 && tab > 0x400000) { uint32_t e = tab + 0x30 * rt.g.at<uint32_t>(ring + 4 * head); fprintf(stderr, "\n[readfile]   cdstream request %x:", e); for (int k = 0; k < 12; k++) fprintf(stderr, " %08x", rt.g.at<uint32_t>(e + 4 * k)); } }
    { uint32_t d = rt.g.at<uint32_t>(0x8e48d0);   // presumed CStreaming::ms_pExtraObjectsDir: CDirectory {entries, capacity, count}, entry {offset, size, char name[24]}
      fprintf(stderr, "\n[readfile]   extra-objects dir %x:", d);
      if (d > 0x400000 && d < 0x70000000) { uint32_t en = rt.g.at<uint32_t>(d), cap = rt.g.at<uint32_t>(d + 4), cnt = rt.g.at<uint32_t>(d + 8); fprintf(stderr, " entries=%x cap=%u count=%u:", en, cap, cnt);
        for (uint32_t i = 0; i < cnt && i < cap && i < 3000 && en > 0x400000 && en < 0x70000000; i++) { char nm[25] = {}; memcpy(nm, rt.g.ptr(en + 32 * i + 8), 24); if (i < 12 || strstr(nm, "ogloc") || strstr(nm, "special")) fprintf(stderr, " [%u]%s@%u+%u", i, nm, rt.g.at<uint32_t>(en + 32 * i), rt.g.at<uint32_t>(en + 32 * i + 4)); } } }
    uint32_t hits = 0;
    for (uint32_t id = 0; id < 26500 && hits < 24; id++) { uint32_t b = 0x8e4cc0 + 20 * id; uint8_t st = rt.g.at<uint8_t>(b + 0x10); if (st == 2 || st == 3 || st == 4) { hits++; fprintf(stderr, "\n[readfile]   streaming info id %u: state=%u img=%u cdpos=%u size=%u", id, st, rt.g.at<uint8_t>(b + 7), rt.g.at<uint32_t>(b + 8), rt.g.at<uint32_t>(b + 12)); } }
    fprintf(stderr, "\n");
  }
  if (rp) rt.g.at<uint32_t>(rp) = r;
  return 1;
});
API("kernel32", GetOverlappedResult, 4) {
  uint32_t ov = rt.arg(1);
  if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = rt.g.at<uint32_t>(ov + 4);
  return 1;
});
API("kernel32", WriteFile, 5) {
  uint32_t h = rt.arg(0);
  KObj* o = w32().get(h);
  if (!o || o->fd < 0) { if (h >= 0x10 && h <= 0x12) { if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = rt.arg(2); return 1; } set_err(rt, 6); return 0; }
  ssize_t r = write(o->fd, rt.g.ptr(rt.arg(1)), rt.arg(2));
  if (r < 0) { set_err(rt, 5); return 0; }
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = r;
  return 1;
});
API("kernel32", SetFilePointer, 4) {
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0xffffffff; }
  int64_t off = (int32_t)rt.arg(1);
  if (rt.arg(2)) off |= (int64_t)rt.g.at<int32_t>(rt.arg(2)) << 32;
  off_t r = lseek(o->fd, off, rt.arg(3) == 0 ? SEEK_SET : rt.arg(3) == 1 ? SEEK_CUR : SEEK_END);
  if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = uint64_t(r) >> 32;
  return uint32_t(r);
});
API("kernel32", GetFileSize, 2) {
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0xffffffff; }
  struct stat st; fstat(o->fd, &st);
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = uint64_t(st.st_size) >> 32;
  return uint32_t(st.st_size);
});
API("kernel32", SetEndOfFile, 1) {
  KObj* o = w32().get(rt.arg(0)); if (!o) return 0;
  return ftruncate(o->fd, lseek(o->fd, 0, SEEK_CUR)) == 0;
});
API("kernel32", FlushFileBuffers, 1) { return 1; });
API("kernel32", GetFileType, 1) { return rt.arg(0) >= 0x10 && rt.arg(0) <= 0x12 ? 2 : 1; });
API("kernel32", GetStdHandle, 1) { return 0x10 + (rt.arg(0) == 0xfffffff6 ? 0 : rt.arg(0) == 0xfffffff5 ? 1 : 2); });
API("kernel32", SetStdHandle, 2) { return 1; });
API("kernel32", GetFileAttributesA, 1) {
  std::string n = rt.str(rt.arg(0));
  if (rt.vfs.is_dir(n)) return 0x10;
  if (!rt.vfs.resolve_read(n).empty()) return 0x80;
  set_err(rt, 2); return 0xffffffff;
});
API("kernel32", DeleteFileA, 1) {
  std::string n = rt.str(rt.arg(0));
  std::string h = rt.vfs.resolve_write(n, false);
  if (unlink(h.c_str()) == 0) return 1;
  set_err(rt, 2); return 0;
});
API("kernel32", CreateDirectoryA, 2) {
  std::string h = rt.vfs.resolve_write(rt.str(rt.arg(0)) + "/x", false);
  h.resize(h.size() - 2);
  return mkdir(h.c_str(), 0755) == 0 || errno == EEXIST;
});
API("kernel32", GetCurrentDirectoryA, 2) {
  const std::string& c = rt.vfs.cwd; uint32_t n = rt.arg(0);
  if (n <= c.size()) return c.size() + 1;
  strcpy((char*)rt.g.ptr(rt.arg(1)), c.c_str()); return c.size();
});
API("kernel32", SetCurrentDirectoryA, 1) {
  std::string n = rt.vfs.normalize(rt.str(rt.arg(0)));
  std::replace(n.begin(), n.end(), '/', '\\'); rt.vfs.cwd = "C:" + n; return 1;
});
API("kernel32", GetFullPathNameA, 4) {
  std::string n = rt.vfs.normalize(rt.str(rt.arg(0)));
  std::replace(n.begin(), n.end(), '/', '\\'); n = "C:" + n;
  if (n.size() + 1 > rt.arg(1)) return n.size() + 1;
  strcpy((char*)rt.g.ptr(rt.arg(2)), n.c_str());
  if (rt.arg(3)) { auto p = n.find_last_of('\\'); rt.g.at<uint32_t>(rt.arg(3)) = rt.arg(2) + p + 1; }
  return n.size();
});
API("kernel32", GetDiskFreeSpaceA, 5) {
  for (int i = 1; i <= 4; i++) rt.g.at<uint32_t>(rt.arg(i)) = i == 1 ? 8 : i == 2 ? 512 : 1000000;
  return 1;
});
API("kernel32", GetVolumeInformationA, 8) {
  if (rt.arg(1)) strcpy((char*)rt.g.ptr(rt.arg(1)), "GTASA");
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0x1234;
  if (rt.arg(4)) rt.g.at<uint32_t>(rt.arg(4)) = 255;
  if (rt.arg(5)) rt.g.at<uint32_t>(rt.arg(5)) = 0x3;
  if (rt.arg(6)) strcpy((char*)rt.g.ptr(rt.arg(6)), "NTFS");
  return 1;
});
API("kernel32", GetDriveTypeA, 1) { return 3; });
API("kernel32", GetLogicalDriveStringsA, 2) { memcpy(rt.g.ptr(rt.arg(1)), "C:\\\0\0", 5); return 4; });
API("kernel32", GetSystemDirectoryA, 2) { strcpy((char*)rt.g.ptr(rt.arg(0)), "C:\\WINDOWS\\system32"); return 19; });

// ---- file mapping ----------------------------------------------------------------------------
// Named file mappings used by mods (ModLoader/plugin-sdk) for cross-module shared memory. The guest
// is one process, so a named section is one guest-heap buffer and every view of it aliases it.
static std::map<std::string, std::pair<uint32_t, uint32_t>>& mapping_sections() { static std::map<std::string, std::pair<uint32_t, uint32_t>> m; return m; }   // name -> {base, size}
static uint32_t mapping_anon_seq = 0;
API("kernel32", CreateFileMappingA, 6) {   // (file, attrs, protect, sizeHigh, sizeLow, name)
  uint32_t file = rt.arg(0), size = rt.arg(4), np = rt.arg(5);
  if (rt.arg(3)) { set_err(rt, 87); return 0; }   // a section larger than the 32-bit guest cannot exist
  if (!size && file != INVALID_HANDLE) {          // like Windows: size 0 means the size of the file
    KObj* f = w32().get(file);
    struct stat st{};
    if (!f || f->fd < 0 || fstat(f->fd, &st) || !st.st_size) { set_err(rt, 87); return 0; }
    size = uint32_t(st.st_size);
  }
  if (!size) { set_err(rt, 87); return 0; }       // pagefile-backed sections need an explicit size, like Windows
  std::string name = np ? rt.str(np) : "\x01" "anon" + std::to_string(++mapping_anon_seq);
  auto it = mapping_sections().find(name);
  bool existed = it != mapping_sections().end();
  if (!existed) it = mapping_sections().emplace(name, std::make_pair(rt.g.heap_alloc(size), size)).first;
  KObj o; o.type = KObj::Mapping; o.path = name;
  uint32_t h = w32().new_handle(o);
  set_err(rt, existed ? 183 : 0);   // ERROR_ALREADY_EXISTS when the named section was already created
  return h;
});
API("kernel32", OpenFileMappingA, 3) {   // (access, inherit, name)
  uint32_t np = rt.arg(2);
  if (!np || !*rt.g.ptr(np)) { set_err(rt, 87); return 0; }
  std::string name = rt.str(np);
  auto it = mapping_sections().find(name);
  if (it == mapping_sections().end()) { set_err(rt, 2); return 0; }   // ERROR_FILE_NOT_FOUND
  KObj o; o.type = KObj::Mapping; o.path = name;
  return w32().new_handle(o);
});
API("kernel32", MapViewOfFile, 5) {   // (mapping, access, offHigh, offLow, bytes)
  KObj* o = w32().get(rt.arg(0));
  if (!o || o->type != KObj::Mapping) { set_err(rt, 6); return 0; }
  auto it = mapping_sections().find(o->path);
  if (it == mapping_sections().end()) { set_err(rt, 6); return 0; }
  if (rt.arg(2) || rt.arg(3) > it->second.second) { set_err(rt, 87); return 0; }
  return it->second.first + rt.arg(3);   // views of a section alias its storage, like views in one process do
});
API("kernel32", UnmapViewOfFile, 1) {
  for (auto& kv : mapping_sections()) if (rt.arg(0) >= kv.second.first && rt.arg(0) - kv.second.first < kv.second.second) return 1;
  set_err(rt, 487); return 0;   // ERROR_INVALID_ADDRESS
});
API("kernel32", ReadDirectoryChangesW, 8) { set_err(rt, 1); return 0; });   // no directory watching: ModLoader's auto-refresh probe fails and stays off

// FindFirstFile / FindNextFile with simple wildcard support (* and ?)
static bool wild(const char* p, const char* s) {
  if (!*p) return !*s;
  if (p[0] == '*' && p[1] == '.' && p[2] == '*' && !p[3]) return true;   // "*.*" matches every name, with or without a dot, like Windows (ModLoader walks the mod folders with it)
  if (*p == '*') return wild(p + 1, s) || (*s && wild(p, s + 1));
  return *s && (*p == '?' || tolower(*p) == tolower(*s)) && wild(p + 1, s + 1);
}
static void fill_find(Runtime& rt, uint32_t p, KObj& o) {
  const std::string& n = o.names[o.pos];
  std::string hostp = rt.vfs.resolve_read(o.find_dir + "\\" + n);
  struct stat st{}; if (!hostp.empty()) stat(hostp.c_str(), &st);
  memset(rt.g.ptr(p), 0, 320);
  rt.g.at<uint32_t>(p) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
  rt.g.at<uint32_t>(p + 28) = uint64_t(st.st_size) >> 32; rt.g.at<uint32_t>(p + 32) = uint32_t(st.st_size);
  strncpy((char*)rt.g.ptr(p + 44), n.c_str(), 259);
}
API("kernel32", FindFirstFileA, 2) {
  std::string pat = rt.str(rt.arg(0));
  auto sl = pat.find_last_of("\\/");
  std::string dir = sl == std::string::npos ? "." : pat.substr(0, sl), mask = sl == std::string::npos ? pat : pat.substr(sl + 1);
  KObj o; o.type = KObj::Find; o.find_dir = dir;
  std::vector<std::string> hosts;
  std::string nd = rt.vfs.normalize(dir);
  for (int pass = 0; pass < 2; pass++) {
    std::string root = pass == 0 ? rt.vfs.overlay_path(nd) : "";
    if (pass == 1) {
      if (lower(nd.substr(0, 4)) != "/gta") continue;
      root = rt.vfs.find_ci(rt.vfs.game_dir_, nd.substr(4));
    }
    if (root.empty()) continue;
    if (DIR* d = opendir(root.c_str())) {
      while (auto* e = readdir(d))
        // De-dup case-insensitively: the overlay and the game dir can hold the same name with different casing
        // (e.g. an overlay "gta6 hud" next to a game dir "GTA6 HUD"); Windows would never report both entries,
        // and the duplicate makes ModLoader scan the same mod twice so its files are never installed.
        if (wild(mask.c_str(), e->d_name) && std::none_of(o.names.begin(), o.names.end(),
              [&](const std::string& s) { return lower(s) == lower(e->d_name); })) o.names.push_back(e->d_name);
      closedir(d);
    }
  }
  if (o.names.empty()) { set_err(rt, 2); return INVALID_HANDLE; }
  std::sort(o.names.begin(), o.names.end());
  fill_find(rt, rt.arg(1), o);
  return w32().new_handle(o);
});
API("kernel32", FindNextFileA, 2) {
  KObj* o = w32().get(rt.arg(0)); if (!o) return 0;
  if (++o->pos >= o->names.size()) { set_err(rt, 18); return 0; }
  fill_find(rt, rt.arg(1), *o); return 1;
});
API("kernel32", FindClose, 1) { w32().handles.erase(rt.arg(0)); return 1; });

// resources of injected modules: win32_wide.cpp (the game exe's own .rsrc is tiny, so it reports not found)

}  // namespace gta

namespace gta {
API("kernel32", InitializeCriticalSectionAndSpinCount, 2) {
  uint32_t p = rt.arg(0); memset(rt.g.ptr(p), 0, 24); rt.g.at<int32_t>(p + 4) = -1; return 1;
});
}  // namespace gta
