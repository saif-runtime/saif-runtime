// The guest's ANSI code page (what Windows calls the "language for non-Unicode programs"): 1250, 1251 or 1252.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace gta {

// GTA_CODEPAGE (set by the launcher for the server being joined), else the macOS language.
uint32_t ansi_codepage();
// 1250/1251 when the text (UTF-8) or a language name is clearly Central European / Cyrillic, else 0.
uint32_t codepage_for_text(const std::string& utf8_text, const std::string& language);
uint32_t codepage_for_system();   // from the preferred macOS language

// Russian text (CP1251) that someone decoded with a Western or Turkish page, as the public server list does ("Ñåðâåð" for "Сервер").
bool is_misread_cyrillic(const std::string& utf8);
std::string repair_cyrillic(const std::string& utf8);

uint16_t ansi_to_wide(uint8_t c);
uint8_t wide_to_ansi(uint32_t c);   // '?' when the code page has no such character
std::string ansi_to_utf8(const char* s, size_t n);
std::string utf8_to_ansi(const std::string& s);
void append_utf8(std::string& s, uint32_t c);
uint32_t next_utf8(const std::string& s, size_t& i);

// Case mapping and classification for any character, not only ASCII.
uint32_t wide_upper(uint32_t c);
uint32_t wide_lower(uint32_t c);
bool wide_isupper(uint32_t c);
bool wide_islower(uint32_t c);

}  // namespace gta
