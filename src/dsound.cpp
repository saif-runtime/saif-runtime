// DirectSound8 HLE: IDirectSound8, IDirectSoundBuffer8 (primary + secondary), IDirectSound3DBuffer, IDirectSound3DListener.
// Buffer memory lives in guest memory (Lock hands out guest pointers). A software mixer (linear resampling, volume, pan,
// distance attenuation + panning for 3D buffers) feeds an SDL audio stream; play cursors advance in real time.
#include <SDL3/SDL.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "com.h"

namespace gta {

static ComDef IDirectSound8("dsound", "IDirectSound8", {
  "QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer", "SetCooperativeLevel",
  "Compact", "GetSpeakerConfig", "SetSpeakerConfig", "Initialize", "VerifyCertification"});
static ComDef IDirectSoundBuffer8("dsound", "IDirectSoundBuffer8", {
  "QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat", "GetVolume", "GetPan", "GetFrequency", "GetStatus",
  "Initialize", "Lock", "Play", "SetCurrentPosition", "SetFormat", "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock", "Restore",
  "SetFX", "AcquireResources", "GetObjectInPath"});
static ComDef IDirectSound3DBuffer("dsound", "IDirectSound3DBuffer", {
  "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetConeAngles", "GetConeOrientation", "GetConeOutsideVolume", "GetMaxDistance",
  "GetMinDistance", "GetMode", "GetPosition", "GetVelocity", "SetAllParameters", "SetConeAngles", "SetConeOrientation", "SetConeOutsideVolume",
  "SetMaxDistance", "SetMinDistance", "SetMode", "SetPosition", "SetVelocity"});
static ComDef IDirectSound3DListener("dsound", "IDirectSound3DListener", {
  "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetDistanceFactor", "GetDopplerFactor", "GetOrientation", "GetPosition",
  "GetRolloffFactor", "GetVelocity", "SetAllParameters", "SetDistanceFactor", "SetDopplerFactor", "SetOrientation", "SetPosition",
  "SetRolloffFactor", "SetVelocity", "CommitDeferredSettings"});

enum : uint32_t {
  DS_OK = 0, DSERR_INVALIDPARAM = 0x80070057, DSERR_NOINTERFACE = 0x80004002, DSERR_UNSUPPORTED = 0x80004001,
  DSBCAPS_PRIMARY = 0x1, DSBCAPS_LOCHARDWARE = 0x4, DSBCAPS_CTRL3D = 0x10,
};

static const uint32_t kOutRate = 44100;
static float fl(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t bf(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

struct Mem {
  Runtime* rt; uint32_t addr;
  Mem(Runtime* r, uint32_t size) : rt(r), addr(r->g.heap_alloc(size)) {}
  ~Mem() { rt->g.heap_free(addr); }
};

struct Buf {
  uint32_t flags = 0, size = 0, rate = 22050, freq = 0;
  uint16_t ch = 1, bits = 16;
  bool primary = false, playing = false, looping = false;
  std::shared_ptr<Mem> mem;
  double pos = 0;  // frames
  int vol = 0, pan = 0;  // hundredths of dB
  float p3[3] = {0, 0, 0}, min_d = 1.f, max_d = 1e9f;
  uint32_t mode3d = 0;
  uint32_t frame_bytes() const { return uint32_t(ch) * (bits / 8); }
  uint32_t frames() const { return frame_bytes() ? size / frame_bytes() : 0; }
};

struct Listener { float pos[3] = {0, 0, 0}, front[3] = {0, 0, 1}, top[3] = {0, 1, 0}, rolloff = 1.f, doppler = 1.f, distance = 1.f, vel[3] = {0, 0, 0}; };

struct Mixer {
  std::mutex mx;
  std::unordered_map<uint32_t, std::unique_ptr<Buf>> bufs;
  uint32_t next_id = 1;
  Buf primary;
  Listener lis;
  uint8_t* base = nullptr;
  SDL_AudioStream* stream = nullptr;
  std::thread fallback;
  bool started = false;
  std::vector<float> scratch;
  std::deque<float> movie_q;  // interleaved stereo at movie_rate (fed by dshow.cpp)
  double movie_pos = 0;
  int movie_rate = 44100;

  void mix(float* out, int frames) {
    std::lock_guard<std::mutex> lk(mx);
    memset(out, 0, size_t(frames) * 8);
    float master = powf(10.f, std::max(primary.vol, -10000) / 2000.f);
    for (auto& [id, bp] : bufs) {
      Buf& b = *bp;
      if (!b.playing || !b.mem || !b.frames()) continue;
      float amp = master * powf(10.f, std::max(b.vol, -10000) / 2000.f), gl = 1.f, gr = 1.f;
      if ((b.flags & DSBCAPS_CTRL3D) && b.mode3d != 2) {
        float d[3] = {b.p3[0], b.p3[1], b.p3[2]};
        if (b.mode3d != 1) for (int i = 0; i < 3; i++) d[i] -= lis.pos[i];
        float dist = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        float cd = std::min(std::max(dist, b.min_d), b.max_d);
        if (cd > b.min_d) amp *= b.min_d / (b.min_d + lis.rolloff * (cd - b.min_d));
        float pan = 0;
        if (dist > 1e-4f) {
          const float* f = lis.front; const float* t = lis.top;
          float r[3] = {t[1] * f[2] - t[2] * f[1], t[2] * f[0] - t[0] * f[2], t[0] * f[1] - t[1] * f[0]};  // right = top x front
          float rl = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
          if (rl > 1e-6f) pan = (d[0] * r[0] + d[1] * r[1] + d[2] * r[2]) / (dist * rl);
        }
        float ang = (pan + 1.f) * 0.78539816f;
        gl = cosf(ang) * 1.41421356f; gr = sinf(ang) * 1.41421356f;
      } else if (b.pan) {
        if (b.pan > 0) gl = powf(10.f, -b.pan / 2000.f); else gr = powf(10.f, b.pan / 2000.f);
      }
      gl *= amp; gr *= amp;
      const uint8_t* data = base + b.mem->addr;
      uint32_t nf = b.frames();
      double step = double(b.freq ? b.freq : b.rate) / kOutRate;
      auto sample = [&](uint32_t fi, float* l, float* r) {
        const uint8_t* p = data + size_t(fi) * b.frame_bytes();
        if (b.bits == 8) { *l = (p[0] - 128) / 128.f; *r = b.ch > 1 ? (p[1] - 128) / 128.f : *l; }
        else { int16_t s0; memcpy(&s0, p, 2); *l = s0 / 32768.f; if (b.ch > 1) { int16_t s1; memcpy(&s1, p + 2, 2); *r = s1 / 32768.f; } else *r = *l; }
      };
      for (int i = 0; i < frames; i++) {
        if (b.pos >= nf) { if (b.looping) b.pos = fmod(b.pos, nf); else { b.playing = false; b.pos = 0; break; } }
        uint32_t i0 = uint32_t(b.pos), i1 = i0 + 1;
        if (i1 >= nf) i1 = b.looping ? 0 : i0;
        float f = float(b.pos - i0), l0, r0, l1, r1;
        sample(i0, &l0, &r0); sample(i1, &l1, &r1);
        out[2 * i] += (l0 + (l1 - l0) * f) * gl;
        out[2 * i + 1] += (r0 + (r1 - r0) * f) * gr;
        b.pos += step;
      }
    }
    if (movie_q.size() >= 4) {
      double step = double(movie_rate) / kOutRate;
      for (int i = 0; i < frames && movie_q.size() >= 4; i++) {
        float f = float(movie_pos);
        out[2 * i] += movie_q[0] + (movie_q[2] - movie_q[0]) * f;
        out[2 * i + 1] += movie_q[1] + (movie_q[3] - movie_q[1]) * f;
        movie_pos += step;
        while (movie_pos >= 1.0 && movie_q.size() >= 4) { movie_q.pop_front(); movie_q.pop_front(); movie_pos -= 1.0; }
      }
    }
    for (int i = 0; i < frames * 2; i++) out[i] = std::max(-1.f, std::min(1.f, out[i]));
  }

  static void SDLCALL callback(void* ud, SDL_AudioStream* s, int additional, int) {
    auto* m = static_cast<Mixer*>(ud);
    int frames = additional / 8;
    if (frames <= 0) return;
    m->scratch.resize(size_t(frames) * 2);
    m->mix(m->scratch.data(), frames);
    SDL_PutAudioStreamData(s, m->scratch.data(), frames * 8);
  }

  void start() {
    if (started) return;
    started = true;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
      SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(kOutRate)};
      stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, callback, this);
      if (stream) { SDL_ResumeAudioStreamDevice(stream); fprintf(stderr, "[dsound] SDL audio stream open (%u Hz stereo)\n", kOutRate); return; }
    }
    fprintf(stderr, "[dsound] no audio device (%s); running a silent clock\n", SDL_GetError());
    fallback = std::thread([this] {
      std::vector<float> tmp(kOutRate / 100 * 2);
      for (;;) { mix(tmp.data(), int(tmp.size() / 2)); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    });
    fallback.detach();
  }
};
static Mixer& mixer() { static Mixer m; return m; }

// Movie soundtrack: interleaved stereo float samples queued for the mixer (bounded to ~2 s).
void audio_movie_push(const float* interleaved, int frames, int rate) {
  Mixer& m = mixer();
  std::lock_guard<std::mutex> lk(m.mx);
  m.movie_rate = rate;
  if (m.movie_q.size() < size_t(rate) * 4) m.movie_q.insert(m.movie_q.end(), interleaved, interleaved + size_t(frames) * 2);
}
void audio_movie_clear() { std::lock_guard<std::mutex> lk(mixer().mx); mixer().movie_q.clear(); mixer().movie_pos = 0; }
void audio_ensure_started() { mixer().start(); }

static Buf* buf_of(Runtime& rt, uint32_t self) {  // caller holds no lock; returns pointer valid while the object lives
  uint32_t id = com_user0(rt, self);
  if (id == 0) return &mixer().primary;
  auto it = mixer().bufs.find(id);
  return it == mixer().bufs.end() ? nullptr : it->second.get();
}

static uint32_t create(Runtime& rt) {
  mixer().base = rt.g.ptr(0);
  mixer().start();
  rt.g.at<uint32_t>(rt.arg(1)) = com_new(rt, "IDirectSound8");
  return DS_OK;
}
static ApiReg ds_create("dsound!#1", 3, create);
static ApiReg ds_create8("dsound!#11", 3, create);
API("dsound", DirectSoundCreate, 3) { return create(rt); });
API("dsound", DirectSoundCreate8, 3) { return create(rt); });

static bool iid_is(Runtime& rt, uint32_t iid, uint32_t d0) { return rt.g.at<uint32_t>(iid) == d0; }

// ---- IDirectSound8 ------------------------------------------------------------------------------------------
COM_METHOD("dsound", IDirectSound8, QueryInterface, 2) {
  if (iid_is(rt, rt.arg(1), 0x279AFA83) || iid_is(rt, rt.arg(1), 0x279AFA83 + 0) || iid_is(rt, rt.arg(1), 0xC50A7E93)) {
    rt.g.at<uint32_t>(rt.arg(2)) = rt.arg(0); rt.g.at<uint32_t>(rt.arg(0) + 4)++; return DS_OK;
  }
  rt.g.at<uint32_t>(rt.arg(2)) = 0; return DSERR_NOINTERFACE;
});
COM_METHOD("dsound", IDirectSound8, GetCaps, 1) {
  uint32_t p = rt.arg(1), sz = rt.g.at<uint32_t>(p);
  if (sz < 96) return DSERR_INVALIDPARAM;
  memset(rt.g.ptr(p + 4), 0, sz - 4);
  auto u = [&](int off, uint32_t v) { rt.g.at<uint32_t>(p + off) = v; };
  u(4, 0x2 | 0x4 | 0x8 | 0x10 | 0x40 | 0x100 | 0x200 | 0x400 | 0x800);  // stereo/mono 8/16-bit, continuous rate, certified
  u(8, 100); u(12, 200000);                                              // secondary sample rate range
  u(16, 1);                                                              // primary buffers
  u(20, 64); u(24, 64); u(28, 64); u(32, 64); u(36, 64); u(40, 64);      // hw mixing: max/free all/static/streaming
  u(44, 64); u(48, 64); u(52, 64); u(56, 64); u(60, 64); u(64, 64);      // hw 3D: max/free all/static/streaming
  u(68, 32u << 20); u(72, 32u << 20); u(76, 32u << 20);                  // total/free/contiguous hw memory
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound8, SetCooperativeLevel, 2) { return DS_OK; });
COM_METHOD("dsound", IDirectSound8, Compact, 0) { return DS_OK; });
COM_METHOD("dsound", IDirectSound8, GetSpeakerConfig, 1) { rt.g.at<uint32_t>(rt.arg(1)) = 4; return DS_OK; });  // DSSPEAKER_STEREO
COM_METHOD("dsound", IDirectSound8, SetSpeakerConfig, 1) { return DS_OK; });
COM_METHOD("dsound", IDirectSound8, Initialize, 1) { return DS_OK; });
COM_METHOD("dsound", IDirectSound8, VerifyCertification, 1) { if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = 0; return DS_OK; });

static uint32_t new_buffer_obj(Runtime& rt, uint32_t id) { return com_new(rt, "IDirectSoundBuffer8", id); }

COM_METHOD("dsound", IDirectSound8, CreateSoundBuffer, 3) {
  uint32_t d = rt.arg(1);
  if (!d || rt.g.at<uint32_t>(d) < 20) return DSERR_INVALIDPARAM;
  uint32_t flags = rt.g.at<uint32_t>(d + 4), bytes = rt.g.at<uint32_t>(d + 8), wf = rt.g.at<uint32_t>(d + 16);
  Mixer& m = mixer();
  std::lock_guard<std::mutex> lk(m.mx);
  if (flags & DSBCAPS_PRIMARY) {
    m.primary.primary = true; m.primary.flags = flags;
    rt.g.at<uint32_t>(rt.arg(2)) = new_buffer_obj(rt, 0);
    return DS_OK;
  }
  if (!wf || !bytes) return DSERR_INVALIDPARAM;
  auto b = std::make_unique<Buf>();
  b->flags = flags; b->size = bytes;
  b->ch = rt.g.at<uint16_t>(wf + 2); b->rate = rt.g.at<uint32_t>(wf + 4); b->bits = rt.g.at<uint16_t>(wf + 14);
  if (rt.g.at<uint16_t>(wf) != 1 || !b->ch || b->ch > 2 || (b->bits != 8 && b->bits != 16)) {
    fprintf(stderr, "[dsound] unsupported buffer format tag=%u ch=%u bits=%u\n", rt.g.at<uint16_t>(wf), b->ch, b->bits);
    return DSERR_INVALIDPARAM;
  }
  b->mem = std::make_shared<Mem>(&rt, bytes);
  uint32_t id = m.next_id++;
  m.bufs[id] = std::move(b);
  rt.g.at<uint32_t>(rt.arg(2)) = new_buffer_obj(rt, id);
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound8, DuplicateSoundBuffer, 2) {
  Mixer& m = mixer();
  std::lock_guard<std::mutex> lk(m.mx);
  Buf* src = buf_of(rt, rt.arg(1));
  if (!src || src->primary) return DSERR_INVALIDPARAM;
  auto b = std::make_unique<Buf>(*src);
  b->playing = false; b->pos = 0;
  uint32_t id = m.next_id++;
  m.bufs[id] = std::move(b);
  rt.g.at<uint32_t>(rt.arg(2)) = new_buffer_obj(rt, id);
  return DS_OK;
});

// ---- IDirectSoundBuffer8 ------------------------------------------------------------------------------------
static uint32_t release_buffer(Runtime& rt, uint32_t self) {
  uint32_t& rc = rt.g.at<uint32_t>(self + 4);
  if (!rc) return 0;
  if (--rc) return rc;
  uint32_t id = com_user0(rt, self);
  if (id) { std::lock_guard<std::mutex> lk(mixer().mx); mixer().bufs.erase(id); }
  return 0;
}
COM_METHOD("dsound", IDirectSoundBuffer8, Release, 0) { return release_buffer(rt, rt.arg(0)); });
COM_METHOD("dsound", IDirectSoundBuffer8, QueryInterface, 2) {
  uint32_t self = rt.arg(0), d0 = rt.g.at<uint32_t>(rt.arg(1)), out = rt.arg(2);
  Buf* b = buf_of(rt, self);
  rt.g.at<uint32_t>(out) = 0;
  if (!b) return DSERR_NOINTERFACE;
  if (d0 == 0x6825a449 || d0 == 0x279AFA85) { rt.g.at<uint32_t>(out) = self; rt.g.at<uint32_t>(self + 4)++; return DS_OK; }
  if (d0 == 0x279AFA86 && (b->flags & DSBCAPS_CTRL3D)) {  // IDirectSound3DBuffer
    rt.g.at<uint32_t>(self + 4)++;  // the sub-object keeps the buffer alive
    rt.g.at<uint32_t>(out) = com_new(rt, "IDirectSound3DBuffer", com_user0(rt, self), self);
    return DS_OK;
  }
  if (d0 == 0x279AFA84 && b->primary) { rt.g.at<uint32_t>(out) = com_new(rt, "IDirectSound3DListener"); return DS_OK; }
  return DSERR_NOINTERFACE;  // IDirectSoundNotify, IKsPropertySet (EAX), ...
});
COM_METHOD("dsound", IDirectSoundBuffer8, GetCaps, 1) {
  Buf* b = buf_of(rt, rt.arg(0)); uint32_t p = rt.arg(1);
  if (!b || rt.g.at<uint32_t>(p) < 20) return DSERR_INVALIDPARAM;
  rt.g.at<uint32_t>(p + 4) = b->flags; rt.g.at<uint32_t>(p + 8) = b->size; rt.g.at<uint32_t>(p + 12) = 0; rt.g.at<uint32_t>(p + 16) = 0;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, GetCurrentPosition, 2) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  uint32_t play = uint32_t(b->pos) * b->frame_bytes();
  if (b->size) play %= b->size;
  uint32_t lead = std::min<uint32_t>(b->playing ? (b->freq ? b->freq : b->rate) / 50 * b->frame_bytes() : 0, b->size);
  if (rt.arg(1)) rt.g.at<uint32_t>(rt.arg(1)) = play;
  if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = b->size ? (play + lead) % b->size : 0;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, GetFormat, 3) {
  Buf* b = buf_of(rt, rt.arg(0)); uint32_t p = rt.arg(1), sz = rt.arg(2);
  if (!b) return DSERR_INVALIDPARAM;
  uint32_t rate = b->primary ? kOutRate : b->rate; uint16_t ch = b->primary ? 2 : b->ch, bits = b->primary ? 16 : b->bits;
  if (p && sz >= 16) {
    rt.g.at<uint16_t>(p) = 1; rt.g.at<uint16_t>(p + 2) = ch; rt.g.at<uint32_t>(p + 4) = rate;
    rt.g.at<uint32_t>(p + 8) = rate * ch * (bits / 8); rt.g.at<uint16_t>(p + 12) = ch * (bits / 8); rt.g.at<uint16_t>(p + 14) = bits;
    if (sz >= 18) rt.g.at<uint16_t>(p + 16) = 0;
  }
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = 18;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, GetVolume, 1) { Buf* b = buf_of(rt, rt.arg(0)); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = uint32_t(b->vol); return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, GetPan, 1) { Buf* b = buf_of(rt, rt.arg(0)); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = uint32_t(b->pan); return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, GetFrequency, 1) { Buf* b = buf_of(rt, rt.arg(0)); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = b->freq ? b->freq : b->rate; return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, GetStatus, 1) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  uint32_t s = (b->playing ? 1 : 0) | (b->playing && b->looping ? 4 : 0) | ((b->flags & DSBCAPS_LOCHARDWARE) ? 8 : 0x10);
  rt.g.at<uint32_t>(rt.arg(1)) = s;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, Initialize, 2) { return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, Lock, 7) {
  Buf* b = buf_of(rt, rt.arg(0));
  uint32_t off = rt.arg(1), bytes = rt.arg(2), p1 = rt.arg(3), n1 = rt.arg(4), p2 = rt.arg(5), n2 = rt.arg(6), flags = rt.arg(7);
  if (!b || b->primary || !b->mem) return DSERR_INVALIDPARAM;
  if (flags & 2) { off = 0; bytes = b->size; }
  if (off >= b->size || bytes > b->size) return DSERR_INVALIDPARAM;
  uint32_t first = std::min(bytes, b->size - off), rest = bytes - first;
  if (p1) rt.g.at<uint32_t>(p1) = b->mem->addr + off;
  if (n1) rt.g.at<uint32_t>(n1) = first;
  if (p2) rt.g.at<uint32_t>(p2) = rest ? b->mem->addr : 0;
  if (n2) rt.g.at<uint32_t>(n2) = rest;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, Unlock, 4) { return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, Play, 3) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  static const bool alog = getenv("GTA_AUDIO_LOG") != nullptr;
  if (alog && !b->primary) fprintf(stderr, "[audio] ds_play id=%u %u bytes %uHz %uch%s vol=%d 3d=%d%s\n", com_user0(rt, rt.arg(0)), b->size, b->freq ? b->freq : b->rate, b->ch,
                                   (rt.arg(3) & 1) ? " loop" : "", b->vol, (b->flags & DSBCAPS_CTRL3D) ? (int)b->mode3d : -1, (b->flags & DSBCAPS_CTRL3D) ? "" : "");
  if (!b->primary) { b->playing = true; b->looping = rt.arg(3) & 1; }
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, Stop, 0) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  b->playing = false;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, SetCurrentPosition, 1) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b || b->primary || !b->frame_bytes()) return DSERR_INVALIDPARAM;
  b->pos = rt.arg(1) / b->frame_bytes();
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, SetFormat, 1) { return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, SetVolume, 1) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  int v = int32_t(rt.arg(1));
  if (v > 0 || v < -10000) return DSERR_INVALIDPARAM;
  b->vol = v;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, SetPan, 1) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  if (!b) return DSERR_INVALIDPARAM;
  int v = int32_t(rt.arg(1));
  if (v < -10000 || v > 10000) return DSERR_INVALIDPARAM;
  b->pan = v;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, SetFrequency, 1) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = buf_of(rt, rt.arg(0));
  uint32_t f = rt.arg(1);
  if (!b || (f && (f < 100 || f > 200000))) return DSERR_INVALIDPARAM;
  b->freq = f;
  return DS_OK;
});
COM_METHOD("dsound", IDirectSoundBuffer8, Restore, 0) { return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, SetFX, 3) { return rt.arg(1) ? DSERR_UNSUPPORTED : DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, AcquireResources, 3) { return DS_OK; });
COM_METHOD("dsound", IDirectSoundBuffer8, GetObjectInPath, 4) { return DSERR_UNSUPPORTED; });

// ---- IDirectSound3DBuffer -----------------------------------------------------------------------------------
static Buf* b3_of(Runtime& rt) { return buf_of(rt, rt.arg(0)); }
COM_METHOD("dsound", IDirectSound3DBuffer, Release, 0) {
  uint32_t self = rt.arg(0);
  uint32_t& rc = rt.g.at<uint32_t>(self + 4);
  if (!rc) return 0;
  if (--rc) return rc;
  release_buffer(rt, com_user1(rt, self));  // drop the reference on the parent buffer
  return 0;
});
COM_METHOD("dsound", IDirectSound3DBuffer, QueryInterface, 2) {
  uint32_t self = rt.arg(0);
  uint32_t parent = com_user1(rt, self);
  rt.g.at<uint32_t>(rt.arg(2)) = 0;
  uint32_t d0 = rt.g.at<uint32_t>(rt.arg(1));
  if (d0 == 0x279AFA86) { rt.g.at<uint32_t>(rt.arg(2)) = self; rt.g.at<uint32_t>(self + 4)++; return DS_OK; }
  if (d0 == 0x6825a449 || d0 == 0x279AFA85) { rt.g.at<uint32_t>(rt.arg(2)) = parent; rt.g.at<uint32_t>(parent + 4)++; return DS_OK; }
  return DSERR_NOINTERFACE;
});
COM_METHOD("dsound", IDirectSound3DBuffer, SetPosition, 4) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  for (int i = 0; i < 3; i++) b->p3[i] = fl(rt.arg(1 + i));
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DBuffer, GetPosition, 1) { Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM; for (int i = 0; i < 3; i++) rt.g.at<uint32_t>(rt.arg(1) + 4 * i) = bf(b->p3[i]); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetMinDistance, 2) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  b->min_d = std::max(fl(rt.arg(1)), 1e-4f);
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DBuffer, SetMaxDistance, 2) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  b->max_d = fl(rt.arg(1));
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DBuffer, GetMinDistance, 1) { Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = bf(b->min_d); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, GetMaxDistance, 1) { Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = bf(b->max_d); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetMode, 2) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  b->mode3d = rt.arg(1);
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DBuffer, GetMode, 1) { Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM; rt.g.at<uint32_t>(rt.arg(1)) = b->mode3d; return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetVelocity, 4) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, GetVelocity, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 12); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetConeAngles, 3) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, GetConeAngles, 2) { rt.g.at<uint32_t>(rt.arg(1)) = 360; rt.g.at<uint32_t>(rt.arg(2)) = 360; return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetConeOrientation, 4) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, GetConeOrientation, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 12); rt.g.at<uint32_t>(rt.arg(1) + 8) = bf(1.f); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetConeOutsideVolume, 2) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, GetConeOutsideVolume, 1) { rt.g.at<uint32_t>(rt.arg(1)) = 0; return DS_OK; });
COM_METHOD("dsound", IDirectSound3DBuffer, SetAllParameters, 2) {  // DS3DBUFFER: size, pos[3], vel[3], insideCone, outsideCone, coneOrient[3], coneOutsideVol, min, max, mode
  std::lock_guard<std::mutex> lk(mixer().mx);
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  uint32_t p = rt.arg(1);
  for (int i = 0; i < 3; i++) b->p3[i] = fl(rt.g.at<uint32_t>(p + 4 + 4 * i));
  b->min_d = std::max(fl(rt.g.at<uint32_t>(p + 52)), 1e-4f); b->max_d = fl(rt.g.at<uint32_t>(p + 56)); b->mode3d = rt.g.at<uint32_t>(p + 60);
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DBuffer, GetAllParameters, 1) {
  Buf* b = b3_of(rt); if (!b) return DSERR_INVALIDPARAM;
  uint32_t p = rt.arg(1);
  memset(rt.g.ptr(p + 4), 0, 60);
  for (int i = 0; i < 3; i++) rt.g.at<uint32_t>(p + 4 + 4 * i) = bf(b->p3[i]);
  rt.g.at<uint32_t>(p + 28) = 360; rt.g.at<uint32_t>(p + 32) = 360; rt.g.at<uint32_t>(p + 52) = bf(b->min_d); rt.g.at<uint32_t>(p + 56) = bf(b->max_d);
  rt.g.at<uint32_t>(p + 60) = b->mode3d;
  return DS_OK;
});

// ---- IDirectSound3DListener ---------------------------------------------------------------------------------
COM_METHOD("dsound", IDirectSound3DListener, QueryInterface, 2) {
  rt.g.at<uint32_t>(rt.arg(2)) = 0;
  if (rt.g.at<uint32_t>(rt.arg(1)) == 0x279AFA84) { rt.g.at<uint32_t>(rt.arg(2)) = rt.arg(0); rt.g.at<uint32_t>(rt.arg(0) + 4)++; return DS_OK; }
  return DSERR_NOINTERFACE;
});
COM_METHOD("dsound", IDirectSound3DListener, SetPosition, 4) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  for (int i = 0; i < 3; i++) mixer().lis.pos[i] = fl(rt.arg(1 + i));
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DListener, GetPosition, 1) { for (int i = 0; i < 3; i++) rt.g.at<uint32_t>(rt.arg(1) + 4 * i) = bf(mixer().lis.pos[i]); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, SetOrientation, 7) {
  std::lock_guard<std::mutex> lk(mixer().mx);
  for (int i = 0; i < 3; i++) { mixer().lis.front[i] = fl(rt.arg(1 + i)); mixer().lis.top[i] = fl(rt.arg(4 + i)); }
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DListener, GetOrientation, 2) {
  for (int i = 0; i < 3; i++) { rt.g.at<uint32_t>(rt.arg(1) + 4 * i) = bf(mixer().lis.front[i]); rt.g.at<uint32_t>(rt.arg(2) + 4 * i) = bf(mixer().lis.top[i]); }
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DListener, SetRolloffFactor, 2) { std::lock_guard<std::mutex> lk(mixer().mx); mixer().lis.rolloff = fl(rt.arg(1)); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, GetRolloffFactor, 1) { rt.g.at<uint32_t>(rt.arg(1)) = bf(mixer().lis.rolloff); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, SetDopplerFactor, 2) { mixer().lis.doppler = fl(rt.arg(1)); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, GetDopplerFactor, 1) { rt.g.at<uint32_t>(rt.arg(1)) = bf(mixer().lis.doppler); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, SetDistanceFactor, 2) { mixer().lis.distance = fl(rt.arg(1)); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, GetDistanceFactor, 1) { rt.g.at<uint32_t>(rt.arg(1)) = bf(mixer().lis.distance); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, SetVelocity, 4) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, GetVelocity, 1) { memset(rt.g.ptr(rt.arg(1)), 0, 12); return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, CommitDeferredSettings, 0) { return DS_OK; });
COM_METHOD("dsound", IDirectSound3DListener, SetAllParameters, 2) {  // DS3DLISTENER: size, pos[3], vel[3], front[3], top[3], distance, doppler, rolloff
  std::lock_guard<std::mutex> lk(mixer().mx);
  uint32_t p = rt.arg(1); Listener& L = mixer().lis;
  for (int i = 0; i < 3; i++) { L.pos[i] = fl(rt.g.at<uint32_t>(p + 4 + 4 * i)); L.front[i] = fl(rt.g.at<uint32_t>(p + 28 + 4 * i)); L.top[i] = fl(rt.g.at<uint32_t>(p + 40 + 4 * i)); }
  L.distance = fl(rt.g.at<uint32_t>(p + 52)); L.rolloff = fl(rt.g.at<uint32_t>(p + 56)); L.doppler = fl(rt.g.at<uint32_t>(p + 60));
  return DS_OK;
});
COM_METHOD("dsound", IDirectSound3DListener, GetAllParameters, 1) {
  uint32_t p = rt.arg(1); Listener& L = mixer().lis;
  memset(rt.g.ptr(p + 4), 0, 60);
  for (int i = 0; i < 3; i++) { rt.g.at<uint32_t>(p + 4 + 4 * i) = bf(L.pos[i]); rt.g.at<uint32_t>(p + 28 + 4 * i) = bf(L.front[i]); rt.g.at<uint32_t>(p + 40 + 4 * i) = bf(L.top[i]); }
  rt.g.at<uint32_t>(p + 52) = bf(L.distance); rt.g.at<uint32_t>(p + 56) = bf(L.rolloff); rt.g.at<uint32_t>(p + 60) = bf(L.doppler);
  return DS_OK;
});

// eax.dll #6 = EAXDirectSoundCreate(guid, ppDS, outer): the game's only DirectSound entry point. We return plain DirectSound
// (no EAX property sets: QueryInterface for IKsPropertySet fails and the game continues without reverb).
static ApiReg eax_create("eax!#6", 3, create);

}  // namespace gta
