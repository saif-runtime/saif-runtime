// DirectInput8 (Unicode) joystick devices on top of host SDL joysticks. libfpv bundles SDL3 whose Windows joystick code enumerates game controllers through
// IDirectInput8W, reads them with SetDataFormat(DIJOYSTATE2)/GetDeviceState, and takes the radio (EdgeTX/OpenTX "USB Joystick (HID)") that way.
#include <SDL3/SDL.h>

#include <cstring>
#include <map>
#include <vector>

#include "com.h"
#include "win32.h"

namespace gta {

static ComDef IDirectInput8W("dinput8", "IDirectInput8W", {
  "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus", "RunControlPanel", "Initialize",
  "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices"});
static ComDef IDirectInputDevice8W("dinput8", "IDirectInputDevice8W", {
  "QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty", "SetProperty", "Acquire", "Unacquire",
  "GetDeviceState", "GetDeviceData", "SetDataFormat", "SetEventNotification", "SetCooperativeLevel", "GetObjectInfo",
  "GetDeviceInfo", "RunControlPanel", "Initialize", "CreateEffect", "EnumEffects", "GetEffectInfo", "GetForceFeedbackState",
  "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape", "Poll", "SendDeviceData", "EnumEffectsInFile",
  "WriteEffectToFile", "BuildActionMap", "SetActionMap", "GetImageInfo"});

namespace {

struct Joy { SDL_JoystickID id = 0; SDL_Joystick* js = nullptr; int lo = 0, hi = 65535; };
std::map<uint32_t, Joy> g_joys;   // COM object -> joystick

std::vector<SDL_JoystickID> host_joysticks() {
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
  static bool inited = false;
  if (!inited) { inited = true; if (!SDL_InitSubSystem(SDL_INIT_JOYSTICK)) fprintf(stderr, "[dinput] SDL joystick init failed: %s\n", SDL_GetError()); }
  SDL_UpdateJoysticks();
  std::vector<SDL_JoystickID> out;
  int n = 0;
  if (SDL_JoystickID* ids = SDL_GetJoysticks(&n)) { out.assign(ids, ids + n); SDL_free(ids); }
  return out;
}
void put_w(Runtime& rt, uint32_t dst, uint32_t cap, const char* s) {
  uint32_t n = 0;
  for (; s && s[n] && n + 1 < cap; n++) rt.g.at<uint16_t>(dst + 2 * n) = (uint8_t)s[n];
  rt.g.at<uint16_t>(dst + 2 * n) = 0;
}
void put_guid(Runtime& rt, uint32_t a, uint32_t d1, uint16_t d2, uint16_t d3, std::initializer_list<uint8_t> d4) {
  rt.g.at<uint32_t>(a) = d1; rt.g.at<uint16_t>(a + 4) = d2; rt.g.at<uint16_t>(a + 6) = d3;
  int i = 0; for (uint8_t b : d4) rt.g.at<uint8_t>(a + 8 + i++) = b;
}
void put_dinput_guid(Runtime& rt, uint32_t a, uint32_t d1) { put_guid(rt, a, d1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}); }

// DIDEVICEINSTANCEW, 1100 bytes
void fill_instance(Runtime& rt, uint32_t p, SDL_JoystickID id, int index) {
  memset(rt.g.ptr(p), 0, 1100);
  rt.g.at<uint32_t>(p) = 1100;
  put_guid(rt, p + 4, 0x1000u + id, 0x0000, 0x0000, {0, 0, 0, 0, 0, 0, 0, 0});   // instance
  uint32_t vid = SDL_GetJoystickVendorForID(id), pid = SDL_GetJoystickProductForID(id);
  put_guid(rt, p + 20, (pid << 16) | vid, 0x0000, 0x0000, {0x00, 0x00, 0x50, 0x49, 0x44, 0x56, 0x49, 0x44});   // "PIDVID"
  rt.g.at<uint32_t>(p + 36) = 0x14 | (1 << 8) | 0x10000;   // DI8DEVTYPE_JOYSTICK, STANDARD, DIDEVTYPE_HID (SDL only accepts HID devices)
  const char* name = SDL_GetJoystickNameForID(id);
  put_w(rt, p + 40, 260, name ? name : "USB Joystick");
  put_w(rt, p + 40 + 520, 260, name ? name : "USB Joystick");
  rt.g.at<uint16_t>(p + 1096 - 4) = 1; rt.g.at<uint16_t>(p + 1096 - 2) = 4;   // wUsagePage generic desktop, wUsage joystick
  (void)index;
}

int axes_of(Joy& j) { return std::min(8, j.js ? SDL_GetNumJoystickAxes(j.js) : 0); }

}  // namespace

// Hooked into DirectInput8Create (dinput.cpp): riid of IDirectInput8W?
bool dinput_riid_is_wide(Runtime& rt, uint32_t riid) { return riid && rt.g.at<uint32_t>(riid) == 0xBF798031; }
uint32_t dinput_new_wide(Runtime& rt) { fprintf(stderr, "[dinput] IDirectInput8W created (%zu host joysticks)\n", host_joysticks().size()); return com_new(rt, "IDirectInput8W"); }

// CoCreateInstance(CLSID_DirectInput8, IID_IDirectInput8W/A): SDL creates DirectInput this way instead of calling DirectInput8Create.
uint32_t dinput_cocreate(Runtime& rt, uint32_t clsid, uint32_t riid) {
  if (!clsid || rt.g.at<uint32_t>(clsid) != 0x25E609E4) return 0;
  return dinput_riid_is_wide(rt, riid) ? dinput_new_wide(rt) : 0;
}

COM_METHOD("dinput8", IDirectInput8W, Initialize, 2) { return 0; });
COM_METHOD("dinput8", IDirectInput8W, EnumDevices, 4) {
  uint32_t type = rt.arg(1), cb = rt.arg(2), ref = rt.arg(3);
  if (type != 0 && type != 4) return 0;   // DI8DEVCLASS_ALL / GAMECTRL
  fprintf(stderr, "[dinput] EnumDevices(type %u)\n", type);
  uint32_t buf = rt.g.heap_alloc(1100);
  int i = 0;
  for (SDL_JoystickID id : host_joysticks()) {
    fill_instance(rt, buf, id, i++);
    if (!rt.call_guest(cb, {buf, ref})) break;
  }
  rt.g.heap_free(buf);
  return 0;
});
COM_METHOD("dinput8", IDirectInput8W, CreateDevice, 3) {
  uint32_t guid = rt.arg(1), out = rt.arg(2);
  uint32_t d1 = rt.g.at<uint32_t>(guid);
  if (d1 < 0x1000) return 0x80070057;
  SDL_JoystickID id = d1 - 0x1000;
  Joy j; j.id = id; j.js = SDL_OpenJoystick(id);
  if (!j.js) { fprintf(stderr, "[dinput] cannot open joystick %u: %s\n", id, SDL_GetError()); return 0x80004005; }
  uint32_t obj = com_new(rt, "IDirectInputDevice8W");
  g_joys[obj] = j;
  fprintf(stderr, "[dinput] joystick '%s': %d axes, %d buttons, %d hats\n", SDL_GetJoystickName(j.js), SDL_GetNumJoystickAxes(j.js), SDL_GetNumJoystickButtons(j.js), SDL_GetNumJoystickHats(j.js));
  rt.g.at<uint32_t>(out) = obj;
  return 0;
});

#define DEV(m, n) COM_METHOD("dinput8", IDirectInputDevice8W, m, n)
DEV(SetDataFormat, 1) { return 0; });
DEV(SetCooperativeLevel, 2) { return 0; });
DEV(SetEventNotification, 1) { return 0; });
DEV(Acquire, 0) { return 0; });
DEV(Unacquire, 0) { return 0; });
DEV(Poll, 0) { return 0; });
DEV(Initialize, 3) { return 0; });
DEV(GetProperty, 2) {   // guid arguments are MAKEDIPROP(n): the pointer value is the property number
  auto it = g_joys.find(rt.arg(0)); if (it == g_joys.end()) return 0x80004005;
  Joy& j = it->second; uint32_t prop = rt.arg(1), h = rt.arg(2);
  const char* name = SDL_GetJoystickName(j.js);
  switch (prop) {
    case 24: rt.g.at<uint32_t>(h + 16) = SDL_GetJoystickVendor(j.js) | (uint32_t(SDL_GetJoystickProduct(j.js)) << 16); return 0;   // DIPROP_VIDPID
    case 14: case 13: put_w(rt, h + 16, 260, name ? name : "USB Joystick"); return 0;                                              // PRODUCTNAME / INSTANCENAME
    case 12: {                                                                                                                      // GUIDANDPATH
      memset(rt.g.ptr(h + 16), 0, 16);
      char path[128]; snprintf(path, sizeof path, "\\\\?\\hid#vid_%04x&pid_%04x#saif%u#{4d1e55b2-f16f-11cf-88cb-001111000030}", SDL_GetJoystickVendor(j.js), SDL_GetJoystickProduct(j.js), j.id);
      put_w(rt, h + 32, 260, path); return 0; }
    case 5: case 7: case 9: rt.g.at<uint32_t>(h + 16) = 0; return 0;   // DEADZONE, FFGAIN, AUTOCENTER
    case 1: rt.g.at<uint32_t>(h + 16) = 0; return 0;                   // BUFFERSIZE
    case 4: rt.g.at<int32_t>(h + 16) = j.lo; rt.g.at<int32_t>(h + 20) = j.hi; return 0;
    default: return 0x80004001;
  }
});
DEV(SendForceFeedbackCommand, 1) { return 0x80004001; });
DEV(CreateEffect, 4) { return 0x80004001; });
DEV(EnumEffects, 3) { return 0; });
DEV(Escape, 1) { return 0x80004001; });
DEV(GetDeviceData, 4) { if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0; return 0; });
DEV(SetProperty, 2) {   // DIPROP_RANGE (guid value 4): remember the range every axis is reported in
  uint32_t guid = rt.arg(1), hdr = rt.arg(2);
  if (guid == 1) return 2;   // DIPROP_BUFFERSIZE: DI_POLLEDDEVICE, SDL then polls GetDeviceState instead of reading buffered data
  auto it = g_joys.find(rt.arg(0));
  if (it != g_joys.end() && guid == 4 && hdr) { it->second.lo = rt.g.at<int32_t>(hdr + 16); it->second.hi = rt.g.at<int32_t>(hdr + 20); }
  return 0;
});
DEV(GetCapabilities, 1) {
  uint32_t p = rt.arg(1); auto it = g_joys.find(rt.arg(0));
  if (it == g_joys.end()) return 0x80004005;
  Joy& j = it->second;
  memset(rt.g.ptr(p + 4), 0, rt.g.at<uint32_t>(p) - 4);
  rt.g.at<uint32_t>(p + 4) = 1;                                    // DIDC_ATTACHED
  rt.g.at<uint32_t>(p + 8) = 0x14 | (1 << 8) | 0x10000;
  rt.g.at<uint32_t>(p + 12) = axes_of(j);
  rt.g.at<uint32_t>(p + 16) = std::min(128, SDL_GetNumJoystickButtons(j.js));
  rt.g.at<uint32_t>(p + 20) = std::min(4, SDL_GetNumJoystickHats(j.js));
  return 0;
});
DEV(GetDeviceInfo, 1) {
  auto it = g_joys.find(rt.arg(0)); if (it == g_joys.end()) return 0x80004005;
  fill_instance(rt, rt.arg(1), it->second.id, 0); return 0;
});
DEV(EnumObjects, 3) {   // DIDEVICEOBJECTINSTANCEW, 576 bytes: axes, buttons, POVs
  auto it = g_joys.find(rt.arg(0)); if (it == g_joys.end()) return 0x80004005;
  Joy& j = it->second; uint32_t cb = rt.arg(1), ref = rt.arg(2), flags = rt.arg(3);
  uint32_t o = rt.g.heap_alloc(576);
  static const uint32_t axis_guid[8] = {0xA36D02E0, 0xA36D02E1, 0xA36D02E2, 0xA36D02F4, 0xA36D02F5, 0xA36D02F6, 0xA36D02E4, 0xA36D02E4};
  static const char* axis_name[8] = {"X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation", "Slider", "Slider"};
  bool go = true;
  auto emit = [&](uint32_t guid1, uint32_t ofs, uint32_t type, const char* name) {
    if (!go) return;
    memset(rt.g.ptr(o), 0, 576);
    rt.g.at<uint32_t>(o) = 576;
    put_dinput_guid(rt, o + 4, guid1);
    rt.g.at<uint32_t>(o + 20) = ofs; rt.g.at<uint32_t>(o + 24) = type;
    put_w(rt, o + 32, 260, name);
    go = rt.call_guest(cb, {o, ref}) != 0;
  };
  if (flags == 0 || (flags & 0x3)) for (int a = 0; a < axes_of(j); a++) emit(axis_guid[a], a < 6 ? a * 4 : 24 + (a - 6) * 4, 0x02 | (a << 8), axis_name[a]);
  if (flags == 0 || (flags & 0x0c)) for (int b = 0; b < std::min(128, SDL_GetNumJoystickButtons(j.js)); b++) { char n[16]; snprintf(n, sizeof n, "Button %d", b); emit(0xA36D02F0, 48 + b, 0x04 | (b << 8), n); }
  if (flags == 0 || (flags & 0x10)) for (int h = 0; h < std::min(4, SDL_GetNumJoystickHats(j.js)); h++) emit(0xA36D02F2, 32 + h * 4, 0x10 | (h << 8), "Hat Switch");
  rt.g.heap_free(o);
  return 0;
});
DEV(GetDeviceState, 2) {   // DIJOYSTATE2 (272 bytes)
  auto it = g_joys.find(rt.arg(0)); uint32_t n = rt.arg(1), buf = rt.arg(2);
  memset(rt.g.ptr(buf), 0, n);
  if (it == g_joys.end()) return 0x80004005;
  Joy& j = it->second;
  if (n >= 176) {
    for (int a = 0; a < axes_of(j); a++) {
      int v = SDL_GetJoystickAxis(j.js, a);   // -32768..32767
      int out = j.lo + int((int64_t(v) + 32768) * (j.hi - j.lo) / 65535);
      rt.g.at<int32_t>(buf + (a < 6 ? a * 4 : 24 + (a - 6) * 4)) = out;
    }
    for (int h = 0; h < 4; h++) {
      uint32_t pov = 0xffffffff;
      if (h < SDL_GetNumJoystickHats(j.js)) {
        uint8_t m = SDL_GetJoystickHat(j.js, h);
        static const int deg[16] = {-1, 0, 9000, 4500, 18000, -1, 13500, -1, 27000, 31500, -1, -1, 22500, -1, -1, -1};
        pov = (uint32_t)deg[m & 15];
      }
      rt.g.at<uint32_t>(buf + 32 + 4 * h) = pov;
    }
    for (int b = 0; b < std::min(128, SDL_GetNumJoystickButtons(j.js)); b++) rt.g.at<uint8_t>(buf + 48 + b) = SDL_GetJoystickButton(j.js, b) ? 0x80 : 0;
  }
  return 0;
});

}  // namespace gta
