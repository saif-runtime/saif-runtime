// saif-disasm <exe> <hex-va> [count]  — disassemble 32-bit x86 from a PE image.
#include <capstone/capstone.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "pe.h"

int main(int argc, char** argv) {
  if (argc < 3) { fprintf(stderr, "usage: saif-disasm <exe> <hex-va> [count]\n"); return 2; }
  if (argc >= 5 && !strcmp(argv[1], "--raw")) {   // saif-disasm --raw <dump> <hex-base-of-dump> <hex-va> [count]: flat memory dump
    FILE* f = fopen(argv[2], "rb"); if (!f) { perror("open"); return 1; }
    std::vector<uint8_t> buf; uint8_t tmp[65536]; size_t k; while ((k = fread(tmp, 1, sizeof tmp, f)) > 0) buf.insert(buf.end(), tmp, tmp + k); fclose(f);
    uint32_t base = strtoul(argv[3], nullptr, 16), va = strtoul(argv[4], nullptr, 16); int count = argc > 5 ? atoi(argv[5]) : 40;
    csh h; cs_open(CS_ARCH_X86, CS_MODE_32, &h); cs_insn* insn;
    size_t n = cs_disasm(h, buf.data() + (va - base), buf.size() - (va - base), va, count, &insn);
    for (size_t i = 0; i < n; i++) printf("%08llx  %-8s %s\n", (unsigned long long)insn[i].address, insn[i].mnemonic, insn[i].op_str);
    return 0;
  }
  gta::PeImage pe; std::string err;
  if (!pe.load(argv[1], err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
  uint32_t va = strtoul(argv[2], nullptr, 16);
  int count = argc > 3 ? atoi(argv[3]) : 40;
  uint32_t off = pe.rva_to_off(va - pe.image_base);
  if (off == 0xffffffffu) { fprintf(stderr, "va not in file\n"); return 1; }
  csh h; cs_open(CS_ARCH_X86, CS_MODE_32, &h);
  cs_insn* insn;
  size_t n = cs_disasm(h, pe.file.data() + off, 64 * count, va, count, &insn);
  for (size_t i = 0; i < n; i++) printf("%08llx  %-8s %s\n", (unsigned long long)insn[i].address, insn[i].mnemonic, insn[i].op_str);
  cs_free(insn, n); cs_close(&h);
}
