#include <algorithm>
#include "input.h"

#include <SDL3/SDL_scancode.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gta {
static bool g_ready = false;
void input_set_ready() { g_ready = true; }
bool input_is_ready() { return g_ready; }

static uint8_t g_dik[256];
static uint8_t g_vk[256];
static float g_dx, g_dy, g_dz;
static uint8_t g_buttons[8];

int input_sdl_to_dik(int sc) {
  static const struct { int sdl, dik; } t[] = {
    {SDL_SCANCODE_ESCAPE, 1}, {SDL_SCANCODE_1, 2}, {SDL_SCANCODE_2, 3}, {SDL_SCANCODE_3, 4}, {SDL_SCANCODE_4, 5},
    {SDL_SCANCODE_5, 6}, {SDL_SCANCODE_6, 7}, {SDL_SCANCODE_7, 8}, {SDL_SCANCODE_8, 9}, {SDL_SCANCODE_9, 10}, {SDL_SCANCODE_0, 11},
    {SDL_SCANCODE_MINUS, 12}, {SDL_SCANCODE_EQUALS, 13}, {SDL_SCANCODE_BACKSPACE, 14}, {SDL_SCANCODE_TAB, 15},
    {SDL_SCANCODE_Q, 16}, {SDL_SCANCODE_W, 17}, {SDL_SCANCODE_E, 18}, {SDL_SCANCODE_R, 19}, {SDL_SCANCODE_T, 20},
    {SDL_SCANCODE_Y, 21}, {SDL_SCANCODE_U, 22}, {SDL_SCANCODE_I, 23}, {SDL_SCANCODE_O, 24}, {SDL_SCANCODE_P, 25},
    {SDL_SCANCODE_LEFTBRACKET, 26}, {SDL_SCANCODE_RIGHTBRACKET, 27}, {SDL_SCANCODE_RETURN, 28}, {SDL_SCANCODE_LCTRL, 29},
    {SDL_SCANCODE_A, 30}, {SDL_SCANCODE_S, 31}, {SDL_SCANCODE_D, 32}, {SDL_SCANCODE_F, 33}, {SDL_SCANCODE_G, 34},
    {SDL_SCANCODE_H, 35}, {SDL_SCANCODE_J, 36}, {SDL_SCANCODE_K, 37}, {SDL_SCANCODE_L, 38}, {SDL_SCANCODE_SEMICOLON, 39},
    {SDL_SCANCODE_APOSTROPHE, 40}, {SDL_SCANCODE_GRAVE, 41}, {SDL_SCANCODE_LSHIFT, 42}, {SDL_SCANCODE_BACKSLASH, 43},
    {SDL_SCANCODE_Z, 44}, {SDL_SCANCODE_X, 45}, {SDL_SCANCODE_C, 46}, {SDL_SCANCODE_V, 47}, {SDL_SCANCODE_B, 48},
    {SDL_SCANCODE_N, 49}, {SDL_SCANCODE_M, 50}, {SDL_SCANCODE_COMMA, 51}, {SDL_SCANCODE_PERIOD, 52}, {SDL_SCANCODE_SLASH, 53},
    {SDL_SCANCODE_RSHIFT, 54}, {SDL_SCANCODE_KP_MULTIPLY, 55}, {SDL_SCANCODE_LALT, 56}, {SDL_SCANCODE_SPACE, 57},
    {SDL_SCANCODE_CAPSLOCK, 58}, {SDL_SCANCODE_F1, 59}, {SDL_SCANCODE_F2, 60}, {SDL_SCANCODE_F3, 61}, {SDL_SCANCODE_F4, 62},
    {SDL_SCANCODE_F5, 63}, {SDL_SCANCODE_F6, 64}, {SDL_SCANCODE_F7, 65}, {SDL_SCANCODE_F8, 66}, {SDL_SCANCODE_F9, 67},
    {SDL_SCANCODE_F10, 68}, {SDL_SCANCODE_NUMLOCKCLEAR, 69}, {SDL_SCANCODE_SCROLLLOCK, 70}, {SDL_SCANCODE_KP_7, 71},
    {SDL_SCANCODE_KP_8, 72}, {SDL_SCANCODE_KP_9, 73}, {SDL_SCANCODE_KP_MINUS, 74}, {SDL_SCANCODE_KP_4, 75}, {SDL_SCANCODE_KP_5, 76},
    {SDL_SCANCODE_KP_6, 77}, {SDL_SCANCODE_KP_PLUS, 78}, {SDL_SCANCODE_KP_1, 79}, {SDL_SCANCODE_KP_2, 80}, {SDL_SCANCODE_KP_3, 81},
    {SDL_SCANCODE_KP_0, 82}, {SDL_SCANCODE_KP_PERIOD, 83}, {SDL_SCANCODE_F11, 87}, {SDL_SCANCODE_F12, 88},
    {SDL_SCANCODE_KP_ENTER, 156}, {SDL_SCANCODE_RCTRL, 157}, {SDL_SCANCODE_KP_DIVIDE, 181}, {SDL_SCANCODE_PRINTSCREEN, 183},
    {SDL_SCANCODE_RALT, 184}, {SDL_SCANCODE_PAUSE, 197}, {SDL_SCANCODE_HOME, 199}, {SDL_SCANCODE_UP, 200}, {SDL_SCANCODE_PAGEUP, 201},
    {SDL_SCANCODE_LEFT, 203}, {SDL_SCANCODE_RIGHT, 205}, {SDL_SCANCODE_END, 207}, {SDL_SCANCODE_DOWN, 208},
    {SDL_SCANCODE_PAGEDOWN, 209}, {SDL_SCANCODE_INSERT, 210}, {SDL_SCANCODE_DELETE, 211}, {SDL_SCANCODE_LGUI, 219},
    {SDL_SCANCODE_RGUI, 220}, {SDL_SCANCODE_APPLICATION, 221},
  };
  for (auto& e : t) if (e.sdl == sc) return e.dik;
  return 0;
}

int input_sdl_to_vk(int sc) {
  if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 'A' + (sc - SDL_SCANCODE_A);
  if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (sc - SDL_SCANCODE_1);
  if (sc == SDL_SCANCODE_0) return '0';
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 0x70 + (sc - SDL_SCANCODE_F1);
  if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return 0x61 + (sc - SDL_SCANCODE_KP_1);
  switch (sc) {
    case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_RETURN: return 0x0d; case SDL_SCANCODE_ESCAPE: return 0x1b; case SDL_SCANCODE_BACKSPACE: return 8;
    case SDL_SCANCODE_TAB: return 9; case SDL_SCANCODE_SPACE: return 0x20; case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11; case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_LEFT: return 0x25; case SDL_SCANCODE_UP: return 0x26; case SDL_SCANCODE_RIGHT: return 0x27; case SDL_SCANCODE_DOWN: return 0x28;
    case SDL_SCANCODE_INSERT: return 0x2d; case SDL_SCANCODE_DELETE: return 0x2e; case SDL_SCANCODE_HOME: return 0x24; case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_PAGEUP: return 0x21; case SDL_SCANCODE_PAGEDOWN: return 0x22; case SDL_SCANCODE_CAPSLOCK: return 0x14;
    case SDL_SCANCODE_MINUS: return 0xbd; case SDL_SCANCODE_EQUALS: return 0xbb; case SDL_SCANCODE_COMMA: return 0xbc;
    case SDL_SCANCODE_PERIOD: return 0xbe; case SDL_SCANCODE_SLASH: return 0xbf; case SDL_SCANCODE_SEMICOLON: return 0xba;
    case SDL_SCANCODE_APOSTROPHE: return 0xde; case SDL_SCANCODE_LEFTBRACKET: return 0xdb; case SDL_SCANCODE_RIGHTBRACKET: return 0xdd;
    case SDL_SCANCODE_BACKSLASH: return 0xdc; case SDL_SCANCODE_GRAVE: case SDL_SCANCODE_NONUSBACKSLASH: return 0xc0;   // ISO keyboards: the key left of 1 (and the one next to Shift) is the tilde key
    case SDL_SCANCODE_KP_ENTER: return 0x0d; case SDL_SCANCODE_KP_PLUS: return 0x6b; case SDL_SCANCODE_KP_MINUS: return 0x6d;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x6a; case SDL_SCANCODE_KP_DIVIDE: return 0x6f; case SDL_SCANCODE_KP_PERIOD: return 0x6e;
  }
  return 0;
}

int input_vk_to_dik(int vk) {
  for (int sc = 4; sc < 290; sc++) if (input_sdl_to_vk(sc) == vk) { int d = input_sdl_to_dik(sc); if (d) return d; }
  return 0;
}
int input_dik_to_vk(int dik) {
  for (int sc = 4; sc < 290; sc++) if (input_sdl_to_dik(sc) == dik) return input_sdl_to_vk(sc);
  return 0;
}

void input_key(int sc, bool down) {
  int d = input_sdl_to_dik(sc), v = input_sdl_to_vk(sc);
  static const bool log = getenv("GTA_INPUT_LOG") != nullptr;
  if (log) fprintf(stderr, "[input] key sdl=%d %s -> dik=%d vk=0x%x\n", sc, down ? "down" : "up", d, v);
  if (d) g_dik[d] = down ? 0x80 : 0;
  {   // left/right-specific VKs (VK_LSHIFT..VK_RMENU) for GetKeyState/GetAsyncKeyState(VK_LSHIFT) etc.
    int lr = sc == SDL_SCANCODE_LSHIFT ? 0xa0 : sc == SDL_SCANCODE_RSHIFT ? 0xa1 : sc == SDL_SCANCODE_LCTRL ? 0xa2 : sc == SDL_SCANCODE_RCTRL ? 0xa3 : sc == SDL_SCANCODE_LALT ? 0xa4 : sc == SDL_SCANCODE_RALT ? 0xa5 : 0;
    if (lr) g_vk[lr] = down ? 1 : 0;
  }
  if (sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI) v = 0x11;
  if (v) {
    // shift/ctrl/alt map two physical keys to one VK: recompute from both
    g_vk[v] = down ? 1 : 0;
    if (v == 0x10) g_vk[v] = g_dik[42] || g_dik[54];
    if (v == 0x11) g_vk[v] = g_dik[29] || g_dik[157] || g_dik[219] || g_dik[220];   // Cmd acts as Ctrl for text shortcuts
    if (v == 0x12) g_vk[v] = g_dik[56] || g_dik[184];
  }
}
void input_mouse_motion(float dx, float dy) { g_dx += dx; g_dy += dy; }
void input_mouse_button(int b, bool down) {
  static const bool log = getenv("GTA_INPUT_LOG") != nullptr;
  if (log) fprintf(stderr, "[input] mouse button %d %s\n", b, down ? "down" : "up");
  int idx = b == 1 ? 0 : b == 3 ? 1 : b == 2 ? 2 : b - 1;  // SDL: 1 left, 2 middle, 3 right -> DI: 0 left, 1 right, 2 middle
  if (idx >= 0 && idx < 8) g_buttons[idx] = down ? 0x80 : 0;
  int vk = idx == 0 ? 1 : idx == 1 ? 2 : idx == 2 ? 4 : 0;   // GetKeyState(VK_LBUTTON/RBUTTON/MBUTTON)
  if (vk) g_vk[vk] = down ? 1 : 0;
}
void input_mouse_wheel(float dy) {
  static const bool log = getenv("GTA_INPUT_LOG") != nullptr;
  if (log) fprintf(stderr, "[input] wheel dy=%f\n", dy);
  g_dz = std::clamp(g_dz + dy * 120.0f, -360.0f, 360.0f);   // bounded so unpolled wheel input can't pile up
}
void input_focus_lost() { memset(g_dik, 0, sizeof g_dik); memset(g_vk, 0, sizeof g_vk); memset(g_buttons, 0, sizeof g_buttons); }

void input_fill_keyboard(uint8_t* buf, size_t n) {
  memcpy(buf, g_dik, n < 256 ? n : 256);
  static const bool log = getenv("GTA_INPUT_LOG") != nullptr;
  static uint64_t polls = 0;
  if (log) { polls++; bool any = false; for (int i = 0; i < 256; i++) any |= g_dik[i] != 0; if (any && polls % 20 == 0) fprintf(stderr, "[input] keyboard poll #%llu with keys down (n=%zu)\n", (unsigned long long)polls, n); }
}
void input_fill_mouse(uint8_t* buf, size_t n) {
  if (n < 12) return;
  int32_t v[3] = {int32_t(g_dx), int32_t(g_dy), int32_t(g_dz)};
  g_dx -= v[0]; g_dy -= v[1]; g_dz -= v[2];
  memcpy(buf, v, 12);
  if (n > 12) memcpy(buf + 12, g_buttons, n - 12 < 8 ? n - 12 : 8);
}
int16_t input_vk_state(int vk) { return (vk >= 0 && vk < 256 && g_vk[vk]) ? int16_t(0x8000) : 0; }

}  // namespace gta
