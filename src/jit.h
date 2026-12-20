// x86-32 -> ARM64 dynamic translator. Guest eax..edi live in host w19..w26, guest memory base in x28, the Ctx in x27.
// Blocks chain directly; API thunks, unsupported instructions and the time slice end return to the dispatcher (Jit::run).
#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <set>
#include <vector>

#include "a64.h"
#include "ctx.h"

namespace gta {

struct Runtime;
struct Thread;

// D3D9 CreateDevice without D3DCREATE_FPU_PRESERVE drops the x87 to 24-bit precision; the game relies on it (exact float compares).
extern bool g_x87_single;

struct Block {
  uint32_t eip = 0, end = 0;     // guest [eip, end)
  uint32_t* code = nullptr;      // host entry
  uint32_t ninsn = 0;
  std::vector<std::pair<uint32_t, uint32_t>> deps;   // successor guest ranges scanned for flag liveness
  std::vector<uint8_t> snap;                          // GTA_JIT_VERIFY: guest bytes [eip,end) then each dep span, as translated
  std::vector<std::pair<uint32_t, uint32_t>> chk;     // prologue self-check: (guest address, expected 32-bit word) under client-patched ranges
  bool dead = false;                                  // invalidated: kept allocated (chained branches may still land in its stub) until the next flush
  uint32_t hsize = 64;           // bytes reserved for the host code (multiple of 64)
};

extern uint32_t g_jit_hits[32], g_jit_hit_addr[32]; extern int g_jit_hit_n;   // dev: GTA_JIT_HITS block-entry counters

class Jit {
 public:
  explicit Jit(Runtime& rt);
  // Runs `t` until it needs the scheduler (yield/block/exit/slice end). With stop_eip != 0 also returns when eip == stop_eip.
  void run(Thread& t, uint32_t stop_eip = 0);
  void attach(Ctx& c, uint32_t fs_base);   // initialise a thread context for this translator
  void dump_stats();
  // Guest code was (or may have been) rewritten (VirtualProtect/FlushInstructionCache): the whole translation cache is dropped at the next
  // dispatcher boundary. Needed for the SA-MP client, which hooks the exe from a worker thread after the game has started.
  void invalidate() { flush_pending_ = true; }
  // Only guest [addr, addr+len) was rewritten: blocks overlapping it are retranslated, everything else stays cached (the SA-MP client toggles
  // a few small hooks many times per minute; a full flush each time made the game run at ~2 fps).
  void invalidate_range(uint32_t addr, uint32_t len) {
    static const bool full = getenv("GTA_JIT_FULL_FLUSH") != nullptr; if (full) { flush_pending_ = true; return; }
    if (len == 0) len = 1;
    static const bool vlog = getenv("GTA_JIT_VERIFY") != nullptr;   // dev: which patch notifications cannot be watched (too long / table full) or cover the hot hook sites
    if (vlog && (len > 256 || watch_.size() >= 65536 || (addr <= 0x5e92f4 && addr + len > 0x5e92f4) || (addr <= 0x5a82c0 && addr + len > 0x5a82c0))) fprintf(stderr, "[jit-verify] notify %08x len %u watched=%d watch_n=%zu\n", addr, len, int(watched(addr, len)), watch_.size());
    if (watched(addr, len)) return;   // translations of an already-watched range validate themselves (prologue check) and are kept per variant
    inval_.push_back({addr, addr + len}); again_.push_back(inval_.back()); watch(addr, len);
  }
  // Crash diagnostics: prints the translated block containing host `pc` (guest range + offset into its host code); chained blocks make the
  // "last dispatched" eip stale, this is the block that actually faulted.
  bool pc_in_cache(uint64_t pc) const { uint64_t lo = reinterpret_cast<uint64_t>(cache_); return pc >= lo && pc < lo + cache_size_; }   // crash reports: was the fault inside generated code (guest regs live in w19-w26) or in host C++?
  uint32_t block_eip_at(uint64_t pc) const;   // guest start address of the generated block containing host pc, 0 if none
  void describe_pc(uint64_t pc, const uint32_t* gregs = nullptr, uint64_t fault_host_addr = 0) const;
  // Dev control server: translator counters and the most-interpreted instructions.
  struct Stats { uint64_t blocks, insns, fallbacks, flushes; };
  Stats stats() const { return {stats_blocks_, stats_insns_, stats_fallbacks_, stats_flushes_}; }
  std::vector<std::pair<uint64_t, std::string>> top_fallbacks(size_t n) const {
    std::vector<std::pair<uint64_t, std::string>> v;
    for (auto& [m, c] : fallback_hist_) v.push_back({c, m});
    std::sort(v.rbegin(), v.rend());
    if (v.size() > n) v.resize(n);
    return v;
  }
  bool check_mode = false;       // GTA_JIT_CHECK: verify every block against Unicorn

 private:
  friend struct Tr;
  Runtime& rt_;
  uint8_t* cache_ = nullptr;
  size_t cache_size_ = 0, cache_used_ = 0;
  void (*enter_)(Ctx*, void*) = nullptr;
  uint32_t* exit_stub_ = nullptr;
  struct TblEntry { uint32_t eip; uint32_t pad; uint64_t code; };
  TblEntry* tbl_ = nullptr;
  std::unordered_map<uint32_t, Block*> blocks_;
  std::unordered_map<uint32_t, std::vector<uint32_t*>> pending_;   // target eip -> branch sites waiting to be chained
  std::vector<Block*> all_blocks_;
  uint64_t stats_blocks_ = 0, stats_fallbacks_ = 0, stats_insns_ = 0;
  std::unordered_map<std::string, uint64_t> fallback_hist_;
  bool verbose_stats_ = false;
  bool flush_pending_ = false;
  std::vector<std::pair<uint32_t, uint32_t>> inval_;   // pending [lo, hi) guest ranges
  std::vector<std::pair<uint32_t, uint32_t>> again_;   // ranges to invalidate a second time at the next slice (a block may be translated between the VirtualProtect and the client's write)
  std::set<std::pair<uint32_t, uint32_t>> watch_;   // small ranges (<=256 bytes) the guest patched via VirtualProtect/FlushInstructionCache: blocks overlapping them check their bytes on entry
  bool watched(uint32_t addr, uint32_t len) const { for (auto it = watch_.lower_bound({addr >= 256 ? addr - 256 : 0, 0}); it != watch_.end() && it->first <= addr; ++it) if (addr + len <= it->second) return true; return false; }
  std::unordered_map<uint32_t, std::vector<Block*>> variants_;   // eip -> every live translation of it (one per distinct content of the watched bytes)
  std::unordered_map<uint32_t, std::vector<Block*>> buckets_;    // guest address >> 8 -> blocks whose code or liveness lookahead touches it
  void pick_variant(uint32_t eip);
  void watch(uint32_t addr, uint32_t len) { if (len == 0 || len > 256) return; if (watch_.size() < 65536) watch_.insert({addr, addr + len}); }   // a full table leaves hooks unguarded (stale code, "gliding" ped), so the cap is far above what the clients create
  void apply_invalidations();
  void verify_blocks();
  size_t stubs_end_ = 0;
  uint64_t stats_flushes_ = 0;
  void flush();

  Block* lookup(uint32_t eip);
  Block* translate(uint32_t eip);
  void fallback_step(Thread& t);
  void emit_stubs();
  void write_begin();
  void write_end(void* start, size_t bytes);
  bool check_block(Thread& t, Block* b);
};

Jit* jit_instance();
void jit_create(Runtime& rt);
extern volatile uint32_t g_jit_translating;   // guest eip Jit::translate is working on (0 = none), for crash reports
std::vector<std::pair<uint64_t, std::string>> jit_top_sse(size_t n);   // profiling: hottest host-run SSE instructions

}  // namespace gta
