// Minimal DirectShow: a filter graph facade that plays the game's .mpg movies. RenderFile loads the file, Run starts a pl_mpeg
// decoder that is advanced from platform_pump() (every PeekMessage): video frames go to the Metal window via Gfx::present_image,
// MP2 audio goes to the mixer, and the end of the movie is reported as EC_COMPLETE through the notify window message.
#include <chrono>
#include <cstdio>
#include <vector>

#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"

#include "com.h"
#include "d3d9.h"
#include "platform.h"

namespace gta {

static ComDef IGraphBuilder("quartz", "IGraphBuilder", {
  "QueryInterface", "AddRef", "Release", "AddFilter", "RemoveFilter", "EnumFilters", "FindFilterByName", "ConnectDirect", "Reconnect",
  "Disconnect", "SetDefaultSyncSource", "Connect", "Render", "RenderFile", "AddSourceFilter", "SetLogFile", "Abort", "ShouldOperationContinue"});
static ComDef IMediaControl("quartz", "IMediaControl", {
  "QueryInterface", "AddRef", "Release", "GetTypeInfoCount", "GetTypeInfo", "GetIDsOfNames", "Invoke", "Run", "Pause", "Stop", "GetState",
  "RenderFile", "AddSourceFilter", "get_FilterCollection", "get_RegFilterCollection", "StopWhenReady"});
static ComDef IMediaEventEx("quartz", "IMediaEventEx", {
  "QueryInterface", "AddRef", "Release", "GetTypeInfoCount", "GetTypeInfo", "GetIDsOfNames", "Invoke", "GetEventHandle", "GetEvent", "WaitForCompletion", "CancelDefaultHandling", "RestoreDefaultHandling",
  "FreeEventParams", "SetNotifyWindow", "SetNotifyFlags", "GetNotifyFlags"});
static ComDef IBasicAudio("quartz", "IBasicAudio", {
  "QueryInterface", "AddRef", "Release", "GetTypeInfoCount", "GetTypeInfo", "GetIDsOfNames", "Invoke", "put_Volume", "get_Volume", "put_Balance", "get_Balance"});
static ComDef IMediaSeeking("quartz", "IMediaSeeking", {"QueryInterface", "AddRef", "Release"});  // the game only queries and releases it
static ComDef IVideoWindow("quartz", "IVideoWindow", {
  "QueryInterface", "AddRef", "Release", "GetTypeInfoCount", "GetTypeInfo", "GetIDsOfNames", "Invoke", "put_Caption", "get_Caption", "put_WindowStyle",
  "get_WindowStyle", "put_WindowStyleEx", "get_WindowStyleEx", "put_AutoShow", "get_AutoShow", "put_WindowState", "get_WindowState",
  "put_BackgroundPalette", "get_BackgroundPalette", "put_Visible", "get_Visible", "put_Left", "get_Left", "put_Width", "get_Width", "put_Top",
  "get_Top", "put_Height", "get_Height", "put_Owner", "get_Owner", "put_MessageDrain", "get_MessageDrain", "get_BorderColor", "put_BorderColor",
  "get_FullScreenMode", "put_FullScreenMode", "SetWindowForeground", "NotifyOwnerMessage", "SetWindowPosition", "GetWindowPosition",
  "GetMinIdealImageSize", "GetMaxIdealImageSize", "GetRestorePosition", "HideCursor", "IsCursorHidden"});

static uint32_t g_notify_msg = 0;
static bool g_event_pending = false, g_running = false;

// ---- movie playback ----------------------------------------------------------------------------------------
static std::vector<uint8_t> g_movie_data;
static plm_t* g_plm = nullptr;
static std::vector<uint8_t> g_rgba;
static bool g_have_frame = false;
static std::chrono::steady_clock::time_point g_last_tick, g_start_tick;
static double g_played = 0;

static void movie_close() {
  if (g_plm) { plm_destroy(g_plm); g_plm = nullptr; }
  g_movie_data.clear(); g_movie_data.shrink_to_fit();
  audio_movie_clear();
}
static void on_video(plm_t*, plm_frame_t* f, void*) {
  g_rgba.resize(size_t(f->width) * f->height * 4);
  plm_frame_to_rgba(f, g_rgba.data(), int(f->width) * 4);
  g_have_frame = true;
}
static void on_audio(plm_t*, plm_samples_t* s, void*) {
  audio_movie_push(s->interleaved, int(s->count), plm_get_samplerate(g_plm));
}
static void movie_finished() {
  g_running = false; g_event_pending = true;
  if (g_notify_msg) win_post_message(g_notify_msg, 0, 0);
}
void dshow_tick() {
  if (!g_plm || !g_running) return;
  auto now = std::chrono::steady_clock::now();
  double dt = std::chrono::duration<double>(now - g_last_tick).count();
  g_last_tick = now;
  if (dt > 0.1) dt = 0.1;
  g_have_frame = false; g_played += dt;
  plm_decode(g_plm, dt);
  if (g_have_frame) gfx()->present_image(g_rgba.data(), uint32_t(plm_get_width(g_plm)), uint32_t(plm_get_height(g_plm)));
  if (plm_has_ended(g_plm)) { fprintf(stderr, "[dshow] movie finished\n"); movie_finished(); }
}

// All five interfaces answer QueryInterface by IID (first dword) with a fresh object of the requested interface.
static uint32_t ds_qi(Runtime& rt) {
  uint32_t d0 = rt.g.at<uint32_t>(rt.arg(1));
  const char* name = d0 == 0x56a868b1 ? "IMediaControl" : d0 == 0x56a868c0 || d0 == 0x56a868b6 ? "IMediaEventEx" :
                     d0 == 0x56a868b4 ? "IVideoWindow" : d0 == 0x56a868b3 ? "IBasicAudio" : d0 == 0x36b73880 ? "IMediaSeeking" : nullptr;
  if (!name) return 0x80004002;  // E_NOINTERFACE
  rt.g.at<uint32_t>(rt.arg(2)) = com_new(rt, name);
  return 0;
}
COM_METHOD("quartz", IGraphBuilder, QueryInterface, 2) { return ds_qi(rt); });
COM_METHOD("quartz", IMediaControl, QueryInterface, 2) { return ds_qi(rt); });
COM_METHOD("quartz", IMediaEventEx, QueryInterface, 2) { return ds_qi(rt); });
COM_METHOD("quartz", IBasicAudio, QueryInterface, 2) { return ds_qi(rt); });
COM_METHOD("quartz", IVideoWindow, QueryInterface, 2) { return ds_qi(rt); });
COM_METHOD("quartz", IMediaSeeking, QueryInterface, 2) { return ds_qi(rt); });

COM_METHOD("quartz", IGraphBuilder, RenderFile, 2) {
  std::string path;
  for (uint32_t p = rt.arg(1); rt.g.at<uint16_t>(p); p += 2) path += char(rt.g.at<uint16_t>(p));
  movie_close();
  std::string host = rt.vfs.resolve_read(path);
  FILE* f = host.empty() ? nullptr : fopen(host.c_str(), "rb");
  if (!f) { fprintf(stderr, "[dshow] RenderFile %s: not found\n", path.c_str()); return 0x80040216; }  // VFW_E_NOT_FOUND
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  g_movie_data.resize(size_t(n));
  if (fread(g_movie_data.data(), 1, size_t(n), f) != size_t(n)) { fclose(f); movie_close(); return 0x80040216; }
  fclose(f);
  g_plm = plm_create_with_memory(g_movie_data.data(), g_movie_data.size(), 0);
  if (!g_plm) { fprintf(stderr, "[dshow] RenderFile %s: not an MPEG stream\n", path.c_str()); movie_close(); return 0x80040265; }
  plm_set_loop(g_plm, 0);
  plm_set_video_decode_callback(g_plm, on_video, nullptr);
  plm_set_audio_decode_callback(g_plm, on_audio, nullptr);
  plm_set_audio_enabled(g_plm, 1);
  audio_ensure_started();
  fprintf(stderr, "[dshow] playing %s (%dx%d, %.1f fps, %d Hz audio)\n", path.c_str(), plm_get_width(g_plm), plm_get_height(g_plm), plm_get_framerate(g_plm), plm_get_samplerate(g_plm));
  return 0;
});
COM_METHOD("quartz", IMediaControl, Run, 0) {
  g_running = true; g_event_pending = false;
  fprintf(stderr, "[dshow] Run (from 0x%08x)\n", rt.g.at<uint32_t>(rt.cpu().esp()));
  g_last_tick = g_start_tick = std::chrono::steady_clock::now(); g_played = 0;
  if (!g_plm) movie_finished();  // nothing to play (file missing): complete immediately so the game moves on
  return 0;
});
COM_METHOD("quartz", IMediaControl, Pause, 0) { return 0; });
COM_METHOD("quartz", IMediaControl, Stop, 0) { fprintf(stderr, "[dshow] Stop (from 0x%08x) after %.1f s of playback\n", rt.g.at<uint32_t>(rt.cpu().esp()), g_played); g_running = false; movie_close(); return 0; });
COM_METHOD("quartz", IMediaControl, GetState, 2) { if (rt.arg(2)) rt.g.at<uint32_t>(rt.arg(2)) = g_running ? 2 : 0; return 0; });
COM_METHOD("quartz", IMediaEventEx, SetNotifyWindow, 3) { g_notify_msg = rt.arg(2); return 0; });
COM_METHOD("quartz", IMediaEventEx, GetEvent, 4) {
  if (!g_event_pending) return 0x80040227;  // VFW_E_TIMEOUT
  g_event_pending = false;
  rt.g.at<uint32_t>(rt.arg(1)) = 1;  // EC_COMPLETE
  rt.g.at<uint32_t>(rt.arg(2)) = 0; rt.g.at<uint32_t>(rt.arg(3)) = 0;
  return 0;
});
COM_METHOD("quartz", IMediaEventEx, FreeEventParams, 3) { return 0; });
COM_METHOD("quartz", IMediaEventEx, CancelDefaultHandling, 1) { return 0; });
COM_METHOD("quartz", IMediaEventEx, RestoreDefaultHandling, 1) { return 0; });
COM_METHOD("quartz", IMediaEventEx, SetNotifyFlags, 1) { return 0; });
// IVideoWindow / IBasicAudio setters take one argument each.
#define DS_ONE(iface, m) COM_METHOD("quartz", iface, m, 1) { return 0; });
DS_ONE(IBasicAudio, put_Volume) DS_ONE(IBasicAudio, put_Balance)
DS_ONE(IVideoWindow, put_WindowStyle) DS_ONE(IVideoWindow, put_WindowStyleEx) DS_ONE(IVideoWindow, put_AutoShow)
DS_ONE(IVideoWindow, put_Visible) DS_ONE(IVideoWindow, put_Owner) DS_ONE(IVideoWindow, put_MessageDrain)
DS_ONE(IVideoWindow, put_FullScreenMode) DS_ONE(IVideoWindow, put_WindowState) DS_ONE(IVideoWindow, HideCursor)
// The video window geometry is remembered so mods that scale the movie (Widescreen Fix reads it back) see what the game set.
static int32_t g_vw[4];   // left, top, width, height
#define DS_VW(name, idx) COM_METHOD("quartz", IVideoWindow, put_##name, 1) { g_vw[idx] = int32_t(rt.arg(1)); return 0; }); \
                         COM_METHOD("quartz", IVideoWindow, get_##name, 1) { if (rt.arg(1)) rt.g.at<int32_t>(rt.arg(1)) = g_vw[idx]; return 0; });
DS_VW(Left, 0) DS_VW(Top, 1) DS_VW(Width, 2) DS_VW(Height, 3)
COM_METHOD("quartz", IVideoWindow, SetWindowPosition, 4) { for (int i = 0; i < 4; i++) g_vw[i] = int32_t(rt.arg(1 + i)); return 0; });
COM_METHOD("quartz", IVideoWindow, GetWindowPosition, 4) { for (int i = 0; i < 4; i++) if (rt.arg(1 + i)) rt.g.at<int32_t>(rt.arg(1 + i)) = g_vw[i]; return 0; });
COM_METHOD("quartz", IVideoWindow, SetWindowForeground, 1) { return 0; });

uint32_t dshow_create(Runtime& rt, uint32_t clsid) {
  if (rt.g.at<uint32_t>(clsid) != 0xe436ebb3) return 0;  // CLSID_FilterGraph
  g_notify_msg = 0; g_event_pending = g_running = false;
  movie_close();
  return com_new(rt, "IGraphBuilder");
}

}  // namespace gta
