// Metal backend for the D3D9 layer. The game renders into an offscreen BGRA8 backbuffer; Present scales it to the CAMetalLayer.
// Slice 1: Clear, textures, pre-transformed (XYZRHW / POSITIONT) draws with blend/alpha-test/depth state. T&L and shaders are next.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <mach/mach.h>
#include <cstring>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <map>
#include <unordered_map>

#include "d3d9.h"
#include "d3dshader.h"
#include "platform.h"
#include "win32.h"

namespace gta {

static const char* kShaderSrc = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Vtx { float4 pos; float4 nrm; uchar4 col; uchar4 spec; float4 uv01; float4 uv23; };
struct Light { float4 diffuse, specular, ambient, pos, dir, att, spot; };  // pos.w = type (0 off, 1 point, 2 spot, 3 directional), dir.w = range
struct VU {
  float4x4 world, view, proj;
  float4x4 tex[4];
  float4 vp, mat_diff, mat_amb, mat_spec, mat_emis, mat_misc, amb, fog;
  uint4 flags;      // bit0 transformed, 1 lighting, 2 colorvertex, 3 specular enable, 5 local viewer; 8.. diffuse/spec/amb/emis source (2 bits each)
  uint4 tc[4];      // x texcoord index, y gen mode (0 pass, 1 cam normal, 2 cam pos, 3 reflection), z transform count, w projected
  Light lights[8];
};
struct VOut { float4 pos [[position]]; float4 color [[user(locn0)]]; float4 spec [[user(locn1)]]; float4 uv0 [[user(locn2)]]; float4 uv1 [[user(locn3)]]; float4 uv2 [[user(locn4)]]; float4 uv3 [[user(locn5)]]; float fog [[user(locn6)]]; };

static float4 pick(uint src, float4 mat, float4 c1, float4 c2) { return src == 1 ? c1 : src == 2 ? c2 : mat; }

vertex VOut fvs(uint vid [[vertex_id]], const device Vtx* v [[buffer(0)]], constant VU& u [[buffer(1)]]) {
  Vtx in = v[vid];
  VOut o;
  float4 vcol = float4(in.col.zyxw) / 255.0, vspec = float4(in.spec.zyxw) / 255.0;
  float4 uvs[4] = {float4(in.uv01.xy, 0, 1), float4(in.uv01.zw, 0, 1), float4(in.uv23.xy, 0, 1), float4(in.uv23.zw, 0, 1)};
  float4 uvo[4];
  o.fog = 1.0;
  if (u.flags.x & 1) {
    o.pos = float4(in.pos.x / u.vp.x * 2.0 - 1.0, 1.0 - in.pos.y / u.vp.y * 2.0, clamp(in.pos.z, 0.0, 1.0), 1.0);
    o.color = vcol; o.spec = vspec;
    for (int s = 0; s < 4; s++) uvo[s] = float4(uvs[min(u.tc[s].x & 0xffffu, 3u)].xy, 0, 1);
  } else {
    float4 pv = u.view * (u.world * float4(in.pos.xyz, 1.0));
    o.pos = u.proj * pv;
    float3 n = (u.view * (u.world * float4(in.nrm.xyz, 0.0))).xyz;
    float nl = length(n); n = nl > 0.0 ? n / nl : n;
    if (u.flags.x & 2) {
      bool cv = (u.flags.x & 4) != 0;
      float4 md = cv ? pick((u.flags.x >> 8) & 3, u.mat_diff, vcol, vspec) : u.mat_diff;
      float4 ms = cv ? pick((u.flags.x >> 10) & 3, u.mat_spec, vcol, vspec) : u.mat_spec;
      float4 ma = cv ? pick((u.flags.x >> 12) & 3, u.mat_amb, vcol, vspec) : u.mat_amb;
      float4 me = cv ? pick((u.flags.x >> 14) & 3, u.mat_emis, vcol, vspec) : u.mat_emis;
      float3 dsum = 0, asum = 0, ssum = 0;
      for (int i = 0; i < 8; i++) {
        Light L = u.lights[i];
        uint type = uint(L.pos.w);
        if (type == 0) continue;
        float3 ldir; float att = 1.0;
        if (type == 3) ldir = normalize(-L.dir.xyz);
        else {
          float3 d = L.pos.xyz - pv.xyz;
          float dist = length(d);
          if (L.dir.w > 0.0 && dist > L.dir.w) continue;
          ldir = d / max(dist, 1e-6);
          att = 1.0 / max(L.att.x + L.att.y * dist + L.att.z * dist * dist, 1e-6);
          if (type == 2) {
            float rho = dot(-ldir, normalize(L.dir.xyz));
            if (rho <= L.spot.y) att = 0.0;
            else if (rho < L.spot.x) att *= pow((rho - L.spot.y) / (L.spot.x - L.spot.y), L.att.w);
          }
        }
        float ndl = max(dot(n, ldir), 0.0);
        asum += att * L.ambient.rgb;
        dsum += att * ndl * L.diffuse.rgb;
        if ((u.flags.x & 8) && ndl > 0.0) {
          float3 eye = (u.flags.x & 32) ? normalize(-pv.xyz) : float3(0, 0, 1);
          float3 h = normalize(ldir + eye);
          ssum += att * pow(max(dot(n, h), 0.0), u.mat_misc.x) * L.specular.rgb;
        }
      }
      o.color = float4(saturate(me.rgb + ma.rgb * (u.amb.rgb + asum) + md.rgb * dsum), md.a);
      o.spec = float4(saturate(ms.rgb * ssum), 0.0);
    } else { o.color = vcol; o.spec = vspec; }
    float3 e = normalize(pv.xyz);
    float3 refl = e - 2.0 * dot(e, n) * n;
    for (int s = 0; s < 4; s++) {
      uint gen = u.tc[s].y, cnt = u.tc[s].z;
      float4 c;
      if (gen == 0) c = float4(uvs[min(u.tc[s].x & 0xffffu, 3u)].xy, 1.0, 0.0);
      else if (gen == 1) c = float4(n, 1.0);
      else if (gen == 2) c = float4(pv.xyz, 1.0);
      else c = float4(refl, 1.0);
      if (cnt == 0) uvo[s] = float4(c.xy, 0, 1);
      else {
        float4 t = u.tex[s] * c;
        float q = u.tc[s].w ? (cnt == 2 ? t.y : cnt == 3 ? t.z : t.w) : 1.0;
        uvo[s] = float4(t.x, t.y, 0, q);
      }
    }
    if (u.fog.w > 0.0) {
      float d = abs(pv.z); uint m = uint(u.fog.w); float f = 1.0;
      if (m == 3) f = (u.fog.y - d) / (u.fog.y - u.fog.x);
      else if (m == 1) f = exp(-d * u.fog.z);
      else if (m == 2) f = exp(-(d * u.fog.z) * (d * u.fog.z));
      o.fog = clamp(f, 0.0, 1.0);
    }
  }
  o.uv0 = uvo[0]; o.uv1 = uvo[1]; o.uv2 = uvo[2]; o.uv3 = uvo[3];
  return o;
}

struct FU {
  float4 tfactor, fogcolor, params;  // params: x alpha ref, y alpha func (1..8), z fog enable, w specular enable
  uint4 st[12];                      // per stage: {colorop, carg0, carg1, carg2}, {alphaop, aarg0, aarg1, aarg2}, {resultarg, hasTexture}
};

static float4 argv(uint a, float4 cur, float4 tex, float4 diff, float4 spec, float4 tfac, float4 temp) {
  uint sel = a & 7u;
  float4 v = sel == 0 ? diff : sel == 1 ? cur : sel == 2 ? tex : sel == 3 ? tfac : sel == 4 ? spec : sel == 5 ? temp : float4(0);
  if (a & 0x10u) v = 1.0 - v;
  if (a & 0x20u) v = v.aaaa;
  return v;
}
static float4 tex_op(uint op, float4 a0, float4 a1, float4 a2, float4 tex, float4 diff, float4 cur, float4 tfac) {
  switch (op) {
    case 2: return a1; case 3: return a2; case 4: return a1 * a2; case 5: return 2.0 * a1 * a2; case 6: return 4.0 * a1 * a2;
    case 7: return a1 + a2; case 8: return a1 + a2 - 0.5; case 9: return 2.0 * (a1 + a2 - 0.5); case 10: return a1 - a2;
    case 11: return a1 + a2 - a1 * a2;
    case 12: return a1 * diff.a + a2 * (1.0 - diff.a);
    case 13: return a1 * tex.a + a2 * (1.0 - tex.a);
    case 14: return a1 * tfac.a + a2 * (1.0 - tfac.a);
    case 15: return a1 + a2 * (1.0 - tex.a);
    case 16: return a1 * cur.a + a2 * (1.0 - cur.a);
    case 17: return a1;
    case 18: return a1 + a1.a * a2;
    case 19: return a1 * a2 + a1.a;
    case 20: return (1.0 - a1.a) * a2 + a1;
    case 21: return (1.0 - a1) * a2 + a1.a;
    case 24: return float4(saturate(dot(a1.rgb - 0.5, a2.rgb - 0.5) * 4.0));
    case 25: return a0 + a1 * a2;
    case 26: return a0 * a1 + (1.0 - a0) * a2;
    default: return a1;
  }
}
static bool uses_tex(uint op, uint a0, uint a1, uint a2) {
  if (op == 13 || op == 15) return true;
  bool u1 = (a1 & 7u) == 2, u2 = (a2 & 7u) == 2, u0 = (a0 & 7u) == 2;
  if (op == 2) return u1; if (op == 3) return u2;
  if (op == 25 || op == 26) return u0 || u1 || u2;
  return u1 || u2;
}

fragment float4 ffs(VOut in [[stage_in]], constant FU& u [[buffer(1)]], array<texture2d<float>, 4> tex [[texture(0)]], array<sampler, 4> smp [[sampler(0)]]) {
  float4 cur = in.color, temp = float4(0);
  float4 uvs[4] = {in.uv0, in.uv1, in.uv2, in.uv3};
  for (int s = 0; s < 4; s++) {
    uint4 c = u.st[s * 3], a = u.st[s * 3 + 1], r = u.st[s * 3 + 2];
    if (c.x == 1) break;
    bool cuse = uses_tex(c.x, c.y, c.z, c.w), ause = a.x != 1 && uses_tex(a.x, a.y, a.z, a.w);
    if (r.y == 0 && (cuse || ause)) break;
    float4 tv = float4(1);
    if (r.y != 0) {
      float q = uvs[s].w == 0.0 ? 1.0 : uvs[s].w;
      float2 uv = uvs[s].xy / q;
      tv = s == 0 ? tex[0].sample(smp[0], uv) : s == 1 ? tex[1].sample(smp[1], uv) : s == 2 ? tex[2].sample(smp[2], uv) : tex[3].sample(smp[3], uv);
    }
    float4 co = tex_op(c.x, argv(c.y, cur, tv, in.color, in.spec, u.tfactor, temp), argv(c.z, cur, tv, in.color, in.spec, u.tfactor, temp), argv(c.w, cur, tv, in.color, in.spec, u.tfactor, temp), tv, in.color, cur, u.tfactor);
    float4 res = saturate(co);
    float al = cur.a;
    if (c.x == 24) al = res.a;
    else if (a.x != 1) {
      float4 ao = tex_op(a.x, argv(a.y, cur, tv, in.color, in.spec, u.tfactor, temp), argv(a.z, cur, tv, in.color, in.spec, u.tfactor, temp), argv(a.w, cur, tv, in.color, in.spec, u.tfactor, temp), tv, in.color, cur, u.tfactor);
      al = saturate(ao).a;
    }
    float4 outc = float4(res.rgb, al);
    if (r.x == 5) temp = outc; else cur = outc;
  }
  float3 rgb = cur.rgb;
  if (u.params.w > 0.0) rgb += in.spec.rgb;
  if (u.params.z > 0.0) rgb = mix(u.fogcolor.rgb, rgb, in.fog);
  float4 outc = float4(saturate(rgb), cur.a);
  uint fn = uint(u.params.y);
  if (fn != 8 && fn != 0) {
    float ref = u.params.x; float al = outc.a;
    bool pass = fn == 1 ? false : fn == 2 ? al < ref : fn == 3 ? al == ref : fn == 4 ? al <= ref : fn == 5 ? al > ref : fn == 6 ? al != ref : al >= ref;
    if (!pass) discard_fragment();
  }
  return outc;
}

struct BOut { float4 pos [[position]]; float2 uv; float2 p; };
vertex BOut bvs(uint vid [[vertex_id]], constant float4& rect [[buffer(0)]], constant float4& uvr [[buffer(1)]]) {
  float2 p = float2((vid << 1) & 2, vid & 2);
  BOut o;
  o.pos = float4((rect.xy + p * rect.zw) * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = uvr.xy + p * uvr.zw;
  o.p = p;
  return o;
}
fragment float4 bfs(BOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
  if (in.p.x > 1.0 || in.p.y > 1.0) discard_fragment();
  return float4(tex.sample(s, in.uv).rgb, 1.0);
}
)MSL";

// Host mirrors of VU/FU/Vtx (same layout as the MSL structs).
struct HVtx { float pos[4]; float nrm[4]; uint8_t col[4], spec[4]; uint32_t pad[2]; float uv[8]; };
static_assert(sizeof(HVtx) == 80, "Vtx layout");
struct HLight { float diffuse[4], specular[4], ambient[4], pos[4], dir[4], att[4], spot[4]; };
struct HVU {
  float world[16], view[16], proj[16], tex[4][16];
  float vp[4], mat_diff[4], mat_amb[4], mat_spec[4], mat_emis[4], mat_misc[4], amb[4], fog[4];
  uint32_t flags[4]; uint32_t tc[4][4];
  HLight lights[8];
};
struct HFU { float tfactor[4], fogcolor[4], params[4]; uint32_t st[12][4]; };

// Vertex layout: where each attribute lives in stream 0.
struct Elem { uint8_t type = 255; uint16_t off = 0; uint8_t stream = 0; };  // D3DDECLTYPE (255 = absent), byte offset, vertex stream
struct Layout {
  bool ok = false, transformed = false;
  Elem pos, nrm, col, spec, uv[4];
  uint32_t stride = 0;
};

static void fetch(uint8_t t, const uint8_t* p, float o[4]) {
  o[0] = o[1] = o[2] = o[3] = 0;
  auto f = [&](int i) { float v; memcpy(&v, p + 4 * i, 4); return v; };
  auto s16 = [&](int i) { int16_t v; memcpy(&v, p + 2 * i, 2); return v; };
  auto u16 = [&](int i) { uint16_t v; memcpy(&v, p + 2 * i, 2); return v; };
  switch (t) {
    case 0: o[0] = f(0); break;
    case 1: o[0] = f(0); o[1] = f(1); break;
    case 2: for (int i = 0; i < 3; i++) o[i] = f(i); break;
    case 3: for (int i = 0; i < 4; i++) o[i] = f(i); break;
    case 4: case 8: for (int i = 0; i < 4; i++) o[i] = p[i] / 255.f; break;
    case 5: for (int i = 0; i < 4; i++) o[i] = p[i]; break;
    case 6: o[0] = s16(0); o[1] = s16(1); break;
    case 7: for (int i = 0; i < 4; i++) o[i] = s16(i); break;
    case 9: for (int i = 0; i < 2; i++) o[i] = std::max(s16(i) / 32767.f, -1.f); break;
    case 10: for (int i = 0; i < 4; i++) o[i] = std::max(s16(i) / 32767.f, -1.f); break;
    case 11: for (int i = 0; i < 2; i++) o[i] = u16(i) / 65535.f; break;
    case 12: for (int i = 0; i < 4; i++) o[i] = u16(i) / 65535.f; break;
    default: break;
  }
}

// Converts `count` vertices starting at `first` (stream-relative) into HVtx. Attribute-major so the common formats (float3/D3DCOLOR/float2) are plain copies.
static void convert_vertices(const Layout& l, const uint8_t* const* vsrc, const uint32_t* vstr, uint32_t first, uint32_t count, HVtx* out) {
  // Common case (float positions/normals, D3DCOLOR, float UVs): one vertex-major pass that writes every field, no clearing pass.
  auto simple = [](const Elem& e, bool color) { return e.type == 255 || (color ? e.type == 4 : (e.type >= 1 && e.type <= 3)); };
  if ((l.pos.type == 2 || l.pos.type == 3) && (l.nrm.type == 255 || l.nrm.type == 2 || l.nrm.type == 3) && simple(l.col, true) && simple(l.spec, true) &&
      simple(l.uv[0], false) && simple(l.uv[1], false) && simple(l.uv[2], false) && simple(l.uv[3], false)) {
    struct Cur { const uint8_t* p; uint32_t st; bool on; };
    auto cur = [&](const Elem& e) { return e.type == 255 ? Cur{nullptr, 0, false} : Cur{vsrc[e.stream] + size_t(first) * vstr[e.stream] + e.off, vstr[e.stream], true}; };
    Cur pp = cur(l.pos), np = cur(l.nrm), cp = cur(l.col), sp = cur(l.spec), up[4] = {cur(l.uv[0]), cur(l.uv[1]), cur(l.uv[2]), cur(l.uv[3])};
    for (uint32_t i = 0; i < count; i++) {
      HVtx& o = out[i];
      memcpy(o.pos, pp.p, 12); o.pos[3] = 1; pp.p += pp.st;
      if (np.on) { memcpy(o.nrm, np.p, 12); o.nrm[3] = 0; np.p += np.st; } else memset(o.nrm, 0, 16);
      if (cp.on) { memcpy(o.col, cp.p, 4); cp.p += cp.st; } else memset(o.col, 255, 4);
      if (sp.on) { memcpy(o.spec, sp.p, 4); sp.p += sp.st; } else memset(o.spec, 0, 4);
      o.pad[0] = o.pad[1] = 0;
      for (int k = 0; k < 4; k++) { if (up[k].on) { memcpy(&o.uv[2 * k], up[k].p, 8); up[k].p += up[k].st; } else o.uv[2 * k] = o.uv[2 * k + 1] = 0; }
    }
    return;
  }
  memset((void*)out, 0, size_t(count) * sizeof(HVtx));
  float t[4];
  auto base = [&](const Elem& e) { return vsrc[e.stream] + size_t(first) * vstr[e.stream] + e.off; };
  { const uint8_t* p = base(l.pos); uint32_t st = vstr[l.pos.stream];
    if (l.pos.type == 2 || l.pos.type == 3) for (uint32_t i = 0; i < count; i++, p += st) { memcpy(out[i].pos, p, 12); out[i].pos[3] = 1; }
    else for (uint32_t i = 0; i < count; i++, p += st) { fetch(l.pos.type, p, t); out[i].pos[0] = t[0]; out[i].pos[1] = t[1]; out[i].pos[2] = t[2]; out[i].pos[3] = 1; } }
  if (l.nrm.type != 255) { const uint8_t* p = base(l.nrm); uint32_t st = vstr[l.nrm.stream];
    if (l.nrm.type == 2 || l.nrm.type == 3) for (uint32_t i = 0; i < count; i++, p += st) memcpy(out[i].nrm, p, 12);
    else for (uint32_t i = 0; i < count; i++, p += st) { fetch(l.nrm.type, p, t); memcpy(out[i].nrm, t, 12); } }
  auto color = [&](const Elem& e, size_t off, uint8_t dflt) {
    if (e.type == 255) { if (dflt) for (uint32_t i = 0; i < count; i++) memset((uint8_t*)&out[i] + off, dflt, 4); return; }
    const uint8_t* p = base(e); uint32_t st = vstr[e.stream];
    if (e.type == 4) { for (uint32_t i = 0; i < count; i++, p += st) memcpy((uint8_t*)&out[i] + off, p, 4); return; }
    for (uint32_t i = 0; i < count; i++, p += st) {
      fetch(e.type, p, t);
      uint8_t* c = (uint8_t*)&out[i] + off;
      c[0] = uint8_t(std::min(std::max(t[2], 0.f), 1.f) * 255.f + .5f); c[1] = uint8_t(std::min(std::max(t[1], 0.f), 1.f) * 255.f + .5f);
      c[2] = uint8_t(std::min(std::max(t[0], 0.f), 1.f) * 255.f + .5f); c[3] = uint8_t(std::min(std::max(t[3], 0.f), 1.f) * 255.f + .5f);
    }
  };
  color(l.col, offsetof(HVtx, col), 255); color(l.spec, offsetof(HVtx, spec), 0);
  for (int k = 0; k < 4; k++) if (l.uv[k].type != 255) {
    const uint8_t* p = base(l.uv[k]); uint32_t st = vstr[l.uv[k].stream];
    if (l.uv[k].type >= 1 && l.uv[k].type <= 3) for (uint32_t i = 0; i < count; i++, p += st) memcpy(&out[i].uv[2 * k], p, 8);
    else for (uint32_t i = 0; i < count; i++, p += st) { fetch(l.uv[k].type, p, t); out[i].uv[2 * k] = t[0]; out[i].uv[2 * k + 1] = t[1]; }
  }
}

static uint64_t layout_hash(const Layout& l) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
  for (const Elem* e : {&l.pos, &l.nrm, &l.col, &l.spec, &l.uv[0], &l.uv[1], &l.uv[2], &l.uv[3]}) mix(uint64_t(e->type) | uint64_t(e->off) << 8 | uint64_t(e->stream) << 24);
  mix(l.transformed);
  return h;
}

static uint32_t decl_size(uint8_t t) {
  static const uint32_t sz[] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};
  return t < 17 ? sz[t] : 4;
}

static Layout layout_from_fvf(uint32_t fvf) {
  Layout l;
  uint32_t off = 0, pt = fvf & 0xE;
  if (pt == 0) return l;  // no position
  l.ok = true;
  if (pt == 0x4) { l.transformed = true; l.pos = {3, 0}; off = 16; }
  else {
    l.pos = {2, 0}; off = 12;
    if (pt >= 0x6) off += 4 * ((pt - 0x6) / 2 + 1);  // XYZB1..5 blend weights
  }
  if (fvf & 0x10) { l.nrm = {2, uint16_t(off)}; off += 12; }
  if (fvf & 0x20) off += 4;
  if (fvf & 0x40) { l.col = {4, uint16_t(off)}; off += 4; }
  if (fvf & 0x80) { l.spec = {4, uint16_t(off)}; off += 4; }
  uint32_t n = (fvf >> 8) & 0xF;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t fmt = (fvf >> (16 + 2 * i)) & 3;  // 0: 2 floats, 1: 3, 2: 4, 3: 1
    static const uint8_t ty[] = {1, 2, 3, 0};
    if (i < 4) l.uv[i] = {ty[fmt], uint16_t(off)};
    off += 4 * (fmt == 0 ? 2 : fmt == 1 ? 3 : fmt == 2 ? 4 : 1);
  }
  l.stride = off;
  return l;
}

static Layout layout_from_decl(const D3DObj& d) {
  Layout l;
  uint32_t end = 0;
  for (auto& e : d.elems) {
    if (e.stream >= 16) continue;
    end = std::max<uint32_t>(end, e.offset + decl_size(e.type));
    Elem el{e.type, e.offset, uint8_t(e.stream)};
    switch (e.usage) {
      case 0: case 9: l.pos = el; l.transformed = e.usage == 9; l.ok = true; break;
      case 3: if (!e.usage_index) l.nrm = el; break;
      case 10: if (e.usage_index == 0) l.col = el; else if (e.usage_index == 1) l.spec = el; break;
      case 5: if (e.usage_index < 4) l.uv[e.usage_index] = el; break;
      default: break;
    }
  }
  l.stride = end;
  return l;
}

static uint32_t cmp_func(uint32_t d3d) {  // D3DCMP 1..8 -> MTLCompareFunction
  static const MTLCompareFunction m[] = {MTLCompareFunctionNever, MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual,
    MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways};
  return d3d >= 1 && d3d <= 8 ? m[d3d] : MTLCompareFunctionAlways;
}
static MTLBlendFactor blend_factor(uint32_t b) {
  switch (b) {
    case 1: return MTLBlendFactorZero; case 2: return MTLBlendFactorOne;
    case 3: return MTLBlendFactorSourceColor; case 4: return MTLBlendFactorOneMinusSourceColor;
    case 5: return MTLBlendFactorSourceAlpha; case 6: return MTLBlendFactorOneMinusSourceAlpha;
    case 7: return MTLBlendFactorDestinationAlpha; case 8: return MTLBlendFactorOneMinusDestinationAlpha;
    case 9: return MTLBlendFactorDestinationColor; case 10: return MTLBlendFactorOneMinusDestinationColor;
    case 11: return MTLBlendFactorSourceAlphaSaturated; default: return MTLBlendFactorOne;
  }
}
static MTLBlendOperation blend_op(uint32_t o) {
  switch (o) { case 2: return MTLBlendOperationSubtract; case 3: return MTLBlendOperationReverseSubtract; case 4: return MTLBlendOperationMin; case 5: return MTLBlendOperationMax; default: return MTLBlendOperationAdd; }
}
static MTLStencilOperation stencil_op(uint32_t o) {
  switch (o) {
    case 2: return MTLStencilOperationZero; case 3: return MTLStencilOperationReplace; case 4: return MTLStencilOperationIncrementClamp;
    case 5: return MTLStencilOperationDecrementClamp; case 6: return MTLStencilOperationInvert; case 7: return MTLStencilOperationIncrementWrap;
    case 8: return MTLStencilOperationDecrementWrap; default: return MTLStencilOperationKeep;
  }
}
static float bits_f(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }

struct MetalGfx : Gfx {
  id<MTLDevice> dev = nil;
  id<MTLCommandQueue> queue = nil;
  id<MTLLibrary> lib = nil;
  CAMetalLayer* layer = nil;
  id<MTLTexture> color = nil, depth = nil, white = nil;
  id<MTLTexture> front = nil; bool front_valid = false;   // copy of the last presented frame (SA-MP only)
  id<MTLCommandBuffer> cb = nil;
  id<MTLRenderCommandEncoder> enc = nil;
  id<MTLRenderPipelineState> blit_pso = nil;
  id<MTLSamplerState> blit_smp = nil;
  uint32_t w = 0, h = 0;
  bool pend_clear_c = false, pend_clear_d = false;
  MTLClearColor pend_color{0, 0, 0, 1};
  double pend_z = 1.0;
  uint32_t pend_stencil = 0;
  uint64_t skipped_rt = 0, skipped_shader = 0, skipped_other = 0, drawn = 0, frames = 0;
  uint64_t n_static = 0, n_dyn = 0, n_dyn_verts = 0, n_dyn_up = 0, n_dyn_usage = 0, n_dyn_churn = 0;
  std::unordered_map<uint32_t, uint64_t> dyn_use;
  uint64_t sf[8] = {};
  uint64_t why[8] = {};  // skip reasons: 0 no layout, 1 no vb, 2 zero stride, 3 no index buffer, 4 bad prim type, 5 index out of range, 6 vb too small

  // Last state issued on the current encoder (reset whenever a new encoder is started in pass()).
  struct EncCache {
    bool valid = false, have_misc = false, have_vu = false, have_fu = false;
    id<MTLRenderPipelineState> pso = nil; uint64_t pso_key = 0;
    id<MTLDepthStencilState> dss = nil; std::array<uint32_t, 16> dss_key{};
    uint32_t stencil_ref = 0, cull = 0, fill = 0, bias[2] = {};
    MTLViewport vp{}; MTLScissorRect sc{};
    HVU vu; HFU fu;
    id<MTLBuffer> vbuf = nil;
    id<MTLTexture> tex[4] = {nil, nil, nil, nil};
    id<MTLSamplerState> smp[4] = {nil, nil, nil, nil}; uint32_t smp_key[4] = {};
  } ec;

  // per-frame vertex/uniform ring (triple buffered)
  static constexpr size_t kPool = 32u << 20;
  id<MTLBuffer> pool[3] = {nil, nil, nil};
  int pool_cur = 0;
  size_t pool_used = 0;
  dispatch_semaphore_t pool_sem = dispatch_semaphore_create(3);

  // Render targets. Key 0 = the backbuffer; otherwise the id of the render-target texture (or of a CreateRenderTarget surface).
  // The members color/depth/w/h/pend_* always describe the *current* target; set_target() swaps them.
  struct Tgt { id<MTLTexture> color = nil, depth = nil; uint32_t w = 0, h = 0; bool pc = true, pd = true; MTLClearColor pcol{0, 0, 0, 1}; double pz = 1.0; uint32_t pst = 0; };
  std::unordered_map<uint32_t, Tgt> tgts;
  uint32_t cur_tgt = 0;

  static uint32_t tgt_key(uint32_t id) {
    if (!id || id == d3d_backbuffer_id()) return 0;
    D3DObj& o = d3d_obj(id);
    return (o.kind == D3DObj::Surface && o.parent) ? o.parent : id;
  }
  Tgt* ensure_tgt(uint32_t key) {
    Tgt& t = tgts[key];
    if (key == 0 || t.color) return &t;
    D3DObj& o = d3d_obj(key);
    t.w = std::max(o.width, 1u); t.h = std::max(o.height, 1u);
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:t.w height:t.h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModePrivate;
    t.color = [dev newTextureWithDescriptor:d];
    MTLTextureDescriptor* z = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:t.w height:t.h mipmapped:NO];
    z.usage = MTLTextureUsageRenderTarget; z.storageMode = MTLStorageModePrivate;
    t.depth = [dev newTextureWithDescriptor:z];
    t.pc = t.pd = true;
    {   // a render target sampled before anything rendered into it must read as transparent, not as uninitialised GPU memory
      id<MTLCommandBuffer> icb = [queue commandBuffer];
      MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = t.color; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> ie = [icb renderCommandEncoderWithDescriptor:rp];
      [ie endEncoding]; [icb commit];
    }
    return &t;
  }
  void set_target(uint32_t id) {
    uint32_t key = tgt_key(id);
    if (key == cur_tgt) return;
    end_pass();
    Tgt& c = tgts[cur_tgt];
    c.pc = pend_clear_c; c.pd = pend_clear_d; c.pcol = pend_color; c.pz = pend_z; c.pst = pend_stencil;
    Tgt* n = ensure_tgt(key);
    color = n->color; depth = n->depth; w = n->w; h = n->h;
    pend_clear_c = n->pc; pend_clear_d = n->pd; pend_color = n->pcol; pend_z = n->pz; pend_stencil = n->pst;
    cur_tgt = key;
  }
  static bool gpu_target(uint32_t id) {   // surfaces/textures that live on the GPU (backbuffer, render targets)
    if (!id) return false;
    if (id == d3d_backbuffer_id()) return true;
    D3DObj& o = d3d_obj(id);
    if (o.kind == D3DObj::Surface) return o.parent ? d3d_obj(o.parent).is_rt : (o.is_rt && !o.is_depth);
    return o.kind == D3DObj::Texture && o.is_rt;
  }

  // GetFrontBufferData / GetRenderTargetData into a CPU-side offscreen surface (photo mode): stall, copy, nearest-scale into guest memory.
  void readback(Runtime& rt, uint32_t dst, uint32_t src, const int32_t* sr, id<MTLTexture> override_tex = nil) {
    D3DObj& d = d3d_obj(dst);
    if (d.kind != D3DObj::Surface || d.parent || d.lv.empty() || fmt_bytes(d.format) != 4) return;
    @autoreleasepool {
      if (pend_clear_c || pend_clear_d) pass();
      end_pass();
      id<MTLTexture> st = override_tex;
      if (!st) { Tgt* sT = ensure_tgt(tgt_key(src)); st = sT->color; }
      if (!st) return;
      uint32_t sw = uint32_t(st.width), sh = uint32_t(st.height);
      id<MTLBuffer> buf = [dev newBufferWithLength:size_t(sw) * sh * 4 options:MTLResourceStorageModeShared];
      ensure_cb();
      id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
      [b copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(sw, sh, 1) toBuffer:buf destinationOffset:0 destinationBytesPerRow:sw * 4 destinationBytesPerImage:size_t(sw) * sh * 4];
      [b endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      cb = nil;
      D3DObj::Level& l = d.lv[0];
      if (!l.data) return;
      uint32_t x0 = sr ? uint32_t(std::max(sr[0], 0)) : 0, y0 = sr ? uint32_t(std::max(sr[1], 0)) : 0;
      uint32_t x1 = sr ? std::min<uint32_t>(sr[2], sw) : sw, y1 = sr ? std::min<uint32_t>(sr[3], sh) : sh;
      if (x1 <= x0 || y1 <= y0) return;
      uint32_t dw = std::max(d.width, 1u), dh = std::max(d.height, 1u);
      const uint8_t* p = (const uint8_t*)buf.contents;
      uint8_t* out = (uint8_t*)rt.g.ptr(l.data);
      for (uint32_t y = 0; y < dh; y++) {
        const uint32_t* row = (const uint32_t*)(p + size_t(y0 + uint64_t(y) * (y1 - y0) / dh) * sw * 4);
        uint32_t* o = (uint32_t*)(out + size_t(y) * l.pitch);
        for (uint32_t x = 0; x < dw; x++) o[x] = row[x0 + uint64_t(x) * (x1 - x0) / dw] | 0xff000000u;
      }
      d.version++; d.dirty = true;
    }
  }

  // GetFrontBufferData: the last presented frame (SA-MP draws chat / 3D text late and screenshots what is on screen); backbuffer if none yet.
  void copy_front_buffer(Runtime& rt, uint32_t dst, uint32_t src) override { readback(rt, dst, src, nullptr, front_valid ? front : nil); }

  // StretchRect / GetRenderTargetData between GPU targets (the game copies the frame into a texture for its colour filter).
  void copy_surface(Runtime& rt, uint32_t dst, uint32_t src, const int32_t* sr, const int32_t* dr) override {
    static const bool no_copy = getenv("GTA_NO_COPY") != nullptr;   // debug
    if (no_copy) return;
    if (gpu_target(src) && !gpu_target(dst)) { readback(rt, dst, src, sr); return; }
    if (!gpu_target(dst) || !gpu_target(src)) return;
    @autoreleasepool {
      uint32_t sk = tgt_key(src), dk = tgt_key(dst);
      if (sk == dk) return;
      if (pend_clear_c || pend_clear_d) pass();   // apply a pending clear of the current target before it is read
      end_pass();
      Tgt* sT = ensure_tgt(sk); Tgt* dT = ensure_tgt(dk);
      if (!sT->color || !dT->color) return;
      id<MTLTexture> st = sT->color, dt = dT->color;
      float sw = float(st.width), sh = float(st.height), dw = float(dt.width), dh = float(dt.height);
      float s0 = sr ? float(sr[0]) : 0, s1 = sr ? float(sr[1]) : 0, s2 = sr ? float(sr[2]) : sw, s3 = sr ? float(sr[3]) : sh;
      float d0 = dr ? float(dr[0]) : 0, d1 = dr ? float(dr[1]) : 0, d2 = dr ? float(dr[2]) : dw, d3 = dr ? float(dr[3]) : dh;
      s2 = std::min(s2, sw); s3 = std::min(s3, sh); d2 = std::min(d2, dw); d3 = std::min(d3, dh);
      if (s2 <= s0 || s3 <= s1 || d2 <= d0 || d3 <= d1) return;
      bool partial = d0 > 0 || d1 > 0 || d2 < dw || d3 < dh;
      bool fresh = dk == cur_tgt ? pend_clear_c : dT->pc;
      ensure_cb();
      MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = dt;
      rp.colorAttachments[0].loadAction = !partial ? MTLLoadActionDontCare : fresh ? MTLLoadActionClear : MTLLoadActionLoad;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
      [e setViewport:MTLViewport{d0, d1, d2 - d0, d3 - d1, 0, 1}];
      float rect[4] = {0, 0, 1, 1};
      float uvr[4] = {s0 / sw, s1 / sh, (s2 - s0) / sw, (s3 - s1) / sh};
      // the full-screen triangle fills the viewport (= destination rect) with uv running over the source rect
      [e setRenderPipelineState:blit_pso];
      [e setVertexBytes:rect length:sizeof rect atIndex:0];
      [e setVertexBytes:uvr length:sizeof uvr atIndex:1];
      [e setFragmentTexture:st atIndex:0];
      [e setFragmentSamplerState:blit_smp atIndex:0];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [e endEncoding];
      if (dk == cur_tgt) pend_clear_c = false; else tgts[dk].pc = false;
    }
  }

  struct Tex { id<MTLTexture> t = nil; uint64_t version = ~0ull; };
  std::unordered_map<uint32_t, Tex> textures;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> psos;
  std::map<std::array<uint32_t, 16>, id<MTLDepthStencilState>> dsss;
  std::unordered_map<uint32_t, id<MTLSamplerState>> samplers;
  // Converted-vertex cache for static vertex buffers: one HVtx array per (first-stream VB, layout, stream bindings), rebuilt when a VB's version changes.
  struct VEntry { uint64_t key = 0; id<MTLBuffer> buf = nil; uint32_t vb[4] = {}, off[4] = {}, str[4] = {}; uint64_t ver[4] = {}, last_use = 0; uint32_t n = 0, count = 0; };
  std::unordered_map<uint32_t, std::vector<VEntry>> vcache;
  std::vector<HVtx> scratch;
  struct IEntry { id<MTLBuffer> buf = nil; uint64_t ver = ~0ull, last_use = 0; bool restart = false; };
  uint64_t cb_seq = 0; std::atomic<uint64_t> done_cb{0};   // command buffers started / completed: a cached buffer may be rewritten in place once its last user completed
  uint64_t n_cow = 0, n_full = 0, n_part = 0;
  std::unordered_map<uint32_t, IEntry> icache;

  bool create_device(Runtime&, uint32_t W, uint32_t H, bool, uint32_t, bool vsync) override {
    @autoreleasepool {
      dev = MTLCreateSystemDefaultDevice();
      fprintf(stderr, "[metal] GPU: %s, backbuffer %ux%u, vsync %d\n", dev.name.UTF8String, W, H, (int)vsync);
      queue = [dev newCommandQueue];
      NSError* err = nil;
      lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaderSrc] options:nil error:&err];
      if (!lib) { fprintf(stderr, "[metal] shader compile failed: %s\n", err.localizedDescription.UTF8String); exit(1); }
      layer = (__bridge CAMetalLayer*)platform_metal_layer();
      if (layer) {
        layer.device = dev; layer.pixelFormat = MTLPixelFormatBGRA8Unorm; layer.framebufferOnly = YES;
        // The game asks for D3DPRESENT_INTERVAL_IMMEDIATE: honour it, otherwise every frame is quantised to the display refresh (14 ms -> 16.7 ms on 60/120 Hz).
        layer.displaySyncEnabled = (vsync || getenv("GTA_VSYNC")) ? YES : NO;
      }
      MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
      pd.vertexFunction = [lib newFunctionWithName:@"bvs"];
      pd.fragmentFunction = [lib newFunctionWithName:@"bfs"];
      pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
      blit_pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
      MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
      sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
      sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
      blit_smp = [dev newSamplerStateWithDescriptor:sd];
      MTLTextureDescriptor* wd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
      white = [dev newTextureWithDescriptor:wd];
      uint32_t px = 0xffffffff;
      [white replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&px bytesPerRow:4];
      for (auto& b : pool) b = [dev newBufferWithLength:kPool options:MTLResourceStorageModeShared];
      fprintf(stderr, "[metal] device %s\n", dev.name.UTF8String);
    }
    resize(W, H);
    return true;
  }

  void resize(uint32_t W, uint32_t H) override {
    end_pass();
    w = W; h = H;
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModePrivate;
    color = [dev newTextureWithDescriptor:d];
    front = nil; front_valid = false;
    MTLTextureDescriptor* z = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
    z.usage = MTLTextureUsageRenderTarget; z.storageMode = MTLStorageModePrivate;
    depth = [dev newTextureWithDescriptor:z];
    pend_clear_c = pend_clear_d = true;
    Tgt& bb = tgts[0];
    bb.color = color; bb.depth = depth; bb.w = W; bb.h = H; bb.pc = bb.pd = true;
    cur_tgt = 0;
  }

  void end_pass() { if (enc) { [enc endEncoding]; enc = nil; } }

  void ensure_cb() {
    if (cb) return;
    dispatch_semaphore_wait(pool_sem, DISPATCH_TIME_FOREVER);
    pool_cur = (pool_cur + 1) % 3; pool_used = 0;
    cb = [queue commandBuffer];
    dispatch_semaphore_t sem = pool_sem;
    uint64_t seq = ++cb_seq;
    std::atomic<uint64_t>* done = &done_cb;
    static const bool gstats = getenv("GTA_GFX_STATS") != nullptr;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
      if (gstats) { static std::atomic<uint64_t> us{0}, n{0}; us += uint64_t((c.GPUEndTime - c.GPUStartTime) * 1e6); if (++n % 300 == 0) fprintf(stderr, "[metal-gpu] %.2f ms of GPU time per command buffer (%llu)\n", double(us.exchange(0)) / 300000.0, (unsigned long long)n.load()); }
      uint64_t d = done->load(); while (d < seq && !done->compare_exchange_weak(d, seq)) {} dispatch_semaphore_signal(sem); }];
  }

  // Copies `n` bytes into the frame ring and returns the buffer + offset.
  id<MTLBuffer> upload(const void* src, size_t n, size_t* off) {
    size_t a = (pool_used + 255) & ~size_t(255);
    if (a + n <= kPool) {
      memcpy((uint8_t*)pool[pool_cur].contents + a, src, n);
      pool_used = a + n; *off = a;
      return pool[pool_cur];
    }
    *off = 0;
    return [dev newBufferWithBytes:src length:n options:MTLResourceStorageModeShared];
  }

  // Reserves `n` bytes in the frame ring (256-byte aligned) and returns a CPU pointer into it.
  uint8_t* ring_alloc(size_t n, id<MTLBuffer>* buf, size_t* off) {
    size_t a = (pool_used + 255) & ~size_t(255);
    if (a + n <= kPool) { pool_used = a + n; *off = a; *buf = pool[pool_cur]; return (uint8_t*)pool[pool_cur].contents + a; }
    *off = 0; *buf = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    return (uint8_t*)(*buf).contents;
  }

  id<MTLRenderCommandEncoder> pass() {
    if (enc) return enc;
    ensure_cb();
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = color;
    rp.colorAttachments[0].loadAction = pend_clear_c ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.colorAttachments[0].clearColor = pend_color;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.depthAttachment.texture = depth; rp.stencilAttachment.texture = depth;
    rp.depthAttachment.loadAction = pend_clear_d ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.stencilAttachment.loadAction = pend_clear_d ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.depthAttachment.clearDepth = pend_z; rp.stencilAttachment.clearStencil = pend_stencil;
    rp.depthAttachment.storeAction = MTLStoreActionStore; rp.stencilAttachment.storeAction = MTLStoreActionStore;
    pend_clear_c = pend_clear_d = false;
    enc = [cb renderCommandEncoderWithDescriptor:rp];
    ec.valid = false;
    return enc;
  }

  void clear(const D3DState& st, uint32_t flags, uint32_t c, float z, uint32_t stencil, uint32_t, const int32_t*) override {
    set_target(st.render_target);
    @autoreleasepool {
      if (enc) end_pass();  // restart the pass so the load actions can clear
      if (flags & 1) { pend_clear_c = true; pend_color = MTLClearColorMake(((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, (c >> 24) / 255.0); }
      if (flags & 6) { pend_clear_d = true; pend_z = z; pend_stencil = stencil; }
      pass();
    }
  }

  id<MTLTexture> get_texture(Runtime& rt, uint32_t id) {
    D3DObj& o = d3d_obj(id);
    if (o.kind != D3DObj::Texture) return nil;
    if (o.is_rt) return ensure_tgt(id)->color;
    Tex& t = textures[id];
    if (t.t && t.version == o.version) return t.t;
    if (o.lv.empty() || !o.lv[0].data) return nil;
    uint32_t f = o.format;
    MTLPixelFormat pf = MTLPixelFormatBGRA8Unorm;
    bool conv = false;
    switch (f) {
      case F_A8R8G8B8: case F_X8R8G8B8: break;
      case F_DXT1: pf = MTLPixelFormatBC1_RGBA; break;
      case F_DXT3: pf = MTLPixelFormatBC2_RGBA; break;
      case F_DXT5: pf = MTLPixelFormatBC3_RGBA; break;
      case F_L8: case F_A8: pf = MTLPixelFormatR8Unorm; break;
      case F_A8L8: pf = MTLPixelFormatRG8Unorm; break;
      case F_R5G6B5: case F_A1R5G5B5: case F_X1R5G5B5: case F_A4R4G4B4: case F_X4R4G4B4: conv = true; break;
      default: return nil;
    }
    if (!t.t || t.t.width != o.width || t.t.height != o.height || t.t.pixelFormat != pf || t.t.mipmapLevelCount != o.lv.size()) {
      MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:o.width height:o.height mipmapped:o.lv.size() > 1];
      if (o.lv.size() > 1) d.mipmapLevelCount = o.lv.size();
      if (f == F_L8) d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
      if (f == F_A8) d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed);
      if (f == F_A8L8) d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
      if (f == F_X8R8G8B8 || f == F_X1R5G5B5 || f == F_X4R4G4B4 || f == F_R5G6B5) d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
      t.t = [dev newTextureWithDescriptor:d];
    }
    std::vector<uint32_t> tmp;
    for (uint32_t i = 0; i < o.lv.size(); i++) {
      auto& L = o.lv[i];
      if (!L.data) continue;
      MTLRegion r = MTLRegionMake2D(0, 0, L.w, L.h);
      const void* src = rt.g.ptr(L.data);
      uint32_t pitch = L.pitch;
      if (conv) {
        tmp.resize(size_t(L.w) * L.h);
        for (uint32_t y = 0; y < L.h; y++)
          for (uint32_t x = 0; x < L.w; x++) {
            uint16_t p = *(const uint16_t*)((const uint8_t*)src + y * pitch + x * 2);
            uint32_t a = 255, rr, gg, bb;
            switch (f) {
              case F_R5G6B5: rr = (p >> 11) * 255 / 31; gg = ((p >> 5) & 63) * 255 / 63; bb = (p & 31) * 255 / 31; break;
              case F_A4R4G4B4: case F_X4R4G4B4: a = (p >> 12) * 17; rr = ((p >> 8) & 15) * 17; gg = ((p >> 4) & 15) * 17; bb = (p & 15) * 17; if (f == F_X4R4G4B4) a = 255; break;
              default: a = (p & 0x8000) ? 255 : 0; rr = ((p >> 10) & 31) * 255 / 31; gg = ((p >> 5) & 31) * 255 / 31; bb = (p & 31) * 255 / 31; if (f == F_X1R5G5B5) a = 255;
            }
            tmp[y * L.w + x] = (a << 24) | (rr << 16) | (gg << 8) | bb;
          }
        src = tmp.data(); pitch = L.w * 4;
      }
      [t.t replaceRegion:r mipmapLevel:i withBytes:src bytesPerRow:pitch];
    }
    t.version = o.version;
    return t.t;
  }

  static uint32_t samplerkey(const D3DState& st, int stage) {
    uint32_t au = st.ss[stage][1], av = st.ss[stage][2], mag = st.ss[stage][5], mn = st.ss[stage][6], mp = st.ss[stage][7], an = st.ss[stage][10];
    return au | av << 3 | mag << 6 | mn << 9 | mp << 12 | std::min(an, 16u) << 15;
  }
  static uint64_t psokey(const D3DState& st) {
    bool blend = st.rs[27]; uint32_t sb = st.rs[19], db = st.rs[20], op = st.rs[171] ? st.rs[171] : 1, mask = st.rs[168] & 0xf;
    if (sb == 12) { sb = 5; db = 6; } else if (sb == 13) { sb = 6; db = 5; }
    return (blend ? (1 | uint64_t(sb) << 1 | uint64_t(db) << 6 | uint64_t(op) << 11) : 0) | uint64_t(mask) << 20;
  }
  static std::array<uint32_t, 16> dsskey(const D3DState& st) {
    return {st.rs[7] != 0u, st.rs[14] != 0u, st.rs[23], st.rs[52] != 0u, st.rs[53], st.rs[54], st.rs[55], st.rs[56], st.rs[58], st.rs[59]};
  }
  id<MTLSamplerState> get_sampler(const D3DState& st, int stage) {
    auto mode = [](uint32_t a) { return a == 2 ? MTLSamplerAddressModeMirrorRepeat : a == 3 || a == 5 ? MTLSamplerAddressModeClampToEdge : a == 4 ? MTLSamplerAddressModeClampToBorderColor : MTLSamplerAddressModeRepeat; };
    uint32_t au = st.ss[stage][1], av = st.ss[stage][2], mag = st.ss[stage][5], mn = st.ss[stage][6], mp = st.ss[stage][7], an = st.ss[stage][10];
    uint32_t key = au | av << 3 | mag << 6 | mn << 9 | mp << 12 | std::min(an, 16u) << 15;
    auto it = samplers.find(key);
    if (it != samplers.end()) return it->second;
    MTLSamplerDescriptor* d = [MTLSamplerDescriptor new];
    d.sAddressMode = mode(au); d.tAddressMode = mode(av);
    d.magFilter = mag == 1 ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    d.minFilter = mn == 1 ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    d.mipFilter = mp == 0 || mp == 1 ? MTLSamplerMipFilterNotMipmapped : mp == 2 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    if (mp > 1 && (mag == 3 || mn == 3 || mag == 4 || mn == 4)) d.maxAnisotropy = std::max(1u, std::min(an, 16u));
    id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:d];
    samplers[key] = s;
    return s;
  }

  id<MTLRenderPipelineState> get_pso(const D3DState& st) {
    bool blend = st.rs[27]; uint32_t sb = st.rs[19], db = st.rs[20], op = st.rs[171] ? st.rs[171] : 1, mask = st.rs[168] & 0xf;
    if (sb == 12) { sb = 5; db = 6; } else if (sb == 13) { sb = 6; db = 5; }
    uint64_t key = (blend ? (1 | uint64_t(sb) << 1 | uint64_t(db) << 6 | uint64_t(op) << 11) : 0) | uint64_t(mask) << 20;
    auto it = psos.find(key);
    if (it != psos.end()) return it->second;
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"fvs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"ffs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    MTLColorWriteMask cw = 0;
    if (mask & 1) cw |= MTLColorWriteMaskRed;
    if (mask & 2) cw |= MTLColorWriteMaskGreen;
    if (mask & 4) cw |= MTLColorWriteMaskBlue;
    if (mask & 8) cw |= MTLColorWriteMaskAlpha;
    pd.colorAttachments[0].writeMask = cw;
    if (blend) {
      auto* c = pd.colorAttachments[0];
      c.blendingEnabled = YES;
      c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = blend_factor(sb);
      c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = blend_factor(db);
      c.rgbBlendOperation = c.alphaBlendOperation = blend_op(op);
    }
    NSError* err = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!p) fprintf(stderr, "[metal] pso failed: %s\n", err.localizedDescription.UTF8String);
    psos[key] = p;
    return p;
  }

  id<MTLDepthStencilState> get_dss(const D3DState& st) {
    bool ztest = st.rs[7] != 0, zw = st.rs[14] != 0, sten = st.rs[52] != 0;
    std::array<uint32_t, 16> key = {ztest, zw, st.rs[23], sten, st.rs[53], st.rs[54], st.rs[55], st.rs[56], st.rs[58], st.rs[59]};
    auto it = dsss.find(key);
    if (it != dsss.end()) return it->second;
    MTLDepthStencilDescriptor* d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = ztest ? (MTLCompareFunction)cmp_func(st.rs[23]) : MTLCompareFunctionAlways;
    d.depthWriteEnabled = ztest && zw;
    if (sten) {
      MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
      sd.stencilFailureOperation = stencil_op(st.rs[53]);
      sd.depthFailureOperation = stencil_op(st.rs[54]);
      sd.depthStencilPassOperation = stencil_op(st.rs[55]);
      sd.stencilCompareFunction = (MTLCompareFunction)cmp_func(st.rs[56]);
      sd.readMask = st.rs[58]; sd.writeMask = st.rs[59];
      d.frontFaceStencil = d.backFaceStencil = sd;
    }
    id<MTLDepthStencilState> s = [dev newDepthStencilStateWithDescriptor:d];
    dsss[key] = s;
    return s;
  }

  void fill_vu(const D3DState& st, const Layout& l, HVU& u) {
    memset(&u, 0, sizeof u);
    memcpy(u.world, st.world[0], 64); memcpy(u.view, st.view, 64); memcpy(u.proj, st.proj, 64);
    for (int i = 0; i < 4; i++) memcpy(u.tex[i], st.tex[i], 64);
    u.vp[0] = w; u.vp[1] = h;
    memcpy(u.mat_diff, st.material.diffuse, 16); memcpy(u.mat_amb, st.material.ambient, 16);
    memcpy(u.mat_spec, st.material.specular, 16); memcpy(u.mat_emis, st.material.emissive, 16);
    u.mat_misc[0] = st.material.power;
    uint32_t amb = st.rs[139];
    u.amb[0] = ((amb >> 16) & 255) / 255.f; u.amb[1] = ((amb >> 8) & 255) / 255.f; u.amb[2] = (amb & 255) / 255.f; u.amb[3] = (amb >> 24) / 255.f;
    // fog: table mode wins over vertex mode
    uint32_t fm = st.rs[28] ? (st.rs[35] ? st.rs[35] : st.rs[140]) : 0;
    u.fog[0] = bits_f(st.rs[36]); u.fog[1] = bits_f(st.rs[37]); u.fog[2] = bits_f(st.rs[38]); u.fog[3] = float(fm);
    u.flags[0] = (l.transformed ? 1 : 0) | (st.rs[137] ? 2 : 0) | (st.rs[141] ? 4 : 0) | (st.rs[29] ? 8 : 0) | (st.rs[142] ? 32 : 0) |
                 (st.rs[145] & 3) << 8 | (st.rs[146] & 3) << 10 | (st.rs[147] & 3) << 12 | (st.rs[148] & 3) << 14;
    for (int s = 0; s < 4; s++) {
      uint32_t idx = st.tss[s][11], flags = st.tss[s][24];
      u.tc[s][0] = idx & 0xffff;
      u.tc[s][1] = (idx >> 16) & 3;
      u.tc[s][2] = flags & 7;
      u.tc[s][3] = (flags & 256) ? 1 : 0;
    }
    auto xform = [&](const float* p, float* o, float wv) {
      for (int j = 0; j < 3; j++) o[j] = p[0] * st.view[j] + p[1] * st.view[4 + j] + p[2] * st.view[8 + j] + wv * st.view[12 + j];
    };
    for (int i = 0; i < 8; i++) {
      const auto& L = st.lights[i];
      HLight& o = u.lights[i];
      if (!L.valid || !L.enabled || L.type < 1 || L.type > 3) continue;
      memcpy(o.diffuse, L.diffuse, 16); memcpy(o.specular, L.specular, 16); memcpy(o.ambient, L.ambient, 16);
      xform(L.position, o.pos, 1.f); o.pos[3] = float(L.type);
      xform(L.direction, o.dir, 0.f); o.dir[3] = L.range;
      o.att[0] = L.att0; o.att[1] = L.att1; o.att[2] = L.att2; o.att[3] = L.falloff;
      o.spot[0] = cosf(L.theta * 0.5f); o.spot[1] = cosf(L.phi * 0.5f);
    }
  }

  void fill_fu(const D3DState& st, const bool* has_tex, HFU& f) {
    memset(&f, 0, sizeof f);
    auto col = [](uint32_t c, float* o) { o[0] = ((c >> 16) & 255) / 255.f; o[1] = ((c >> 8) & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f; };
    col(st.rs[60], f.tfactor); col(st.rs[34], f.fogcolor);
    uint32_t fm = st.rs[28] ? (st.rs[35] ? st.rs[35] : st.rs[140]) : 0;
    f.params[0] = (st.rs[24] & 255) / 255.f; f.params[1] = st.rs[15] ? float(st.rs[25]) : 8.f;
    f.params[2] = fm ? 1.f : 0.f; f.params[3] = st.rs[29] ? 1.f : 0.f;
    for (int s = 0; s < 4; s++) {
      const uint32_t* t = st.tss[s];
      f.st[s * 3][0] = t[1]; f.st[s * 3][1] = t[26]; f.st[s * 3][2] = t[2]; f.st[s * 3][3] = t[3];
      f.st[s * 3 + 1][0] = t[4]; f.st[s * 3 + 1][1] = t[27]; f.st[s * 3 + 1][2] = t[5]; f.st[s * 3 + 1][3] = t[6];
      f.st[s * 3 + 2][0] = t[28]; f.st[s * 3 + 2][1] = has_tex[s] ? 1 : 0;
    }
  }


  // ---- shaders -----------------------------------------------------------------------------------------------------
  struct SProg { bool tried = false, ok = false; ShaderTx tx; id<MTLFunction> fn = nil; };
  std::unordered_map<uint32_t, SProg> sprogs;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> spsos;
  struct RawBuf { id<MTLBuffer> buf = nil; uint64_t ver = ~0ull, last_use = 0; uint32_t size = 0; };
  std::unordered_map<uint32_t, RawBuf> rawvb, rawib;
  id<MTLBuffer> zero_attr = nil;

  struct HVCons { float cf[256 * 4]; int32_t ci[16 * 4]; uint32_t cb[16]; uint32_t misc[4]; float fog[4]; };
  struct HPCons { float cf[224 * 4]; int32_t ci[16 * 4]; uint32_t cb[16]; float fogcolor[4]; float params[4]; };

  SProg* get_prog(uint32_t sid) {
    SProg& p = sprogs[sid];
    if (p.tried) return p.ok ? &p : nullptr;
    p.tried = true;
    D3DObj& o = d3d_obj(sid);
    std::string err;
    if (!d3d_translate_shader(o.tokens, p.tx, err)) { fprintf(stderr, "[shader] %s %u: not translated: %s\n", o.kind == D3DObj::VertexShader ? "vs" : "ps", sid, err.c_str()); if (getenv("GTA_SHADER_DUMP")) { for (size_t i = 0; i < o.tokens.size(); i++) fprintf(stderr, "%08x%c", o.tokens[i], i % 8 == 7 ? '\n' : ' '); fprintf(stderr, "\n"); } return nullptr; }
    std::string src = std::string(d3d_shader_prelude()) + p.tx.msl;
    static const bool dump = getenv("GTA_SHADER_DUMP") != nullptr;
    if (dump) fprintf(stderr, "[shader] ==== %s %u (%u.%u) ====\n%s\n", p.tx.is_vs ? "vs" : "ps", sid, p.tx.major, p.tx.minor, p.tx.msl.c_str());
    NSError* e = nil;
    id<MTLLibrary> l = [dev newLibraryWithSource:[NSString stringWithUTF8String:src.c_str()] options:nil error:&e];
    if (!l) { fprintf(stderr, "[shader] %s %u: Metal compile failed: %s\n", p.tx.is_vs ? "vs" : "ps", sid, e.localizedDescription.UTF8String); if (!dump) fprintf(stderr, "%s\n", p.tx.msl.c_str()); return nullptr; }
    p.fn = [l newFunctionWithName:p.tx.is_vs ? @"vs_main" : @"ps_main"];
    p.ok = p.fn != nil;
    return p.ok ? &p : nullptr;
  }

  static MTLVertexFormat mtl_vfmt(uint8_t t) {
    switch (t) {
      case 0: return MTLVertexFormatFloat; case 1: return MTLVertexFormatFloat2; case 2: return MTLVertexFormatFloat3; case 3: return MTLVertexFormatFloat4;
      case 4: return MTLVertexFormatUChar4Normalized_BGRA; case 5: return MTLVertexFormatUChar4; case 6: return MTLVertexFormatShort2; case 7: return MTLVertexFormatShort4;
      case 8: return MTLVertexFormatUChar4Normalized; case 9: return MTLVertexFormatShort2Normalized; case 10: return MTLVertexFormatShort4Normalized;
      case 11: return MTLVertexFormatUShort2Normalized; case 12: return MTLVertexFormatUShort4Normalized; case 14: return MTLVertexFormatInt1010102Normalized;
      case 15: return MTLVertexFormatHalf2; case 16: return MTLVertexFormatHalf4; default: return MTLVertexFormatFloat4;
    }
  }

  static uint64_t fnv(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }
  uint64_t spso_key(const D3DState& st, uint32_t vs, uint32_t ps, uint32_t decl, const uint32_t* strides) {
    uint64_t h = fnv(1469598103934665603ull, psokey(st));
    h = fnv(h, vs); h = fnv(h, uint64_t(ps) << 20); h = fnv(h, uint64_t(decl) << 40);
    if (strides) for (int i = 0; i < 16; i++) h = fnv(h, strides[i]);
    return h & ~(1ull << 63);
  }

  // Pipeline for a vertex/pixel pair; a missing stage uses the fixed-function one (which reads the converted HVtx buffer at index 0 / HFU).
  id<MTLRenderPipelineState> get_spso(const D3DState& st, uint64_t key, SProg* vp, SProg* pp, const D3DObj* decl, const uint32_t* strides) {
    auto it = spsos.find(key);
    if (it != spsos.end()) return it->second;
    bool blend = st.rs[27]; uint32_t sb = st.rs[19], db = st.rs[20], op = st.rs[171] ? st.rs[171] : 1, mask = st.rs[168] & 0xf;
    if (sb == 12) { sb = 5; db = 6; } else if (sb == 13) { sb = 6; db = 5; }
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vp ? vp->fn : [lib newFunctionWithName:@"fvs"];
    pd.fragmentFunction = pp ? pp->fn : [lib newFunctionWithName:@"ffs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    MTLColorWriteMask cw = 0;
    if (mask & 1) cw |= MTLColorWriteMaskRed;
    if (mask & 2) cw |= MTLColorWriteMaskGreen;
    if (mask & 4) cw |= MTLColorWriteMaskBlue;
    if (mask & 8) cw |= MTLColorWriteMaskAlpha;
    pd.colorAttachments[0].writeMask = cw;
    if (blend) {
      auto* c = pd.colorAttachments[0];
      c.blendingEnabled = YES;
      c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = blend_factor(sb);
      c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = blend_factor(db);
      c.rgbBlendOperation = c.alphaBlendOperation = blend_op(op);
    }
    if (vp && decl) {
      MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
      bool used[16] = {};
      for (auto& in : vp->tx.inputs) {
        const D3DVertexElement* m = nullptr;
        for (auto& e : decl->elems) if (e.stream < 16 && (e.usage == in.usage || (in.usage == 0 && e.usage == 9)) && e.usage_index == in.index) { m = &e; break; }
        if (static const bool sl = getenv("GTA_SHADER_LOG") != nullptr; sl) fprintf(stderr, "[shader] pso vs=%u input v%u usage=%u.%u -> %s (off %u type %u stream %u stride %u)\n", st.vs, in.reg, in.usage, in.index, m ? "matched" : "DEFAULT", m ? m->offset : 0, m ? m->type : 0, m ? m->stream : 0, m ? strides[m->stream] : 0);
        if (m) {
          vd.attributes[in.reg].format = mtl_vfmt(m->type); vd.attributes[in.reg].offset = m->offset; vd.attributes[in.reg].bufferIndex = 10 + m->stream;
          used[m->stream] = true;
        } else {
          vd.attributes[in.reg].format = MTLVertexFormatFloat4; vd.attributes[in.reg].offset = 0; vd.attributes[in.reg].bufferIndex = 26;
          vd.layouts[26].stride = 16; vd.layouts[26].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[26].stepRate = 0;
        }
      }
      if (vp->tx.inputs.empty()) { vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 26; vd.layouts[26].stride = 16; vd.layouts[26].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[26].stepRate = 0; }
      for (int s = 0; s < 16; s++) if (used[s]) { vd.layouts[10 + s].stride = std::max<uint32_t>(strides[s], 4); vd.layouts[10 + s].stepFunction = MTLVertexStepFunctionPerVertex; }
      pd.vertexDescriptor = vd;
    }
    NSError* err = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!p) fprintf(stderr, "[shader] pso failed (vs=%u ps=%u): %s\n", st.vs, st.ps, err.localizedDescription.UTF8String);
    spsos[key] = p;
    return p;
  }

  void fill_vcons(const D3DState& st, const ShaderTx& tx, HVCons& c, bool ff_pixel) {
    memcpy(c.cf, st.vs_const, sizeof c.cf); memcpy(c.ci, st.vs_const_i, sizeof c.ci); memcpy(c.cb, st.vs_const_b, sizeof c.cb);
    for (auto& d : tx.def_f) if (d.reg < 256) memcpy(&c.cf[d.reg * 4], d.v, 16);
    for (auto& d : tx.def_i) if (d.reg < 16) memcpy(&c.ci[d.reg * 4], d.v, 16);
    for (auto& d : tx.def_b) if (d.reg < 16) c.cb[d.reg] = d.v;
    uint32_t proj = 0;
    for (int s = 0; s < 4; s++) if (st.tss[s][24] & 256) proj |= 1u << s;
    c.misc[0] = proj; c.misc[1] = ff_pixel ? 1 : 0; c.misc[2] = c.misc[3] = 0;
    uint32_t fm = st.rs[28] ? (st.rs[35] ? st.rs[35] : st.rs[140]) : 0;
    c.fog[0] = bits_f(st.rs[36]); c.fog[1] = bits_f(st.rs[37]); c.fog[2] = bits_f(st.rs[38]); c.fog[3] = float(fm);
  }
  void fill_pcons(const D3DState& st, const ShaderTx& tx, HPCons& c) {
    memcpy(c.cf, st.ps_const, sizeof c.cf); memcpy(c.ci, st.ps_const_i, sizeof c.ci); memcpy(c.cb, st.ps_const_b, sizeof c.cb);
    for (auto& d : tx.def_f) if (d.reg < 224) memcpy(&c.cf[d.reg * 4], d.v, 16);
    for (auto& d : tx.def_i) if (d.reg < 16) memcpy(&c.ci[d.reg * 4], d.v, 16);
    for (auto& d : tx.def_b) if (d.reg < 16) c.cb[d.reg] = d.v;
    uint32_t fc = st.rs[34];
    c.fogcolor[0] = ((fc >> 16) & 255) / 255.f; c.fogcolor[1] = ((fc >> 8) & 255) / 255.f; c.fogcolor[2] = (fc & 255) / 255.f; c.fogcolor[3] = (fc >> 24) / 255.f;
    uint32_t fm = st.rs[28] ? (st.rs[35] ? st.rs[35] : st.rs[140]) : 0;
    c.params[0] = (st.rs[24] & 255) / 255.f; c.params[1] = st.rs[15] ? float(st.rs[25]) : 8.f; c.params[2] = fm ? 1.f : 0.f; c.params[3] = 0;
  }

  // Pixel shader constants, textures and samplers.
  void bind_ps(Runtime& rt, id<MTLRenderCommandEncoder> e, const D3DState& st, SProg* pp, bool /*vs path*/) {
    HPCons pc; fill_pcons(st, pp->tx, pc);
    [e setFragmentBytes:&pc length:sizeof pc atIndex:1];
    for (uint32_t s = 0; s < 16; s++) if (pp->tx.sampler_mask & (1u << s)) {
      id<MTLTexture> t = st.textures[s] ? get_texture(rt, st.textures[s]) : nil;
      [e setFragmentTexture:t ? t : white atIndex:s];
      [e setFragmentSamplerState:get_sampler(st, s) atIndex:s];
    }
    ec.have_fu = false;
    for (int s = 0; s < 4; s++) { ec.tex[s] = nil; ec.smp[s] = nil; }
  }

  id<MTLBuffer> raw_buffer(Runtime& rt, std::unordered_map<uint32_t, RawBuf>& m, uint32_t oid) {
    D3DObj& o = d3d_obj(oid);
    RawBuf& r = m[oid];
    if (r.buf && r.ver == o.version && r.size == o.size) { r.last_use = cb_seq; return r.buf; }
    if (r.buf && r.ver != o.version) o.churn++;
    if (!r.buf || r.size != o.size || r.last_use > done_cb.load()) r.buf = [dev newBufferWithLength:std::max<uint32_t>(o.size, 16) options:MTLResourceStorageModeShared];
    memcpy(r.buf.contents, rt.g.ptr(o.data), o.size);
    r.ver = o.version; r.size = o.size; r.last_use = cb_seq;
    return r.buf;
  }

  // Draws with a vertex shader: vertex attributes come straight from the guest streams through a Metal vertex descriptor.
  void draw_vs(Runtime& rt, const D3DState& st, const DrawCall& dc) {
    SProg* vp = get_prog(st.vs);
    SProg* pp = st.ps ? get_prog(st.ps) : nullptr;
    if (!vp || (st.ps && !pp)) { skipped_shader++; return; }
    if (!st.vdecl) { skipped_other++; return; }
    const D3DObj& decl = d3d_obj(st.vdecl);
    if (static const bool sl = getenv("GTA_SHADER_LOG") != nullptr; sl) {
      static std::map<uint32_t, int> seen;
      if (seen[st.vs]++ == 0) {
        fprintf(stderr, "[shader] vs draw vs=%u ps=%u decl:", st.vs, st.ps);
        for (auto& e : decl.elems) fprintf(stderr, " [s%u o%u t%u u%u.%u]", e.stream, e.offset, e.type, e.usage, e.usage_index);
        fprintf(stderr, "\n[shader]   tex0=%u tss0: colorop=%u arg1=%u arg2=%u alphaop=%u ; tss1 colorop=%u ; strides:", st.textures[0], st.tss[0][1], st.tss[0][2], st.tss[0][3], st.tss[0][4], st.tss[1][1]);
        for (int i = 0; i < 4; i++) fprintf(stderr, " %u", st.streams[i].stride);
        fprintf(stderr, "\n");
        fprintf(stderr, "[shader]   fog: enable=%u color=0x%08x table=%u vertex=%u start=%g end=%g density=%g | c17=%g %g %g %g | c0=%g %g %g %g\n", st.rs[28], st.rs[34], st.rs[35], st.rs[140], bits_f(st.rs[36]), bits_f(st.rs[37]), bits_f(st.rs[38]), st.vs_const[68], st.vs_const[69], st.vs_const[70], st.vs_const[71], st.vs_const[0], st.vs_const[1], st.vs_const[2], st.vs_const[3]);
        if (!dc.up_vertices && st.streams[0].vb) {
          D3DObj& vo = d3d_obj(st.streams[0].vb);
          fprintf(stderr, "[shader]   vb=%u size=%u version=%llu usage=0x%x pool=%u offset=%u base=%d min=%u nv=%u; first verts:", st.streams[0].vb, vo.size, (unsigned long long)vo.version, vo.usage, vo.pool, st.streams[0].offset, dc.base_vertex, dc.min_index, dc.num_verts);
          const uint8_t* vp = (const uint8_t*)rt.g.ptr(vo.data) + st.streams[0].offset + size_t(std::max<int64_t>(int64_t(dc.base_vertex) + dc.min_index, 0)) * st.streams[0].stride;
          for (int v = 0; v < 2; v++) { fprintf(stderr, "\n[shader]     v%d:", v); for (uint32_t q = 0; q < st.streams[0].stride; q += 4) fprintf(stderr, " %08x", *(const uint32_t*)(vp + v * st.streams[0].stride + q)); }
          fprintf(stderr, "\n");
        }
      }
    }
    uint32_t n = dc.prim_count, icount;
    MTLPrimitiveType mp = MTLPrimitiveTypeTriangle;
    switch (dc.prim_type) {
      case 1: mp = MTLPrimitiveTypePoint; icount = n; break;
      case 2: mp = MTLPrimitiveTypeLine; icount = n * 2; break;
      case 3: mp = MTLPrimitiveTypeLineStrip; icount = n + 1; break;
      case 4: icount = n * 3; break;
      case 5: mp = MTLPrimitiveTypeTriangleStrip; icount = n + 2; break;
      case 6: icount = n + 2; break;
      default: skipped_other++; return;
    }
    const bool fan = dc.prim_type == 6, strip = dc.prim_type == 3 || dc.prim_type == 5;
    const D3DObj* ib = (dc.indexed && !dc.up_indices) ? (st.index_buffer ? &d3d_obj(st.index_buffer) : nullptr) : nullptr;
    if (dc.indexed && !dc.up_indices && !ib) { skipped_other++; return; }
    const bool ib32 = dc.up_indices ? dc.up_index32 : (ib && ib->format == F_INDEX32);
    const uint32_t isz = ib32 ? 4 : 2;
    // streams the vertex shader reads
    uint32_t used = 0, strides[16] = {};
    for (auto& in : vp->tx.inputs)
      for (auto& el : decl.elems) if (el.stream < 16 && (el.usage == in.usage || (in.usage == 0 && el.usage == 9)) && el.usage_index == in.index) { used |= 1u << el.stream; break; }
    int64_t vmax = INT64_MAX;
    for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) {
      uint32_t stride, cnt;
      if (dc.up_vertices) { stride = dc.up_stride; cnt = stride ? dc.up_vertex_bytes / stride : 0; }
      else {
        auto& sb = st.streams[s];
        if (!sb.vb) { skipped_other++; return; }
        D3DObj& vb = d3d_obj(sb.vb); stride = sb.stride; cnt = stride && vb.size > sb.offset ? (vb.size - sb.offset) / stride : 0;
      }
      if (!stride) { skipped_other++; return; }
      strides[s] = stride; vmax = std::min<int64_t>(vmax, int64_t(cnt) - 1);
    }
    if (!used) { skipped_other++; return; }
    auto src_index = [&](uint32_t i) -> uint32_t {
      uint32_t k = dc.up_indices ? i : dc.start_index + i;
      if (dc.up_indices) return ib32 ? ((const uint32_t*)dc.up_indices)[k] : ((const uint16_t*)dc.up_indices)[k];
      return ib32 ? ((const uint32_t*)rt.g.ptr(ib->data))[k] : ((const uint16_t*)rt.g.ptr(ib->data))[k];
    };
    if (ib && uint64_t(dc.start_index + icount) * isz > ib->size) { skipped_other++; why[5]++; return; }
    // referenced vertex range (absolute, base vertex included)
    int64_t lo = 0, hi = 0;
    if (dc.indexed) {
      if (dc.num_verts > 0 && int64_t(dc.base_vertex) + dc.min_index >= 0) { lo = int64_t(dc.base_vertex) + dc.min_index; hi = std::min<int64_t>(lo + dc.num_verts - 1, vmax); }
      else { int64_t l0 = INT64_MAX, h0 = -1; for (uint32_t i = 0; i < icount; i++) { int64_t v = int64_t(dc.base_vertex) + src_index(i); l0 = std::min(l0, v); h0 = std::max(h0, v); } lo = l0; hi = std::min(h0, vmax); }
    } else { lo = dc.base_vertex; hi = std::min<int64_t>(lo + icount - 1, vmax); }
    if (lo < 0 || lo > hi) { skipped_other++; why[5]++; return; }

    @autoreleasepool {
      ensure_cb();
      // vertex buffers: cached copies of static buffers, ring copies of dynamic ones and user-pointer data
      id<MTLBuffer> vbs[16] = {}; size_t voffs[16] = {};
      bool ranged = false;   // vertex data in the ring starts at vertex `lo`
      for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) {
        if (dc.up_vertices) { id<MTLBuffer> b; size_t o; uint8_t* p = ring_alloc(dc.up_vertex_bytes, &b, &o); memcpy(p, dc.up_vertices, dc.up_vertex_bytes); vbs[s] = b; voffs[s] = o; continue; }
        auto& sb = st.streams[s]; D3DObj& vb = d3d_obj(sb.vb);
        if (vb.dyn_locks || vb.churn >= 8) {
          size_t bytes = size_t(hi - lo + 1) * sb.stride; id<MTLBuffer> b; size_t o;
          uint8_t* p = ring_alloc(bytes, &b, &o);
          memcpy(p, (const uint8_t*)rt.g.ptr(vb.data) + sb.offset + size_t(lo) * sb.stride, bytes);
          vbs[s] = b; voffs[s] = o; ranged = true;
        } else { vbs[s] = raw_buffer(rt, rawvb, sb.vb); voffs[s] = sb.offset; }
      }
      if (ranged) for (uint32_t s = 0; s < 16; s++) if ((used & (1u << s)) && !dc.up_vertices && !(d3d_obj(st.streams[s].vb).dyn_locks || d3d_obj(st.streams[s].vb).churn >= 8)) {
        voffs[s] += size_t(lo) * strides[s]; }   // mixed static/dynamic streams: every stream starts at `lo`
      if (ranged || dc.up_vertices) {}
      // Index data.
      id<MTLBuffer> ibuf = nil; size_t ioff = 0; bool idx32 = ib32, indexed_draw = false; uint32_t draw_count = icount; int32_t base_vtx = int32_t(dc.base_vertex);
      bool uptr = dc.up_vertices != nullptr;
      int64_t rebase = (ranged || uptr) ? (uptr ? 0 : lo) : 0;   // UP vertex data starts at vertex 0 of the user buffer
      if (ranged) { for (uint32_t s = 0; s < 16; s++) if ((used & (1u << s)) && (d3d_obj(st.streams[s].vb).dyn_locks || d3d_obj(st.streams[s].vb).churn >= 8)) {} }
      if (fan || (strip && dc.indexed)) {
        bool restart = false;
        if (strip && dc.indexed) for (uint32_t i = 0; i < icount; i++) if (src_index(i) == (ib32 ? 0xffffffffu : 0xffffu)) { restart = true; break; }
        if (fan || restart) {   // expand to an index list (Metal restarts strips at 0xffff; fans do not exist)
          uint32_t cnt = fan ? n * 3 : (n + 0) * 3;
          bool wide = true;
          uint8_t* ip = ring_alloc(size_t(cnt) * 4, &ibuf, &ioff); uint32_t* o = (uint32_t*)ip;
          auto ix = [&](uint32_t i) -> uint32_t { return uint32_t(int64_t(dc.indexed ? src_index(i) : i) + (dc.indexed ? 0 : 0)); };
          for (uint32_t i = 0; i < n; i++) {
            uint32_t a, b, c;
            if (fan) { a = ix(0); b = ix(i + 1); c = ix(i + 2); }
            else if (i & 1) { a = ix(i + 1); b = ix(i); c = ix(i + 2); } else { a = ix(i); b = ix(i + 1); c = ix(i + 2); }
            o[i * 3] = a; o[i * 3 + 1] = b; o[i * 3 + 2] = c;
          }
          if (dc.indexed) { for (uint32_t i = 0; i < cnt; i++) o[i] = uint32_t(int64_t(o[i]) + dc.base_vertex - rebase) ; base_vtx = 0; }
          else { for (uint32_t i = 0; i < cnt; i++) o[i] = uint32_t(int64_t(o[i]) + dc.base_vertex - rebase); base_vtx = 0; }
          mp = MTLPrimitiveTypeTriangle; draw_count = cnt; idx32 = wide; indexed_draw = true; ioff += 0;
        }
      }
      if (!indexed_draw && dc.indexed) {
        indexed_draw = true;
        bool dyn = dc.up_indices || ib->dyn_locks || ib->churn >= 8;
        if (dyn) {
          size_t bytes = size_t(icount) * isz;
          const uint8_t* isrc = dc.up_indices ? dc.up_indices : (const uint8_t*)rt.g.ptr(ib->data) + size_t(dc.start_index) * isz;
          memcpy(ring_alloc(bytes, &ibuf, &ioff), isrc, bytes);
        } else {
          RawBuf& r = rawib[st.index_buffer];
          if (!r.buf || r.ver != ib->version || r.size != ib->size) {
            if (r.buf && r.ver != ib->version) d3d_obj(st.index_buffer).churn++;
            if (!r.buf || r.size != ib->size || r.last_use > done_cb.load()) r.buf = [dev newBufferWithLength:std::max<uint32_t>(ib->size, 16) options:MTLResourceStorageModeShared];
            memcpy(r.buf.contents, rt.g.ptr(ib->data), ib->size);
            r.ver = ib->version; r.size = ib->size;
          }
          r.last_use = cb_seq; ibuf = r.buf; ioff = size_t(dc.start_index) * isz;
        }
        base_vtx = int32_t(int64_t(dc.base_vertex) - rebase);
      }
      uint32_t vstart = (!dc.indexed ? uint32_t(int64_t(dc.base_vertex) - rebase) : 0);
      if (fan && !dc.indexed) {}
      // encoder state
      id<MTLRenderCommandEncoder> e = pass();
      EncCache& C = ec;
      apply_state(e, st, false);
      uint32_t decl_id = st.vdecl;
      uint64_t key = spso_key(st, st.vs, st.ps, decl_id, strides);
      id<MTLRenderPipelineState> pso = get_spso(st, key, vp, pp, &decl, strides);
      if (!pso) { skipped_shader++; return; }
      key |= 1ull << 63;
      if (key != C.pso_key || !C.pso) { C.pso = pso; C.pso_key = key; [e setRenderPipelineState:pso]; }
      HVCons vc; fill_vcons(st, vp->tx, vc, pp == nullptr);
      [e setVertexBytes:&vc length:sizeof vc atIndex:1];
      C.have_vu = false; C.vbuf = nil;
      for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) [e setVertexBuffer:vbs[s] offset:voffs[s] atIndex:10 + s];
      { static const float dflt[4] = {0, 0, 0, 1}; [e setVertexBytes:dflt length:16 atIndex:26]; }
      if (pp) bind_ps(rt, e, st, pp, true);
      else {
        id<MTLTexture> tex[4]; bool has[4];
        for (int s = 0; s < 4; s++) { tex[s] = (st.textures[s] && st.tss[s][1] != 1) ? get_texture(rt, st.textures[s]) : nil; has[s] = tex[s] != nil; }
        if (static const bool sl = getenv("GTA_SHADER_LOG") != nullptr; sl && st.textures[0]) { static int k = 0; if (k++ < 6) { D3DObj& to = d3d_obj(st.textures[0]); fprintf(stderr, "[shader] ff-pixel tex0=%u kind=%d fmt=0x%x %ux%u lv=%zu data=%u rt=%d -> %s\n", st.textures[0], int(to.kind), to.format, to.width, to.height, to.lv.size(), to.lv.empty() ? 0 : to.lv[0].data, int(to.is_rt), tex[0] ? "ok" : "NIL"); } }
        if (static const bool nt = getenv("GTA_SHADER_DEBUG_NOTEX") != nullptr; nt) for (int s = 0; s < 4; s++) has[s] = false;   // dev: show the vertex shader's colour output unmodulated
        HFU fu; fill_fu(st, has, fu);
        [e setFragmentBytes:&fu length:sizeof fu atIndex:1];
        C.have_fu = false;
        for (int s = 0; s < 4; s++) { [e setFragmentTexture:tex[s] ? tex[s] : white atIndex:s]; [e setFragmentSamplerState:get_sampler(st, s) atIndex:s]; C.tex[s] = nil; C.smp[s] = nil; }
      }
      if (indexed_draw) [e drawIndexedPrimitives:mp indexCount:draw_count indexType:idx32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:ioff instanceCount:1 baseVertex:base_vtx baseInstance:0];
      else [e drawPrimitives:mp vertexStart:vstart vertexCount:draw_count];
      drawn++; n_shader_draws++;
    }
  }
  uint64_t n_shader_draws = 0;

  void apply_state(id<MTLRenderCommandEncoder> e, const D3DState& st, bool transformed) {
    EncCache& C = ec;
    if (!C.valid) { C = EncCache(); C.valid = true; [e setFrontFacingWinding:MTLWindingClockwise]; }
    std::array<uint32_t, 16> dkey = dsskey(st);
    if (dkey != C.dss_key || !C.dss) { C.dss = get_dss(st); C.dss_key = dkey; [e setDepthStencilState:C.dss]; }
    if (st.rs[57] != C.stencil_ref || !C.have_misc) { C.stencil_ref = st.rs[57]; [e setStencilReferenceValue:C.stencil_ref]; }
    // XYZRHW coordinates are absolute in the render target: map them with the full viewport and clip with a scissor.
    MTLViewport vp = transformed ? MTLViewport{0, 0, double(w), double(h), 0, 1}
                                   : MTLViewport{st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3], st.viewport[4], st.viewport[5]};
    if (!C.have_misc || memcmp(&vp, &C.vp, sizeof vp)) { C.vp = vp; [e setViewport:vp]; }
    int32_t sx = 0, sy = 0, sw = w, sh = h;
    auto clampi = [](int32_t v, int32_t lo, int32_t hi) { return std::min(std::max(v, lo), hi); };
    if (st.rs[174]) { sx = clampi(st.scissor[0], 0, w); sy = clampi(st.scissor[1], 0, h); sw = clampi(st.scissor[2], sx, w) - sx; sh = clampi(st.scissor[3], sy, h) - sy; }
    else if (transformed) { sx = clampi(int32_t(st.viewport[0]), 0, w); sy = clampi(int32_t(st.viewport[1]), 0, h); sw = clampi(int32_t(st.viewport[0] + st.viewport[2]), sx, w) - sx; sh = clampi(int32_t(st.viewport[1] + st.viewport[3]), sy, h) - sy; }
    MTLScissorRect sc{NSUInteger(sx), NSUInteger(sy), NSUInteger(sw), NSUInteger(sh)};
    if (!C.have_misc || memcmp(&sc, &C.sc, sizeof sc)) { C.sc = sc; [e setScissorRect:sc]; }
    uint32_t cull = st.rs[22] == 2 ? 1 : st.rs[22] == 3 ? 2 : 0;
    if (!C.have_misc || cull != C.cull) { C.cull = cull; [e setCullMode:cull == 1 ? MTLCullModeFront : cull == 2 ? MTLCullModeBack : MTLCullModeNone]; }
    uint32_t fill = st.rs[8] == 2;
    if (!C.have_misc || fill != C.fill) { C.fill = fill; [e setTriangleFillMode:fill ? MTLTriangleFillModeLines : MTLTriangleFillModeFill]; }
    uint32_t bias_bits[2] = {st.rs[195], st.rs[175]};
    if (!C.have_misc || memcmp(bias_bits, C.bias, 8)) { memcpy(C.bias, bias_bits, 8); [e setDepthBias:bits_f(st.rs[195]) * 8388608.f slopeScale:bits_f(st.rs[175]) clamp:0]; }
    C.have_misc = true;
  }

  bool dbg_draws = getenv("GTA_DRAW_SUMMARY") != nullptr; std::map<uint32_t, uint64_t> dbg_cnt;   // debug
  void draw(Runtime& rt, const D3DState& st, const DrawCall& dc) override {
    if (!dc.prim_count) return;
    static const bool skip_rt = getenv("GTA_SKIP_RT") != nullptr;   // debug: ignore draws into off-screen render targets
    if (skip_rt && tgt_key(st.render_target) != 0) { skipped_rt++; return; }
    if (static const char* rtd = getenv("GTA_RT_STATS"); rtd && st.textures[0] && d3d_obj(st.textures[0]).is_rt && frames % 120 == 1 && tgt_key(st.render_target) == 0) {   // debug: how much of a sampled render-target texture is non-transparent
      static uint64_t lastf = 0; if (lastf != frames) { lastf = frames; @autoreleasepool {
        if (pend_clear_c || pend_clear_d) pass();
        end_pass();
        Tgt* sT = ensure_tgt(tgt_key(st.textures[0]));
        if (sT->color) { id<MTLTexture> t = sT->color; uint32_t w = uint32_t(t.width), h = uint32_t(t.height);
          id<MTLBuffer> buf = [dev newBufferWithLength:size_t(w) * h * 4 options:MTLResourceStorageModeShared]; ensure_cb();
          id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder]; [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:size_t(w) * h * 4]; [b endEncoding]; [cb commit]; [cb waitUntilCompleted]; cb = nil;
          const uint32_t* px = (const uint32_t*)buf.contents; uint64_t na = 0; for (size_t i = 0; i < size_t(w) * h; i++) if (px[i] >> 24) na++;
          fprintf(stderr, "[rtstats] frame %llu tex %u rt %ux%u nonzero-alpha px=%llu\n", (unsigned long long)frames, st.textures[0], w, h, (unsigned long long)na); } } } }
    if (static const char* mx = getenv("GTA_DRAW_MAX"); mx && tgt_key(st.render_target) == 0) { static uint64_t pf2 = ~0ull; static uint32_t cnt = 0; if (pf2 != frames) { pf2 = frames; cnt = 0; } uint32_t cap = strtoul(mx, nullptr, 10); static const auto t0 = std::chrono::steady_clock::now(); uint64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); if (const char* sch = getenv("GTA_DRAW_MAX_STEP_MS")) { uint64_t per = strtoull(sch, nullptr, 10); uint64_t k = ms / per; if (const char* st = getenv("GTA_DRAW_MAX_STEP")) cap += uint32_t(k) * strtoul(st, nullptr, 10); } if (++cnt > cap) return; }   // debug: only the first N back-buffer draws of each frame (N grows by GTA_DRAW_MAX_STEP every GTA_DRAW_MAX_STEP_MS)
    if (static const char* sk = getenv("GTA_DRAW_SKIP"); sk && tgt_key(st.render_target) == 0) { static uint64_t pf3 = ~0ull; static uint32_t cnt3 = 0; if (pf3 != frames) { pf3 = frames; cnt3 = 0; } if (++cnt3 == strtoul(sk, nullptr, 10)) return; }   // debug: skip only the Nth back-buffer draw of each frame
    if (static const char* kind = getenv("GTA_SKIP_KIND"); kind && tgt_key(st.render_target) == 0) {   // debug: skip a class of back-buffer draws (rtsprite = samples a render-target texture, fan144 = pre-transformed triangle fans)
      if (!strcmp(kind, "rtsprite") && st.textures[0] && d3d_obj(st.textures[0]).is_rt) return;
      if (!strcmp(kind, "fan144") && dc.prim_type == 6 && st.fvf == 144) return;
    }
    if (static const char* pr = getenv("GTA_DRAW_PROBE"); pr && tgt_key(st.render_target) == 0) {   // debug: non-black back-buffer pixels before each draw of the first frame >= N
      static uint64_t probe_frame = 0; static uint32_t k = 0; static bool done = false;
      if (!done && !probe_frame && frames >= strtoull(pr, nullptr, 10)) probe_frame = frames;
      if (probe_frame && frames == probe_frame && !done) {
        @autoreleasepool {
          if (pend_clear_c || pend_clear_d) pass();
          end_pass();
          Tgt* sT = ensure_tgt(0);
          if (sT->color) { id<MTLTexture> t = sT->color; uint32_t w = uint32_t(t.width), h = uint32_t(t.height);
            id<MTLBuffer> buf = [dev newBufferWithLength:size_t(w) * h * 4 options:MTLResourceStorageModeShared]; ensure_cb();
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder]; [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:size_t(w) * h * 4]; [b endEncoding]; [cb commit]; [cb waitUntilCompleted]; cb = nil;
            const uint32_t* px = (const uint32_t*)buf.contents; uint64_t nb = 0; for (size_t i = 0; i < size_t(w) * h; i += 7) if ((px[i] & 0xffffff) > 0x0a0a0a) nb++;
            fprintf(stderr, "[probe] before draw %u: nonblack(1/7 sample)=%llu | prim=%u n=%u fvf=%x vdecl=%u tex0=%u ab=%u src=%u dst=%u zen=%u zwr=%u\n", k, (unsigned long long)nb, dc.prim_type, dc.prim_count, st.fvf, st.vdecl, st.textures[0], st.rs[27], st.rs[19], st.rs[20], st.rs[7], st.rs[14]);
            fprintf(stderr, "[probe]   up=%d bytes=%u stride=%u indexed=%d nv=%u:", dc.up_vertices ? 1 : 0, dc.up_vertex_bytes, dc.up_stride, dc.indexed ? 1 : 0, dc.num_verts); if (dc.up_vertices) for (uint32_t q = 0; q < dc.up_vertex_bytes && q < 96; q += 4) fprintf(stderr, " %08x", *(const uint32_t*)(dc.up_vertices + q)); fprintf(stderr, "\n");
            if (!dc.up_vertices && st.streams[0].vb && st.vdecl) { D3DObj& vo = d3d_obj(st.streams[0].vb); D3DObj& dd = d3d_obj(st.vdecl); fprintf(stderr, "[probe]   vb stride=%u off=%u base=%d minidx=%u decl:", st.streams[0].stride, st.streams[0].offset, dc.base_vertex, dc.min_index); for (auto& e : dd.elems) fprintf(stderr, " [s%u o%u t%u u%u]", e.stream, e.offset, e.type, e.usage); fprintf(stderr, "\n[probe]   verts:"); const uint8_t* vp = rt.g.ptr(vo.data + st.streams[0].offset + uint32_t(dc.base_vertex + int(dc.min_index)) * st.streams[0].stride); for (uint32_t q = 0; q < st.streams[0].stride * 3 && q < 96; q += 4) { if (q % st.streams[0].stride == 0) fprintf(stderr, " |"); fprintf(stderr, " %08x", *(const uint32_t*)(vp + q)); } fprintf(stderr, "\n"); } } }
        k++;
      } else if (probe_frame && frames != probe_frame) done = true;
    }
    if (static const bool bq = getenv("GTA_BLACKQUAD_STACK") != nullptr; bq && dc.prim_type == 6 && !dc.up_vertices && st.streams[0].vb && st.vdecl && !st.rs[27] && tgt_key(st.render_target) == 0) {   // debug: who draws an opaque black full-screen fan
      D3DObj& vo = d3d_obj(st.streams[0].vb); const uint8_t* vp = rt.g.ptr(vo.data + st.streams[0].offset + uint32_t(dc.base_vertex + int(dc.min_index)) * st.streams[0].stride);
      uint32_t col = *(const uint32_t*)(vp + 16); float x0 = *(const float*)vp;
      static int shown = 0;
      if (col == 0xff000000u && x0 <= 0 && shown < 3) { shown++; uint32_t esp = rt.cpu().esp(); fprintf(stderr, "[blackquad] frame %llu stack code words:", (unsigned long long)frames); for (int i = 0; i < 200; i++) { uint32_t v = rt.g.at<uint32_t>(esp + 4 * i); if (v >= 0x401000 && v < 0x857000) fprintf(stderr, " %x", v); } fprintf(stderr, "\n"); }
    }
    if (dbg_draws && frames % 120 == 1 && st.rs[7] && tgt_key(st.render_target) == 0) { static uint64_t pf = 0; static int pn = 0; if (pf != frames) { pf = frames; pn = 0; } if (pn++ < 2) {   // debug: state of the first depth-tested draws of the sampled frame
        fprintf(stderr, "[3d] prim=%u n=%u vdecl=%u zfunc=%u zwrite=%u cull=%u alpharef=%u atest=%u fog=%u light=%u vs=%u ps=%u vp=%g,%g,%g,%g,%g,%g\n", dc.prim_type, dc.prim_count, st.vdecl, st.rs[23], st.rs[14], st.rs[22], st.rs[24], st.rs[15], st.rs[28], st.rs[137], st.vs, st.ps, st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3], st.viewport[4], st.viewport[5]);
        auto pm = [&](const char* nm, const float* m) { fprintf(stderr, "[3d]   %s:", nm); for (int i = 0; i < 16; i++) fprintf(stderr, " %g", m[i]); fprintf(stderr, "\n"); }; pm("world", st.world[0]); pm("view", st.view); pm("proj", st.proj); } }
    if (dbg_draws) { dbg_cnt[tgt_key(st.render_target)]++; if (frames % 120 == 1 && tgt_key(st.render_target) == 0) fprintf(stderr, "[draw] prim=%u n=%u fvf=%x vdecl=%u tex0=%u ab=%u src=%u dst=%u zen=%u vp=%g,%g,%g,%g tss0=%u,%u,%u,%u\n", dc.prim_type, dc.prim_count, st.fvf, st.vdecl, st.textures[0], st.rs[27], st.rs[19], st.rs[20], st.rs[7], st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3], st.tss[0][1], st.tss[0][2], st.tss[0][3], st.tss[0][4]); }
    set_target(st.render_target);
    if (st.vs) { draw_vs(rt, st, dc); return; }
    Layout l = st.vdecl ? layout_from_decl(d3d_obj(st.vdecl)) : layout_from_fvf(st.fvf);
    if (!l.ok) {
      skipped_other++;
      if (why[0]++ < 6) {
        fprintf(stderr, "[metal] no-layout draw: prim=%u n=%u fvf=0x%x vdecl=%u vs=%u ps=%u indexed=%d stream0=%u stride=%u elems:", dc.prim_type, dc.prim_count, st.fvf, st.vdecl, st.vs, st.ps, dc.indexed, st.streams[0].vb, st.streams[0].stride);
        if (st.vdecl) for (auto& e : d3d_obj(st.vdecl).elems) fprintf(stderr, " [s%u o%u t%u u%u.%u]", e.stream, e.offset, e.type, e.usage, e.usage_index);
        fprintf(stderr, "\n");
      }
      return;
    }
    if (static const bool sl = getenv("GTA_SHADER_LOG") != nullptr; sl && (st.vs || st.ps)) { static std::map<std::pair<uint32_t,uint32_t>, uint64_t> combo; if (combo[{st.vs, st.ps}]++ == 0) fprintf(stderr, "[shader] first draw vs=%u ps=%u target=%u fvf=0x%x vdecl=%u\n", st.vs, st.ps, tgt_key(st.render_target), st.fvf, st.vdecl); }
    // vertex sources: one per stream used by the layout (UP draws only have stream 0)
    const uint8_t* vsrc[16] = {}; uint32_t vstr[16] = {}, vcnt[16] = {};
    uint32_t used = 0;
    for (const Elem* e : {&l.pos, &l.nrm, &l.col, &l.spec, &l.uv[0], &l.uv[1], &l.uv[2], &l.uv[3]}) if (e->type != 255) used |= 1u << e->stream;
    for (uint32_t s = 0; s < 16; s++) {
      if (!(used & (1u << s))) continue;
      if (dc.up_vertices) { vsrc[s] = dc.up_vertices; vstr[s] = dc.up_stride; vcnt[s] = dc.up_vertex_bytes / (dc.up_stride ? dc.up_stride : 1); }
      else {
        auto& sb = st.streams[s];
        if (!sb.vb) { skipped_other++; why[1]++; return; }
        D3DObj& vb = d3d_obj(sb.vb);
        vsrc[s] = (const uint8_t*)rt.g.ptr(vb.data) + sb.offset; vstr[s] = sb.stride; vcnt[s] = (vb.size - sb.offset) / (sb.stride ? sb.stride : 1);
      }
      if (!vstr[s]) { skipped_other++; why[2]++; return; }
    }
    if (dc.indexed && !dc.up_indices && !st.index_buffer) { skipped_other++; why[3]++; return; }
    uint32_t n = dc.prim_count;
    MTLPrimitiveType mp = MTLPrimitiveTypeTriangle;
    uint32_t icount = 0;                       // vertices (non-indexed) or indices (indexed) the primitive consumes
    switch (dc.prim_type) {
      case 1: mp = MTLPrimitiveTypePoint; icount = n; break;
      case 2: mp = MTLPrimitiveTypeLine; icount = n * 2; break;
      case 3: mp = MTLPrimitiveTypeLineStrip; icount = n + 1; break;
      case 4: icount = n * 3; break;
      case 5: mp = MTLPrimitiveTypeTriangleStrip; icount = n + 2; break;
      case 6: icount = n + 2; break;           // fan: expanded to a list below
      default: skipped_other++; why[4]++; return;
    }
    const bool fan = dc.prim_type == 6, strip = dc.prim_type == 3 || dc.prim_type == 5;
    const D3DObj* ib = (dc.indexed && !dc.up_indices) ? &d3d_obj(st.index_buffer) : nullptr;
    const bool ib32 = dc.up_indices ? dc.up_index32 : (ib && ib->format == F_INDEX32);

    id<MTLBuffer> vbuf = nil, ibuf = nil; size_t voff = 0, ioff = 0;
    bool indexed_draw = false, idx32 = ib32; uint32_t draw_count = icount; int32_t base_vtx = 0;

    // Static path: vertex buffers are converted once into a cached HVtx array and updated per locked range; the guest index buffer is mirrored
    // the same way and drawn from directly.
    bool stat = !dc.up_vertices && !fan && dc.base_vertex >= 0;
    if (!stat) sf[0]++;
    if (stat) {
      for (uint32_t s = 0; s < 16 && stat; s++) if (used & (1u << s)) { D3DObj& vb = d3d_obj(st.streams[s].vb); if (vb.dyn_locks || vb.churn >= 8) { stat = false; sf[1]++; } }
      if (ib && (ib->dyn_locks || ib->churn >= 8)) { stat = false; sf[2]++; }
    }
    if (stat) {
      uint64_t key = layout_hash(l);
      uint32_t nv = 0, vbs[4] = {}, soff[4] = {}, sstr[4] = {}, count = ~0u;
      for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) {
        if (nv >= 4) { stat = false; sf[3]++; break; }
        soff[nv] = st.streams[s].offset; sstr[nv] = st.streams[s].stride; vbs[nv++] = st.streams[s].vb;
        key = (key ^ (st.streams[s].vb | uint64_t(s) << 24)) * 1099511628211ull; key = (key ^ (st.streams[s].offset | uint64_t(st.streams[s].stride) << 32)) * 1099511628211ull;
        count = std::min(count, vcnt[s]);
      }
      if (stat) {
        auto& list = vcache[vbs[0]];
        VEntry* ent = nullptr;
        for (auto& e2 : list) if (e2.key == key) { ent = &e2; break; }
        uint32_t lo = 0, hi = 0; bool full = !ent;
        if (!full && ent->count != count) full = true;
        if (!full) {   // which vertices were rewritten since this entry last synced? (union hull of the logged lock ranges)
          lo = ~0u;
          for (uint32_t i = 0; i < nv && !full; i++) {
            D3DObj& vb = d3d_obj(vbs[i]);
            if (ent->ver[i] == vb.version) continue;
            if (ent->ver[i] < vb.log_floor) { full = true; break; }
            for (auto& r : vb.lock_log) {
              if (r.ver <= ent->ver[i]) continue;
              uint32_t b0 = std::max(r.lo, soff[i]), b1 = std::min<uint32_t>(r.hi, vb.size);
              if (b1 <= b0) continue;
              lo = std::min(lo, (b0 - soff[i]) / sstr[i]); hi = std::max(hi, (b1 - soff[i] + sstr[i] - 1) / sstr[i]);
            }
          }
          if (!full) { if (lo == ~0u) lo = hi = 0; else { hi = std::min(hi, count); if (hi - lo > count / 2 && count > 64) full = true; } }
        }
        if (full) { lo = 0; hi = count; n_full++; for (uint32_t i = 0; i < nv; i++) if (ent && ent->ver[i] != d3d_obj(vbs[i]).version) d3d_obj(vbs[i]).churn++; }
        if (hi > lo) {
          if (!ent) { list.emplace_back(); ent = &list.back(); ent->key = key; }
          if (!ent->buf || ent->count != count || ent->last_use > done_cb.load()) {   // new, resized, or possibly still in flight: write into a fresh buffer
            id<MTLBuffer> nb = [dev newBufferWithLength:size_t(count) * sizeof(HVtx) options:MTLResourceStorageModeShared];
            if (ent->buf && ent->count == count) { memcpy(nb.contents, ent->buf.contents, size_t(count) * sizeof(HVtx)); n_cow++; }
            else if (hi - lo < count) { lo = 0; hi = count; }   // a fresh buffer must be filled completely
            ent->buf = nb;
          }
          convert_vertices(l, vsrc, vstr, lo, hi - lo, (HVtx*)ent->buf.contents + lo);
          if (!full) n_part++;
        }
        ent->n = nv; ent->count = count;
        for (uint32_t i = 0; i < nv; i++) { ent->vb[i] = vbs[i]; ent->off[i] = soff[i]; ent->str[i] = sstr[i]; ent->ver[i] = d3d_obj(vbs[i]).version; }
        ent->last_use = cb_seq;
        bool ok;
        if (dc.indexed) ok = dc.num_verts > 0 && uint64_t(dc.base_vertex) + dc.min_index + dc.num_verts <= ent->count;
        else ok = uint64_t(dc.base_vertex) + icount <= ent->count;
        if (ok && ib) {
          IEntry& ie = icache[st.index_buffer];
          const uint8_t* ip = (const uint8_t*)rt.g.ptr(ib->data);
          const uint32_t isz = ib32 ? 4 : 2;
          if (!ie.buf || ie.ver != ib->version) {
            uint32_t ilo = 0, ihi = ib->size; bool ifull = !ie.buf || ie.ver < ib->log_floor;
            if (!ifull) {
              ilo = ~0u; ihi = 0;
              for (auto& r : ib->lock_log) if (r.ver > ie.ver) { ilo = std::min(ilo, r.lo & ~(isz - 1)); ihi = std::max(ihi, std::min<uint32_t>(r.hi, ib->size)); }
              if (ilo == ~0u) ilo = ihi = 0;
              if (ihi - ilo > ib->size / 2 && ib->size > 4096) { ifull = true; ilo = 0; ihi = ib->size; }
            }
            if (ifull) { n_full++; if (ie.buf) d3d_obj(st.index_buffer).churn++; }
            if (!ie.buf || ie.last_use > done_cb.load()) {
              id<MTLBuffer> nb = [dev newBufferWithLength:ib->size options:MTLResourceStorageModeShared];
              if (ie.buf && !ifull) { memcpy(nb.contents, ie.buf.contents, ib->size); n_cow++; }
              else { ilo = 0; ihi = ib->size; if (ie.buf) ie.restart = false; ie.restart = false; }
              ie.buf = nb;
            }
            if (ihi > ilo) {
              memcpy((uint8_t*)ie.buf.contents + ilo, ip + ilo, ihi - ilo);
              if (ib32) { for (uint32_t i = ilo / 4; i < ihi / 4; i++) if (((const uint32_t*)ip)[i] == 0xffffffffu) { ie.restart = true; break; } }
              else for (uint32_t i = ilo / 2; i < ihi / 2; i++) if (((const uint16_t*)ip)[i] == 0xffff) { ie.restart = true; break; }
            }
            ie.ver = ib->version;
          }
          ie.last_use = cb_seq;
          if ((strip && ie.restart) || uint64_t(dc.start_index + icount) * isz > ib->size) ok = false;
          else { ibuf = ie.buf; ioff = size_t(dc.start_index) * isz; }
        }
        if (ok) { vbuf = ent->buf; indexed_draw = dc.indexed; voff = dc.indexed ? size_t(dc.base_vertex) * sizeof(HVtx) : 0; }
        else { stat = false; sf[5]++; if (!dc.indexed) sf[6]++; }
      }
    }

    if (vbuf) n_static++;
    if (!vbuf) {
      n_dyn++; if (dc.up_vertices) n_dyn_up++;
      static const bool gfx_stats = getenv("GTA_GFX_STATS") != nullptr;
      if (gfx_stats && !dc.up_vertices) dyn_use[st.streams[l.pos.stream].vb]++;
      // Dynamic path: convert only the vertex range the draw references into the frame ring and draw indexed from rebased indices.
      auto src_index = [&](uint32_t i) -> uint32_t {
        if (!dc.indexed) return uint32_t(int64_t(dc.base_vertex) + i);
        uint32_t k = dc.up_indices ? i : dc.start_index + i;
        uint32_t v;
        if (dc.up_indices) v = ib32 ? ((const uint32_t*)dc.up_indices)[k] : ((const uint16_t*)dc.up_indices)[k];
        else v = ib32 ? ((const uint32_t*)rt.g.ptr(ib->data))[k] : ((const uint16_t*)rt.g.ptr(ib->data))[k];
        return uint32_t(int64_t(dc.base_vertex) + v);
      };
      if (ib && uint64_t(dc.start_index + icount) * (ib32 ? 4 : 2) > ib->size) { skipped_other++; why[5]++; return; }
      uint32_t lo, hi;
      int64_t vmax = INT64_MAX;
      for (uint32_t s = 0; s < 16; s++) if (used & (1u << s)) vmax = std::min<int64_t>(vmax, int64_t(vcnt[s]) - 1);
      bool hinted = dc.indexed && !fan && dc.num_verts > 0 && int64_t(dc.base_vertex) + dc.min_index >= 0;   // D3D tells us the referenced range
      if (hinted) {
        int64_t l0 = int64_t(dc.base_vertex) + dc.min_index, h0 = std::min<int64_t>(l0 + dc.num_verts - 1, vmax);
        if (l0 > h0) hinted = false; else { lo = uint32_t(l0); hi = uint32_t(h0); }
      }
      if (!hinted) {
        if (dc.indexed) {
          lo = ~0u; hi = 0;
          for (uint32_t i = 0; i < icount; i++) { uint32_t v = src_index(i); lo = std::min(lo, v); hi = std::max(hi, v); }
          if (dc.base_vertex < 0 && lo > 0x7fffffffu) { skipped_other++; why[5]++; return; }
        } else { lo = uint32_t(dc.base_vertex); hi = lo + icount - 1; }
        if (int64_t(hi) > vmax) { skipped_other++; why[5]++; return; }
      }
      uint32_t nvert = hi - lo + 1; n_dyn_verts += nvert;
      HVtx* outv = (HVtx*)ring_alloc(size_t(nvert) * sizeof(HVtx), &vbuf, &voff);
      convert_vertices(l, vsrc, vstr, lo, nvert, outv);
      if (dc.indexed && !fan) {   // indices are copied untouched; the base vertex shifts them onto the converted range
        indexed_draw = true;
        const uint8_t* isrc = dc.up_indices ? dc.up_indices : (const uint8_t*)rt.g.ptr(ib->data) + size_t(dc.start_index) * (ib32 ? 4 : 2);
        size_t bytes = size_t(icount) * (ib32 ? 4 : 2);
        memcpy(ring_alloc(bytes, &ibuf, &ioff), isrc, bytes);
        base_vtx = int32_t(int64_t(dc.base_vertex) - int64_t(lo));
      } else if (fan) {
        indexed_draw = true;
        bool wide = nvert > 65535;
        uint8_t* ip = ring_alloc(size_t(n) * 3 * (wide ? 4 : 2), &ibuf, &ioff);
        auto put = [&](uint32_t i, uint32_t v) { if (wide) ((uint32_t*)ip)[i] = v; else ((uint16_t*)ip)[i] = uint16_t(v); };
        for (uint32_t i = 0; i < n; i++) { put(i * 3, dc.indexed ? src_index(0) - lo : 0); put(i * 3 + 1, dc.indexed ? src_index(i + 1) - lo : i + 1); put(i * 3 + 2, dc.indexed ? src_index(i + 2) - lo : i + 2); }
        draw_count = n * 3; idx32 = wide;
      }
    }
    @autoreleasepool {
      ensure_cb();
      id<MTLTexture> tex[4];
      for (int s = 0; s < 4; s++) tex[s] = (st.textures[s] && st.tss[s][1] != 1) ? get_texture(rt, st.textures[s]) : nil;
      HVU vu; fill_vu(st, l, vu);
      bool has[4] = {tex[0] != nil, tex[1] != nil, tex[2] != nil, tex[3] != nil};
      HFU fu; fill_fu(st, has, fu);
      id<MTLRenderCommandEncoder> e = pass();
      id<MTLRenderPipelineState> want_pso = nil; uint64_t pkey = psokey(st);
      EncCache& C = ec;
      apply_state(e, st, l.transformed);
      if (st.ps) { SProg* pp = get_prog(st.ps); if (!pp) { skipped_shader++; return; } pkey = spso_key(st, 0, st.ps, 0, nullptr); want_pso = get_spso(st, pkey, nullptr, pp, nullptr, nullptr); pkey |= 1ull << 63; }
      if (pkey != C.pso_key || !C.pso) { C.pso = want_pso ? want_pso : get_pso(st); C.pso_key = pkey; [e setRenderPipelineState:C.pso]; }
      if (!C.have_vu || memcmp(&vu, &C.vu, sizeof vu)) { C.vu = vu; C.have_vu = true; [e setVertexBytes:&vu length:sizeof vu atIndex:1]; }
      if (vbuf == C.vbuf) [e setVertexBufferOffset:voff atIndex:0];
      else { C.vbuf = vbuf; [e setVertexBuffer:vbuf offset:voff atIndex:0]; }
      if (st.ps) { bind_ps(rt, e, st, get_prog(st.ps), false); C.have_fu = false; }
      else {
        if (!C.have_fu || memcmp(&fu, &C.fu, sizeof fu)) { C.fu = fu; C.have_fu = true; [e setFragmentBytes:&fu length:sizeof fu atIndex:1]; }
        for (int s = 0; s < 4; s++) {
          id<MTLTexture> t = tex[s] ? tex[s] : white;
          if (t != C.tex[s]) { C.tex[s] = t; [e setFragmentTexture:t atIndex:s]; }
          uint32_t skey = samplerkey(st, s);
          if (skey != C.smp_key[s] || !C.smp[s]) { C.smp[s] = get_sampler(st, s); C.smp_key[s] = skey; [e setFragmentSamplerState:C.smp[s] atIndex:s]; }
        }
      }
      if (indexed_draw) [e drawIndexedPrimitives:mp indexCount:draw_count indexType:idx32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:ioff instanceCount:1 baseVertex:base_vtx baseInstance:0];
      else [e drawPrimitives:mp vertexStart:dc.indexed ? 0 : (stat ? dc.base_vertex : 0) vertexCount:draw_count];
      drawn++;
    }
  }

  void present(Runtime&) override {
    @autoreleasepool {
      set_target(d3d_backbuffer_id());
      pass();  // flush any pending clear
      end_pass();
      static const bool skip_present = getenv("GTA_SKIP_PRESENT") != nullptr;   // bench: don't wait for drawables
      if (samp_enabled() && color) {
        if (!front) { MTLTextureDescriptor* fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:color.width height:color.height mipmapped:NO]; fd.usage = MTLTextureUsageShaderRead; fd.storageMode = MTLStorageModePrivate; front = [dev newTextureWithDescriptor:fd]; }
        ensure_cb();
        id<MTLBlitCommandEncoder> fb = [cb blitCommandEncoder];
        [fb copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(color.width, color.height, 1) toTexture:front destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [fb endEncoding];
        front_valid = true;
      }
      if (layer && cb && !skip_present) {
        uint32_t dw, dh; platform_drawable_size(&dw, &dh);
        if (layer.drawableSize.width != dw || layer.drawableSize.height != dh) layer.drawableSize = CGSizeMake(dw, dh);
        id<CAMetalDrawable> dr = [layer nextDrawable];
        if (dr) {
          MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
          rp.colorAttachments[0].texture = dr.texture;
          rp.colorAttachments[0].loadAction = MTLLoadActionClear;
          rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
          rp.colorAttachments[0].storeAction = MTLStoreActionStore;
          id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
          float sx = float(dw) / w, sy = float(dh) / h, s = std::min(sx, sy);
          float rw = w * s / dw, rh = h * s / dh;  // normalised size of the letterboxed image
          float rect[4] = {(1 - rw) / 2, (1 - rh) / 2, rw, rh};
          [e setRenderPipelineState:blit_pso];
          [e setVertexBytes:rect length:sizeof rect atIndex:0];
          static const float full_uv[4] = {0, 0, 1, 1};
          [e setVertexBytes:full_uv length:sizeof full_uv atIndex:1];
          [e setFragmentTexture:color atIndex:0];
          [e setFragmentSamplerState:blit_smp atIndex:0];
          [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
          [e endEncoding];
          [cb presentDrawable:dr];
        }
      }
      [cb commit];
      cb = nil;
      // SA-MP's join/connect screen draws only the UI (no world pass clears colour), so the cached chat texture would blend over the previous
      // frame and leave scrolled lines behind as ghosts. Treat the backbuffer as discarded after present there; singleplayer keeps its contents.
      if (static const bool samp = samp_enabled(); samp) { pend_clear_c = true; pend_color = MTLClearColorMake(0, 0, 0, 1); }
      if (dbg_draws && frames % 120 == 0) { fprintf(stderr, "[draws] frame %llu:", (unsigned long long)frames); for (auto& kv : dbg_cnt) fprintf(stderr, " tgt%u=%llu", kv.first, (unsigned long long)kv.second); fprintf(stderr, "\n"); dbg_cnt.clear(); }
      if (++frames % 300 == 0 && getenv("GTA_GFX_STATS")) {
        static double last_cpu = 0;   // main-thread CPU time (user+system) per frame since the last report: the real per-frame cost, excluding waits
        thread_basic_info_data_t ti; mach_msg_type_number_t tic = THREAD_BASIC_INFO_COUNT;
        if (thread_info(mach_thread_self(), THREAD_BASIC_INFO, (thread_info_t)&ti, &tic) == KERN_SUCCESS) {
          double cpu = ti.user_time.seconds + ti.user_time.microseconds * 1e-6 + ti.system_time.seconds + ti.system_time.microseconds * 1e-6;
          fprintf(stderr, "[metal-cpu] main-thread cpu %.2f ms/frame\n", (cpu - last_cpu) * 1000.0 / 300.0); last_cpu = cpu;
        }
        { std::vector<std::pair<uint64_t, uint32_t>> v; for (auto& kv : dyn_use) v.push_back({kv.second, kv.first}); std::sort(v.rbegin(), v.rend());
          for (size_t i = 0; i < v.size() && i < 5; i++) { D3DObj& o = d3d_obj(v[i].second); fprintf(stderr, "[metal-dynvb] id=%u draws=%llu size=%u usage=0x%x pool=%u fvf=0x%x dyn_locks=%u version=%llu\n", v[i].second, (unsigned long long)v[i].first, o.size, o.usage, o.pool, o.fvf, o.dyn_locks, (unsigned long long)o.version); } }
        fprintf(stderr, "[metal-upd] full=%llu part=%llu cow=%llu\n", (unsigned long long)n_full, (unsigned long long)n_part, (unsigned long long)n_cow);
        fprintf(stderr, "[metal-sf] pre=%llu vbchurn=%llu ibchurn=%llu nv4=%llu rebuilddyn=%llu bounds/ib=%llu nonidx=%llu\n", (unsigned long long)sf[0], (unsigned long long)sf[1], (unsigned long long)sf[2], (unsigned long long)sf[3], (unsigned long long)sf[4], (unsigned long long)sf[5], (unsigned long long)sf[6]);
        fprintf(stderr, "[metal-draws] static=%llu dyn=%llu (up=%llu) dyn_verts=%llu\n", (unsigned long long)n_static, (unsigned long long)n_dyn, (unsigned long long)n_dyn_up, (unsigned long long)n_dyn_verts);
        fprintf(stderr, "[metal] t=%.1fs frame %llu drawn=%llu skipped: rt=%llu shader=%llu other=%llu (nolayout=%llu novb=%llu nostride=%llu noib=%llu prim=%llu oob=%llu)\n", double(clock()) / CLOCKS_PER_SEC * 0 + double(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() % 100000000) / 1000.0, (unsigned long long)frames, (unsigned long long)drawn,
                (unsigned long long)skipped_rt, (unsigned long long)skipped_shader, (unsigned long long)skipped_other, (unsigned long long)why[0], (unsigned long long)why[1], (unsigned long long)why[2], (unsigned long long)why[3], (unsigned long long)why[4], (unsigned long long)why[5]);
      }
    }
  }

  id<MTLTexture> movie_tex = nil;
  void present_image(const uint8_t* rgba, uint32_t iw, uint32_t ih) override {
    if (!layer || !dev) return;
    @autoreleasepool {
      if (!movie_tex || movie_tex.width != iw || movie_tex.height != ih) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:iw height:ih mipmapped:NO];
        movie_tex = [dev newTextureWithDescriptor:d];
      }
      [movie_tex replaceRegion:MTLRegionMake2D(0, 0, iw, ih) mipmapLevel:0 withBytes:rgba bytesPerRow:iw * 4];
      uint32_t dw, dh; platform_drawable_size(&dw, &dh);
      if (layer.drawableSize.width != dw || layer.drawableSize.height != dh) layer.drawableSize = CGSizeMake(dw, dh);
      id<CAMetalDrawable> dr = [layer nextDrawable];
      if (!dr) return;
      id<MTLCommandBuffer> mcb = [queue commandBuffer];
      MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = dr.texture;
      rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> e = [mcb renderCommandEncoderWithDescriptor:rp];
      float s = std::min(float(dw) / iw, float(dh) / ih);
      float rw = iw * s / dw, rh = ih * s / dh;
      float rect[4] = {(1 - rw) / 2, (1 - rh) / 2, rw, rh};
      [e setRenderPipelineState:blit_pso];
      [e setVertexBytes:rect length:sizeof rect atIndex:0];
      static const float full_uv[4] = {0, 0, 1, 1};
      [e setVertexBytes:full_uv length:sizeof full_uv atIndex:1];
      [e setFragmentTexture:movie_tex atIndex:0];
      [e setFragmentSamplerState:blit_smp atIndex:0];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [e endEncoding];
      [mcb presentDrawable:dr];
      [mcb commit];
    }
  }

  void release_object(uint32_t id) override { textures.erase(id); vcache.erase(id); icache.erase(id); rawvb.erase(id); rawib.erase(id); sprogs.erase(id); }
};

void gfx_metal_install() { set_gfx(std::unique_ptr<Gfx>(new MetalGfx())); }

}  // namespace gta
