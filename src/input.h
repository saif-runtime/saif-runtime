#pragma once
#include <cstddef>
#include <cstdint>

namespace gta {
// Fill a DirectInput keyboard state (256 bytes, 0x80 = down, indexed by DIK code).
void input_fill_keyboard(uint8_t* buf, size_t n);
// Fill DIMOUSESTATE2: lX, lY, lZ (relative since last call), then 8 button bytes.
void input_fill_mouse(uint8_t* buf, size_t n);
// Win32 GetKeyState: high bit set while the virtual key is down.
int16_t input_vk_state(int vk);

// Fed by the platform layer.
void input_key(int sdl_scancode, bool down);
void input_mouse_motion(float dx, float dy);
void input_mouse_button(int sdl_button, bool down);
void input_mouse_wheel(float dy);
void input_focus_lost();
// The game's activation handler touches its DirectInput mouse; hold activation messages until it exists.
void input_set_ready();
bool input_is_ready();
int input_sdl_to_dik(int sdl_scancode);
int input_sdl_to_vk(int sdl_scancode);
int input_vk_to_dik(int vk);   // MapVirtualKey VK->scan (DirectInput scan codes == PC set 1)
int input_dik_to_vk(int dik);
}  // namespace gta
