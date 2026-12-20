// HLSL (the subset mods use: scalar/vector math, helper functions, loops/branches, tex2D*, VPOS) -> MSL, for D3DCompile.
// There is no D3D bytecode in between: the compiled "blob" carries the finished MSL plus the interface the Metal backend needs, and
// d3d_translate_shader() hands it straight back (see hlsl_decode).
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "d3dshader.h"

namespace gta {

using HlslDefines = std::vector<std::pair<std::string, std::string>>;

// target: "ps_3_0" / "vs_3_0" (any ps_*/vs_*); entry: the function to compile.
bool hlsl_compile(const std::string& src, const HlslDefines& defines, const std::string& entry, const std::string& target, ShaderTx& out, std::string& err);

// "Bytecode" container for a compiled shader. Tokens look like a shader to the D3D9 object layer (version token first, 0x0000ffff last).
void hlsl_encode(const ShaderTx& tx, std::vector<uint32_t>& tokens);
bool hlsl_is_blob(const std::vector<uint32_t>& tokens);
bool hlsl_decode(const std::vector<uint32_t>& tokens, ShaderTx& out);

}  // namespace gta
