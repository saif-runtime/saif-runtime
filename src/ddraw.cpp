// ddraw: SA only probes the display adapter (video memory, identifier) through IDirectDraw7.
#include <cstring>

#include "com.h"

namespace gta {

static ComDef IDirectDraw7("ddraw", "IDirectDraw7", {
  "QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette", "CreateSurface", "DuplicateSurface",
  "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface", "GetCaps", "GetDisplayMode", "GetFourCCCodes", "GetGDISurface",
  "GetMonitorFrequency", "GetScanLine", "GetVerticalBlankStatus", "Initialize", "RestoreDisplayMode", "SetCooperativeLevel",
  "SetDisplayMode", "WaitForVerticalBlank", "GetAvailableVidMem", "GetSurfaceFromDC", "RestoreAllSurfaces",
  "TestCooperativeLevel", "GetDeviceIdentifier", "StartModeTest", "EvaluateMode"});

API("ddraw", DirectDrawCreateEx, 4) {
  rt.g.at<uint32_t>(rt.arg(1)) = com_new(rt, "IDirectDraw7");
  return 0;
});
COM_METHOD("ddraw", IDirectDraw7, SetCooperativeLevel, 2) { return 0; });
COM_METHOD("ddraw", IDirectDraw7, GetAvailableVidMem, 3) {
  if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = 0x40000000;  // report 1 GB total / free
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 0x3c000000;
  return 0;
});
COM_METHOD("ddraw", IDirectDraw7, GetDeviceIdentifier, 2) {
  uint32_t p = rt.arg(1);  // DDDEVICEIDENTIFIER2: szDriver[512] szDescription[512] liDriverVersion(8) vendor device subsys rev
  memset(rt.g.ptr(p), 0, 1100);
  strcpy((char*)rt.g.ptr(p), "applegpu.dll");
  strcpy((char*)rt.g.ptr(p + 512), "Apple GPU (Metal)");
  rt.g.at<uint32_t>(p + 1024 + 8) = 0x106b;
  return 0;
});
COM_METHOD("ddraw", IDirectDraw7, GetCaps, 2) { return 0; });

}  // namespace gta
