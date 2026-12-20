// dinput8: keyboard + mouse devices (joystick enumeration reports none for now). State comes from the input layer.
#include <cstring>

#include "com.h"
#include "input.h"

namespace gta {

static ComDef IDirectInput8A("dinput8", "IDirectInput8A", {
  "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus", "RunControlPanel", "Initialize",
  "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices"});
static ComDef IDirectInputDevice8A("dinput8", "IDirectInputDevice8A", {
  "QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty", "SetProperty", "Acquire", "Unacquire",
  "GetDeviceState", "GetDeviceData", "SetDataFormat", "SetEventNotification", "SetCooperativeLevel", "GetObjectInfo",
  "GetDeviceInfo", "RunControlPanel", "Initialize", "CreateEffect", "EnumEffects", "GetEffectInfo", "GetForceFeedbackState",
  "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape", "Poll", "SendDeviceData", "EnumEffectsInFile",
  "WriteEffectToFile", "BuildActionMap", "SetActionMap", "GetImageInfo"});

bool dinput_riid_is_wide(Runtime& rt, uint32_t riid);   // dinput_joy.cpp
uint32_t dinput_new_wide(Runtime& rt);
API("dinput8", DirectInput8Create, 5) {
  rt.g.at<uint32_t>(rt.arg(3)) = dinput_riid_is_wide(rt, rt.arg(2)) ? dinput_new_wide(rt) : com_new(rt, "IDirectInput8A");
  return 0;
});

enum { DEV_KEYBOARD = 1, DEV_MOUSE = 2 };

COM_METHOD("dinput8", IDirectInput8A, CreateDevice, 3) {
  uint32_t guid = rt.arg(1);
  uint32_t d0 = rt.g.at<uint32_t>(guid);
  int type = d0 == 0x6F1D2B61 ? DEV_KEYBOARD : d0 == 0x6F1D2B60 ? DEV_MOUSE : 0;
  if (!type) return 0x80070057;  // E_INVALIDARG: no other devices
  rt.g.at<uint32_t>(rt.arg(2)) = com_new(rt, "IDirectInputDevice8A", type);
  if (type == DEV_MOUSE) input_set_ready();
  return 0;
});
COM_METHOD("dinput8", IDirectInput8A, EnumDevices, 4) { return 0; });  // no joysticks (yet)
COM_METHOD("dinput8", IDirectInputDevice8A, SetDataFormat, 1) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, SetCooperativeLevel, 2) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, SetProperty, 2) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, Acquire, 0) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, Unacquire, 0) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, Poll, 0) { return 0; });
COM_METHOD("dinput8", IDirectInputDevice8A, GetCapabilities, 1) {
  uint32_t p = rt.arg(1), sz = rt.g.at<uint32_t>(p);
  memset(rt.g.ptr(p + 4), 0, sz - 4);
  rt.g.at<uint32_t>(p + 4) = 1;  // DIDC_ATTACHED
  return 0;
});
COM_METHOD("dinput8", IDirectInputDevice8A, GetDeviceState, 2) {
  uint32_t type = com_user0(rt, rt.arg(0)), n = rt.arg(1), buf = rt.arg(2);
  memset(rt.g.ptr(buf), 0, n);
  if (type == DEV_KEYBOARD) input_fill_keyboard(rt.g.ptr(buf), n);
  else {
    input_fill_mouse(rt.g.ptr(buf), n);
    static const bool log = getenv("GTA_INPUT_LOG") != nullptr;
    static unsigned polls = 0;
    if (log && n > 12 && rt.g.ptr(buf)[12] && ++polls % 30 == 1) fprintf(stderr, "[input] mouse poll n=%u buttons=%02x %02x %02x game NewMouseState.lmb=%02x\n", n, rt.g.ptr(buf)[12], rt.g.ptr(buf)[13], rt.g.ptr(buf)[14], rt.g.at<uint8_t>(0xb73418));
  }
  return 0;
});
COM_METHOD("dinput8", IDirectInputDevice8A, GetDeviceData, 4) {
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0;  // no buffered events
  return 0;
});

}  // namespace gta
