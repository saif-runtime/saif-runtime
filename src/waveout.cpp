// winmm waveOut on an SDL audio stream (GTASA.FPV's motor sound). Buffers are queued into the stream; waveout_tick() (from platform_pump) marks a WAVEHDR
// WHDR_DONE and signals the CALLBACK_EVENT once the device has consumed its data, like the real driver does. CALLBACK_FUNCTION/THREAD are not delivered.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>

#include "guest.h"
#include "platform.h"
#include "win32.h"

namespace gta {
namespace {

struct Pending { uint32_t hdr; uint64_t end; };
struct WaveOut {
  Runtime* rt = nullptr;
  SDL_AudioStream* stream = nullptr;
  uint32_t event = 0;       // CALLBACK_EVENT handle
  uint64_t pushed = 0;      // bytes handed to the stream
  uint32_t bytes_per_frame = 4, rate = 44100;
  std::deque<Pending> q;
};
std::map<uint32_t, WaveOut> g_out;
uint32_t g_next = 0x7a01;

void complete(WaveOut& w, uint32_t hdr) {
  uint32_t& flags = w.rt->g.at<uint32_t>(hdr + 16);
  flags = (flags & ~0x10u) | 1u;   // clear WHDR_INQUEUE, set WHDR_DONE
  if (w.event) if (KObj* o = w32().get(w.event)) o->signaled = true;
}

}  // namespace

void waveout_tick() {
  for (auto& [h, w] : g_out) {
    if (!w.stream || w.q.empty()) continue;
    uint64_t consumed = w.pushed - uint64_t(SDL_GetAudioStreamQueued(w.stream));
    while (!w.q.empty() && consumed >= w.q.front().end) { complete(w, w.q.front().hdr); w.q.pop_front(); }
  }
}

// MMRESULT waveOutOpen(HWAVEOUT*, UINT dev, const WAVEFORMATEX*, DWORD_PTR cb, DWORD_PTR inst, DWORD flags)
API("winmm", waveOutOpen, 6) {
  uint32_t out = rt.arg(0), fmt = rt.arg(2), flags = rt.arg(5);
  if (!fmt) return 11;   // MMSYSERR_INVALPARAM
  uint16_t tag = rt.g.at<uint16_t>(fmt), ch = rt.g.at<uint16_t>(fmt + 2), bits = rt.g.at<uint16_t>(fmt + 14);
  uint32_t rate = rt.g.at<uint32_t>(fmt + 4);
  SDL_AudioFormat sf = tag == 3 ? SDL_AUDIO_F32 : bits == 8 ? SDL_AUDIO_U8 : bits == 32 ? SDL_AUDIO_S32 : SDL_AUDIO_S16;
  if ((tag != 1 && tag != 3 && tag != 0xfffe) || !ch || ch > 8 || !rate) return 32;   // WAVERR_BADFORMAT
  if (flags & 0x8) return 0;   // WAVE_FORMAT_QUERY
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return 4;   // MMSYSERR_NODRIVER
  SDL_AudioSpec spec{sf, ch, int(rate)};
  SDL_AudioStream* st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!st) { fprintf(stderr, "[waveout] open failed: %s\n", SDL_GetError()); return 4; }
  SDL_ResumeAudioStreamDevice(st);
  WaveOut w; w.rt = &rt; w.stream = st; w.bytes_per_frame = ch * (bits ? bits / 8 : 2); w.rate = rate;
  if ((flags & 0x70000) == 0x50000) w.event = rt.arg(3);   // CALLBACK_EVENT
  uint32_t h = g_next++;
  g_out[h] = std::move(w);
  if (out) rt.g.at<uint32_t>(out) = h;
  fprintf(stderr, "[waveout] open %u Hz %u ch %u-bit (tag %u)\n", rate, ch, bits, tag);
  return 0;
});
API("winmm", waveOutPrepareHeader, 3) { rt.g.at<uint32_t>(rt.arg(1) + 16) |= 2; return 0; });
API("winmm", waveOutUnprepareHeader, 3) { rt.g.at<uint32_t>(rt.arg(1) + 16) &= ~2u; return 0; });
API("winmm", waveOutWrite, 3) {
  auto it = g_out.find(rt.arg(0)); uint32_t hdr = rt.arg(1);
  if (it == g_out.end()) return 5;   // MMSYSERR_INVALHANDLE
  WaveOut& w = it->second;
  uint32_t data = rt.g.at<uint32_t>(hdr), len = rt.g.at<uint32_t>(hdr + 4);
  uint32_t& flags = rt.g.at<uint32_t>(hdr + 16);
  flags = (flags & ~1u) | 0x10;
  SDL_PutAudioStreamData(w.stream, rt.g.ptr(data), int(len));
  w.pushed += len;
  w.q.push_back({hdr, w.pushed});
  return 0;
});
API("winmm", waveOutReset, 1) {
  auto it = g_out.find(rt.arg(0));
  if (it == g_out.end()) return 5;
  WaveOut& w = it->second;
  SDL_ClearAudioStream(w.stream);
  w.pushed = 0;
  while (!w.q.empty()) { complete(w, w.q.front().hdr); w.q.pop_front(); }
  return 0;
});
API("winmm", waveOutClose, 1) {
  auto it = g_out.find(rt.arg(0));
  if (it == g_out.end()) return 5;
  SDL_DestroyAudioStream(it->second.stream);
  g_out.erase(it);
  return 0;
});

}  // namespace gta
