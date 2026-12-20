#include "pe.h"

#include <cstdio>
#include <cstring>

namespace gta {

template <class T>
static bool rd(const std::vector<uint8_t>& f, size_t off, T& out) {
  if (off + sizeof(T) > f.size()) return false;
  memcpy(&out, f.data() + off, sizeof(T));
  return true;
}

uint32_t PeImage::rva_to_off(uint32_t rva) const {
  for (auto& s : sections) {
    uint32_t span = s.vsize > s.raw_size ? s.vsize : s.raw_size;
    if (rva >= s.va && rva < s.va + span) {
      uint32_t o = rva - s.va;
      return o < s.raw_size ? s.raw_off + o : 0xffffffffu;
    }
  }
  return 0xffffffffu;
}

static std::string cstr(const std::vector<uint8_t>& f, size_t off) {
  std::string s;
  while (off < f.size() && f[off]) s += char(f[off++]);
  return s;
}

bool PeImage::load(const std::string& path, std::string& err) {
  FILE* fp = fopen(path.c_str(), "rb");
  if (!fp) { err = "cannot open " + path; return false; }
  fseek(fp, 0, SEEK_END);
  long n = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  file.resize(n);
  if (fread(file.data(), 1, n, fp) != size_t(n)) { fclose(fp); err = "short read"; return false; }
  fclose(fp);

  uint16_t mz; uint32_t lfanew;
  if (!rd(file, 0, mz) || mz != 0x5a4d || !rd(file, 0x3c, lfanew)) { err = "not a PE (MZ)"; return false; }
  uint32_t sig;
  if (!rd(file, lfanew, sig) || sig != 0x4550) { err = "bad PE signature"; return false; }
  uint16_t machine, nsec, opt_size;
  rd(file, lfanew + 4, machine);
  rd(file, lfanew + 6, nsec);
  rd(file, lfanew + 20, opt_size);
  if (machine != 0x14c) { err = "not an i386 PE"; return false; }
  size_t opt = lfanew + 24;
  uint16_t magic;
  rd(file, opt, magic);
  if (magic != 0x10b) { err = "not PE32"; return false; }
  rd(file, opt + 16, entry_rva);
  rd(file, opt + 28, image_base);
  rd(file, opt + 56, size_of_image);
  uint32_t imp_rva = 0;
  rd(file, opt + 96, export_rva); rd(file, opt + 96 + 4, export_size);
  rd(file, opt + 96 + 8, imp_rva);
  rd(file, opt + 96 + 8 * 5, reloc_rva); rd(file, opt + 96 + 8 * 5 + 4, reloc_size);
  uint16_t chars = 0; rd(file, lfanew + 22, chars); is_dll = chars & 0x2000;
  rd(file, opt + 96 + 8 * 9, tls_dir_rva);

  size_t so = opt + opt_size;
  for (int i = 0; i < nsec; i++) {
    char nm[9] = {};
    Section s;
    if (so + 40 * (i + 1) > file.size()) { err = "truncated section table"; return false; }
    memcpy(nm, file.data() + so + 40 * i, 8);
    s.name = nm;
    rd(file, so + 40 * i + 8, s.vsize);
    rd(file, so + 40 * i + 12, s.va);
    rd(file, so + 40 * i + 16, s.raw_size);
    rd(file, so + 40 * i + 20, s.raw_off);
    rd(file, so + 40 * i + 36, s.flags);
    sections.push_back(s);
  }

  for (uint32_t d = rva_to_off(imp_rva); imp_rva && d != 0xffffffffu; d += 20) {
    uint32_t oft, name_rva, ft;
    rd(file, d, oft); rd(file, d + 12, name_rva); rd(file, d + 16, ft);
    if (!name_rva) break;
    std::string dll = cstr(file, rva_to_off(name_rva));
    uint32_t lookup = oft ? oft : ft;
    for (uint32_t k = 0;; k++) {
      uint32_t thunk;
      if (!rd(file, rva_to_off(lookup) + 4 * k, thunk) || !thunk) break;
      Import im{dll, "", 0, image_base + ft + 4 * k};
      if (thunk & 0x80000000u) im.ordinal = thunk & 0xffff;
      else im.name = cstr(file, rva_to_off(thunk) + 2);
      imports.push_back(im);
    }
  }
  return true;
}

void PeImage::map_into(uint8_t* dst) const {
  uint32_t hdr = sections.empty() ? 0x1000 : sections[0].va;
  memcpy(dst, file.data(), hdr < file.size() ? hdr : file.size());
  for (auto& s : sections)
    memcpy(dst + s.va, file.data() + s.raw_off, s.raw_size);
}

}  // namespace gta
