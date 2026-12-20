#include <sys/ucontext.h>
#include <signal.h>
#include "log.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>

extern char** environ;

namespace gta {
void platform_restore_hotkeys();
uint64_t g_crash_pc = 0;
uint32_t g_crash_regs[8] = {};
bool g_crash_has_regs = false;
uint64_t g_crash_addr = 0;
bool (*g_fault_filter)(uint64_t) = nullptr;
void (*g_crash_hook)() = nullptr;
namespace {
std::string g_dir, g_path, g_home;
int g_log_fd = -1, g_orig_err = -1;
const int kKeep = 3;

std::string sysctl_str(const char* name) {
  char buf[256]; size_t n = sizeof buf;
  if (sysctlbyname(name, buf, &n, nullptr, 0)) return "?";
  return buf;
}

std::mutex g_ring_mu;
std::deque<LogLine> g_ring;
uint64_t g_ring_seq = 0;
std::string g_partial;

void ring_feed(const std::string& s) {
  std::lock_guard<std::mutex> lk(g_ring_mu);
  for (char c : s) {
    if (c == '\n') { g_ring.push_back({++g_ring_seq, std::move(g_partial)}); g_partial.clear(); if (g_ring.size() > 50000) g_ring.pop_front(); }
    else if (g_partial.size() < 4000) g_partial += c;
  }
}

void write_all(int fd, const char* p, size_t n) {
  while (n) { ssize_t w = write(fd, p, n); if (w <= 0) return; p += w; n -= (size_t)w; }
}

// Replaces the user's home directory with ~ so logs are safe to paste into a public issue.
std::string redact(const char* p, size_t n) {
  std::string s(p, n);
  if (g_home.size() < 2) return s;
  for (size_t at = 0; (at = s.find(g_home, at)) != std::string::npos;) { s.replace(at, g_home.size(), "~"); at += 1; }
  return s;
}

void crash_handler(int sig, siginfo_t* si, void* uc) {
  static volatile int depth = 0;
  if (!depth && g_fault_filter && uc && g_fault_filter((uint64_t)((ucontext_t*)uc)->uc_mcontext->__ss.__pc)) return;
  if (depth++) {   // a fault inside the crash report itself: macOS would leave the process hung (not responding) with no log; end it with what we have
    static const char m[] = "\n=== second fault while writing the crash report; giving up ===\n";
    write_all(g_log_fd, m, sizeof m - 1); fsync(g_log_fd); _exit(139);
  }
  platform_restore_hotkeys();
  usleep(100000);   // let the tee thread drain the pipe
  char head[160];
  int n = snprintf(head, sizeof head, "\n=== CRASH: host signal %d (%s) ===\n", sig, sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGABRT ? "SIGABRT" : sig == SIGILL ? "SIGILL" : "signal");
  write_all(g_log_fd, head, (size_t)n);
  {
    char fa[160];
    uint64_t pc = uc ? (uint64_t)((ucontext_t*)uc)->uc_mcontext->__ss.__pc : 0;
    int m = snprintf(fa, sizeof fa, "fault addr=%p host pc=0x%llx\n", si ? si->si_addr : nullptr, (unsigned long long)pc);
    write_all(g_log_fd, fa, (size_t)m);
    g_crash_pc = pc;
    g_crash_addr = si ? (uint64_t)si->si_addr : 0;
    if (uc) {   // the JIT keeps guest eax,ecx,edx,ebx,esp,ebp,esi,edi in host w19..w26
      auto& r = ((ucontext_t*)uc)->uc_mcontext->__ss.__x;
      for (int i = 0; i < 8; i++) g_crash_regs[i] = (uint32_t)r[19 + i];
      g_crash_has_regs = true;
      char gr[200]; int k = snprintf(gr, sizeof gr, "jit guest regs at fault: eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
        (unsigned)r[19], (unsigned)r[20], (unsigned)r[21], (unsigned)r[22], (unsigned)r[23], (unsigned)r[24], (unsigned)r[25], (unsigned)r[26]);
      write_all(g_log_fd, gr, (size_t)k);
    }
  }
  if (g_crash_hook) { void (*h)() = g_crash_hook; g_crash_hook = nullptr; h(); }
  void* bt[64];
  int cnt = backtrace(bt, 64);
  backtrace_symbols_fd(bt, cnt, g_log_fd);
  fsync(g_log_fd);
  signal(sig, SIG_DFL);
  raise(sig);
}

void header() {
  time_t t = time(nullptr);
  char ts[64]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
  char mem[32]; uint64_t m = 0; size_t sz = sizeof m; sysctlbyname("hw.memsize", &m, &sz, nullptr, 0);
  snprintf(mem, sizeof mem, "%llu GB", (unsigned long long)(m >> 30));
  fprintf(stderr, "=== Saif Runtime %s | %s ===\nmacOS %s | %s | %s | %s\n", SAIF_VERSION, ts, sysctl_str("kern.osproductversion").c_str(), sysctl_str("machdep.cpu.brand_string").c_str(), sysctl_str("hw.model").c_str(), mem);
  for (char** e = environ; e && *e; e++)
    if (!strncmp(*e, "GTA_", 4) || !strncmp(*e, "SAIF_", 5)) fprintf(stderr, "env %s\n", *e);
  fflush(stderr);
}
}  // namespace

std::string log_path() { return g_path; }
uint64_t log_ring_last_seq() { std::lock_guard<std::mutex> lk(g_ring_mu); return g_ring_seq; }
std::vector<LogLine> log_ring_read(uint64_t after) {
  std::lock_guard<std::mutex> lk(g_ring_mu);
  std::vector<LogLine> v;
  for (auto& l : g_ring) if (l.seq > after) v.push_back(l);
  return v;
}
std::string log_dir() { return g_dir; }

void log_note(const char* line) { fprintf(stderr, "%s\n", line); }

void log_game_info(const std::string& game_dir) {
  std::string exe;
  if (DIR* d = opendir(game_dir.c_str())) {
    while (dirent* e = readdir(d)) if (!strcasecmp(e->d_name, "gta_sa.exe")) { exe = game_dir + "/" + e->d_name; break; }
    closedir(d);
  }
  FILE* f = exe.empty() ? nullptr : fopen(exe.c_str(), "rb");
  if (!f) { fprintf(stderr, "game: %s | gta_sa.exe not found\n", redact(game_dir.data(), game_dir.size()).c_str()); return; }
  CC_SHA256_CTX c; CC_SHA256_Init(&c);
  unsigned char buf[65536]; size_t n, total = 0;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) { CC_SHA256_Update(&c, buf, (CC_LONG)n); total += n; }
  fclose(f);
  unsigned char h[CC_SHA256_DIGEST_LENGTH]; CC_SHA256_Final(h, &c);
  char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
  bool known = total == 14383616 && !strncmp(hex, "a559aa77", 8)   /* v1.0 US, the build everything was developed against */;
  fprintf(stderr, "game: %s | gta_sa.exe %zu bytes sha256 %s (%s)\n", redact(game_dir.data(), game_dir.size()).c_str(), total, hex, known ? "tested v1.0 US build" : "NOT the tested v1.0 US build");
  fflush(stderr);
}

void log_start(const std::string& support_dir) {
  g_home = getenv("HOME") ? getenv("HOME") : "";
  g_dir = support_dir + "/logs";
  g_path = g_dir + "/saif-runtime-log.txt";
  mkdir(support_dir.c_str(), 0755);
  mkdir(g_dir.c_str(), 0755);
  auto name = [&](int i) { return i ? g_dir + "/saif-runtime-log." + std::to_string(i) + ".txt" : g_path; };
  for (int i = kKeep - 1; i > 0; i--) rename(name(i - 1).c_str(), name(i).c_str());
  g_log_fd = open(g_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (g_log_fd < 0) return;
  int pfd[2];
  if (pipe(pfd)) return;
  g_orig_err = dup(2);
  bool echo = isatty(g_orig_err);   // packaged app: stderr goes nowhere, dev runs keep their terminal output
  dup2(pfd[1], 2);
  dup2(pfd[1], 1);
  setvbuf(stdout, nullptr, _IOLBF, 0);
  std::thread([rfd = pfd[0], echo] {
    char buf[8192];
    for (;;) {
      ssize_t n = read(rfd, buf, sizeof buf);
      if (n <= 0) return;
      std::string s = redact(buf, (size_t)n);
      write_all(g_log_fd, s.data(), s.size());
      ring_feed(s);
      if (echo) write_all(g_orig_err, buf, (size_t)n);
    }
  }).detach();
  for (int s : {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE}) { struct sigaction sa = {}; sa.sa_sigaction = crash_handler; sa.sa_flags = SA_SIGINFO | SA_NODEFER; sigaction(s, &sa, nullptr); }
  header();
  atexit([] { fprintf(stderr, "=== clean exit ===\n"); fflush(stderr); usleep(50000); });
}
}  // namespace gta
