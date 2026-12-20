// d3dcompiler_47.dll: D3DCompile for mods that build their shaders from HLSL at run time. The HLSL is translated straight to MSL (hlsl.cpp); the
// blob it returns is what the mod then passes to CreatePixelShader / CreateVertexShader, where d3d_translate_shader() recognises it.
#include <cstdio>
#include <cstring>

#include "com.h"
#include "hlsl.h"
#include "win32.h"

namespace gta {

static ComDef ID3DBlob("d3dcompiler_47", "ID3DBlob", {"QueryInterface", "AddRef", "Release", "GetBufferPointer", "GetBufferSize"});
COM_METHOD("d3dcompiler_47", ID3DBlob, GetBufferPointer, 0) { return com_user0(rt, rt.arg(0)); });
COM_METHOD("d3dcompiler_47", ID3DBlob, GetBufferSize, 0) { return com_user1(rt, rt.arg(0)); });

static uint32_t make_blob(Runtime& rt, const void* data, size_t n) {
  uint32_t buf = rt.g.heap_alloc(uint32_t(n ? n : 1));
  memcpy(rt.g.ptr(buf), data, n);
  return com_new(rt, "ID3DBlob", buf, uint32_t(n));
}

// HRESULT D3DCompile(src, size, sourceName, D3D_SHADER_MACRO* defines, ID3DInclude*, entry, target, flags1, flags2, ID3DBlob** code, ID3DBlob** errors)
API("d3dcompiler_47", D3DCompile, 11) {
  uint32_t srcp = rt.arg(0), size = rt.arg(1), defp = rt.arg(3), include = rt.arg(4), entryp = rt.arg(5), targetp = rt.arg(6), codep = rt.arg(9), errp = rt.arg(10);
  if (!srcp || !codep) return 0x80070057;
  std::string src(reinterpret_cast<const char*>(rt.g.ptr(srcp)), size);
  if (size_t z = src.find('\0'); z != std::string::npos) src.resize(z);
  HlslDefines defs;
  if (defp) for (uint32_t p = defp; rt.g.at<uint32_t>(p); p += 8) defs.emplace_back(rt.str(rt.g.at<uint32_t>(p)), rt.g.at<uint32_t>(p + 4) ? rt.str(rt.g.at<uint32_t>(p + 4)) : "");
  std::string entry = entryp ? rt.str(entryp) : "main", target = targetp ? rt.str(targetp) : "ps_3_0", err;
  (void)include;
  ShaderTx tx;
  if (!hlsl_compile(src, defs, entry, target, tx, err)) {
    std::string m = "HLSL error (" + (srcp && rt.arg(2) ? rt.str(rt.arg(2)) : std::string("shader")) + "): " + err + "\n";
    fprintf(stderr, "[d3dcompiler] %s", m.c_str());
    if (errp) rt.g.at<uint32_t>(errp) = make_blob(rt, m.c_str(), m.size() + 1);
    if (codep) rt.g.at<uint32_t>(codep) = 0;
    return 0x80004005;
  }
  std::vector<uint32_t> tokens;
  hlsl_encode(tx, tokens);
  if (getenv("GTA_SHADER_LOG")) fprintf(stderr, "[d3dcompiler] %s %s -> %zu bytes of MSL\n", entry.c_str(), target.c_str(), tx.msl.size());
  rt.g.at<uint32_t>(codep) = make_blob(rt, tokens.data(), tokens.size() * 4);
  if (errp) rt.g.at<uint32_t>(errp) = 0;
  return 0;
});

}  // namespace gta
