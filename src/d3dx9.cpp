// d3dx9_25 high-level emulation for the SA-MP client (docs/MULTIPLAYER.md): the math helpers, texture loading (stb_image) and the
// ID3DXFont / ID3DXSprite / ID3DXLine objects. Matrices are row-major D3DXMATRIX (m[row*4+col]), row-vector convention.
#include <stb_image.h>   // implementation lives in splash.cpp

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <unordered_map>
#include <vector>

#include "codepage.h"
#include "com.h"
#include "d3d9.h"
#include "textrender.h"
#include "win32.h"

namespace gta {

static float F(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static float* fp(Runtime& rt, uint32_t a) { return reinterpret_cast<float*>(rt.g.ptr(a)); }
static constexpr uint32_t D3DERR_INVALIDCALL_ = 0x8876086c, D3DXERR_INVALIDDATA_ = 0x88760b59;

// ---- matrices / vectors / quaternions ------------------------------------------------------------------------
static void mat_mul(float* o, const float* a, const float* b) {
  float t[16];
  for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
  memcpy(o, t, sizeof t);
}
static void mat_ident(float* m) { for (int i = 0; i < 16; i++) m[i] = (i % 5 == 0) ? 1.f : 0.f; }
static void cross3(float* o, const float* a, const float* b) { float t[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; memcpy(o, t, 12); }
static float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void norm3(float* o, const float* v) { float l = sqrtf(dot3(v, v)); if (l > 0) { o[0] = v[0] / l; o[1] = v[1] / l; o[2] = v[2] / l; } else o[0] = o[1] = o[2] = 0; }

API("d3dx9_25", D3DXMatrixMultiply, 3) { mat_mul(fp(rt, rt.arg(0)), fp(rt, rt.arg(1)), fp(rt, rt.arg(2))); return rt.arg(0); });
API("d3dx9_25", D3DXMatrixTranslation, 4) { float* m = fp(rt, rt.arg(0)); mat_ident(m); m[12] = F(rt.arg(1)); m[13] = F(rt.arg(2)); m[14] = F(rt.arg(3)); return rt.arg(0); });
API("d3dx9_25", D3DXMatrixScaling, 4) { float* m = fp(rt, rt.arg(0)); mat_ident(m); m[0] = F(rt.arg(1)); m[5] = F(rt.arg(2)); m[10] = F(rt.arg(3)); return rt.arg(0); });
API("d3dx9_25", D3DXMatrixRotationX, 2) { float* m = fp(rt, rt.arg(0)); float a = F(rt.arg(1)), c = cosf(a), s = sinf(a); mat_ident(m); m[5] = c; m[6] = s; m[9] = -s; m[10] = c; return rt.arg(0); });
API("d3dx9_25", D3DXMatrixRotationQuaternion, 2) {
  float* m = fp(rt, rt.arg(0)); const float* q = fp(rt, rt.arg(1)); float x = q[0], y = q[1], z = q[2], w = q[3];
  mat_ident(m);
  m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y + z * w); m[2] = 2 * (x * z - y * w);
  m[4] = 2 * (x * y - z * w); m[5] = 1 - 2 * (x * x + z * z); m[6] = 2 * (y * z + x * w);
  m[8] = 2 * (x * z + y * w); m[9] = 2 * (y * z - x * w); m[10] = 1 - 2 * (x * x + y * y);
  return rt.arg(0);
});
API("d3dx9_25", D3DXMatrixRotationYawPitchRoll, 4) {
  float yaw = F(rt.arg(1)), pitch = F(rt.arg(2)), roll = F(rt.arg(3));
  float rz[16], rx[16], ry[16];
  mat_ident(rz); rz[0] = cosf(roll); rz[1] = sinf(roll); rz[4] = -sinf(roll); rz[5] = cosf(roll);
  mat_ident(rx); rx[5] = cosf(pitch); rx[6] = sinf(pitch); rx[9] = -sinf(pitch); rx[10] = cosf(pitch);
  mat_ident(ry); ry[0] = cosf(yaw); ry[2] = -sinf(yaw); ry[8] = sinf(yaw); ry[10] = cosf(yaw);
  float* m = fp(rt, rt.arg(0)); mat_mul(m, rz, rx); mat_mul(m, m, ry);
  return rt.arg(0);
});
static uint32_t look_at(Runtime& rt, bool rh) {
  float* m = fp(rt, rt.arg(0)); const float *eye = fp(rt, rt.arg(1)), *at = fp(rt, rt.arg(2)), *up = fp(rt, rt.arg(3));
  float z[3], x[3], y[3], d[3];
  for (int i = 0; i < 3; i++) d[i] = rh ? eye[i] - at[i] : at[i] - eye[i];
  norm3(z, d); cross3(x, up, z); norm3(x, x); cross3(y, z, x);
  m[0] = x[0]; m[1] = y[0]; m[2] = z[0]; m[3] = 0;
  m[4] = x[1]; m[5] = y[1]; m[6] = z[1]; m[7] = 0;
  m[8] = x[2]; m[9] = y[2]; m[10] = z[2]; m[11] = 0;
  m[12] = -dot3(x, eye); m[13] = -dot3(y, eye); m[14] = -dot3(z, eye); m[15] = 1;
  return rt.arg(0);
}
API("d3dx9_25", D3DXMatrixLookAtLH, 4) { return look_at(rt, false); });
API("d3dx9_25", D3DXMatrixLookAtRH, 4) { return look_at(rt, true); });
API("d3dx9_25", D3DXMatrixPerspectiveFovLH, 5) {
  float* m = fp(rt, rt.arg(0)); float fovy = F(rt.arg(1)), asp = F(rt.arg(2)), zn = F(rt.arg(3)), zf = F(rt.arg(4));
  float ys = 1.f / tanf(fovy / 2), xs = ys / asp;
  memset(m, 0, 64); m[0] = xs; m[5] = ys; m[10] = zf / (zf - zn); m[11] = 1; m[14] = -zn * zf / (zf - zn);
  return rt.arg(0);
});
API("d3dx9_25", D3DXMatrixInverse, 3) {
  const float* a = fp(rt, rt.arg(2)); float inv[16];
  inv[0] = a[5]*a[10]*a[15] - a[5]*a[11]*a[14] - a[9]*a[6]*a[15] + a[9]*a[7]*a[14] + a[13]*a[6]*a[11] - a[13]*a[7]*a[10];
  inv[4] = -a[4]*a[10]*a[15] + a[4]*a[11]*a[14] + a[8]*a[6]*a[15] - a[8]*a[7]*a[14] - a[12]*a[6]*a[11] + a[12]*a[7]*a[10];
  inv[8] = a[4]*a[9]*a[15] - a[4]*a[11]*a[13] - a[8]*a[5]*a[15] + a[8]*a[7]*a[13] + a[12]*a[5]*a[11] - a[12]*a[7]*a[9];
  inv[12] = -a[4]*a[9]*a[14] + a[4]*a[10]*a[13] + a[8]*a[5]*a[14] - a[8]*a[6]*a[13] - a[12]*a[5]*a[10] + a[12]*a[6]*a[9];
  inv[1] = -a[1]*a[10]*a[15] + a[1]*a[11]*a[14] + a[9]*a[2]*a[15] - a[9]*a[3]*a[14] - a[13]*a[2]*a[11] + a[13]*a[3]*a[10];
  inv[5] = a[0]*a[10]*a[15] - a[0]*a[11]*a[14] - a[8]*a[2]*a[15] + a[8]*a[3]*a[14] + a[12]*a[2]*a[11] - a[12]*a[3]*a[10];
  inv[9] = -a[0]*a[9]*a[15] + a[0]*a[11]*a[13] + a[8]*a[1]*a[15] - a[8]*a[3]*a[13] - a[12]*a[1]*a[11] + a[12]*a[3]*a[9];
  inv[13] = a[0]*a[9]*a[14] - a[0]*a[10]*a[13] - a[8]*a[1]*a[14] + a[8]*a[2]*a[13] + a[12]*a[1]*a[10] - a[12]*a[2]*a[9];
  inv[2] = a[1]*a[6]*a[15] - a[1]*a[7]*a[14] - a[5]*a[2]*a[15] + a[5]*a[3]*a[14] + a[13]*a[2]*a[7] - a[13]*a[3]*a[6];
  inv[6] = -a[0]*a[6]*a[15] + a[0]*a[7]*a[14] + a[4]*a[2]*a[15] - a[4]*a[3]*a[14] - a[12]*a[2]*a[7] + a[12]*a[3]*a[6];
  inv[10] = a[0]*a[5]*a[15] - a[0]*a[7]*a[13] - a[4]*a[1]*a[15] + a[4]*a[3]*a[13] + a[12]*a[1]*a[7] - a[12]*a[3]*a[5];
  inv[14] = -a[0]*a[5]*a[14] + a[0]*a[6]*a[13] + a[4]*a[1]*a[14] - a[4]*a[2]*a[13] - a[12]*a[1]*a[6] + a[12]*a[2]*a[5];
  inv[3] = -a[1]*a[6]*a[11] + a[1]*a[7]*a[10] + a[5]*a[2]*a[11] - a[5]*a[3]*a[10] - a[9]*a[2]*a[7] + a[9]*a[3]*a[6];
  inv[7] = a[0]*a[6]*a[11] - a[0]*a[7]*a[10] - a[4]*a[2]*a[11] + a[4]*a[3]*a[10] + a[8]*a[2]*a[7] - a[8]*a[3]*a[6];
  inv[11] = -a[0]*a[5]*a[11] + a[0]*a[7]*a[9] + a[4]*a[1]*a[11] - a[4]*a[3]*a[9] - a[8]*a[1]*a[7] + a[8]*a[3]*a[5];
  inv[15] = a[0]*a[5]*a[10] - a[0]*a[6]*a[9] - a[4]*a[1]*a[10] + a[4]*a[2]*a[9] + a[8]*a[1]*a[6] - a[8]*a[2]*a[5];
  float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
  if (rt.arg(1)) fp(rt, rt.arg(1))[0] = det;
  if (det == 0.f) return 0;
  float* o = fp(rt, rt.arg(0));
  for (int i = 0; i < 16; i++) o[i] = inv[i] / det;
  return rt.arg(0);
});
API("d3dx9_25", D3DXVec3Normalize, 2) { norm3(fp(rt, rt.arg(0)), fp(rt, rt.arg(1))); return rt.arg(0); });
static void transform3(const float* v, const float* m, float* o4) {
  for (int c = 0; c < 4; c++) o4[c] = v[0] * m[c] + v[1] * m[4 + c] + v[2] * m[8 + c] + m[12 + c];
}
API("d3dx9_25", D3DXVec3TransformCoord, 3) {
  float t[4]; transform3(fp(rt, rt.arg(1)), fp(rt, rt.arg(2)), t); float* o = fp(rt, rt.arg(0));
  float w = t[3] != 0 ? t[3] : 1.f; o[0] = t[0] / w; o[1] = t[1] / w; o[2] = t[2] / w; return rt.arg(0);
});
API("d3dx9_25", D3DXVec3TransformNormal, 3) {
  const float* v = fp(rt, rt.arg(1)); const float* m = fp(rt, rt.arg(2)); float t[3];
  for (int c = 0; c < 3; c++) t[c] = v[0] * m[c] + v[1] * m[4 + c] + v[2] * m[8 + c];
  memcpy(fp(rt, rt.arg(0)), t, 12); return rt.arg(0);
});
API("d3dx9_25", D3DXVec3Project, 6) {
  float m[16]; mat_ident(m);
  if (rt.arg(5)) mat_mul(m, m, fp(rt, rt.arg(5)));   // world
  if (rt.arg(4)) mat_mul(m, m, fp(rt, rt.arg(4)));   // view
  if (rt.arg(3)) mat_mul(m, m, fp(rt, rt.arg(3)));   // projection
  float t[4]; transform3(fp(rt, rt.arg(1)), m, t); float w = t[3] != 0 ? t[3] : 1.f;
  float x = t[0] / w, y = t[1] / w, z = t[2] / w;
  if (rt.arg(2)) {
    uint32_t* vp = reinterpret_cast<uint32_t*>(rt.g.ptr(rt.arg(2))); float minz = F(vp[4]), maxz = F(vp[5]);
    x = vp[0] + (1 + x) * vp[2] / 2; y = vp[1] + (1 - y) * vp[3] / 2; z = minz + z * (maxz - minz);
  }
  float* o = fp(rt, rt.arg(0)); o[0] = x; o[1] = y; o[2] = z; return rt.arg(0);
});
API("d3dx9_25", D3DXQuaternionNormalize, 2) {
  const float* q = fp(rt, rt.arg(1)); float l = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]); float* o = fp(rt, rt.arg(0));
  float t[4]; for (int i = 0; i < 4; i++) t[i] = l > 0 ? q[i] / l : 0; memcpy(o, t, 16); return rt.arg(0);
});
API("d3dx9_25", D3DXQuaternionMultiply, 3) {
  const float *a = fp(rt, rt.arg(1)), *b = fp(rt, rt.arg(2)); float t[4];
  t[0] = b[3]*a[0] + b[0]*a[3] + b[1]*a[2] - b[2]*a[1];
  t[1] = b[3]*a[1] - b[0]*a[2] + b[1]*a[3] + b[2]*a[0];
  t[2] = b[3]*a[2] + b[0]*a[1] - b[1]*a[0] + b[2]*a[3];
  t[3] = b[3]*a[3] - b[0]*a[0] - b[1]*a[1] - b[2]*a[2];
  memcpy(fp(rt, rt.arg(0)), t, 16); return rt.arg(0);
});
API("d3dx9_25", D3DXQuaternionSlerp, 4) {
  const float* a = fp(rt, rt.arg(1)); const float* b0 = fp(rt, rt.arg(2)); float t = F(rt.arg(3)), b[4], r[4];
  float dot = a[0]*b0[0] + a[1]*b0[1] + a[2]*b0[2] + a[3]*b0[3], sign = dot < 0 ? -1.f : 1.f;
  for (int i = 0; i < 4; i++) b[i] = b0[i] * sign;
  dot *= sign;
  float k0, k1;
  if (dot > 0.9995f) { k0 = 1 - t; k1 = t; }
  else { float th = acosf(dot), s = sinf(th); k0 = sinf((1 - t) * th) / s; k1 = sinf(t * th) / s; }
  for (int i = 0; i < 4; i++) r[i] = a[i] * k0 + b[i] * k1;
  memcpy(fp(rt, rt.arg(0)), r, 16); return rt.arg(0);
});
API("d3dx9_25", D3DXQuaternionRotationMatrix, 2) {
  const float* m = fp(rt, rt.arg(1)); float q[4], tr = m[0] + m[5] + m[10], s;
  if (tr > 0) { s = sqrtf(tr + 1); q[3] = s / 2; s = 0.5f / s; q[0] = (m[6] - m[9]) * s; q[1] = (m[8] - m[2]) * s; q[2] = (m[1] - m[4]) * s; }
  else if (m[0] >= m[5] && m[0] >= m[10]) { s = sqrtf(1 + m[0] - m[5] - m[10]); q[0] = s / 2; s = 0.5f / s; q[1] = (m[1] + m[4]) * s; q[2] = (m[2] + m[8]) * s; q[3] = (m[6] - m[9]) * s; }
  else if (m[5] >= m[10]) { s = sqrtf(1 + m[5] - m[0] - m[10]); q[1] = s / 2; s = 0.5f / s; q[0] = (m[1] + m[4]) * s; q[2] = (m[6] + m[9]) * s; q[3] = (m[8] - m[2]) * s; }
  else { s = sqrtf(1 + m[10] - m[0] - m[5]); q[2] = s / 2; s = 0.5f / s; q[0] = (m[2] + m[8]) * s; q[1] = (m[6] + m[9]) * s; q[3] = (m[1] - m[4]) * s; }
  memcpy(fp(rt, rt.arg(0)), q, 16); return rt.arg(0);
});
API("d3dx9_25", D3DXCheckVersion, 2) { return 1; });
API("d3dx9_25", D3DXGetDeclLength, 1) {
  uint32_t p = rt.arg(0), n = 0;
  while (rt.g.at<uint16_t>(p + 8 * n) != 0xff && n < 64) n++;
  return n;
});

// ---- textures (stb_image decode -> A8R8G8B8) ---------------------------------------------------------------
static bool is_default(uint32_t v) { return v == 0 || v == 0xffffffffu || v == 0xfffffffeu; }

// Resample RGBA8 (w,h) -> (nw,nh) with bilinear filtering.
static std::vector<uint8_t> resample(const uint8_t* src, int w, int h, int nw, int nh) {
  std::vector<uint8_t> out(size_t(nw) * nh * 4);
  for (int y = 0; y < nh; y++) {
    float fy = (y + 0.5f) * h / nh - 0.5f; int y0 = std::max(0, int(floorf(fy))), y1 = std::min(h - 1, y0 + 1); float ty = std::max(0.f, fy - y0);
    for (int x = 0; x < nw; x++) {
      float fx = (x + 0.5f) * w / nw - 0.5f; int x0 = std::max(0, int(floorf(fx))), x1 = std::min(w - 1, x0 + 1); float tx = std::max(0.f, fx - x0);
      for (int c = 0; c < 4; c++) {
        float a = src[(y0 * w + x0) * 4 + c] * (1 - tx) + src[(y0 * w + x1) * 4 + c] * tx;
        float b = src[(y1 * w + x0) * 4 + c] * (1 - tx) + src[(y1 * w + x1) * 4 + c] * tx;
        out[(size_t(y) * nw + x) * 4 + c] = uint8_t(a * (1 - ty) + b * ty + 0.5f);
      }
    }
  }
  return out;
}

// RGBA8 image -> new A8R8G8B8 texture (BGRA bytes) with `levels` mip levels (0 = full chain). Returns the COM pointer or 0.
static uint32_t make_texture_rgba(Runtime& rt, std::vector<uint8_t> rgba, int w, int h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool) {
  uint32_t com = d3d_new_texture(rt, w, h, levels, usage, fmt == F_X8R8G8B8 ? F_X8R8G8B8 : F_A8R8G8B8, pool);
  uint32_t id = com_user0(rt, com);
  D3DObj& o = d3d_obj(id);
  std::vector<uint8_t> cur = std::move(rgba);
  int cw = w, ch = h;
  for (size_t l = 0; l < o.lv.size(); l++) {
    if (l) {   // box filter down to the next level
      int nw = std::max(1, cw / 2), nh = std::max(1, ch / 2);
      std::vector<uint8_t> nx(size_t(nw) * nh * 4);
      for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) for (int c = 0; c < 4; c++) {
        int x0 = std::min(cw - 1, x * 2), x1 = std::min(cw - 1, x * 2 + 1), y0 = std::min(ch - 1, y * 2), y1 = std::min(ch - 1, y * 2 + 1);
        nx[(size_t(y) * nw + x) * 4 + c] = uint8_t((cur[(y0 * cw + x0) * 4 + c] + cur[(y0 * cw + x1) * 4 + c] + cur[(y1 * cw + x0) * 4 + c] + cur[(y1 * cw + x1) * 4 + c] + 2) / 4);
      }
      cur = std::move(nx); cw = nw; ch = nh;
    }
    uint8_t* dst = rt.g.ptr(o.lv[l].data);
    for (int i = 0; i < cw * ch; i++) { dst[i * 4] = cur[i * 4 + 2]; dst[i * 4 + 1] = cur[i * 4 + 1]; dst[i * 4 + 2] = cur[i * 4]; dst[i * 4 + 3] = fmt == F_X8R8G8B8 ? 0xff : cur[i * 4 + 3]; }
  }
  d3d_texture_touch(id);
  return com;
}

static void fill_info(Runtime& rt, uint32_t info, int w, int h) {
  if (!info) return;
  uint32_t* p = reinterpret_cast<uint32_t*>(rt.g.ptr(info));
  p[0] = w; p[1] = h; p[2] = 1; p[3] = 1; p[4] = F_A8R8G8B8; p[5] = 3 /*D3DRTYPE_TEXTURE*/; p[6] = 3 /*D3DXIFF_PNG*/;
}

static uint32_t texture_from_memory(Runtime& rt, const uint8_t* data, size_t size, uint32_t w, uint32_t h, uint32_t mips, uint32_t usage, uint32_t fmt,
                                    uint32_t pool, uint32_t info, uint32_t out_pp) {
  int iw = 0, ih = 0, comp = 0;
  uint8_t* px = stbi_load_from_memory(data, int(size), &iw, &ih, &comp, 4);
  if (!px) { fprintf(stderr, "[d3dx] image decode failed (%zu bytes): %s\n", size, stbi_failure_reason()); return D3DXERR_INVALIDDATA_; }
  std::vector<uint8_t> rgba(px, px + size_t(iw) * ih * 4);
  stbi_image_free(px);
  int tw = is_default(w) ? iw : int(w), th = is_default(h) ? ih : int(h);
  fill_info(rt, info, iw, ih);
  if (tw != iw || th != ih) rgba = resample(rgba.data(), iw, ih, tw, th);
  uint32_t levels = (mips == 0 || mips == 0xffffffffu) ? 0 : mips;
  rt.g.at<uint32_t>(out_pp) = make_texture_rgba(rt, std::move(rgba), tw, th, levels, usage, fmt, pool);
  return 0;
}
static bool read_guest_file(Runtime& rt, const std::string& path, std::vector<uint8_t>& out) {
  std::string host = rt.vfs.resolve_read(path);
  if (host.empty()) return false;
  FILE* f = fopen(host.c_str(), "rb");
  if (!f) return false;
  uint8_t buf[1 << 16]; size_t k;
  while ((k = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + k);
  fclose(f);
  return true;
}
static uint32_t texture_from_file(Runtime& rt, uint32_t file, uint32_t w, uint32_t h, uint32_t mips, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t info, uint32_t out_pp) {
  std::string path = rt.str(file);
  std::vector<uint8_t> data;
  if (!read_guest_file(rt, path, data)) { fprintf(stderr, "[d3dx] texture file not found: %s\n", path.c_str()); return 0x88760b59; }
  return texture_from_memory(rt, data.data(), data.size(), w, h, mips, usage, fmt, pool, info, out_pp);
}
API("d3dx9_25", D3DXCreateTexture, 8) {
  uint32_t w = rt.arg(1), h = rt.arg(2), mips = rt.arg(3), usage = rt.arg(4), fmt = rt.arg(5), pool = rt.arg(6);
  if (is_default(w)) w = 256; if (is_default(h)) h = 256;
  rt.g.at<uint32_t>(rt.arg(7)) = d3d_new_texture(rt, w, h, mips == 0xffffffffu ? 0 : mips, usage, fmt ? fmt : F_A8R8G8B8, pool);
  return 0;
});
API("d3dx9_25", D3DXCreateTextureFromFileA, 3) { return texture_from_file(rt, rt.arg(1), 0, 0, 0, 0, F_A8R8G8B8, 1, 0, rt.arg(2)); });
API("d3dx9_25", D3DXCreateTextureFromFileExA, 14) {
  return texture_from_file(rt, rt.arg(1), rt.arg(2), rt.arg(3), rt.arg(4), rt.arg(5), rt.arg(6), rt.arg(7), rt.arg(11), rt.arg(13));
});
API("d3dx9_25", D3DXCreateTextureFromFileInMemory, 4) {
  return texture_from_memory(rt, rt.g.ptr(rt.arg(1)), rt.arg(2), 0, 0, 0, 0, F_A8R8G8B8, 1, 0, rt.arg(3));
});
API("d3dx9_25", D3DXGetImageInfoFromFileA, 2) {
  std::vector<uint8_t> data;
  if (!read_guest_file(rt, rt.str(rt.arg(0)), data)) return D3DXERR_INVALIDDATA_;
  int w, h, c;
  if (!stbi_info_from_memory(data.data(), int(data.size()), &w, &h, &c)) return D3DXERR_INVALIDDATA_;
  fill_info(rt, rt.arg(1), w, h);
  return 0;
});


// ---- 2D drawing helpers (pre-transformed quads through the D3D9 backend) ----------------------------------------------------------
struct V2D { float x, y, z, rhw; uint32_t color; float u, v; };
struct StateGuard {
  std::unique_ptr<D3DState> saved;
  StateGuard() : saved(new D3DState(d3d_state())) {}
  ~StateGuard() { d3d_state() = *saved; }
};
static void setup_2d(D3DState& s, uint32_t tex) {
  s.rs[7] = 0; s.rs[14] = 0; s.rs[15] = 0; s.rs[19] = 5; s.rs[20] = 6; s.rs[22] = 1; s.rs[27] = 1; s.rs[28] = 0; s.rs[52] = 0; s.rs[137] = 0; s.rs[168] = 0xf; s.rs[174] = 0;
  s.tss[0][1] = tex ? 4 : 3; s.tss[0][2] = 2; s.tss[0][3] = 0; s.tss[0][4] = tex ? 4 : 3; s.tss[0][5] = 2; s.tss[0][6] = 0;
  s.tss[1][1] = 1; s.tss[1][4] = 1;
  s.ss[0][1] = s.ss[0][2] = 3; s.ss[0][5] = s.ss[0][6] = 2; s.ss[0][7] = 0;
  s.textures[0] = tex; s.vs = s.ps = 0; s.vdecl = 0; s.fvf = 0x144;
}
static void draw_tris(Runtime& rt, uint32_t tex, const V2D* v, uint32_t n) {
  StateGuard g;
  setup_2d(d3d_state(), tex);
  DrawCall dc; dc.prim_type = 4; dc.prim_count = n / 3; dc.num_verts = n;
  dc.up_vertices = reinterpret_cast<const uint8_t*>(v); dc.up_stride = sizeof(V2D); dc.up_vertex_bytes = n * sizeof(V2D);
  gfx()->draw(rt, d3d_state(), dc);
}
static void quad(Runtime& rt, uint32_t tex, const float* m, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t color) {
  auto T = [&](float x, float y, float u, float v) {
    return V2D{x * m[0] + y * m[4] + m[12], x * m[1] + y * m[5] + m[13], 0.f, 1.f, color, u, v};
  };
  V2D q[6] = {T(x0, y0, u0, v0), T(x1, y0, u1, v0), T(x0, y1, u0, v1), T(x1, y0, u1, v0), T(x1, y1, u1, v1), T(x0, y1, u0, v1)};
  draw_tris(rt, tex, q, 6);
}

// ---- ID3DXFont / ID3DXSprite / ID3DXLine --------------------------------------------------------------------------
static ComDef ID3DXFont("d3dx9_25", "ID3DXFont", {"QueryInterface", "AddRef", "Release", "GetDevice", "GetDescA", "GetDescW", "GetTextMetricsA",
  "GetTextMetricsW", "GetDC", "GetGlyphData", "PreloadCharacters", "PreloadGlyphs", "PreloadTextA", "PreloadTextW", "DrawTextA", "DrawTextW",
  "OnLostDevice", "OnResetDevice"});
static ComDef ID3DXSprite("d3dx9_25", "ID3DXSprite", {"QueryInterface", "AddRef", "Release", "GetDevice", "GetTransform", "SetTransform",
  "SetWorldViewRH", "SetWorldViewLH", "Begin", "Draw", "Flush", "End", "OnLostDevice", "OnResetDevice"});
static ComDef ID3DXLine("d3dx9_25", "ID3DXLine", {"QueryInterface", "AddRef", "Release", "GetDevice", "Begin", "Draw", "DrawTransform",
  "SetPattern", "GetPattern", "SetPatternScale", "GetPatternScale", "SetWidth", "GetWidth", "SetAntialias", "GetAntialias", "SetGLLines",
  "GetGLLines", "End", "OnLostDevice", "OnResetDevice"});

// Font user0 = height (pixels), user1 = guest copy of the D3DXFONT_DESCA.
static uint32_t make_font(Runtime& rt, int height, uint32_t width, uint32_t weight, uint32_t italic, const std::string& face) {
  uint32_t desc = rt.g.heap_alloc(64);
  rt.g.at<int32_t>(desc) = height; rt.g.at<uint32_t>(desc + 4) = width; rt.g.at<uint32_t>(desc + 8) = weight; rt.g.at<uint32_t>(desc + 12) = 1; rt.g.at<uint32_t>(desc + 16) = italic;
  strncpy((char*)rt.g.ptr(desc + 28), face.c_str(), 31);
  return com_new(rt, "ID3DXFont", uint32_t(height < 0 ? -height : height), desc);
}
API("d3dx9_25", D3DXCreateFontA, 12) {
  rt.g.at<uint32_t>(rt.arg(11)) = make_font(rt, int(rt.arg(1)), rt.arg(2), rt.arg(3), rt.arg(5), rt.str(rt.arg(10)));
  return 0;
});
API("d3dx9_25", D3DXCreateFontIndirectA, 3) {
  uint32_t d = rt.arg(1);
  rt.g.at<uint32_t>(rt.arg(2)) = make_font(rt, rt.g.at<int32_t>(d), rt.g.at<uint32_t>(d + 4), rt.g.at<uint32_t>(d + 8), rt.g.at<uint32_t>(d + 16), rt.str(d + 28));
  return 0;
});
COM_METHOD("d3dx9_25", ID3DXFont, GetDescA, 1) { memcpy(rt.g.ptr(rt.arg(1)), rt.g.ptr(com_user1(rt, rt.arg(0))), 60); return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, GetTextMetricsA, 1) {
  uint32_t h = com_user0(rt, rt.arg(0)); memset(rt.g.ptr(rt.arg(1)), 0, 56);
  rt.g.at<int32_t>(rt.arg(1)) = h; rt.g.at<int32_t>(rt.arg(1) + 4) = h * 4 / 5; rt.g.at<int32_t>(rt.arg(1) + 8) = h / 5; rt.g.at<int32_t>(rt.arg(1) + 20) = h / 2; rt.g.at<int32_t>(rt.arg(1) + 24) = h;
  return 1;
});
COM_METHOD("d3dx9_25", ID3DXFont, PreloadCharacters, 2) { return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, PreloadGlyphs, 2) { return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, PreloadTextA, 2) { return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, OnLostDevice, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, OnResetDevice, 0) { return 0; });
static std::set<uint32_t>& sprites() { static std::set<uint32_t> s; return s; }
// Rendered strings are cached as textures keyed by font + text (+ wrap width).
struct TextTex { uint32_t com = 0, id = 0; int w = 0, h = 0; };
static TextTex* text_texture(Runtime& rt, uint32_t font, const std::string& str, float maxw, bool draw) {
  static std::unordered_map<std::string, TextTex> cache;
  int32_t hgt = rt.g.at<int32_t>(com_user1(rt, font));
  uint32_t weight = rt.g.at<uint32_t>(com_user1(rt, font) + 8), italic = rt.g.at<uint32_t>(com_user1(rt, font) + 16) & 0xff;
  TextStyle st; st.face = (const char*)rt.g.ptr(com_user1(rt, font) + 28);
  st.px = hgt < 0 ? float(-hgt) : float(hgt) * 0.8f; if (st.px < 1) st.px = 1;
  st.bold = weight >= 600; st.italic = italic != 0;
  std::string key = st.face + "|" + std::to_string(int(st.px * 10)) + (st.bold ? "b" : "n") + (st.italic ? "i" : "n") + "|" + std::to_string(int(maxw)) + "|" + str;
  auto it = cache.find(key);
  if (it != cache.end() && (it->second.com || !draw)) return &it->second;
  TextTex t;
  std::vector<uint8_t> rgba;
  bool ok = text_layout(str, st, maxw, t.w, t.h, draw ? &rgba : nullptr);
  if (draw && ok && t.w > 0 && t.h > 0) {
    t.com = make_texture_rgba(rt, std::move(rgba), t.w, t.h, 1, 0, F_A8R8G8B8, 1);
    t.id = com_user0(rt, t.com);
  }
  if (cache.size() > 512) {   // free the previous generation (not this one: draws queued this frame may still reference it)
    static std::vector<uint32_t> stale;
    for (uint32_t c : stale) d3d_free_texture(rt, c);
    stale.clear();
    for (auto& kv : cache) if (kv.second.com) stale.push_back(kv.second.com);
    cache.clear();
  }
  return &(cache[key] = t);
}
// DrawTextA/W(sprite, str, count, rect, format, color): returns the text height; DT_CALCRECT (0x400) fills the rect with the measured size.
static uint32_t draw_text(Runtime& rt, bool wide) {
  uint32_t self = rt.arg(0), sprite = rt.arg(1), str = rt.arg(2), rect = rt.arg(4), fmt = rt.arg(5), color = rt.arg(6);
  int32_t count = int32_t(rt.arg(3));
  std::string s;
  if (wide) {
    for (uint32_t i = 0; count < 0 || int32_t(i) < count; i++) {
      uint16_t c = rt.g.at<uint16_t>(str + 2 * i); if (!c) break;
      append_utf8(s, c);
    }
  } else {
    for (uint32_t i = 0; count < 0 || int32_t(i) < count; i++) {
      uint8_t c = rt.g.at<uint8_t>(str + i); if (!c) break;
      append_utf8(s, ansi_to_wide(c));
    }
  }
  int32_t L = 0, T = 0, R = 0, B = 0;
  if (rect) { L = rt.g.at<int32_t>(rect); T = rt.g.at<int32_t>(rect + 4); R = rt.g.at<int32_t>(rect + 8); B = rt.g.at<int32_t>(rect + 12); }
  bool wrap = (fmt & 0x10) && !(fmt & 0x20) && rect && R > L;
  bool calc = fmt & 0x400;
  TextTex* t = text_texture(rt, self, s, wrap ? float(R - L) : 0.f, !calc);
  if (calc) {
    if (rect) { rt.g.at<int32_t>(rect + 8) = L + t->w; rt.g.at<int32_t>(rect + 12) = T + t->h; }
    return uint32_t(t->h);
  }
  if (!t->com) return 0;
  float x = float(L), y = float(T);
  if (rect) {
    if (fmt & 1) x = L + float(R - L - t->w) / 2; else if (fmt & 2) x = float(R - t->w);
    if (fmt & 4) y = T + float(B - T - t->h) / 2; else if (fmt & 8) y = float(B - t->h);
  }
  float m[16]; mat_ident(m);
  if (sprite && sprites().count(sprite)) memcpy(m, rt.g.ptr(com_user0(rt, sprite)), 64);
  quad(rt, t->id, m, x, y, x + t->w, y + t->h, 0, 0, 1, 1, color);
  return uint32_t(t->h);
}
COM_METHOD("d3dx9_25", ID3DXFont, DrawTextA, 6) { return draw_text(rt, false); });
COM_METHOD("d3dx9_25", ID3DXFont, DrawTextW, 6) { return draw_text(rt, true); });
COM_METHOD("d3dx9_25", ID3DXFont, GetDescW, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 92); rt.g.at<int32_t>(rt.arg(1)) = int32_t(com_user0(rt, rt.arg(0))); return 0; });
COM_METHOD("d3dx9_25", ID3DXFont, GetTextMetricsW, 1) {
  uint32_t h = com_user0(rt, rt.arg(0)); memset(rt.g.ptr(rt.arg(1)), 0, 60);
  rt.g.at<int32_t>(rt.arg(1)) = h; rt.g.at<int32_t>(rt.arg(1) + 4) = h * 4 / 5; rt.g.at<int32_t>(rt.arg(1) + 8) = h / 5; rt.g.at<int32_t>(rt.arg(1) + 20) = h / 2; rt.g.at<int32_t>(rt.arg(1) + 24) = h;
  return 1;
});
COM_METHOD("d3dx9_25", ID3DXFont, PreloadTextW, 2) { return 0; });
// Each font hands out its own fake HDC so Uniscribe (usp10 below) can measure with the right font.
static std::vector<uint32_t>& font_dcs() { static std::vector<uint32_t> v; return v; }
COM_METHOD("d3dx9_25", ID3DXFont, GetDC, 0) {
  auto& v = font_dcs();
  for (size_t i = 0; i < v.size(); i++) if (v[i] == rt.arg(0)) return 0x00060000 + uint32_t(i);
  v.push_back(rt.arg(0));
  return 0x00060000 + uint32_t(v.size() - 1);
});
COM_METHOD("d3dx9_25", ID3DXFont, GetDevice, 1) { rt.g.at<uint32_t>(rt.arg(1)) = 0; return D3DERR_INVALIDCALL_; });

// Sprite user0 = guest copy of the 4x4 transform (identity by default).
API("d3dx9_25", D3DXCreateSprite, 2) {
  uint32_t m = rt.g.heap_alloc(64); mat_ident(fp(rt, m));
  uint32_t c = com_new(rt, "ID3DXSprite", m); sprites().insert(c); rt.g.at<uint32_t>(rt.arg(1)) = c; return 0;
});
COM_METHOD("d3dx9_25", ID3DXSprite, Begin, 1) { return 0; });
// Draw(texture, srcRect, center, position, color): immediate, one quad per call.
COM_METHOD("d3dx9_25", ID3DXSprite, Draw, 5) {
  uint32_t tex = rt.arg(1);
  if (!tex) return 0;
  D3DObj& o = d3d_obj(com_user0(rt, tex));
  float sl = 0, st = 0, sr = float(o.width), sb = float(o.height);
  if (rt.arg(2)) { sl = float(rt.g.at<int32_t>(rt.arg(2))); st = float(rt.g.at<int32_t>(rt.arg(2) + 4)); sr = float(rt.g.at<int32_t>(rt.arg(2) + 8)); sb = float(rt.g.at<int32_t>(rt.arg(2) + 12)); }
  float cx = 0, cy = 0, px = 0, py = 0;
  if (rt.arg(3)) { cx = fp(rt, rt.arg(3))[0]; cy = fp(rt, rt.arg(3))[1]; }
  if (rt.arg(4)) { px = fp(rt, rt.arg(4))[0]; py = fp(rt, rt.arg(4))[1]; }
  float w = sr - sl, h = sb - st;
  float x0 = px - cx, y0 = py - cy;
  quad(rt, com_user0(rt, tex), fp(rt, com_user0(rt, rt.arg(0))), x0, y0, x0 + w, y0 + h, sl / o.width, st / o.height, sr / o.width, sb / o.height, rt.arg(5));
  return 0;
});
COM_METHOD("d3dx9_25", ID3DXSprite, Flush, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXSprite, End, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXSprite, SetTransform, 1) { memcpy(fp(rt, com_user0(rt, rt.arg(0))), fp(rt, rt.arg(1)), 64); return 0; });
COM_METHOD("d3dx9_25", ID3DXSprite, GetTransform, 1) { memcpy(fp(rt, rt.arg(1)), fp(rt, com_user0(rt, rt.arg(0))), 64); return 0; });
COM_METHOD("d3dx9_25", ID3DXSprite, OnLostDevice, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXSprite, OnResetDevice, 0) { return 0; });

// Line user0 = width as float bits.
API("d3dx9_25", D3DXCreateLine, 2) { float one = 1.f; uint32_t b; memcpy(&b, &one, 4); rt.g.at<uint32_t>(rt.arg(1)) = com_new(rt, "ID3DXLine", b); return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, Begin, 0) { return 0; });
// Draw(vertexList (D3DXVECTOR2*), count, color): a polyline drawn as one quad per segment.
COM_METHOD("d3dx9_25", ID3DXLine, Draw, 3) {
  const float* p = fp(rt, rt.arg(1)); uint32_t n = rt.arg(2), color = rt.arg(3);
  float w = F(com_user0(rt, rt.arg(0))) * 0.5f;
  std::vector<V2D> v;
  for (uint32_t i = 0; i + 1 < n; i++) {
    float x0 = p[i * 2], y0 = p[i * 2 + 1], x1 = p[i * 2 + 2], y1 = p[i * 2 + 3];
    float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy);
    if (l <= 0) continue;
    float nx = -dy / l * w, ny = dx / l * w;
    V2D a{x0 + nx, y0 + ny, 0, 1, color, 0, 0}, b{x0 - nx, y0 - ny, 0, 1, color, 0, 0}, c{x1 + nx, y1 + ny, 0, 1, color, 0, 0}, d{x1 - nx, y1 - ny, 0, 1, color, 0, 0};
    v.insert(v.end(), {a, b, c, c, b, d});
  }
  if (!v.empty()) draw_tris(rt, 0, v.data(), uint32_t(v.size()));
  return 0;
});
COM_METHOD("d3dx9_25", ID3DXLine, DrawTransform, 4) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, End, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, SetWidth, 1) { com_user0(rt, rt.arg(0)) = rt.arg(1); return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, SetAntialias, 1) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, SetPattern, 1) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, SetPatternScale, 1) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, SetGLLines, 1) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, OnLostDevice, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXLine, OnResetDevice, 0) { return 0; });

// ---- ID3DXRenderToSurface and the rarely used loaders (return failure; argument counts are from the SDK) ---------------------------
static ComDef ID3DXRenderToSurface("d3dx9_25", "ID3DXRenderToSurface", {"QueryInterface", "AddRef", "Release", "GetDevice", "GetDesc", "BeginScene",
  "EndScene", "OnLostDevice", "OnResetDevice"});
API("d3dx9_25", D3DXCreateRenderToSurface, 7) { rt.g.at<uint32_t>(rt.arg(6)) = com_new(rt, "ID3DXRenderToSurface"); return 0; });
// BeginScene(surface, viewport) redirects the device to the surface (viewport defaults to the whole surface); EndScene puts the previous target back.
struct RtsSaved { uint32_t target, depth; float viewport[6]; };
static std::vector<RtsSaved> g_rts_stack;
COM_METHOD("d3dx9_25", ID3DXRenderToSurface, BeginScene, 2) {
  uint32_t id = rt.arg(1) ? com_user0(rt, rt.arg(1)) : 0;
  if (!id) return 0x8876086c;   // D3DERR_INVALIDCALL
  D3DState& s = d3d_state();
  RtsSaved sv{s.render_target, s.depth_stencil, {}}; memcpy(sv.viewport, s.viewport, sizeof sv.viewport);
  g_rts_stack.push_back(sv);
  const D3DObj& o = d3d_obj(id);
  s.render_target = id; s.depth_stencil = 0;
  if (rt.arg(2)) { uint32_t p = rt.arg(2); for (int i = 0; i < 4; i++) s.viewport[i] = float(rt.g.at<uint32_t>(p + 4 * i)); memcpy(&s.viewport[4], rt.g.ptr(p + 16), 8); }
  else { s.viewport[0] = s.viewport[1] = 0; s.viewport[2] = float(o.width); s.viewport[3] = float(o.height); s.viewport[4] = 0; s.viewport[5] = 1; }
  return 0;
});
COM_METHOD("d3dx9_25", ID3DXRenderToSurface, EndScene, 1) {
  if (g_rts_stack.empty()) return 0;
  RtsSaved sv = g_rts_stack.back(); g_rts_stack.pop_back();
  D3DState& s = d3d_state();
  s.render_target = sv.target; s.depth_stencil = sv.depth; memcpy(s.viewport, sv.viewport, sizeof sv.viewport);
  return 0;
});
COM_METHOD("d3dx9_25", ID3DXRenderToSurface, GetDesc, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 16); return 0; });
COM_METHOD("d3dx9_25", ID3DXRenderToSurface, OnLostDevice, 0) { return 0; });
COM_METHOD("d3dx9_25", ID3DXRenderToSurface, OnResetDevice, 0) { return 0; });

static constexpr uint32_t E_FAIL_ = 0x80004005;
#define D3DX_FAIL(name, n) API("d3dx9_25", name, n) { fprintf(stderr, "[d3dx] " #name " not supported\n"); return E_FAIL_; });
D3DX_FAIL(D3DXLoadSurfaceFromSurface, 8)
D3DX_FAIL(D3DXLoadSurfaceFromFileA, 8)
API("d3dx9_25", D3DXSaveSurfaceToFileA, 5) {
  std::string host = rt.vfs.resolve_write(rt.str(rt.arg(0)), false);
  if (host.empty() || !rt.arg(2)) return E_FAIL_;
  return d3d_save_surface(rt, rt.arg(2), rt.arg(4), rt.arg(1), host.c_str()) ? 0 : E_FAIL_;
});
D3DX_FAIL(D3DXComputeNormals, 2)
D3DX_FAIL(D3DXCreateEffectFromFileA, 8)
D3DX_FAIL(D3DXCreateEffectFromResourceA, 9)
D3DX_FAIL(D3DXLoadMeshFromXA, 8)
D3DX_FAIL(D3DXLoadMeshFromXof, 8)
D3DX_FAIL(D3DXFileCreate, 1)
D3DX_FAIL(D3DXCreateCubeTextureFromFileA, 3)
D3DX_FAIL(D3DXCreateCubeTextureFromFileExA, 13)
D3DX_FAIL(D3DXCreateCubeTextureFromResourceExA, 14)
D3DX_FAIL(D3DXCreateVolumeTextureFromFileA, 3)
D3DX_FAIL(D3DXCreateVolumeTextureFromFileExA, 15)
D3DX_FAIL(D3DXCreateVolumeTextureFromResourceExA, 16)
D3DX_FAIL(D3DXCreateTextureFromResourceExA, 15)

}  // namespace gta

// ---- usp10 (Uniscribe) ----------------------------------------------------------------------------------------------
// The client's edit boxes (DXUT CUniBuffer) load usp10.dll for caret placement, mouse hit-testing and word/char navigation; without it the
// caret never moves. Only the font-measured X<->character mapping and the logical attributes (every char is a caret stop) are provided.
namespace gta {
// SSA block (guest heap): +0 font, +4 cString, +8 log-attr array (cString+1 bytes), +12 int pcOutChars, +16 prefix-width array (int32[cString+1]), +20 UTF-16 copy follows at +24.
static int text_width(Runtime& rt, uint32_t font, const std::string& s) {
  if (s.empty()) return 0;
  return text_texture(rt, font, s + "|", 0.f, false)->w - text_texture(rt, font, "|", 0.f, false)->w;   // the '|' guard keeps trailing spaces (CoreText trims them)
}
API("usp10", ScriptApplyDigitSubstitution, 3) { return 0; });
API("usp10", ScriptStringAnalyse, 13) {
  uint32_t hdc = rt.arg(0), str = rt.arg(1), n = rt.arg(2), out = rt.arg(12);
  if (int32_t(n) < 0 || n > 4096) return 0x80070057;
  uint32_t font = hdc >= 0x00060000 && hdc - 0x00060000 < font_dcs().size() ? font_dcs()[hdc - 0x00060000] : 0;
  uint32_t b = rt.g.heap_alloc(24 + n * 2 + 8);
  uint32_t attrs = rt.g.heap_alloc(n + 1), widths = rt.g.heap_alloc((n + 1) * 4);
  rt.g.at<uint32_t>(b) = font; rt.g.at<uint32_t>(b + 4) = n; rt.g.at<uint32_t>(b + 8) = attrs; rt.g.at<uint32_t>(b + 12) = n; rt.g.at<uint32_t>(b + 16) = widths;
  std::string prefix;
  for (uint32_t i = 0; i <= n; i++) {
    rt.g.at<int32_t>(widths + 4 * i) = font ? text_width(rt, font, prefix) : int(i) * 7;
    if (i == n) break;
    uint16_t c = rt.g.at<uint16_t>(str + 2 * i);
    rt.g.at<uint16_t>(b + 24 + 2 * i) = c;
    bool ws = c == ' ' || c == '\t';
    bool prev_ws = i == 0 || rt.g.at<uint16_t>(str + 2 * (i - 1)) == ' ' || rt.g.at<uint16_t>(str + 2 * (i - 1)) == '\t';
    rt.g.at<uint8_t>(attrs + i) = uint8_t((ws ? 2 : 0) | 4 | (!ws && prev_ws ? 8 : 0) | (ws ? 1 : 0));   // WhiteSpace, CharStop, WordStop (start of a word), SoftBreak
    append_utf8(prefix, c ? c : ' ');
  }
  rt.g.at<uint8_t>(attrs + n) = 4 | 8;
  rt.g.at<uint32_t>(out) = b;
  return 0;
});
API("usp10", ScriptStringFree, 1) {   // frees the three buffers ScriptStringAnalyse allocated (header, attrs, widths)
  uint32_t pssa = rt.arg(0), b = pssa ? rt.g.at<uint32_t>(pssa) : 0;
  if (b) { rt.g.heap_free(rt.g.at<uint32_t>(b + 8)); rt.g.heap_free(rt.g.at<uint32_t>(b + 16)); rt.g.heap_free(b); }
  if (pssa) rt.g.at<uint32_t>(pssa) = 0;
  return 0;
});
API("usp10", ScriptString_pLogAttr, 1) { return rt.arg(0) ? rt.g.at<uint32_t>(rt.arg(0) + 8) : 0; });
API("usp10", ScriptString_pcOutChars, 1) { return rt.arg(0) ? rt.arg(0) + 12 : 0; });
API("usp10", ScriptStringCPtoX, 4) {
  uint32_t b = rt.arg(0); int32_t cp = int32_t(rt.arg(1)); bool trailing = rt.arg(2) != 0;
  if (!b) return 0x80070057;
  int32_t n = rt.g.at<int32_t>(b + 4), idx = std::clamp(cp + (trailing ? 1 : 0), 0, n);
  rt.g.at<int32_t>(rt.arg(3)) = rt.g.at<int32_t>(rt.g.at<uint32_t>(b + 16) + 4 * idx);
  return 0;
});
API("usp10", ScriptStringXtoCP, 4) {
  uint32_t b = rt.arg(0); int32_t x = int32_t(rt.arg(1));
  if (!b) return 0x80070057;
  int32_t n = rt.g.at<int32_t>(b + 4); uint32_t w = rt.g.at<uint32_t>(b + 16);
  int32_t ch, trail = 0;
  if (x < 0) { ch = -1; trail = 1; }
  else if (x >= rt.g.at<int32_t>(w + 4 * n)) { ch = std::max(n - 1, 0); trail = 0; }
  else {
    ch = 0;
    while (ch + 1 < n && rt.g.at<int32_t>(w + 4 * (ch + 1)) <= x) ch++;
    int32_t l = rt.g.at<int32_t>(w + 4 * ch), r = rt.g.at<int32_t>(w + 4 * (ch + 1));
    trail = x - l >= r - x;
  }
  rt.g.at<int32_t>(rt.arg(2)) = ch; rt.g.at<int32_t>(rt.arg(3)) = trail;
  return 0;
});
}  // namespace gta
