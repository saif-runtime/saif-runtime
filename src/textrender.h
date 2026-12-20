#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace gta {

// Lays out `utf8` with CoreText and rasterizes it as white glyphs with coverage in alpha (RGBA8, w*h*4 bytes).
// maxw <= 0: no wrapping. The size is always filled in; `rgba` only when non-null.
struct TextStyle { std::string face; float px = 12; bool bold = false, italic = false; };
bool text_layout(const std::string& utf8, const TextStyle& st, float maxw, int& w, int& h, std::vector<uint8_t>* rgba);

}  // namespace gta
