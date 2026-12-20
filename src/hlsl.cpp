// HLSL -> MSL translator behind D3DCompile (see hlsl.h). It is a source-to-source translation for the C-like core of HLSL that mods write for
// ps_3_0 / vs_3_0 effects: global constants bound with `: register(cN)`, `sampler2D x : register(sN)`, `static const` values, helper functions,
// if/for/while with [branch]/[loop] attributes, vector constructors and swizzles, tex2D/tex2Dlod, VPOS/COLOR/TEXCOORD/POSITION semantics.
// Not covered (reported as an error): structs, cbuffers, matrices/mul, arrays, textures/sampler states, geometry stages.
//
// The whole shader becomes one MSL struct `Shader` (constants and samplers as members, HLSL functions as member functions), so a local that
// shadows a global behaves exactly as in HLSL; ps_main/vs_main just construct it from the pipeline's constant buffer and call the entry.
#include "hlsl.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace gta {

namespace {

using Toks = std::vector<std::string>;

std::string strip_comments(const std::string& s) {
  std::string o;
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/') { while (i < s.size() && s[i] != '\n') i++; }
    else if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      i += 2;
      while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) { if (s[i] == '\n') o += '\n'; i++; }
      i += 2;
    } else o += s[i++];
  }
  return o;
}

Toks tokenize(const std::string& s) {
  Toks t;
  size_t i = 0;
  static const char* two[] = {"==", "!=", "<=", ">=", "&&", "||", "+=", "-=", "*=", "/=", "%=", "++", "--", "<<", ">>"};
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (isspace(c)) { i++; continue; }
    if (isalpha(c) || c == '_') {
      size_t j = i;
      while (j < s.size() && (isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) j++;
      t.push_back(s.substr(i, j - i)); i = j; continue;
    }
    if (isdigit(c) || (c == '.' && i + 1 < s.size() && isdigit(static_cast<unsigned char>(s[i + 1])))) {
      size_t j = i;
      while (j < s.size() && (isalnum(static_cast<unsigned char>(s[j])) || s[j] == '.')) {
        if ((s[j] == 'e' || s[j] == 'E') && j + 1 < s.size() && (s[j + 1] == '+' || s[j + 1] == '-')) j++;
        j++;
      }
      t.push_back(s.substr(i, j - i)); i = j; continue;
    }
    bool matched = false;
    for (const char* p : two) if (s.compare(i, 2, p) == 0) { t.push_back(p); i += 2; matched = true; break; }
    if (matched) continue;
    t.push_back(std::string(1, s[i++]));
  }
  return t;
}

// ---- preprocessor -------------------------------------------------------------------------------------------------------------------
using Macros = std::map<std::string, std::string>;

struct Eval {
  const Toks& t; const Macros& m; size_t i = 0;
  bool more() const { return i < t.size(); }
  long primary() {
    if (!more()) return 0;
    std::string x = t[i++];
    if (x == "(") { long v = lor(); if (more() && t[i] == ")") i++; return v; }
    if (x == "!") return !primary();
    if (x == "-") return -primary();
    if (x == "defined") {
      bool par = more() && t[i] == "("; if (par) i++;
      std::string n = more() ? t[i++] : ""; if (par && more() && t[i] == ")") i++;
      return m.count(n) ? 1 : 0;
    }
    if (isdigit(static_cast<unsigned char>(x[0]))) return strtol(x.c_str(), nullptr, 0);
    auto it = m.find(x);
    if (it == m.end()) return 0;
    Toks v = tokenize(it->second);
    if (v.empty()) return 0;
    Eval e{v, m}; return e.lor();
  }
  long add() { long v = primary(); while (more() && (t[i] == "+" || t[i] == "-")) { bool p = t[i++] == "+"; long r = primary(); v = p ? v + r : v - r; } return v; }
  long rel() {
    long v = add();
    while (more() && (t[i] == "<" || t[i] == ">" || t[i] == "<=" || t[i] == ">=")) {
      std::string o = t[i++]; long r = add();
      v = o == "<" ? v < r : o == ">" ? v > r : o == "<=" ? v <= r : v >= r;
    }
    return v;
  }
  long eq() { long v = rel(); while (more() && (t[i] == "==" || t[i] == "!=")) { bool e = t[i++] == "=="; long r = rel(); v = e ? v == r : v != r; } return v; }
  long land() { long v = eq(); while (more() && t[i] == "&&") { i++; long r = eq(); v = v && r; } return v; }
  long lor() { long v = land(); while (more() && t[i] == "||") { i++; long r = land(); v = v || r; } return v; }
};

bool preprocess(const std::string& src, Macros& mac, std::string& out, std::string& err) {
  struct Cond { bool active, taken, parent; };
  std::vector<Cond> st;
  auto active = [&] { return st.empty() || st.back().active; };
  size_t pos = 0;
  while (pos <= src.size()) {
    size_t e = src.find('\n', pos);
    if (e == std::string::npos) e = src.size();
    std::string line = src.substr(pos, e - pos);
    pos = e + 1;
    size_t f = line.find_first_not_of(" \t\r");
    if (f != std::string::npos && line[f] == '#') {
      std::string d = line.substr(f + 1);
      size_t n = d.find_first_not_of(" \t");
      d = n == std::string::npos ? "" : d.substr(n);
      size_t sp = d.find_first_of(" \t(");
      std::string name = d.substr(0, sp), rest = sp == std::string::npos ? "" : d.substr(sp);
      auto trim = [](std::string s) { size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r"); return a == std::string::npos ? std::string() : s.substr(a, b - a + 1); };
      rest = trim(rest);
      if (name == "if" || name == "ifdef" || name == "ifndef") {
        bool par = active(), v = false;
        if (par) {
          if (name == "if") { Toks t = tokenize(rest); Eval ev{t, mac}; v = ev.lor() != 0; }
          else v = (mac.count(rest) != 0) == (name == "ifdef");
        }
        st.push_back({par && v, v, par});
      } else if (name == "elif") {
        if (st.empty()) { err = "#elif without #if"; return false; }
        Cond& c = st.back();
        if (c.taken || !c.parent) c.active = false;
        else { Toks t = tokenize(rest); Eval ev{t, mac}; bool v = ev.lor() != 0; c.active = v; c.taken = v; }
      } else if (name == "else") {
        if (st.empty()) { err = "#else without #if"; return false; }
        Cond& c = st.back(); c.active = c.parent && !c.taken; c.taken = true;
      } else if (name == "endif") {
        if (st.empty()) { err = "#endif without #if"; return false; }
        st.pop_back();
      } else if (active()) {
        if (name == "define") {
          size_t q = rest.find_first_of(" \t(");
          std::string n = rest.substr(0, q);
          if (q != std::string::npos && rest[q] == '(') { err = "function-like macros are not supported (#define " + n + ")"; return false; }
          mac[n] = q == std::string::npos ? "1" : trim(rest.substr(q));
        } else if (name == "undef") mac.erase(rest);
        else if (name == "include") { err = "#include is not supported"; return false; }
      }
      out += '\n';
    } else {
      if (active()) out += line;
      out += '\n';
    }
  }
  if (!st.empty()) { err = "unterminated #if"; return false; }
  return true;
}

void expand_macros(Toks& t, const Macros& mac) {
  for (int pass = 0; pass < 8; pass++) {
    bool changed = false;
    Toks o;
    for (auto& x : t) {
      auto it = mac.find(x);
      if (it != mac.end() && (isalpha(static_cast<unsigned char>(x[0])) || x[0] == '_')) { Toks v = tokenize(it->second); o.insert(o.end(), v.begin(), v.end()); changed = true; }
      else o.push_back(x);
    }
    t.swap(o);
    if (!changed) break;
  }
}

// [branch] / [loop] / [unroll(n)] ... in front of statements
void strip_attributes(Toks& t) {
  static const std::set<std::string> attr = {"branch", "flatten", "loop", "unroll", "fastopt", "call", "forcecase", "allow_uav_condition"};
  Toks o;
  for (size_t i = 0; i < t.size(); i++) {
    if (t[i] == "[" && i + 2 < t.size() && attr.count(t[i + 1]) && (t[i + 2] == "]" || t[i + 2] == "(")) {
      size_t j = i + 2;
      if (t[j] == "(") { int d = 0; for (; j < t.size(); j++) { if (t[j] == "(") d++; else if (t[j] == ")" && --d == 0) { j++; break; } } }
      if (j < t.size() && t[j] == "]") { i = j; continue; }
    }
    o.push_back(t[i]);
  }
  t.swap(o);
}

// ---- translation ----------------------------------------------------------------------------------------------------------------------
struct Param { std::string qual, type, name, sem; };
struct Func { std::string ret, name, sem; std::vector<Param> params; Toks body; };
struct ConstDecl { std::string type, name; int reg; };
struct SamplerDecl { std::string name; int reg; bool used = false; };

const std::set<std::string>& msl_reserved() {   // identifiers that are fine in HLSL but are keywords / address spaces / types in MSL
  static const std::set<std::string> s = {"kernel", "vertex", "fragment", "constant", "device", "thread", "threadgroup", "texture", "sampler", "uchar", "ushort", "uint8_t",
                                          "namespace", "using", "template", "typename", "class", "struct_", "union", "enum", "auto", "register", "volatile", "main", "half", "short", "long", "unsigned", "signed", "char", "goto", "new", "delete", "this", "operator", "public", "private", "protected", "inline", "explicit", "friend", "virtual", "mutable", "typedef", "decltype", "nullptr", "ref", "metal"};
  return s;
}

std::string map_ident(const std::string& x) {
  static const std::map<std::string, std::string> m = {
    {"lerp", "mix"}, {"frac", "fract"}, {"ddx", "dfdx"}, {"ddy", "dfdy"}, {"rcp", "spv_rcp"}, {"mad", "fma"},
    {"half", "float"}, {"half2", "float2"}, {"half3", "float3"}, {"half4", "float4"},
    {"sampler2D", "Smp"}, {"sampler", "Smp"}, {"min16float", "float"}, {"min10float", "float"}, {"fixed", "float"}, {"fixed2", "float2"}, {"fixed3", "float3"}, {"fixed4", "float4"}, {"main", "entry_main"}};
  auto it = m.find(x);
  if (it != m.end()) return it->second;
  if (msl_reserved().count(x)) return x + "_";
  return x;
}

std::string join(const Toks& t, size_t a, size_t b) {
  std::string o;
  for (size_t i = a; i < b; i++) { o += t[i]; o += ' '; }
  return o;
}

std::string xl(const Toks& t) {
  std::string o;
  for (size_t i = 0; i < t.size(); i++) {
    const std::string& x = t[i];
    if (x == "static" || x == "uniform" || x == "precise") continue;
    o += map_ident(x);
    o += ' ';
  }
  return o;
}

int vec_size(const std::string& ty) {
  if (ty == "float" || ty == "int" || ty == "uint" || ty == "bool") return 1;
  if (ty.size() == 6 && ty.compare(0, 5, "float") == 0 && ty[5] >= '2' && ty[5] <= '4') return ty[5] - '0';
  return 0;
}

const char* swz(int n) { return n == 1 ? ".x" : n == 2 ? ".xy" : n == 3 ? ".xyz" : ""; }

struct Compiler {
  std::vector<SamplerDecl> samplers;
  std::vector<ConstDecl> consts;
  std::vector<Toks> vars;          // static const T x = ...;
  std::vector<Func> funcs;
  std::string err;

  bool decl(const Toks& h) {
    size_t reg = h.size();
    for (size_t i = 0; i < h.size(); i++) if (h[i] == "register") { reg = i; break; }
    if (reg < h.size()) {
      // [static] type name : register ( cN )
      size_t a = 0; while (a < h.size() && (h[a] == "uniform" || h[a] == "const")) a++;
      if (reg < a + 3 || h[reg - 1] != ":" || reg + 2 >= h.size() || h[reg + 1] != "(") { err = "unsupported register declaration: " + join(h, 0, h.size()); return false; }
      std::string type = h[a], name = h[a + 1], r = h[reg + 2];
      if (r.size() < 2 || (r[0] != 'c' && r[0] != 's')) { err = "unsupported register " + r; return false; }
      int n = atoi(r.c_str() + 1);
      if (r[0] == 's') {
        if (type != "sampler2D" && type != "sampler") { err = "unsupported sampler type " + type; return false; }
        samplers.push_back({name, n});
      } else {
        if (!vec_size(type)) { err = "unsupported constant type " + type; return false; }
        consts.push_back({type, name, n});
      }
      return true;
    }
    if (h.size() < 3) { err = "unsupported declaration: " + join(h, 0, h.size()); return false; }
    vars.push_back(h);
    return true;
  }

  bool func(const Toks& h, const Toks& body) {
    Func f;
    size_t i = 0;
    while (i < h.size() && (h[i] == "static" || h[i] == "inline")) i++;
    if (i + 2 >= h.size() || h[i + 2] != "(") { err = "unsupported declaration: " + join(h, 0, h.size()); return false; }
    f.ret = h[i]; f.name = h[i + 1];
    size_t j = i + 3; int d = 1; size_t pend = j;
    while (pend < h.size() && d > 0) { if (h[pend] == "(") d++; else if (h[pend] == ")") d--; pend++; }
    pend--;   // the ')'
    Toks cur; std::vector<Toks> parts; d = 0;
    for (size_t k = j; k < pend; k++) {
      if (h[k] == "(") d++; else if (h[k] == ")") d--;
      if (h[k] == "," && d == 0) { parts.push_back(cur); cur.clear(); } else cur.push_back(h[k]);
    }
    if (!cur.empty()) parts.push_back(cur);
    for (auto& p : parts) {
      Param pr; size_t a = 0;
      while (a < p.size() && (p[a] == "in" || p[a] == "out" || p[a] == "inout" || p[a] == "uniform" || p[a] == "const")) { if (p[a] != "const" && p[a] != "uniform") pr.qual = p[a]; a++; }
      if (a + 1 >= p.size() || (p.size() > a + 2 && p[a + 2] != ":")) { err = "unsupported parameter in " + f.name + ": " + join(p, 0, p.size()); return false; }
      pr.type = p[a]; pr.name = p[a + 1];
      if (p.size() > a + 3) pr.sem = p[a + 3];
      f.params.push_back(pr);
    }
    if (pend + 2 < h.size() && h[pend + 1] == ":") f.sem = h[pend + 2];
    f.body = body;
    funcs.push_back(std::move(f));
    return true;
  }

  bool parse(const Toks& T) {
    size_t i = 0;
    while (i < T.size()) {
      if (T[i] == ";") { i++; continue; }
      size_t j = i; int d = 0;
      while (j < T.size()) {
        if (T[j] == "(" || T[j] == "[") d++; else if (T[j] == ")" || T[j] == "]") d--;
        else if (d == 0 && (T[j] == ";" || T[j] == "{")) break;
        j++;
      }
      if (j >= T.size()) { err = "unexpected end of shader"; return false; }
      Toks head(T.begin() + long(i), T.begin() + long(j));
      if (!head.empty() && (head[0] == "struct" || head[0] == "cbuffer" || head[0] == "typedef" || head[0] == "technique")) { err = "'" + head[0] + "' is not supported"; return false; }
      if (T[j] == ";") { if (!decl(head)) return false; i = j + 1; }
      else {
        size_t k = j; int b = 0;
        do { if (T[k] == "{") b++; else if (T[k] == "}") b--; k++; } while (b > 0 && k < T.size());
        if (b != 0) { err = "unbalanced braces"; return false; }
        if (!func(head, Toks(T.begin() + long(j) + 1, T.begin() + long(k) - 1))) return false;
        i = k;
      }
    }
    return true;
  }

  bool uses(const std::string& name) const {
    for (auto& f : funcs) for (auto& t : f.body) if (t == name) return true;
    for (auto& v : vars) for (size_t k = 3; k < v.size(); k++) if (v[k] == name) return true;
    return false;
  }
};

const char* kHelpers =
    "  float4 tex2Dlod(Smp s, float4 c) { return s.t.sample(s.s, c.xy, level(c.w)); }\n"
    "  float4 tex2D(Smp s, float2 c) { return s.t.sample(s.s, c); }\n"
    "  float4 tex2Dbias(Smp s, float4 c) { return s.t.sample(s.s, c.xy, bias(c.w)); }\n"
    "  float spv_rcp(float x) { return 1.0 / x; }\n"
    "  float2 spv_rcp(float2 x) { return 1.0 / x; }\n"
    "  float3 spv_rcp(float3 x) { return 1.0 / x; }\n"
    "  float4 spv_rcp(float4 x) { return 1.0 / x; }\n";

uint32_t usage_of(const std::string& sem_in, uint32_t& index) {
  std::string s = sem_in;
  size_t n = s.size();
  while (n > 0 && isdigit(static_cast<unsigned char>(s[n - 1]))) n--;
  index = n < s.size() ? uint32_t(atoi(s.c_str() + n)) : 0;
  s.resize(n);
  for (auto& c : s) c = char(toupper(static_cast<unsigned char>(c)));
  static const std::map<std::string, uint32_t> m = {{"POSITION", 0}, {"BLENDWEIGHT", 1}, {"BLENDINDICES", 2}, {"NORMAL", 3}, {"PSIZE", 4}, {"TEXCOORD", 5}, {"TANGENT", 6},
                                                    {"BINORMAL", 7}, {"TESSFACTOR", 8}, {"POSITIONT", 9}, {"COLOR", 10}, {"FOG", 11}, {"DEPTH", 12}, {"SAMPLE", 13}};
  auto it = m.find(s);
  return it == m.end() ? 0xffffffffu : it->second;
}

}  // namespace

bool hlsl_compile(const std::string& src, const HlslDefines& defines, const std::string& entry, const std::string& target, ShaderTx& out, std::string& err) {
  out = ShaderTx();
  bool vs = target.compare(0, 3, "vs_") == 0;
  if (!vs && target.compare(0, 3, "ps_") != 0) { err = "unsupported target " + target; return false; }
  out.is_vs = vs;
  out.major = uint32_t(target.size() > 3 ? target[3] - '0' : 3);
  out.minor = uint32_t(target.size() > 5 ? target[5] - '0' : 0);

  Macros mac;
  for (auto& d : defines) mac[d.first] = d.second.empty() ? "1" : d.second;
  std::string pre;
  if (!preprocess(strip_comments(src), mac, pre, err)) return false;
  Toks T = tokenize(pre);
  strip_attributes(T);
  expand_macros(T, mac);

  Compiler c;
  if (!c.parse(T)) { err = c.err; return false; }
  const Func* ent = nullptr;
  for (auto& f : c.funcs) if (f.name == entry) ent = &f;
  if (!ent) { err = "entry point '" + entry + "' not found"; return false; }
  if (ent->ret != "float4") { err = "entry point must return float4"; return false; }
  if (vs && !c.samplers.empty()) { err = "samplers in a vertex shader are not supported"; return false; }
  for (auto& s : c.samplers) s.used = c.uses(s.name);

  std::string o = "struct Smp { texture2d<float> t; sampler s; };\nstruct Shader {\n";
  std::string ctor_args, ctor_init;
  auto add_ctor = [&](const std::string& ty, const std::string& n) { if (!ctor_args.empty()) { ctor_args += ", "; ctor_init += ", "; } ctor_args += ty + " " + n + "_a"; ctor_init += n + "(" + n + "_a)"; };
  for (auto& s : c.samplers) if (s.used) { o += "  Smp " + map_ident(s.name) + ";\n"; add_ctor("Smp", map_ident(s.name)); }
  for (auto& k : c.consts) {
    const std::string& ty = k.type;
    o += "  " + ty + " " + map_ident(k.name) + ";\n";
    add_ctor(ty, map_ident(k.name));
  }
  for (auto& v : c.vars) o += "  " + xl(v) + ";\n";
  o += "  Shader(" + ctor_args + ")" + (ctor_init.empty() ? "" : " : " + ctor_init) + " {}\n";
  o += kHelpers;
  for (auto& f : c.funcs) {
    o += "  " + map_ident(f.ret) + " " + map_ident(f.name) + "(";
    for (size_t i = 0; i < f.params.size(); i++) {
      auto& p = f.params[i];
      if (i) o += ", ";
      bool ref = p.qual == "out" || p.qual == "inout";
      o += (ref ? "thread " : "") + map_ident(p.type) + (ref ? "& " : " ") + map_ident(p.name);
    }
    o += ") {\n" + xl(f.body) + "\n  }\n";
  }
  o += "};\n";

  // entry glue
  char b[256];
  std::string args;
  if (vs) {
    std::string vin = "struct VIn {\n";
    uint32_t reg = 0;
    for (auto& p : ent->params) {
      uint32_t idx, us = usage_of(p.sem, idx);
      int n = vec_size(p.type);
      if (us == 0xffffffffu || n < 1) { err = "unsupported vertex input '" + p.name + "' (" + p.type + " : " + p.sem + ")"; return false; }
      snprintf(b, sizeof b, "  float4 v%u [[attribute(%u)]];\n", reg, reg); vin += b;
      out.inputs.push_back({reg, us, idx});
      if (!args.empty()) args += ", ";
      snprintf(b, sizeof b, "in.v%u", reg); args += b; args += swz(n);
      reg++;
    }
    if (out.inputs.empty()) vin += "  float4 unused [[attribute(0)]];\n";
    vin += "};\n";
    uint32_t ru, ri;
    ru = usage_of(ent->sem, ri);
    if (ru != 0 && ru != 9) { err = "a vertex shader must return float4 : POSITION"; return false; }
    std::string consts;
    for (auto& k : c.consts) {
      int n = vec_size(k.type);
      if (k.reg >= 256) { err = "constant register out of range"; return false; }
      snprintf(b, sizeof b, "u.cf[%d]", k.reg);
      std::string e = std::string(b) + swz(n);
      if (k.type == "int" || k.type == "uint" || k.type == "bool") e = k.type + "(" + e + ")";
      if (!consts.empty()) consts += ", ";
      consts += e;
    }
    o += vin;
    o += "vertex SOut vs_main(VIn in [[stage_in]], constant VCons& u [[buffer(1)]]) {\n";
    o += "  Shader sh{" + consts + "};\n";
    o += "  float4 oPos = sh.entry_main(" + args + ");\n";
    o += "  SOut o; o.pos = oPos; o.color = float4(0.0); o.spec = float4(0.0); o.fog = 1.0;\n"
         "  o.uv0 = float4(0.0); o.uv1 = float4(0.0); o.uv2 = float4(0.0); o.uv3 = float4(0.0); o.uv4 = float4(0.0); o.uv5 = float4(0.0); o.uv6 = float4(0.0); o.uv7 = float4(0.0);\n"
         "  return o;\n}\n";
  } else {
    o += "struct PIn {\n  float4 pos [[position]];\n  float4 color [[user(locn0)]]; float4 spec [[user(locn1)]];\n";
    for (uint32_t i = 0; i < 4; i++) { snprintf(b, sizeof b, "  float4 uv%u [[user(locn%u)]];\n", i, 2 + i); o += b; }
    o += "  float fog [[user(locn6)]];\n};\n";
    for (auto& p : ent->params) {
      uint32_t idx = 0;
      std::string sem = p.sem;
      for (auto& ch : sem) ch = char(toupper(static_cast<unsigned char>(ch)));
      int n = vec_size(p.type);
      if (n < 1) { err = "unsupported pixel input '" + p.name + "'"; return false; }
      std::string a;
      if (sem == "VPOS") a = std::string(n == 1 ? "floor(in.pos.x)" : n == 2 ? "floor(in.pos.xy)" : n == 3 ? "float3(floor(in.pos.xy), 0.0)" : "float4(floor(in.pos.xy), 0.0, 0.0)");   // D3D9 VPOS: integer pixel coordinates
      else if (sem.compare(0, 5, "COLOR") == 0) { usage_of(sem, idx); a = std::string(idx ? "in.spec" : "in.color") + swz(n); }
      else if (sem.compare(0, 8, "TEXCOORD") == 0) { usage_of(sem, idx); if (idx > 3) { err = "TEXCOORD" + std::to_string(idx) + " is not supported"; return false; } a = "in.uv" + std::to_string(idx) + swz(n); }
      else { err = "unsupported pixel input semantic '" + p.sem + "'"; return false; }
      if (!args.empty()) args += ", ";
      args += a;
    }
    std::string sig, ctor;
    for (auto& s : c.samplers) if (s.used) {
      if (s.reg >= 16) { err = "sampler register out of range"; return false; }
      out.sampler_mask |= 1u << s.reg; out.sampler_type[s.reg] = 2;
      snprintf(b, sizeof b, ", texture2d<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", s.reg, s.reg, s.reg, s.reg); sig += b;
      snprintf(b, sizeof b, "Smp{t%d, s%d}", s.reg, s.reg);
      if (!ctor.empty()) ctor += ", ";
      ctor += b;
    }
    for (auto& k : c.consts) {
      int n = vec_size(k.type);
      if (k.reg >= 224) { err = "constant register out of range"; return false; }
      snprintf(b, sizeof b, "u.cf[%d]", k.reg);
      std::string e = std::string(b) + swz(n);
      if (k.type == "int" || k.type == "uint" || k.type == "bool") e = k.type + "(" + e + ")";
      if (!ctor.empty()) ctor += ", ";
      ctor += e;
    }
    o += "fragment float4 ps_main(PIn in [[stage_in]], constant PCons& u [[buffer(1)]]" + sig + ") {\n";
    o += "  Shader sh{" + ctor + "};\n";
    o += "  float4 oc0 = sh.entry_main(" + args + ");\n";
    o += d3d_ps_epilogue(false);
  }
  out.msl = o;
  return true;
}

// ---- container ----------------------------------------------------------------------------------------------------------------------
namespace {
constexpr uint32_t kMagic = 0xC0DEF1A7u, kFlag = 0x80000000u;
}

bool hlsl_is_blob(const std::vector<uint32_t>& t) { return t.size() > 3 && t[1] == kMagic; }

void hlsl_encode(const ShaderTx& tx, std::vector<uint32_t>& t) {
  t.clear();
  t.push_back(tx.is_vs ? 0xFFFE0000u | (tx.major << 8) | tx.minor : 0xFFFF0000u | (tx.major << 8) | tx.minor);
  t.push_back(kMagic);
  t.push_back(kFlag | uint32_t(tx.is_vs));
  t.push_back(kFlag | tx.sampler_mask);
  t.push_back(kFlag | uint32_t(tx.inputs.size()));
  for (auto& in : tx.inputs) { t.push_back(kFlag | in.reg); t.push_back(kFlag | in.usage); t.push_back(kFlag | in.index); }
  t.push_back(kFlag | uint32_t(tx.msl.size()));
  for (size_t i = 0; i < tx.msl.size(); i += 3) {   // three bytes a word, bit 24 set: never the 0x0000ffff terminator
    uint32_t w = 0x01000000u;
    for (size_t k = 0; k < 3 && i + k < tx.msl.size(); k++) w |= uint32_t(static_cast<unsigned char>(tx.msl[i + k])) << (8 * k);
    t.push_back(w);
  }
  t.push_back(0x0000ffffu);
}

bool hlsl_decode(const std::vector<uint32_t>& t, ShaderTx& out) {
  out = ShaderTx();
  if (!hlsl_is_blob(t)) return false;
  size_t i = 2;
  auto next = [&](uint32_t& v) { if (i >= t.size()) return false; v = t[i++] & ~kFlag; return true; };
  uint32_t v, n;
  if (!next(v)) return false;
  out.is_vs = v != 0;
  out.major = (t[0] >> 8) & 0xff; out.minor = t[0] & 0xff;
  if (!next(out.sampler_mask) || !next(n)) return false;
  for (uint32_t s = 0; s < 16; s++) if (out.sampler_mask & (1u << s)) out.sampler_type[s] = 2;
  for (uint32_t k = 0; k < n; k++) { ShaderInput in; if (!next(in.reg) || !next(in.usage) || !next(in.index)) return false; out.inputs.push_back(in); }
  uint32_t len;
  if (!next(len)) return false;
  out.msl.reserve(len);
  while (out.msl.size() < len && i < t.size()) {
    uint32_t w = t[i++];
    for (int k = 0; k < 3 && out.msl.size() < len; k++) out.msl += char((w >> (8 * k)) & 0xff);
  }
  return out.msl.size() == len;
}

}  // namespace gta
