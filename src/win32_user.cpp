// user32 / advapi32 / ole32 / winmm / ws2_32 high-level emulation (windowing is stubbed until the SDL layer exists).
#include <cstdarg>
#include <deque>
#include <cstdio>
#include <algorithm>
#include <cstring>

#include "codepage.h"
#include "input.h"
#include "platform.h"
#include "win32.h"

namespace gta {

// ---- wsprintfA (cdecl) ------------------------------------------------------------------------
API("user32", wsprintfA, -1) {
  uint32_t out = rt.arg(0);
  std::string fmt = rt.str(rt.arg(1));
  int ai = 2;
  std::string r;
  for (size_t i = 0; i < fmt.size(); i++) {
    if (fmt[i] != '%') { r += fmt[i]; continue; }
    std::string spec = "%";
    i++;
    while (i < fmt.size() && strchr("-+ #0123456789.", fmt[i])) spec += fmt[i++];
    while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) i++;
    char c = fmt[i];
    char buf[512];
    if (c == '%') r += '%';
    else if (c == 's') { snprintf(buf, sizeof buf, (spec + "s").c_str(), rt.str(rt.arg(ai++)).c_str()); r += buf; }
    else if (c == 'c') { r += char(rt.arg(ai++)); }
    else if (strchr("diuxX", c)) { snprintf(buf, sizeof buf, (spec + (c == 'i' ? 'd' : c)).c_str(), rt.arg(ai++)); r += buf; }
    else r += spec + c;
  }
  memcpy(rt.g.ptr(out), r.c_str(), r.size() + 1);
  return r.size();
});

// ---- windows (stubs) ---------------------------------------------------------------------------
static constexpr uint32_t kHwnd = 0x00010010;
static int g_width = 800, g_height = 600;
void win_set_client_size(uint32_t w, uint32_t h) { g_width = w; g_height = h; }

struct WinMsg { uint32_t hwnd, msg, wp, lp; };
static std::deque<WinMsg>& msg_queue() { static std::deque<WinMsg> q; return q; }
static uint32_t g_wndproc = 0;
static int g_cur_x = 400, g_cur_y = 300;
void win_post_message(uint32_t msg, uint32_t wp, uint32_t lp) {
  if (msg == 0x200) { g_cur_x = int16_t(lp & 0xffff); g_cur_y = int16_t(lp >> 16); }   // WM_MOUSEMOVE: remember for GetCursorPos
  msg_queue().push_back({kHwnd, msg, wp, lp});
}

API("user32", RegisterClassA, 1) { g_wndproc = rt.g.at<uint32_t>(rt.arg(0) + 4); return 0xc001; });
API("user32", CreateWindowExA, 12) {
  fprintf(stderr, "[win32] CreateWindowExA class=%s title=%s %dx%d\n", rt.str(rt.arg(1)).c_str(), rt.str(rt.arg(2)).c_str(), (int)rt.arg(6), (int)rt.arg(7));
  g_width = rt.arg(6); g_height = rt.arg(7);
  win_post_message(0x1c /*WM_ACTIVATEAPP*/, 1, 0);
  win_post_message(0x6 /*WM_ACTIVATE*/, 1, 0);
  win_post_message(0x7 /*WM_SETFOCUS*/, 0, 0);
  samp_after_window_created(rt);
  return kHwnd;
});
API("user32", DestroyWindow, 1) { return 1; });
API("user32", ShowWindow, 2) { return 1; });
API("user32", UpdateWindow, 1) { return 1; });
API("user32", SetForegroundWindow, 1) { return 1; });
API("user32", SetFocus, 1) { return 0; });
API("user32", FindWindowA, 2) { return 0; });
API("user32", GetWindowLongA, 2) { return int(rt.arg(1)) == -4 ? g_wndproc : 0; });
// GWL_WNDPROC: the SA-MP client subclasses the game window to see keyboard/mouse messages; DispatchMessage calls the latest proc.
static uint32_t set_window_long(Runtime& rt) {
  if (int(rt.arg(1)) != -4) return 0;
  uint32_t old = g_wndproc; g_wndproc = rt.arg(2); return old;
}
API("user32", SetWindowLongA, 3) { return set_window_long(rt); });
API("user32", SetWindowLongW, 3) { return set_window_long(rt); });
API("user32", CallWindowProcA, 5) { rt.tail_call(rt.arg(0), {rt.arg(1), rt.arg(2), rt.arg(3), rt.arg(4)}); return 0; });
API("user32", GetMenu, 1) { return 0; });
API("user32", IsIconic, 1) { return 0; });
API("user32", LoadIconA, 2) { return 1; });
API("user32", LoadCursorA, 2) { return 1; });
API("user32", SetCursor, 1) { if (getenv("GTA_INPUT_LOG")) fprintf(stderr, "[cursor] SetCursor(%x)\n", rt.arg(0)); return 0; });
API("user32", ShowCursor, 1) { if (getenv("GTA_INPUT_LOG")) fprintf(stderr, "[cursor] ShowCursor(%d)\n", int(rt.arg(0))); return 0; });
API("user32", SetCursorPos, 2) { if (getenv("GTA_INPUT_LOG")) fprintf(stderr, "[cursor] SetCursorPos(%d,%d)\n", int(rt.arg(0)), int(rt.arg(1))); platform_game_set_cursor_pos(int(rt.arg(0)), int(rt.arg(1))); return 1; });
API("user32", ClipCursor, 1) { if (getenv("GTA_INPUT_LOG")) fprintf(stderr, "[cursor] ClipCursor(%x)\n", rt.arg(0)); platform_game_clip_cursor(rt.arg(0) != 0); return 1; });
API("user32", SetCapture, 1) { return 0; });
API("user32", ReleaseCapture, 0) { return 1; });
API("user32", SetTimer, 4) { return 1; });
API("user32", PostQuitMessage, 1) { return 0; });
API("user32", DefWindowProcA, 4) { return 0; });
API("user32", SendMessageA, 4) { return 0; });
API("user32", SetWindowTextA, 2) { return 1; });
API("user32", SetWindowPos, 7) { return 1; });
API("user32", DialogBoxParamA, 5) { return 0; });
API("user32", EndDialog, 2) { return 1; });
API("user32", GetDlgItem, 2) { return 0; });
API("user32", MapVirtualKeyA, 2) {
  uint32_t code = rt.arg(0), type = rt.arg(1);
  if (type == 0) return input_vk_to_dik(int(code));
  if (type == 1 || type == 3) return input_dik_to_vk(int(code));
  if (type == 2) return (code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') ? code : code == 0x20 ? 0x20 : 0;   // VK -> unshifted char (letters upper-case, as Win32)
  return 0;
});
API("user32", GetAsyncKeyState, 1) { return uint16_t(input_vk_state(rt.arg(0))); });
API("user32", GetKeyState, 1) { return uint16_t(input_vk_state(rt.arg(0))); });
API("user32", GetKeyboardLayout, 1) { return 0x04090409; });
API("user32", SystemParametersInfoA, 4) {
  uint32_t a = rt.arg(0), pv = rt.arg(2);
  if ((a == 0x68 /*SPI_GETWHEELSCROLLLINES*/ || a == 0x6c /*SPI_GETWHEELSCROLLCHARS*/) && pv) rt.g.at<uint32_t>(pv) = 3;   // Windows default; untouched garbage made SA-MP's lists scroll a whole page per notch
  return 1;
});
API("user32", PeekMessageA, 5) {
  platform_pump();
  rt.maybe_yield();
  auto& q = msg_queue();
  if (q.empty()) return 0;
  WinMsg m = q.front();
  if (rt.arg(4) & 1) q.pop_front();
  uint32_t p = rt.arg(0);
  rt.g.at<uint32_t>(p) = m.hwnd; rt.g.at<uint32_t>(p + 4) = m.msg; rt.g.at<uint32_t>(p + 8) = m.wp; rt.g.at<uint32_t>(p + 12) = m.lp;
  rt.g.at<uint32_t>(p + 16) = uint32_t(rt.now_ms()); rt.g.at<uint32_t>(p + 20) = 0; rt.g.at<uint32_t>(p + 24) = 0;
  return 1;
});
API("user32", TranslateMessage, 1) { return 0; });
API("user32", DispatchMessageA, 1) {
  uint32_t p = rt.arg(0);
  if (!g_wndproc) return 0;
  rt.tail_call(g_wndproc, {rt.g.at<uint32_t>(p), rt.g.at<uint32_t>(p + 4), rt.g.at<uint32_t>(p + 8), rt.g.at<uint32_t>(p + 12)});
  return 0;
});
API("user32", GetClientRect, 2) {
  uint32_t r = rt.arg(1); rt.g.at<int32_t>(r) = 0; rt.g.at<int32_t>(r + 4) = 0; rt.g.at<int32_t>(r + 8) = g_width; rt.g.at<int32_t>(r + 12) = g_height; return 1;
});
API("user32", GetWindowRect, 2) {
  uint32_t r = rt.arg(1); rt.g.at<int32_t>(r) = 0; rt.g.at<int32_t>(r + 4) = 0; rt.g.at<int32_t>(r + 8) = g_width; rt.g.at<int32_t>(r + 12) = g_height; return 1;
});
API("user32", GetWindowPlacement, 2) { memset(rt.g.ptr(rt.arg(1)) + 4, 0, 40); rt.g.at<uint32_t>(rt.arg(1)) = 44; rt.g.at<uint32_t>(rt.arg(1) + 8) = 1; return 1; });
API("user32", ClientToScreen, 2) { return 1; });
API("user32", AdjustWindowRect, 3) { return 1; });
API("user32", AdjustWindowRectEx, 4) { return 1; });
// ---- additional user32 used by the SA-MP client ---------------------------------------------------------------
API("user32", CheckDlgButton, 3) { return 1; });
API("user32", IsDlgButtonChecked, 2) { return 0; });
API("user32", SetDlgItemTextA, 3) { return 1; });
API("user32", DialogBoxIndirectParamA, 5) { return 0; });
API("user32", GetCaretBlinkTime, 0) { return 530; });
API("user32", GetKeyboardLayoutList, 2) { if (rt.arg(0) >= 1 && rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 0x04090409; return 1; });
API("user32", GetFocus, 0) { return kHwnd; });
API("user32", GetForegroundWindow, 0) { return kHwnd; });
API("user32", GetDesktopWindow, 0) { return 0x00010020; });
API("user32", IsWindowVisible, 1) { return 1; });
API("user32", IsZoomed, 1) { return 0; });
API("user32", IsWindowUnicode, 1) { return 0; });
API("user32", EnableWindow, 2) { return 1; });
API("user32", SetMenu, 2) { return 1; });
API("user32", DestroyMenu, 1) { return 1; });
API("user32", UnregisterClassA, 2) { return 1; });
API("user32", SetWindowPlacement, 2) { return 1; });
API("user32", GetSystemMetrics, 1) {
  uint32_t w = 0, h = 0;
  switch (rt.arg(0)) {
    case 0: platform_desktop_size(&w, &h); return w;      // SM_CXSCREEN
    case 1: platform_desktop_size(&w, &h); return h;      // SM_CYSCREEN
    case 4: return 19; case 5: case 6: case 45: case 46: return 1;   // caption, borders
    case 15: return 20; case 16: return g_width; case 17: return g_height; case 80: return 1;
    default: return 0;
  }
});
API("user32", GetCursorPos, 1) { rt.g.at<int32_t>(rt.arg(0)) = g_cur_x; rt.g.at<int32_t>(rt.arg(0) + 4) = g_cur_y; return 1; });
API("user32", ScreenToClient, 2) { return 1; });
API("user32", GetDC, 1) { return 0x00030000; });
API("user32", ReleaseDC, 2) { return 1; });
API("user32", SetRect, 5) { for (int i = 0; i < 4; i++) rt.g.at<uint32_t>(rt.arg(0) + 4 * i) = rt.arg(1 + i); return 1; });
API("user32", SetRectEmpty, 1) { memset(rt.g.ptr(rt.arg(0)), 0, 16); return 1; });
API("user32", InflateRect, 3) {
  int32_t* r = (int32_t*)rt.g.ptr(rt.arg(0)); int dx = int(rt.arg(1)), dy = int(rt.arg(2));
  r[0] -= dx; r[1] -= dy; r[2] += dx; r[3] += dy; return 1;
});
API("user32", OffsetRect, 3) {
  int32_t* r = (int32_t*)rt.g.ptr(rt.arg(0)); int dx = int(rt.arg(1)), dy = int(rt.arg(2));
  r[0] += dx; r[1] += dy; r[2] += dx; r[3] += dy; return 1;
});
API("user32", IntersectRect, 3) {
  int32_t* d = (int32_t*)rt.g.ptr(rt.arg(0)); int32_t* a = (int32_t*)rt.g.ptr(rt.arg(1)); int32_t* b = (int32_t*)rt.g.ptr(rt.arg(2));
  int32_t l = std::max(a[0], b[0]), t = std::max(a[1], b[1]), r = std::min(a[2], b[2]), bt = std::min(a[3], b[3]);
  if (l >= r || t >= bt) { memset(d, 0, 16); return 0; }
  d[0] = l; d[1] = t; d[2] = r; d[3] = bt; return 1;
});
API("user32", PtInRect, 3) {
  int32_t* r = (int32_t*)rt.g.ptr(rt.arg(0)); int x = int(rt.arg(1)), y = int(rt.arg(2));
  return x >= r[0] && x < r[2] && y >= r[1] && y < r[3];
});
// Clipboard: a single text format backed by the host pasteboard. CF_TEXT = 1 (ANSI), CF_UNICODETEXT = 13; the HGLOBAL is a guest heap block (GlobalLock returns it unchanged).
static std::string clip_read(Runtime& rt, uint32_t p, bool wide) {
  std::string s;
  for (uint32_t i = 0; i < 65536; i++) {
    uint32_t c = wide ? rt.g.at<uint16_t>(p + 2 * i) : rt.g.at<uint8_t>(p + i);
    if (!c) break;
    append_utf8(s, wide ? c : ansi_to_wide(uint8_t(c)));
  }
  return s;
}
API("user32", OpenClipboard, 1) { return 1; });
API("user32", CloseClipboard, 0) { return 1; });
API("user32", EmptyClipboard, 0) { return 1; });
API("user32", IsClipboardFormatAvailable, 1) { return (rt.arg(0) == 1 || rt.arg(0) == 13) && !platform_clipboard_get().empty(); });
API("user32", GetClipboardData, 1) {
  uint32_t fmt = rt.arg(0);
  if (fmt != 1 && fmt != 13) return 0;
  std::string s = platform_clipboard_get();
  if (s.empty()) return 0;
  std::u16string w;   // UTF-8 -> UTF-16 (code points above the BMP become '?')
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i]; uint32_t cp; int n;
    if (c < 0x80) { cp = c; n = 1; } else if (c < 0xe0) { cp = c & 0x1f; n = 2; } else if (c < 0xf0) { cp = c & 0xf; n = 3; } else { cp = 0x3f; n = 4; }
    for (int k = 1; k < n && i + k < s.size(); k++) if (cp != 0x3f) cp = cp << 6 | (s[i + k] & 0x3f);
    i += n;
    w += char16_t(cp > 0xffff ? 0x3f : cp);
  }
  uint32_t h;
  if (fmt == 13) {
    h = rt.g.heap_alloc(uint32_t(w.size() + 1) * 2, true);
    for (size_t i = 0; i < w.size(); i++) rt.g.at<uint16_t>(h + 2 * i) = w[i];
  } else {
    h = rt.g.heap_alloc(uint32_t(w.size() + 1), true);
    for (size_t i = 0; i < w.size(); i++) rt.g.at<uint8_t>(h + i) = wide_to_ansi(w[i]);
  }
  return h;
});
API("user32", SetClipboardData, 2) {
  uint32_t fmt = rt.arg(0), h = rt.arg(1);
  if (h && (fmt == 1 || fmt == 13)) platform_clipboard_set(clip_read(rt, h, fmt == 13));
  return h;
});
API("user32", keybd_event, 4) { return 0; });
API("user32", TranslateAcceleratorA, 3) { return 0; });
API("user32", DestroyAcceleratorTable, 1) { return 1; });
API("user32", CallNextHookEx, 4) { return 0; });
API("user32", GetIconInfo, 2) { return 0; });
API("user32", SetClassLongA, 3) { return 0; });
API("user32", GetClassLongA, 2) { return 0; });
API("user32", GetWindowTextA, 3) { const char* t = "GTA: San Andreas"; if (rt.arg(2)) strncpy((char*)rt.g.ptr(rt.arg(1)), t, rt.arg(2)); return strlen(t); });
API("user32", DefWindowProcW, 4) { return 0; });
API("user32", SendMessageW, 4) { return 0; });
API("user32", PostMessageW, 4) { win_post_message(rt.arg(1), rt.arg(2), rt.arg(3)); return 1; });
API("user32", GetMessageW, 4) {
  if (rt.cur != rt.threads[0].get()) { rt.block_until([] { return false; }); return 0; }   // a mod's own message-pump thread: no messages ever arrive for it, so park it
  return 1;
});
API("user32", PeekMessageW, 5) { return 0; });

API("user32", MessageBoxA, 4) {
  fprintf(stderr, "[MessageBox] %s: %s\n", rt.str(rt.arg(2)).c_str(), rt.str(rt.arg(1)).c_str()); return 1;
});

// ---- registry -------------------------------------------------------------------------------------
// Handles are small ints mapped to key paths. Predefined roots: HKCR 80000000, HKCU 80000001, HKLM 80000002.
static std::map<uint32_t, std::string>& regkeys() { static std::map<uint32_t, std::string> m; return m; }
static std::string root_name(uint32_t h) {
  switch (h) { case 0x80000000: return "hkcr"; case 0x80000001: return "hkcu"; case 0x80000002: return "hklm"; }
  auto it = regkeys().find(h); return it == regkeys().end() ? "" : it->second;
}
static uint32_t open_key(Runtime& rt, uint32_t parent, uint32_t subp, uint32_t outp) {
  std::string p = root_name(parent);
  std::string sub = subp ? rt.str(subp) : "";
  if (!sub.empty()) p += "\\" + lower(sub);
  static uint32_t next = 0x2000; next += 4;
  regkeys()[next] = p;
  rt.g.at<uint32_t>(outp) = next;
  return 0;
}
static void seed_registry() {
  auto& r = w32().registry;
  if (!r.empty()) return;
  r["hkcu\\software\\microsoft\\windows\\currentversion\\explorer\\shell folders\\personal"] = "C:\\Users\\player\\Documents";
  r["hkcu\\software\\microsoft\\windows\\currentversion\\explorer\\user shell folders\\personal"] = "C:\\Users\\player\\Documents";
}
API("advapi32", RegOpenKeyA, 3) { return open_key(rt, rt.arg(0), rt.arg(1), rt.arg(2)); });
API("advapi32", RegOpenKeyExA, 5) { return open_key(rt, rt.arg(0), rt.arg(1), rt.arg(4)); });
API("advapi32", RegCreateKeyExA, 9) { return open_key(rt, rt.arg(0), rt.arg(1), rt.arg(7)); });
API("advapi32", RegCloseKey, 1) { return 0; });
API("advapi32", RegQueryValueExA, 6) {
  seed_registry();
  std::string k = root_name(rt.arg(0)) + "\\" + lower(rt.str(rt.arg(1)));
  fprintf(stderr, "[win32] RegQueryValueExA %s\n", k.c_str());
  auto it = w32().registry.find(k);
  if (it == w32().registry.end()) return 2;
  const std::string& v = it->second;
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 1;  // REG_SZ
  if (rt.arg(5)) {
    uint32_t cap = rt.g.at<uint32_t>(rt.arg(5));
    if (rt.arg(4)) { if (cap < v.size() + 1) { rt.g.at<uint32_t>(rt.arg(5)) = v.size() + 1; return 234; } memcpy(rt.g.ptr(rt.arg(4)), v.c_str(), v.size() + 1); }
    rt.g.at<uint32_t>(rt.arg(5)) = v.size() + 1;
  }
  return 0;
});
API("advapi32", RegSetValueExA, 6) {
  std::string k = root_name(rt.arg(0)) + "\\" + lower(rt.str(rt.arg(1)));
  w32().registry[k] = std::string((char*)rt.g.ptr(rt.arg(4)), rt.arg(5) ? rt.arg(5) - 1 : 0);
  return 0;
});

// ---- ole32 -----------------------------------------------------------------------------------------
API("ole32", CoInitialize, 1) { return 0; });
API("ole32", CoUninitialize, 0) { return 0; });
uint32_t dshow_create(Runtime& rt, uint32_t clsid);
uint32_t dinput_cocreate(Runtime& rt, uint32_t clsid, uint32_t riid);   // dinput_joy.cpp
API("ole32", CoCreateInstance, 5) {
  if (uint32_t o = dinput_cocreate(rt, rt.arg(0), rt.arg(3))) { rt.g.at<uint32_t>(rt.arg(4)) = o; return 0; }
  if (uint32_t o = dshow_create(rt, rt.arg(0))) { rt.g.at<uint32_t>(rt.arg(4)) = o; return 0; }
  uint8_t* c = rt.g.ptr(rt.arg(0));
  fprintf(stderr, "[win32] CoCreateInstance CLSID {%08x-%04x-%04x-...} -> REGDB_E_CLASSNOTREG\n", *(uint32_t*)c, *(uint16_t*)(c + 4), *(uint16_t*)(c + 6));
  return 0x80040154;
});

// ---- winmm ------------------------------------------------------------------------------------------
API("winmm", timeBeginPeriod, 1) { return 0; });
API("winmm", timeEndPeriod, 1) { return 0; });
API("winmm", timeGetTime, 0) { rt.maybe_yield(); return uint32_t(rt.now_ms()) + 600000; });
API("winmm", timeGetDevCaps, 2) { rt.g.at<uint32_t>(rt.arg(0)) = 1; rt.g.at<uint32_t>(rt.arg(0) + 4) = 1000000; return 0; });

}  // namespace gta
