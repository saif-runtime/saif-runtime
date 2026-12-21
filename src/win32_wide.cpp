// UTF-16 and newer kernel32 entry points used by the MSVC CRT and plugins of injected mods (CLEO): the *W file/module APIs forward to their *A
// handlers with the string arguments swapped for UTF-8 copies, plus the small Vista+ synchronisation/list/locale APIs the CRT imports.
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "codepage.h"
#include "guest.h"
#include "platform.h"
#include "textrender.h"
#include "win32.h"

namespace gta {

static std::string wide_str(Runtime& rt, uint32_t a) {
  std::string s;
  for (uint32_t c; (c = rt.g.at<uint16_t>(a)) != 0; a += 2) {
    if (c >= 0xd800 && c < 0xdc00) { uint32_t lo = rt.g.at<uint16_t>(a + 2); if (lo >= 0xdc00 && lo < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00); a += 2; } }
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xc0 | c >> 6); s += char(0x80 | (c & 0x3f)); }
    else if (c < 0x10000) { s += char(0xe0 | c >> 12); s += char(0x80 | ((c >> 6) & 0x3f)); s += char(0x80 | (c & 0x3f)); }
    else { s += char(0xf0 | c >> 18); s += char(0x80 | ((c >> 12) & 0x3f)); s += char(0x80 | ((c >> 6) & 0x3f)); s += char(0x80 | (c & 0x3f)); }
  }
  return s;
}
// UTF-8 -> UTF-16 into guest memory (at most `cap` units including the terminator); returns units written without the terminator.
static uint32_t put_wide(Runtime& rt, uint32_t dst, uint32_t cap, const std::string& s) {
  uint32_t n = 0;
  for (size_t i = 0; i < s.size() && n + 1 < cap;) {
    uint8_t b = s[i]; uint32_t c, len = b < 0x80 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
    c = len == 1 ? b : b & (0xff >> (len + 1));
    for (uint32_t k = 1; k < len && i + k < s.size(); k++) c = c << 6 | (uint8_t(s[i + k]) & 0x3f);
    i += len;
    if (c >= 0x10000) { if (n + 2 >= cap) break; c -= 0x10000; rt.g.at<uint16_t>(dst + 2 * n++) = 0xd800 + (c >> 10); c = 0xdc00 + (c & 0x3ff); }
    rt.g.at<uint16_t>(dst + 2 * n++) = c;
  }
  if (cap) rt.g.at<uint16_t>(dst + 2 * n) = 0;
  return n;
}

static uint32_t scratch(Runtime& rt, const std::string& s) {
  uint32_t b = rt.g.heap_alloc(s.size() + 1);
  memcpy(rt.g.ptr(b), s.c_str(), s.size() + 1);
  return b;
}

// Run the registered handler of kernel32!`a_name` with stack argument slots `wide_args` (indices) replaced by UTF-8 copies of their UTF-16 strings.
static uint32_t call_a(Runtime& rt, const char* a_name, std::initializer_list<int> wide_args) {
  uint32_t sp = rt.cpu().esp();
  std::vector<std::pair<uint32_t, uint32_t>> saved;   // slot address, original value
  std::vector<uint32_t> bufs;
  for (int i : wide_args) {
    uint32_t slot = sp + 4 + 4 * i, orig = rt.g.at<uint32_t>(slot);
    saved.push_back({slot, orig});
    if (!orig) continue;
    uint32_t b = scratch(rt, wide_str(rt, orig));
    bufs.push_back(b);
    rt.g.at<uint32_t>(slot) = b;
  }
  uint32_t r = api_table().at(std::string("kernel32!") + a_name).fn(rt);
  for (auto& [slot, orig] : saved) rt.g.at<uint32_t>(slot) = orig;
  for (uint32_t b : bufs) rt.g.heap_free(b);
  return r;
}

// ---- files -------------------------------------------------------------------------------------
API("kernel32", CreateFileW, 7) { return call_a(rt, "CreateFileA", {0}); });
API("kernel32", CreateDirectoryW, 2) { return call_a(rt, "CreateDirectoryA", {0}); });
API("kernel32", GetFileAttributesW, 1) { return call_a(rt, "GetFileAttributesA", {0}); });
API("kernel32", DeleteFileW, 1) { return call_a(rt, "DeleteFileA", {0}); });

API("kernel32", GetFileAttributesExW, 3) {
  std::string n = wide_str(rt, rt.arg(0));
  uint32_t out = rt.arg(2);
  std::string host = rt.vfs.resolve_read(n);
  bool dir = rt.vfs.is_dir(n);
  if (!dir && host.empty()) { set_err(rt, 2); return 0; }
  struct stat st{}; if (!host.empty()) stat(host.c_str(), &st);
  memset(rt.g.ptr(out), 0, 36);
  rt.g.at<uint32_t>(out) = dir ? 0x10 : 0x80;
  rt.g.at<uint32_t>(out + 28) = uint64_t(st.st_size) >> 32; rt.g.at<uint32_t>(out + 32) = uint32_t(st.st_size);
  return 1;
});

// WIN32_FIND_DATAA (what the A handlers fill) -> WIN32_FIND_DATAW
static void widen_find(Runtime& rt, uint32_t a, uint32_t w) {
  memcpy(rt.g.ptr(w), rt.g.ptr(a), 44);
  memset(rt.g.ptr(w + 44), 0, 592 - 44);
  put_wide(rt, w + 44, 260, rt.g.cstr(a + 44));
}
API("kernel32", FindFirstFileW, 2) {
  uint32_t sp = rt.cpu().esp(), out = rt.arg(1), tmp = rt.g.heap_alloc(320);
  rt.g.at<uint32_t>(sp + 8) = tmp;
  uint32_t r = call_a(rt, "FindFirstFileA", {0});
  rt.g.at<uint32_t>(sp + 8) = out;
  if (r != 0xffffffff) widen_find(rt, tmp, out);
  rt.g.heap_free(tmp);
  return r;
});
API("kernel32", FindFirstFileExW, 6) {   // (name, infoLevel, data, searchOp, filter, flags): only the plain enumeration is supported
  uint32_t sp = rt.cpu().esp(), out = rt.arg(2), tmp = rt.g.heap_alloc(320);
  std::string pat = wide_str(rt, rt.arg(0));
  // call FindFirstFileA with (pattern, tmp) laid out over the first two slots
  uint32_t s0 = rt.g.at<uint32_t>(sp + 4), s1 = rt.g.at<uint32_t>(sp + 8);
  uint32_t pb = scratch(rt, pat);
  rt.g.at<uint32_t>(sp + 4) = pb; rt.g.at<uint32_t>(sp + 8) = tmp;
  uint32_t r = api_table().at("kernel32!FindFirstFileA").fn(rt);
  rt.g.at<uint32_t>(sp + 4) = s0; rt.g.at<uint32_t>(sp + 8) = s1;
  if (r != 0xffffffff) widen_find(rt, tmp, out);
  rt.g.heap_free(pb); rt.g.heap_free(tmp);
  return r;
});
API("kernel32", FindNextFileW, 2) {
  uint32_t sp = rt.cpu().esp(), out = rt.arg(1), tmp = rt.g.heap_alloc(320);
  rt.g.at<uint32_t>(sp + 8) = tmp;
  uint32_t r = api_table().at("kernel32!FindNextFileA").fn(rt);
  rt.g.at<uint32_t>(sp + 8) = out;
  if (r) widen_find(rt, tmp, out);
  rt.g.heap_free(tmp);
  return r;
});

API("kernel32", SetFilePointerEx, 5) {   // (h, distance lo, distance hi, newPos*, method)
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  int64_t off = int64_t(uint64_t(rt.arg(2)) << 32 | rt.arg(1));
  off_t r = lseek(o->fd, off, rt.arg(4) == 0 ? SEEK_SET : rt.arg(4) == 1 ? SEEK_CUR : SEEK_END);
  if (r < 0) { set_err(rt, 87); return 0; }
  if (rt.arg(3)) { rt.g.at<uint32_t>(rt.arg(3)) = uint32_t(r); rt.g.at<uint32_t>(rt.arg(3) + 4) = uint64_t(r) >> 32; }
  return 1;
});
API("kernel32", GetFileSizeEx, 2) {
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  struct stat st; fstat(o->fd, &st);
  rt.g.at<uint32_t>(rt.arg(1)) = uint32_t(st.st_size); rt.g.at<uint32_t>(rt.arg(1) + 4) = uint64_t(st.st_size) >> 32;
  return 1;
});
API("kernel32", GetFileInformationByHandleEx, 4) {   // only FileStandardInfo (1), which the CRT uses to size and classify files
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  if (rt.arg(1) != 1 || rt.arg(3) < 24) { set_err(rt, 87); return 0; }
  struct stat st; fstat(o->fd, &st);
  uint32_t b = rt.arg(2);
  memset(rt.g.ptr(b), 0, 24);
  rt.g.at<uint32_t>(b) = uint32_t(st.st_size); rt.g.at<uint32_t>(b + 4) = uint64_t(st.st_size) >> 32;
  rt.g.at<uint32_t>(b + 8) = uint32_t(st.st_size); rt.g.at<uint32_t>(b + 12) = uint64_t(st.st_size) >> 32;
  rt.g.at<uint32_t>(b + 16) = 1; rt.g.at<uint8_t>(b + 21) = S_ISDIR(st.st_mode);
  return 1;
});

// ---- file management (CLEO's FileSystemOperations / DebugUtils plugins): reads come from the game dir or overlay, every write lands in the overlay ----
static bool copy_host_file(const std::string& from, const std::string& to) {
  FILE* in = fopen(from.c_str(), "rb"); if (!in) return false;
  FILE* out = fopen(to.c_str(), "wb"); if (!out) { fclose(in); return false; }
  char buf[1 << 16]; size_t n; bool ok = true;
  while ((n = fread(buf, 1, sizeof buf, in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
  fclose(in); fclose(out);
  return ok;
}
static uint32_t copy_or_move(Runtime& rt, const std::string& from, const std::string& to, bool fail_if_exists, bool move) {
  std::string src = rt.vfs.resolve_read(from);
  if (src.empty()) { set_err(rt, 2); return 0; }
  if (fail_if_exists && !rt.vfs.resolve_read(to).empty()) { set_err(rt, 80); return 0; }
  std::string dst = rt.vfs.resolve_write(to, false);
  if (dst.empty() || !copy_host_file(src, dst)) { set_err(rt, 5); return 0; }
  if (move && src.compare(0, rt.vfs.overlay_path("").size(), rt.vfs.overlay_path("")) == 0 && src != dst) unlink(src.c_str());   // the game dir is read-only: only overlay files go away
  return 1;
}
API("kernel32", CopyFileA, 3) { return copy_or_move(rt, rt.str(rt.arg(0)), rt.str(rt.arg(1)), rt.arg(2), false); });
API("kernel32", CopyFileW, 3) { return copy_or_move(rt, wide_str(rt, rt.arg(0)), wide_str(rt, rt.arg(1)), rt.arg(2), false); });
API("kernel32", MoveFileA, 2) { return copy_or_move(rt, rt.str(rt.arg(0)), rt.str(rt.arg(1)), true, true); });
API("kernel32", MoveFileW, 2) { return copy_or_move(rt, wide_str(rt, rt.arg(0)), wide_str(rt, rt.arg(1)), true, true); });
API("kernel32", MoveFileExA, 3) { return copy_or_move(rt, rt.str(rt.arg(0)), rt.str(rt.arg(1)), !(rt.arg(2) & 1), true); });   // MOVEFILE_REPLACE_EXISTING = 1
API("kernel32", MoveFileExW, 3) { return copy_or_move(rt, wide_str(rt, rt.arg(0)), wide_str(rt, rt.arg(1)), !(rt.arg(2) & 1), true); });
API("kernel32", SetFileAttributesA, 2) { return 1; });
API("kernel32", SetFileAttributesW, 2) { return 1; });
static uint32_t remove_dir(Runtime& rt, const std::string& n) {
  std::string h = rt.vfs.overlay_path(rt.vfs.normalize(n));
  if (rmdir(h.c_str()) == 0) return 1;
  set_err(rt, rt.vfs.is_dir(n) ? 5 : 3); return 0;
}
API("kernel32", RemoveDirectoryA, 1) { return remove_dir(rt, rt.str(rt.arg(0))); });
API("kernel32", RemoveDirectoryW, 1) { return remove_dir(rt, wide_str(rt, rt.arg(0))); });
API("kernel32", SetCurrentDirectoryW, 1) { return call_a(rt, "SetCurrentDirectoryA", {0}); });
static void put_filetime(Runtime& rt, uint32_t p, time_t t) {
  if (!p) return;
  uint64_t ft = (uint64_t(t) + 11644473600ull) * 10000000ull;
  rt.g.at<uint32_t>(p) = uint32_t(ft); rt.g.at<uint32_t>(p + 4) = uint32_t(ft >> 32);
}
API("kernel32", GetFileTime, 4) {   // (h, creation*, access*, write*)
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  struct stat st; fstat(o->fd, &st);
  put_filetime(rt, rt.arg(1), st.st_birthtime); put_filetime(rt, rt.arg(2), st.st_atime); put_filetime(rt, rt.arg(3), st.st_mtime);
  return 1;
});
API("kernel32", GetFileInformationByHandle, 2) {   // BY_HANDLE_FILE_INFORMATION, 52 bytes
  KObj* o = w32().get(rt.arg(0)); if (!o || o->fd < 0) { set_err(rt, 6); return 0; }
  struct stat st; fstat(o->fd, &st);
  uint32_t b = rt.arg(1); memset(rt.g.ptr(b), 0, 52);
  rt.g.at<uint32_t>(b) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
  put_filetime(rt, b + 4, st.st_birthtime); put_filetime(rt, b + 12, st.st_atime); put_filetime(rt, b + 20, st.st_mtime);
  rt.g.at<uint32_t>(b + 32) = uint64_t(st.st_size) >> 32; rt.g.at<uint32_t>(b + 36) = uint32_t(st.st_size); rt.g.at<uint32_t>(b + 40) = 1;
  rt.g.at<uint32_t>(b + 44) = uint64_t(st.st_ino) >> 32; rt.g.at<uint32_t>(b + 48) = uint32_t(st.st_ino);
  return 1;
});
API("kernel32", SystemTimeToTzSpecificLocalTime, 3) { memcpy(rt.g.ptr(rt.arg(2)), rt.g.ptr(rt.arg(1)), 16); return 1; });   // Saif runs in UTC as far as the guest can tell
// Not supported on the host side: report failure instead of ending the game.
API("kernel32", DeviceIoControl, 8) { set_err(rt, 50); return 0; });
API("kernel32", SetFileInformationByHandle, 4) { set_err(rt, 50); return 0; });
API("kernel32", CreateHardLinkW, 3) { set_err(rt, 50); return 0; });
API("kernel32", CreateSymbolicLinkW, 3) { set_err(rt, 1314); return 0; });

// ---- modules -----------------------------------------------------------------------------------
API("kernel32", GetModuleFileNameW, 3) {
  uint32_t sp = rt.cpu().esp(), out = rt.arg(1), cap = rt.arg(2), tmp = rt.g.heap_alloc(520);
  rt.g.at<uint32_t>(sp + 8) = tmp; rt.g.at<uint32_t>(sp + 12) = 519;
  api_table().at("kernel32!GetModuleFileNameA").fn(rt);
  rt.g.at<uint32_t>(sp + 8) = out; rt.g.at<uint32_t>(sp + 12) = cap;
  uint32_t n = put_wide(rt, out, cap, rt.g.cstr(tmp));
  rt.g.heap_free(tmp);
  return n;
});
API("kernel32", GetModuleHandleW, 1) { return call_a(rt, "GetModuleHandleA", {0}); });
API("kernel32", LoadLibraryW, 1) { return call_a(rt, "LoadLibraryA", {0}); });
API("kernel32", LoadLibraryExW, 3) { return call_a(rt, "LoadLibraryA", {0}); });
API("kernel32", LoadLibraryExA, 3) { return api_table().at("kernel32!LoadLibraryA").fn(rt); });

static uint32_t module_of_address(Runtime& rt, uint32_t addr) {
  if (addr >= rt.pe.image_base && addr < rt.pe.image_base + rt.pe.size_of_image) return rt.pe.image_base;
  for (uint32_t base : guest_module_bases()) {
    GuestModule* m = guest_module_at(base);
    if (m && addr >= m->base && addr < m->base + m->size) return m->base;
  }
  return 0;
}
static uint32_t get_module_handle_ex(Runtime& rt, bool wide) {   // (flags, name or address, HMODULE*)
  uint32_t sp = rt.cpu().esp(), flags = rt.arg(0), what = rt.arg(1), out = rt.arg(2), h;
  if (flags & 4) h = module_of_address(rt, what);
  else {
    rt.g.at<uint32_t>(sp + 4) = what;   // GetModuleHandle*(name) reads its argument from slot 0
    h = wide ? api_table().at("kernel32!GetModuleHandleW").fn(rt) : api_table().at("kernel32!GetModuleHandleA").fn(rt);
    rt.g.at<uint32_t>(sp + 4) = flags;
  }
  if (!h) { set_err(rt, 126); return 0; }
  if (out) rt.g.at<uint32_t>(out) = h;
  return 1;
}
API("kernel32", GetModuleHandleExA, 3) { return get_module_handle_ex(rt, false); });
API("kernel32", GetModuleHandleExW, 3) { return get_module_handle_ex(rt, true); });
API("kernel32", K32EnumProcessModules, 4) {   // (process, HMODULE*, cb, needed*)
  std::vector<uint32_t> hs{rt.pe.image_base};
  for (uint32_t b : guest_module_bases()) hs.push_back(b);
  uint32_t out = rt.arg(1), cb = rt.arg(2);
  for (size_t i = 0; i < hs.size() && (i + 1) * 4 <= cb; i++) rt.g.at<uint32_t>(out + 4 * i) = hs[i];
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = hs.size() * 4;
  return 1;
});

// ---- PE resources of injected modules (SAMPFUNCS embeds its data; the game exe's own .rsrc is tiny, so it keeps reporting not found) ----------
// HRSRC is the guest address of the IMAGE_RESOURCE_DATA_ENTRY; HGLOBAL (LoadResource) is the address of the data itself.
static bool res_name_matches(Runtime& rt, uint32_t rsrc, uint32_t field, uint32_t key, bool wide) {
  if (key < 0x10000) return !(field & 0x80000000) && field == key;   // MAKEINTRESOURCE
  if (!(field & 0x80000000)) {   // a "#123" style string names an integer id
    std::string k = wide ? wide_str(rt, key) : rt.str(key);
    return k.size() > 1 && k[0] == '#' && (uint32_t)atoi(k.c_str() + 1) == field;
  }
  uint32_t n = rt.g.at<uint16_t>(rsrc + (field & 0x7fffffff)), at = rsrc + (field & 0x7fffffff) + 2;
  std::string k = wide ? wide_str(rt, key) : rt.str(key);
  if (k.size() != n) return false;
  for (uint32_t i = 0; i < n; i++) if (tolower(rt.g.at<uint16_t>(at + 2 * i)) != tolower((unsigned char)k[i])) return false;
  return true;
}
// One directory level: the sub-entry whose name matches `key` (or the first one when key == 0xffffffff); returns the entry's offset field or 0.
static uint32_t res_level(Runtime& rt, uint32_t rsrc, uint32_t dir_off, uint32_t key, bool wide) {
  uint32_t d = rsrc + dir_off, n = rt.g.at<uint16_t>(d + 12) + rt.g.at<uint16_t>(d + 14);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t field = rt.g.at<uint32_t>(d + 16 + 8 * i), off = rt.g.at<uint32_t>(d + 20 + 8 * i);
    if (key == 0xffffffff || res_name_matches(rt, rsrc, field, key, wide)) return off ? off : 0x80000000;
  }
  return 0;
}
static uint32_t find_resource(Runtime& rt, uint32_t hmod, uint32_t name, uint32_t type, bool wide) {
  GuestModule* m = guest_module_at(hmod);
  if (!m) { set_err(rt, 1814); return 0; }
  uint32_t lfanew = rt.g.at<uint32_t>(m->base + 0x3c), rva = rt.g.at<uint32_t>(m->base + lfanew + 24 + 96 + 16);   // data directory 2
  if (!rva) { set_err(rt, 1812); return 0; }
  uint32_t rsrc = m->base + rva, off = 0x80000000;
  for (uint32_t key : {type, name, 0xffffffffu}) {   // type -> name -> any language
    if (!(off & 0x80000000)) break;
    off = res_level(rt, rsrc, off & 0x7fffffff, key, wide);
    if (!off) { set_err(rt, 1814); return 0; }
  }
  if (off & 0x80000000) { set_err(rt, 1814); return 0; }
  return rsrc + off;
}
API("kernel32", FindResourceA, 3) { return find_resource(rt, rt.arg(0), rt.arg(1), rt.arg(2), false); });
API("kernel32", FindResourceW, 3) { return find_resource(rt, rt.arg(0), rt.arg(1), rt.arg(2), true); });
API("kernel32", FindResourceExA, 4) { return find_resource(rt, rt.arg(0), rt.arg(2), rt.arg(1), false); });   // (module, type, name, lang)
API("kernel32", FindResourceExW, 4) { return find_resource(rt, rt.arg(0), rt.arg(2), rt.arg(1), true); });
// (module, type, proc(module, type, name, lparam), lparam): calls proc for every named-by-id resource of the type (string-named entries are skipped: they would need a guest copy of the name).
static uint32_t enum_resource_names(Runtime& rt, bool wide) {
  uint32_t hmod = rt.arg(0), type = rt.arg(1), proc = rt.arg(2), lparam = rt.arg(3);
  GuestModule* m = guest_module_at(hmod);
  if (!m) { set_err(rt, 1813); return 0; }
  uint32_t lfanew = rt.g.at<uint32_t>(m->base + 0x3c), rva = rt.g.at<uint32_t>(m->base + lfanew + 24 + 96 + 16);
  if (!rva) { set_err(rt, 1812); return 0; }
  uint32_t rsrc = m->base + rva;
  uint32_t off = res_level(rt, rsrc, 0, type, wide);
  if (!off || !(off & 0x80000000)) { set_err(rt, 1813); return 0; }   // type not present
  uint32_t d = rsrc + (off & 0x7fffffff), n = rt.g.at<uint16_t>(d + 12) + rt.g.at<uint16_t>(d + 14);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t field = rt.g.at<uint32_t>(d + 16 + 8 * i);
    if (field & 0x80000000) continue;
    if (!rt.call_guest(proc, {hmod, type, field, lparam})) break;
  }
  return 1;
}
API("kernel32", EnumResourceNamesA, 4) { return enum_resource_names(rt, false); });
API("kernel32", EnumResourceNamesW, 4) { return enum_resource_names(rt, true); });
static GuestModule* module_with(Runtime& rt, uint32_t addr) {
  for (uint32_t b : guest_module_bases()) { GuestModule* m = guest_module_at(b); if (m && addr >= m->base && addr < m->base + m->size) return m; }
  return nullptr;
}
API("kernel32", LoadResource, 2) {
  GuestModule* m = module_with(rt, rt.arg(1));
  if (!m) { set_err(rt, 1812); return 0; }
  return m->base + rt.g.at<uint32_t>(rt.arg(1));
});
API("kernel32", LockResource, 1) { return rt.arg(0); });
API("kernel32", SizeofResource, 2) { if (!module_with(rt, rt.arg(1))) { set_err(rt, 1814); return 0; } return rt.g.at<uint32_t>(rt.arg(1) + 4); });
API("kernel32", FreeResource, 1) { return 0; });

// ---- Vista+ synchronisation, lists, locale -----------------------------------------------------
API("kernel32", AcquireSRWLockExclusive, 1) {
  uint32_t p = rt.arg(0);
  if (rt.g.at<uint32_t>(p)) rt.block_until([&rt, p] { return rt.g.at<uint32_t>(p) == 0; });
  rt.g.at<uint32_t>(p) = 1; return 0;
});
API("kernel32", ReleaseSRWLockExclusive, 1) { rt.g.at<uint32_t>(rt.arg(0)) = 0; return 0; });
API("kernel32", TryAcquireSRWLockExclusive, 1) {
  uint32_t p = rt.arg(0);
  if (rt.g.at<uint32_t>(p)) return 0;
  rt.g.at<uint32_t>(p) = 1; return 1;
});
// Condition variables: a waiter is host-side state keyed by thread id, since the retry pattern re-executes the call. Phases: release the lock and sleep, then (signalled or timed out) re-take the lock.
struct CvWait { uint32_t cv; bool signaled = false, reacq = false, timed = false; };
static std::map<uint32_t, CvWait>& cv_waiters() { static std::map<uint32_t, CvWait> m; return m; }
static uint32_t sleep_cv(Runtime& rt, bool srw) {   // (cv, CRITICAL_SECTION* / SRWLOCK*, ms[, flags])
  uint32_t cv = rt.arg(0), lock = rt.arg(1), ms = rt.arg(2), me = rt.cur->id;
  auto& m = cv_waiters(); auto it = m.find(me);
  if (it == m.end()) {
    if (srw) rt.g.at<uint32_t>(lock) = 0;
    else if (--rt.g.at<int32_t>(lock + 8) <= 0) { rt.g.at<int32_t>(lock + 8) = 0; rt.g.at<uint32_t>(lock + 12) = 0; }
    m[me] = CvWait{cv};
    rt.block_until([me] { return cv_waiters()[me].signaled; }, ms == 0xffffffff ? -1 : ms);
    return 0;
  }
  CvWait& w = it->second;
  if (!w.reacq) { w.timed = !w.signaled; w.reacq = true; }
  if (srw) {
    if (rt.g.at<uint32_t>(lock)) { rt.block_until([&rt, lock] { return rt.g.at<uint32_t>(lock) == 0; }); return 0; }
    rt.g.at<uint32_t>(lock) = 1;
  } else {
    uint32_t& owner = rt.g.at<uint32_t>(lock + 12);
    if (owner && owner != me) { rt.block_until([&rt, lock] { return rt.g.at<uint32_t>(lock + 12) == 0; }); return 0; }
    owner = me; rt.g.at<int32_t>(lock + 8)++;
  }
  bool timed = w.timed; m.erase(it);
  if (timed) { set_err(rt, 1460); return 0; }   // ERROR_TIMEOUT
  return 1;
}
static void wake_cv(uint32_t cv, bool all) {
  for (auto& [id, w] : cv_waiters()) if (w.cv == cv && !w.signaled && !w.reacq) { w.signaled = true; if (!all) break; }
}
API("kernel32", InitializeConditionVariable, 1) { rt.g.at<uint32_t>(rt.arg(0)) = 0; return 0; });
API("kernel32", SleepConditionVariableCS, 3) { return sleep_cv(rt, false); });
API("kernel32", SleepConditionVariableSRW, 4) { return sleep_cv(rt, true); });
API("kernel32", WakeConditionVariable, 1) { wake_cv(rt.arg(0), false); return 0; });
API("kernel32", WakeAllConditionVariable, 1) { wake_cv(rt.arg(0), true); return 0; });
API("kernel32", AcquireSRWLockShared, 1) {   // readers count in steps of 16 above the exclusive flag (1)
  uint32_t p = rt.arg(0);
  if (rt.g.at<uint32_t>(p) & 1) rt.block_until([&rt, p] { return !(rt.g.at<uint32_t>(p) & 1); });
  rt.g.at<uint32_t>(p) += 16; return 0;
});
API("kernel32", TryAcquireSRWLockShared, 1) { uint32_t p = rt.arg(0); if (rt.g.at<uint32_t>(p) & 1) return 0; rt.g.at<uint32_t>(p) += 16; return 1; });
API("kernel32", ReleaseSRWLockShared, 1) { uint32_t p = rt.arg(0); if (rt.g.at<uint32_t>(p) >= 16) rt.g.at<uint32_t>(p) -= 16; return 0; });
API("kernel32", InitializeCriticalSectionEx, 3) { return api_table().at("kernel32!InitializeCriticalSectionAndSpinCount").fn(rt); });   // (cs, spin, flags)
API("kernel32", InitializeSListHead, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 8); return 0; });
API("kernel32", InterlockedPushEntrySList, 2) {   // (list, entry); like InitializeSListHead/Flush below, the first entry lives at offset 0
  uint32_t p = rt.arg(0), e = rt.arg(1);
  uint32_t old = rt.g.at<uint32_t>(p);
  rt.g.at<uint32_t>(e) = old;   // SINGLE_LIST_ENTRY.Next is at offset 0
  rt.g.at<uint32_t>(p) = e;
  return old;
});
API("kernel32", InterlockedFlushSList, 1) {
  uint32_t p = rt.arg(0), head = rt.g.at<uint32_t>(p);
  rt.g.at<uint32_t>(p) = 0; rt.g.at<uint32_t>(p + 4) = 0;
  return head;
});
API("kernel32", LCMapStringEx, 9) { return api_table().at("kernel32!LCMapStringW").fn(rt); });   // same leading (locale, flags, src, n, dst, dn)
API("kernel32", GetLocaleInfoEx, 4) { return 0; });
API("kernel32", EnumSystemLocalesW, 2) { return 1; });
API("kernel32", FormatMessageA, 7) {   // (flags, source, id, lang, buf, size, args): a generic text is enough for log messages
  char text[48]; int n = snprintf(text, sizeof text, "Error %u.\r\n", rt.arg(2));
  uint32_t flags = rt.arg(0), buf = rt.arg(4);
  if (flags & 0x100) {   // FORMAT_MESSAGE_ALLOCATE_BUFFER: buf is a char** that receives a LocalAlloc'ed string
    uint32_t b = rt.g.heap_alloc(n + 1); memcpy(rt.g.ptr(b), text, n + 1); rt.g.at<uint32_t>(buf) = b; return n;
  }
  if (rt.arg(5) <= (uint32_t)n) return 0;
  memcpy(rt.g.ptr(buf), text, n + 1); return n;
});

// ---- CRT start-up (static MSVC runtime inside injected modules) --------------------------------
API("kernel32", EncodePointer, 1) { return rt.arg(0); });
API("kernel32", DecodePointer, 1) { return rt.arg(0); });
API("kernel32", IsDebuggerPresent, 0) { return 0; });
API("kernel32", AreFileApisANSI, 0) { return 1; });
API("kernel32", GetStartupInfoW, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 68); rt.g.at<uint32_t>(rt.arg(0)) = 68; return 0; });
API("kernel32", GetCommandLineW, 0) {
  static uint32_t p = 0;
  if (!p) { const std::string& c = guest_cmdline(); p = rt.g.heap_alloc(2 * c.size() + 2); put_wide(rt, p, c.size() + 1, c); }
  return p;
});
API("kernel32", GetConsoleOutputCP, 0) { return ansi_codepage(); });
API("kernel32", GetConsoleMode, 2) { set_err(rt, 6); return 0; });   // not a console: the CRT then writes with WriteFile
API("kernel32", WriteConsoleW, 5) { if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = rt.arg(2); return 1; });
API("kernel32", ReadConsoleW, 5) { if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0; return 0; });

API("advapi32", SystemFunction036, 2) { arc4random_buf(rt.g.ptr(rt.arg(0)), rt.arg(1)); return 1; });   // RtlGenRandom
API("kernel32", OutputDebugStringW, 1) { return 0; });

// ---- version checks (Saif reports Windows XP SP2: 5.1.2600, platform 2, service pack 2.0) ---------------------------------------------------
static uint64_t ver_set_condition(uint64_t mask, uint32_t type, uint32_t cond) {
  static const uint32_t bits[] = {0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80};   // minor, major, build, platform, SP minor, SP major, suite, product type
  for (int i = 0; i < 8; i++) if (type & bits[i]) mask = (mask & ~(7ull << (3 * i))) | (uint64_t(cond & 7) << (3 * i));
  return mask;
}
API("kernel32", VerSetConditionMask, 4) {   // (mask lo, mask hi, type mask, condition)
  uint64_t r = ver_set_condition(uint64_t(rt.arg(1)) << 32 | rt.arg(0), rt.arg(2), rt.arg(3));
  rt.cpu().set_reg(UC_X86_REG_EDX, uint32_t(r >> 32)); return uint32_t(r);
});
static bool ver_cmp(int cond, int64_t actual, int64_t want) {   // VER_EQUAL 1, GREATER 2, GREATER_EQUAL 3, LESS 4, LESS_EQUAL 5
  switch (cond) { case 1: return actual == want; case 2: return actual > want; case 3: return actual >= want; case 4: return actual < want; case 5: return actual <= want; }
  return actual == want;
}
static bool verify_version(Runtime& rt, uint32_t info, uint32_t type, uint64_t mask) {
  struct F { uint32_t bit; int64_t actual, want; };
  uint32_t big = rt.g.at<uint32_t>(info) >= 156;   // OSVERSIONINFOEX carries the service pack and product type
  F f[] = {{0x2, 5, int64_t(rt.g.at<uint32_t>(info + 4))}, {0x1, 1, int64_t(rt.g.at<uint32_t>(info + 8))},
           {0x20, 2, big ? rt.g.at<uint16_t>(info + 148) : 0}, {0x10, 0, big ? rt.g.at<uint16_t>(info + 150) : 0}};
  auto cond_of = [&](uint32_t bit) { int i = __builtin_ctz(bit); return int((mask >> (3 * i)) & 7); };
  // major/minor/service pack are compared as one ordered number, using the major's condition (what the OS does for >=)
  bool any = false; int c0 = 0; int64_t a = 0, w = 0;
  for (auto& x : f) if (type & x.bit) { if (!any) c0 = cond_of(x.bit); any = true; a = a * 1000 + x.actual; w = w * 1000 + x.want; }
  if (any && !ver_cmp(c0, a, w)) return false;
  if ((type & 0x4) && !ver_cmp(cond_of(0x4), 2600, rt.g.at<uint32_t>(info + 12))) return false;
  if ((type & 0x8) && !ver_cmp(cond_of(0x8), 2, rt.g.at<uint32_t>(info + 16))) return false;
  if ((type & 0x80) && big && !ver_cmp(cond_of(0x80), 1, rt.g.at<uint8_t>(info + 154))) return false;   // VER_NT_WORKSTATION
  return true;
}
API("kernel32", VerifyVersionInfoA, 4) { bool ok = verify_version(rt, rt.arg(0), rt.arg(1), uint64_t(rt.arg(3)) << 32 | rt.arg(2)); if (!ok) set_err(rt, 1150); return ok; });
API("kernel32", VerifyVersionInfoW, 4) { bool ok = verify_version(rt, rt.arg(0), rt.arg(1), uint64_t(rt.arg(3)) << 32 | rt.arg(2)); if (!ok) set_err(rt, 1150); return ok; });
API("ntdll", RtlVerifyVersionInfo, 4) { return verify_version(rt, rt.arg(0), rt.arg(1), uint64_t(rt.arg(3)) << 32 | rt.arg(2)) ? 0 : 0xc0000059; });

// ---- gdi32 text and bitmap calls used by SAMPFUNCS's UI (DXUT): no real GDI surface, but the sizes and bitmaps it asks for exist ----------------
API("gdi32", GetDeviceCaps, 2) {
  uint32_t w = 0, h = 0; platform_desktop_size(&w, &h);
  switch (rt.arg(1)) {
    case 8: return w; case 10: return h;                // HORZRES, VERTRES
    case 12: return 32; case 14: return 1;              // BITSPIXEL, PLANES
    case 88: case 90: return 96;                        // LOGPIXELSX, LOGPIXELSY
    case 24: return 0xffffffff;                         // NUMCOLORS: true colour
    default: return 0;
  }
});
static uint32_t g_gdi_next = 0x00070000;
// Minimal GDI surface: memory DCs with a selected DIB section and font; text and fills are rasterized straight into the DIB's guest memory.
struct GdiFont { TextStyle st; };
struct GdiBitmap { uint32_t bits = 0; int w = 0, h = 0; bool top_down = false; };
struct GdiDC { uint32_t bitmap = 0, font = 0, color = 0; int bkmode = 2; };
static std::map<uint32_t, GdiFont> g_fonts;
static std::map<uint32_t, GdiBitmap> g_bitmaps;
static std::map<uint32_t, uint32_t> g_brushes;
static std::map<uint32_t, GdiDC> g_dcs;
static uint8_t* dib_pixel(Runtime& rt, GdiBitmap& b, int x, int y) {
  if (x < 0 || y < 0 || x >= b.w || y >= b.h) return nullptr;
  return (uint8_t*)rt.g.ptr(b.bits) + (size_t(b.top_down ? y : b.h - 1 - y) * b.w + x) * 4;
}
static TextStyle gdi_style(GdiDC& dc) { auto f = g_fonts.find(dc.font); return f == g_fonts.end() ? TextStyle{} : f->second.st; }
API("gdi32", CreateCompatibleDC, 1) { uint32_t h = g_gdi_next += 4; g_dcs[h] = GdiDC{}; return h; });
API("gdi32", CreateFontA, 14) {
  uint32_t h = g_gdi_next += 4; GdiFont f; int32_t hgt = int32_t(rt.arg(0));
  f.st.px = hgt < 0 ? float(-hgt) : hgt ? float(hgt) * 0.8f : 12.f; f.st.bold = rt.arg(4) >= 600; f.st.italic = rt.arg(5) & 0xff;
  if (rt.arg(13)) f.st.face = rt.str(rt.arg(13));
  if (f.st.face == "Lucida Console" || f.st.face == "Courier New" || f.st.face == "Consolas") f.st.face = "Menlo";   // monospaced fonts missing on macOS
  f.st.px *= 1.15f;   // GDI hints small sizes heavier and larger than CoreText
  g_fonts[h] = f; return h;
});
API("gdi32", DeleteObject, 1) {
  uint32_t h = rt.arg(0);
  if (auto b = g_bitmaps.find(h); b != g_bitmaps.end()) { if (b->second.bits) rt.g.heap_free(b->second.bits); g_bitmaps.erase(b); }
  else g_brushes.erase(h);
  return 1;
});
API("gdi32", CreateSolidBrush, 1) { uint32_t h = g_gdi_next += 4; g_brushes[h] = rt.arg(0); return h; });
API("gdi32", SelectObject, 2) {
  auto d = g_dcs.find(rt.arg(0)); uint32_t o = rt.arg(1);
  if (d == g_dcs.end()) return 1;
  uint32_t* slot = g_fonts.count(o) ? &d->second.font : g_bitmaps.count(o) ? &d->second.bitmap : nullptr;
  if (!slot) return 1;
  uint32_t prev = *slot; *slot = o; return prev ? prev : 1;
});
API("gdi32", SetTextColor, 2) { auto d = g_dcs.find(rt.arg(0)); if (d == g_dcs.end()) return 0; uint32_t p = d->second.color; d->second.color = rt.arg(1); return p; });
API("gdi32", SetBkMode, 2) { auto d = g_dcs.find(rt.arg(0)); if (d == g_dcs.end()) return 1; uint32_t p = uint32_t(d->second.bkmode); d->second.bkmode = int(rt.arg(1)); return p; });
API("gdi32", SetMapMode, 2) { return 1; });
API("gdi32", SetTextAlign, 2) { return 0; });
API("gdi32", ExtTextOutA, 8) {   // (hdc, x, y, options, rect*, string, count, dx*): top-left aligned, drawn over the selected DIB
  auto d = g_dcs.find(rt.arg(0)); int32_t cnt = int32_t(rt.arg(6));
  if (d == g_dcs.end() || !rt.arg(5) || cnt <= 0) return 1;
  auto bm = g_bitmaps.find(d->second.bitmap); if (bm == g_bitmaps.end()) return 1;
  std::string s = ansi_to_utf8((const char*)rt.g.ptr(rt.arg(5)), uint32_t(cnt));
  int w, h; std::vector<uint8_t> m;
  if (!text_layout(s, gdi_style(d->second), 0, w, h, &m)) return 1;
  int32_t x0 = int32_t(rt.arg(1)), y0 = int32_t(rt.arg(2)); uint32_t col = d->second.color;
  uint8_t cr = col & 255, cg = (col >> 8) & 255, cb = (col >> 16) & 255;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    uint8_t a = m[(size_t(y) * w + x) * 4 + 3]; a = uint8_t(255.f * sqrtf(a / 255.f)); uint8_t* p = dib_pixel(rt, bm->second, x0 + x, y0 + y);
    if (!a || !p) continue;
    p[0] = uint8_t((p[0] * (255 - a) + cb * a) / 255); p[1] = uint8_t((p[1] * (255 - a) + cg * a) / 255); p[2] = uint8_t((p[2] * (255 - a) + cr * a) / 255);
  }
  return 1;
});
API("gdi32", GetTextExtentPoint32A, 4) {   // (hdc, string, length, SIZE*)
  auto d = g_dcs.find(rt.arg(0)); int32_t cnt = int32_t(rt.arg(2)); uint32_t sz = rt.arg(3);
  std::string s = cnt > 0 ? ansi_to_utf8((const char*)rt.g.ptr(rt.arg(1)), uint32_t(cnt)) : std::string();
  int w = 0, h = 0; TextStyle st = d == g_dcs.end() ? TextStyle{} : gdi_style(d->second);
  int wb = 0, hb = 0;   // measured between bars: CoreText drops the width of trailing/leading spaces
  if (s.empty() || !text_layout("|" + s + "|", st, 0, w, h, nullptr) || !text_layout("||", st, 0, wb, hb, nullptr)) { w = 0; h = int(st.px * 1.2f); }
  else w = std::max(0, w - wb);
  rt.g.at<int32_t>(sz) = w; rt.g.at<int32_t>(sz + 4) = h; return 1;
});
API("user32", FillRect, 3) {   // (hdc, RECT*, brush)
  auto d = g_dcs.find(rt.arg(0)); auto br = g_brushes.find(rt.arg(2));
  if (d == g_dcs.end() || !rt.arg(1)) return 1;
  auto bm = g_bitmaps.find(d->second.bitmap); if (bm == g_bitmaps.end()) return 1;
  uint32_t col = br == g_brushes.end() ? 0 : br->second; uint32_t r = rt.arg(1);
  int L = rt.g.at<int32_t>(r), T = rt.g.at<int32_t>(r + 4), R = rt.g.at<int32_t>(r + 8), B = rt.g.at<int32_t>(r + 12);
  for (int y = T; y < B; y++) for (int x = L; x < R; x++) if (uint8_t* p = dib_pixel(rt, bm->second, x, y)) { p[0] = (col >> 16) & 255; p[1] = (col >> 8) & 255; p[2] = col & 255; p[3] = 0; }
  return 1;
});
API("gdi32", CreateDIBSection, 6) {   // (hdc, BITMAPINFO*, usage, void** bits, section, offset): a zeroed 32-bit buffer (bottom-up unless the height is negative)
  uint32_t bmi = rt.arg(1), bits = rt.arg(3);
  int32_t w = rt.g.at<int32_t>(bmi + 4), h = rt.g.at<int32_t>(bmi + 8);
  GdiBitmap b; b.w = std::abs(w); b.h = std::abs(h); b.top_down = h < 0;
  uint32_t bytes = uint32_t(b.w) * uint32_t(b.h) * 4;
  if (bytes) b.bits = rt.g.heap_alloc(bytes);
  if (bits) rt.g.at<uint32_t>(bits) = b.bits;
  uint32_t hnd = g_gdi_next += 4; g_bitmaps[hnd] = b; return hnd;
});

// ---- user32 multi-monitor (DXUT in SAMPFUNCS resolves these at device reset): one monitor, the desktop --------------------------------------
static constexpr uint32_t kMonitor = 0x10001;
API("user32", MonitorFromWindow, 2) { return kMonitor; });
API("user32", MonitorFromRect, 2) { return kMonitor; });
API("user32", MonitorFromPoint, 3) { return kMonitor; });   // (POINT by value = 2 dwords, flags)
static void monitor_rect(Runtime& rt, uint32_t r) {
  uint32_t w = 0, h = 0; platform_desktop_size(&w, &h);
  rt.g.at<int32_t>(r) = 0; rt.g.at<int32_t>(r + 4) = 0; rt.g.at<int32_t>(r + 8) = w; rt.g.at<int32_t>(r + 12) = h;
}
API("user32", GetMonitorInfoA, 2) {   // MONITORINFO / MONITORINFOEXA: cbSize, rcMonitor, rcWork, dwFlags (primary), szDevice
  uint32_t p = rt.arg(1), cb = rt.g.at<uint32_t>(p);
  if (cb < 40) { set_err(rt, 87); return 0; }
  monitor_rect(rt, p + 4); monitor_rect(rt, p + 20);
  rt.g.at<uint32_t>(p + 36) = 1;
  if (cb >= 72) strcpy((char*)rt.g.ptr(p + 40), "\\\\.\\DISPLAY1");
  return 1;
});
API("user32", GetMonitorInfoW, 2) {   // same layout as the A form; szDevice is WCHAR[32] at +40 (MONITORINFOEXW, cbSize 104)
  uint32_t p = rt.arg(1), cb = rt.g.at<uint32_t>(p);
  if (cb < 40) { set_err(rt, 87); return 0; }
  monitor_rect(rt, p + 4); monitor_rect(rt, p + 20);
  rt.g.at<uint32_t>(p + 36) = 1;
  if (cb >= 104) { const char* dev = "\\\\.\\DISPLAY1"; for (int i = 0; ; i++) { rt.g.at<uint16_t>(p + 40 + 2 * i) = uint8_t(dev[i]); if (!dev[i]) break; } }
  return 1;
});
API("user32", EnumDisplayMonitors, 4) {   // (hdc, clip rect, MONITORENUMPROC, data)
  uint32_t r = rt.g.heap_alloc(16); monitor_rect(rt, r);
  rt.call_guest(rt.arg(2), {kMonitor, rt.arg(0), r, rt.arg(3)});
  rt.g.heap_free(r);
  return 1;
});
API("user32", EnumDisplayDevicesA, 4) { return 0; });
// (device name, iModeNum, DEVMODE*): one mode, the desktop at 32 bpp (iModeNum 0, ENUM_CURRENT_SETTINGS -1, ENUM_REGISTRY_SETTINGS -2). Offsets differ between the A and W layouts.
static uint32_t enum_display_settings(Runtime& rt, bool wide) {
  int32_t mode = (int32_t)rt.arg(1); uint32_t dm = rt.arg(2);
  if (!dm || mode > 0) return 0;
  uint32_t w = 0, h = 0; platform_desktop_size(&w, &h);
  w &= ~1u; h &= ~1u;   // the same even size D3D9 reports (d3d9.cpp modes())
  uint32_t base = wide ? 64 : 32, fields = base + 8, bpp = wide ? 168 : 104;
  memset(rt.g.ptr(dm + base), 0, (wide ? 220 : 156) - base);
  rt.g.at<uint16_t>(dm + base + 4) = wide ? 220 : 156;
  rt.g.at<uint32_t>(dm + fields) = 0x5C0000;   // BITSPERPEL | PELSWIDTH | PELSHEIGHT | DISPLAYFREQUENCY
  rt.g.at<uint32_t>(dm + bpp) = 32; rt.g.at<uint32_t>(dm + bpp + 4) = w; rt.g.at<uint32_t>(dm + bpp + 8) = h; rt.g.at<uint32_t>(dm + bpp + 16) = 60;
  return 1;
}
API("user32", EnumDisplaySettingsA, 3) { return enum_display_settings(rt, false); });
API("user32", EnumDisplaySettingsW, 3) { return enum_display_settings(rt, true); });
API("user32", EnumDisplaySettingsExA, 4) { return enum_display_settings(rt, false); });
API("user32", EnumDisplaySettingsExW, 4) { return enum_display_settings(rt, true); });

// ---- user32 ------------------------------------------------------------------------------------
API("user32", PostMessageA, 4) { return 1; });
API("user32", SendInput, 3) { return rt.arg(0); });
API("user32", GetKeyboardState, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 256); return 1; });


// ---- SilentPatch SA's extra imports: INI reads (W), shlwapi path helpers, activation contexts (CRT), small user32 bits -------------------------
static std::string lc(std::string s) { for (auto& c : s) c = tolower((unsigned char)c); return s; }
static std::string trim(const std::string& s) { size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n"); return a == std::string::npos ? "" : s.substr(a, b - a + 1); }
// Lines of [section] in an INI file (comments and blank lines dropped, entries trimmed); false if the file or section is missing.
static bool ini_section(Runtime& rt, const std::string& file, const std::string& section, std::vector<std::string>& out) {
  std::string host = rt.vfs.resolve_read(file); if (host.empty()) return false;
  FILE* f = fopen(host.c_str(), "rb"); if (!f) return false;
  std::string text; char buf[4096]; size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
  fclose(f);
  bool in = false, found = false; size_t pos = 0;
  while (pos <= text.size()) {
    size_t e = text.find('\n', pos); if (e == std::string::npos) e = text.size();
    std::string line = trim(text.substr(pos, e - pos)); pos = e + 1;
    if (line.empty() || line[0] == ';') continue;
    if (line[0] == '[') { size_t r = line.find(']'); in = r != std::string::npos && lc(trim(line.substr(1, r - 1))) == lc(section); found |= in; continue; }
    if (in) out.push_back(line);
  }
  return found;
}
API("kernel32", GetPrivateProfileIntW, 4) {   // (section, key, default, file)
  std::string sec = wide_str(rt, rt.arg(0)), key = lc(wide_str(rt, rt.arg(1)));
  std::vector<std::string> lines; int32_t def = (int32_t)rt.arg(2);
  if (ini_section(rt, wide_str(rt, rt.arg(3)), sec, lines))
    for (auto& l : lines) {
      size_t eq = l.find('='); if (eq == std::string::npos || lc(trim(l.substr(0, eq))) != key) continue;
      std::string v = trim(l.substr(eq + 1)); char* end; long x = strtol(v.c_str(), &end, 10);
      return end == v.c_str() ? def : (uint32_t)x;
    }
  return def;
});
API("kernel32", GetPrivateProfileSectionW, 4) {   // (section, buffer, size, file): "key=value\0...\0\0"
  std::string sec = wide_str(rt, rt.arg(0)); uint32_t dst = rt.arg(1), cap = rt.arg(2), n = 0;
  std::vector<std::string> lines;
  if (!cap) return 0;
  if (ini_section(rt, wide_str(rt, rt.arg(3)), sec, lines))
    for (auto& l : lines) {
      if (n + l.size() + 2 >= cap) { n = cap - 2; break; }   // no room: Windows reports size - 2
      n += put_wide(rt, dst + 2 * n, cap - n, l) + 1;
    }
  rt.g.at<uint16_t>(dst + 2 * n) = 0; if (n + 1 < cap) rt.g.at<uint16_t>(dst + 2 * n + 2) = 0;
  return n;
});
API("kernel32", CreateSemaphoreW, 4) { return call_a(rt, "CreateSemaphoreA", {3}); });
API("kernel32", CreateEventW, 4) { return call_a(rt, "CreateEventA", {3}); });
API("kernel32", OpenEventW, 3) { return call_a(rt, "OpenEventA", {2}); });
API("kernel32", CreateMutexW, 3) { return call_a(rt, "CreateMutexA", {2}); });
API("kernel32", FindFirstFileExA, 6) {   // (name, infoLevel, data, searchOp, filter, flags): the plain enumeration, like FindFirstFileA(name, data)
  uint32_t sp = rt.cpu().esp(), s1 = rt.g.at<uint32_t>(sp + 8);
  rt.g.at<uint32_t>(sp + 8) = rt.g.at<uint32_t>(sp + 12);
  uint32_t r = api_table().at("kernel32!FindFirstFileA").fn(rt);
  rt.g.at<uint32_t>(sp + 8) = s1;
  return r;
});
// Activation contexts (the CRT's manifest lookups): handles are opaque and nothing is redirected.
API("kernel32", CreateActCtxW, 1) { return 0x5ac70001; });
API("kernel32", ActivateActCtx, 2) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 1; return 1; });
API("kernel32", DeactivateActCtx, 2) { return 1; });
API("kernel32", ReleaseActCtx, 1) { return 0; });

API("shell32", CommandLineToArgvW, 2) {   // (cmdline, int* argc): one block, pointers first then the strings
  std::string cl = wide_str(rt, rt.arg(0)); std::vector<std::string> args; std::string cur; bool q = false, has = false;
  for (char c : cl) {
    if (c == '"') { q = !q; has = true; }
    else if ((c == ' ' || c == '\t') && !q) { if (has) args.push_back(cur); cur.clear(); has = false; }
    else { cur += c; has = true; }
  }
  if (has) args.push_back(cur);
  size_t total = 4 * (args.size() + 1); for (auto& a : args) total += 2 * (a.size() + 1) + 8;
  uint32_t blk = rt.g.heap_alloc(total), str = blk + 4 * (args.size() + 1);
  for (size_t i = 0; i < args.size(); i++) { rt.g.at<uint32_t>(blk + 4 * i) = str; str += 2 * (put_wide(rt, str, args[i].size() + 4, args[i]) + 1); }
  rt.g.at<uint32_t>(blk + 4 * args.size()) = 0;
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = (uint32_t)args.size();
  return blk;
});
API("shell32", SHGetFolderPathA, 5) {   // same folders as the W version
  int csidl = rt.arg(1) & 0xff;
  const char* dir = shell_folder_dir(csidl);
  strcpy((char*)rt.g.ptr(rt.arg(4)), dir);
  return 0;
});

static void path_cat_a(Runtime& rt, uint32_t p, const char* more) {
  uint32_t n = strlen((char*)rt.g.ptr(p));
  while (*more == '\\') more++;
  char* d = (char*)rt.g.ptr(p);
  if (n && d[n - 1] != '\\') d[n++] = '\\';
  strcpy(d + n, more);
}
API("shlwapi", PathAppendA, 2) { path_cat_a(rt, rt.arg(0), (const char*)rt.g.ptr(rt.arg(1))); return 1; });
API("shlwapi", PathCombineA, 3) {   // (dst, dir, file)
  uint32_t dst = rt.arg(0); std::string dir = rt.arg(1) ? rt.str(rt.arg(1)) : "", file = rt.arg(2) ? rt.str(rt.arg(2)) : "";
  if (file.size() > 1 && (file[0] == '\\' || file[1] == ':')) dir.clear();
  strcpy((char*)rt.g.ptr(dst), dir.c_str());
  if (dir.empty()) strcpy((char*)rt.g.ptr(dst), file.c_str()); else path_cat_a(rt, dst, file.c_str());
  return dst;
});
API("shlwapi", PathRemoveFileSpecW, 1) {
  uint32_t p = rt.arg(0), n = 0, cut = 0xffffffff;
  for (; rt.g.at<uint16_t>(p + 2 * n); n++) if (rt.g.at<uint16_t>(p + 2 * n) == '\\') cut = n;
  if (cut == 0xffffffff) { if (!n) return 0; rt.g.at<uint16_t>(p) = 0; return 1; }
  rt.g.at<uint16_t>(p + 2 * cut) = 0; return 1;
});
API("shlwapi", PathRenameExtensionW, 2) {   // (path, ".ext")
  uint32_t p = rt.arg(0), e = rt.arg(1), n = 0, dot = 0xffffffff;
  for (; rt.g.at<uint16_t>(p + 2 * n); n++) { uint16_t c = rt.g.at<uint16_t>(p + 2 * n); if (c == '.') dot = n; else if (c == '\\') dot = 0xffffffff; }
  if (dot != 0xffffffff) n = dot;
  for (uint16_t c; (c = rt.g.at<uint16_t>(e)); e += 2) rt.g.at<uint16_t>(p + 2 * n++) = c;
  rt.g.at<uint16_t>(p + 2 * n) = 0; return 1;
});

// Display config (SilentPatch looks up the refresh rate): report "not supported" so callers fall back to EnumDisplaySettings.
API("user32", GetDisplayConfigBufferSizes, 3) { return 50; });
API("user32", QueryDisplayConfig, 6) { return 50; });
API("user32", DisplayConfigGetDeviceInfo, 1) { return 50; });
API("user32", GetWindowLongW, 2) { return api_table().at("user32!GetWindowLongA").fn(rt); });
API("user32", MapWindowPoints, 4) { return 0; });   // the game window sits at the desktop origin
API("user32", LoadIconW, 2) { return 0x1c000001; });
API("user32", MessageBoxW, 4) { fprintf(stderr, "[MessageBox] %s: %s\n", wide_str(rt, rt.arg(2)).c_str(), wide_str(rt, rt.arg(1)).c_str()); return 1; });
API("user32", DialogBoxParamW, 5) { fprintf(stderr, "[win32] DialogBoxParamW(template %#x) -> IDOK\n", rt.arg(1)); return 1; });
API("user32", CreateWindowExW, 12) {
  GuestModule* caller = guest_module_at_address(rt.g.at<uint32_t>(rt.cpu().esp()));
  if (caller && caller->name == "libfpv") {   // SDL's hidden helper/message windows inside libfpv: nothing is ever shown, so a handle is all it needs
    static uint32_t next = 0x00040000; next += 4;
    return next;
  }
  fprintf(stderr, "[win32] CreateWindowExW class=%s -> failed\n", rt.arg(1) > 0xffff ? wide_str(rt, rt.arg(1)).c_str() : "(atom)"); set_err(rt, 1407); return 0; });

}  // namespace gta
