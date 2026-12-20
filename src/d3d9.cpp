// Direct3D 9 layer: guest-visible COM objects, state tracking, resource memory. Drawing goes to the Gfx backend.
#include "d3d9.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "com.h"
#include "devserver.h"
#include "jit.h"
#include "platform.h"
#include "win32.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

namespace gta {

// ---- formats ---------------------------------------------------------------------------------
bool fmt_is_compressed(uint32_t f) { return f >= F_DXT1 && f <= F_DXT5; }
uint32_t fmt_bytes(uint32_t f) {
  switch (f) {
    case F_DXT1: return 8;
    case F_DXT2: case F_DXT3: case F_DXT4: case F_DXT5: return 16;
    case F_A8R8G8B8: case F_X8R8G8B8: case F_A8B8G8R8: case F_X8B8G8R8: case F_D24S8: case F_D24X8: case F_D32: return 4;
    case 20: return 3;
    case F_R5G6B5: case F_X1R5G5B5: case F_A1R5G5B5: case F_A4R4G4B4: case F_X4R4G4B4: case F_A8L8: case F_V8U8: case F_D16: return 2;
    case F_A8: case F_L8: case F_P8: return 1;
    case 111: return 2; case 112: return 4; case 113: return 8; case 114: return 4; case 115: return 8; case 116: return 16;
    default: return 4;
  }
}
uint32_t level_pitch(uint32_t f, uint32_t w) {
  if (fmt_is_compressed(f)) return ((w + 3) / 4) * fmt_bytes(f);
  return w * fmt_bytes(f);
}
uint32_t level_size(uint32_t f, uint32_t w, uint32_t h) {
  if (fmt_is_compressed(f)) return level_pitch(f, w) * ((h + 3) / 4);
  return level_pitch(f, w) * h;
}

// ---- global D3D state --------------------------------------------------------------------------
static std::vector<D3DObj>& objs() { static std::vector<D3DObj> v(1); return v; }
D3DObj& d3d_obj(uint32_t id) { return objs()[id]; }
void d3d_describe_heap(uint32_t a) {
  for (size_t i = 1; i < objs().size(); i++) {
    D3DObj& o = objs()[i];
    if (o.dead) continue;
    if (o.data == a) fprintf(stderr, "[heap-audit]   %x is D3D object %zu kind=%d buffer size=%u fvf=%x usage=%x pool=%u\n", a, i, int(o.kind), o.size, o.fvf, o.usage, o.pool);
    for (size_t l = 0; l < o.lv.size(); l++) if (o.lv[l].data == a) fprintf(stderr, "[heap-audit]   %x is D3D object %zu kind=%d level %zu %ux%u fmt=%x size=%u pitch=%u\n", a, i, int(o.kind), l, o.lv[l].w, o.lv[l].h, o.format, o.lv[l].size, o.lv[l].pitch);
  }
}
// D3D9 device defaults (what a freshly created device reports before the game sets anything).
static void init_state_defaults(D3DState& s) {
  auto ident = [](float* m) { for (int i = 0; i < 16; i++) m[i] = (i % 5 == 0) ? 1.f : 0.f; };
  for (auto& w : s.world) ident(w);
  ident(s.view); ident(s.proj);
  for (auto& t : s.tex) ident(t);
  const float one = 1.f;
  uint32_t onebits; memcpy(&onebits, &one, 4);
  auto& r = s.rs;
  r[7] = 1; r[8] = 3; r[9] = 2; r[14] = 1; r[19] = 2; r[20] = 1; r[22] = 3; r[23] = 4; r[25] = 8; r[26] = 0; r[37] = onebits; r[38] = onebits;
  r[53] = r[54] = r[55] = 1; r[56] = 8; r[58] = r[59] = 0xffffffffu; r[60] = 0xffffffffu;
  r[137] = 1; r[141] = 1; r[142] = 1; r[136] = 1; r[145] = 1; r[146] = 2; r[147] = 0; r[148] = 0; r[168] = 0xf; r[171] = 1;
  for (int i = 0; i < 8; i++) {
    auto& t = s.tss[i];
    t[1] = i == 0 ? 4 : 1; t[2] = 2; t[3] = 1; t[4] = i == 0 ? 2 : 1; t[5] = 2; t[6] = 1; t[11] = i; t[26] = 1; t[27] = 1; t[28] = 1;
  }
  for (auto& m : s.ss) { m[1] = m[2] = m[3] = 1; m[5] = m[6] = 1; m[7] = 0; m[10] = 1; }
  for (int i = 0; i < 4; i++) s.material.diffuse[i] = s.material.ambient[i] = i < 3 ? 1.f : 0.f;
}
D3DState& d3d_state() { static D3DState s = [] { D3DState d; init_state_defaults(d); return d; }(); return s; }
static std::unique_ptr<Gfx>& gfx_ptr() { static std::unique_ptr<Gfx> g(new Gfx()); return g; }
Gfx* gfx() { return gfx_ptr().get(); }
void set_gfx(std::unique_ptr<Gfx> g) { gfx_ptr() = std::move(g); }

static uint32_t g_device = 0, g_backbuffer = 0, g_depth = 0, g_w = 640, g_h = 480, g_fmt = F_X8R8G8B8, g_d3d = 0;
uint32_t d3d_backbuffer_id() { return g_backbuffer; }
uint32_t d3d_width() { return g_w; }
uint32_t d3d_height() { return g_h; }

static const char* kIfaceName[] = {"IDirect3DTexture9", "IDirect3DSurface9", "IDirect3DVertexBuffer9", "IDirect3DIndexBuffer9",
  "IDirect3DVertexDeclaration9", "IDirect3DVertexShader9", "IDirect3DPixelShader9", "IDirect3DQuery9", "IDirect3DStateBlock9",
  "IDirect3DSwapChain9", "IDirect3DCubeTexture9"};

static uint32_t new_obj(Runtime& rt, D3DObj::Kind k) {
  objs().emplace_back();
  uint32_t id = objs().size() - 1;
  D3DObj& o = objs().back();
  o.kind = k;
  o.com = com_new(rt, kIfaceName[k], id);
  return id;
}
static uint32_t obj_of(Runtime& rt, uint32_t com) { return com ? com_user0(rt, com) : 0; }
static uint32_t addref(Runtime& rt, uint32_t com) { return ++rt.g.at<uint32_t>(com + 4); }

static void free_obj_memory(Runtime& rt, uint32_t id) {
  D3DObj& o = objs()[id];
  for (auto& l : o.lv) if (l.data) { rt.g.heap_free(l.data); l.data = 0; }
  if (o.data) { rt.g.heap_free(o.data); o.data = 0; }
  o.dead = true;
  gfx()->release_object(id);
}
static uint32_t release_common(Runtime& rt) {
  uint32_t self = rt.arg(0);
  uint32_t& rc = rt.g.at<uint32_t>(self + 4);
  if (rc == 0) return 0;
  if (--rc == 0) {
    uint32_t id = com_user0(rt, self);
    if (id && id < objs().size() && !objs()[id].dead) {
      D3DObj& o = objs()[id];
      // surfaces borrowed from a texture level (no storage of their own) die with the texture; standalone ones (CreateRenderTarget /
      // CreateOffscreenPlainSurface / ...) free here, unless the device still has them bound (we don't hold a ref for SetRenderTarget)
      bool bound = id == g_backbuffer || id == g_depth || id == d3d_state().render_target || id == d3d_state().depth_stencil;
      if (o.kind != D3DObj::Surface || (!o.lv.empty() && !o.parent && !bound)) free_obj_memory(rt, id);
    }
  }
  return rc;
}

#define IUNK "QueryInterface", "AddRef", "Release"
#define IRES IUNK, "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType"

static ComDef IDirect3D9("d3d9", "IDirect3D9", {IUNK, "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier",
  "GetAdapterModeCount", "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat",
  "CheckDeviceMultiSampleType", "CheckDepthStencilMatch", "CheckDeviceFormatConversion", "GetDeviceCaps", "GetAdapterMonitor",
  "CreateDevice"});
static ComDef IDirect3DDevice9("d3d9", "IDirect3DDevice9", {IUNK, "TestCooperativeLevel", "GetAvailableTextureMem",
  "EvictManagedResources", "GetDirect3D", "GetDeviceCaps", "GetDisplayMode", "GetCreationParameters", "SetCursorProperties",
  "SetCursorPosition", "ShowCursor", "CreateAdditionalSwapChain", "GetSwapChain", "GetNumberOfSwapChains", "Reset", "Present",
  "GetBackBuffer", "GetRasterStatus", "SetDialogBoxMode", "SetGammaRamp", "GetGammaRamp", "CreateTexture", "CreateVolumeTexture",
  "CreateCubeTexture", "CreateVertexBuffer", "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface",
  "UpdateSurface", "UpdateTexture", "GetRenderTargetData", "GetFrontBufferData", "StretchRect", "ColorFill",
  "CreateOffscreenPlainSurface", "SetRenderTarget", "GetRenderTarget", "SetDepthStencilSurface", "GetDepthStencilSurface",
  "BeginScene", "EndScene", "Clear", "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport", "GetViewport",
  "SetMaterial", "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane",
  "SetRenderState", "GetRenderState", "CreateStateBlock", "BeginStateBlock", "EndStateBlock", "SetClipStatus", "GetClipStatus",
  "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState", "GetSamplerState", "SetSamplerState",
  "ValidateDevice", "SetPaletteEntries", "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette",
  "SetScissorRect", "GetScissorRect", "SetSoftwareVertexProcessing", "GetSoftwareVertexProcessing", "SetNPatchMode",
  "GetNPatchMode", "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "ProcessVertices",
  "CreateVertexDeclaration", "SetVertexDeclaration", "GetVertexDeclaration", "SetFVF", "GetFVF", "CreateVertexShader",
  "SetVertexShader", "GetVertexShader", "SetVertexShaderConstantF", "GetVertexShaderConstantF", "SetVertexShaderConstantI",
  "GetVertexShaderConstantI", "SetVertexShaderConstantB", "GetVertexShaderConstantB", "SetStreamSource", "GetStreamSource",
  "SetStreamSourceFreq", "GetStreamSourceFreq", "SetIndices", "GetIndices", "CreatePixelShader", "SetPixelShader",
  "GetPixelShader", "SetPixelShaderConstantF", "GetPixelShaderConstantF", "SetPixelShaderConstantI", "GetPixelShaderConstantI",
  "SetPixelShaderConstantB", "GetPixelShaderConstantB", "DrawRectPatch", "DrawTriPatch", "DeletePatch", "CreateQuery"});
static ComDef IDirect3DTexture9("d3d9", "IDirect3DTexture9", {IRES, "SetLOD", "GetLOD", "GetLevelCount", "SetAutoGenFilterType",
  "GetAutoGenFilterType", "GenerateMipSubLevels", "GetLevelDesc", "GetSurfaceLevel", "LockRect", "UnlockRect", "AddDirtyRect"});
static ComDef IDirect3DCubeTexture9("d3d9", "IDirect3DCubeTexture9", {IRES, "SetLOD", "GetLOD", "GetLevelCount",
  "SetAutoGenFilterType", "GetAutoGenFilterType", "GenerateMipSubLevels", "GetLevelDesc", "GetCubeMapSurface", "LockRect",
  "UnlockRect", "AddDirtyRect"});
static ComDef IDirect3DSurface9("d3d9", "IDirect3DSurface9", {IRES, "GetContainer", "GetDesc", "LockRect", "UnlockRect", "GetDC", "ReleaseDC"});
static ComDef IDirect3DVertexBuffer9("d3d9", "IDirect3DVertexBuffer9", {IRES, "Lock", "Unlock", "GetDesc"});
static ComDef IDirect3DIndexBuffer9("d3d9", "IDirect3DIndexBuffer9", {IRES, "Lock", "Unlock", "GetDesc"});
static ComDef IDirect3DVertexDeclaration9("d3d9", "IDirect3DVertexDeclaration9", {IUNK, "GetDevice", "GetDeclaration"});
static ComDef IDirect3DVertexShader9("d3d9", "IDirect3DVertexShader9", {IUNK, "GetDevice", "GetFunction"});
static ComDef IDirect3DPixelShader9("d3d9", "IDirect3DPixelShader9", {IUNK, "GetDevice", "GetFunction"});
static ComDef IDirect3DQuery9("d3d9", "IDirect3DQuery9", {IUNK, "GetDevice", "GetType", "GetDataSize", "Issue", "GetData"});
static ComDef IDirect3DStateBlock9("d3d9", "IDirect3DStateBlock9", {IUNK, "GetDevice", "Capture", "Apply"});
static ComDef IDirect3DSwapChain9("d3d9", "IDirect3DSwapChain9", {IUNK, "Present", "GetFrontBufferData", "GetBackBuffer",
  "GetRasterStatus", "GetDisplayMode", "GetDevice", "GetPresentParameters"});

#define DEV(m, n) COM_METHOD("d3d9", IDirect3DDevice9, m, n)
#define D3D(m, n) COM_METHOD("d3d9", IDirect3D9, m, n)
static constexpr uint32_t D3DERR_NOTAVAILABLE = 0x8876086a, D3DERR_INVALIDCALL = 0x8876086c;

// custom Release (frees resource memory) for every resource interface
#define RELEASE_FOR(iface) static ApiReg _rel_##iface("d3d9!" #iface "::Release", 1, [](Runtime& rt) -> uint32_t { return release_common(rt); });
RELEASE_FOR(IDirect3DTexture9) RELEASE_FOR(IDirect3DCubeTexture9) RELEASE_FOR(IDirect3DVertexBuffer9)
RELEASE_FOR(IDirect3DIndexBuffer9) RELEASE_FOR(IDirect3DVertexDeclaration9) RELEASE_FOR(IDirect3DVertexShader9)
RELEASE_FOR(IDirect3DPixelShader9) RELEASE_FOR(IDirect3DQuery9)
// resource GetDevice returns the single device
#define GETDEVICE_FOR(iface) COM_METHOD("d3d9", iface, GetDevice, 1) { rt.g.at<uint32_t>(rt.arg(1)) = g_device; addref(rt, g_device); return 0; });
GETDEVICE_FOR(IDirect3DTexture9) GETDEVICE_FOR(IDirect3DSurface9) GETDEVICE_FOR(IDirect3DVertexBuffer9) GETDEVICE_FOR(IDirect3DIndexBuffer9)
#define NOP_FOR(iface, m, n) COM_METHOD("d3d9", iface, m, n) { return 0; });
NOP_FOR(IDirect3DTexture9, PreLoad, 0) NOP_FOR(IDirect3DTexture9, SetPriority, 1) NOP_FOR(IDirect3DTexture9, SetLOD, 1)
NOP_FOR(IDirect3DTexture9, GenerateMipSubLevels, 0) NOP_FOR(IDirect3DTexture9, AddDirtyRect, 1)
NOP_FOR(IDirect3DTexture9, SetPrivateData, 4) NOP_FOR(IDirect3DTexture9, SetAutoGenFilterType, 1)
NOP_FOR(IDirect3DVertexBuffer9, PreLoad, 0) NOP_FOR(IDirect3DIndexBuffer9, PreLoad, 0)
NOP_FOR(IDirect3DSurface9, SetPrivateData, 4) NOP_FOR(IDirect3DSurface9, PreLoad, 0)

// ---- IDirect3D9 ----------------------------------------------------------------------------------
API("d3d9", Direct3DCreate9, 1) {
  g_d3d = com_new(rt, "IDirect3D9");
  return g_d3d;
});
struct Mode { uint32_t w, h; };
// Fixed list plus the real desktop size (so a widescreen resolution that matches the user's display, e.g. 16:10 on a MacBook, exists).
static const std::vector<Mode>& base_modes() {
  static std::vector<Mode> m = [] {
    if (const char* fr = getenv("GTA_FORCE_RES")) { unsigned fw = 0, fh = 0; if (sscanf(fr, "%ux%u", &fw, &fh) == 2 && fw && fh) return std::vector<Mode>{{640, 480}, {800, 600}, {fw, fh}}; }   // debug: the game insists on 800x600 existing; add this mode
    std::vector<Mode> v = {{640, 480}, {800, 600}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 800}, {1280, 960}, {1280, 1024},
                           {1366, 768}, {1440, 900}, {1600, 900}, {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}};
    uint32_t dw, dh; platform_desktop_size(&dw, &dh);
    dw &= ~1u; dh &= ~1u;
    uint32_t fw, fh; platform_window_fill_size(&fw, &fh);   // a window sized to this resolution fills the usable area exactly, so picking it shows no letterbox bars
    bool have_d = false, have_f = false;
    for (auto& x : v) { have_d |= x.w == dw && x.h == dh; have_f |= x.w == fw && x.h == fh; }
    if (have_d && have_f) return v;
    if (!have_d) v.push_back({dw, dh});
    if (!have_f) v.push_back({fw, fh});
    std::sort(v.begin(), v.end(), [](const Mode& a, const Mode& b) { return a.w != b.w ? a.w < b.w : a.h < b.h; });
    return v;
  }();
  return m;
}
D3D(GetAdapterCount, 0) { return 1; });
D3D(GetAdapterIdentifier, 3) {
  uint32_t p = rt.arg(3);
  memset(rt.g.ptr(p), 0, 1100);
  strcpy((char*)rt.g.ptr(p), "applegpu.dll");
  strcpy((char*)rt.g.ptr(p + 512), "Apple GPU (Metal)");
  strcpy((char*)rt.g.ptr(p + 1024), "\\\\.\\DISPLAY1");
  rt.g.at<uint32_t>(p + 1056) = 0x00060001;  // driver version
  rt.g.at<uint32_t>(p + 1068) = 0x106b;      // vendor id
  rt.g.at<uint32_t>(p + 1072) = 0x1111;      // device id
  return 0;
});
// The game's start-up resolution search compares against immediates in psSelectDevice (800x600x32 in the stock exe; SilentPatch / the Widescreen Fix rewrite them to the resolution they want).
// If no mode matches the game prints "Cannot find WxHx32 video mode" and exits, so the list always contains the requested size, and an unusable request is reset to the default 800x600. (1.0 US exe only; the bytes are checked.)
static const std::vector<Mode>& modes(Runtime& rt) {
  static std::vector<Mode> cur;
  static uint32_t rw = ~0u, rh = ~0u;
  uint32_t w = 0, h = 0;
  if (rt.g.at<uint8_t>(0x746362) == 0xBD && rt.g.at<uint8_t>(0x746367) == 0xBB) {   // mov ebp, imm32 (width) / mov ebx, imm32 (height)
    w = rt.g.at<uint32_t>(0x746363); h = rt.g.at<uint32_t>(0x746368);
    if (w < 640 || h < 480 || w > 7680 || h > 4320) {
      fprintf(stderr, "[d3d9] requested video mode %ux%u is unusable, falling back to 800x600\n", w, h);
      w = 800; h = 600; rt.g.at<uint32_t>(0x746363) = w; rt.g.at<uint32_t>(0x746368) = h;
    }
  }
  if (cur.empty() || w != rw || h != rh) {
    cur = base_modes();
    bool have = !w;
    for (auto& x : cur) have |= x.w == w && x.h == h;
    if (!have) { fprintf(stderr, "[d3d9] adding requested video mode %ux%u\n", w, h); cur.push_back({w, h}); std::sort(cur.begin(), cur.end(), [](const Mode& a, const Mode& b) { return a.w != b.w ? a.w < b.w : a.h < b.h; }); }
    rw = w; rh = h;
  }
  return cur;
}
D3D(GetAdapterModeCount, 2) { return uint32_t(modes(rt).size()); });
D3D(EnumAdapterModes, 4) {
  uint32_t i = rt.arg(3), p = rt.arg(4);
  if (i >= modes(rt).size()) return D3DERR_INVALIDCALL;
  rt.g.at<uint32_t>(p) = modes(rt)[i].w; rt.g.at<uint32_t>(p + 4) = modes(rt)[i].h; rt.g.at<uint32_t>(p + 8) = 60; rt.g.at<uint32_t>(p + 12) = F_X8R8G8B8;
  return 0;
});
D3D(GetAdapterDisplayMode, 2) {
  uint32_t p = rt.arg(2);
  { uint32_t dw, dh; platform_desktop_size(&dw, &dh); rt.g.at<uint32_t>(p) = dw & ~1u; rt.g.at<uint32_t>(p + 4) = dh & ~1u; }
  rt.g.at<uint32_t>(p + 8) = 60; rt.g.at<uint32_t>(p + 12) = F_X8R8G8B8;
  return 0;
});
D3D(CheckDeviceType, 5) { return 0; });
D3D(CheckDeviceFormat, 6) {
  uint32_t usage = rt.arg(4), f = rt.arg(6);
  bool depth = usage & 0x2;
  static const uint32_t color[] = {F_A8R8G8B8, F_X8R8G8B8, F_R5G6B5, F_X1R5G5B5, F_A1R5G5B5, F_A4R4G4B4, F_A8, F_L8, F_A8L8, F_V8U8,
                                   F_DXT1, F_DXT2, F_DXT3, F_DXT4, F_DXT5, F_X4R4G4B4, F_A8B8G8R8, F_X8B8G8R8, 111, 112, 113, 114, 115, 116};
  static const uint32_t dep[] = {F_D16, F_D24S8, F_D24X8, F_D32, 82 /*D32F_LOCKABLE*/};
  if (depth) { for (auto d : dep) if (d == f) return 0; return D3DERR_NOTAVAILABLE; }
  for (auto c : color) if (c == f) {
    if ((usage & 0x1) && fmt_is_compressed(f)) return D3DERR_NOTAVAILABLE;  // no compressed render targets
    return 0;
  }
  return D3DERR_NOTAVAILABLE;
});
D3D(CheckDeviceMultiSampleType, 6) {
  uint32_t t = rt.arg(5);
  if (rt.arg(6)) rt.g.at<uint32_t>(rt.arg(6)) = 1;
  return (t == 0 || t == 2 || t == 4 || t == 8) ? 0 : D3DERR_NOTAVAILABLE;
});
D3D(CheckDepthStencilMatch, 5) { return 0; });
D3D(CheckDeviceFormatConversion, 4) { return 0; });
D3D(GetAdapterMonitor, 1) { return 1; });

bool mods_need_shaders();   // mods.cpp: a loaded ASI draws with shaders
static void fill_caps(Runtime& rt, uint32_t p, bool ps3 = false) {
  memset(rt.g.ptr(p), 0, 304);
  auto u = [&](int off, uint32_t v) { rt.g.at<uint32_t>(p + off) = v; };
  auto f = [&](int off, float v) { memcpy(rt.g.ptr(p + off), &v, 4); };
  u(0, 1);                          // HAL
  u(8, 0x20000 /*READ_SCANLINE*/);
  u(12, 0x10000000 | 0x20000000 | 0x40000000);  // CANMANAGERESOURCE | DYNAMICTEXTURES | CANAUTOGENMIPMAP
  u(16, 0x20 | 0x100 | 0x200);
  u(20, 0x80000001);                // IMMEDIATE | ONE
  u(24, 1 | 2);                     // cursor caps
  u(28, 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x2000 | 0x8000 | 0x10000 | 0x80000);  // DevCaps
  u(32, 0x2 | 0x10 | 0x20 | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x20000 | 0x100000);  // PrimitiveMiscCaps
  u(36, 0x10 | 0x80 | 0x100 | 0x2000 | 0x10000 | 0x20000 | 0x200000 | 0x400000 | 0x1000000 | 0x2000000 | 0x4000000);
  u(40, 0xff); u(44, 0x3fff); u(48, 0x3fff); u(52, 0xff);
  u(56, 0x8 | 0x20 | 0x80 | 0x200 | 0x2000 | 0x4000);  // ShadeCaps
  u(60, 0x1 | 0x4 | 0x400 | 0x800 | 0x2000 | 0x4000 | 0x8000 | 0x10000);  // TextureCaps (no POW2 restriction)
  u(64, 0x100 | 0x200 | 0x400 | 0x10000 | 0x20000 | 0x1000000 | 0x2000000 | 0x4000000);
  u(68, 0x100 | 0x200 | 0x400 | 0x10000 | 0x20000 | 0x1000000 | 0x2000000 | 0x4000000);
  u(72, 0x100 | 0x200 | 0x400 | 0x10000 | 0x20000 | 0x1000000 | 0x2000000 | 0x4000000);
  u(76, 0x3f); u(80, 0x3f); u(84, 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20);
  u(88, 16384); u(92, 16384); u(96, 2048); u(100, 8192); u(104, 8192); u(108, 16);
  f(112, 1e10f); f(116, -8192.f); f(120, -8192.f); f(124, 8192.f); f(128, 8192.f); f(132, 0.f);
  u(136, 0xff); u(140, 0x100000 | 8); u(144, 0x07ffffff);
  u(148, 8); u(152, 8); u(156, 0x17b); u(160, 8); u(164, 6); u(168, 4); u(172, 255);
  f(176, 256.f); u(180, 0xfffff); u(184, 0xfffff); u(188, 16); u(192, 508);
  u(196, 0xfffe0200); u(200, 256); u(204, 0xffff0200); f(208, 8.f); u(212, 0);
  if (!getenv("GTA_SHADERS") && !mods_need_shaders()) { u(196, 0xfffe0000); u(200, 0); u(204, 0xffff0000); }  // report a fixed-function-only GPU (shader translation is not implemented yet; GTA_SHADERS=1 restores SM2.0 caps)
  f(216, 0.f); u(236, 0x3ff); u(240, 4); u(244, 0x1 | 0x2 | 0x10000 | 0x20000);
  u(248, 1); u(252, 24); u(256, 12); u(260, 4);          // VS 2.0 caps
  u(264, 0xf); u(268, 24); u(272, 12); u(276, 4); u(280, 512);  // PS 2.0 caps
  u(284, 0x100 | 0x200); u(288, 65535); u(292, 65535); u(296, 512); u(300, 512);
  if (ps3) { u(196, 0xfffe0300); u(200, 256); u(204, 0xffff0300); u(280, 512); u(296, 32768); u(300, 32768); }   // a shader mod asked: Shader Model 3.0
}
// libfpv's video pipeline (ps_3_0, loops, 1024+ instruction slots) is the one caller that needs SM3 caps; the game itself keeps seeing what it always did
static bool caller_wants_sm3(Runtime& rt) {
  GuestModule* m = guest_module_at_address(rt.g.at<uint32_t>(rt.cpu().esp()));
  return m && (m->name.find("fpv") != std::string::npos);
}
D3D(GetDeviceCaps, 3) { fill_caps(rt, rt.arg(3), caller_wants_sm3(rt)); return 0; });

// ---- device creation / presentation ------------------------------------------------------------------
static uint32_t make_surface(Runtime& rt, uint32_t w, uint32_t h, uint32_t fmt, bool rtgt, bool depth, uint32_t ms = 0) {
  uint32_t id = new_obj(rt, D3DObj::Surface);
  D3DObj& o = objs()[id];
  o.width = w; o.height = h; o.format = fmt; o.is_rt = rtgt; o.is_depth = depth; o.multisample = ms; o.levels = 1;
  o.lv.resize(1);
  o.lv[0].w = w; o.lv[0].h = h; o.lv[0].pitch = level_pitch(fmt, w); o.lv[0].size = level_size(fmt, w, h);
  return id;
}
D3D(CreateDevice, 6) {
  uint32_t pp = rt.arg(5);
  if (!(rt.arg(4) & 2)) g_x87_single = true;   // no D3DCREATE_FPU_PRESERVE
  uint32_t w = rt.g.at<uint32_t>(pp), h = rt.g.at<uint32_t>(pp + 4);
  uint32_t fmt = rt.g.at<uint32_t>(pp + 8), ms = rt.g.at<uint32_t>(pp + 16);
  bool windowed = rt.g.at<uint32_t>(pp + 32), auto_ds = rt.g.at<uint32_t>(pp + 36);
  uint32_t dsfmt = rt.g.at<uint32_t>(pp + 40), interval = rt.g.at<uint32_t>(pp + 52);
  if (!w || !h) { w = 640; h = 480; }
  if (!fmt) fmt = F_X8R8G8B8;
  fprintf(stderr, "[d3d9] CreateDevice %ux%u fmt=%u windowed=%d msaa=%u depth=%d interval=%u\n", w, h, fmt, windowed, ms, auto_ds, interval);
  g_w = w; g_h = h; g_fmt = fmt;
  rt.g.at<uint32_t>(pp) = w; rt.g.at<uint32_t>(pp + 4) = h; rt.g.at<uint32_t>(pp + 8) = fmt;
  platform_set_window_size(w, h, windowed);
  g_backbuffer = make_surface(rt, w, h, fmt, true, false, ms);
  g_depth = auto_ds ? make_surface(rt, w, h, dsfmt ? dsfmt : F_D24S8, false, true, ms) : 0;
  d3d_state().render_target = g_backbuffer;
  d3d_state().depth_stencil = g_depth;
  d3d_state().viewport[2] = w; d3d_state().viewport[3] = h; d3d_state().viewport[5] = 1;
  d3d_state().scissor[2] = w; d3d_state().scissor[3] = h;
  gfx()->create_device(rt, w, h, windowed, ms, interval != 0x80000000u);
  splash_show();
  g_device = com_new(rt, "IDirect3DDevice9");
  rt.g.at<uint32_t>(rt.arg(6)) = g_device;
  return 0;
});
DEV(TestCooperativeLevel, 0) { return 0; });
DEV(GetAvailableTextureMem, 0) { return 0x30000000; });
DEV(EvictManagedResources, 0) { return 0; });
DEV(GetDirect3D, 1) { rt.g.at<uint32_t>(rt.arg(1)) = g_d3d; addref(rt, g_d3d); return 0; });
DEV(GetDeviceCaps, 1) { fill_caps(rt, rt.arg(1), caller_wants_sm3(rt)); return 0; });
DEV(GetDisplayMode, 2) {
  uint32_t p = rt.arg(2);
  rt.g.at<uint32_t>(p) = g_w; rt.g.at<uint32_t>(p + 4) = g_h; rt.g.at<uint32_t>(p + 8) = 60; rt.g.at<uint32_t>(p + 12) = F_X8R8G8B8;
  return 0;
});
DEV(GetCreationParameters, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 16); rt.g.at<uint32_t>(rt.arg(1) + 4) = 1; return 0; });
DEV(SetCursorProperties, 3) { return 0; });
DEV(SetCursorPosition, 3) { return 0; });
DEV(ShowCursor, 1) { return 0; });
DEV(GetNumberOfSwapChains, 0) { return 1; });
DEV(Reset, 1) {
  uint32_t pp = rt.arg(1);
  uint32_t w = rt.g.at<uint32_t>(pp), h = rt.g.at<uint32_t>(pp + 4);
  if (w && h) {
    g_w = w; g_h = h;
    for (uint32_t id : {g_backbuffer, g_depth}) if (id) { D3DObj& o = objs()[id]; o.width = w; o.height = h; o.lv[0].w = w; o.lv[0].h = h; o.lv[0].pitch = level_pitch(o.format, w); o.lv[0].size = level_size(o.format, w, h); }
    platform_set_window_size(w, h, rt.g.at<uint32_t>(pp + 32));
    gfx()->resize(w, h);
  }
  d3d_state().viewport[2] = g_w; d3d_state().viewport[3] = g_h;
  return 0;
});
// Dev aid: GTA_SHOT_AT_MS=<ms>[,<ms>...] saves the back buffer as /tmp/saif_shot_<n>.png at those times (since process start).
static void maybe_screenshot(Runtime& rt);
static bool heap_guard_on();
DEV(Present, 4) {
  if (heap_guard_on()) { static uint32_t n = 0; static bool done = false; if (!done && ++n % 30 == 0) if (uint32_t bad = rt.g.heap_first_corrupt()) { done = true; fprintf(stderr, "[heap-guard] Present: corrupt chunk header at %x\n", bad); rt.dump_recent_apis(); rt.g.heap_audit(); } }
  maybe_screenshot(rt); devserver_present(rt); gfx()->present(rt); platform_present_done(); return 0; });
DEV(GetBackBuffer, 4) {
  rt.g.at<uint32_t>(rt.arg(4)) = objs()[g_backbuffer].com; addref(rt, objs()[g_backbuffer].com); return 0;
});
DEV(GetRasterStatus, 2) { memset(rt.g.ptr(rt.arg(2)), 0, 8); return 0; });
DEV(SetGammaRamp, 3) { return 0; });
DEV(GetGammaRamp, 2) { return 0; });
DEV(SetDialogBoxMode, 1) { return 0; });
DEV(BeginScene, 0) { gfx()->begin_scene(); return 0; });
DEV(EndScene, 0) { gfx()->end_scene(); return 0; });

// ---- resources ------------------------------------------------------------------------------------
static void build_levels(Runtime& rt, D3DObj& o, bool alloc) {
  uint32_t w = o.width, h = o.height;
  uint32_t n = o.levels;
  if (n == 0) { n = 1; uint32_t m = std::max(w, h); while (m > 1) { m >>= 1; n++; } o.levels = n; }
  o.lv.assign(n, {});
  for (uint32_t i = 0; i < n; i++) {
    o.lv[i].w = w; o.lv[i].h = h;
    o.lv[i].pitch = level_pitch(o.format, w);
    o.lv[i].size = level_size(o.format, w, h);
    if (alloc) o.lv[i].data = rt.g.heap_alloc(o.lv[i].size);
    w = std::max(1u, w >> 1); h = std::max(1u, h >> 1);
  }
  o.level_surf.assign(n, 0);
}
DEV(CreateTexture, 8) {
  uint32_t id = new_obj(rt, D3DObj::Texture);
  D3DObj& o = objs()[id];
  o.width = rt.arg(1); o.height = rt.arg(2); o.levels = rt.arg(3); o.usage = rt.arg(4); o.format = rt.arg(5); o.pool = rt.arg(6);
  bool gpu_only = o.usage & (0x1 | 0x2);  // render target / depth stencil
  o.is_rt = o.usage & 0x1;
  build_levels(rt, o, !gpu_only);
  rt.g.at<uint32_t>(rt.arg(7)) = o.com;
  return 0;
});
// Host-side texture creation for the D3DX layer (d3dx9.cpp): returns the guest COM pointer, the D3DObj is d3d_obj(com_user0(com)).
uint32_t d3d_new_texture(Runtime& rt, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
  uint32_t id = new_obj(rt, D3DObj::Texture);
  D3DObj& o = objs()[id];
  o.width = w; o.height = h; o.levels = levels; o.usage = usage; o.format = fmt; o.pool = pool;
  o.is_rt = usage & 0x1;
  build_levels(rt, o, !(usage & (0x1 | 0x2)));
  return o.com;
}
void d3d_free_texture(Runtime& rt, uint32_t com) {
  uint32_t id = obj_of(rt, com);
  if (!id || id >= objs().size() || objs()[id].dead) return;
  rt.g.at<uint32_t>(com + 4) = 0;
  free_obj_memory(rt, id);
}
void d3d_texture_touch(uint32_t id) { D3DObj& o = objs()[id]; o.version++; o.dirty = true; }

DEV(CreateCubeTexture, 7) {
  uint32_t id = new_obj(rt, D3DObj::CubeTexture);
  D3DObj& o = objs()[id];
  o.width = o.height = rt.arg(1); o.levels = rt.arg(2); o.usage = rt.arg(3); o.format = rt.arg(4); o.pool = rt.arg(5);
  build_levels(rt, o, !(o.usage & 3));
  rt.g.at<uint32_t>(rt.arg(6)) = o.com;
  return 0;
});
DEV(CreateVertexBuffer, 6) {
  uint32_t id = new_obj(rt, D3DObj::VertexBuffer);
  D3DObj& o = objs()[id];
  o.size = rt.arg(1); o.usage = rt.arg(2); o.fvf = rt.arg(3); o.pool = rt.arg(4);
  o.data = rt.g.heap_alloc(o.size);
  rt.g.at<uint32_t>(rt.arg(5)) = o.com;
  return 0;
});
DEV(CreateIndexBuffer, 6) {
  uint32_t id = new_obj(rt, D3DObj::IndexBuffer);
  D3DObj& o = objs()[id];
  o.size = rt.arg(1); o.usage = rt.arg(2); o.format = rt.arg(3); o.pool = rt.arg(4);
  o.data = rt.g.heap_alloc(o.size);
  rt.g.at<uint32_t>(rt.arg(5)) = o.com;
  return 0;
});
DEV(CreateRenderTarget, 8) {
  uint32_t id = make_surface(rt, rt.arg(1), rt.arg(2), rt.arg(3), true, false, rt.arg(4));
  rt.g.at<uint32_t>(rt.arg(7)) = objs()[id].com;
  return 0;
});
DEV(CreateDepthStencilSurface, 8) {
  uint32_t id = make_surface(rt, rt.arg(1), rt.arg(2), rt.arg(3), false, true, rt.arg(4));
  rt.g.at<uint32_t>(rt.arg(7)) = objs()[id].com;
  return 0;
});
DEV(CreateOffscreenPlainSurface, 6) {
  uint32_t id = make_surface(rt, rt.arg(1), rt.arg(2), rt.arg(3), false, false);
  objs()[id].lv[0].data = rt.g.heap_alloc(objs()[id].lv[0].size);
  rt.g.at<uint32_t>(rt.arg(5)) = objs()[id].com;
  return 0;
});

// Dev (GTA_HEAP_GUARD=1): catch the guest writing past the end of a D3D buffer, and report who (the stack/API trail) the first time it happens.
static void heap_guard_report(Runtime& rt, const char* where, uint32_t id) {
  static bool done = false;
  if (done) return;
  done = true;
  D3DObj& o = objs()[id];
  fprintf(stderr, "[heap-guard] %s: header after D3D object %u (kind=%d size=%u usage=%x fvf=%x pool=%u, data %x) is corrupt: {%08x, %08x}\n", where, id, int(o.kind), o.size, o.usage, o.fvf, o.pool, o.data, rt.g.at<uint32_t>(o.data - 8 + rt.g.at<uint32_t>(o.data - 4)), rt.g.at<uint32_t>(o.data - 4 + rt.g.at<uint32_t>(o.data - 4)));
  rt.dump_recent_apis();
  if (rt.cur) {
    rt.dump_regs(*rt.cur);
    uint32_t sp = rt.cur->cpu->ctx.r[4];
    fprintf(stderr, "[heap-guard] code-looking stack words:");
    for (int i = 0; i < 400; i++) { uint32_t v = rt.g.at<uint32_t>(sp + 4 * i); if (v >= 0x401000 && v < 0x857000) fprintf(stderr, " [%d]%x", i, v); }
    fprintf(stderr, "\n");
  }
  rt.g.heap_audit();
}
static bool heap_guard_on() { static const bool on = getenv("GTA_HEAP_GUARD") != nullptr; return on; }

// Vertex/index buffer access
static uint32_t buf_lock(Runtime& rt) {
  uint32_t bid = com_user0(rt, rt.arg(0));
  D3DObj& o = objs()[bid];
  if (heap_guard_on() && o.data && !rt.g.heap_next_ok(o.data)) heap_guard_report(rt, "Lock", bid);
  uint32_t off = rt.arg(1), size = rt.arg(2), flags = rt.arg(4);
  rt.g.at<uint32_t>(rt.arg(3)) = o.data + off;
  o.ro_lock = (flags & 0x10) != 0;   // D3DLOCK_READONLY: Unlock must not invalidate cached conversions
  o.lock_lo = std::min(off, o.size); o.lock_hi = (size == 0 || off + size > o.size) ? o.size : off + size;
  if (flags & 0x3000) o.dyn_locks++;   // D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE: a streaming-style dynamic buffer
  return 0;
}
static uint32_t buf_unlock(Runtime& rt) {
  uint32_t bid = com_user0(rt, rt.arg(0));
  D3DObj& o = objs()[bid];
  if (heap_guard_on() && o.data && !rt.g.heap_next_ok(o.data)) heap_guard_report(rt, "Unlock", bid);
  if (o.ro_lock) return 0;
  o.version++; o.dirty = true;
  o.lock_log.push_back({o.version, o.lock_lo, o.lock_hi});
  if (o.lock_log.size() > 256) { o.log_floor = o.lock_log[127].ver; o.lock_log.erase(o.lock_log.begin(), o.lock_log.begin() + 128); }
  return 0;
}
COM_METHOD("d3d9", IDirect3DVertexBuffer9, Lock, 4) { return buf_lock(rt); });
COM_METHOD("d3d9", IDirect3DVertexBuffer9, Unlock, 0) { return buf_unlock(rt); });
COM_METHOD("d3d9", IDirect3DIndexBuffer9, Lock, 4) { return buf_lock(rt); });
COM_METHOD("d3d9", IDirect3DIndexBuffer9, Unlock, 0) { return buf_unlock(rt); });
COM_METHOD("d3d9", IDirect3DVertexBuffer9, GetDesc, 1) {
  D3DObj& o = objs()[com_user0(rt, rt.arg(0))]; uint32_t p = rt.arg(1);
  rt.g.at<uint32_t>(p) = 100; rt.g.at<uint32_t>(p + 4) = 3; rt.g.at<uint32_t>(p + 8) = o.usage; rt.g.at<uint32_t>(p + 12) = o.pool;
  rt.g.at<uint32_t>(p + 16) = o.size; rt.g.at<uint32_t>(p + 20) = o.fvf; return 0;
});
COM_METHOD("d3d9", IDirect3DIndexBuffer9, GetDesc, 1) {
  D3DObj& o = objs()[com_user0(rt, rt.arg(0))]; uint32_t p = rt.arg(1);
  rt.g.at<uint32_t>(p) = o.format; rt.g.at<uint32_t>(p + 4) = 7; rt.g.at<uint32_t>(p + 8) = o.usage; rt.g.at<uint32_t>(p + 12) = o.pool;
  rt.g.at<uint32_t>(p + 16) = o.size; return 0;
});

// Texture access
static D3DObj& tex_of(Runtime& rt) { return objs()[com_user0(rt, rt.arg(0))]; }
COM_METHOD("d3d9", IDirect3DTexture9, GetLevelCount, 0) { return tex_of(rt).levels; });
COM_METHOD("d3d9", IDirect3DTexture9, GetType, 0) { return 3; });
COM_METHOD("d3d9", IDirect3DTexture9, GetLevelDesc, 2) {
  D3DObj& o = tex_of(rt); uint32_t l = rt.arg(1), p = rt.arg(2);
  if (l >= o.lv.size()) return D3DERR_INVALIDCALL;
  rt.g.at<uint32_t>(p) = o.format; rt.g.at<uint32_t>(p + 4) = 3; rt.g.at<uint32_t>(p + 8) = o.usage; rt.g.at<uint32_t>(p + 12) = o.pool;
  rt.g.at<uint32_t>(p + 16) = 0; rt.g.at<uint32_t>(p + 20) = 0; rt.g.at<uint32_t>(p + 24) = o.lv[l].w; rt.g.at<uint32_t>(p + 28) = o.lv[l].h;
  return 0;
});
static uint32_t surface_for_level(Runtime& rt, uint32_t tex_id, uint32_t level) {
  if (level >= objs()[tex_id].lv.size()) return 0;
  if (!objs()[tex_id].level_surf[level]) {
    uint32_t id = new_obj(rt, D3DObj::Surface);
    D3DObj& s = objs()[id];
    D3DObj& t = objs()[tex_id];
    s.width = t.lv[level].w; s.height = t.lv[level].h; s.format = t.format; s.parent = tex_id; s.parent_level = level;
    s.is_rt = t.is_rt; s.levels = 1; s.usage = t.usage; s.pool = t.pool;
    objs()[tex_id].level_surf[level] = id;
  }
  uint32_t sid = objs()[tex_id].level_surf[level];
  addref(rt, objs()[sid].com);
  return sid;
}
COM_METHOD("d3d9", IDirect3DTexture9, GetSurfaceLevel, 2) {
  uint32_t sid = surface_for_level(rt, com_user0(rt, rt.arg(0)), rt.arg(1));
  if (!sid) return D3DERR_INVALIDCALL;
  rt.g.at<uint32_t>(rt.arg(2)) = objs()[sid].com;
  return 0;
});
static uint32_t lock_rect(Runtime& rt, D3DObj::Level& l, uint32_t format, uint32_t out, uint32_t rect) {
  uint32_t off = 0;
  if (rect) {
    int32_t left = rt.g.at<int32_t>(rect), top = rt.g.at<int32_t>(rect + 4);
    if (fmt_is_compressed(format)) off = (top / 4) * l.pitch + (left / 4) * fmt_bytes(format);
    else off = top * l.pitch + left * fmt_bytes(format);
  }
  rt.g.at<uint32_t>(out) = l.pitch;
  rt.g.at<uint32_t>(out + 4) = l.data + off;
  return 0;
}
COM_METHOD("d3d9", IDirect3DTexture9, LockRect, 4) {
  D3DObj& o = tex_of(rt); uint32_t lvl = rt.arg(1);
  if (lvl >= o.lv.size()) return D3DERR_INVALIDCALL;
  if (!o.lv[lvl].data) o.lv[lvl].data = rt.g.heap_alloc(o.lv[lvl].size);  // lazily back GPU-only textures
  return lock_rect(rt, o.lv[lvl], o.format, rt.arg(2), rt.arg(3));
});
COM_METHOD("d3d9", IDirect3DTexture9, UnlockRect, 1) { D3DObj& o = tex_of(rt); o.version++; o.dirty = true; return 0; });

// Surface access (standalone or a texture level)
static D3DObj::Level& surf_level(D3DObj& s, D3DObj*& owner) {
  if (s.parent) { owner = &objs()[s.parent]; return owner->lv[s.parent_level]; }
  owner = &s; return s.lv[0];
}
COM_METHOD("d3d9", IDirect3DSurface9, GetDesc, 1) {
  D3DObj& o = objs()[com_user0(rt, rt.arg(0))]; uint32_t p = rt.arg(1);
  rt.g.at<uint32_t>(p) = o.format; rt.g.at<uint32_t>(p + 4) = 1; rt.g.at<uint32_t>(p + 8) = o.usage | (o.is_rt ? 1 : 0) | (o.is_depth ? 2 : 0);
  rt.g.at<uint32_t>(p + 12) = o.pool; rt.g.at<uint32_t>(p + 16) = o.multisample; rt.g.at<uint32_t>(p + 20) = 0;
  rt.g.at<uint32_t>(p + 24) = o.width; rt.g.at<uint32_t>(p + 28) = o.height;
  return 0;
});
COM_METHOD("d3d9", IDirect3DSurface9, LockRect, 3) {
  D3DObj& s = objs()[com_user0(rt, rt.arg(0))]; D3DObj* owner;
  D3DObj::Level& l = surf_level(s, owner);
  if (!l.data) { l.pitch = level_pitch(s.format, l.w ? l.w : s.width); l.size = level_size(s.format, s.width, s.height); l.data = rt.g.heap_alloc(l.size); }
  return lock_rect(rt, l, s.format, rt.arg(1), rt.arg(2));
});
COM_METHOD("d3d9", IDirect3DSurface9, UnlockRect, 0) {
  D3DObj& s = objs()[com_user0(rt, rt.arg(0))]; D3DObj* owner; surf_level(s, owner);
  owner->version++; owner->dirty = true; return 0;
});
COM_METHOD("d3d9", IDirect3DSurface9, GetType, 0) { return 1; });
COM_METHOD("d3d9", IDirect3DSurface9, GetContainer, 2) { return D3DERR_INVALIDCALL; });
COM_METHOD("d3d9", IDirect3DSurface9, Release, 0) {
  return release_common(rt);
});

// copies between surfaces/textures
DEV(UpdateSurface, 4) { gfx()->copy_surface(rt, com_user0(rt, rt.arg(3)), com_user0(rt, rt.arg(1))); return 0; });
DEV(UpdateTexture, 2) { gfx()->copy_surface(rt, com_user0(rt, rt.arg(2)), com_user0(rt, rt.arg(1))); return 0; });
DEV(StretchRect, 5) {
  int32_t sr[4], dr[4];
  bool hs = rt.arg(2) != 0, hd = rt.arg(4) != 0;
  if (hs) memcpy(sr, rt.g.ptr(rt.arg(2)), 16);
  if (hd) memcpy(dr, rt.g.ptr(rt.arg(4)), 16);
  gfx()->copy_surface(rt, com_user0(rt, rt.arg(3)), com_user0(rt, rt.arg(1)), hs ? sr : nullptr, hd ? dr : nullptr);
  return 0;
});
DEV(GetRenderTargetData, 2) { gfx()->copy_surface(rt, com_user0(rt, rt.arg(2)), com_user0(rt, rt.arg(1))); return 0; });
DEV(GetFrontBufferData, 2) { gfx()->copy_front_buffer(rt, com_user0(rt, rt.arg(2)), g_backbuffer); return 0; });
DEV(ColorFill, 3) { return 0; });

// ---- render targets / clear ---------------------------------------------------------------------------
DEV(SetRenderTarget, 2) {
  uint32_t s = obj_of(rt, rt.arg(2));
  if (rt.arg(1) == 0 && s) d3d_state().render_target = s;
  return 0;
});
DEV(GetRenderTarget, 2) {
  uint32_t id = d3d_state().render_target ? d3d_state().render_target : g_backbuffer;
  rt.g.at<uint32_t>(rt.arg(2)) = objs()[id].com; addref(rt, objs()[id].com); return 0;
});
DEV(SetDepthStencilSurface, 1) { d3d_state().depth_stencil = obj_of(rt, rt.arg(1)); return 0; });
DEV(GetDepthStencilSurface, 1) {
  uint32_t id = d3d_state().depth_stencil;
  if (!id) { rt.g.at<uint32_t>(rt.arg(1)) = 0; return 0x8876086a; }
  rt.g.at<uint32_t>(rt.arg(1)) = objs()[id].com; addref(rt, objs()[id].com); return 0;
});
DEV(Clear, 6) {
  const int32_t* rects = rt.arg(2) ? reinterpret_cast<const int32_t*>(rt.g.ptr(rt.arg(2))) : nullptr;
  float z; uint32_t zi = rt.arg(5); memcpy(&z, &zi, 4);
  gfx()->clear(d3d_state(), rt.arg(3), rt.arg(4), z, rt.arg(6), rt.arg(1), rects);
  return 0;
});

// ---- fixed-function state -----------------------------------------------------------------------------
static float* matrix_slot(uint32_t t) {
  D3DState& s = d3d_state();
  if (t == 2) return s.view;
  if (t == 3) return s.proj;
  if (t >= 16 && t < 24) return s.tex[t - 16];
  if (t >= 256 && t < 260) return s.world[t - 256];
  return nullptr;
}
DEV(SetTransform, 2) { if (float* m = matrix_slot(rt.arg(1))) memcpy(m, rt.g.ptr(rt.arg(2)), 64); return 0; });
DEV(GetTransform, 2) { if (float* m = matrix_slot(rt.arg(1))) memcpy(rt.g.ptr(rt.arg(2)), m, 64); return 0; });
DEV(MultiplyTransform, 2) {
  float* m = matrix_slot(rt.arg(1));
  if (!m) return 0;
  const float* b = reinterpret_cast<const float*>(rt.g.ptr(rt.arg(2)));
  float r[16];
  for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { r[i * 4 + j] = 0; for (int k = 0; k < 4; k++) r[i * 4 + j] += b[i * 4 + k] * m[k * 4 + j]; }
  memcpy(m, r, 64); return 0;
});
DEV(SetViewport, 1) {
  uint32_t p = rt.arg(1); D3DState& s = d3d_state();
  s.viewport[0] = rt.g.at<uint32_t>(p); s.viewport[1] = rt.g.at<uint32_t>(p + 4);
  s.viewport[2] = rt.g.at<uint32_t>(p + 8); s.viewport[3] = rt.g.at<uint32_t>(p + 12);
  memcpy(&s.viewport[4], rt.g.ptr(p + 16), 8);
  return 0;
});
DEV(GetViewport, 1) {
  uint32_t p = rt.arg(1); D3DState& s = d3d_state();
  rt.g.at<uint32_t>(p) = s.viewport[0]; rt.g.at<uint32_t>(p + 4) = s.viewport[1];
  rt.g.at<uint32_t>(p + 8) = s.viewport[2]; rt.g.at<uint32_t>(p + 12) = s.viewport[3];
  memcpy(rt.g.ptr(p + 16), &s.viewport[4], 8); return 0;
});
DEV(SetMaterial, 1) { memcpy(&d3d_state().material, rt.g.ptr(rt.arg(1)), sizeof(D3DState::Material)); return 0; });
DEV(GetMaterial, 1) { memcpy(rt.g.ptr(rt.arg(1)), &d3d_state().material, sizeof(D3DState::Material)); return 0; });
DEV(SetLight, 2) {
  uint32_t i = rt.arg(1); if (i >= 8) return 0;
  const uint8_t* p = rt.g.ptr(rt.arg(2));
  D3DState::Light& L = d3d_state().lights[i];
  bool en = L.enabled;
  L.type = *(uint32_t*)p; memcpy(L.diffuse, p + 4, 16); memcpy(L.specular, p + 20, 16); memcpy(L.ambient, p + 36, 16);
  memcpy(L.position, p + 52, 12); memcpy(L.direction, p + 64, 12);
  memcpy(&L.range, p + 76, 4); memcpy(&L.falloff, p + 80, 4); memcpy(&L.att0, p + 84, 4); memcpy(&L.att1, p + 88, 4);
  memcpy(&L.att2, p + 92, 4); memcpy(&L.theta, p + 96, 4); memcpy(&L.phi, p + 100, 4);
  L.valid = true; L.enabled = en; return 0;
});
DEV(LightEnable, 2) { if (rt.arg(1) < 8) d3d_state().lights[rt.arg(1)].enabled = rt.arg(2); return 0; });
DEV(SetClipPlane, 2) { if (rt.arg(1) < 6) memcpy(d3d_state().clip_planes[rt.arg(1)], rt.g.ptr(rt.arg(2)), 16); return 0; });
DEV(SetRenderState, 2) { if (rt.arg(1) < 256) d3d_state().rs[rt.arg(1)] = rt.arg(2); return 0; });
DEV(GetRenderState, 2) { rt.g.at<uint32_t>(rt.arg(2)) = rt.arg(1) < 256 ? d3d_state().rs[rt.arg(1)] : 0; return 0; });
DEV(SetTexture, 2) { if (rt.arg(1) < 16) d3d_state().textures[rt.arg(1)] = obj_of(rt, rt.arg(2)); return 0; });
DEV(GetTexture, 2) {
  uint32_t id = rt.arg(1) < 16 ? d3d_state().textures[rt.arg(1)] : 0;
  rt.g.at<uint32_t>(rt.arg(2)) = id ? objs()[id].com : 0; if (id) addref(rt, objs()[id].com); return 0;
});
DEV(SetTextureStageState, 3) { if (rt.arg(1) < 8 && rt.arg(2) < 33) d3d_state().tss[rt.arg(1)][rt.arg(2)] = rt.arg(3); return 0; });
DEV(GetTextureStageState, 3) { rt.g.at<uint32_t>(rt.arg(3)) = (rt.arg(1) < 8 && rt.arg(2) < 33) ? d3d_state().tss[rt.arg(1)][rt.arg(2)] : 0; return 0; });
DEV(SetSamplerState, 3) { uint32_t s = rt.arg(1); if (s < 16 && rt.arg(2) < 14) d3d_state().ss[s][rt.arg(2)] = rt.arg(3); return 0; });
DEV(GetSamplerState, 3) { uint32_t s = rt.arg(1); rt.g.at<uint32_t>(rt.arg(3)) = (s < 16 && rt.arg(2) < 14) ? d3d_state().ss[s][rt.arg(2)] : 0; return 0; });
DEV(ValidateDevice, 1) { rt.g.at<uint32_t>(rt.arg(1)) = 1; return 0; });
DEV(SetScissorRect, 1) { memcpy(d3d_state().scissor, rt.g.ptr(rt.arg(1)), 16); return 0; });
DEV(GetScissorRect, 1) { memcpy(rt.g.ptr(rt.arg(1)), d3d_state().scissor, 16); return 0; });
DEV(SetSoftwareVertexProcessing, 1) { return 0; });
DEV(SetNPatchMode, 1) { return 0; });
DEV(SetPaletteEntries, 2) { return 0; });
DEV(SetCurrentTexturePalette, 1) { return 0; });
DEV(SetClipStatus, 1) { return 0; });

// ---- vertex declarations / shaders / streams ----------------------------------------------------------------
COM_METHOD("d3d9", IDirect3DVertexDeclaration9, GetDeclaration, 2) {  // (D3DVERTEXELEMENT9* out or null, UINT* count incl. terminator)
  D3DObj& o = objs()[com_user0(rt, rt.arg(0))];
  uint32_t n = uint32_t(o.elems.size()) + 1;
  if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = n;
  if (rt.arg(1)) {
    for (size_t i = 0; i < o.elems.size(); i++) memcpy(rt.g.ptr(rt.arg(1) + 8 * i), &o.elems[i], 8);
    D3DVertexElement end{0xff, 0, 17, 0, 0, 0};  // D3DDECL_END
    memcpy(rt.g.ptr(rt.arg(1) + 8 * o.elems.size()), &end, 8);
  }
  return 0;
});
DEV(CreateVertexDeclaration, 2) {
  uint32_t id = new_obj(rt, D3DObj::VertexDecl);
  uint32_t p = rt.arg(1);
  for (;; p += 8) {
    D3DVertexElement e;
    memcpy(&e, rt.g.ptr(p), 8);
    if (e.stream == 0xff) break;
    objs()[id].elems.push_back(e);
  }
  rt.g.at<uint32_t>(rt.arg(2)) = objs()[id].com;
  return 0;
});
DEV(SetVertexDeclaration, 1) { d3d_state().vdecl = obj_of(rt, rt.arg(1)); if (d3d_state().vdecl) d3d_state().fvf = 0; return 0; });
// A device with only an FVF set still reports a declaration: build (and cache) the equivalent one, like the D3D9 runtime does.
static uint32_t decl_for_fvf(Runtime& rt, uint32_t fvf) {
  static std::map<uint32_t, uint32_t> cache;
  auto it = cache.find(fvf);
  if (it != cache.end() && !objs()[it->second].dead) return it->second;
  uint32_t id = new_obj(rt, D3DObj::VertexDecl);
  auto& el = objs()[id].elems;
  uint16_t off = 0;
  auto add = [&](uint8_t type, uint8_t usage, uint8_t idx, uint16_t size) { el.push_back({0, off, type, 0, usage, idx}); off += size; };
  uint32_t pos = fvf & 0x400e;
  if (pos == 0x4) add(3, 9, 0, 16);                                          // XYZRHW -> POSITIONT float4
  else if (pos == 0x4002) add(3, 0, 0, 16);                                  // XYZW
  else if (pos >= 0x2) {
    add(2, 0, 0, 12);                                                        // XYZ / XYZBn: position + (n) blend weights
    uint32_t weights = pos == 0x2 ? 0 : (pos - 0x2) / 2;
    if (weights) { add(uint8_t(weights - 1), 1, 0, uint16_t(4 * weights)); }
  }
  if (fvf & 0x10) add(2, 3, 0, 12);                                          // NORMAL
  if (fvf & 0x20) add(0, 4, 0, 4);                                           // PSIZE
  if (fvf & 0x40) add(4, 10, 0, 4);                                          // DIFFUSE
  if (fvf & 0x80) add(4, 10, 1, 4);                                          // SPECULAR
  for (uint32_t t = 0, n = (fvf >> 8) & 0xf; t < n; t++) {
    uint32_t dim = (fvf >> (16 + 2 * t)) & 3;                                // 0 float2, 1 float3, 2 float4, 3 float1
    static const uint8_t type[4] = {1, 2, 3, 0}; static const uint16_t sz[4] = {8, 12, 16, 4};
    add(type[dim], 5, uint8_t(t), sz[dim]);
  }
  cache[fvf] = id;
  return id;
}
DEV(GetVertexDeclaration, 1) {
  D3DState& st = d3d_state();
  uint32_t id = st.vdecl;
  if (!id && st.fvf) id = decl_for_fvf(rt, st.fvf);
  rt.g.at<uint32_t>(rt.arg(1)) = id ? objs()[id].com : 0;
  if (id) addref(rt, objs()[id].com);
  return 0;
});
DEV(SetFVF, 1) { d3d_state().fvf = rt.arg(1); if (rt.arg(1)) d3d_state().vdecl = 0; return 0; });
DEV(GetFVF, 1) { rt.g.at<uint32_t>(rt.arg(1)) = d3d_state().fvf; return 0; });
static uint32_t make_shader(Runtime& rt, D3DObj::Kind k, uint32_t fn, uint32_t out) {
  uint32_t id = new_obj(rt, k);
  for (uint32_t p = fn;; p += 4) {
    uint32_t t = rt.g.at<uint32_t>(p);
    objs()[id].tokens.push_back(t);
    if (t == 0x0000ffff) break;
  }
  rt.g.at<uint32_t>(out) = objs()[id].com;
  if (getenv("GTA_SHADER_LOG")) fprintf(stderr, "[shader] create %s id=%u version=0x%08x tokens=%zu\n", k == D3DObj::VertexShader ? "vs" : "ps", id, objs()[id].tokens[0], objs()[id].tokens.size());
  return 0;
}
DEV(CreateVertexShader, 2) { return make_shader(rt, D3DObj::VertexShader, rt.arg(1), rt.arg(2)); });
DEV(CreatePixelShader, 2) { return make_shader(rt, D3DObj::PixelShader, rt.arg(1), rt.arg(2)); });
DEV(SetVertexShader, 1) { d3d_state().vs = obj_of(rt, rt.arg(1)); return 0; });
DEV(SetPixelShader, 1) { d3d_state().ps = obj_of(rt, rt.arg(1)); return 0; });
DEV(GetVertexShader, 1) { uint32_t id = d3d_state().vs; rt.g.at<uint32_t>(rt.arg(1)) = id ? objs()[id].com : 0; if (id) addref(rt, objs()[id].com); return 0; });
DEV(GetPixelShader, 1) { uint32_t id = d3d_state().ps; rt.g.at<uint32_t>(rt.arg(1)) = id ? objs()[id].com : 0; if (id) addref(rt, objs()[id].com); return 0; });
DEV(SetVertexShaderConstantF, 3) {
  uint32_t r = rt.arg(1), n = rt.arg(3);
  if (r + n > 256) return D3DERR_INVALIDCALL;
  memcpy(&d3d_state().vs_const[r * 4], rt.g.ptr(rt.arg(2)), n * 16);
  if (static const bool vl = getenv("GTA_VSC_LOG") != nullptr; vl && r <= 17 && r + n > 17) { static int k = 0; if (k++ < 40) { const float* f = (const float*)rt.g.ptr(rt.arg(2)); fprintf(stderr, "[vsc] SetVertexShaderConstantF start=%u count=%u c17=%g %g %g %g (from 0x%08x)\n", r, n, f[(17 - r) * 4], f[(17 - r) * 4 + 1], f[(17 - r) * 4 + 2], f[(17 - r) * 4 + 3], rt.g.at<uint32_t>(rt.cpu().esp())); } }
  return 0;
});
DEV(SetPixelShaderConstantF, 3) {
  uint32_t r = rt.arg(1), n = rt.arg(3);
  if (r + n > 224) return D3DERR_INVALIDCALL;
  memcpy(&d3d_state().ps_const[r * 4], rt.g.ptr(rt.arg(2)), n * 16); return 0;
});
DEV(SetVertexShaderConstantI, 3) { if (rt.arg(1) + rt.arg(3) <= 16) memcpy(&d3d_state().vs_const_i[rt.arg(1) * 4], rt.g.ptr(rt.arg(2)), rt.arg(3) * 16); return 0; });
DEV(SetPixelShaderConstantI, 3) { if (rt.arg(1) + rt.arg(3) <= 16) memcpy(&d3d_state().ps_const_i[rt.arg(1) * 4], rt.g.ptr(rt.arg(2)), rt.arg(3) * 16); return 0; });
DEV(SetVertexShaderConstantB, 3) { for (uint32_t i = 0; i < rt.arg(3) && rt.arg(1) + i < 16; i++) d3d_state().vs_const_b[rt.arg(1) + i] = rt.g.at<uint32_t>(rt.arg(2) + 4 * i); return 0; });
DEV(SetPixelShaderConstantB, 3) { for (uint32_t i = 0; i < rt.arg(3) && rt.arg(1) + i < 16; i++) d3d_state().ps_const_b[rt.arg(1) + i] = rt.g.at<uint32_t>(rt.arg(2) + 4 * i); return 0; });
DEV(SetStreamSource, 4) {
  if (rt.arg(1) >= 16) return D3DERR_INVALIDCALL;
  d3d_state().streams[rt.arg(1)] = {obj_of(rt, rt.arg(2)), rt.arg(3), rt.arg(4)}; return 0;
});
DEV(GetStreamSource, 4) {
  StreamBinding& b = d3d_state().streams[rt.arg(1)];
  rt.g.at<uint32_t>(rt.arg(2)) = b.vb ? objs()[b.vb].com : 0; if (b.vb) addref(rt, objs()[b.vb].com);
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = b.offset;
  if (rt.arg(4)) rt.g.at<uint32_t>(rt.arg(4)) = b.stride;
  return 0;
});
DEV(SetStreamSourceFreq, 2) { return 0; });
DEV(SetIndices, 1) { d3d_state().index_buffer = obj_of(rt, rt.arg(1)); return 0; });
DEV(GetIndices, 1) { uint32_t id = d3d_state().index_buffer; rt.g.at<uint32_t>(rt.arg(1)) = id ? objs()[id].com : 0; if (id) addref(rt, objs()[id].com); return 0; });

// ---- draws -----------------------------------------------------------------------------------------------
static uint32_t verts_for(uint32_t type, uint32_t pc) {
  switch (type) { case 1: return pc; case 2: return pc * 2; case 3: return pc + 1; case 4: return pc * 3; default: return pc + 2; }
}
static void do_draw(Runtime& rt, const DrawCall& dc) { gfx()->draw(rt, d3d_state(), dc); }
DEV(DrawPrimitive, 3) {
  DrawCall dc; dc.prim_type = rt.arg(1); dc.base_vertex = rt.arg(2); dc.prim_count = rt.arg(3);
  dc.num_verts = verts_for(dc.prim_type, dc.prim_count);
  do_draw(rt, dc); return 0;
});
DEV(DrawIndexedPrimitive, 6) {
  DrawCall dc; dc.prim_type = rt.arg(1); dc.base_vertex = (int32_t)rt.arg(2); dc.min_index = rt.arg(3); dc.num_verts = rt.arg(4);
  dc.start_index = rt.arg(5); dc.prim_count = rt.arg(6); dc.indexed = true;
  do_draw(rt, dc); return 0;
});
DEV(DrawPrimitiveUP, 4) {
  DrawCall dc; dc.prim_type = rt.arg(1); dc.prim_count = rt.arg(2); dc.num_verts = verts_for(dc.prim_type, dc.prim_count);
  dc.up_vertices = rt.g.ptr(rt.arg(3)); dc.up_stride = rt.arg(4); dc.up_vertex_bytes = dc.num_verts * dc.up_stride;
  do_draw(rt, dc); return 0;
});
DEV(DrawIndexedPrimitiveUP, 8) {
  DrawCall dc; dc.prim_type = rt.arg(1); dc.min_index = rt.arg(2); dc.num_verts = rt.arg(3); dc.prim_count = rt.arg(4); dc.indexed = true;
  dc.up_indices = rt.g.ptr(rt.arg(5)); dc.up_index32 = rt.arg(6) == F_INDEX32;
  dc.up_vertices = rt.g.ptr(rt.arg(7)); dc.up_stride = rt.arg(8); dc.up_vertex_bytes = (dc.min_index + dc.num_verts) * dc.up_stride;
  do_draw(rt, dc); return 0;
});

// ---- state blocks --------------------------------------------------------------------------------------------
// CreateStateBlock captures the current state (PIXELSTATE / VERTEXSTATE capture only their half); Begin/EndStateBlock record the fields that
// changed in between (approximation of "recorded calls": a Set that wrote the already-current value is not part of the block).
struct StateBlockData { std::unique_ptr<D3DState> snap, base; uint32_t type = 1; bool recorded = false; };
static std::map<uint32_t, StateBlockData>& state_blocks() { static std::map<uint32_t, StateBlockData> m; return m; }
static std::unique_ptr<D3DState> g_sb_record_base;   // snapshot at BeginStateBlock
// copy the state groups of `type` (1 all, 2 pixel, 3 vertex) from src to dst
static void sb_copy(D3DState& dst, const D3DState& src, uint32_t type) {
  bool px = type == 1 || type == 2, vx = type == 1 || type == 3;
  if (px) {
    memcpy(dst.rs, src.rs, sizeof dst.rs); memcpy(dst.tss, src.tss, sizeof dst.tss); memcpy(dst.ss, src.ss, sizeof dst.ss);
    memcpy(dst.textures, src.textures, sizeof dst.textures); dst.ps = src.ps;
    memcpy(dst.ps_const, src.ps_const, sizeof dst.ps_const); memcpy(dst.ps_const_i, src.ps_const_i, sizeof dst.ps_const_i); memcpy(dst.ps_const_b, src.ps_const_b, sizeof dst.ps_const_b);
  }
  if (vx) {
    dst.vs = src.vs; dst.vdecl = src.vdecl; dst.fvf = src.fvf;
    memcpy(dst.vs_const, src.vs_const, sizeof dst.vs_const); memcpy(dst.vs_const_i, src.vs_const_i, sizeof dst.vs_const_i); memcpy(dst.vs_const_b, src.vs_const_b, sizeof dst.vs_const_b);
    memcpy(dst.lights, src.lights, sizeof dst.lights); dst.material = src.material;
    memcpy(dst.clip_planes, src.clip_planes, sizeof dst.clip_planes);
  }
  if (type == 1) {
    memcpy(dst.world, src.world, sizeof dst.world); memcpy(dst.view, src.view, sizeof dst.view); memcpy(dst.proj, src.proj, sizeof dst.proj); memcpy(dst.tex, src.tex, sizeof dst.tex);
    memcpy(dst.streams, src.streams, sizeof dst.streams); dst.index_buffer = src.index_buffer;
    memcpy(dst.viewport, src.viewport, sizeof dst.viewport); memcpy(dst.scissor, src.scissor, sizeof dst.scissor);
  }
}
#define DIFF_COPY(field) if (memcmp(&a.field, &b.field, sizeof a.field)) memcpy(&dst.field, &b.field, sizeof dst.field);
static void sb_apply_diff(D3DState& dst, const D3DState& a, const D3DState& b) {   // a = before, b = after recording
  for (int i = 0; i < 256; i++) if (a.rs[i] != b.rs[i]) dst.rs[i] = b.rs[i];
  for (int i = 0; i < 8; i++) for (int j = 0; j < 33; j++) if (a.tss[i][j] != b.tss[i][j]) dst.tss[i][j] = b.tss[i][j];
  for (int i = 0; i < 16; i++) for (int j = 0; j < 14; j++) if (a.ss[i][j] != b.ss[i][j]) dst.ss[i][j] = b.ss[i][j];
  for (int i = 0; i < 16; i++) if (a.textures[i] != b.textures[i]) dst.textures[i] = b.textures[i];
  DIFF_COPY(vs) DIFF_COPY(ps) DIFF_COPY(vdecl) DIFF_COPY(fvf) DIFF_COPY(index_buffer) DIFF_COPY(viewport) DIFF_COPY(scissor) DIFF_COPY(material)
  DIFF_COPY(world) DIFF_COPY(view) DIFF_COPY(proj) DIFF_COPY(tex) DIFF_COPY(streams) DIFF_COPY(lights) DIFF_COPY(vs_const) DIFF_COPY(ps_const)
}
DEV(CreateStateBlock, 2) {
  uint32_t id = new_obj(rt, D3DObj::StateBlock);
  StateBlockData& d = state_blocks()[id];
  d.type = rt.arg(1);
  d.snap.reset(new D3DState(d3d_state()));
  rt.g.at<uint32_t>(rt.arg(2)) = objs()[id].com;
  return 0;
});
DEV(BeginStateBlock, 0) { g_sb_record_base.reset(new D3DState(d3d_state())); return 0; });
DEV(EndStateBlock, 1) {
  if (!g_sb_record_base) return D3DERR_INVALIDCALL;
  uint32_t id = new_obj(rt, D3DObj::StateBlock);
  StateBlockData& d = state_blocks()[id];
  d.recorded = true;
  d.base = std::move(g_sb_record_base);
  d.snap.reset(new D3DState(d3d_state()));
  rt.g.at<uint32_t>(rt.arg(1)) = objs()[id].com;
  return 0;
});
COM_METHOD("d3d9", IDirect3DStateBlock9, Capture, 0) {
  auto it = state_blocks().find(com_user0(rt, rt.arg(0)));
  if (it == state_blocks().end()) return D3DERR_INVALIDCALL;
  if (it->second.recorded) sb_copy(*it->second.snap, d3d_state(), 1);   // re-capture the current values of what the block covers (all groups: superset)
  else sb_copy(*it->second.snap, d3d_state(), it->second.type);
  return 0;
});
COM_METHOD("d3d9", IDirect3DStateBlock9, Apply, 0) {
  auto it = state_blocks().find(com_user0(rt, rt.arg(0)));
  if (it == state_blocks().end()) return D3DERR_INVALIDCALL;
  if (it->second.recorded) sb_apply_diff(d3d_state(), *it->second.base, *it->second.snap);
  else sb_copy(d3d_state(), *it->second.snap, it->second.type);
  return 0;
});
COM_METHOD("d3d9", IDirect3DStateBlock9, GetDevice, 1) { rt.g.at<uint32_t>(rt.arg(1)) = g_device; addref(rt, g_device); return 0; });

bool d3d_save_screenshot(Runtime& rt, const char* path, uint32_t max_w, uint32_t* out_w, uint32_t* out_h) {
  uint32_t w = g_w, h = g_h;
  if (!w || !h) return false;
  static uint32_t sid = 0, sw = 0, sh = 0;   // one scratch sysmem surface, reused while the backbuffer size stays the same
  if (!sid || sw != w || sh != h) {
    sid = make_surface(rt, w, h, F_X8R8G8B8, false, false);
    objs()[sid].lv[0].data = rt.g.heap_alloc(objs()[sid].lv[0].size);
    sw = w; sh = h;
  }
  gfx()->copy_surface(rt, sid, g_backbuffer);
  const uint8_t* px = rt.g.ptr(objs()[sid].lv[0].data);
  uint32_t ow = (max_w && max_w < w) ? max_w : w, oh = (ow == w) ? h : std::max(1u, uint32_t(uint64_t(h) * ow / w));
  std::vector<uint8_t> rgb(size_t(ow) * oh * 3);
  for (uint32_t y = 0; y < oh; y++) {
    uint32_t y0 = uint64_t(y) * h / oh, y1 = std::max(y0 + 1, uint32_t(uint64_t(y + 1) * h / oh));
    for (uint32_t x = 0; x < ow; x++) {
      uint32_t x0 = uint64_t(x) * w / ow, x1 = std::max(x0 + 1, uint32_t(uint64_t(x + 1) * w / ow));
      uint32_t r = 0, g = 0, b = 0, n = 0;
      for (uint32_t yy = y0; yy < y1; yy++) for (uint32_t xx = x0; xx < x1; xx++) { const uint8_t* p = px + (size_t(yy) * w + xx) * 4; b += p[0]; g += p[1]; r += p[2]; n++; }
      uint8_t* o = &rgb[(size_t(y) * ow + x) * 3]; o[0] = uint8_t(r / n); o[1] = uint8_t(g / n); o[2] = uint8_t(b / n);
    }
  }
  if (out_w) *out_w = ow;
  if (out_h) *out_h = oh;
  return stbi_write_png(path, int(ow), int(oh), 3, rgb.data(), int(ow) * 3) != 0;
}

// D3DXSaveSurfaceToFile: `com` is the guest IDirect3DSurface9, `rect` an optional guest RECT, `fmt` a D3DXIMAGE_FILEFORMAT.
bool d3d_save_surface(Runtime& rt, uint32_t com, uint32_t rect, uint32_t fmt, const char* path) {
  uint32_t id = com_user0(rt, com);
  D3DObj& s = objs()[id]; D3DObj* owner;
  uint32_t w = s.width, h = s.height, format = s.format, data = surf_level(s, owner).data, pitch = surf_level(s, owner).pitch;
  uint32_t scratch = 0;
  struct Free { Runtime& rt; uint32_t& id; ~Free() { if (id) { rt.g.at<uint32_t>(objs()[id].com + 4) = 0; free_obj_memory(rt, id); } } } free_scratch{rt, scratch};
  if (!data) {   // GPU-only surface (backbuffer / render target): read it back into a scratch sysmem surface
    uint32_t sid = make_surface(rt, w, h, F_X8R8G8B8, false, false);
    objs()[sid].lv[0].data = rt.g.heap_alloc(objs()[sid].lv[0].size);
    gfx()->copy_surface(rt, sid, id);
    data = objs()[sid].lv[0].data; pitch = objs()[sid].lv[0].pitch; format = F_X8R8G8B8;
    scratch = sid;
  }
  uint32_t x0 = 0, y0 = 0, x1 = w, y1 = h;
  if (rect) { x0 = std::min(rt.g.at<uint32_t>(rect), w); y0 = std::min(rt.g.at<uint32_t>(rect + 4), h); x1 = std::min(rt.g.at<uint32_t>(rect + 8), w); y1 = std::min(rt.g.at<uint32_t>(rect + 12), h); }
  if (x1 <= x0 || y1 <= y0 || !w || !h) return false;
  uint32_t ow = x1 - x0, oh = y1 - y0;
  std::vector<uint8_t> rgb(size_t(ow) * oh * 3);
  const uint8_t* base = rt.g.ptr(data);
  for (uint32_t y = 0; y < oh; y++) for (uint32_t x = 0; x < ow; x++) {
    const uint8_t* p = base + size_t(y0 + y) * pitch; uint8_t* o = &rgb[(size_t(y) * ow + x) * 3];
    if (format == F_R5G6B5) { uint16_t v; memcpy(&v, p + (x0 + x) * 2, 2); o[0] = uint8_t((v >> 11) * 255 / 31); o[1] = uint8_t(((v >> 5) & 63) * 255 / 63); o[2] = uint8_t((v & 31) * 255 / 31); }
    else { p += (x0 + x) * 4; o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; }
  }
  int n = int(ow);
  switch (fmt) {
    case 0: return stbi_write_bmp(path, n, int(oh), 3, rgb.data()) != 0;
    case 1: return stbi_write_jpg(path, n, int(oh), 3, rgb.data(), 95) != 0;
    case 2: return stbi_write_tga(path, n, int(oh), 3, rgb.data()) != 0;
    default: return stbi_write_png(path, n, int(oh), 3, rgb.data(), n * 3) != 0;
  }
}

static void maybe_screenshot(Runtime& rt) {
  static const char* at = getenv("GTA_SHOT_AT_MS");
  if (!at) return;
  static std::vector<uint64_t> times = [] { std::vector<uint64_t> v; const char* p = getenv("GTA_SHOT_AT_MS"); while (*p) { v.push_back(strtoull(p, nullptr, 10)); while (*p && *p != ',') p++; if (*p == ',') p++; } return v; }();
  static size_t next = 0;
  if (next >= times.size() || rt.now_ms() - rt.start_ms < times[next]) return;
  char path[64]; snprintf(path, sizeof path, "/tmp/saif_shot_%zu.png", next);
  uint32_t w = 0, h = 0;
  d3d_save_screenshot(rt, path, 0, &w, &h);
  fprintf(stderr, "[shot] wrote %s (%ux%u)\n", path, w, h);
  next++;
}

// ---- queries ---------------------------------------------------------------------------------------------
DEV(CreateQuery, 2) {
  uint32_t id = new_obj(rt, D3DObj::Query);
  objs()[id].usage = rt.arg(1);
  rt.g.at<uint32_t>(rt.arg(2)) = objs()[id].com; return 0;
});
COM_METHOD("d3d9", IDirect3DQuery9, Issue, 1) { return 0; });
COM_METHOD("d3d9", IDirect3DQuery9, GetData, 3) { if (rt.arg(1) && rt.arg(2) >= 4) rt.g.at<uint32_t>(rt.arg(1)) = 1; return 0; });
COM_METHOD("d3d9", IDirect3DQuery9, GetDataSize, 0) { return 4; });

}  // namespace gta
