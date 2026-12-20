// user32/gdi32/other Win32 entry points that MinGW-built mods (GTASA.FPV, libfpv) import; most are thin wrappers over existing handlers or harmless stubs.
#include <cstring>

#include "guest.h"
#include "win32.h"

namespace gta {

API("user32", GetWindowThreadProcessId, 2) {
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 4;   // same pid GetCurrentProcessId reports
  return rt.threads.empty() ? 0 : rt.threads[0]->id;   // every window belongs to the main thread
});
API("user32", MapVirtualKeyExW, 3) { return api_table().at("user32!MapVirtualKeyA").fn(rt); });
API("user32", MapVirtualKeyW, 2) { return api_table().at("user32!MapVirtualKeyA").fn(rt); });

}  // namespace gta

namespace gta {
API("kernel32", CreateWaitableTimerExW, 4) { KObj o; o.type = KObj::Timer; o.manual = rt.arg(2) & 1; return w32().new_handle(o); });   // (attrs, name, flags (1 = manual reset), access)
}  // namespace gta

namespace gta {
API("kernel32", InitializeSRWLock, 1) { rt.g.at<uint32_t>(rt.arg(0)) = 0; return 0; });
}  // namespace gta

// Stubs for imports of libfpv/GTASA.FPV that only matter for its own windowing/IME/GL code paths (the overlay renders to a texture): benign return values, stdcall arg counts from MSDN.
namespace gta {
#define STUB(dll, name, nargs, val) API(dll, name, nargs) { return uint32_t(val); })
STUB("user32", AttachThreadInput, 3, 1);
STUB("user32", BeginPaint, 2, 0x30000);
STUB("user32", CallWindowProcW, 5, 0);
STUB("user32", ChangeDisplaySettingsExW, 5, 0);
STUB("user32", CreateIconFromResource, 4, 469762064);
STUB("user32", CreateIconFromResourceEx, 7, 469762064);
STUB("user32", CreateIconIndirect, 1, 469762064);
STUB("user32", DestroyCursor, 1, 1);
STUB("user32", DestroyIcon, 1, 1);
STUB("user32", DialogBoxIndirectParamW, 5, 0);
STUB("user32", DispatchMessageW, 1, 0);
STUB("user32", DrawTextW, 5, 0);
STUB("user32", EndPaint, 2, 1);
STUB("user32", EnumClipboardFormats, 1, 0);
STUB("user32", EnumDisplayDevicesW, 4, 0);
STUB("user32", EnumWindows, 2, 1);
STUB("user32", FlashWindowEx, 1, 0);
STUB("user32", GetClassInfoExW, 3, 0);
STUB("user32", GetClipboardFormatNameA, 3, 0);
STUB("user32", GetClipboardSequenceNumber, 0, 1);
STUB("user32", GetClipCursor, 1, 0);
STUB("user32", GetDoubleClickTime, 0, 500);
STUB("user32", GetMessageExtraInfo, 0, 0);
STUB("user32", GetMessagePos, 0, 0);
STUB("user32", GetMessageTime, 0, 0);
STUB("user32", GetPropW, 2, 0);
STUB("user32", GetQueueStatus, 1, 0);
STUB("user32", GetRawInputBuffer, 3, 0);
STUB("user32", GetRawInputData, 5, 0xffffffff);
STUB("user32", GetRawInputDeviceInfoA, 4, 0xffffffff);
STUB("user32", GetRawInputDeviceList, 3, 0);
STUB("user32", GetUpdateRect, 3, 0);
STUB("user32", GetWindowTextLengthW, 1, 0);
STUB("user32", GetWindowTextW, 3, 0);
STUB("user32", KillTimer, 2, 1);
STUB("user32", LoadCursorW, 2, 469762064);
STUB("user32", PostThreadMessageW, 4, 1);
STUB("user32", RegisterClassExA, 1, 0xc001);
STUB("user32", RegisterClassExW, 1, 0xc001);
STUB("user32", RegisterClassW, 1, 0xc001);
STUB("user32", RegisterClipboardFormatW, 1, 0xc100);
STUB("user32", RegisterDeviceNotificationW, 3, 469762064);
STUB("user32", RegisterRawInputDevices, 3, 1);
STUB("user32", RegisterWindowMessageA, 1, 0xc200);
STUB("user32", SetActiveWindow, 1, 0);
STUB("user32", SetLayeredWindowAttributes, 4, 1);
STUB("user32", SetParent, 2, 0);
STUB("user32", SetPropW, 3, 1);
STUB("user32", SetWindowRgn, 3, 1);
STUB("user32", SetWindowsHookExW, 4, 469762064);
STUB("user32", SetWindowTextW, 2, 1);
STUB("user32", ToUnicode, 6, 0);
STUB("user32", TrackMouseEvent, 1, 1);
STUB("user32", UnhookWindowsHookEx, 1, 1);
STUB("user32", UnregisterClassW, 2, 1);
STUB("user32", UnregisterDeviceNotification, 1, 1);
STUB("user32", ValidateRect, 2, 1);
STUB("user32", RemovePropW, 2, 0);
STUB("gdi32", BitBlt, 9, 1);
STUB("gdi32", ChoosePixelFormat, 2, 1);
STUB("gdi32", CombineRgn, 4, 2);
STUB("gdi32", CreateBitmap, 5, 469762064);
STUB("gdi32", CreateCompatibleBitmap, 3, 469762064);
STUB("gdi32", CreateDCW, 4, 469762064);
STUB("gdi32", CreateFontIndirectW, 1, 469762064);
STUB("gdi32", CreateRectRgn, 4, 469762064);
STUB("gdi32", DescribePixelFormat, 4, 0);
STUB("gdi32", GetICMProfileW, 3, 0);
STUB("gdi32", GetPixelFormat, 1, 1);
STUB("gdi32", GetTextMetricsW, 2, 0);
STUB("gdi32", SetPixel, 4, 0);
STUB("gdi32", SetPixelFormat, 3, 1);
STUB("gdi32", SwapBuffers, 1, 1);
STUB("imm32", ImmAssociateContext, 2, 0);
STUB("imm32", ImmGetCandidateListW, 4, 0);
STUB("imm32", ImmGetCompositionFontW, 2, 0);
STUB("imm32", ImmGetCompositionStringW, 4, 0);
STUB("imm32", ImmGetContext, 1, 0);
STUB("imm32", ImmGetIMEFileNameA, 3, 0);
STUB("imm32", ImmNotifyIME, 4, 0);
STUB("imm32", ImmReleaseContext, 2, 1);
STUB("imm32", ImmSetCandidateWindow, 2, 0);
STUB("imm32", ImmSetCompositionStringW, 6, 0);
STUB("imm32", ImmSetCompositionWindow, 2, 0);
STUB("oleaut32", SysFreeString, 1, 0);
STUB("setupapi", CM_Get_Device_IDA, 4, 0x13);
STUB("setupapi", CM_Get_Parent, 3, 0x13);
STUB("setupapi", CM_Locate_DevNodeA, 3, 0x13);
STUB("setupapi", SetupDiDestroyDeviceInfoList, 1, 1);
STUB("setupapi", SetupDiEnumDeviceInfo, 3, 0);
STUB("setupapi", SetupDiGetClassDevsA, 4, 0xffffffff);
STUB("setupapi", SetupDiGetDeviceInstanceIdA, 5, 0);
STUB("setupapi", SetupDiGetDeviceRegistryPropertyW, 7, 0);
STUB("ole32", CLSIDFromString, 2, 0x800401f3);
STUB("ole32", CoInitializeEx, 2, 0);
STUB("ole32", OleInitialize, 1, 0);
STUB("ole32", OleUninitialize, 0, 0);
STUB("ole32", PropVariantClear, 1, 0);
STUB("ole32", RegisterDragDrop, 2, 0);
STUB("ole32", ReleaseStgMedium, 1, 0);
STUB("ole32", RevokeDragDrop, 1, 0);
STUB("shell32", DragAcceptFiles, 2, 0);
STUB("shell32", DragFinish, 1, 0);
STUB("shell32", DragQueryFileW, 4, 0);
STUB("shell32", ShellExecuteW, 6, 33);
STUB("advapi32", RegOpenKeyExW, 5, 2);
STUB("advapi32", RegQueryValueExW, 6, 2);
STUB("version", GetFileVersionInfoSizeA, 2, 0);
STUB("version", GetFileVersionInfoA, 4, 0);
STUB("version", VerQueryValueA, 4, 0);
#undef STUB
API("user32", GetMessageA, 4) { return api_table().at("user32!GetMessageW").fn(rt); });
API("user32", SystemParametersInfoW, 4) { return api_table().at("user32!SystemParametersInfoA").fn(rt); });
API("user32", MsgWaitForMultipleObjects, 5) {   // (n, handles, waitAll, ms, mask): nothing posts messages to the helper threads that call it, so this is a timed wait
  if (rt.cur->timed_out) { rt.cur->timed_out = false; return 258; }
  uint32_t ms = rt.arg(3);
  rt.block_until([] { return false; }, ms == 0xffffffff ? -1 : int64_t(ms));
  return 258;
});
}  // namespace gta

// hid.dll: SDL's HIDAPI/raw-input joystick code probes it; no HID devices exist for the guest (the radio comes in through DirectInput, see dinput_joy.cpp).
namespace gta {
API("hid", HidD_GetHidGuid, 1) {
  uint32_t g = rt.arg(0);
  rt.g.at<uint32_t>(g) = 0x4D1E55B2; rt.g.at<uint16_t>(g + 4) = 0xF16F; rt.g.at<uint16_t>(g + 6) = 0x11CF;
  const uint8_t d4[8] = {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}; memcpy(rt.g.ptr(g + 8), d4, 8);
  return 0;
});
#define HIDSTUB(name, n) API("hid", name, n) { return 0; })
HIDSTUB(HidD_FreePreparsedData, 1); HIDSTUB(HidD_GetAttributes, 2); HIDSTUB(HidD_GetFeature, 3); HIDSTUB(HidD_GetIndexedString, 4);
HIDSTUB(HidD_GetInputReport, 3); HIDSTUB(HidD_GetManufacturerString, 3); HIDSTUB(HidD_GetPreparsedData, 2); HIDSTUB(HidD_GetProductString, 3);
HIDSTUB(HidD_GetSerialNumberString, 3); HIDSTUB(HidD_SetFeature, 3); HIDSTUB(HidD_SetNumInputBuffers, 2); HIDSTUB(HidD_SetOutputReport, 3);
HIDSTUB(HidP_GetButtonCaps, 4); HIDSTUB(HidP_GetCaps, 2); HIDSTUB(HidP_GetData, 5); HIDSTUB(HidP_GetValueCaps, 4); HIDSTUB(HidP_MaxDataListLength, 2);
#undef HIDSTUB
}  // namespace gta

namespace gta {
API("kernel32", SetThreadDescription, 2) { return 0; });   // HRESULT S_OK
}  // namespace gta

// dbghelp: ModLoader's crash reporter walks its own stack and resolves symbols; these fail gracefully
// so the report it writes falls back to raw addresses (a guest fault ends in Saif's host dump anyway).
namespace gta {
API("dbghelp", SymInitialize, 3) { return 1; });
API("dbghelp", SymSetOptions, 1) { return 0; });
API("dbghelp", SymFromAddr, 4) { return 0; });
API("dbghelp", SymCleanup, 1) { return 1; });
API("dbghelp", StackWalk64, 9) { return 0; });
}  // namespace gta
