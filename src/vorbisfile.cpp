// vorbisFile.dll (ov_*) on top of stb_vorbis. The game hands us its own I/O callbacks (cdecl guest functions), so a track is
// pulled into host memory through them (Runtime::call_guest) and then decoded natively.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#define STB_VORBIS_HEADER_ONLY
extern "C" {
#include "stb_vorbis.c"
}

#include "guest.h"

namespace gta {

struct Ogg {
  std::vector<uint8_t> data;
  stb_vorbis* v = nullptr;
  uint32_t info = 0;       // guest vorbis_info
  uint32_t close_fn = 0, datasource = 0;
  int channels = 0, rate = 0;
  ~Ogg() { if (v) stb_vorbis_close(v); }
};
static std::unordered_map<uint32_t, std::unique_ptr<Ogg>>& oggs() { static std::unordered_map<uint32_t, std::unique_ptr<Ogg>> m; return m; }
static uint32_t g_next_ogg = 1;

static Ogg* ogg_of(Runtime& rt, uint32_t vf) {
  auto it = oggs().find(rt.g.at<uint32_t>(vf));
  return it == oggs().end() ? nullptr : it->second.get();
}

// int ov_open_callbacks(void* datasource, OggVorbis_File* vf, char* initial, long ibytes, ov_callbacks cb /* by value: read, seek, close, tell */)
API("vorbisfile", ov_open_callbacks, -8) {
  uint32_t ds = rt.arg(0), vf = rt.arg(1), init = rt.arg(2), ibytes = rt.arg(3);
  uint32_t read_fn = rt.arg(4), close_fn = rt.arg(6);
  auto o = std::make_unique<Ogg>();
  if (init && ibytes) o->data.insert(o->data.end(), rt.g.ptr(init), rt.g.ptr(init) + ibytes);
  const uint32_t chunk = 64 * 1024;
  uint32_t buf = rt.g.heap_alloc(chunk, false);
  // The game's read callback is not bounded to the track (real vorbisfile stops at the end via seek/tell), and the game's tracks sit
  // back to back in one pak file: stop at the end of the first logical stream (EOS page) so seeks/length stay inside this track.
  size_t scan = 0;
  auto eos_end = [&]() -> size_t {
    const std::vector<uint8_t>& d = o->data;
    while (scan + 27 <= d.size()) {
      if (memcmp(&d[scan], "OggS", 4) != 0) return 0;
      size_t nseg = d[scan + 26], hdr = 27 + nseg;
      if (scan + hdr > d.size()) return 0;
      size_t body = 0; for (size_t i = 0; i < nseg; i++) body += d[scan + 27 + i];
      if (scan + hdr + body > d.size()) return 0;
      scan += hdr + body;
      if (d[scan - hdr - body + 5] & 4) return scan;
    }
    return 0;
  };
  size_t end = eos_end();
  while (!end) {
    uint32_t n = rt.call_guest(read_fn, {buf, 1, chunk, ds});
    if (!n || n > chunk) break;
    o->data.insert(o->data.end(), rt.g.ptr(buf), rt.g.ptr(buf) + n);
    end = eos_end();
  }
  if (end) o->data.resize(end);
  rt.g.heap_free(buf);
  int err = 0;
  o->v = stb_vorbis_open_memory(o->data.data(), int(o->data.size()), &err, nullptr);
  if (!o->v) { fprintf(stderr, "[vorbis] open failed (stb error %d, %zu bytes)\n", err, o->data.size()); return uint32_t(-132); }  // OV_ENOTVORBIS-ish
  stb_vorbis_info si = stb_vorbis_get_info(o->v);
  o->channels = si.channels; o->rate = int(si.sample_rate);
  o->info = rt.g.heap_alloc(32);
  rt.g.at<uint32_t>(o->info + 4) = si.channels; rt.g.at<uint32_t>(o->info + 8) = si.sample_rate;
  o->close_fn = close_fn; o->datasource = ds;
  uint32_t id = g_next_ogg++;
  static const bool alog = getenv("GTA_AUDIO_LOG") != nullptr;
  if (alog) fprintf(stderr, "[audio] ov_open #%u %zu bytes %dch %dHz %.1fs t=%lld ms\n", id, o->data.size(), o->channels, o->rate,
                    double(stb_vorbis_stream_length_in_samples(o->v)) / o->rate,
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() % 1000000);
  rt.g.at<uint32_t>(vf) = id;
  oggs()[id] = std::move(o);
  return 0;
});

API("vorbisfile", ov_clear, -1) {
  uint32_t vf = rt.arg(0);
  auto it = oggs().find(rt.g.at<uint32_t>(vf));
  if (it == oggs().end()) return 0;
  uint32_t close_fn = it->second->close_fn, ds = it->second->datasource, info = it->second->info;
  oggs().erase(it);
  rt.g.at<uint32_t>(vf) = 0;
  if (info) rt.g.heap_free(info);
  if (close_fn) rt.call_guest(close_fn, {ds});
  return 0;
});

API("vorbisfile", ov_info, -2) {
  Ogg* o = ogg_of(rt, rt.arg(0));
  return o ? o->info : 0;
});

API("vorbisfile", ov_time_total, -2) {
  Ogg* o = ogg_of(rt, rt.arg(0));
  rt.set_st0(o && o->rate ? double(stb_vorbis_stream_length_in_samples(o->v)) / o->rate : -1.0);
  return 0;
});

API("vorbisfile", ov_time_tell, -1) {
  Ogg* o = ogg_of(rt, rt.arg(0));
  rt.set_st0(o && o->rate ? double(stb_vorbis_get_sample_offset(o->v)) / o->rate : -1.0);
  return 0;
});

// int ov_time_seek(OggVorbis_File*, double seconds)
API("vorbisfile", ov_time_seek, -3) {
  Ogg* o = ogg_of(rt, rt.arg(0));
  if (!o) return uint32_t(-131);
  uint64_t bits = uint64_t(rt.arg(1)) | uint64_t(rt.arg(2)) << 32;
  double secs; memcpy(&secs, &bits, 8);
  if (secs < 0) secs = 0;
  return stb_vorbis_seek(o->v, unsigned(secs * o->rate)) ? 0 : uint32_t(-137);
});

// long ov_read(OggVorbis_File*, char* buffer, int length, int bigendianp, int word, int sgned, int* bitstream)
API("vorbisfile", ov_read, -7) {
  Ogg* o = ogg_of(rt, rt.arg(0));
  uint32_t buf = rt.arg(1), length = rt.arg(2), big = rt.arg(3);
  if (!o) return uint32_t(-131);
  static const bool alog = getenv("GTA_AUDIO_LOG") != nullptr;
  uint32_t frames = length / (2 * o->channels);
  if (!frames) return 0;
  std::vector<int16_t> tmp(size_t(frames) * o->channels);
  int n = stb_vorbis_get_samples_short_interleaved(o->v, o->channels, tmp.data(), int(tmp.size()));
  uint32_t bytes = uint32_t(n) * o->channels * 2;
  if (alog && !n) fprintf(stderr, "[audio] ov_read EOF vf=%u\n", rt.g.at<uint32_t>(rt.arg(0)));
  if (big) for (size_t i = 0; i < size_t(n) * o->channels; i++) tmp[i] = int16_t((uint16_t(tmp[i]) >> 8) | (uint16_t(tmp[i]) << 8));
  memcpy(rt.g.ptr(buf), tmp.data(), bytes);
  if (rt.arg(6)) rt.g.at<uint32_t>(rt.arg(6)) = 0;
  return bytes;
});

}  // namespace gta
