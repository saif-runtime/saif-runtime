#include "codepage.h"

#include <CoreFoundation/CoreFoundation.h>
#include <wctype.h>
#include <xlocale.h>

#include <array>
#include <cstdlib>

namespace gta {

void append_utf8(std::string& s, uint32_t c) {
  if (c < 0x80) s += char(c);
  else if (c < 0x800) { s += char(0xc0 | (c >> 6)); s += char(0x80 | (c & 63)); }
  else if (c < 0x10000) { s += char(0xe0 | (c >> 12)); s += char(0x80 | ((c >> 6) & 63)); s += char(0x80 | (c & 63)); }
  else { s += char(0xf0 | (c >> 18)); s += char(0x80 | ((c >> 12) & 63)); s += char(0x80 | ((c >> 6) & 63)); s += char(0x80 | (c & 63)); }
}

uint32_t next_utf8(const std::string& s, size_t& i) {
  uint8_t b = s[i++];
  if (b < 0x80) return b;
  int more = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc0 ? 1 : 0;
  if (!more) return '?';
  uint32_t c = b & (0x3f >> more);
  for (int k = 0; k < more; k++) {
    if (i >= s.size() || (uint8_t(s[i]) & 0xc0) != 0x80) return '?';
    c = c << 6 | (uint8_t(s[i++]) & 0x3f);
  }
  return c;
}

// The byte a misreading decoder got this character from (1252, or one of the six Turkish letters of 1254), else 0.
static uint8_t misread_byte(uint32_t c) {
  if (c >= 0xa0 && c <= 0xff) return uint8_t(c);
  switch (c) {
    case 0x11e: return 0xd0; case 0x130: return 0xdd; case 0x15e: return 0xde; case 0x11f: return 0xf0; case 0x131: return 0xfd; case 0x15f: return 0xfe;
  }
  static const uint16_t high[32] = {0x20ac, 0, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021, 0x2c6, 0x2030, 0x160, 0x2039, 0x152, 0, 0x17d, 0,
                                    0, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0, 0x17e, 0x178};
  for (int i = 0; i < 32; i++) if (high[i] && high[i] == c) return uint8_t(0x80 + i);
  return 0;
}

// Latin text never has 4 accented letters in a row; repeated decorations ("××××", "ØØØØ") do not count.
bool is_misread_cyrillic(const std::string& text) {
  int run = 0;
  bool mixed = false;
  uint8_t first = 0;
  for (size_t i = 0; i < text.size();) {
    uint8_t b = misread_byte(next_utf8(text, i));
    if (b < 0xc0 || b == 0xd7 || b == 0xf7) { run = 0; mixed = false; continue; }
    if (!run++) first = b;
    mixed |= b != first;
    if (run >= 4 && mixed) return true;
  }
  return false;
}

// Word by word: one that is mostly ASCII letters ("Español" on a Russian server) is real Latin text and stays.
std::string repair_cyrillic(const std::string& text) {
  std::string r, word, fixed;
  int ascii = 0, high = 0;
  auto flush = [&] { r += ascii > high ? word : fixed; word.clear(); fixed.clear(); ascii = high = 0; };
  for (size_t i = 0; i < text.size();) {
    uint32_t c = next_utf8(text, i), to = c;
    if (c < 0x80 && !isalnum(int(c))) { flush(); append_utf8(r, c); continue; }
    if (uint8_t b = misread_byte(c)) {
      high++;
      if (CFStringRef s = CFStringCreateWithBytes(nullptr, &b, 1, kCFStringEncodingWindowsCyrillic, false)) {
        if (CFStringGetLength(s) == 1) to = CFStringGetCharacterAtIndex(s, 0);
        CFRelease(s);
      }
    } else if (c < 0x80 && isalpha(int(c))) ascii++;
    append_utf8(word, c); append_utf8(fixed, to);
  }
  flush();
  return r;
}

uint32_t codepage_for_text(const std::string& text, const std::string& language) {
  std::string lang;
  for (size_t i = 0; i < language.size();) append_utf8(lang, wide_lower(next_utf8(language, i)));
  auto has = [&](const char* w) { return lang.find(w) != std::string::npos; };
  if (lang == "ru" || has("russ") || has("рус") || has("ukrain") || has("укр")) return 1251;
  if (is_misread_cyrillic(text)) return 1251;
  int cyrillic = 0, central = 0;
  for (size_t i = 0; i < text.size();) {
    uint32_t c = next_utf8(text, i);
    if (c >= 0x400 && c < 0x500) cyrillic++;
    // Letters of Polish, Czech and Hungarian that 1252 does not have.
    for (const char16_t* p = u"ĄąĆćĘęŁłŃńŚśŹźŻżĚěŘřŮůŐőŰű"; *p; p++) central += c == *p;
  }
  if (cyrillic >= 3) return 1251;
  if (central >= 2 || has("polish") || has("polski") || has("czech") || has("hungar") || has("magyar")) return 1250;
  return 0;
}

uint32_t codepage_for_system() {
  uint32_t cp = 1252;
  if (CFArrayRef langs = CFLocaleCopyPreferredLanguages()) {
    char buf[32] = {};
    if (CFArrayGetCount(langs) && CFStringGetCString((CFStringRef)CFArrayGetValueAtIndex(langs, 0), buf, sizeof buf, kCFStringEncodingUTF8)) {
      std::string l(buf, 2);
      for (const char* c : {"ru", "uk", "be", "bg", "kk", "mk", "sr"}) if (l == c) cp = 1251;
      for (const char* c : {"pl", "cs", "sk", "hu", "ro", "hr", "sl"}) if (l == c) cp = 1250;
    }
    CFRelease(langs);
  }
  return cp;
}

uint32_t ansi_codepage() {
  static const uint32_t cp = [] {
    if (const char* e = getenv("GTA_CODEPAGE")) {
      uint32_t v = uint32_t(atoi(e));
      if (v >= 1250 && v <= 1252) return v;
    }
    return codepage_for_system();
  }();
  return cp;
}

static const std::array<uint16_t, 256>& table() {
  static const std::array<uint16_t, 256> t = [] {
    std::array<uint16_t, 256> r{};
    uint32_t cp = ansi_codepage();
    CFStringEncoding enc = cp == 1251 ? CFStringEncoding(kCFStringEncodingWindowsCyrillic) : cp == 1250 ? CFStringEncoding(kCFStringEncodingWindowsLatin2) : CFStringEncoding(kCFStringEncodingWindowsLatin1);
    for (int i = 0; i < 256; i++) {
      r[i] = uint16_t(i);   // bytes the page leaves undefined keep their value, as on Windows
      uint8_t b = uint8_t(i);
      if (CFStringRef s = CFStringCreateWithBytes(nullptr, &b, 1, enc, false)) {
        if (CFStringGetLength(s) == 1) r[i] = CFStringGetCharacterAtIndex(s, 0);
        CFRelease(s);
      }
    }
    return r;
  }();
  return t;
}

uint16_t ansi_to_wide(uint8_t c) { return table()[c]; }

uint8_t wide_to_ansi(uint32_t c) {
  if (c < 0x80) return uint8_t(c);
  for (int i = 0x80; i < 256; i++) if (table()[i] == c) return uint8_t(i);
  return '?';
}

std::string ansi_to_utf8(const char* s, size_t n) {
  std::string r;
  for (size_t i = 0; i < n; i++) append_utf8(r, ansi_to_wide(uint8_t(s[i])));
  return r;
}

std::string utf8_to_ansi(const std::string& s) {
  std::string r;
  for (size_t i = 0; i < s.size();) r += char(wide_to_ansi(next_utf8(s, i)));
  return r;
}

static locale_t unicode_locale() { static locale_t l = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr); return l; }
uint32_t wide_upper(uint32_t c) { return towupper_l(wint_t(c), unicode_locale()); }
uint32_t wide_lower(uint32_t c) { return towlower_l(wint_t(c), unicode_locale()); }
bool wide_isupper(uint32_t c) { return iswupper_l(wint_t(c), unicode_locale()); }
bool wide_islower(uint32_t c) { return iswlower_l(wint_t(c), unicode_locale()); }

}  // namespace gta
