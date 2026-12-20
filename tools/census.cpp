// saif-census <exe> — static mnemonic histogram over .text (guides what the JIT must translate first).
#include <capstone/capstone.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "pe.h"

int main(int argc, char** argv) {
  gta::PeImage pe; std::string err;
  if (argc < 2 || !pe.load(argv[1], err)) { fprintf(stderr, "usage: saif-census <exe>\n"); return 1; }
  csh h; cs_open(CS_ARCH_X86, CS_MODE_32, &h);
  cs_option(h, CS_OPT_DETAIL, CS_OPT_ON);
  std::map<std::string, uint64_t> mn;
  uint64_t total = 0, x87 = 0, sse = 0, fs = 0;
  for (auto& s : pe.sections) {
    if (!(s.flags & 0x20000000)) continue;  // executable
    const uint8_t* p = pe.file.data() + s.raw_off;
    size_t len = s.raw_size, off = 0;
    uint64_t va = pe.image_base + s.va;
    while (off < len) {
      cs_insn* insn = nullptr;
      size_t n = cs_disasm(h, p + off, std::min<size_t>(len - off, 1 << 16), va + off, 0, &insn);
      if (n == 0) { off++; continue; }
      for (size_t i = 0; i < n; i++) {
        mn[insn[i].mnemonic]++; total++;
        for (int g = 0; g < insn[i].detail->groups_count; g++) {
          int gr = insn[i].detail->groups[g];
          if (gr == X86_GRP_FPU) x87++;
          if (gr == X86_GRP_SSE1 || gr == X86_GRP_SSE2 || gr == X86_GRP_SSE3 || gr == X86_GRP_MMX) sse++;
        }
        if (insn[i].detail->x86.prefix[1] == X86_REG_FS) fs++;
      }
      off = insn[n - 1].address + insn[n - 1].size - va;
      cs_free(insn, n);
    }
  }
  std::vector<std::pair<uint64_t, std::string>> v;
  for (auto& [m, c] : mn) v.push_back({c, m});
  std::sort(v.rbegin(), v.rend());
  printf("total %llu  x87 %.2f%%  sse/mmx %.2f%%  fs-prefixed %llu\n", (unsigned long long)total, 100.0 * x87 / total, 100.0 * sse / total, (unsigned long long)fs);
  double cum = 0;
  for (auto& [c, m] : v) { cum += 100.0 * c / total; printf("%-10s %8llu %6.2f%% cum %6.2f%%\n", m.c_str(), (unsigned long long)c, 100.0 * c / total, cum); }
}
