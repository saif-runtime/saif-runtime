// D3D9 shader bytecode (vs_1_1..vs_3_0, ps_2_0..ps_3_0) -> Metal Shading Language source.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace gta {

struct ShaderInput { uint32_t reg, usage, index; };   // vertex shader input register and its declared D3DDECLUSAGE

struct ShaderTx {
  bool is_vs = false;
  uint32_t major = 0, minor = 0;
  std::string msl;                 // function source (no prelude): "vs_main" or "ps_main"
  std::vector<ShaderInput> inputs; // vs: input registers v# that the function reads
  uint32_t sampler_mask = 0;       // ps: used sampler registers
  uint32_t sampler_type[16] = {};  // 2 = 2D, 3 = cube, 4 = volume
  bool writes_depth = false;
  struct DefF { uint32_t reg; float v[4]; };
  struct DefI { uint32_t reg; int32_t v[4]; };
  struct DefB { uint32_t reg; uint32_t v; };
  std::vector<DefF> def_f; std::vector<DefI> def_i; std::vector<DefB> def_b;   // `def` constants: the host overlays them on the constant registers
};

bool d3d_translate_shader(const std::vector<uint32_t>& tokens, ShaderTx& out, std::string& err);
std::string d3d_ps_epilogue(bool writes_depth);   // alpha test + fog + return, after the pixel shader body has set `oc0` (and `od` for depth)
const char* d3d_shader_prelude();   // shared MSL declarations (stage interface, constant buffers) both stages include

}  // namespace gta
