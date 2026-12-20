// SDL3 window + event pump. The Metal backend draws into the CAMetalLayer exposed here.
#include <dlfcn.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#import <Cocoa/Cocoa.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <strings.h>
#include <unistd.h>

#include "codepage.h"
#include "devserver.h"
#include "input.h"
#include "platform.h"

namespace gta { void agent_toggle(); }
@interface SaifAgentButton : NSButton
@end
@implementation SaifAgentButton
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
@end
@interface SaifAgentToggle : NSObject
- (void)clicked:(id)sender;
@end
@implementation SaifAgentToggle
- (void)clicked:(id)sender { gta::agent_toggle(); }
@end

namespace gta {

static SDL_Window* g_window = nullptr;
static SDL_MetalView g_view = nullptr;
void (*g_quit_hook)() = nullptr;
static bool g_quit = false, g_focused = true, g_fullscreen = false;
static bool g_user_sized = false;      // the user resized the window by hand: later game resolution changes only letterbox inside it
static uint64_t g_prog_resize_ms = 0;  // when we last resized the window ourselves (resize events shortly after are not the user's)
static int g_quit_pumps = 0;
static int g_pending_active = 1;  // the game must see itself as the foreground app even before SDL reports focus
static uint32_t g_game_w = 640, g_game_h = 480;

static void ensure_sdl() {
  static bool inited = false;
  if (inited) return;
  inited = true;
  SDL_SetHint(SDL_HINT_MAC_CTRL_CLICK_EMULATE_RIGHT_CLICK, "0");
  SDL_SetHint(SDL_HINT_JOYSTICK_MFI, "0");   // the GameController framework claims generic HID gamepads (RC transmitters in USB joystick mode) and then hides them from SDL; IOKit/HIDAPI see them
  [[NSUserDefaults standardUserDefaults] setBool:NO forKey:@"ApplePressAndHoldEnabled"];  // holding a key must auto-repeat, not open the accent picker
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
    fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    exit(1);
  }
}


// ---- agent mode (dev control server) -----------------------------------------------------------------------------------------
// While the dev server is on the window starts "locked": real keyboard/mouse input is ignored (view only, the agent drives through
// platform_inject_*) and a top-right overlay says so with an Unlock button. Unlocking hands the controls to the user; Cmd+L or the
// button gives them back.
static bool g_agent_lock = false;
// While playing, the Mission Control / Spaces shortcuts (Ctrl+Arrows, Ctrl+Shift+Up/Down) would steal keys the game needs (e.g. flying a heli).
// Only these symbolic hotkeys are switched off (private CGS call, no permission needed); Cmd+Tab etc. keep working. Restored on pause, focus loss, exit and crash.
static bool g_hotkeys_off = false;
void platform_restore_hotkeys();
static void set_sys_hotkeys_disabled(bool off) {
  if (off == g_hotkeys_off || getenv("SAIF_NO_KEY_GRAB")) return;
  static int (*fn)(int, bool) = (int (*)(int, bool))dlsym(RTLD_DEFAULT, "CGSSetSymbolicHotKeyEnabled");
  static bool reg = false; if (!reg) { reg = true; atexit(platform_restore_hotkeys); fprintf(stderr, "[input] CGSSetSymbolicHotKeyEnabled %s\n", fn ? "found" : "missing"); }
  if (!fn) return;
  g_hotkeys_off = off;
  for (int k : {32, 33, 34, 35, 79, 80, 81, 82}) fn(k, !off);
}
void platform_restore_hotkeys() { set_sys_hotkeys_disabled(false); }
static bool g_menu_mouse = false;
static void apply_mouse_mode() {   // game mouse capture only while the user may play and the game wants raw deltas
  if (!g_window) return;
  SDL_SetWindowRelativeMouseMode(g_window, !g_menu_mouse && !g_agent_lock);
  set_sys_hotkeys_disabled(!g_menu_mouse && !g_agent_lock && g_focused);
  if (g_menu_mouse || g_agent_lock) SDL_ShowCursor();
}
bool platform_agent_locked() { return g_agent_lock; }

static NSTextField* g_agent_label = nil;
static SaifAgentButton* g_agent_button = nil;
static void set_agent_lock(bool lock);
void agent_toggle() { set_agent_lock(!g_agent_lock); }
static void agent_ui_refresh() {
  if (!g_agent_label) return;
  if (g_agent_lock) {
    g_agent_label.stringValue = @"AGENT MODE - view only";
    g_agent_label.backgroundColor = [NSColor colorWithCalibratedRed:0.8 green:0.1 blue:0.1 alpha:0.9];
    g_agent_button.title = @"Unlock (take control)";
  } else {
    g_agent_label.stringValue = @"YOU HAVE CONTROL";
    g_agent_label.backgroundColor = [NSColor colorWithCalibratedRed:0.1 green:0.5 blue:0.2 alpha:0.9];
    g_agent_button.title = @"Give back to agent (Cmd+L)";
  }
}
static void set_agent_lock(bool lock) {
  g_agent_lock = lock;
  if (lock) input_focus_lost();   // release any keys/buttons the user was holding
  apply_mouse_mode();
  agent_ui_refresh();
  fprintf(stderr, "[dev] %s\n", lock ? "agent mode: user input locked" : "user control unlocked");
}
static void agent_ui_create() {
  NSWindow* w = (NSWindow*)SDL_GetPointerProperty(SDL_GetWindowProperties(g_window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
  if (!w) return;
  NSView* cv = w.contentView;
  NSRect b = cv.bounds;
  CGFloat W = 230;
  g_agent_label = [[NSTextField alloc] initWithFrame:NSMakeRect(b.size.width - W - 10, b.size.height - 32, W, 22)];
  g_agent_label.editable = NO; g_agent_label.bordered = NO; g_agent_label.selectable = NO; g_agent_label.drawsBackground = YES;
  g_agent_label.textColor = [NSColor whiteColor]; g_agent_label.alignment = NSTextAlignmentCenter;
  g_agent_label.font = [NSFont boldSystemFontOfSize:13];
  g_agent_label.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  g_agent_button = [[SaifAgentButton alloc] initWithFrame:NSMakeRect(b.size.width - W - 10, b.size.height - 58, W, 24)];
  g_agent_button.bezelStyle = NSBezelStyleRounded;
  g_agent_button.refusesFirstResponder = YES;
  g_agent_button.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  SaifAgentToggle* t = [[SaifAgentToggle alloc] init];   // lives for the process lifetime
  g_agent_button.target = t; g_agent_button.action = @selector(clicked:);
  [cv addSubview:g_agent_label positioned:NSWindowAbove relativeTo:nil];
  [cv addSubview:g_agent_button positioned:NSWindowAbove relativeTo:nil];
  g_agent_lock = true;
  apply_mouse_mode();
  agent_ui_refresh();
}

// Usable area of a display (below the menu bar and Dock) and the client size a window can have there once its borders are subtracted.
// Before the window exists the title bar is assumed to be 28 points.
static bool usable_client_area(SDL_DisplayID d, SDL_Rect* u, int* left, int* top, int* cw, int* ch) {
  if (!d) d = SDL_GetPrimaryDisplay();
  if (!d || !SDL_GetDisplayUsableBounds(d, u) || u->w <= 0 || u->h <= 0) return false;
  int t = 28, l = 0, b = 0, r = 0;
  if (g_window) { t = l = b = r = 0; SDL_GetWindowBordersSize(g_window, &t, &l, &b, &r); }
  *left = l; *top = t; *cw = u->w - l - r; *ch = u->h - t - b;
  return *cw > 0 && *ch > 0;
}
void platform_window_fill_size(uint32_t* w, uint32_t* h) {   // the resolution whose window fills the usable area exactly (even numbers)
  ensure_sdl();
  SDL_Rect u; int l, t, cw, ch;
  if (usable_client_area(g_window ? SDL_GetDisplayForWindow(g_window) : 0, &u, &l, &t, &cw, &ch)) { *w = uint32_t(cw) & ~1u; *h = uint32_t(ch) & ~1u; }
  else platform_desktop_size(w, h);
}

void platform_set_window_size(uint32_t w, uint32_t h, bool) {
  ensure_sdl();
  g_game_w = w; g_game_h = h;
  win_set_client_size(w, h);
  bool created_now = !g_window;
  if (!g_window) {
    g_window = SDL_CreateWindow("GTA: San Andreas", int(w), int(h), SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | (getenv("GTA_HIDDEN") ? SDL_WINDOW_HIDDEN : 0));  // GTA_HIDDEN=1: dev runs that must not steal the screen
    if (!g_window) { fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError()); exit(1); }
    g_prog_resize_ms = SDL_GetTicks();
    g_view = SDL_Metal_CreateView(g_window);
    SDL_SetWindowRelativeMouseMode(g_window, true);
    SDL_StartTextInput(g_window);
    if (devserver_enabled()) agent_ui_create();
  }
  // The game always opens as a window that fills the usable area of the display (any resolution, the desktop's own included);
  // Alt+Enter toggles borderless fullscreen by hand until the next resolution change.
  bool want_fs = false;
  if (want_fs != g_fullscreen) { g_fullscreen = want_fs; SDL_SetWindowFullscreen(g_window, want_fs); }
  if (!want_fs && !g_user_sized) {   // the window is the largest rectangle of the game's aspect ratio inside the usable area (below the menu bar and Dock, minus the title bar): no bars inside it
    float mx = 0, my = 0; SDL_GetGlobalMouseState(&mx, &my); SDL_Point mp = {int(mx), int(my)};
    SDL_DisplayID d = created_now ? SDL_GetDisplayForPoint(&mp) : SDL_GetDisplayForWindow(g_window);
    SDL_Rect u; int left = 0, top = 0, cw = 0, ch = 0;
    if (usable_client_area(d, &u, &left, &top, &cw, &ch)) {
      int tw = cw, th = ch;
      if (int64_t(cw) * int64_t(h) > int64_t(ch) * int64_t(w) * 1010 / 1000) tw = int(int64_t(ch) * w / h);          // window wider than the game image: narrow it
      else if (int64_t(ch) * int64_t(w) > int64_t(cw) * int64_t(h) * 1010 / 1000) th = int(int64_t(cw) * h / w);     // taller: shorten it
      int ox = 0, oy = 0, ow = 0, oh = 0, px = u.x + left + (cw - tw) / 2, py = u.y + top;
      SDL_GetWindowSize(g_window, &ow, &oh); SDL_GetWindowPosition(g_window, &ox, &oy);
      if (ow != tw || oh != th || ox != px || oy != py) {
        fprintf(stderr, "[window] game %ux%u -> window %dx%d (usable client %dx%d)\n", w, h, tw, th, cw, ch);
        g_prog_resize_ms = SDL_GetTicks();
        SDL_SetWindowSize(g_window, tw, th);
        SDL_SetWindowPosition(g_window, px, py);
      }
    }
  }}

// Mouse model: in gameplay the game recentres the cursor every frame (SetCursorPos) and reads raw deltas, so the mouse is captured
// (relative mode, hidden). When it stops doing that (menus, pause) the normal macOS cursor is shown and its movement is fed to the
// game as DirectInput deltas in game pixels, so the game's own menu cursor/hover follows it.
static uint64_t g_last_set_cursor = 0;
static float cursor_scale(float* ox, float* oy, float* dens) {   // letterbox scale of the game image inside the window (window px per game px)
  int ww = 1, wh = 1, pw = 1, ph = 1;
  SDL_GetWindowSize(g_window, &ww, &wh); SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
  float d = ww > 0 ? float(pw) / float(ww) : 1.0f;
  float s = std::min(float(pw) / float(g_game_w), float(ph) / float(g_game_h));
  *ox = (float(pw) - float(g_game_w) * s) * 0.5f; *oy = (float(ph) - float(g_game_h) * s) * 0.5f; *dens = d;
  return s;
}
static float d_over_s(float* ox, float* oy, float* d) { float s = cursor_scale(ox, oy, d); return *d / s; }   // game pixels per window point
static int g_cursor_gx = 320, g_cursor_gy = 240;   // last menu-cursor position in game pixels (real or injected)
static uint32_t game_pos_lparam(float wx, float wy) {   // window point -> game client pixel, packed as a Win32 mouse lParam
  float ox, oy, d; float s = cursor_scale(&ox, &oy, &d);
  int gx = int((wx * d - ox) / s), gy = int((wy * d - oy) / s);
  gx = std::clamp(gx, 0, int(g_game_w) - 1); gy = std::clamp(gy, 0, int(g_game_h) - 1);
  g_cursor_gx = gx; g_cursor_gy = gy;
  return uint32_t(gx & 0xffff) | (uint32_t(gy & 0xffff) << 16);
}
static void warp_to_game(int gx, int gy) {
  if (!g_window) return;
  float ox, oy, d; float s = cursor_scale(&ox, &oy, &d);
  SDL_WarpMouseInWindow(g_window, (ox + float(gx) * s) / d, (oy + float(gy) * s) / d);
}
static bool g_cursor_clipped = false;   // SilentPatch stops the per-frame SetCursorPos and confines the mouse with ClipCursor instead
void platform_game_clip_cursor(bool clipped) { g_cursor_clipped = clipped; }
void platform_game_set_cursor_pos(int x, int y) {
  g_last_set_cursor = SDL_GetTicks();
  if (g_menu_mouse) warp_to_game(x, y);
}

int platform_scancode_from_name(const char* name) {
  static const struct { const char* a; const char* sdl; } alias[] = {{"enter", "Return"}, {"esc", "Escape"}, {"shift", "Left Shift"}, {"ctrl", "Left Ctrl"}, {"alt", "Left Alt"}, {"cmd", "Left GUI"}, {"del", "Delete"}, {"pgup", "PageUp"}, {"pgdn", "PageDown"}};
  for (auto& a : alias) if (!strcasecmp(a.a, name)) name = a.sdl;
  ensure_sdl();
  return int(SDL_GetScancodeFromName(name));
}
static uint32_t g_mk_buttons = 0;   // MK_LBUTTON|RBUTTON|MBUTTON|XBUTTON1|XBUTTON2 currently held
static uint32_t mouse_mk() {   // wParam key flags of every Win32 mouse message
  return g_mk_buttons | (input_vk_state(0x10) ? 0x4u : 0) | (input_vk_state(0x11) ? 0x8u : 0);
}
// SDL buttons: 1 left, 2 middle, 3 right, 4 X1, 5 X2. clicks>=2 maps to the *DBLCLK message Windows sends in place of the second down.
static void post_mouse_button(int b, bool down, int clicks, uint32_t lp) {
  uint32_t bit = b == 1 ? 1u : b == 3 ? 2u : b == 2 ? 0x10u : b == 4 ? 0x20u : b == 5 ? 0x40u : 0;
  if (!bit) return;
  if (down) g_mk_buttons |= bit; else g_mk_buttons &= ~bit;
  uint32_t base = b == 1 ? 0x201 : b == 3 ? 0x204 : b == 2 ? 0x207 : 0x20b;   // WM_xBUTTONDOWN; +1 up, +2 dblclk
  uint32_t msg = base + (down ? (clicks >= 2 ? 2 : 0) : 1);
  uint32_t wp = mouse_mk() | (b >= 4 ? (uint32_t(b - 3) << 16) : 0);   // XBUTTON1/2 in HIWORD
  win_post_message(msg, wp, lp);
}
void platform_inject_key(int sc, bool down) {
  input_key(sc, down);
  int vk = input_sdl_to_vk(sc);
  if (vk) win_post_message(down ? 0x100 : 0x101, vk, (input_sdl_to_dik(sc) << 16) | 1);
}
void platform_clipboard_set(const std::string& utf8) { SDL_SetClipboardText(utf8.c_str()); }
std::string platform_clipboard_get() { char* t = SDL_GetClipboardText(); std::string r = t ? t : ""; SDL_free(t); return r; }
void platform_inject_text(const char* utf8) {   // UTF-8 -> one ANSI WM_CHAR per code point
  std::string text = utf8;
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = next_utf8(text, i);
    uint8_t c = wide_to_ansi(cp);
    if ((c != '?' || cp == '?') && (cp >= 0x20 ? cp != 0x7f : cp == 8 || cp == 9 || cp == 0x0d || cp == 0x1b)) win_post_message(0x102 /*WM_CHAR*/, c, 1);
  }
}
void platform_inject_mouse_move(int gx, int gy) {
  gx = std::clamp(gx, 0, int(g_game_w) - 1); gy = std::clamp(gy, 0, int(g_game_h) - 1);
  input_mouse_motion(float(gx - g_cursor_gx), float(gy - g_cursor_gy));
  g_cursor_gx = gx; g_cursor_gy = gy;
  win_post_message(0x200 /*WM_MOUSEMOVE*/, mouse_mk(), uint32_t(gx & 0xffff) | (uint32_t(gy & 0xffff) << 16));
}
void platform_inject_mouse_wheel(float dy) { input_mouse_wheel(dy); }
void platform_inject_mouse_look(float dx, float dy) { input_mouse_motion(dx, dy); }
void platform_inject_mouse_button(int b, bool down) {
  input_mouse_button(b, down);
  if (g_menu_mouse) {
    static uint32_t last_ms = 0; static int last_b = 0, n = 0;
    if (down) { uint32_t t = SDL_GetTicks(); n = (b == last_b && t - last_ms < 400) ? n + 1 : 1; last_b = b; last_ms = t; }
    post_mouse_button(b, down, n, uint32_t(g_cursor_gx & 0xffff) | (uint32_t(g_cursor_gy & 0xffff) << 16));
  }
}

void platform_desktop_size(uint32_t* w, uint32_t* h) {
  ensure_sdl();
  *w = 1920; *h = 1080;
  SDL_DisplayID d = SDL_GetPrimaryDisplay();
  SDL_Rect r;
  if (d && SDL_GetDisplayBounds(d, &r) && r.w > 0 && r.h > 0) { *w = uint32_t(r.w); *h = uint32_t(r.h); }
  *w &= ~1u; *h &= ~1u;   // even sizes only (the D3D mode list is even): an odd desktop like 1728x1117 would otherwise never match the mode the mods ask for
}

void* platform_metal_layer() { return g_view ? SDL_Metal_GetLayer(g_view) : nullptr; }
bool platform_quit_requested() { return g_quit; }
void platform_drawable_size(uint32_t* w, uint32_t* h) {
  int pw = int(g_game_w), ph = int(g_game_h);
  if (g_window) SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
  *w = uint32_t(pw); *h = uint32_t(ph);
}

void platform_pump() {
  dshow_tick();
  waveout_tick();
  if (!g_window) return;
  if (g_quit && ++g_quit_pumps > 120) { fprintf(stderr, "quit requested, exiting\n"); fflush(stderr); if (g_quit_hook) g_quit_hook(); _exit(0); }
  if (g_pending_active >= 0 && input_is_ready()) {  // deliver once the game can handle it
    if (g_pending_active) { win_post_message(0x1c, 1, 0); win_post_message(0x6, 1, 0); win_post_message(0x7, 0, 0); }
    else { win_post_message(0x1c, 0, 0); win_post_message(0x6, 0, 0); }
    g_pending_active = -1;
  }
  if (g_focused) {
    bool want_menu = !g_cursor_clipped && SDL_GetTicks() - g_last_set_cursor > 250;
    if (want_menu != g_menu_mouse) {
      g_menu_mouse = want_menu;
      apply_mouse_mode();
      if (g_menu_mouse) { if (g_agent_lock) { g_cursor_gx = int(g_game_w / 2); g_cursor_gy = int(g_game_h / 2); } else warp_to_game(int(g_game_w / 2), int(g_game_h / 2)); }
    }
  }
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    if (g_agent_lock) {   // view only: drop the user's input, keep window/quit/focus events
      bool user_input = e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP || e.type == SDL_EVENT_TEXT_INPUT || e.type == SDL_EVENT_MOUSE_MOTION ||
                        e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_MOUSE_WHEEL;
      if (user_input) continue;
    }
    switch (e.type) {
      case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        g_quit = true;
        win_post_message(0x10 /*WM_CLOSE*/, 0, 0);
        break;
      case SDL_EVENT_WINDOW_RESIZED:
        if (!g_fullscreen && SDL_GetTicks() - g_prog_resize_ms > 1000) g_user_sized = true;
        break;
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
        g_focused = true;
        apply_mouse_mode();
        if (!devserver_enabled()) g_pending_active = 1;   // dev control never sent the matching deactivate; a lone WM_ACTIVATEAPP/WM_ACTIVATE opens the pause menu
        break;
      case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (devserver_enabled()) break;   // dev control: the game keeps running (and injected input keeps working) while the user looks at another window
        g_focused = false;
        SDL_SetWindowRelativeMouseMode(g_window, false);
        platform_restore_hotkeys();
        input_focus_lost();
        g_mk_buttons = 0;
        win_post_message(0x8 /*WM_KILLFOCUS*/, 0, 0);
        g_pending_active = 0;
        break;
      case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
        bool down = e.type == SDL_EVENT_KEY_DOWN;
        int sc = e.key.scancode;
        if (down && !e.key.repeat && sc == SDL_SCANCODE_L && (e.key.mod & SDL_KMOD_GUI) && devserver_enabled()) { set_agent_lock(true); break; }
        if (down && !e.key.repeat && sc == SDL_SCANCODE_RETURN && (e.key.mod & SDL_KMOD_ALT)) {  // Alt+Enter: toggle fullscreen
          g_fullscreen = !g_fullscreen;
          SDL_SetWindowFullscreen(g_window, g_fullscreen);
          break;
        }
        input_key(sc, down);
        int vk = input_sdl_to_vk(sc);
        bool ext = sc == SDL_SCANCODE_LEFT || sc == SDL_SCANCODE_RIGHT || sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_HOME || sc == SDL_SCANCODE_END ||
                   sc == SDL_SCANCODE_PAGEUP || sc == SDL_SCANCODE_PAGEDOWN || sc == SDL_SCANCODE_INSERT || sc == SDL_SCANCODE_DELETE || sc == SDL_SCANCODE_RCTRL || sc == SDL_SCANCODE_RALT;
        bool alt = (e.key.mod & SDL_KMOD_ALT) || vk == 0x12 || vk == 0xa4 || vk == 0xa5;   // Windows sends WM_SYSKEY* while Alt is held (and for F10)
        bool sys = (alt && !(e.key.mod & SDL_KMOD_CTRL)) || vk == 0x79;
        if (vk) win_post_message(sys ? (down ? 0x104 : 0x105) : (down ? 0x100 : 0x101), vk, (input_sdl_to_dik(sc) & 0xff) << 16 | 1 | (ext ? 1u << 24 : 0) | (alt ? 1u << 29 : 0) | (down && e.key.repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30));
        if (down) {   // what TranslateMessage does on Windows: control characters for edit boxes (Cmd acts as Ctrl, so Cmd+A/C/V/X/Z work)
          if (vk == 8 || vk == 9 || vk == 0x0d || vk == 0x1b) win_post_message(0x102 /*WM_CHAR*/, vk, 1);
          else if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z && (e.key.mod & (SDL_KMOD_GUI | SDL_KMOD_CTRL))) win_post_message(0x102, sc - SDL_SCANCODE_A + 1, 1);
        }
        break;
      }
      case SDL_EVENT_TEXT_INPUT:
        platform_inject_text(e.text.text);
        break;
      case SDL_EVENT_MOUSE_MOTION:
        if (g_menu_mouse) {
          float ox, oy, d; float k = d_over_s(&ox, &oy, &d); input_mouse_motion(e.motion.xrel * k, e.motion.yrel * k);
          win_post_message(0x200 /*WM_MOUSEMOVE*/, mouse_mk(), game_pos_lparam(e.motion.x, e.motion.y));
        }
        else input_mouse_motion(e.motion.xrel, e.motion.yrel);
        break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        input_mouse_button(e.button.button, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        if (g_menu_mouse) post_mouse_button(e.button.button, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN, e.button.clicks, game_pos_lparam(e.button.x, e.button.y));
        break;
      case SDL_EVENT_MOUSE_WHEEL: {
        // macOS accelerates wheel deltas (one notch can be y=3..10, trackpad momentum floods events); Windows sends one 120 step per notch, so clamp to one notch per event
        float wy = std::clamp(e.wheel.y, -1.0f, 1.0f), wx = std::clamp(e.wheel.x, -1.0f, 1.0f);
        input_mouse_wheel(wy);
        static float acc = 0;   // WM_MOUSEWHEEL for the client's chat/dialog lists: one message per 120 units, trackpad deltas accumulate
        acc = std::clamp(acc + wy * 120.0f, -240.0f, 240.0f);   // y already follows the system's natural-scrolling setting
        while (acc >= 120.0f || acc <= -120.0f) {
          int d = acc > 0 ? 120 : -120; acc -= d;
          win_post_message(0x20a /*WM_MOUSEWHEEL*/, (uint32_t(uint16_t(int16_t(d))) << 16) | mouse_mk(), game_pos_lparam(e.wheel.mouse_x, e.wheel.mouse_y));
        }
        static float accx = 0;   // WM_MOUSEHWHEEL (horizontal scroll)
        accx = std::clamp(accx + wx * 120.0f, -240.0f, 240.0f);
        while (accx >= 120.0f || accx <= -120.0f) {
          int d = accx > 0 ? 120 : -120; accx -= d;
          win_post_message(0x20e /*WM_MOUSEHWHEEL*/, (uint32_t(uint16_t(int16_t(d))) << 16) | mouse_mk(), game_pos_lparam(e.wheel.mouse_x, e.wheel.mouse_y));
        }
        break;
      }
      default: break;
    }
  }
}

void platform_present_done() { platform_pump(); }

}  // namespace gta
