#include <mach/mach_time.h>
#include <time.h>

#include <algorithm>
#include <map>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "devserver.h"
#include "guest.h"
#include "jit.h"

namespace gta {

static constexpr uint32_t kTebArea = 0x7ff00000, kPeb = 0x7ff00000, kTebStride = 0x4000;
static constexpr uint32_t kThreadExitThunk = 0x7f0ffff0;

static std::string lower(std::string s) { for (auto& c : s) c = tolower((unsigned char)c); return s; }

// clock_gettime(CLOCK_MONOTONIC) costs ~10x mach_absolute_time on macOS and the game polls the clock constantly (timeGetTime/QPC).
uint64_t host_mono_ns() {
  static const mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return t; }();
  return mach_absolute_time() * tb.numer / tb.denom;
}
uint64_t Runtime::now_ms() { return host_mono_ns() / 1000000; }
static uint64_t prof_guest_ns[6], prof_last = 0;   // GTA_PROF
static std::map<std::string, uint64_t> prof_api, prof_calls;
static std::map<uint32_t, uint64_t> prof_callers;

Runtime::Runtime(const std::string& gd, const std::string& sd) : game_dir(gd), save_dir(sd), vfs(gd, sd) {}

uint32_t Runtime::make_thunk(const std::string& dll, const std::string& name) {
  std::string d = lower(dll);
  if (d.size() > 4 && d.substr(d.size() - 4) == ".dll") d.resize(d.size() - 4);
  std::string key = d + "!" + name;
  for (auto& [a, def] : thunks)
    if (def.name == key) return a;
  uint32_t a = thunk_next;
  thunk_next += 16;
  if (thunk_next >= kThunkBase + kThunkSize - 0x100) { fprintf(stderr, "out of thunks\n"); exit(1); }
  ApiDef def;
  auto it = api_table().find(key);
  if (it != api_table().end()) def = it->second;
  else def.name = key;
  def.name = key;
  thunks[a] = def;
  g.at<uint8_t>(a) = 0xc3;
  return a;
}

static bool hook_mem_invalid(uc_engine*, uc_mem_type type, uint64_t addr, int size, int64_t, void*) {
  fprintf(stderr, "[mem] invalid access type=%d addr=0x%llx size=%d\n", type, (unsigned long long)addr, size);
  return false;
}

void tls_init_thread(Runtime&, uint32_t teb);   // dll_loader.cpp

Thread* Runtime::new_thread(uint32_t entry, uint32_t param, uint32_t stack_size, bool suspended) {
  auto t = std::make_unique<Thread>();
  t->id = 1000 + threads.size() * 4;
  t->handle = 0;  // assigned by win32 layer
  t->teb = kTebArea + 0x10000 + threads.size() * kTebStride;
  t->cpu = std::make_unique<Cpu>(g);
  jit->attach(t->cpu->ctx, t->teb);
  uint32_t stack = g.virtual_alloc(0, stack_size);
  uint32_t top = stack + stack_size;
  g.at<uint32_t>(t->teb + 0x00) = 0xffffffff;
  g.at<uint32_t>(t->teb + 0x04) = top;
  g.at<uint32_t>(t->teb + 0x08) = stack;
  g.at<uint32_t>(t->teb + 0x18) = t->teb;
  g.at<uint32_t>(t->teb + 0x20) = 4;
  g.at<uint32_t>(t->teb + 0x24) = t->id;
  tls_init_thread(*this, t->teb);
  g.at<uint32_t>(t->teb + 0x30) = kPeb;
  // FS segment -> TEB via a one-entry GDT stored in the TEB page (index 1, selector 0x8)
  uint32_t gdt = t->teb + 0x1000;
  uint64_t desc = 0xfffull | (uint64_t(t->teb & 0xffffff) << 16) | (0x93ull << 40) | (0x4ull << 52) | (uint64_t(t->teb >> 24) << 56);
  g.at<uint64_t>(gdt + 8) = desc;
  uc_x86_mmr mmr{0, gdt, 31, 0};
  uc_reg_write(t->cpu->uc, UC_X86_REG_GDTR, &mmr);
  g.at<uint64_t>(gdt + 16) = 0x00cf9b000000ffffull;  // flat 32-bit code
  g.at<uint64_t>(gdt + 24) = 0x00cf93000000ffffull;  // flat 32-bit data
  t->cpu->set_reg(UC_X86_REG_CR0, 0x1);              // protected mode so segment loads go through the GDT
  t->cpu->set_reg(UC_X86_REG_CS, 0x10);
  for (int r : {UC_X86_REG_SS, UC_X86_REG_DS, UC_X86_REG_ES}) t->cpu->set_reg(r, 0x18);
  t->cpu->set_reg(UC_X86_REG_FS, 0x8);
  uint32_t sp = top - 16;
  sp -= 4; g.at<uint32_t>(sp) = param;
  sp -= 4; g.at<uint32_t>(sp) = kThreadExitThunk;
  t->cpu->set_reg(UC_X86_REG_ESP, sp);
  t->cpu->set_reg(UC_X86_REG_EIP, entry);
  uc_hook hm;
  uc_hook_add(t->cpu->uc, &hm, UC_HOOK_MEM_INVALID, (void*)hook_mem_invalid, this, 1, 0);
  t->suspended = suspended;
  threads.push_back(std::move(t));
  return threads.back().get();
}

void apply_guest_patches(Runtime&);   // patches.cpp
bool samp_enabled();                  // samp.cpp
bool samp_setup(Runtime&, std::string& err);
bool mods_setup(Runtime&, std::string& err);    // mods.cpp
void guest_dlls_prestart(Runtime&, Thread& main);   // dll_loader.cpp
void samp_tick(Runtime&);                           // samp.cpp

bool Runtime::boot(std::string& err) {
  if (!pe.load(game_dir + "/gta_sa.exe", err)) return false;
  g.map(pe.image_base, pe.size_of_image);
  g.map(kThunkBase, kThunkSize);
  g.map(kTebArea, 0x100000);
  g.map(0x10000000, 0x20000000);  // heap
  g.map(0x30000000, 0x40000000);  // VirtualAlloc + thread stacks
  pe.map_into(g.ptr(pe.image_base));
  apply_guest_patches(*this);

  // PEB: ImageBaseAddress, ProcessHeap, OS version (Windows XP SP2: 5.1 build 2600)
  g.at<uint32_t>(kPeb + 0x08) = pe.image_base;
  g.at<uint32_t>(kPeb + 0x18) = 0x10000000;
  g.at<uint32_t>(kPeb + 0xa4) = 5; g.at<uint32_t>(kPeb + 0xa8) = 1;
  g.at<uint16_t>(kPeb + 0xac) = 2600; g.at<uint32_t>(kPeb + 0xb0) = 2;

  g.at<uint8_t>(kThreadExitThunk) = 0xc3;
  thunks[kThreadExitThunk] = ApiDef{"internal!ThreadExit", 0, [](Runtime& rt) -> uint32_t {
    rt.cur->exit_code = rt.cpu().reg(UC_X86_REG_EAX);
    rt.cur->state = Thread::Done;
    rt.yield();
    return 0;
  }};

  for (auto& im : pe.imports) {
    std::string name = im.name.empty() ? "#" + std::to_string(im.ordinal) : im.name;
    g.at<uint32_t>(im.iat_va) = make_thunk(im.dll, name);
  }
  if (samp_enabled() && !samp_setup(*this, err)) return false;
  if (!mods_setup(*this, err)) return false;
  new_thread(pe.image_base + pe.entry_rva, 0, 0x100000, false);
  guest_dlls_prestart(*this, *threads[0]);
  start_ms = now_ms();
  return true;
}

void Runtime::tail_call(uint32_t fn, std::initializer_list<uint32_t> args) {
  Cpu& c = cpu();
  uint32_t esp = c.esp(), ret = g.at<uint32_t>(esp);
  uint32_t sp = esp + 4 + cur_nargs_ * 4;
  std::vector<uint32_t> a(args);
  for (size_t i = a.size(); i-- > 0;) { sp -= 4; g.at<uint32_t>(sp) = a[i]; }
  sp -= 4; g.at<uint32_t>(sp) = ret;
  c.set_reg(UC_X86_REG_ESP, sp);
  c.set_reg(UC_X86_REG_EIP, fn);
  retry_ = true;
}

uint32_t Runtime::call_guest(uint32_t fn, std::initializer_list<uint32_t> args) {
  if (!helper_) helper_ = new_thread(0, 0, 0x40000, true);
  Thread* h = helper_;
  Thread* saved = cur;
  bool s_yield = want_yield_, s_retry = retry_;
  int s_nargs = cur_nargs_;
  const uint32_t ret_addr = kThunkBase + kThunkSize - 0x80;
  g.at<uint8_t>(ret_addr) = 0xc3;
  Cpu& c = *h->cpu;
  uint32_t sp = (cur == h ? c.esp() : g.at<uint32_t>(h->teb + 4)) - 64;   // nested call (an HLE handler running on the helper calls back into the guest): continue below the live frames
  std::vector<uint32_t> a(args);
  for (size_t i = a.size(); i-- > 0;) { sp -= 4; g.at<uint32_t>(sp) = a[i]; }
  sp -= 4; g.at<uint32_t>(sp) = ret_addr;
  c.set_reg(UC_X86_REG_ESP, sp);
  c.set_reg(UC_X86_REG_EIP, fn);
  // The callback must look like the calling thread: recursive locks (SDL mutexes) compare thread ids, and TLS / last error live in the TEB.
  const bool borrow = saved != h;
  uint32_t h_id = h->id, h_err = 0;
  uint8_t h_tls[0x100], h_tib[4];
  if (borrow) {
    memcpy(h_tls, g.ptr(h->teb + 0xe10), sizeof h_tls); memcpy(h_tib, g.ptr(h->teb + 0x24), 4); h_err = g.at<uint32_t>(h->teb + 0x34);
    h->id = saved->id; g.at<uint32_t>(h->teb + 0x24) = saved->id;
    memcpy(g.ptr(h->teb + 0xe10), g.ptr(saved->teb + 0xe10), sizeof h_tls); g.at<uint32_t>(h->teb + 0x34) = g.at<uint32_t>(saved->teb + 0x34);
  }
  cur = h;
  while (!exiting) {
    want_yield_ = false; retry_ = false;
    jit->run(*h, ret_addr);
    if (c.eip() == ret_addr) break;
  }
  uint32_t r = c.reg(UC_X86_REG_EAX);
  if (borrow) {
    memcpy(g.ptr(saved->teb + 0xe10), g.ptr(h->teb + 0xe10), sizeof h_tls); g.at<uint32_t>(saved->teb + 0x34) = g.at<uint32_t>(h->teb + 0x34);
    memcpy(g.ptr(h->teb + 0xe10), h_tls, sizeof h_tls); memcpy(g.ptr(h->teb + 0x24), h_tib, 4); g.at<uint32_t>(h->teb + 0x34) = h_err; h->id = h_id;
  }
  cur = saved; want_yield_ = s_yield; retry_ = s_retry; cur_nargs_ = s_nargs;
  return r;
}

void Runtime::jump_to(uint32_t eip, uint32_t esp) {
  cpu().set_reg(UC_X86_REG_ESP, esp);
  cpu().set_reg(UC_X86_REG_EIP, eip);
  retry_ = true;
}

void Runtime::set_st0(double v) {
  Ctx& x = cpu().ctx;
  uint32_t top = ((x.ftop >> 3) + 7) & 7;
  x.ftop = top << 3;
  x.st[top] = v;
}

void Runtime::yield() { want_yield_ = true; }

// Cooperative preemption: handlers that busy-loops poll (messages, timers) hand the CPU to other ready threads.
void Runtime::maybe_yield() {
  if (threads.size() < 3) return;  // main + helper only
  uint64_t t = now_ms();
  if (t - last_switch_ms_ >= 2) { last_switch_ms_ = t; want_yield_ = true; }
}

void Runtime::block_until(std::function<bool()> pred, int64_t timeout_ms) {
  cur->state = Thread::Blocked;
  cur->wake = std::move(pred);
  cur->wake_at_ms = timeout_ms < 0 ? 0 : now_ms() + timeout_ms;
  retry_ = true;
  want_yield_ = true;
}

bool Runtime::on_thunk(uint32_t addr) {
  if (thunk_fast_.empty()) thunk_fast_.assign(kThunkSize / 16, nullptr);
  uint32_t ti = (addr - kThunkBase) >> 4;
  ApiDef* dp = (addr >= kThunkBase && addr - kThunkBase < kThunkSize && !(addr & 15)) ? thunk_fast_[ti] : nullptr;
  if (!dp) {
    auto it = thunks.find(addr);
    if (it == thunks.end()) return false;
    dp = &it->second;
    if (addr >= kThunkBase && addr - kThunkBase < kThunkSize && !(addr & 15)) thunk_fast_[ti] = dp;
  }
  ApiDef& d = *dp;
  Cpu& c = cpu();
  uint32_t esp = c.esp(), ret = g.at<uint32_t>(esp);
  recent_apis[api_calls % 48] = {&d, ret, cur ? cur->id : 0};
  api_calls++;
  d.calls++;
  if (!d.fn) {
    fprintf(stderr, "\n*** UNIMPLEMENTED API %s (caller 0x%08x, esp 0x%08x)\n", d.name.c_str(), ret, esp);
    exiting = true;
    exit_code = 0xdead0001;
    return true;
  }
  want_yield_ = false;
  retry_ = false;
  cur_nargs_ = d.nargs > 0 ? d.nargs : 0;
  static const bool prof = getenv("GTA_PROF") != nullptr;   // dev: split wall time into guest code per module and host API handlers
  uint64_t pt0 = 0;
  if (prof) {
    pt0 = host_mono_ns();
    static uint64_t last_exit = 0; static uint64_t last_ret = 0;
    if (last_exit) { uint64_t dt = pt0 - last_exit; uint32_t a = last_ret; int b = a >= 0x30118000 && a < 0x30170000 ? 1 : a >= 0x300a4000 && a < 0x30118000 ? 2 : a >= 0x30000000 && a < 0x300a4000 ? 3 : a >= 0x30170000 && a < 0x7f000000 ? 4 : a >= 0x400000 && a < 0x900000 ? 0 : 5; prof_guest_ns[b] += dt; }
    last_ret = ret;
    uint32_t r0 = d.fn(*this);
    uint64_t t1 = host_mono_ns(); prof_api[d.name] += t1 - pt0; prof_calls[d.name]++; last_exit = t1; if (ret >= 0x30000000 && ret < 0x7f000000) prof_callers[ret]++;
    if (t1 - prof_last > 5000000000ull) {
      prof_last = t1;
      static const char* nm[] = {"exe", "skygfx", "silentpatch", "cleo", "other-dll", "other"};
      fprintf(stderr, "[prof] guest ms/5s:"); for (int i = 0; i < 6; i++) fprintf(stderr, " %s=%.0f", nm[i], prof_guest_ns[i] / 1e6); fprintf(stderr, "\n");
      std::vector<std::pair<uint64_t, std::string>> v; uint64_t tot = 0; for (auto& kv : prof_api) { v.push_back({kv.second, kv.first}); tot += kv.second; }
      std::sort(v.rbegin(), v.rend());
      fprintf(stderr, "[prof] api handlers total %.0f ms:", tot / 1e6); for (size_t i = 0; i < v.size() && i < 14; i++) fprintf(stderr, " %s=%.0fms/%llu", v[i].second.c_str(), v[i].first / 1e6, (unsigned long long)prof_calls[v[i].second]); fprintf(stderr, "\n");
      { std::vector<std::pair<uint64_t, uint32_t>> cv; for (auto& kv : prof_callers) cv.push_back({kv.second, kv.first}); std::sort(cv.rbegin(), cv.rend());
        fprintf(stderr, "[prof] dll api callers:"); for (size_t i = 0; i < cv.size() && i < 10; i++) fprintf(stderr, " %x=%llu", cv[i].second, (unsigned long long)cv[i].first); fprintf(stderr, "\n"); }
      for (auto& x : prof_guest_ns) x = 0; prof_api.clear(); prof_calls.clear(); prof_callers.clear();
    }
    ret = ret;
    if (!retry_) { c.set_reg(UC_X86_REG_EAX, r0); c.set_reg(UC_X86_REG_ESP, esp + 4 + (d.nargs > 0 ? d.nargs * 4 : 0)); c.set_reg(UC_X86_REG_EIP, ret); }
    return want_yield_ || exiting;
  }
  uint32_t r = d.fn(*this);
  if (trace) fprintf(stderr, "[api] %s -> 0x%x (from 0x%08x)\n", d.name.c_str(), r, ret);
  static const char* dump_api = getenv("GTA_DUMP_ON_API"); static bool dumped = false;   // dev: write exe+samp memory to /tmp/guest_api.bin at the first call of this API
  if (dump_api && !dumped && d.name.find(dump_api) != std::string::npos) { dumped = true; if (FILE* f = fopen("/tmp/guest_api.bin", "wb")) { fwrite(g.ptr(0x400000), 1, 0x460000, f); fwrite(g.ptr(0x30000000), 1, 0x300000, f); fclose(f); } }
  static const char* api_filter = getenv("GTA_API_FILTER");   // dev: comma-free substring; logs matching API calls with their first args
  static const char* api_from = getenv("GTA_API_FROM");   // dev: only calls whose return address is in this 16 MB region (hex top byte, e.g. 30 = the injected DLL)
  if (api_filter && d.name.find(api_filter) != std::string::npos && (!api_from || (ret >> 24) == strtoul(api_from, nullptr, 16))) fprintf(stderr, "[apif] %s(0x%x, 0x%x, 0x%x, 0x%x) -> 0x%x from 0x%08x%s\n", d.name.c_str(), g.at<uint32_t>(esp + 4), g.at<uint32_t>(esp + 8), g.at<uint32_t>(esp + 12), g.at<uint32_t>(esp + 16), r, ret, retry_ ? " (retry)" : "");
  if (api_filter && getenv("GTA_STACK_ON_APIF") && d.name.find(api_filter) != std::string::npos && ret == strtoul(getenv("GTA_STACK_ON_APIF"), nullptr, 16)) {   // dev: code addresses on the stack for calls returning to this address
    static int n = 0;
    if (n++ < (getenv("GTA_STACK_N") ? atoi(getenv("GTA_STACK_N")) : 3)) { fprintf(stderr, "[apif] stack:"); for (int i = 0; i < 200; i++) { uint32_t v = g.at<uint32_t>(esp + 4 * i); if ((v >= 0x401000 && v < 0x857000) || (v >= 0x30001000 && v < 0x30100000)) fprintf(stderr, " %x", v); } fprintf(stderr, "\n"); }
  }
  if (!retry_) {
    c.set_reg(UC_X86_REG_EAX, r);
    c.set_reg(UC_X86_REG_ESP, esp + 4 + (d.nargs > 0 ? d.nargs * 4 : 0));
    c.set_reg(UC_X86_REG_EIP, ret);
  }
  bool stop = want_yield_ || exiting;
  return stop;
}

void Runtime::run() {
  size_t rr = 0;
  static const bool api_stats = getenv("GTA_API_STATS") != nullptr;
  uint64_t last_stats = now_ms();
  std::map<std::string, uint64_t> prev_calls;
  while (!exiting) {
    uint64_t t = now_ms();
    if (api_stats && t - last_stats >= 10000) {   // top API handlers by calls in the last 10 s
      last_stats = t;
      std::vector<std::pair<uint64_t, std::string>> v; uint64_t total = 0;
      for (auto& [a, d] : thunks) { uint64_t dc = d.calls - prev_calls[d.name]; prev_calls[d.name] = d.calls; total += dc; if (dc) v.push_back({dc, d.name}); }
      std::sort(v.rbegin(), v.rend());
      fprintf(stderr, "[api-stats] %llu calls/10s:", (unsigned long long)total);
      for (size_t i = 0; i < v.size() && i < 14; i++) fprintf(stderr, " %s=%llu", v[i].second.c_str(), (unsigned long long)v[i].first);
      fprintf(stderr, "\n");
    }
    samp_tick(*this);
    if (devserver_enabled()) devserver_tick(*this);
    static const char* wm2 = getenv("GTA_WATCH2_U32"); static uint32_t wm2_last = 0xdeadbeef;   // dev: a second watched dword
    if (wm2) { uint32_t a = strtoul(wm2, nullptr, 16), v = g.at<uint32_t>(a); if (v != wm2_last) { wm2_last = v; fprintf(stderr, "[watch2-u32] %s = 0x%x (t=%llu ms)\n", wm2, v, (unsigned long long)(t - start_ms)); } }
    static const char* wm = getenv("GTA_WATCH_U32"); static uint32_t wm_last = 0xdeadbeef;   // dev: log changes of a guest dword (e.g. c8d4c0 = gGameState)
    if (wm) { uint32_t a = strtoul(wm, nullptr, 16), v = g.at<uint32_t>(a); if (v != wm_last) { wm_last = v; fprintf(stderr, "[watch-u32] %s = %u (t=%llu ms)\n", wm, v, (unsigned long long)(t - start_ms)); } }
    Thread* pick = nullptr;
    uint64_t earliest = UINT64_MAX;
    for (size_t k = 0; k < threads.size(); k++) {
      Thread* th = threads[(rr + k) % threads.size()].get();
      if (th->state == Thread::Blocked) {
        if (th->wake && th->wake()) th->state = Thread::Ready;
        else if (th->wake_at_ms && t >= th->wake_at_ms) { th->state = Thread::Ready; th->timed_out = true; }
        else if (th->wake_at_ms) earliest = std::min(earliest, th->wake_at_ms);
      }
      if (!pick && th->state == Thread::Ready && !th->suspended) { pick = th; rr = (rr + k + 1) % threads.size(); }
    }
    if (!pick) {
      bool any_live = false;
      for (auto& th : threads) if (th->state != Thread::Done) any_live = true;
      if (!any_live) break;
      if (earliest != UINT64_MAX) { struct timespec ts{0, 1000000}; nanosleep(&ts, nullptr); continue; }
      fprintf(stderr, "\n*** DEADLOCK: all threads blocked without timeout\n");
      for (auto& th : threads) fprintf(stderr, "  thread %u state %d eip 0x%08x\n", th->id, th->state, th->cpu->eip());
      exit_code = 0xdead0002;
      break;
    }
    cur = pick;
    jit->run(*pick);
    if (watch && now_ms() - last_watch_ >= 1000) { last_watch_ = now_ms(); fprintf(stderr, "[watch] eip=0x%08x api_calls=%llu\n", pick->cpu->eip(), (unsigned long long)api_calls); print_top_apis(); for (auto& th : threads) fprintf(stderr, "  thread %u state=%d susp=%d eip=0x%08x wake_at=%llu\n", th->id, int(th->state), th->suspended, th->cpu->eip(), (unsigned long long)th->wake_at_ms); }
    if (pick->state == Thread::Done && pick == threads[0].get()) { exiting = true; exit_code = pick->exit_code; }
  }
}

void Runtime::print_top_apis() {
  std::vector<ApiDef*> v;
  for (auto& [a, d] : thunks) if (d.calls) v.push_back(&d);
  std::sort(v.begin(), v.end(), [](ApiDef* x, ApiDef* y) { return x->calls > y->calls; });
  fprintf(stderr, "  top:");
  for (size_t i = 0; i < v.size() && i < 8; i++) fprintf(stderr, " %s=%llu", v[i]->name.c_str(), (unsigned long long)v[i]->calls);
  fprintf(stderr, "\n");
}

void Runtime::dump_recent_apis() {
  fprintf(stderr, "  last API calls (oldest first):");
  for (uint64_t i = api_calls > 48 ? api_calls - 48 : 0; i < api_calls; i++) { const ApiRec& r = recent_apis[i % 48]; if (r.d) fprintf(stderr, " %s@%x", r.d->name.c_str(), r.ret); }
  fprintf(stderr, "\n");
}

void Runtime::dump_regs(Thread& t) {
  static const struct { int r; const char* n; } rs[] = {{UC_X86_REG_EAX, "eax"}, {UC_X86_REG_EBX, "ebx"}, {UC_X86_REG_ECX, "ecx"}, {UC_X86_REG_EDX, "edx"},
    {UC_X86_REG_ESI, "esi"}, {UC_X86_REG_EDI, "edi"}, {UC_X86_REG_EBP, "ebp"}, {UC_X86_REG_ESP, "esp"}, {UC_X86_REG_EIP, "eip"}};
  for (auto& x : rs) fprintf(stderr, "  %s=%08x", x.n, t.cpu->reg(x.r));
  fprintf(stderr, "\n  stack:");
  uint32_t sp = t.cpu->esp();
  for (int i = 0; i < 24; i++) { fprintf(stderr, " %08x", g.at<uint32_t>(sp + 4 * i)); if (i % 8 == 7) fprintf(stderr, "\n       "); }
  fprintf(stderr, "\n");
}

}  // namespace gta
