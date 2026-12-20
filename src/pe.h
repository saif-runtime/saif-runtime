#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace gta {

struct Section {
  std::string name;
  uint32_t va, vsize, raw_off, raw_size, flags;
};

struct Import {
  std::string dll;
  std::string name;  // empty if by ordinal
  uint16_t ordinal;
  uint32_t iat_va;   // guest address of the IAT slot to patch
};

struct PeImage {
  std::vector<uint8_t> file;
  uint32_t image_base = 0, entry_rva = 0, size_of_image = 0;
  std::vector<Section> sections;
  std::vector<Import> imports;
  uint32_t tls_dir_rva = 0;
  uint32_t export_rva = 0, export_size = 0, reloc_rva = 0, reloc_size = 0;
  bool is_dll = false;

  // Load from disk; returns false and sets err on failure.
  bool load(const std::string& path, std::string& err);
  // Copy headers and sections into a flat guest memory block of size_of_image bytes
  // (offset 0 == image_base).
  void map_into(uint8_t* dst) const;
  uint32_t rva_to_off(uint32_t rva) const;  // 0xffffffff if unmapped
};

}  // namespace gta
