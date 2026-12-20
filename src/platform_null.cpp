#include "platform.h"
namespace gta {
void platform_set_window_size(uint32_t w, uint32_t h, bool) { win_set_client_size(w, h); }
void platform_present_done() {}
void platform_pump() {}
void* platform_metal_layer() { return nullptr; }
void platform_drawable_size(uint32_t* w, uint32_t* h) { *w = 800; *h = 600; }
bool platform_quit_requested() { return false; }
void platform_window_fill_size(uint32_t* w, uint32_t* h) { *w = 1920; *h = 1080; }
void platform_desktop_size(uint32_t* w, uint32_t* h) { *w = 1920; *h = 1080; }
void platform_game_clip_cursor(bool) {}
void platform_game_set_cursor_pos(int, int) {}
void platform_clipboard_set(const std::string&) {}
std::string platform_clipboard_get() { return ""; }
}  // namespace gta
