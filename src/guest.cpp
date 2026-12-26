#include "guest.h"
#include "d3d9.h"

#include <sys/mman.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gta {

static constexpr uint64_t kSpace = 1ull << 32;
static uint32_t page_up(uint32_t v) { return (v + 0x3fff) & ~0x3fffu; }

std::map<std::string, ApiDef>& api_table() {
  static std::map<std::string, ApiDef> t;
  return t;
}

Guest::Guest() {
  void* p = mmap(nullptr, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) { perror("mmap guest space"); exit(1); }
  base = static_cast<uint8_t*>(p);
}

void Guest::map(uint32_t addr, uint32_t size) {
  uint32_t a = addr & ~0x3fffu;
  uint32_t end = page_up(addr + size);
  if (mprotect(base + a, end - a, PROT_READ | PROT_WRITE)) { perror("mprotect"); exit(1); }
  regions.push_back({a, end - a});
}

// Heap chunk header (8 bytes): {requested size, total chunk size}. Freed chunks are reused by exact total size.
uint32_t Guest::heap_alloc(uint32_t size, bool zero) {
  uint32_t total = (size + 8 + 15) & ~15u;
  uint32_t p;
  auto it = free_size_.lower_bound(total);   // best fit, split off the remainder
  if (it != free_size_.end()) {
    p = it->second;
    uint32_t have = it->first;
    free_erase(p, have);
    if (have - total >= 32) {
      free_insert(p + total, have - total);
    } else total = have;
  } else {
    if (heap_top_ + uint64_t(total) < 0x30000000) { p = heap_top_; heap_top_ += total; }
    else if (heap2_top_ + uint64_t(total) <= kHeap2End) {   // main heap full: spill into the overflow region (samp.dll & co. sit at fixed 0x30xxxxxx addresses, so the main heap can't just grow)
      if (heap2_top_ == kHeap2Base) { fprintf(stderr, "[heap] main heap full, using overflow region\n"); heap_report(); }
      p = heap2_top_; heap2_top_ += total;
    } else { heap_report(); fprintf(stderr, "guest heap exhausted (request %u)\n", size); exit(1); }
  }
  if (static const char* hw = getenv("GTA_HEAP_WATCH"); hw && p <= strtoul(hw, nullptr, 16) && strtoul(hw, nullptr, 16) < p + total) fprintf(stderr, "[heap] alloc %x size %u total %u\n", p + 8, size, total);   // dev
  at<uint32_t>(p) = size;
  at<uint32_t>(p + 4) = total;
  if (total >= 262144) big_.push_back({p + 8, p + total});
  if (zero) memset(base + p + 8, 0, total - 8);
  return p + 8;
}
static bool chunk_hdr_ok(uint32_t size, uint32_t total) { return total >= 16 && !(total & 15) && size + 8 <= total; }
bool Guest::heap_next_ok(uint32_t user_ptr) {
  uint32_t p = user_ptr - 8, n = p + at<uint32_t>(p + 4);
  return n >= heap_top_ || chunk_hdr_ok(at<uint32_t>(n), at<uint32_t>(n + 4));
}
uint32_t Guest::heap_first_corrupt() {
  for (uint32_t p = 0x10000000; p < heap_top_;) {
    uint32_t size = at<uint32_t>(p), total = at<uint32_t>(p + 4);
    if (!chunk_hdr_ok(size, total) || p + total > heap_top_) return p;
    p += total;
  }
  return 0;
}
void Guest::heap_audit(uint32_t near) {
  uint32_t p = 0x10000000, prev = 0, prev2 = 0, n = 0;
  while (p < heap_top_) {
    uint32_t size = at<uint32_t>(p), total = at<uint32_t>(p + 4);
    if (total < 16 || (total & 15) || size + 8 > total || p + total > heap_top_) {
      fprintf(stderr, "[heap-audit] first corrupt chunk header at %x ({%08x, %08x}) after %u good chunks; previous chunk %x (user size %u, total %u), the one before %x\n", p, size, total, n, prev, prev ? at<uint32_t>(prev) : 0, prev ? at<uint32_t>(prev + 4) : 0, prev2);
      d3d_describe_heap(prev + 8); d3d_describe_heap(prev2 + 8);
      return;
    }
    prev2 = prev; prev = p; p += total; n++;
  }
  fprintf(stderr, "[heap-audit] %u chunks, all headers consistent up to %x\n", n, heap_top_);
  (void)near;
}
uint32_t Guest::heap_size(uint32_t p) { return p ? at<uint32_t>(p - 8) : 0; }
void Guest::heap_free(uint32_t p) {
  if (p < 0x10000008 || (p >= 0x30000000 && (p < kHeap2Base + 8 || p >= kHeap2End))) return;
  if (static const char* hw = getenv("GTA_HEAP_WATCH"); hw && p - 8 <= strtoul(hw, nullptr, 16) && strtoul(hw, nullptr, 16) < p - 8 + at<uint32_t>(p - 4)) fprintf(stderr, "[heap] free %x\n", p);   // dev
  for (size_t i = 0; i < big_.size(); i++) if (big_[i].first == p) { big_.erase(big_.begin() + i); break; }
  uint32_t q = p - 8, total = at<uint32_t>(p - 4);
  if (free_addr_.count(q)) return;   // double free
  if (auto nx = free_addr_.find(q + total); nx != free_addr_.end()) { uint32_t nt = nx->second; free_erase(q + total, nt); total += nt; }
  if (auto pv = free_addr_.lower_bound(q); pv != free_addr_.begin()) {
    --pv;
    if (pv->first + pv->second == q) { uint32_t pa = pv->first, pt = pv->second; free_erase(pa, pt); q = pa; total += pt; }
  }
  if (q + total == heap_top_) { heap_top_ = q; return; }   // give the tail back to the bump pointer
  if (q + total == heap2_top_) { heap2_top_ = q; return; }
  free_insert(q, total);
}
void Guest::free_insert(uint32_t p, uint32_t total) {
  at<uint32_t>(p) = 0; at<uint32_t>(p + 4) = total;
  free_addr_[p] = total; free_size_.emplace(total, p);
}
void Guest::free_erase(uint32_t p, uint32_t total) {
  free_addr_.erase(p);
  for (auto r = free_size_.equal_range(total); r.first != r.second; ++r.first) if (r.first->second == p) { free_size_.erase(r.first); break; }
}
void Guest::heap_report() {
  uint64_t freeb = 0; for (auto& f : free_addr_) freeb += f.second;
  uint32_t largest = free_size_.empty() ? 0 : free_size_.rbegin()->first;
  fprintf(stderr, "[heap] top %x, used %.1f MB (incl. %.1f MB free in %zu chunks, largest free %u KB)\n", heap_top_, ((heap_top_ - 0x10000000) + (heap2_top_ - kHeap2Base)) / 1048576.0, freeb / 1048576.0, free_addr_.size(), largest / 1024);
}
uint32_t Guest::heap_realloc(uint32_t p, uint32_t size) {
  if (p && size <= at<uint32_t>(p - 4) - 8) { at<uint32_t>(p - 8) = size; return p; }
  uint32_t n = heap_alloc(size, true);
  if (p) { memcpy(base + n, base + p, std::min(size, heap_size(p))); heap_free(p); }
  return n;
}
uint32_t Guest::virtual_alloc(uint32_t addr, uint32_t size) {
  size = page_up(size);
  if (addr) {
    uint32_t end = addr + size;
    if (addr >= vm_top_ && end > vm_top_ && end <= kHeap2Base) vm_top_ = end;
    return addr;
  }
  uint32_t p = vm_top_;
  vm_top_ += size;
  if (vm_top_ >= kHeap2Base) { fprintf(stderr, "guest VM exhausted\n"); exit(1); }
  return p;
}

Cpu::Cpu(Guest& g) {
  memset(&ctx, 0, sizeof ctx);
  uc_err e = uc_open(UC_ARCH_X86, UC_MODE_32, &uc);
  if (e) { fprintf(stderr, "uc_open: %s\n", uc_strerror(e)); exit(1); }
  for (auto& r : g.regions) {
    e = uc_mem_map_ptr(uc, r.addr, r.size, UC_PROT_ALL, g.base + r.addr);
    if (e) { fprintf(stderr, "uc_mem_map_ptr(%x,%x): %s\n", r.addr, r.size, uc_strerror(e)); exit(1); }
  }
}
Cpu::~Cpu() { if (uc) uc_close(uc); }

}  // namespace gta
