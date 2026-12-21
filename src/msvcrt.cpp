// msvcrt.dll HLE for MinGW-built mods (GTASA.FPV, libfpv): the MSVC-built mods link the CRT statically, MinGW ones import it from msvcrt.dll.
// File names go through the VFS (reads see the game dir + overlay, writes land in the overlay); FILE* handles are small guest blocks mapped to host FILE*s.
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

#include "guest.h"
#include "win32.h"

namespace gta {

#define C(name, n) API("msvcrt", name, -(n))

namespace {

uint32_t g_iob = 0, g_errno = 0, g_mbcur = 0, g_daylight = 0, g_timezone = 0, g_tm = 0, g_lconv = 0, g_locale = 0, g_strtok = 0;
std::map<uint32_t, FILE*> g_files;
std::map<int, uint32_t> g_errstr;
struct FindState { std::vector<std::string> names; size_t pos = 0; std::string dir; };
std::map<int, FindState> g_finds;
int g_find_next = 1;

uint32_t gaddr(Runtime& rt, const void* p) { return uint32_t((const uint8_t*)p - rt.g.base); }
uint8_t* P(Runtime& rt, uint32_t a) { return rt.g.ptr(a); }
char* S(Runtime& rt, uint32_t a) { return (char*)rt.g.ptr(a); }
uint16_t* W(Runtime& rt, uint32_t a) { return (uint16_t*)rt.g.ptr(a); }
void set_errno(Runtime& rt, int e) { if (g_errno) rt.g.at<int32_t>(g_errno) = e; }
void ret64(Runtime& rt, uint64_t v) { rt.cpu().set_reg(UC_X86_REG_EDX, uint32_t(v >> 32)); }
double dbl_arg(Runtime& rt, int slot) { double d; memcpy(&d, rt.g.ptr(rt.cpu().esp() + 4 + 4 * slot), 8); return d; }
uint64_t u64_arg(Runtime& rt, int slot) { return uint64_t(rt.arg(slot)) | uint64_t(rt.arg(slot + 1)) << 32; }

std::string utf8_from_w(const uint16_t* w) {
  std::string s;
  for (uint32_t c; (c = *w) != 0; w++) {
    if (c >= 0xd800 && c < 0xdc00 && w[1] >= 0xdc00 && w[1] < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (w[1] - 0xdc00); w++; }
    if (c < 0x80) s += char(c);
    else if (c < 0x800) { s += char(0xc0 | c >> 6); s += char(0x80 | (c & 0x3f)); }
    else if (c < 0x10000) { s += char(0xe0 | c >> 12); s += char(0x80 | ((c >> 6) & 0x3f)); s += char(0x80 | (c & 0x3f)); }
    else { s += char(0xf0 | c >> 18); s += char(0x80 | ((c >> 12) & 0x3f)); s += char(0x80 | ((c >> 6) & 0x3f)); s += char(0x80 | (c & 0x3f)); }
  }
  return s;
}
std::string wstr(Runtime& rt, uint32_t a) { return a ? utf8_from_w(W(rt, a)) : std::string(); }
// UTF-8 -> UTF-16 into guest memory; at most cap units including the terminator. Returns units written (no terminator).
uint32_t put_w(Runtime& rt, uint32_t dst, uint32_t cap, const std::string& s) {
  uint32_t n = 0;
  uint16_t* d = W(rt, dst);
  for (size_t i = 0; i < s.size() && n + 1 < cap;) {
    uint8_t b = s[i]; uint32_t c, len = b < 0x80 ? 1 : b < 0xe0 ? 2 : b < 0xf0 ? 3 : 4;
    c = len == 1 ? b : b & (0xff >> (len + 1));
    for (uint32_t k = 1; k < len && i + k < s.size(); k++) c = c << 6 | (uint8_t(s[i + k]) & 0x3f);
    i += len;
    if (c >= 0x10000) { if (n + 2 >= cap) break; c -= 0x10000; d[n++] = 0xd800 + (c >> 10); c = 0xdc00 + (c & 0x3ff); }
    d[n++] = c;
  }
  if (cap) d[n] = 0;
  return n;
}
uint32_t guest_str(Runtime& rt, const std::string& s) { uint32_t a = rt.g.heap_alloc(s.size() + 1); memcpy(P(rt, a), s.c_str(), s.size() + 1); return a; }

// ---- printf --------------------------------------------------------------------------------------
struct Args {
  Runtime& rt; uint32_t p;
  uint32_t u32() { uint32_t v = rt.g.at<uint32_t>(p); p += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, rt.g.ptr(p), 8); p += 8; return v; }
  double dbl() { double v; memcpy(&v, rt.g.ptr(p), 8); p += 8; return v; }
};
std::string format(Runtime& rt, const std::string& fmt, Args a, bool wide_fmt = false) {
  (void)wide_fmt;
  std::string out;
  for (size_t i = 0; i < fmt.size();) {
    if (fmt[i] != '%') { out += fmt[i++]; continue; }
    i++;
    if (i < fmt.size() && fmt[i] == '%') { out += '%'; i++; continue; }
    std::string flags; int width = -1, prec = -1; bool has_prec = false;
    while (i < fmt.size() && strchr("-+ #0", fmt[i])) flags += fmt[i++];
    if (i < fmt.size() && fmt[i] == '*') { width = int(a.u32()); i++; if (width < 0) { flags += '-'; width = -width; } }
    else if (i < fmt.size() && isdigit((unsigned char)fmt[i])) { width = 0; while (i < fmt.size() && isdigit((unsigned char)fmt[i])) width = width * 10 + (fmt[i++] - '0'); }
    if (i < fmt.size() && fmt[i] == '.') {
      i++; has_prec = true; prec = 0;
      if (i < fmt.size() && fmt[i] == '*') { prec = int(a.u32()); i++; if (prec < 0) { has_prec = false; prec = -1; } }
      else while (i < fmt.size() && isdigit((unsigned char)fmt[i])) prec = prec * 10 + (fmt[i++] - '0');
    }
    int lng = 0; bool wide = false, h = false;   // lng: 1 = l, 2 = ll / I64
    for (;;) {
      if (fmt.compare(i, 3, "I64") == 0) { lng = 2; i += 3; }
      else if (fmt.compare(i, 3, "I32") == 0) { i += 3; }
      else if (fmt.compare(i, 2, "ll") == 0) { lng = 2; i += 2; }
      else if (fmt.compare(i, 2, "hh") == 0) { h = true; i += 2; }
      else if (i < fmt.size() && fmt[i] == 'l') { lng = 1; wide = true; i++; }
      else if (i < fmt.size() && fmt[i] == 'h') { h = true; i++; }
      else if (i < fmt.size() && fmt[i] == 'w') { wide = true; i++; }
      else if (i < fmt.size() && strchr("zjtLI", fmt[i])) { if (fmt[i] == 'z' || fmt[i] == 'j' || fmt[i] == 't') lng = 0; i++; }
      else break;
    }
    if (i >= fmt.size()) break;
    char conv = fmt[i++];
    std::string spec = "%" + flags;
    if (width >= 0) spec += std::to_string(width);
    if (has_prec) spec += "." + std::to_string(prec);
    char buf[512]; std::string tmp;
    switch (conv) {
      case 'd': case 'i': { long long v = lng == 2 ? (long long)a.u64() : h ? (long long)(int16_t)a.u32() : (long long)(int32_t)a.u32(); snprintf(buf, sizeof buf, (spec + "lld").c_str(), v); out += buf; break; }
      case 'u': case 'x': case 'X': case 'o': { unsigned long long v = lng == 2 ? a.u64() : h ? (uint16_t)a.u32() : a.u32(); snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), v); out += buf; break; }
      case 'p': { snprintf(buf, sizeof buf, (std::string("%") + (flags.find('-') != std::string::npos ? "-" : "") + (width >= 0 ? std::to_string(width) : "") + "s").c_str(), ([&] { char t[16]; snprintf(t, sizeof t, "%08X", a.u32()); return std::string(t); })().c_str()); out += buf; break; }
      case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
        double v = a.dbl(); int n = snprintf(buf, sizeof buf, (spec + conv).c_str(), v);
        if (n >= (int)sizeof buf) { std::vector<char> big(n + 1); snprintf(big.data(), big.size(), (spec + conv).c_str(), v); out += big.data(); } else out += buf;
        break;
      }
      case 'c': {
        uint32_t c = a.u32(); std::string s;
        if (wide) { uint16_t w[2] = {uint16_t(c), 0}; s = utf8_from_w(w); } else s = std::string(1, char(c));
        if (width > 1 && flags.find('-') == std::string::npos) out.append(width - 1, ' ');
        out += s;
        if (width > 1 && flags.find('-') != std::string::npos) out.append(width - 1, ' ');
        break;
      }
      case 's': case 'S': {
        uint32_t sp = a.u32(); std::string s;
        bool w = (conv == 'S') ? !wide : wide;
        if (!sp) s = "(null)";
        else if (w) { s = wstr(rt, sp); }
        else s = rt.g.cstr(sp);
        if (has_prec && (int)s.size() > prec) s.resize(prec);
        int pad = width > (int)s.size() ? width - (int)s.size() : 0;
        if (pad && flags.find('-') == std::string::npos) out.append(pad, ' ');
        out += s;
        if (pad && flags.find('-') != std::string::npos) out.append(pad, ' ');
        break;
      }
      case 'n': a.u32(); break;
      default: out += '%'; out += conv; break;
    }
  }
  return out;
}

// ---- FILE ----------------------------------------------------------------------------------------
FILE* file_of(uint32_t fp) { auto it = g_files.find(fp); return it == g_files.end() ? nullptr : it->second; }
// MinGW locks a FILE through the CRITICAL_SECTION at +0x20 (_FILEX), so the block must be zeroed and that large
uint32_t new_file(Runtime& rt, FILE* f) { uint32_t p = rt.g.heap_alloc(0x40); g_files[p] = f; return p; }

// Open a guest path. Returns the host path, or "" if it does not exist (read) / cannot be created.
std::string host_path(Runtime& rt, const std::string& name, bool write, bool keep) {
  if (!write) return rt.vfs.resolve_read(name);
  return rt.vfs.resolve_write(name, keep);
}
uint32_t do_fopen(Runtime& rt, const std::string& name, const std::string& mode) {
  bool plus = mode.find('+') != std::string::npos;
  char m0 = mode.empty() ? 'r' : mode[0];
  std::string hm(1, m0); if (plus) hm += '+';
  std::string host;
  if (m0 == 'r' && !plus) host = host_path(rt, name, false, false);
  else host = host_path(rt, name, true, m0 == 'a' || m0 == 'r' || plus);
  if (m0 == 'r' && plus && host.empty()) host = "";
  if (host.empty()) { set_errno(rt, ENOENT); if (getenv("GTA_TRACE_FILES")) fprintf(stderr, "[crt] fopen FAIL %s\n", name.c_str()); return 0; }
  FILE* f = fopen(host.c_str(), hm.c_str());
  if (!f) { set_errno(rt, errno); return 0; }
  return new_file(rt, f);
}

void fill_stat32(Runtime& rt, uint32_t out, const struct stat& st) {   // struct _stat (msvcrt, 32-bit time_t), 32 bytes
  memset(P(rt, out), 0, 32);
  rt.g.at<uint32_t>(out) = st.st_dev & 0xff; rt.g.at<uint16_t>(out + 4) = st.st_ino; rt.g.at<uint16_t>(out + 6) = st.st_mode & 0xffff;
  rt.g.at<int16_t>(out + 8) = st.st_nlink; rt.g.at<int32_t>(out + 16) = (int32_t)st.st_size;
  rt.g.at<int32_t>(out + 20) = (int32_t)st.st_atime; rt.g.at<int32_t>(out + 24) = (int32_t)st.st_mtime; rt.g.at<int32_t>(out + 28) = (int32_t)st.st_ctime;
}
void fill_stat64(Runtime& rt, uint32_t out, const struct stat& st) {   // struct _stat64, 56 bytes (MSVC layout: 8-byte aligned i64 fields)
  memset(P(rt, out), 0, 56);
  rt.g.at<uint32_t>(out) = st.st_dev & 0xff; rt.g.at<uint16_t>(out + 4) = st.st_ino; rt.g.at<uint16_t>(out + 6) = st.st_mode & 0xffff;
  rt.g.at<int16_t>(out + 8) = st.st_nlink; rt.g.at<int64_t>(out + 24) = st.st_size;
  rt.g.at<int64_t>(out + 32) = st.st_atime; rt.g.at<int64_t>(out + 40) = st.st_mtime; rt.g.at<int64_t>(out + 48) = st.st_ctime;
}
bool stat_guest(Runtime& rt, const std::string& name, struct stat& st) {
  std::string h = rt.vfs.resolve_read(name);
  if (!h.empty() && stat(h.c_str(), &st) == 0) return true;
  if (rt.vfs.is_dir(name)) { memset(&st, 0, sizeof st); st.st_mode = S_IFDIR | 0755; st.st_nlink = 1; return true; }
  set_errno(rt, ENOENT);
  return false;
}

std::string abs_path(Runtime& rt, const std::string& p) {
  if (p.size() > 1 && (p[1] == ':' || p[0] == '\\' || p[0] == '/')) return p;
  return rt.vfs.cwd + "\\" + p;
}

int map_open_flags(int f) {
  int o = (f & 3) == 0 ? O_RDONLY : (f & 3) == 1 ? O_WRONLY : O_RDWR;
  if (f & 8) o |= O_APPEND; if (f & 0x100) o |= O_CREAT; if (f & 0x200) o |= O_TRUNC; if (f & 0x400) o |= O_EXCL;
  return o;
}
int do_open(Runtime& rt, const std::string& name, int flags) {
  bool write = (flags & 3) != 0 || (flags & (0x100 | 0x200));
  std::string host;
  if (!write) host = rt.vfs.resolve_read(name);
  else {
    if ((flags & 0x100) && (flags & 0x400) && !rt.vfs.resolve_read(name).empty()) { set_errno(rt, EEXIST); return -1; }
    if (!(flags & 0x100) && rt.vfs.resolve_read(name).empty()) { set_errno(rt, ENOENT); return -1; }
    host = rt.vfs.resolve_write(name, !(flags & 0x200));
  }
  if (host.empty()) { set_errno(rt, ENOENT); return -1; }
  int fd = open(host.c_str(), map_open_flags(flags), 0644);
  if (fd < 0) set_errno(rt, errno);
  return fd;
}

int do_findfirst(Runtime& rt, const std::string& pattern) {
  std::string pat = pattern;
  for (char& c : pat) if (c == '\\') c = '/';
  size_t sl = pat.find_last_of('/');
  std::string dir = sl == std::string::npos ? "." : pat.substr(0, sl), mask = sl == std::string::npos ? pat : pat.substr(sl + 1);
  if (sl == std::string::npos) dir = rt.vfs.cwd;
  std::string host = rt.vfs.resolve_read(dir);
  if (host.empty() && rt.vfs.is_dir(dir)) host = rt.vfs.game_dir_;
  FindState fs;
  auto scan = [&](const std::string& h) {
    DIR* d = opendir(h.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
      if (fnmatch(mask.c_str(), e->d_name, FNM_CASEFOLD) != 0) continue;
      // De-dup case-insensitively: game dir and overlay can hold the same name with different casing
      if (std::none_of(fs.names.begin(), fs.names.end(), [&](const std::string& s) { return strcasecmp(s.c_str(), e->d_name) == 0; })) fs.names.push_back(e->d_name);
    }
    closedir(d);
  };
  if (!host.empty()) scan(host);
  std::string ov = rt.vfs.overlay_path(rt.vfs.normalize(dir));
  if (ov != host) scan(ov);
  if (fs.names.empty()) { set_errno(rt, ENOENT); set_err(rt, 3); fprintf(stderr, "[crt] _wfindfirst(%s) -> none (dir %s, host '%s')\n", pattern.c_str(), dir.c_str(), host.c_str()); return -1; }
  fs.dir = dir;
  int h = g_find_next++;
  g_finds[h] = std::move(fs);
  return h;
}
bool fill_find(Runtime& rt, int h, uint32_t out) {   // struct _wfinddata_t
  auto it = g_finds.find(h);
  if (it == g_finds.end() || it->second.pos >= it->second.names.size()) { set_errno(rt, ENOENT); set_err(rt, 18); return false; }
  FindState& fs = it->second;
  const std::string& n = fs.names[fs.pos++];
  std::string full = fs.dir + "\\" + n;
  struct stat st{};
  bool ok = stat_guest(rt, full, st);
  memset(P(rt, out), 0, 20 + 520);
  uint32_t attrib = (ok && S_ISDIR(st.st_mode)) ? 0x10 : 0x80;
  rt.g.at<uint32_t>(out) = attrib;
  rt.g.at<int32_t>(out + 4) = ok ? (int32_t)st.st_ctime : 0; rt.g.at<int32_t>(out + 8) = ok ? (int32_t)st.st_atime : 0; rt.g.at<int32_t>(out + 12) = ok ? (int32_t)st.st_mtime : 0;
  rt.g.at<uint32_t>(out + 16) = ok ? (uint32_t)st.st_size : 0;
  put_w(rt, out + 20, 260, n);
  return true;
}

void read_tm(Runtime& rt, uint32_t a, struct tm& t) {
  memset(&t, 0, sizeof t);
  t.tm_sec = rt.g.at<int32_t>(a); t.tm_min = rt.g.at<int32_t>(a + 4); t.tm_hour = rt.g.at<int32_t>(a + 8); t.tm_mday = rt.g.at<int32_t>(a + 12);
  t.tm_mon = rt.g.at<int32_t>(a + 16); t.tm_year = rt.g.at<int32_t>(a + 20); t.tm_wday = rt.g.at<int32_t>(a + 24); t.tm_yday = rt.g.at<int32_t>(a + 28); t.tm_isdst = rt.g.at<int32_t>(a + 32);
}
void write_tm(Runtime& rt, uint32_t a, const struct tm& t) {
  int32_t v[9] = {t.tm_sec, t.tm_min, t.tm_hour, t.tm_mday, t.tm_mon, t.tm_year, t.tm_wday, t.tm_yday, t.tm_isdst};
  memcpy(P(rt, a), v, 36);
}
uint32_t tm_buf(Runtime& rt) { if (!g_tm) g_tm = rt.g.heap_alloc(48); return g_tm; }

uint32_t ptr_result(Runtime& rt, char* p) { return p ? gaddr(rt, p) : 0; }
uint32_t guest_end(Runtime& rt, uint32_t base, const char* start, const char* end) { (void)rt; return base + uint32_t(end - start); }

std::string strip_mode(const std::string& m) { return m; }

void msort(Runtime& rt, uint32_t a, uint32_t tmp, uint32_t n, uint32_t w, uint32_t cmp) {
  if (n < 2) return;
  uint32_t h = n / 2;
  msort(rt, a, tmp, h, w, cmp);
  msort(rt, a + h * w, tmp, n - h, w, cmp);
  uint32_t i = 0, j = h, k = 0;
  while (i < h && j < n) {
    int32_t c = (int32_t)rt.call_guest(cmp, {a + j * w, a + i * w});   // take the right element only if strictly smaller (stable)
    if (c < 0) { memcpy(P(rt, tmp + k * w), P(rt, a + j * w), w); j++; } else { memcpy(P(rt, tmp + k * w), P(rt, a + i * w), w); i++; }
    k++;
  }
  while (i < h) { memcpy(P(rt, tmp + k * w), P(rt, a + i * w), w); i++; k++; }
  while (j < n) { memcpy(P(rt, tmp + k * w), P(rt, a + j * w), w); j++; k++; }
  memcpy(P(rt, a), P(rt, tmp), n * w);
}

}  // namespace

// Data imports (IAT slot holds the address of the variable itself).
uint32_t msvcrt_data(Runtime& rt, const std::string& name) {
  if (!g_errno) {
    g_errno = rt.g.heap_alloc(4); g_mbcur = rt.g.heap_alloc(4); g_daylight = rt.g.heap_alloc(4); g_timezone = rt.g.heap_alloc(4);
    rt.g.at<int32_t>(g_mbcur) = 1;
    tzset(); rt.g.at<int32_t>(g_timezone) = (int32_t)timezone; rt.g.at<int32_t>(g_daylight) = daylight;
    g_iob = rt.g.heap_alloc(20 * 32 + 64);   // _iob[20]: MinGW range-checks FILE* against the whole table
    g_files[g_iob] = stdin; g_files[g_iob + 32] = stdout; g_files[g_iob + 64] = stderr;
  }
  if (name == "_iob") return g_iob;
  if (name == "__mb_cur_max") return g_mbcur;
  if (name == "_daylight") return g_daylight;
  if (name == "_timezone") return g_timezone;
  return 0;
}

// ---- process / runtime ---------------------------------------------------------------------------
C(_initterm, 2) {
  for (uint32_t p = rt.arg(0), e = rt.arg(1); p < e; p += 4) { uint32_t f = rt.g.at<uint32_t>(p); if (f) rt.call_guest(f, {}); }
  return 0;
});
C(__setusermatherr, 1) { return 0; });
C(_amsg_exit, 1) { fprintf(stderr, "[crt] _amsg_exit(%u)\n", rt.arg(0)); rt.exiting = true; rt.exit_code = 255; rt.yield(); return 0; });
C(abort, 0) { fprintf(stderr, "[crt] abort() called\n"); rt.dump_recent_apis(); rt.exiting = true; rt.exit_code = 3; rt.yield(); return 0; });
C(exit, 1) { fprintf(stderr, "[crt] exit(%d)\n", (int)rt.arg(0)); rt.exiting = true; rt.exit_code = rt.arg(0); rt.yield(); return 0; });
C(_lock, 1) { return 0; });
C(_unlock, 1) { return 0; });
C(_errno, 0) { msvcrt_data(rt, ""); return g_errno; });
C(signal, 2) { return 0; });
C(getenv, 1) { return 0; });
C(_beginthreadex, 6) { return api_table().at("kernel32!CreateThread").fn(rt); });
C(_endthreadex, 1) { return api_table().at("kernel32!ExitThread").fn(rt); });
C(rand, 0) { return rand() & 0x7fff; });
C(setlocale, 2) { if (!g_locale) g_locale = guest_str(rt, "C"); return g_locale; });
C(localeconv, 0) {
  if (!g_lconv) {
    g_lconv = rt.g.heap_alloc(64);
    uint32_t dot = guest_str(rt, "."), empty = guest_str(rt, "");
    for (int i = 0; i < 10; i++) rt.g.at<uint32_t>(g_lconv + 4 * i) = i == 0 || i == 5 ? dot : empty;
    for (int i = 40; i < 58; i++) rt.g.at<uint8_t>(g_lconv + i) = 127;
  }
  return g_lconv;
});
C(___lc_codepage_func, 0) { return 0; });
C(___lc_collate_cp_func, 0) { return 0; });
C(___mb_cur_max_func, 0) { return 1; });
C(strerror, 1) {
  int e = (int)rt.arg(0);
  auto it = g_errstr.find(e);
  if (it == g_errstr.end()) it = g_errstr.emplace(e, guest_str(rt, strerror(e))).first;
  return it->second;
});

// setjmp/longjmp: our own jmp_buf layout {ebx, esi, edi, ebp, esp, eip}
C(_setjmp3, 2) {
  uint32_t esp = rt.cpu().esp(), buf = rt.arg(0);
  rt.g.at<uint32_t>(buf) = rt.cpu().reg(UC_X86_REG_EBX); rt.g.at<uint32_t>(buf + 4) = rt.cpu().reg(UC_X86_REG_ESI);
  rt.g.at<uint32_t>(buf + 8) = rt.cpu().reg(UC_X86_REG_EDI); rt.g.at<uint32_t>(buf + 12) = rt.cpu().reg(UC_X86_REG_EBP);
  rt.g.at<uint32_t>(buf + 16) = esp + 4; rt.g.at<uint32_t>(buf + 20) = rt.g.at<uint32_t>(esp);
  return 0;
});
C(longjmp, 2) {
  uint32_t buf = rt.arg(0), val = rt.arg(1);
  Cpu& c = rt.cpu();
  c.set_reg(UC_X86_REG_EBX, rt.g.at<uint32_t>(buf)); c.set_reg(UC_X86_REG_ESI, rt.g.at<uint32_t>(buf + 4));
  c.set_reg(UC_X86_REG_EDI, rt.g.at<uint32_t>(buf + 8)); c.set_reg(UC_X86_REG_EBP, rt.g.at<uint32_t>(buf + 12));
  rt.jump_to(rt.g.at<uint32_t>(buf + 20), rt.g.at<uint32_t>(buf + 16));
  return val ? val : 1;
});

// ---- memory --------------------------------------------------------------------------------------
C(malloc, 1) { return rt.g.heap_alloc(rt.arg(0) ? rt.arg(0) : 1, false); });
C(calloc, 2) { uint64_t n = uint64_t(rt.arg(0)) * rt.arg(1); if (n > 0x7fffffff) return 0; return rt.g.heap_alloc(n ? uint32_t(n) : 1, true); });
C(realloc, 2) { if (!rt.arg(0)) return rt.g.heap_alloc(rt.arg(1) ? rt.arg(1) : 1, false); if (!rt.arg(1)) { rt.g.heap_free(rt.arg(0)); return 0; } return rt.g.heap_realloc(rt.arg(0), rt.arg(1)); });
C(free, 1) { if (rt.arg(0)) rt.g.heap_free(rt.arg(0)); return 0; });
C(memcpy, 3) { memcpy(P(rt, rt.arg(0)), P(rt, rt.arg(1)), rt.arg(2)); return rt.arg(0); });
C(memmove, 3) { memmove(P(rt, rt.arg(0)), P(rt, rt.arg(1)), rt.arg(2)); return rt.arg(0); });
C(memset, 3) { memset(P(rt, rt.arg(0)), (int)rt.arg(1), rt.arg(2)); return rt.arg(0); });
C(memcmp, 3) { return memcmp(P(rt, rt.arg(0)), P(rt, rt.arg(1)), rt.arg(2)); });
C(memchr, 3) { void* r = memchr(P(rt, rt.arg(0)), (int)rt.arg(1), rt.arg(2)); return r ? gaddr(rt, r) : 0; });
C(qsort, 4) {
  uint32_t a = rt.arg(0), n = rt.arg(1), w = rt.arg(2), cmp = rt.arg(3);
  if (n < 2 || !w) return 0;
  uint32_t tmp = rt.g.heap_alloc(n * w, false);
  msort(rt, a, tmp, n, w, cmp);
  rt.g.heap_free(tmp);
  return 0;
});

// ---- narrow strings ------------------------------------------------------------------------------
C(strlen, 1) { return rt.arg(0) ? strlen(S(rt, rt.arg(0))) : 0; });
C(strcmp, 2) { return strcmp(S(rt, rt.arg(0)), S(rt, rt.arg(1))); });
C(strncmp, 3) { return strncmp(S(rt, rt.arg(0)), S(rt, rt.arg(1)), rt.arg(2)); });
C(strcoll, 2) { return strcmp(S(rt, rt.arg(0)), S(rt, rt.arg(1))); });
C(_stricmp, 2) { return strcasecmp(S(rt, rt.arg(0)), S(rt, rt.arg(1))); });
C(_strnicmp, 3) { return strncasecmp(S(rt, rt.arg(0)), S(rt, rt.arg(1)), rt.arg(2)); });
C(strcpy, 2) { strcpy(S(rt, rt.arg(0)), S(rt, rt.arg(1))); return rt.arg(0); });
C(strncpy, 3) { strncpy(S(rt, rt.arg(0)), S(rt, rt.arg(1)), rt.arg(2)); return rt.arg(0); });
C(strcat, 2) { strcat(S(rt, rt.arg(0)), S(rt, rt.arg(1))); return rt.arg(0); });
C(strxfrm, 3) { size_t l = strlen(S(rt, rt.arg(1))); if (rt.arg(0) && rt.arg(2) > l) strcpy(S(rt, rt.arg(0)), S(rt, rt.arg(1))); return l; });
C(strchr, 2) { char* r = strchr(S(rt, rt.arg(0)), (int)rt.arg(1)); return ptr_result(rt, r); });
C(strrchr, 2) { char* r = strrchr(S(rt, rt.arg(0)), (int)rt.arg(1)); return ptr_result(rt, r); });
C(strstr, 2) { char* r = strstr(S(rt, rt.arg(0)), S(rt, rt.arg(1))); return ptr_result(rt, r); });
C(strpbrk, 2) { char* r = strpbrk(S(rt, rt.arg(0)), S(rt, rt.arg(1))); return ptr_result(rt, r); });
C(strcspn, 2) { return strcspn(S(rt, rt.arg(0)), S(rt, rt.arg(1))); });
C(strtok, 2) {
  if (!g_strtok) g_strtok = rt.g.heap_alloc(4);
  uint32_t s = rt.arg(0) ? rt.arg(0) : rt.g.at<uint32_t>(g_strtok);
  if (!s) return 0;
  const char* delim = S(rt, rt.arg(1));
  char* p = S(rt, s); p += strspn(p, delim);
  if (!*p) { rt.g.at<uint32_t>(g_strtok) = 0; return 0; }
  char* e = p + strcspn(p, delim);
  if (*e) { *e = 0; rt.g.at<uint32_t>(g_strtok) = gaddr(rt, e + 1); } else rt.g.at<uint32_t>(g_strtok) = 0;
  return gaddr(rt, p);
});
C(_strdup, 1) { return rt.arg(0) ? guest_str(rt, rt.g.cstr(rt.arg(0))) : 0; });
C(_strrev, 1) { char* s = S(rt, rt.arg(0)); std::reverse(s, s + strlen(s)); return rt.arg(0); });
C(isalnum, 1) { int c = rt.arg(0); return c < 128 && isalnum(c); });
C(isspace, 1) { int c = rt.arg(0); return c < 128 && isspace(c) ? 8 : 0; });
C(isxdigit, 1) { int c = rt.arg(0); return c < 128 && isxdigit(c) ? 0x80 : 0; });
C(tolower, 1) { int c = rt.arg(0); return c < 128 ? tolower(c) : c; });
C(toupper, 1) { int c = rt.arg(0); return c < 128 ? toupper(c) : c; });

// ---- numbers -------------------------------------------------------------------------------------
C(atoi, 1) { return (uint32_t)atoi(S(rt, rt.arg(0))); });
C(atol, 1) { return (uint32_t)atoi(S(rt, rt.arg(0))); });
C(atof, 1) { rt.set_st0(atof(S(rt, rt.arg(0)))); return 0; });
C(_atoi64, 1) { long long v = atoll(S(rt, rt.arg(0))); ret64(rt, v); return uint32_t(v); });
static uint32_t strto(Runtime& rt, bool is_signed, bool is64) {
  char* s = S(rt, rt.arg(0)); char* e = s; int base = (int)rt.arg(2);
  errno = 0;
  uint32_t r;
  if (is64) {
    unsigned long long v = is_signed ? (unsigned long long)strtoll(s, &e, base) : strtoull(s, &e, base);
    ret64(rt, v); r = uint32_t(v);
  } else if (is_signed) {
    long long v = strtoll(s, &e, base);
    if (v > INT32_MAX) { v = INT32_MAX; errno = ERANGE; } else if (v < INT32_MIN) { v = INT32_MIN; errno = ERANGE; }
    r = uint32_t(int32_t(v));
  } else {
    unsigned long long v = strtoull(s, &e, base);
    if (v > UINT32_MAX) { v = UINT32_MAX; errno = ERANGE; }
    r = uint32_t(v);
  }
  if (errno) set_errno(rt, errno);
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = rt.arg(0) + uint32_t(e - s);
  return r;
}
C(strtol, 3) { return strto(rt, true, false); });
C(strtoul, 3) { return strto(rt, false, false); });
C(_strtoi64, 3) { return strto(rt, true, true); });
C(_strtoui64, 3) { return strto(rt, false, true); });
static std::string radix(uint64_t v, int base, bool neg) {
  if (base < 2 || base > 36) base = 10;
  std::string s;
  do { s += "0123456789abcdefghijklmnopqrstuvwxyz"[v % base]; v /= base; } while (v);
  if (neg) s += '-';
  std::reverse(s.begin(), s.end());
  return s;
}
C(_ltoa, 3) { int32_t v = rt.arg(0); int b = rt.arg(2); std::string s = radix(v < 0 && b == 10 ? uint64_t(-(int64_t)v) : (b == 10 ? uint64_t(v) : uint32_t(v)), b, v < 0 && b == 10); strcpy(S(rt, rt.arg(1)), s.c_str()); return rt.arg(1); });
C(_ultoa, 3) { std::string s = radix(rt.arg(0), rt.arg(2), false); strcpy(S(rt, rt.arg(1)), s.c_str()); return rt.arg(1); });
C(_i64toa, 4) { int64_t v = (int64_t)u64_arg(rt, 0); int b = rt.arg(3); std::string s = radix(v < 0 && b == 10 ? uint64_t(-v) : uint64_t(v), b, v < 0 && b == 10); strcpy(S(rt, rt.arg(2)), s.c_str()); return rt.arg(2); });
C(_ui64toa, 4) { std::string s = radix(u64_arg(rt, 0), rt.arg(3), false); strcpy(S(rt, rt.arg(2)), s.c_str()); return rt.arg(2); });
C(acos, 2) { rt.set_st0(acos(dbl_arg(rt, 0))); return 0; });
C(asin, 2) { rt.set_st0(asin(dbl_arg(rt, 0))); return 0; });
C(atan, 2) { rt.set_st0(atan(dbl_arg(rt, 0))); return 0; });
C(tan, 2) { rt.set_st0(tan(dbl_arg(rt, 0))); return 0; });
C(tanh, 2) { rt.set_st0(tanh(dbl_arg(rt, 0))); return 0; });
C(log10, 2) { rt.set_st0(log10(dbl_arg(rt, 0))); return 0; });
C(_hypot, 4) { rt.set_st0(hypot(dbl_arg(rt, 0), dbl_arg(rt, 2))); return 0; });

// ---- wide strings --------------------------------------------------------------------------------
static size_t wlen(const uint16_t* s) { size_t n = 0; while (s[n]) n++; return n; }
static int wcmp(const uint16_t* a, const uint16_t* b, size_t n = SIZE_MAX) { for (; n && (*a || *b); n--, a++, b++) if (*a != *b) return *a < *b ? -1 : 1; return 0; }
C(wcslen, 1) { return rt.arg(0) ? wlen(W(rt, rt.arg(0))) : 0; });
C(wcscmp, 2) { return wcmp(W(rt, rt.arg(0)), W(rt, rt.arg(1))); });
C(wcsncmp, 3) { return wcmp(W(rt, rt.arg(0)), W(rt, rt.arg(1)), rt.arg(2)); });
C(wcscoll, 2) { return wcmp(W(rt, rt.arg(0)), W(rt, rt.arg(1))); });
C(wcscpy, 2) { uint16_t* d = W(rt, rt.arg(0)); const uint16_t* s = W(rt, rt.arg(1)); memcpy(d, s, 2 * (wlen(s) + 1)); return rt.arg(0); });
C(wcscat, 2) { uint16_t* d = W(rt, rt.arg(0)); const uint16_t* s = W(rt, rt.arg(1)); memcpy(d + wlen(d), s, 2 * (wlen(s) + 1)); return rt.arg(0); });
C(wcsxfrm, 3) { const uint16_t* s = W(rt, rt.arg(1)); size_t l = wlen(s); if (rt.arg(0) && rt.arg(2) > l) memcpy(W(rt, rt.arg(0)), s, 2 * (l + 1)); return l; });
C(wcsstr, 2) {
  const uint16_t* h = W(rt, rt.arg(0)); const uint16_t* n = W(rt, rt.arg(1)); size_t nl = wlen(n), hl = wlen(h);
  if (!nl) return rt.arg(0);
  for (size_t i = 0; i + nl <= hl; i++) if (!memcmp(h + i, n, 2 * nl)) return rt.arg(0) + 2 * i;
  return 0;
});
C(wcstol, 3) {
  std::string s; const uint16_t* w = W(rt, rt.arg(0)); size_t i = 0;
  for (; w[i] && w[i] < 128; i++) s += char(w[i]);
  char* e; long long v = strtoll(s.c_str(), &e, (int)rt.arg(2));
  v = std::max<long long>(INT32_MIN, std::min<long long>(INT32_MAX, v));
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = rt.arg(0) + 2 * uint32_t(e - s.c_str());
  return uint32_t(int32_t(v));
});
C(towlower, 1) { return towlower(rt.arg(0)); });
C(towupper, 1) { return towupper(rt.arg(0)); });
C(iswctype, 2) {
  wint_t c = rt.arg(0); uint32_t m = rt.arg(1);
  bool r = false;
  if ((m & 1) && iswupper(c)) r = true;
  if ((m & 2) && iswlower(c)) r = true;
  if ((m & 4) && iswdigit(c)) r = true;
  if ((m & 8) && iswspace(c)) r = true;
  if ((m & 0x10) && iswpunct(c)) r = true;
  if ((m & 0x20) && iswcntrl(c)) r = true;
  if ((m & 0x40) && (c == ' ' || c == '\t')) r = true;
  if ((m & 0x80) && iswxdigit(c)) r = true;
  if ((m & 0x100) && iswalpha(c)) r = true;
  return r;
});

// ---- stdio ---------------------------------------------------------------------------------------
C(fopen, 2) { return do_fopen(rt, rt.str(rt.arg(0)), rt.str(rt.arg(1))); });
C(_wfopen, 2) { return do_fopen(rt, wstr(rt, rt.arg(0)), wstr(rt, rt.arg(1))); });
C(_fdopen, 2) { FILE* f = fdopen((int)rt.arg(0), rt.str(rt.arg(1)).c_str()); return f ? new_file(rt, f) : 0; });
C(fclose, 1) {
  uint32_t p = rt.arg(0); FILE* f = file_of(p);
  if (!f) return 0xffffffff;
  int r = (f == stdin || f == stdout || f == stderr) ? fflush(f) : fclose(f);
  if (p != g_iob && p != g_iob + 32 && p != g_iob + 64) { g_files.erase(p); rt.g.heap_free(p); }
  return r;
});
C(fflush, 1) { if (!rt.arg(0)) { fflush(nullptr); return 0; } FILE* f = file_of(rt.arg(0)); return f ? fflush(f) : 0xffffffff; });
C(setvbuf, 4) { return 0; });
C(fread, 4) { FILE* f = file_of(rt.arg(3)); if (!f || !rt.arg(1)) return 0; return fread(P(rt, rt.arg(0)), rt.arg(1), rt.arg(2), f); });
C(fwrite, 4) { FILE* f = file_of(rt.arg(3)); if (!f || !rt.arg(1)) return 0; return fwrite(P(rt, rt.arg(0)), rt.arg(1), rt.arg(2), f); });
C(fgetc, 1) { FILE* f = file_of(rt.arg(0)); return f ? (uint32_t)fgetc(f) : 0xffffffff; });
C(getc, 1) { FILE* f = file_of(rt.arg(0)); return f ? (uint32_t)getc(f) : 0xffffffff; });
C(ungetc, 2) { FILE* f = file_of(rt.arg(1)); return f ? (uint32_t)ungetc((int)rt.arg(0), f) : 0xffffffff; });
C(fgets, 3) { FILE* f = file_of(rt.arg(2)); if (!f) return 0; char* r = fgets(S(rt, rt.arg(0)), (int)rt.arg(1), f); return r ? rt.arg(0) : 0; });
C(fputc, 2) { FILE* f = file_of(rt.arg(1)); return f ? (uint32_t)fputc((int)rt.arg(0), f) : 0xffffffff; });
C(fputs, 2) { FILE* f = file_of(rt.arg(1)); return f ? (uint32_t)fputs(S(rt, rt.arg(0)), f) : 0xffffffff; });
C(fseek, 3) { FILE* f = file_of(rt.arg(0)); return f ? (uint32_t)fseek(f, (int32_t)rt.arg(1), (int)rt.arg(2)) : 0xffffffff; });
C(ftell, 1) { FILE* f = file_of(rt.arg(0)); return f ? (uint32_t)ftell(f) : 0xffffffff; });
C(rewind, 1) { if (FILE* f = file_of(rt.arg(0))) rewind(f); return 0; });
C(_fileno, 1) { FILE* f = file_of(rt.arg(0)); return f ? (uint32_t)fileno(f) : 0xffffffff; });
C(fprintf, 2) {
  FILE* f = file_of(rt.arg(0)); if (!f) return 0xffffffff;
  std::string s = format(rt, rt.str(rt.arg(1)), Args{rt, rt.cpu().esp() + 12});
  fwrite(s.data(), 1, s.size(), f); return s.size();
});
C(printf, 1) {
  std::string s = format(rt, rt.str(rt.arg(0)), Args{rt, rt.cpu().esp() + 8});
  fwrite(s.data(), 1, s.size(), stdout); return s.size();
});
C(vfprintf, 3) {
  FILE* f = file_of(rt.arg(0)); if (!f) return 0xffffffff;
  std::string s = format(rt, rt.str(rt.arg(1)), Args{rt, rt.arg(2)});
  fwrite(s.data(), 1, s.size(), f); return s.size();
});

// ---- low-level fds / files -----------------------------------------------------------------------
C(_open, 3) { return (uint32_t)do_open(rt, rt.str(rt.arg(0)), (int)rt.arg(1)); });
C(_wopen, 3) { return (uint32_t)do_open(rt, wstr(rt, rt.arg(0)), (int)rt.arg(1)); });
C(_close, 1) { int fd = (int)rt.arg(0); return fd > 2 ? (uint32_t)close(fd) : 0; });
C(_read, 3) { ssize_t n = read((int)rt.arg(0), P(rt, rt.arg(1)), rt.arg(2)); if (n < 0) set_errno(rt, errno); return (uint32_t)n; });
C(_write, 3) { ssize_t n = write((int)rt.arg(0), P(rt, rt.arg(1)), rt.arg(2)); if (n < 0) set_errno(rt, errno); return (uint32_t)n; });
C(_lseek, 3) { return (uint32_t)lseek((int)rt.arg(0), (int32_t)rt.arg(1), (int)rt.arg(2)); });
C(_lseeki64, 4) { off_t r = lseek((int)rt.arg(0), (off_t)(int64_t)u64_arg(rt, 1), (int)rt.arg(3)); ret64(rt, r); return uint32_t(r); });
C(_telli64, 1) { off_t r = lseek((int)rt.arg(0), 0, SEEK_CUR); ret64(rt, r); return uint32_t(r); });
C(_isatty, 1) { return isatty((int)rt.arg(0)); });
C(_get_osfhandle, 1) {
  int fd = dup((int)rt.arg(0)); if (fd < 0) return 0xffffffff;
  KObj o; o.type = KObj::File; o.fd = fd; return w32().new_handle(o);
});
C(_unlink, 1) {
  std::string h = rt.vfs.resolve_write(rt.str(rt.arg(0)), false);
  if (unlink(h.c_str()) == 0) return 0;
  set_errno(rt, ENOENT); return 0xffffffff;
});
C(rename, 2) {
  std::string src = rt.vfs.resolve_write(rt.str(rt.arg(0)), true), dst = rt.vfs.resolve_write(rt.str(rt.arg(1)), false);
  if (rename(src.c_str(), dst.c_str()) == 0) return 0;
  set_errno(rt, errno); return 0xffffffff;
});
C(_stat, 2) { struct stat st; if (!stat_guest(rt, rt.str(rt.arg(0)), st)) return 0xffffffff; fill_stat32(rt, rt.arg(1), st); return 0; });
C(_wstat64, 2) { struct stat st; if (!stat_guest(rt, wstr(rt, rt.arg(0)), st)) return 0xffffffff; fill_stat64(rt, rt.arg(1), st); return 0; });
C(_fstat64, 2) { struct stat st; if (fstat((int)rt.arg(0), &st) != 0) { set_errno(rt, errno); return 0xffffffff; } fill_stat64(rt, rt.arg(1), st); return 0; });
C(_wmkdir, 1) {
  std::string h = rt.vfs.resolve_write(wstr(rt, rt.arg(0)) + "/x", false);
  h.resize(h.size() - 2);
  if (mkdir(h.c_str(), 0755) == 0) return 0;
  set_errno(rt, errno); return 0xffffffff;
});
C(_wchmod, 2) { return rt.vfs.resolve_read(wstr(rt, rt.arg(0))).empty() ? 0xffffffff : 0; });
C(_wutime, 2) { return 0; });
C(_wchdir, 1) { rt.vfs.cwd = abs_path(rt, wstr(rt, rt.arg(0))); return 0; });
C(_wgetcwd, 2) {
  uint32_t buf = rt.arg(0), n = rt.arg(1);
  const std::string& c = rt.vfs.cwd;
  if (!buf) { n = std::max<uint32_t>(n, c.size() + 1); buf = rt.g.heap_alloc(2 * n); }
  else if (n <= c.size()) { set_errno(rt, ERANGE); return 0; }
  put_w(rt, buf, n, c); return buf;
});
C(_wfullpath, 3) {
  std::string full = abs_path(rt, wstr(rt, rt.arg(1)));
  for (char& ch : full) if (ch == '/') ch = '\\';
  uint32_t buf = rt.arg(0), n = rt.arg(2);
  if (!buf) { n = std::max<uint32_t>(n, full.size() + 1); buf = rt.g.heap_alloc(2 * n); }
  else if (n <= full.size()) return 0;
  put_w(rt, buf, n, full); return buf;
});
C(_wfindfirst, 2) { int h = do_findfirst(rt, wstr(rt, rt.arg(0))); if (h < 0) return 0xffffffff; fill_find(rt, h, rt.arg(1)); return (uint32_t)h; });
C(_wfindnext, 2) { return fill_find(rt, (int)rt.arg(0), rt.arg(1)) ? 0 : 0xffffffff; });
C(_findclose, 1) { g_finds.erase((int)rt.arg(0)); return 0; });

// ---- time ----------------------------------------------------------------------------------------
C(time, 1) { uint32_t t = (uint32_t)::time(nullptr); if (rt.arg(0)) rt.g.at<uint32_t>(rt.arg(0)) = t; return t; });
C(_tzset, 0) { return 0; });
C(localtime, 1) { time_t t = (int32_t)rt.g.at<uint32_t>(rt.arg(0)); struct tm tm; if (!localtime_r(&t, &tm)) return 0; write_tm(rt, tm_buf(rt), tm); return tm_buf(rt); });
C(gmtime, 1) { time_t t = (int32_t)rt.g.at<uint32_t>(rt.arg(0)); struct tm tm; if (!gmtime_r(&t, &tm)) return 0; write_tm(rt, tm_buf(rt), tm); return tm_buf(rt); });
C(mktime, 1) { struct tm tm; read_tm(rt, rt.arg(0), tm); time_t t = mktime(&tm); write_tm(rt, rt.arg(0), tm); return (uint32_t)t; });
C(_mkgmtime32, 1) { struct tm tm; read_tm(rt, rt.arg(0), tm); time_t t = timegm(&tm); write_tm(rt, rt.arg(0), tm); return (uint32_t)t; });

// secure / 64-bit time variants used by newer MinGW libstdc++ and libfpv
C(_localtime32_s, 2) { time_t t = (int32_t)rt.g.at<uint32_t>(rt.arg(1)); struct tm tm; localtime_r(&t, &tm); write_tm(rt, rt.arg(0), tm); return 0; });
C(_gmtime32_s, 2) { time_t t = (int32_t)rt.g.at<uint32_t>(rt.arg(1)); struct tm tm; gmtime_r(&t, &tm); write_tm(rt, rt.arg(0), tm); return 0; });
C(_localtime64_s, 2) { time_t t = (time_t)rt.g.at<int64_t>(rt.arg(1)); struct tm tm; localtime_r(&t, &tm); write_tm(rt, rt.arg(0), tm); return 0; });
C(_gmtime64_s, 2) { time_t t = (time_t)rt.g.at<int64_t>(rt.arg(1)); struct tm tm; gmtime_r(&t, &tm); write_tm(rt, rt.arg(0), tm); return 0; });
C(_localtime64, 1) { time_t t = (time_t)rt.g.at<int64_t>(rt.arg(0)); struct tm tm; localtime_r(&t, &tm); write_tm(rt, tm_buf(rt), tm); return tm_buf(rt); });
C(_gmtime64, 1) { time_t t = (time_t)rt.g.at<int64_t>(rt.arg(0)); struct tm tm; gmtime_r(&t, &tm); write_tm(rt, tm_buf(rt), tm); return tm_buf(rt); });
C(_time64, 1) { int64_t t = ::time(nullptr); if (rt.arg(0)) rt.g.at<int64_t>(rt.arg(0)) = t; ret64(rt, t); return uint32_t(t); });
C(_mktime64, 1) { struct tm tm; read_tm(rt, rt.arg(0), tm); int64_t t = mktime(&tm); write_tm(rt, rt.arg(0), tm); ret64(rt, t); return uint32_t(t); });
C(_mkgmtime64, 1) { struct tm tm; read_tm(rt, rt.arg(0), tm); int64_t t = timegm(&tm); write_tm(rt, rt.arg(0), tm); ret64(rt, t); return uint32_t(t); });
C(strftime, 4) {
  struct tm tm; read_tm(rt, rt.arg(3), tm);
  return (uint32_t)strftime(S(rt, rt.arg(0)), rt.arg(1), S(rt, rt.arg(2)), &tm);
});
C(wcsftime, 4) {
  struct tm tm; read_tm(rt, rt.arg(3), tm);
  char buf[1024]; size_t n = strftime(buf, sizeof buf, wstr(rt, rt.arg(2)).c_str(), &tm);
  if (!n || n + 1 > rt.arg(1)) return 0;
  return put_w(rt, rt.arg(0), rt.arg(1), std::string(buf, n));
});


// ---- kernel32 odds and ends imported by MinGW-built mods -------------------------------------------
#define K(name, n) API("kernel32", name, n)
K(DuplicateHandle, 7) {
  uint32_t src = rt.arg(1), out = rt.arg(3);
  if (src == 0xfffffffe) {   // pseudo handle of the calling thread: give it a real handle to its Thread
    KObj o; o.type = KObj::ThreadObj; o.thread = rt.cur;
    if (out) rt.g.at<uint32_t>(out) = w32().new_handle(o);
    return 1;
  }
  if (!w32().get(src)) { set_err(rt, 6); return 0; }
  if (out) rt.g.at<uint32_t>(out) = src;   // handles are not reference counted: the duplicate is the same object
  return 1;
});
K(TryEnterCriticalSection, 1) {
  uint32_t p = rt.arg(0), me = rt.cur->id; uint32_t& owner = rt.g.at<uint32_t>(p + 12);
  if (owner == 0 || owner == me) { owner = me; rt.g.at<int32_t>(p + 8)++; return 1; }
  return 0;
});
K(GetProcessAffinityMask, 3) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 0xff; if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = 0xff; return 1; });
K(GetThreadContext, 2) { set_err(rt, 5); return 0; });
K(SetThreadContext, 2) { set_err(rt, 5); return 0; });
K(OpenProcess, 3) { set_err(rt, 5); return 0; });
K(CompareFileTime, 2) {
  uint64_t a, b; memcpy(&a, P(rt, rt.arg(0)), 8); memcpy(&b, P(rt, rt.arg(1)), 8);
  return a < b ? 0xffffffffu : a > b ? 1u : 0u;
});
K(GetFileAttributesExA, 3) {
  std::string n = rt.str(rt.arg(0)); uint32_t out = rt.arg(2);
  std::string host = rt.vfs.resolve_read(n); bool dir = rt.vfs.is_dir(n);
  if (!dir && host.empty()) { set_err(rt, 2); return 0; }
  struct stat st{}; if (!host.empty()) stat(host.c_str(), &st);
  memset(P(rt, out), 0, 36);
  rt.g.at<uint32_t>(out) = dir ? 0x10 : 0x80;
  uint64_t ft = (uint64_t(st.st_mtime) + 11644473600ull) * 10000000ull;
  for (int i = 0; i < 3; i++) memcpy(P(rt, out + 4 + 8 * i), &ft, 8);
  rt.g.at<uint32_t>(out + 28) = uint64_t(st.st_size) >> 32; rt.g.at<uint32_t>(out + 32) = uint32_t(st.st_size);
  return 1;
});
K(GetHandleInformation, 2) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 0; return 1; });
K(SetHandleInformation, 3) { return 1; });
K(FormatMessageW, 7) {
  std::string m = "Error " + std::to_string(rt.arg(2)); uint32_t cap = rt.arg(5);
  if (rt.arg(0) & 0x100) { uint32_t b = rt.g.heap_alloc(2 * (m.size() + 1)); put_w(rt, b, m.size() + 1, m); rt.g.at<uint32_t>(rt.arg(4)) = b; return m.size(); }
  return put_w(rt, rt.arg(4), cap, m);
});
K(GetCurrentDirectoryW, 2) {
  const std::string& c = rt.vfs.cwd; uint32_t n = rt.arg(0);
  if (n <= c.size()) return c.size() + 1;
  put_w(rt, rt.arg(1), n, c); return c.size();
});
K(GetFullPathNameW, 4) {
  std::string full = abs_path(rt, wstr(rt, rt.arg(0)));
  for (char& ch : full) if (ch == '/') ch = '\\';
  uint32_t n = rt.arg(1);
  if (n <= full.size()) return full.size() + 1;
  put_w(rt, rt.arg(2), n, full);
  if (rt.arg(3)) { size_t sl = full.find_last_of('\\'); rt.g.at<uint32_t>(rt.arg(3)) = rt.arg(2) + 2 * uint32_t(sl + 1); }
  return full.size();
});
K(GetTempPathW, 2) { std::string t = std::string(Vfs::kRoot) + "\\Temp\\"; if (rt.arg(0) <= t.size()) return t.size() + 1; put_w(rt, rt.arg(1), rt.arg(0), t); return t.size(); });
K(GetEnvironmentVariableA, 3) { set_err(rt, 203); return 0; });
K(GetEnvironmentVariableW, 3) { set_err(rt, 203); return 0; });
K(GetDiskFreeSpaceExW, 4) {
  uint64_t free_b = 64ull << 30, total = 256ull << 30;
  if (rt.arg(1)) memcpy(P(rt, rt.arg(1)), &free_b, 8);
  if (rt.arg(2)) memcpy(P(rt, rt.arg(2)), &total, 8);
  if (rt.arg(3)) memcpy(P(rt, rt.arg(3)), &free_b, 8);
  return 1;
});
K(GetVolumeInformationW, 8) {
  if (rt.arg(1)) put_w(rt, rt.arg(1), rt.arg(2), "GTA");
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0x1234abcd;
  if (rt.arg(4)) rt.g.at<uint32_t>(rt.arg(4)) = 255;
  if (rt.arg(5)) rt.g.at<uint32_t>(rt.arg(5)) = 0x3f;
  if (rt.arg(6)) put_w(rt, rt.arg(6), rt.arg(7), "NTFS");
  return 1;
});
K(GetLogicalDrives, 0) { return 4; });
K(FindFirstVolumeW, 2) { set_err(rt, 18); return 0xffffffff; });
K(FindNextVolumeW, 3) { set_err(rt, 18); return 0; });
K(FindVolumeClose, 1) { return 1; });
K(IsWow64Process, 2) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 0; return 1; });
K(MulDiv, 3) { int64_t d = (int32_t)rt.arg(2); if (!d) return 0xffffffff; int64_t v = int64_t((int32_t)rt.arg(0)) * (int32_t)rt.arg(1); v = (v + (d < 0 ? -d : d) / 2 * ((v < 0) == (d < 0) ? 1 : -1)) / d; return (uint32_t)(int32_t)v; });
K(GetProcessTimes, 5) { for (int i = 1; i < 5; i++) if (rt.arg(i)) memset(P(rt, rt.arg(i)), 0, 8); return 1; });
K(GetThreadTimes, 5) { for (int i = 1; i < 5; i++) if (rt.arg(i)) memset(P(rt, rt.arg(i)), 0, 8); return 1; });
K(GetSystemTimeAdjustment, 3) { if (rt.arg(0)) rt.g.at<uint32_t>(rt.arg(0)) = 0; if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 156250; if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = 1; return 1; });
K(SetSystemTime, 1) { set_err(rt, 5); return 0; });
K(SetThreadExecutionState, 1) { return 0x80000000u; });
K(GlobalSize, 1) { return rt.g.heap_size(rt.arg(0)); });
K(AttachConsole, 1) { set_err(rt, 5); return 0; });
K(CancelIo, 1) { return 1; });
K(GenerateConsoleCtrlEvent, 2) { return 0; });
K(GetExitCodeProcess, 2) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 259; return 1; });
K(CreateProcessW, 10) { set_err(rt, 5); return 0; });
K(CreatePipe, 4) { set_err(rt, 5); return 0; });
K(SetNamedPipeHandleState, 4) { return 1; });
K(CopyFileExW, 6) {
  std::string src = wstr(rt, rt.arg(0)), dst = wstr(rt, rt.arg(1));
  std::string h = rt.vfs.resolve_read(src); if (h.empty()) { set_err(rt, 2); return 0; }
  std::string o = rt.vfs.resolve_write(dst, false);
  FILE* in = fopen(h.c_str(), "rb"); FILE* out = fopen(o.c_str(), "wb");
  if (!in || !out) { if (in) fclose(in); if (out) fclose(out); set_err(rt, 5); return 0; }
  char buf[1 << 16]; size_t n; while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
  fclose(in); fclose(out); return 1;
});


// ---- winsock extras (the rest lives in ws2_32.cpp) ---------------------------------------------------
#define WS(name, n) API("ws2_32", name, n)
static uint32_t g_proto[2];
WS(getprotobyname, 1) {   // struct protoent {char* name; char** aliases; short proto;}
  std::string n = rt.str(rt.arg(0));
  int proto = n == "tcp" ? 6 : n == "udp" ? 17 : n == "icmp" ? 1 : -1;
  if (proto < 0) { set_err(rt, 11004); return 0; }
  uint32_t e = rt.g.heap_alloc(16);
  rt.g.at<uint32_t>(e) = guest_str(rt, n); rt.g.at<uint32_t>(e + 4) = rt.g.heap_alloc(4); rt.g.at<int16_t>(e + 8) = (int16_t)proto;
  (void)g_proto;
  return e;
});
WS(getnameinfo, 7) { return 11001; });   // EAI-style failure: callers fall back to the numeric address
WS(WSAIoctl, 9) { if (rt.arg(6)) rt.g.at<uint32_t>(rt.arg(6)) = 0; return 0; });   // SIO_UDP_CONNRESET etc.: accepted and ignored
WS(WSAStringToAddressW, 5) { return 0xffffffffu; });
WS(WSAAddressToStringW, 5) {
  uint32_t sa = rt.arg(0), out = rt.arg(3), lenp = rt.arg(4);
  if (!sa || !out || !lenp) return 0xffffffffu;
  uint8_t* a = P(rt, sa);
  char b[64]; snprintf(b, sizeof b, "%u.%u.%u.%u", a[4], a[5], a[6], a[7]);
  std::string str = b; uint16_t port = uint16_t(a[2] << 8 | a[3]); if (port) str += ":" + std::to_string(port);
  if (rt.g.at<uint32_t>(lenp) < str.size() + 1) { rt.g.at<uint32_t>(lenp) = str.size() + 1; return 0xffffffffu; }
  put_w(rt, out, str.size() + 1, str); rt.g.at<uint32_t>(lenp) = str.size() + 1;
  return 0;
});
WS(WSAPoll, 3) {   // WSAPOLLFD {SOCKET fd; short events; short revents}
  uint32_t fds = rt.arg(0), n = rt.arg(1); int32_t timeout = (int32_t)rt.arg(2);
  auto scan = [&rt, fds, n]() {
    std::vector<pollfd> p(n);
    for (uint32_t i = 0; i < n; i++) {
      uint16_t ev = rt.g.at<uint16_t>(fds + 8 * i + 4); short he = 0;
      if (ev & 0x300) he |= POLLIN; if (ev & 0x10) he |= POLLOUT;
      p[i] = {(int)rt.g.at<uint32_t>(fds + 8 * i), he, 0};
    }
    if (poll(p.data(), n, 0) < 0) return -1;
    int cnt = 0;
    for (uint32_t i = 0; i < n; i++) {
      uint16_t r = 0;
      if (p[i].revents & POLLIN) r |= 0x100; if (p[i].revents & POLLOUT) r |= 0x10;
      if (p[i].revents & POLLERR) r |= 1; if (p[i].revents & POLLHUP) r |= 2; if (p[i].revents & POLLNVAL) r |= 4;
      rt.g.at<uint16_t>(fds + 8 * i + 6) = r; if (r) cnt++;
    }
    return cnt;
  };
  int c = scan();
  if (rt.cur->timed_out) { rt.cur->timed_out = false; return (uint32_t)c; }
  if (c != 0 || timeout == 0) return (uint32_t)c;
  // the handler re-runs when the wait ends, so the predicate must not point into this frame
  rt.block_until([&rt, fds, n] {
    for (uint32_t i = 0; i < n; i++) {
      uint16_t ev = rt.g.at<uint16_t>(fds + 8 * i + 4); pollfd p{(int)rt.g.at<uint32_t>(fds + 8 * i), short((ev & 0x300 ? POLLIN : 0) | (ev & 0x10 ? POLLOUT : 0)), 0};
      if (poll(&p, 1, 0) > 0) return true;
    }
    return false;
  }, timeout < 0 ? -1 : timeout);
  return 0;
});

}  // namespace gta
