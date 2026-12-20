// Saif splash: shown once when the game creates its device, drawn on the black window with a fade in / hold / fade out.
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

#include "d3d9.h"
#include "platform.h"

namespace gta {

// Picks a random splash-*.png from the app's Resources (or packaging/ in dev runs).
static std::string find_splash() {
  if (const char* e = getenv("GTA_SPLASH")) return e;
  std::vector<std::string> dirs;
  char exe[4096]; uint32_t n = sizeof exe;
  if (!_NSGetExecutablePath(exe, &n)) {   // <App>.app/Contents/MacOS/<exe> -> ../Resources
    std::string p = exe;
    dirs.push_back(p.substr(0, p.rfind('/')) + "/../Resources");
  }
  dirs.push_back("packaging");
  for (auto& d : dirs) {
    std::vector<std::string> found;
    for (int i = 1; i < 100; i++) {
      std::string p = d + "/splash-" + std::to_string(i) + ".png";
      struct stat st;
      if (!stat(p.c_str(), &st)) found.push_back(p);
    }
    if (!found.empty()) return found[std::random_device{}() % found.size()];
  }
  return "";
}

void splash_show() {
  if (getenv("GTA_NOSPLASH")) return;
  std::string path = find_splash();
  if (path.empty()) return;
  int w = 0, h = 0, c = 0;
  uint8_t* src = stbi_load(path.c_str(), &w, &h, &c, 4);
  if (!src) { fprintf(stderr, "[splash] cannot load %s\n", path.c_str()); return; }
  fprintf(stderr, "[splash] showing %s (%dx%d)\n", path.c_str(), w, h);
  // Canvas = the whole window (aspect of the drawable, <= 1920 wide) on black, image letterboxed in the middle, so the bar spans the screen.
  uint32_t dw, dh; platform_drawable_size(&dw, &dh);
  if (!dw || !dh) { dw = 1920; dh = 1080; }
  int cw = int(std::min<uint32_t>(dw, 1920)), ch = std::max(1, int(uint64_t(cw) * dh / dw));
  std::vector<uint8_t> base(size_t(cw) * ch * 4, 0), out(base.size());
  for (size_t i = 3; i < base.size(); i += 4) base[i] = 255;
  float sc = std::min(float(cw) / w, float(ch) / h);
  int iw = std::max(1, int(w * sc)), ih = std::max(1, int(h * sc)), ox = (cw - iw) / 2, oy = (ch - ih) / 2;
  for (int y = 0; y < ih; y++) {
    float fy = (y + 0.5f) / sc - 0.5f; int y0 = std::clamp(int(fy), 0, h - 1), y1 = std::min(y0 + 1, h - 1); float ty = std::clamp(fy - y0, 0.f, 1.f);
    for (int x = 0; x < iw; x++) {
      float fx = (x + 0.5f) / sc - 0.5f; int x0 = std::clamp(int(fx), 0, w - 1), x1 = std::min(x0 + 1, w - 1); float tx = std::clamp(fx - x0, 0.f, 1.f);
      uint8_t* d = &base[(size_t(y + oy) * cw + x + ox) * 4];
      for (int k = 0; k < 4; k++) {
        float top = src[(size_t(y0) * w + x0) * 4 + k] * (1 - tx) + src[(size_t(y0) * w + x1) * 4 + k] * tx;
        float bot = src[(size_t(y1) * w + x0) * 4 + k] * (1 - tx) + src[(size_t(y1) * w + x1) * 4 + k] * tx;
        float v = top * (1 - ty) + bot * ty;
        if (k < 3) d[k] = uint8_t(v);
      }
      float a = (src[(size_t(y0) * w + x0) * 4 + 3] * (1 - tx) + src[(size_t(y0) * w + x1) * 4 + 3] * tx) * (1 - ty) +
                (src[(size_t(y1) * w + x0) * 4 + 3] * (1 - tx) + src[(size_t(y1) * w + x1) * 4 + 3] * tx) * ty;
      d[3] = 255;
      for (int k = 0; k < 3; k++) d[k] = uint8_t(d[k] * a / 255.f);   // transparent PNGs composite onto black
    }
  }
  stbi_image_free(src);

  // Arbitrary progress: 7-15 s, advancing in uneven bursts with short stalls so it reads like real loading.
  srand(unsigned(std::chrono::steady_clock::now().time_since_epoch().count()));
  auto rnd = [] { return rand() / float(RAND_MAX); };
  const double t_in = 0.4, t_load = 7.0 + 8.0 * rnd(), t_fill = 0.3, t_out = 0.6;
  const int knots = 7;
  float kp[knots + 1], kt[knots + 1];   // progress and time knots, both monotone 0..1
  kp[0] = kt[0] = 0; kp[knots] = kt[knots] = 1;
  for (int i = 1; i < knots; i++) { kp[i] = kp[i - 1] + (1 - kp[i - 1]) * (0.1f + 0.35f * rnd()); kt[i] = kt[i - 1] + (1 - kt[i - 1]) * (0.1f + 0.35f * rnd()); }
  auto progress = [&](double u) {
    u = std::clamp(u, 0.0, 1.0);
    for (int i = 0; i < knots; i++) if (u <= kt[i + 1]) {
      double l = kt[i + 1] > kt[i] ? (u - kt[i]) / (kt[i + 1] - kt[i]) : 1;
      l = l * l * (3 - 2 * l);
      return double(kp[i]) + (kp[i + 1] - kp[i]) * l;
    }
    return 1.0;
  };
  const int bar_h = std::max(4, ch / 150), track = 28;   // bar thickness; dim full-width track behind it
  const double total = t_in + t_load + t_fill + t_out;
  auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (t >= total || platform_quit_requested()) break;
    double f = t < t_in ? t / t_in : t < total - t_out ? 1.0 : (total - t) / t_out;
    f = f * f * (3 - 2 * f);   // smoothstep
    unsigned k = unsigned(f * 256);
    out = base;
    int fill = int(progress((t - t_in) / t_load) * cw);
    for (int y = ch - bar_h; y < ch; y++)
      for (int x = 0; x < cw; x++) {
        uint8_t v = x < fill ? 235 : track;
        uint8_t* d = &out[(size_t(y) * cw + x) * 4];
        d[0] = d[1] = d[2] = v;
      }
    for (size_t i = 0; i < out.size(); i += 4) { out[i] = uint8_t(out[i] * k >> 8); out[i + 1] = uint8_t(out[i + 1] * k >> 8); out[i + 2] = uint8_t(out[i + 2] * k >> 8); }
    gfx()->present_image(out.data(), uint32_t(cw), uint32_t(ch));
    platform_pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }
  fprintf(stderr, "[splash] done\n");
  std::fill(base.begin(), base.end(), 0);
  for (size_t i = 3; i < base.size(); i += 4) base[i] = 255;
  gfx()->present_image(base.data(), uint32_t(cw), uint32_t(ch));   // leave the window black
}

}  // namespace gta
