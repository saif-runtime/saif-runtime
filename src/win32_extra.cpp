// Win32 / BASS surface the SA-MP client imports on top of what the game itself needs (see docs/MULTIPLAYER.md).
#include <time.h>

#include <cstdio>
#include <cstring>

#include <map>
#include <set>
#include "bass_stream.h"
#include "jit.h"
#include "win32.h"

namespace gta {

static constexpr uint32_t kProcessHeap = 0x10000000;

// ---- kernel32 -------------------------------------------------------------------------------------
API("kernel32", FileTimeToLocalFileTime, 2) { rt.g.at<uint64_t>(rt.arg(1)) = rt.g.at<uint64_t>(rt.arg(0)); return 1; });
API("kernel32", FileTimeToSystemTime, 2) {
  uint64_t ft = rt.g.at<uint64_t>(rt.arg(0));
  time_t t = time_t(ft / 10000000ull) - 11644473600ll;
  struct tm tm; gmtime_r(&t, &tm);
  uint32_t p = rt.arg(1);
  uint16_t v[8] = {uint16_t(tm.tm_year + 1900), uint16_t(tm.tm_mon + 1), uint16_t(tm.tm_wday), uint16_t(tm.tm_mday),
                   uint16_t(tm.tm_hour), uint16_t(tm.tm_min), uint16_t(tm.tm_sec), uint16_t((ft / 10000) % 1000)};
  memcpy(rt.g.ptr(p), v, sizeof v);
  return 1;
});
// ---- SEH / C++ exceptions ---------------------------------------------------------------------------
// RaiseException walks the FS:[0] registration chain in guest code (a small x86 stub in the thunk area), calling each handler like ntdll's KiUserExceptionDispatcher, so the CRT's
// __CxxFrameHandler3 / __except_handler4 of injected DLLs run natively and jump to their catch blocks. RtlUnwind is the matching stub. Hardware faults are not dispatched.
static const uint8_t kSehStub[] = {0x8b, 0x7c, 0x24, 0x04, 0x8b, 0x5c, 0x24, 0x08, 0x64, 0x8b, 0x35, 0x00, 0x00, 0x00, 0x00, 0x83, 0xfe, 0xff, 0x74, 0x1f, 0x83, 0xec, 0x08, 0x54, 0x53, 0x56, 0x57, 0xff, 0x56, 0x04, 0x83, 0xc4, 0x18, 0x85, 0xc0, 0x74, 0x04, 0x8b, 0x36, 0xeb, 0xe6, 0x6a, 0x00, 0x53, 0xb8, 0x11, 0x11, 0x11, 0x11, 0xff, 0xd0, 0x57, 0xb8, 0x22, 0x22, 0x22, 0x22, 0xff, 0xd0, 0xcc, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x55, 0x89, 0xe5, 0x53, 0x56, 0x57, 0x81, 0xec, 0x24, 0x03, 0x00, 0x00, 0x89, 0xe7, 0x31, 0xc0, 0xb9, 0xc9, 0x00, 0x00, 0x00, 0xf3, 0xab, 0x8b, 0x5d, 0x08, 0x8b, 0x7d, 0x10, 0x85, 0xff, 0x75, 0x03, 0x8d, 0x7d, 0xa4, 0x64, 0x8b, 0x35, 0x00, 0x00, 0x00, 0x00, 0x83, 0xfe, 0xff, 0x74, 0x26, 0x39, 0xde, 0x74, 0x22, 0x83, 0x4f, 0x04, 0x02, 0x8d, 0x45, 0x9c, 0x50, 0x8d, 0x85, 0xd0, 0xfc, 0xff, 0xff, 0x50, 0x56, 0x57, 0xff, 0x56, 0x04, 0x83, 0xc4, 0x10, 0x8b, 0x36, 0x64, 0x89, 0x35, 0x00, 0x00, 0x00, 0x00, 0xeb, 0xd5, 0x64, 0x89, 0x35, 0x00, 0x00, 0x00, 0x00, 0x8b, 0x45, 0x14, 0x8d, 0x65, 0xf4, 0x5f, 0x5e, 0x5b, 0x5d, 0xc2, 0x10, 0x00};
static uint32_t g_seh_stub = 0;   // guest page holding the stub (the thunk range is never JIT-translated)
static constexpr uint32_t kSehUnwindOff = 0x80;

static void seh_install(Runtime& rt) {
  if (g_seh_stub) return;
  g_seh_stub = rt.g.virtual_alloc(0, 0x1000);
  uint8_t* p = rt.g.ptr(g_seh_stub);
  memcpy(p, kSehStub, sizeof kSehStub);
  uint32_t cont = rt.make_thunk("ntdll", "NtContinue"), unh = rt.make_thunk("ntdll", "SaifUnhandledException");
  for (size_t i = 0; i + 4 <= sizeof kSehStub; i++) {
    uint32_t v; memcpy(&v, p + i, 4);
    if (v == 0x11111111) memcpy(p + i, &cont, 4);
    else if (v == 0x22222222) memcpy(p + i, &unh, 4);
  }
}

API("kernel32", RaiseException, 4) {
  if (rt.arg(0) == 0x406D1388) return 0;   // MS_VC_EXCEPTION: the "name this thread" convention a debugger consumes; without one (and without a guest handler on a MinGW build) it must simply return
  seh_install(rt);
  Cpu& c = rt.cpu();
  uint32_t esp = c.esp(), ret = rt.g.at<uint32_t>(esp), code = rt.arg(0), flags = rt.arg(1), n = rt.arg(2) > 15 ? 15 : rt.arg(2), args = rt.arg(3);
  uint32_t sp = (esp - 0x500) & ~15u, rec = sp, ctx = sp + 0x60;
  memset(rt.g.ptr(sp), 0, 0x60 + 0x2cc);
  rt.g.at<uint32_t>(rec) = code; rt.g.at<uint32_t>(rec + 4) = flags; rt.g.at<uint32_t>(rec + 12) = ret; rt.g.at<uint32_t>(rec + 16) = n;
  if (args) for (uint32_t i = 0; i < n; i++) rt.g.at<uint32_t>(rec + 20 + i * 4) = rt.g.at<uint32_t>(args + i * 4);
  rt.g.at<uint32_t>(ctx) = 0x10007;
  static const std::pair<uint32_t, int> regs[] = {{0x9c, UC_X86_REG_EDI}, {0xa0, UC_X86_REG_ESI}, {0xa4, UC_X86_REG_EBX}, {0xa8, UC_X86_REG_EDX}, {0xac, UC_X86_REG_ECX}, {0xb0, UC_X86_REG_EAX}, {0xb4, UC_X86_REG_EBP}};
  for (auto& [off, r] : regs) rt.g.at<uint32_t>(ctx + off) = c.reg(r);
  rt.g.at<uint32_t>(ctx + 0xb8) = ret; rt.g.at<uint32_t>(ctx + 0xc4) = esp + 20;
  uint32_t nsp = sp - 12;
  rt.g.at<uint32_t>(nsp) = 0; rt.g.at<uint32_t>(nsp + 4) = rec; rt.g.at<uint32_t>(nsp + 8) = ctx;
  rt.jump_to(g_seh_stub, nsp);
  return 0; });
API("ntdll", NtContinue, 2) {
  Cpu& c = rt.cpu();
  uint32_t ctx = rt.arg(0);
  static const std::pair<uint32_t, int> regs[] = {{0x9c, UC_X86_REG_EDI}, {0xa0, UC_X86_REG_ESI}, {0xa4, UC_X86_REG_EBX}, {0xa8, UC_X86_REG_EDX}, {0xac, UC_X86_REG_ECX}, {0xb0, UC_X86_REG_EAX}, {0xb4, UC_X86_REG_EBP}};
  for (auto& [off, r] : regs) c.set_reg(r, rt.g.at<uint32_t>(ctx + off));
  rt.jump_to(rt.g.at<uint32_t>(ctx + 0xb8), rt.g.at<uint32_t>(ctx + 0xc4));
  return 0; });
API("ntdll", SaifUnhandledException, 1) {
  uint32_t rec = rt.arg(0);
  fprintf(stderr, "[seh] unhandled exception 0x%08x at 0x%08x\n", rt.g.at<uint32_t>(rec), rt.g.at<uint32_t>(rec + 12));
  rt.exiting = true; rt.exit_code = 0xdead0004;
  return 0; });
API("kernel32", RtlUnwind, 4) { seh_install(rt); rt.jump_to(g_seh_stub + kSehUnwindOff, rt.cpu().esp()); return 0; });
API("kernel32", SetProcessAffinityMask, 2) { return 1; });
API("kernel32", ExitThread, 1) { rt.cur->exit_code = rt.arg(0); rt.cur->state = Thread::Done; rt.yield(); return 0; });
API("kernel32", FreeLibraryAndExitThread, 2) { rt.cur->exit_code = rt.arg(1); rt.cur->state = Thread::Done; rt.yield(); return 0; });   // modules are never unloaded, so this is ExitThread
API("kernel32", GlobalMemoryStatusEx, 1) {
  uint32_t p = rt.arg(0);
  memset(rt.g.ptr(p + 4), 0, 60);
  rt.g.at<uint32_t>(p) = 64;
  rt.g.at<uint64_t>(p + 8) = 4ull << 30; rt.g.at<uint64_t>(p + 16) = 3ull << 30;
  rt.g.at<uint64_t>(p + 24) = 8ull << 30; rt.g.at<uint64_t>(p + 32) = 6ull << 30;
  rt.g.at<uint64_t>(p + 40) = 2ull << 30; rt.g.at<uint64_t>(p + 48) = 1ull << 30;
  return 1;
});
API("kernel32", lstrcmpA, 2) { return strcmp((char*)rt.g.ptr(rt.arg(0)), (char*)rt.g.ptr(rt.arg(1))); });
API("kernel32", GetVersionExW, 1) {
  uint32_t p = rt.arg(0);
  memset(rt.g.ptr(p + 4), 0, rt.g.at<uint32_t>(p) - 4);
  rt.g.at<uint32_t>(p + 4) = 5; rt.g.at<uint32_t>(p + 8) = 1; rt.g.at<uint32_t>(p + 12) = 2600; rt.g.at<uint32_t>(p + 16) = 2;
  return 1;
});
API("kernel32", IsDBCSLeadByteEx, 2) { return 0; });
API("kernel32", GetProcessHeap, 0) { return kProcessHeap; });
API("kernel32", GlobalAlloc, 2) { return rt.g.heap_alloc(rt.arg(1), rt.arg(0) & 0x40); });
API("kernel32", GlobalLock, 1) { return rt.arg(0); });
API("kernel32", GlobalUnlock, 1) { return 0; });
API("kernel32", GlobalFree, 1) { rt.g.heap_free(rt.arg(0)); return 0; });
API("kernel32", lstrlenW, 1) { uint32_t p = rt.arg(0), n = 0; if (p) while (rt.g.at<uint16_t>(p + 2 * n)) n++; return n; });
API("kernel32", lstrcpynA, 3) {
  uint32_t d = rt.arg(0), s = rt.arg(1), n = rt.arg(2);
  if (!n) return 0;
  uint32_t i = 0;
  for (; i + 1 < n && rt.g.at<uint8_t>(s + i); i++) rt.g.at<uint8_t>(d + i) = rt.g.at<uint8_t>(s + i);
  rt.g.at<uint8_t>(d + i) = 0;
  return d;
});
API("kernel32", FlushInstructionCache, 3) { if (code_may_change()) { if (rt.arg(1)) rt.jit->invalidate_range(rt.arg(1), rt.arg(2)); else rt.jit->invalidate(); } return 1; });
API("kernel32", SetEvent, 1) { KObj* o = w32().get(rt.arg(0)); if (!o) return 0; o->signaled = true; return 1; });
API("kernel32", ResetEvent, 1) { KObj* o = w32().get(rt.arg(0)); if (!o) return 0; o->signaled = false; return 1; });
API("kernel32", MoveFileA, 2) {
  std::string src = rt.vfs.resolve_read(rt.str(rt.arg(0)));
  if (src.empty()) { set_err(rt, 2); return 0; }
  std::string dst = rt.vfs.resolve_write(rt.str(rt.arg(1)), false);
  FILE* a = fopen(src.c_str(), "rb"); FILE* b = fopen(dst.c_str(), "wb");
  if (!a || !b) { if (a) fclose(a); if (b) fclose(b); set_err(rt, 5); return 0; }
  char buf[1 << 16]; size_t k;
  while ((k = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, k, b);
  fclose(a); fclose(b);
  return 1;
});
API("kernel32", CreateToolhelp32Snapshot, 2) { KObj o; o.type = KObj::Std; return w32().new_handle(o); });
API("kernel32", Module32First, 2) { set_err(rt, 18); return 0; });
API("kernel32", Module32Next, 2) { set_err(rt, 18); return 0; });
// Fiber-local storage maps onto the TLS slots (no destructor callbacks).
API("kernel32", FlsAlloc, 1) { return w32().tls_next < 64 ? w32().tls_next++ : 0xffffffff; });
API("kernel32", FlsFree, 1) { return 1; });
API("kernel32", FlsGetValue, 1) { rt.last_error() = 0; return rt.g.at<uint32_t>(rt.cur->teb + 0xe10 + 4 * rt.arg(0)); });
API("kernel32", FlsSetValue, 2) { rt.g.at<uint32_t>(rt.cur->teb + 0xe10 + 4 * rt.arg(0)) = rt.arg(1); return 1; });

// ---- gdi32 / psapi / shell32 / comctl32 ---------------------------------------------------------------------
API("gdi32", GetDCOrgEx, 2) { return 0; });
API("gdi32", GetClipBox, 2) { return 0; });
API("gdi32", DeleteDC, 1) { return 1; });
API("gdi32", GetDIBits, 7) { return 0; });
API("gdi32", GetObjectA, 3) { return 0; });
API("gdi32", GetStockObject, 1) { return 0x00040000 + rt.arg(0); });
API("gdi32", AddFontResourceA, 1) { return 1; });
API("psapi", GetProcessMemoryInfo, 3) {
  uint32_t p = rt.arg(1), cb = rt.arg(2);
  memset(rt.g.ptr(p), 0, cb);
  rt.g.at<uint32_t>(p) = cb;
  if (cb >= 24) { rt.g.at<uint32_t>(p + 12) = 600u << 20; rt.g.at<uint32_t>(p + 16) = 600u << 20; }   // working set
  return 1;
});
API("kernel32", DisableThreadLibraryCalls, 1) { return 1; });
const char* shell_folder_dir(int csidl) {
  return csidl == 0x05 || csidl == 0x2e ? "C:\\Users\\player\\Documents" : csidl == 0x1c ? "C:\\Users\\player\\AppData\\Local" : "C:\\Users\\player\\AppData\\Roaming";
}
API("shell32", SHGetFolderPathW, 5) {   // (hwnd, csidl, token, flags, path): fixed per-user folders of the nominal "player" account (writes still go through the overlay)
  int csidl = rt.arg(1) & 0xff;
  const char* dir = shell_folder_dir(csidl);
  uint32_t p = rt.arg(4);
  for (size_t i = 0;; i++) { rt.g.at<uint16_t>(p + 2 * i) = (uint8_t)dir[i]; if (!dir[i]) break; }
  return 0;
});
// Process token: a plain, non-elevated user token (every TOKEN_* query reports zeroes: not elevated, no privileges).
API("advapi32", OpenProcessToken, 3) { KObj o; o.type = KObj::Std; if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = w32().new_handle(o); return 1; });
API("advapi32", OpenThreadToken, 4) { set_err(rt, 1008); return 0; });   // ERROR_NO_TOKEN: no impersonation
API("advapi32", GetTokenInformation, 5) {   // (token, class, buf, len, retlen): TokenUser/Owner/PrimaryGroup (1/4/5) = a fixed SID S-1-5-21-1000; anything else = one zero DWORD (not elevated, no privileges)
  uint32_t buf = rt.arg(2), len = rt.arg(3), ret = rt.arg(4), cls = rt.arg(1), sidlike = cls == 1 || cls == 4 || cls == 5;
  uint32_t need = sidlike ? 8 + 16 : 4;
  if (ret) rt.g.at<uint32_t>(ret) = need;
  if (!buf || len < need) { set_err(rt, 122); return 0; }
  memset(rt.g.ptr(buf), 0, need);
  if (sidlike) {
    rt.g.at<uint32_t>(buf) = buf + 8;
    uint8_t* sid = (uint8_t*)rt.g.ptr(buf + 8);   // revision 1, 2 sub-authorities, NT authority
    sid[0] = 1; sid[1] = 2; sid[7] = 5; sid[8] = 21; sid[12] = 0xe8; sid[13] = 3;
  }
  return 1;
});
API("advapi32", DuplicateToken, 3) { KObj o; o.type = KObj::Std; if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = w32().new_handle(o); return 1; });
API("advapi32", AllocateAndInitializeSid, 11) { if (rt.arg(10)) rt.g.at<uint32_t>(rt.arg(10)) = rt.g.heap_alloc(32); return 1; });   // admin-group SIDs are never matched: the token is not a member of anything special
API("advapi32", FreeSid, 1) { if (rt.arg(0)) rt.g.heap_free(rt.arg(0)); return 0; });
API("advapi32", CheckTokenMembership, 3) { if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = 0; return 1; });
// Access checks (write-ability probes): the nominal user owns everything it can see, so every check grants the requested access.
API("advapi32", GetFileSecurityW, 5) {   // (file, info, SD, len, needed*): a 64-byte zeroed descriptor
  if (rt.arg(4)) rt.g.at<uint32_t>(rt.arg(4)) = 64;
  if (!rt.arg(2) || rt.arg(3) < 64) { set_err(rt, 122); return 0; }
  memset(rt.g.ptr(rt.arg(2)), 0, 64);
  return 1;
});
API("advapi32", MapGenericMask, 2) { return 0; });
API("advapi32", AccessCheck, 8) {   // (SD, token, desired, mapping, privs, privlen*, granted*, status*)
  if (rt.arg(6)) rt.g.at<uint32_t>(rt.arg(6)) = rt.arg(2);
  if (rt.arg(7)) rt.g.at<uint32_t>(rt.arg(7)) = 1;
  return 1;
});
// SIDs are 8 + 4*subauthorities bytes; ACL / security-descriptor builders accept anything and keep no state (nothing enforces them).
API("advapi32", GetLengthSid, 1) { uint32_t p = rt.arg(0); return p ? 8 + 4 * rt.g.at<uint8_t>(p + 1) : 0; });
API("advapi32", IsValidSid, 1) { return rt.arg(0) != 0; });
API("advapi32", CopySid, 3) { uint32_t src = rt.arg(2); if (!src) return 0; memcpy(rt.g.ptr(rt.arg(1)), rt.g.ptr(src), std::min<uint32_t>(rt.arg(0), 8 + 4 * rt.g.at<uint8_t>(src + 1))); return 1; });
API("advapi32", EqualSid, 2) { uint32_t a = rt.arg(0), b = rt.arg(1), n = 8 + 4 * rt.g.at<uint8_t>(a + 1); return n == 8 + 4 * rt.g.at<uint8_t>(b + 1) && !memcmp(rt.g.ptr(a), rt.g.ptr(b), n); });
API("advapi32", InitializeSecurityDescriptor, 2) { memset(rt.g.ptr(rt.arg(0)), 0, 20); rt.g.at<uint8_t>(rt.arg(0)) = 1; return 1; });
API("advapi32", SetSecurityDescriptorDacl, 4) { return 1; });
API("advapi32", SetSecurityDescriptorOwner, 3) { return 1; });
API("advapi32", InitializeAcl, 3) { memset(rt.g.ptr(rt.arg(0)), 0, 8); rt.g.at<uint8_t>(rt.arg(0)) = 2; rt.g.at<uint16_t>(rt.arg(0) + 2) = 8; return 1; });
API("advapi32", AddAccessAllowedAce, 4) { return 1; });
API("kernel32", CreateNamedPipeW, 8) { set_err(rt, 5); return 0xffffffff; });   // no IPC: crash-handler servers (Breakpad in SALodLights) just fail to start
API("ole32", CoTaskMemAlloc, 1) { return rt.g.heap_alloc(rt.arg(0), false); });
API("ole32", CoTaskMemFree, 1) { if (rt.arg(0)) rt.g.heap_free(rt.arg(0)); return 0; });
API("shell32", SHGetKnownFolderPath, 4) {   // (rfid, flags, token, PWSTR*): same nominal "player" folders as SHGetFolderPathW; the string is CoTaskMemAlloc'd
  uint32_t g = rt.arg(0);
  uint32_t d1 = rt.g.at<uint32_t>(g);
  int csidl = d1 == 0xFDD39AD0 ? 0x05 : d1 == 0xF1B32785 ? 0x1c : 0x1a;   // Documents, LocalAppData; everything else (RoamingAppData, Profile, ...) = roaming
  const char* dir = shell_folder_dir(csidl);
  uint32_t n = strlen(dir), p = rt.g.heap_alloc(2 * (n + 1), false);
  for (uint32_t i = 0; i <= n; i++) rt.g.at<uint16_t>(p + 2 * i) = (uint8_t)dir[i];
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = p;
  return 0;
});
API("shlwapi", PathAppendW, 2) {   // (path, more): path += "\\" + more
  uint32_t p = rt.arg(0), m = rt.arg(1), n = 0;
  while (rt.g.at<uint16_t>(p + 2 * n)) n++;
  while (rt.g.at<uint16_t>(m) == '\\') m += 2;
  if (n && rt.g.at<uint16_t>(p + 2 * (n - 1)) != '\\') rt.g.at<uint16_t>(p + 2 * n++) = '\\';
  for (uint16_t c; (c = rt.g.at<uint16_t>(m)); m += 2) rt.g.at<uint16_t>(p + 2 * n++) = c;
  rt.g.at<uint16_t>(p + 2 * n) = 0;
  return 1;
});
API("shell32", ExtractIconA, 3) { return 0; });
static ApiReg comctl_init("comctl32!#17", 0, [](Runtime&) -> uint32_t { return 0; });

// ---- BASS (the client's internet radio / audio streams): URL streams play through AVPlayer (bass_stream.mm); 3D is approximated by distance volume -----
static const bool g_bass_log = getenv("GTA_BASS_LOG") != nullptr;   // dev: log what the audio plugin / client ask BASS to do
#include <ctime>
static const char* bassl_ts() { static char b[16]; time_t t = time(nullptr); struct tm m; localtime_r(&t, &m); snprintf(b, sizeof b, "%02d:%02d:%02d", m.tm_hour, m.tm_min, m.tm_sec); return b; }
#define BASSL(fmt, ...) fprintf(stderr, "[bassl %s] " fmt, bassl_ts(), ##__VA_ARGS__)
static float bf(uint32_t a) { float f; memcpy(&f, &a, 4); return f; }
static std::set<uint32_t> g_bass_3d;   // channels created with BASS_SAMPLE_3D: only those get the distance model, others (the audio plugin's) do their own falloff via BASS_ATTRIB_VOL
static std::map<uint32_t, uint32_t> g_bass_mix;
static uint32_t g_bass_mix_next = 0x5a5b0000;
static uint32_t bh(uint32_t h) { auto it = g_bass_mix.find(h); return it == g_bass_mix.end() ? h : it->second; }
API("bass", BASS_Init, 5) { return 1; });   // (device, freq, flags, win, clsid): what CLEO's audio plugin pushes
static ApiReg bass_init_samp("bass!BASS_Init@samp", 4, [](Runtime&) -> uint32_t { return 1; });   // the SA-MP client's call site pops one argument less (bound by dll_loader.cpp)
API("bass", BASS_Free, 0) { return 1; });
API("bass", BASS_SetConfig, 2) { return 1; });
API("bass", BASS_SetConfigPtr, 2) { return 1; });
API("bass", BASS_SetEAXParameters, 5) { return 1; });
API("bass", BASS_StreamFree, 1) { if (g_bass_log) BASSL("Free %x\n", rt.arg(0)); bassStreamFree(bh(rt.arg(0))); return 1; });
API("bass", BASS_ChannelGetTags, 2) { return 0; });
API("bass", BASS_StreamGetFilePosition, 2) { return 0; });
API("bass", BASS_ChannelSetSync, 6) { return 0; });
API("bass", BASS_ChannelPlay, 2) { if (g_bass_log) BASSL("Play %x (-> %x)\n", rt.arg(0), bh(rt.arg(0))); bassStreamPlay(bh(rt.arg(0))); return 1; });
API("bass", BASS_StreamCreateURL, 5) {   // (url, offset, flags, proc, user)
  if (g_bass_log) BASSL("StreamCreateURL flags %x\n", rt.arg(2));
  uint32_t h = bassStreamCreate((const char*)rt.g.ptr(rt.arg(0)));
  if (h && (rt.arg(2) & 8)) g_bass_3d.insert(h);
  return h;
});
API("bass", BASS_ChannelStop, 1) { if (g_bass_log) BASSL("Stop %x\n", rt.arg(0)); bassStreamStop(bh(rt.arg(0))); return 1; });
API("bass", BASS_Apply3D, 0) { return 1; });
API("bass", BASS_ChannelSet3DPosition, 4) { float p[3]; memcpy(p, rt.g.ptr(rt.arg(1)), 12); if (g_bass_log) BASSL("Set3DPosition %x pos %.1f %.1f %.1f\n", rt.arg(0), p[0], p[1], p[2]); if (g_bass_3d.count(bh(rt.arg(0)))) bassStreamSet3D(bh(rt.arg(0)), p, 0, 0, false); return 1; });
API("bass", BASS_ChannelSet3DAttributes, 7) { if (g_bass_log) BASSL("Set3DAttributes %x mode %d min %.1f max %.1f\n", rt.arg(0), (int)rt.arg(1), bf(rt.arg(2)), bf(rt.arg(3))); float mn, mx; uint32_t a = rt.arg(2), b = rt.arg(3); memcpy(&mn, &a, 4); memcpy(&mx, &b, 4); if (g_bass_3d.count(bh(rt.arg(0)))) bassStreamSet3D(bh(rt.arg(0)), nullptr, mn, mx, true); return 1; });
API("bass", BASS_Set3DPosition, 4) { float p[3]; memcpy(p, rt.g.ptr(rt.arg(0)), 12); if (g_bass_log) { static int n; if (n++ % 120 == 0) BASSL("listener %.1f %.1f %.1f\n", p[0], p[1], p[2]); } bassSetListener(p); return 1; });
API("bass", BASS_Set3DFactors, 3) { return 1; });

// bassmix: a mixer is an alias for the one channel added to it (the audio plugin plays one stream per mixer); handlers resolve it through bh().
API("bassmix", BASS_Mixer_StreamCreate, 3) { uint32_t h = g_bass_mix_next += 4; g_bass_mix[h] = h; return h; });   // (freq, chans, flags)
API("bassmix", BASS_Mixer_StreamAddChannel, 3) { auto it = g_bass_mix.find(rt.arg(0)); if (it == g_bass_mix.end()) return 0; it->second = rt.arg(1); if (g_bass_log) BASSL("mixer %x <- channel %x\n", rt.arg(0), rt.arg(1)); return 1; });   // (mixer, channel, flags)
API("bass", BASS_Start, 0) { return 1; });
API("bass", BASS_Stop, 0) { return 1; });
API("bass", BASS_GetDevice, 0) { return 1; });
API("bass", BASS_PluginLoad, 2) { return 0x5a5c0000; });   // decoding is AVPlayer's job: pretend every add-on loads
API("bass", BASS_PluginGetInfo, 1) { static uint32_t info = 0; if (!info) { info = rt.g.heap_alloc(16); memset(rt.g.ptr(info), 0, 16); } return info; });   // BASS_PLUGININFO {version, formatc, formats*}: no extra formats
API("bass", BASS_ChannelSetFX, 3) { return 0x5a5d0000; });   // effects are not applied
API("bass", BASS_ChannelRemoveFX, 2) { return 1; });

// File streams for the CLEO audio plugin. Positions are reported in bytes of a nominal 44.1 kHz 16-bit stereo format (176400 bytes/s), consistently
// in both directions, since AVPlayer does the decoding and has no byte positions.
static uint32_t g_bass_err = 0, g_bass_strs = 0;
static constexpr double kBassBytesPerSec = 176400;
static void bass_ret64(Runtime& rt, uint64_t v) { rt.cpu().set_reg(UC_X86_REG_EDX, uint32_t(v >> 32)); }
static uint32_t bass_fail(uint32_t code) { g_bass_err = code; return 0; }
API("bass", BASS_GetVersion, 0) { return 0x02041100; });   // 2.4.17
API("bass", BASS_ErrorGetCode, 0) { return g_bass_err; });
API("bass", BASS_GetDeviceInfo, 2) {   // (device, BASS_DEVICEINFO*): 0 = no sound, 1 = the default output
  uint32_t dev = rt.arg(0);
  if (dev > 1) return bass_fail(23);
  if (!g_bass_strs) { g_bass_strs = rt.g.heap_alloc(64); strcpy((char*)rt.g.ptr(g_bass_strs), "No sound"); strcpy((char*)rt.g.ptr(g_bass_strs + 16), "Default"); }
  uint32_t p = rt.arg(1);
  rt.g.at<uint32_t>(p) = g_bass_strs + 16 * dev; rt.g.at<uint32_t>(p + 4) = 0; rt.g.at<uint32_t>(p + 8) = dev ? 1 | 2 | 4 : 1;   // enabled, default, initialised
  return 1;
});
API("bass", BASS_GetInfo, 1) {
  uint32_t p = rt.arg(0); memset(rt.g.ptr(p), 0, 56);   // BASS_INFO
  rt.g.at<uint32_t>(p + 52) = 44100; rt.g.at<uint32_t>(p + 48) = 2;   // freq, speakers
  return 1;
});
API("bass", BASS_StreamCreate, 5) { return 0x5a5a0000; });   // (freq, chans, flags, proc, user): procedural streams are not played; the CLEO audio plugin only creates one to probe float support, then frees it
API("bass", BASS_StreamCreateFile, 7) {   // (mem, file, offset lo/hi, length lo/hi, flags)
  uint32_t flags = rt.arg(6);
  if (rt.arg(0)) return bass_fail(37);
  std::string name;
  if (flags & 0x80000000) { uint32_t a = rt.arg(1); for (uint16_t c; (c = rt.g.at<uint16_t>(a)) != 0; a += 2) name += c < 0x80 ? char(c) : '?'; }
  else name = rt.str(rt.arg(1));
  std::string host = rt.vfs.resolve_read(name);
  uint32_t h = host.empty() ? 0 : bassStreamCreateFile(host.c_str());
  if (!h) return bass_fail(host.empty() ? 2 : 41);   // BASS_ERROR_FILEOPEN / FILEFORM
  bassStreamSetLoop(h, flags & 4);                   // BASS_SAMPLE_LOOP
  g_bass_err = 0;
  return h;
});
API("bass", BASS_MusicLoad, 7) { return bass_fail(41); });   // tracker modules are not supported
API("bass", BASS_ChannelPause, 1) { if (g_bass_log) BASSL("Pause %x\n", rt.arg(0)); if (!bassStreamValid(bh(rt.arg(0)))) return bass_fail(5); bassStreamStop(bh(rt.arg(0))); return 1; });
API("bass", BASS_ChannelIsActive, 1) {
  uint32_t st = bassStreamState(bh(rt.arg(0)));
  if (g_bass_log) { static std::map<uint32_t, uint32_t> last; auto it = last.find(rt.arg(0)); if (it == last.end() || it->second != st) { last[rt.arg(0)] = st; BASSL("IsActive %x -> %u\n", rt.arg(0), st); } }
  return st;
});
API("bass", BASS_ChannelFlags, 3) {   // (handle, flags, mask)
  uint32_t h = bh(rt.arg(0));
  if (!bassStreamValid(h)) return 0xffffffff;
  if (rt.arg(2) & 4) bassStreamSetLoop(h, rt.arg(1) & 4);
  return bassStreamLoop(h) ? 4 : 0;
});
API("bass", BASS_ChannelGetLength, 2) { double d = bassStreamDuration(bh(rt.arg(0))); uint64_t v = uint64_t(d * kBassBytesPerSec); bass_ret64(rt, v); return uint32_t(v); });
API("bass", BASS_ChannelGetPosition, 2) { double d = bassStreamSeconds(bh(rt.arg(0))); uint64_t v = uint64_t(d * kBassBytesPerSec); bass_ret64(rt, v); return uint32_t(v); });
API("bass", BASS_ChannelSetPosition, 4) {   // (h, pos lo/hi, mode)
  if (g_bass_log) BASSL("SetPosition %x\n", rt.arg(0));
  if (!bassStreamValid(bh(rt.arg(0)))) return bass_fail(5);
  bassStreamSeek(bh(rt.arg(0)), double(uint64_t(rt.arg(2)) << 32 | rt.arg(1)) / kBassBytesPerSec); return 1;
});
API("bass", BASS_ChannelBytes2Seconds, 3) { rt.set_st0(double(uint64_t(rt.arg(2)) << 32 | rt.arg(1)) / kBassBytesPerSec); return 0; });
API("bass", BASS_ChannelSeconds2Bytes, 3) {   // (h, double seconds)
  double sec; uint64_t raw = uint64_t(rt.arg(2)) << 32 | rt.arg(1); memcpy(&sec, &raw, 8);
  uint64_t v = uint64_t(sec * kBassBytesPerSec); bass_ret64(rt, v); return uint32_t(v);
});
API("bass", BASS_ChannelSetAttribute, 3) {   // (h, attrib, float): volume is the only attribute applied
  if (!bassStreamValid(bh(rt.arg(0)))) return bass_fail(5);
  if (g_bass_log) { static std::map<uint64_t, uint32_t> last; uint64_t k = uint64_t(rt.arg(0)) << 32 | rt.arg(1); auto it = last.find(k); if (it == last.end() || it->second != rt.arg(2)) { last[k] = rt.arg(2); BASSL("SetAttribute %x attrib %u = %.3f\n", rt.arg(0), rt.arg(1), bf(rt.arg(2))); } }
  if (rt.arg(1) == 2) { float v; uint32_t a = rt.arg(2); memcpy(&v, &a, 4); bassStreamSetVolume(bh(rt.arg(0)), v); }
  return 1;
});
API("bass", BASS_ChannelGetAttribute, 3) {
  if (!bassStreamValid(bh(rt.arg(0)))) return bass_fail(5);
  float v = rt.arg(1) == 2 ? bassStreamVolume(bh(rt.arg(0))) : rt.arg(1) == 1 ? 44100.f : 0.f;
  memcpy(rt.g.ptr(rt.arg(2)), &v, 4); return 1;
});

}  // namespace gta

// ---- advapi32 CryptoAPI: random numbers and hashes on top of CommonCrypto -------------------------------------------------
#include <CommonCrypto/CommonDigest.h>
#include <Security/SecRandom.h>

namespace gta {
namespace {
struct CryptHash { uint32_t alg = 0; std::vector<uint8_t> data; };
std::map<uint32_t, CryptHash>& hashes() { static std::map<uint32_t, CryptHash> m; return m; }
uint32_t g_crypt_next = 0x6000;
}
// ETW (static MSVC runtimes register a provider at startup): accept and drop everything
API("advapi32", EventRegister, 4) { if (rt.arg(3)) rt.g.at<uint64_t>(rt.arg(3)) = 0x5002; return 0; });
API("advapi32", EventUnregister, 2) { return 0; });
API("advapi32", EventSetInformation, 5) { return 0; });
API("advapi32", EventWriteTransfer, 7) { return 0; });
API("advapi32", EventWrite, 5) { return 0; });
API("advapi32", EventEnabled, 3) { return 0; });
API("advapi32", CryptAcquireContextA, 5) { rt.g.at<uint32_t>(rt.arg(0)) = 0x5001; return 1; });
API("advapi32", CryptReleaseContext, 2) { return 1; });
API("advapi32", CryptGenRandom, 3) { return SecRandomCopyBytes(kSecRandomDefault, rt.arg(1), rt.g.ptr(rt.arg(2))) == 0; });
API("advapi32", CryptCreateHash, 5) {
  uint32_t alg = rt.arg(1);   // CALG_MD5 0x8003, CALG_SHA1 0x8004, CALG_SHA_256 0x800c
  if (alg != 0x8003 && alg != 0x8004 && alg != 0x800c) { set_err(rt, 0x80090008); return 0; }   // NTE_BAD_ALGID
  uint32_t h = g_crypt_next += 4;
  hashes()[h].alg = alg;
  rt.g.at<uint32_t>(rt.arg(4)) = h;
  return 1;
});
API("advapi32", CryptHashData, 4) {
  auto it = hashes().find(rt.arg(0)); if (it == hashes().end()) return 0;
  uint8_t* p = rt.g.ptr(rt.arg(1)); it->second.data.insert(it->second.data.end(), p, p + rt.arg(2));
  return 1;
});
API("advapi32", CryptGetHashParam, 5) {
  auto it = hashes().find(rt.arg(0)); if (it == hashes().end()) return 0;
  uint32_t param = rt.arg(1), lenp = rt.arg(3);
  uint32_t size = it->second.alg == 0x8003 ? 16 : it->second.alg == 0x8004 ? 20 : 32;
  if (param == 4) { if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = size; rt.g.at<uint32_t>(lenp) = 4; return 1; }   // HP_HASHSIZE
  if (param != 2) return 0;                                                                                         // HP_HASHVAL
  if (!rt.arg(2) || rt.g.at<uint32_t>(lenp) < size) { rt.g.at<uint32_t>(lenp) = size; if (rt.arg(2)) set_err(rt, 234); return rt.arg(2) ? 0 : 1; }
  uint8_t* out = rt.g.ptr(rt.arg(2)); auto& d = it->second.data;
  if (it->second.alg == 0x8003) CC_MD5(d.data(), CC_LONG(d.size()), out);
  else if (it->second.alg == 0x8004) CC_SHA1(d.data(), CC_LONG(d.size()), out);
  else CC_SHA256(d.data(), CC_LONG(d.size()), out);
  rt.g.at<uint32_t>(lenp) = size;
  return 1;
});
// The client verifies an RSA signature (public key blob + hash). We keep the handles but do not check the signature (always valid): see docs/MULTIPLAYER.md.
API("advapi32", CryptImportKey, 6) { uint32_t h = g_crypt_next += 4; rt.g.at<uint32_t>(rt.arg(5)) = h; return 1; });
API("advapi32", CryptDestroyKey, 1) { return 1; });
API("advapi32", CryptVerifySignatureA, 6) { return 1; });
API("advapi32", CryptDestroyHash, 1) { hashes().erase(rt.arg(0)); return 1; });
}  // namespace gta
