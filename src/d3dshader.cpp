// D3D9 shader bytecode -> MSL. Covers vs_1_1..3_0 and ps_2_0..3_0 (the pixel stage of ps_1_x is not translated): arithmetic, matrix, texld family,
// relative constant addressing, and structured flow control (if/ifc/else/loop/rep/break). call/ret and predication are not supported.
#include "d3dshader.h"
#include "hlsl.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace gta {

const char* d3d_shader_prelude() {
  return R"MSL(
#include <metal_stdlib>
using namespace metal;
struct SOut {
  float4 pos [[position]];
  float4 color [[user(locn0)]]; float4 spec [[user(locn1)]];
  float4 uv0 [[user(locn2)]]; float4 uv1 [[user(locn3)]]; float4 uv2 [[user(locn4)]]; float4 uv3 [[user(locn5)]];
  float fog [[user(locn6)]];
  float4 uv4 [[user(locn7)]]; float4 uv5 [[user(locn8)]]; float4 uv6 [[user(locn9)]]; float4 uv7 [[user(locn10)]];
};
struct VCons { float4 cf[256]; int4 ci[16]; uint cb[16]; uint4 misc; float4 fog; };   // misc.x: projected-texcoord bits, misc.y: pixel stage is fixed function; fog: x start, y end, z density, w mode (0 off, 1 exp, 2 exp2, 3 linear)
struct PCons { float4 cf[224]; int4 ci[16]; uint cb[16]; float4 fogcolor; float4 params; };   // params: x alpha ref, y alpha func (1..8), z fog enable
static float sat1(float x) { return clamp(x, 0.0, 1.0); }
)MSL";
}

std::string d3d_ps_epilogue(bool writes_depth) {
  std::string o;
  o += "  float4 res = oc0;\n";
  o += "  uint fn = uint(u.params.y);\n  if (fn != 8u && fn != 0u) {\n    float ref = u.params.x, al = res.a;\n"
       "    bool pass = fn == 1u ? false : fn == 2u ? al < ref : fn == 3u ? al == ref : fn == 4u ? al <= ref : fn == 5u ? al > ref : fn == 6u ? al != ref : al >= ref;\n"
       "    if (!pass) discard_fragment();\n  }\n";
  o += "  if (u.params.z > 0.0) res.rgb = mix(u.fogcolor.rgb, res.rgb, in.fog);\n";
  o += writes_depth ? "  POut po; po.c = res; po.d = od.x; return po;\n}\n" : "  return res;\n}\n";
  return o;
}

namespace {

enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_RASTOUT = 4, R_ATTROUT = 5, R_TEXCRDOUT = 6, R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9,
       R_SAMPLER = 10, R_CONST2 = 11, R_CONST3 = 12, R_CONST4 = 13, R_CONSTBOOL = 14, R_LOOP = 15, R_MISC = 17, R_PRED = 19 };

struct Op { int nd, ns; };   // destination / source operand counts by opcode

static bool op_info(uint32_t op, Op& o) {
  switch (op) {
    case 0: o = {0, 0}; return true;                                         // nop
    case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 34: case 35: case 36: case 46: case 78: case 79: case 91: case 92: o = {1, 1}; return true;   // mov rcp rsq exp log lit frc sgn(abs) nrm mova expp logp dsx dsy
    case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: case 20: case 21: case 22: case 23: case 24: case 32: case 33: o = {1, 2}; return true;
    case 4: case 18: case 88: case 90: case 80: o = {1, 3}; return true;      // mad lrp cmp dp2add cnd
    case 37: o = {1, 1}; return true;                                        // sincos (extra operands skipped via the length field)
    case 66: o = {1, 2}; return true;                                        // texld
    case 65: o = {1, 0}; return true;                                        // texkill (dst only)
    case 27: case 41: case 45: o = {0, 2}; return true;                      // loop ifc breakc
    case 38: case 40: o = {0, 1}; return true;                               // rep if
    case 39: case 29: case 42: case 43: case 44: o = {0, 0}; return true;    // endrep endloop else endif break
    case 95: o = {1, 2}; return true;                                        // texldl
    default: return false;
  }
}

struct Param { uint32_t type = 0, num = 0, swz = 0xE4, mod = 0, mask = 0xF, dmod = 0; int shift = 0; bool rel = false; uint32_t rtype = 0, rnum = 0, rcomp = 0; };

struct Tx {
  const std::vector<uint32_t>& t;
  ShaderTx& out;
  std::string err;
  bool vs = false; uint32_t major = 0, minor = 0;
  size_t pos = 0;
  int max_temp = -1;
  std::string body;
  int indent = 1;
  // declarations
  std::map<uint32_t, ShaderInput> vin;                   // vs input reg -> usage
  std::map<uint32_t, std::pair<uint32_t, uint32_t>> pin;   // ps sm3 input reg -> (usage, index)
  std::map<uint32_t, std::pair<uint32_t, uint32_t>> vout;  // vs sm3 output reg -> (usage, index)
  std::set<uint32_t> ps_uv;                                // ps texcoords read
  std::set<uint32_t> ocs;                                  // color outputs written
  bool uses_a0 = false, uses_loop = false, uses_vface = false, uses_vpos = false;
  bool sm3 = false;

  Tx(const std::vector<uint32_t>& tk, ShaderTx& o) : t(tk), out(o) {}

  uint32_t next() { return pos < t.size() ? t[pos++] : 0xffffffffu; }

  static uint32_t rtype_of(uint32_t tok) { return ((tok >> 28) & 7) | ((tok >> 8) & 0x18); }

  Param read_dst(uint32_t tok) {
    Param p; p.type = rtype_of(tok); p.num = tok & 0x7ff; p.mask = (tok >> 16) & 0xf; p.dmod = (tok >> 20) & 0xf;
    int sh = (tok >> 24) & 0xf; p.shift = sh > 7 ? sh - 16 : sh;
    if ((tok >> 13) & 1) { p.rel = true; if (major >= 2 || sm3) { uint32_t r = next(); p.rtype = rtype_of(r); p.rnum = r & 0x7ff; p.rcomp = (r >> 16) & 3; } else { p.rtype = R_ADDR; p.rnum = 0; } }
    return p;
  }
  Param read_src(uint32_t tok) {
    Param p; p.type = rtype_of(tok); p.num = tok & 0x7ff; p.swz = (tok >> 16) & 0xff; p.mod = (tok >> 24) & 0xf;
    if ((tok >> 13) & 1) {
      p.rel = true;
      if (major >= 2) { uint32_t r = next(); p.rtype = rtype_of(r); p.rnum = r & 0x7ff; p.rcomp = ((r >> 16) & 3); }
      else { p.rtype = R_ADDR; p.rnum = 0; p.rcomp = 0; }
    }
    return p;
  }

  void line(const std::string& s) { body.append(size_t(indent) * 2, ' '); body += s; body += '\n'; }

  std::string rel_index(const Param& p) {
    if (p.rtype == R_LOOP) { uses_loop = true; return "aL"; }
    uses_a0 = true;
    return std::string("a0.") + "xyzw"[p.rcomp & 3];
  }

  // The register as a float4 expression (before swizzle and modifiers).
  std::string reg(const Param& p, bool& ok) {
    char b[96];
    switch (p.type) {
      case R_TEMP: if (int(p.num) > max_temp) max_temp = int(p.num); snprintf(b, sizeof b, "r%u", p.num); return b;
      case R_INPUT:
        if (vs) {
          if (!vin.count(p.num)) {   // vs_1_1 has no declarations: fixed register meanings
            static const uint32_t fu[15] = {0, 1, 2, 3, 4, 10, 10, 5, 5, 5, 5, 5, 5, 5, 5};
            uint32_t idx = p.num == 6 ? 1 : p.num >= 7 ? p.num - 7 : 0;
            vin[p.num] = {p.num, p.num < 15 ? fu[p.num] : 5, idx};
          }
          if (p.rel) { ok = false; return "float4(0)"; }
          snprintf(b, sizeof b, "in.v%u", p.num); return b;
        } else {
          if (!sm3) { snprintf(b, sizeof b, p.num == 0 ? "in.color" : "in.spec"); return b; }
          auto it = pin.find(p.num);
          if (it == pin.end()) return "float4(0)";
          uint32_t u = it->second.first, ix = it->second.second;
          if (u == 10) return ix == 0 ? "in.color" : "in.spec";
          if (u == 5) { ps_uv.insert(ix); snprintf(b, sizeof b, "in.uv%u", ix); return b; }
          if (u == 11) return "float4(in.fog)";
          return "float4(0)";
        }
      case R_CONST: case R_CONST2: case R_CONST3: case R_CONST4: {
        uint32_t n = p.num + (p.type == R_CONST ? 0 : p.type == R_CONST2 ? 2048 : p.type == R_CONST3 ? 4096 : 6144);
        if (p.rel) snprintf(b, sizeof b, "u.cf[clamp(int(%u) + %s, 0, %d)]", n, rel_index(p).c_str(), vs ? 255 : 223);
        else snprintf(b, sizeof b, "u.cf[%u]", n < (vs ? 256u : 224u) ? n : 0u);
        return b;
      }
      case R_CONSTINT: snprintf(b, sizeof b, "float4(u.ci[%u & 15])", p.num); return b;
      case R_CONSTBOOL: snprintf(b, sizeof b, "float4(u.cb[%u & 15] != 0)", p.num); return b;
      case R_ADDR:
        if (vs) { uses_a0 = true; return "float4(a0)"; }
        if (int(p.num) < 8) { ps_uv.insert(p.num); snprintf(b, sizeof b, "in.uv%u", p.num); return b; }   // ps t#
        ok = false; return "float4(0)";
      case R_LOOP: uses_loop = true; return "float4(aL)";
      case R_MISC: if (p.num == 0) { uses_vpos = true; return "float4(in.pos.xy, 0.0, 0.0)"; } uses_vface = true; return "float4(face ? 1.0 : -1.0)";
      default: ok = false; return "float4(0)";
    }
  }

  std::string swz_str(uint32_t s) {
    static const char c[] = "xyzw";
    if (s == 0xE4) return "";
    std::string r = ".";
    for (int i = 0; i < 4; i++) r += c[(s >> (2 * i)) & 3];
    return r;
  }

  std::string src(uint32_t tok) {
    Param p = read_src(tok);
    bool ok = true;
    std::string e = reg(p, ok);
    if (!ok) err = "unsupported source register type " + std::to_string(p.type);
    if (p.type == R_CONSTBOOL || p.type == R_CONSTINT) {}
    e = "(" + e + ")" + swz_str(p.swz);
    switch (p.mod) {
      case 1: e = "(-" + e + ")"; break;
      case 2: e = "(" + e + " - 0.5)"; break;
      case 3: e = "(-(" + e + " - 0.5))"; break;
      case 4: e = "(2.0 * (" + e + " - 0.5))"; break;
      case 5: e = "(-2.0 * (" + e + " - 0.5))"; break;
      case 6: e = "(1.0 - " + e + ")"; break;
      case 7: e = "(2.0 * " + e + ")"; break;
      case 8: e = "(-2.0 * " + e + ")"; break;
      case 9: e = "(" + e + " / (" + e + ").zzzz)"; break;
      case 10: e = "(" + e + " / (" + e + ").wwww)"; break;
      case 11: e = "abs(" + e + ")"; break;
      case 12: e = "(-abs(" + e + "))"; break;
      default: break;
    }
    return e;
  }

  // Destination as (lvalue prefix, mask string); returns false when the register is unsupported.
  bool dst_name(const Param& p, std::string& name, bool& scalar_fog) {
    char b[48]; scalar_fog = false;
    switch (p.type) {
      case R_TEMP: if (int(p.num) > max_temp) max_temp = int(p.num); snprintf(b, sizeof b, "r%u", p.num); name = b; return true;
      case R_ADDR:
        if (vs) { uses_a0 = true; name = "a0v"; return true; }
        if (int(p.num) < 8) { name = "tmp_t"; return true; }
        return false;
      case R_RASTOUT: name = p.num == 0 ? "oPos" : p.num == 1 ? "oFog" : "oPts"; return true;
      case R_ATTROUT: snprintf(b, sizeof b, "oD%u", p.num & 1); name = b; return true;
      case R_TEXCRDOUT:
        if (!sm3) { snprintf(b, sizeof b, "oT%u", p.num & 7); name = b; return true; }
        snprintf(b, sizeof b, "oR%u", p.num & 15); name = b; return true;   // sm3 output register, routed at the end by its dcl
      case R_COLOROUT: snprintf(b, sizeof b, "oc%u", p.num & 3); ocs.insert(p.num & 3); name = b; return true;
      case R_DEPTHOUT: name = "od"; out.writes_depth = true; return true;
      default: return false;
    }
  }

  void assign(const Param& d, const std::string& rhs4) {
    std::string name; bool sf;
    if (!dst_name(d, name, sf)) { err = "unsupported destination register type " + std::to_string(d.type); return; }
    std::string r = rhs4;
    if (d.shift) { char b[32]; snprintf(b, sizeof b, " * %g", d.shift > 0 ? double(1 << d.shift) : 1.0 / double(1 << -d.shift)); r = "(" + r + ")" + b; }
    if (d.dmod & 1) r = "saturate(" + r + ")";
    static const char c[] = "xyzw";
    std::string m;
    for (int i = 0; i < 4; i++) if (d.mask & (1 << i)) m += c[i];
    if (m.empty()) return;
    if (name == "a0v") { line("a0." + m + " = int4(" + std::string(vs && major < 2 ? "floor" : "rint") + "(" + r + "))." + m + ";"); return; }
    if (name == "tmp_t") return;
    if (m == "xyzw") line(name + " = " + r + ";");
    else line(name + "." + m + " = (" + r + ")." + m + ";");
  }

  std::string s4(const std::string& scalar) { return "float4(" + scalar + ")"; }

  bool run() {
    uint32_t ver = next();
    uint32_t kind = ver >> 16;
    if (kind != 0xFFFE && kind != 0xFFFF) { err = "bad version token"; return false; }
    vs = kind == 0xFFFE; major = (ver >> 8) & 0xff; minor = ver & 0xff; sm3 = major >= 3;
    out.is_vs = vs; out.major = major; out.minor = minor;
    if (!vs && major < 2) { err = "ps_1_x is not supported"; return false; }
    while (pos < t.size() && err.empty()) {
      size_t start = pos;
      uint32_t tok = next();
      uint32_t op = tok & 0xffff;
      if (op == 0xFFFF) break;
      if (op == 0xFFFE) { pos = start + 1 + ((tok >> 16) & 0x7fff); continue; }
      if (op == 0xFFFD) continue;   // phase
      size_t len = major >= 2 ? (tok >> 24) & 0xf : 0;
      size_t end = len ? start + 1 + len : 0;
      if (tok & (1u << 28) && major >= 2 && op != 31) { /* predicated: treated as unpredicated (unsupported) */ }
      if (!instr(op, tok)) break;
      if (end && err.empty()) pos = end;
    }
    if (!err.empty()) return false;
    return finish();
  }

  bool instr(uint32_t op, uint32_t tok) {
    char b[200];
    if (op == 31) {   // dcl
      uint32_t u = next(), d = next();
      Param p = read_dst(d);
      uint32_t usage = u & 0x1f, idx = (u >> 16) & 0xf;
      if (p.type == R_SAMPLER) { out.sampler_mask |= 1u << p.num; out.sampler_type[p.num & 15] = (u >> 27) & 0xf; }
      else if (vs && p.type == R_INPUT) vin[p.num] = {p.num, usage, idx};
      else if (vs && (p.type == R_TEXCRDOUT || p.type == R_ATTROUT || p.type == R_RASTOUT)) vout[p.num] = {usage, idx};
      else if (!vs && p.type == R_INPUT) pin[p.num] = {usage, idx};
      else if (!vs && p.type == R_ADDR) {}
      return true;
    }
    if (op == 81) {   // def c#
      Param p = read_dst(next()); ShaderTx::DefF f{p.num, {}};
      for (int i = 0; i < 4; i++) { uint32_t v = next(); memcpy(&f.v[i], &v, 4); }
      out.def_f.push_back(f); return true;
    }
    if (op == 48) { Param p = read_dst(next()); ShaderTx::DefI f{p.num, {}}; for (int i = 0; i < 4; i++) f.v[i] = int32_t(next()); out.def_i.push_back(f); return true; }
    if (op == 47) { Param p = read_dst(next()); ShaderTx::DefB f{p.num, next()}; out.def_b.push_back(f); return true; }
    Op oi;
    if (!op_info(op, oi)) { snprintf(b, sizeof b, "unsupported opcode %u", op); err = b; return false; }
    Param d; std::string s[3];
    if (oi.nd) d = read_dst(next());
    if (op == 66 || op == 95) {   // texld dst, coord, sampler
      std::string coord = src(next());
      uint32_t st = next(); uint32_t sn = st & 0x7ff;
      uint32_t ctl = (tok >> 16) & 0xff;
      if (!(out.sampler_mask & (1u << sn))) { out.sampler_mask |= 1u << sn; out.sampler_type[sn] = 2; }
      bool cube = out.sampler_type[sn] == 3;
      std::string c = coord;
      std::string e;
      if (op == 95) { snprintf(b, sizeof b, "t%u.sample(s%u, %s.%s, level(%s.w))", sn, sn, c.c_str(), cube ? "xyz" : "xy", c.c_str()); e = b; }
      else if (ctl == 1) { snprintf(b, sizeof b, "t%u.sample(s%u, (%s / %s.wwww).%s)", sn, sn, c.c_str(), c.c_str(), cube ? "xyz" : "xy"); e = b; }
      else if (ctl == 2) { snprintf(b, sizeof b, "t%u.sample(s%u, %s.%s, bias(%s.w))", sn, sn, c.c_str(), cube ? "xyz" : "xy", c.c_str()); e = b; }
      else { snprintf(b, sizeof b, "t%u.sample(s%u, %s.%s)", sn, sn, c.c_str(), cube ? "xyz" : "xy"); e = b; }
      assign(d, e);
      return true;
    }
    if (op == 65) {   // texkill
      Param p; p.type = d.type; p.num = d.num; p.swz = 0xE4;
      bool ok = true; std::string e = reg(p, ok);
      line("if (any((" + e + ").xyz < 0.0)) discard_fragment();");
      return true;
    }
    if (op >= 20 && op <= 24) {   // matrix * vector: the rows are consecutive registers of the second source (constants, or temporaries built by the shader)
      s[0] = src(next());
      Param mp = read_src(next());
      int rows = op == 20 ? 4 : op == 21 ? 3 : op == 22 ? 4 : op == 23 ? 3 : 2, w = (op == 20 || op == 21) ? 4 : 3;
      std::string r[4];
      for (int i = 0; i < rows; i++) {
        Param rp = mp; rp.num += i; bool ok = true;
        std::string row = reg(rp, ok);
        if (!ok) { err = "unsupported matrix register type " + std::to_string(mp.type); return false; }
        r[i] = w == 4 ? "dot(" + s[0] + ", " + row + ")" : "dot((" + s[0] + ").xyz, (" + row + ").xyz)";
      }
      std::string e = "float4(" + r[0] + ", " + r[1] + ", " + (rows > 2 ? r[2] : "0.0") + ", " + (rows > 3 ? r[3] : "0.0") + ")";
      Param dd = d; if (rows < 4) dd.mask &= rows == 2 ? 3 : 7;
      assign(dd, e);
      return true;
    }
    for (int i = 0; i < oi.ns; i++) s[i] = src(next());
    // control flow
    switch (op) {
      case 0: return true;
      case 40: line("if (" + s[0] + ".x != 0.0) {"); indent++; return true;
      case 41: {
        static const char* cm[] = {"?", ">", "==", ">=", "<", "!=", "<="};
        uint32_t c = (tok >> 16) & 7;
        line("if (" + s[0] + ".x " + (c >= 1 && c <= 6 ? cm[c] : "==") + " " + s[1] + ".x) {"); indent++; return true;
      }
      case 42: indent--; line("} else {"); indent++; return true;
      case 43: case 29: case 39: indent--; line("}"); return true;
      case 44: line("break;"); return true;
      case 45: {
        static const char* cm[] = {"?", ">", "==", ">=", "<", "!=", "<="};
        uint32_t c = (tok >> 16) & 7;
        line("if (" + s[0] + ".x " + (c >= 1 && c <= 6 ? cm[c] : "==") + " " + s[1] + ".x) break;"); return true;
      }
      case 38: {   // rep i#: s[0] is an integer constant register read as float4
        line("for (int rc = 0, rn = int(" + s[0] + ".x); rc < rn; rc++) {"); indent++; return true;
      }
      case 27: {   // loop aL, i#
        uses_loop = true;
        line("for (int lc = 0, ln = int(" + s[1] + ".x), aL = int(" + s[1] + ".y), lst = int(" + s[1] + ".z); lc < ln; lc++, aL += lst) {"); indent++; return true;
      }
      default: break;
    }
    const std::string &a = s[0], &c1 = s[1], &c2 = s[2];
    std::string e;
    switch (op) {
      case 1: e = a; break;
      case 2: e = a + " + " + c1; break;
      case 3: e = a + " - " + c1; break;
      case 4: e = a + " * " + c1 + " + " + c2; break;
      case 5: e = a + " * " + c1; break;
      case 6: e = s4("1.0 / (" + a + ").x"); break;
      case 7: e = s4("rsqrt(abs((" + a + ").x))"); break;
      case 8: e = s4("dot((" + a + ").xyz, (" + c1 + ").xyz)"); break;
      case 9: e = s4("dot(" + a + ", " + c1 + ")"); break;
      case 10: e = "min(" + a + ", " + c1 + ")"; break;
      case 11: e = "max(" + a + ", " + c1 + ")"; break;
      case 12: e = "float4(" + a + " < " + c1 + ")"; break;
      case 13: e = "float4(" + a + " >= " + c1 + ")"; break;
      case 14: case 78: e = s4("exp2((" + a + ").x)"); break;
      case 15: case 79: e = s4("log2(abs((" + a + ").x))"); break;
      case 16: e = "float4(1.0, max((" + a + ").x, 0.0), (" + a + ").x > 0.0 ? pow(max((" + a + ").y, 0.0), clamp((" + a + ").w, -128.0, 128.0)) : 0.0, 1.0)"; break;
      case 17: e = "float4(1.0, (" + a + ").y * (" + c1 + ").y, (" + a + ").z, (" + c1 + ").w)"; break;
      case 18: e = "mix(" + c2 + ", " + c1 + ", " + a + ")"; break;
      case 19: e = "fract(" + a + ")"; break;
      case 32: e = s4("pow(abs((" + a + ").x), (" + c1 + ").x)"); break;
      case 33: e = "float4(cross((" + a + ").xyz, (" + c1 + ").xyz), 0.0)"; break;
      case 34: e = "sign(" + a + ")"; break;
      case 35: e = "abs(" + a + ")"; break;
      case 36: e = a + " * rsqrt(dot((" + a + ").xyz, (" + a + ").xyz))"; break;
      case 37: e = "float4(cos((" + a + ").x), sin((" + a + ").x), 0.0, 0.0)"; break;
      case 46: e = a; break;   // mova: handled by the a0 destination
      case 80: e = "select(" + c2 + ", " + c1 + ", (" + a + ").wwww > 0.5)"; break;
      case 88: e = "select(" + c2 + ", " + c1 + ", " + a + " >= 0.0)"; break;
      case 90: e = s4("dot((" + a + ").xy, (" + c1 + ").xy) + (" + c2 + ").x"); break;
      case 91: e = "dfdx(" + a + ")"; break;
      case 92: e = "dfdy(" + a + ")"; break;
      default: err = "unhandled opcode " + std::to_string(op); return false;
    }
    assign(d, e);
    return true;
  }

  bool finish() {
    std::string o;
    char b[256];
    if (vs) {
      o += "struct VIn {\n";
      for (auto& kv : vin) { snprintf(b, sizeof b, "  float4 v%u [[attribute(%u)]];\n", kv.first, kv.first); o += b; out.inputs.push_back(kv.second); }
      if (vin.empty()) o += "  float4 unused [[attribute(0)]];\n";
      o += "};\n";
      o += "vertex SOut vs_main(VIn in [[stage_in]], constant VCons& u [[buffer(1)]]) {\n";
    } else {
      o += "struct PIn {\n  float4 pos [[position]];\n  float4 color [[user(locn0)]]; float4 spec [[user(locn1)]];\n";
      for (uint32_t i = 0; i < 4; i++) { snprintf(b, sizeof b, "  float4 uv%u [[user(locn%u)]];\n", i, 2 + i); o += b; }
      o += "  float fog [[user(locn6)]];\n";
      for (uint32_t i : ps_uv) if (i >= 4 && i < 8) { snprintf(b, sizeof b, "  float4 uv%u [[user(locn%u)]];\n", i, 3 + i); o += b; }
      o += "};\n";
      if (out.writes_depth) o += "struct POut { float4 c [[color(0)]]; float d [[depth(any)]]; };\n";
      o += out.writes_depth ? "fragment POut ps_main(PIn in [[stage_in]], bool face [[front_facing]], constant PCons& u [[buffer(1)]]" : "fragment float4 ps_main(PIn in [[stage_in]], bool face [[front_facing]], constant PCons& u [[buffer(1)]]";
      for (uint32_t i = 0; i < 16; i++) if (out.sampler_mask & (1u << i)) {
        bool cube = out.sampler_type[i] == 3;
        snprintf(b, sizeof b, ", %s<float> t%u [[texture(%u)]], sampler s%u [[sampler(%u)]]", cube ? "texturecube" : "texture2d", i, i, i, i); o += b;
      }
      o += ") {\n";
    }
    for (int i = 0; i <= max_temp; i++) { snprintf(b, sizeof b, "  float4 r%d = float4(0.0);\n", i); o += b; }
    if (uses_a0 || vs) o += "  int4 a0 = int4(0);\n";
    if (vs) {
      o += "  float4 oPos = float4(0.0), oD0 = float4(0.0), oD1 = float4(0.0), oFog = float4(1.0), oPts = float4(0.0);\n";
      o += "  float4 oT0 = float4(0.0), oT1 = float4(0.0), oT2 = float4(0.0), oT3 = float4(0.0), oT4 = float4(0.0), oT5 = float4(0.0), oT6 = float4(0.0), oT7 = float4(0.0);\n";
      o += "  float4 oR0=float4(0.0),oR1=float4(0.0),oR2=float4(0.0),oR3=float4(0.0),oR4=float4(0.0),oR5=float4(0.0),oR6=float4(0.0),oR7=float4(0.0),oR8=float4(0.0),oR9=float4(0.0),oR10=float4(0.0),oR11=float4(0.0),oR12=float4(0.0),oR13=float4(0.0),oR14=float4(0.0),oR15=float4(0.0);\n";
    } else {
      o += "  float4 oc0 = float4(0.0), oc1 = float4(0.0), oc2 = float4(0.0), oc3 = float4(0.0); float4 od = float4(0.0);\n";
    }
    o += body;
    if (vs) {
      if (sm3) {
        static const char* nm[] = {"", "", "", "", "", "", "", "", "", "", "", "", "", "", "", ""};
        (void)nm;
        for (auto& kv : vout) {
          uint32_t u = kv.second.first, ix = kv.second.second;
          snprintf(b, sizeof b, "oR%u", kv.first & 15);
          std::string r = b;
          if (u == 0 || u == 9) o += "  oPos = " + r + ";\n";
          else if (u == 10) o += std::string(ix == 0 ? "  oD0 = " : "  oD1 = ") + r + ";\n";
          else if (u == 5 && ix < 8) o += "  oT" + std::to_string(ix) + " = " + r + ";\n";
          else if (u == 11) o += "  oFog = " + r + ";\n";
        }
      }
      o += "  SOut o;\n  o.pos = oPos; o.color = oD0; o.spec = oD1; o.fog = 1.0;\n";
      // The pipeline's vertex fog from view depth: a shader's own oFog is a game-specific convention, so it is not used (the fixed-function look is what the game expects).
      o += "  if (u.fog.w > 0.0) {\n    float d = abs(oPos.w); uint m = uint(u.fog.w); float f = 1.0;\n"
           "    if (m == 3u) f = (u.fog.y - d) / (u.fog.y - u.fog.x); else if (m == 1u) f = exp(-d * u.fog.z); else if (m == 2u) f = exp(-(d * u.fog.z) * (d * u.fog.z));\n"
           "    o.fog = clamp(f, 0.0, 1.0);\n  }\n";
      for (int i = 0; i < 8; i++) { snprintf(b, sizeof b, "  o.uv%d = oT%d;\n", i, i); o += b; }
      if (const char* dbg = getenv("GTA_SHADER_DEBUG_VS")) {   // dev: show an attribute as colour
        o += "  o.fog = 1.0;\n";
        if (!strcmp(dbg, "uv")) o += "  o.color = float4(fract(oT0.xy), 0.0, 1.0);\n";
        else if (!strcmp(dbg, "nrm")) o += "  o.color = float4(abs(float3(r5.xyz)), 1.0);\n";
        else if (dbg[0] == 'v' && dbg[1] >= '0' && dbg[1] <= '9' && vin.count(dbg[1] - '0')) o += std::string("  o.color = float4(fract(abs(in.") + dbg + ".xyz)), 1.0);\n";
      }
      o += "  if (u.misc.y != 0u) {\n";
      for (int i = 0; i < 4; i++) { snprintf(b, sizeof b, "    if (((u.misc.x >> %d) & 1u) == 0u) o.uv%d.w = 1.0;\n", i, i); o += b; }
      o += "  }\n  return o;\n}\n";
    } else {
      o += d3d_ps_epilogue(out.writes_depth);
    }
    out.msl = o;
    return true;
  }
};

}  // namespace

bool d3d_translate_shader(const std::vector<uint32_t>& tokens, ShaderTx& out, std::string& err) {
  if (hlsl_is_blob(tokens)) { if (hlsl_decode(tokens, out)) return true; err = "corrupt compiled HLSL blob"; return false; }   // D3DCompile output: already MSL
  out = ShaderTx();
  Tx t(tokens, out);
  bool ok = t.run();
  if (!ok) err = t.err.empty() ? "translation failed" : t.err;
  return ok;
}

}  // namespace gta
