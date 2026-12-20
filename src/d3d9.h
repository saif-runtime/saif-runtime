#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "guest.h"

namespace gta {

enum D3DFmt : uint32_t {
  F_UNKNOWN = 0, F_R8G8B8 = 20, F_A8R8G8B8 = 21, F_X8R8G8B8 = 22, F_R5G6B5 = 23, F_X1R5G5B5 = 24, F_A1R5G5B5 = 25,
  F_A4R4G4B4 = 26, F_A8 = 28, F_X4R4G4B4 = 30, F_A8B8G8R8 = 32, F_X8B8G8R8 = 33, F_P8 = 41, F_L8 = 50, F_A8L8 = 51,
  F_V8U8 = 60, F_DXT1 = 0x31545844, F_DXT2 = 0x32545844, F_DXT3 = 0x33545844, F_DXT4 = 0x34545844, F_DXT5 = 0x35545844,
  F_D16 = 80, F_D24S8 = 75, F_D24X8 = 77, F_D32 = 71, F_INDEX16 = 101, F_INDEX32 = 102,
};
bool fmt_is_compressed(uint32_t f);
uint32_t fmt_bytes(uint32_t f);                                   // bytes per pixel (or per 4x4 block if compressed)
uint32_t level_pitch(uint32_t f, uint32_t w);                     // bytes per row (or per block row)
uint32_t level_size(uint32_t f, uint32_t w, uint32_t h);

struct D3DVertexElement { uint16_t stream, offset; uint8_t type, method, usage, usage_index; };

// Host-side record behind each guest COM object.
struct D3DObj {
  enum Kind { Texture, Surface, VertexBuffer, IndexBuffer, VertexDecl, VertexShader, PixelShader, Query, StateBlock, SwapChain, CubeTexture } kind;
  uint32_t com = 0;  // guest COM pointer
  // texture / surface
  uint32_t width = 0, height = 0, levels = 1, format = 0, usage = 0, pool = 0, multisample = 0;
  struct Level { uint32_t data = 0, pitch = 0, size = 0; uint32_t w = 0, h = 0; };
  std::vector<Level> lv;              // texture mip chain (guest memory)
  uint32_t parent = 0, parent_level = 0;  // surface -> owning texture id
  bool is_rt = false, is_depth = false;
  uint32_t lock_count = 0;
  // buffers
  uint32_t size = 0, fvf = 0, data = 0;
  // decl / shader
  std::vector<D3DVertexElement> elems;
  std::vector<uint32_t> tokens;
  uint32_t gpu = 0;                   // backend handle slot (0 = none)
  uint64_t version = 0;               // bumped on unlock/update so the backend re-uploads
  bool dirty = true;
  bool ro_lock = false;
  uint32_t churn = 0;
  uint32_t lock_lo = 0, lock_hi = 0, dyn_locks = 0;   // buffers: byte range of the open Lock, and locks that asked for DISCARD/NOOVERWRITE
  struct LockRec { uint64_t ver; uint32_t lo, hi; };  // byte range rewritten by the Unlock that produced `ver`
  std::vector<LockRec> lock_log; uint64_t log_floor = 0;   // versions <= log_floor can no longer be reconstructed from the log                 // gfx: times a cached conversion of this buffer was invalidated (high = dynamic)
  std::vector<uint32_t> level_surf;   // cached surface objects per mip level
  bool dead = false;
};

struct StreamBinding { uint32_t vb = 0, offset = 0, stride = 0; };

struct D3DState {
  uint32_t rs[256] = {};
  uint32_t tss[8][33] = {};
  uint32_t ss[16][14] = {};
  float world[4][16], view[16], proj[16], tex[8][16];
  uint32_t textures[16] = {};   // D3DObj ids
  StreamBinding streams[16];
  uint32_t index_buffer = 0;
  uint32_t vdecl = 0, fvf = 0, vs = 0, ps = 0;
  float vs_const[256 * 4] = {}, ps_const[224 * 4] = {};
  int32_t vs_const_i[16 * 4] = {}, ps_const_i[16 * 4] = {};
  uint32_t vs_const_b[16] = {}, ps_const_b[16] = {};
  float viewport[6] = {0, 0, 0, 0, 0, 1};  // x, y, w, h, minz, maxz
  int32_t scissor[4] = {};
  struct Material { float diffuse[4], ambient[4], specular[4], emissive[4], power; } material{};
  struct Light { uint32_t type; float diffuse[4], specular[4], ambient[4], position[3], direction[3], range, falloff, att0, att1, att2, theta, phi; bool enabled; bool valid; } lights[8] = {};
  uint32_t render_target = 0, depth_stencil = 0;
  float clip_planes[6][4] = {};
};

struct DrawCall {
  uint32_t prim_type = 0;          // D3DPT_*
  int32_t base_vertex = 0;
  uint32_t min_index = 0, num_verts = 0, start_index = 0, prim_count = 0;
  bool indexed = false;
  // user-pointer draws
  const uint8_t* up_vertices = nullptr; uint32_t up_vertex_bytes = 0, up_stride = 0;
  const uint8_t* up_indices = nullptr; bool up_index32 = false;
};

// Rendering backend behind the D3D9 layer. The default implementation does nothing (headless).
struct Gfx {
  virtual ~Gfx() {}
  virtual bool create_device(Runtime&, uint32_t w, uint32_t h, bool windowed, uint32_t msaa, bool vsync) { return true; }
  virtual void resize(uint32_t, uint32_t) {}
  virtual void begin_scene() {}
  virtual void end_scene() {}
  virtual void clear(const D3DState&, uint32_t flags, uint32_t color, float z, uint32_t stencil, uint32_t count, const int32_t* rects) {}
  virtual void draw(Runtime&, const D3DState&, const DrawCall&) {}
  virtual void present(Runtime&) {}
  virtual void release_object(uint32_t /*obj id*/) {}
  // StretchRect-style copy; rects are {left, top, right, bottom} in pixels (nullptr = whole surface)
  virtual void copy_surface(Runtime&, uint32_t /*dst obj*/, uint32_t /*src obj*/, const int32_t* /*src rect*/ = nullptr, const int32_t* /*dst rect*/ = nullptr) {}
  virtual void copy_front_buffer(Runtime& rt, uint32_t dst, uint32_t src) { copy_surface(rt, dst, src); }   // GetFrontBufferData
  // Show a full-window RGBA8 image (movie frame), letterboxed, bypassing the D3D backbuffer.
  virtual void present_image(const uint8_t* /*rgba*/, uint32_t /*w*/, uint32_t /*h*/) {}
};
Gfx* gfx();
void set_gfx(std::unique_ptr<Gfx> g);

D3DObj& d3d_obj(uint32_t id);
void d3d_describe_heap(uint32_t user_addr);   // crash diagnostics: which D3D resource (if any) owns the guest heap block at user_addr
uint32_t d3d_new_texture(Runtime& rt, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);   // -> guest COM pointer
void d3d_free_texture(Runtime& rt, uint32_t com);   // host-owned texture no longer needed: free its guest memory and backend object
void d3d_texture_touch(uint32_t id);   // after writing level data from the host: make the backend re-upload
D3DState& d3d_state();
uint32_t d3d_backbuffer_id();
uint32_t d3d_width();
uint32_t d3d_height();
// Copies the (just completed) backbuffer to a PNG, box-downscaled to at most max_w pixels wide (0 = full size). Returns false on failure.
bool d3d_save_screenshot(Runtime& rt, const char* path, uint32_t max_w, uint32_t* out_w, uint32_t* out_h);
bool d3d_save_surface(Runtime& rt, uint32_t com, uint32_t rect, uint32_t fmt, const char* host_path);   // D3DXSaveSurfaceToFile backend

}  // namespace gta
