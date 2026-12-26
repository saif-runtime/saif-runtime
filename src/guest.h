#pragma once
#include <unicorn/unicorn.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "ctx.h"
#include "pe.h"
#include "vfs.h"

namespace gta {

// A 32-bit guest address space backed by one reserved 4 GB host region.
// host pointer for guest address A is base + A (the same scheme the JIT will use).
class Guest {
 public:
  Guest();
  uint8_t* base = nullptr;
  struct Region { uint32_t addr, size; };
  std::vector<Region> regions;

  void map(uint32_t addr, uint32_t size);  // zero-filled RW(X) memory
  template <class T> T& at(uint32_t a) { return *reinterpret_cast<T*>(base + a); }
  uint8_t* ptr(uint32_t a) { return base + a; }
  uint32_t mapped_len(uint32_t a) const { for (auto& r : regions) if (a >= r.addr && a - r.addr < r.size) return r.size - (a - r.addr); return 0; }   // readable bytes from `a` to the end of its mapped region (0 = unmapped)
  std::string cstr(uint32_t a) { return std::string(reinterpret_cast<char*>(base + a)); }

  uint32_t heap_alloc(uint32_t size, bool zero = true);
  uint32_t heap_size(uint32_t p);
  uint32_t heap_realloc(uint32_t p, uint32_t size);
  void heap_free(uint32_t p);
  // Dev check: end (exclusive) of the big heap chunk (>= 256 KB, e.g. the streaming buffer) containing `addr`, or 0.
  uint32_t big_chunk_end(uint32_t addr) const { for (auto& c : big_) if (addr >= c.first && addr < c.second) return c.second; return 0; }
  void heap_audit(uint32_t near = 0);   // crash diagnostics: walk the chunk headers, report the first corrupt one and the chunk before it (the overflow source)
  bool heap_next_ok(uint32_t user_ptr);   // dev (GTA_HEAP_GUARD): is the chunk header right after the chunk of `user_ptr` still sane?
  uint32_t heap_first_corrupt();          // dev (GTA_HEAP_GUARD): address of the first corrupt chunk header, or 0
  uint32_t virtual_alloc(uint32_t addr, uint32_t size);
  uint32_t vm_top() const { return vm_top_; }
  static constexpr uint32_t kVmEnd = 0x60000000;

 private:
  static constexpr uint32_t kHeap2Base = 0x60000000, kHeap2End = 0x70000000;   // overflow heap: the top 256 MB of the VirtualAlloc area
  uint32_t heap_top_ = 0x10000000, heap2_top_ = kHeap2Base, vm_top_ = 0x30000000;
  std::vector<std::pair<uint32_t, uint32_t>> big_;   // [user start, chunk end) of big live chunks
  std::map<uint32_t, uint32_t> free_addr_;          // free chunk address -> total size (for coalescing)
  std::multimap<uint32_t, uint32_t> free_size_;     // free chunk total size -> address (best fit)
  void free_insert(uint32_t p, uint32_t total);
  void free_erase(uint32_t p, uint32_t total);
  void heap_report();
};

// One x86 CPU context (JIT Ctx + a Unicorn engine for fallback instructions) attached to the shared guest memory.
class Cpu {
 public:
  explicit Cpu(Guest& g);
  ~Cpu();
  uc_engine* uc = nullptr;
  Ctx ctx;                // authoritative GPR/EIP/EFLAGS/x87/SSE state; the Unicorn engine only runs single fallback instructions and holds segment/GDT setup
  uint32_t reg(int r) const;
  void set_reg(int r, uint32_t v);
  uint32_t eip() const { return reg(UC_X86_REG_EIP); }
  uint32_t esp() const { return reg(UC_X86_REG_ESP); }
};

struct Thread {
  uint32_t id = 0, handle = 0, teb = 0, start_eip = 0;
  std::unique_ptr<Cpu> cpu;
  enum State { Ready, Blocked, Done } state = Ready;
  std::function<bool()> wake;      // when Blocked: returns true once runnable
  uint64_t wake_at_ms = 0;         // when Blocked on Sleep/timeout
  uint32_t exit_code = 0;
  bool suspended = false;
  bool timed_out = false;
};

struct Runtime;
class Jit;
struct ApiDef {
  std::string name;
  int nargs = 0;                              // >=0 stdcall (callee pops), <0 cdecl
  std::function<uint32_t(Runtime&)> fn;       // null = unimplemented
  uint64_t calls = 0;
};

struct Runtime {
  Runtime(const std::string& game_dir, const std::string& save_dir);
  Guest g;
  PeImage pe;
  uint32_t& last_error() { return g.at<uint32_t>(cur->teb + 0x34); }   // GetLastError value: fs:[0x34] in the TEB, so the JIT can inline GetLastError/SetLastError
  std::string game_dir, save_dir;
  Vfs vfs;
  std::map<uint32_t, ApiDef> thunks;
  std::vector<ApiDef*> thunk_fast_;   // thunk index ((addr - kThunkBase) / 16) -> its ApiDef (map nodes are stable); filled lazily by on_thunk
  std::vector<std::unique_ptr<Thread>> threads;
  Thread* cur = nullptr;
  bool exiting = false;
  uint32_t exit_code = 0;
  uint32_t thunk_next = 0x7f000000;
  uint64_t api_calls = 0;
  struct ApiRec { const ApiDef* d; uint32_t ret, tid; };
  ApiRec recent_apis[48] = {};   // flight recorder of the last API calls, printed in crash reports
  void dump_recent_apis();
  bool trace = false, watch = false;
  uint64_t last_watch_ = 0;
  uint64_t start_ms = 0;

  bool boot(std::string& err);
  void run();
  Thread* new_thread(uint32_t entry, uint32_t param, uint32_t stack_size, bool suspended);
  uint32_t make_thunk(const std::string& dll, const std::string& name);
  uint64_t now_ms();

  // helpers for API handlers
  Cpu& cpu() { return *cur->cpu; }
  uint32_t arg(int n) { return g.at<uint32_t>(cpu().esp() + 4 + 4 * n); }
  std::string str(uint32_t a) { return a ? g.cstr(a) : std::string(); }
  void maybe_yield();                           // yield if other threads may be starving (call from polling APIs)
  void yield();                                 // stop the current slice
  // From a stdcall API handler: finish the API by calling a guest function whose result becomes the API's result.
  void tail_call(uint32_t fn, std::initializer_list<uint32_t> args);
  void block_until(std::function<bool()> pred, int64_t timeout_ms = -1);
  // From an API handler: synchronously run a guest function (cdecl: caller cleans) on a helper context and return EAX.
  uint32_t call_guest(uint32_t fn, std::initializer_list<uint32_t> args);
  void jump_to(uint32_t eip, uint32_t esp);     // from an API handler: continue at eip with this stack instead of returning
  void set_st0(double v);                       // return a double the x87 way (push onto the FPU stack)

 private:
  uint64_t last_switch_ms_ = 0;
  Thread* helper_ = nullptr;
  bool want_yield_ = false, retry_ = false;
  int cur_nargs_ = 0;
 public:
  bool on_thunk(uint32_t addr);                 // true = the current slice must end (yield/block/exit)
  Jit* jit = nullptr;                           // x86->ARM64 translator (null = Unicorn only)
  void dump_regs(Thread& t);
  void print_top_apis();
};

void register_win32(Runtime& rt);
std::map<std::string, ApiDef>& api_table();
#define API(dll, name, nargs) \
  static ::gta::ApiReg _reg_##name(dll "!" #name, nargs, [](::gta::Runtime & rt) -> uint32_t
struct ApiReg {
  ApiReg(const char* key, int nargs, std::function<uint32_t(Runtime&)> fn) {
    api_table()[key] = ApiDef{key, nargs, std::move(fn)};
  }
};

}  // namespace gta
