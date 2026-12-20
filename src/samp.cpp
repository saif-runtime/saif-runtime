// SA-MP client mode (docs/MULTIPLAYER.md). Off unless GTA_SAMP is set, so singleplayer is unchanged.
//   GTA_SAMP=<host>:<port>   load samp.dll into the guest and connect directly (samp.exe's "-c -h -p -n" command line)
//   GTA_SAMP_NAME=<nick>     player name (default Saif_Player)     GTA_SAMP_PASS=<pw>   server password
//   GTA_SAMP_DIR=<dir>       folder with samp.dll (set by the launcher); GTA_SAMP_SHARED_DIR=<dir> the shared files (samp.saa, SAMP/, fonts, bass.dll).
//                            Without them the latest client is downloaded into the Saif folder (if not there yet) and used
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "codepage.h"
#include "guest.h"
#include "jit.h"
#include "win32.h"

bool saif_samp_latest_client(std::string& dir, std::string& shared, std::string& error);   // samp_client.mm

namespace gta {

std::string& guest_cmdline() { static std::string s = "\"C:\\GTA\\gta_sa.exe\""; return s; }

bool samp_enabled() { return getenv("GTA_SAMP") != nullptr; }

static bool dir_has_client(const std::string& d) { struct stat st; return stat((d + "/samp.dll").c_str(), &st) == 0; }

// The client registers its own images, object definitions and scene with the game; with the stock exe they have to be listed in gta.dat.
// Serve a copy of data\\gta.dat with the SAMP entries added (the install and the overlay are not touched).
static bool write_samp_gta_dat(Runtime& rt, std::string& err) {
  std::string src = rt.vfs.find_ci(rt.game_dir, "/data/gta.dat");
  if (src.empty()) { err = "data/gta.dat not found in the game folder"; return false; }
  FILE* f = fopen(src.c_str(), "rb");
  if (!f) { err = "cannot read " + src; return false; }
  std::string text; char buf[1 << 14]; size_t k;
  while ((k = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, k);
  fclose(f);
  std::string out, line;
  bool imgs = false, ides = false;
  auto emit_imgs = [&] {
    imgs = true;
    if (const char* e = getenv("GTA_SAMP_IMGS")) { out += e; return; }   // experiment: e.g. "IMG SAMP\\SAMP.IMG\r\n"
    // only 8 archive slots exist (5 stock + PLAYER.IMG registered later): CUSTOM.IMG (a near-empty placeholder) is left out
    out += "IMG SAMP\\SAMP.IMG\r\nIMG SAMP\\SAMPCOL.IMG\r\n";
  };
  auto emit_ides = [&] { out += "IDE DATA\\SAIF_PEDS.IDE\r\nIDE SAMP\\SAMP.IDE\r\nIDE SAMP\\CUSTOM.IDE\r\n"; ides = true; };
  size_t pos = 0;
  while (pos < text.size()) {
    size_t e = text.find('\n', pos); if (e == std::string::npos) e = text.size() - 1;
    line = text.substr(pos, e - pos + 1); pos = e + 1;
    if (!imgs && line.compare(0, 4, "IMG ") == 0) emit_imgs();   // before the first IMG line
    if (!ides && line.compare(0, 4, "IPL ") == 0) emit_ides();   // object definitions before the first scene
    out += line;
  }
  if (!imgs) emit_imgs();
  if (!ides) emit_ides();
  out += "IPL SAMP\\SAMP.IPL\r\n";
  std::string dir = rt.save_dir + "/samp";
  mkdir(dir.c_str(), 0755);
  std::string dst = dir + "/gta.dat";
  FILE* o = fopen(dst.c_str(), "wb");
  if (!o) { err = "cannot write " + dst; return false; }
  fwrite(out.data(), 1, out.size(), o);
  fclose(o);
  rt.vfs.add_override("/gta/data/gta.dat", dst);
  // Skins SA-MP accepts (1, 2, 265-272) that the stock peds.ide does not define (the models are in gta3.img); without them the client reports
  // "SetPlayerSkin N isn't a valid ped model" and the player stays invisible. The client's own copy of this data is not reachable here.
  static const char* kPeds[][2] = {{"1", "truth"}, {"2", "maccer"}, {"265", "tenpen"}, {"266", "pulaski"}, {"267", "hern"}, {"268", "dwayne"}, {"269", "smoke"}, {"270", "sweet"}, {"271", "ryder"}, {"272", "forelli"}};
  std::string peds = "peds\r\n";
  for (auto& p : kPeds) peds += std::string(p[0]) + ", " + p[1] + ", " + p[1] + ", CIVMALE, STAT_STD_MISSION, man, 1FFF, 0, null, 9,9, PED_TYPE_SPC,0 ,0\r\n";
  peds += "end\r\n";
  std::string pdst = dir + "/saif_peds.ide";
  FILE* pf = fopen(pdst.c_str(), "wb");
  if (!pf) { err = "cannot write " + pdst; return false; }
  fwrite(peds.data(), 1, peds.size(), pf);
  fclose(pf);
  rt.vfs.add_override("/gta/data/saif_peds.ide", pdst);
  // Skins 290-299 are the stock "special character" slots (special01..special10); the script loads them by name, which the client never does,
  // so they got no streaming entry (cd position 0, size 0) and the first request read 24 MB over the streaming buffer. Name them after their
  // models in gta3.img so LoadCdDirectory links the files to the slots.
  if (std::string psrc = rt.vfs.find_ci(rt.game_dir, "/data/peds.ide"); !psrc.empty()) {
    static const char* kSpecial[] = {"rose", "paul", "cesar", "ogloc", "wuzimu", "torino", "jizzy", "maddogg", "cat", "claude"};
    std::string ptext; if (FILE* pi = fopen(psrc.c_str(), "rb")) { while ((k = fread(buf, 1, sizeof buf, pi)) > 0) ptext.append(buf, k); fclose(pi); }
    for (int i = 0; i < 10 && !ptext.empty(); i++) {
      char from[48]; snprintf(from, sizeof from, "%d, special%02d, generic,", 290 + i, i + 1);
      size_t at = ptext.find(from);
      if (at != std::string::npos) ptext.replace(at, strlen(from), std::to_string(290 + i) + ", " + kSpecial[i] + ", " + kSpecial[i] + ",");
    }
    std::string sdst = dir + "/saif_stock_peds.ide";
    if (FILE* sf = fopen(sdst.c_str(), "wb"); sf && !ptext.empty()) { fwrite(ptext.data(), 1, ptext.size(), sf); fclose(sf); rt.vfs.add_override("/gta/data/peds.ide", sdst); }
  }
  return true;
}

bool mods_active();   // mods.cpp: an allowlisted ASI was loaded
bool samp_setup(Runtime& rt, std::string& err) {
  std::string spec = getenv("GTA_SAMP");
  std::string host = "127.0.0.1", port = "7777";
  size_t c = spec.find(':');
  if (spec.size() > 1) { host = spec.substr(0, c); if (c != std::string::npos) port = spec.substr(c + 1); }
  const char* name = getenv("GTA_SAMP_NAME");
  std::string cl = "\"C:\\GTA\\gta_sa.exe\" -c -n " + std::string(name ? name : "Saif_Player") + " -h " + host + " -p " + port;
  if (const char* pw = getenv("GTA_SAMP_PASS")) cl += " -z " + utf8_to_ansi(pw);
  guest_cmdline() = cl;

  // The launcher passes the chosen version's folder (GTA_SAMP_DIR, holds samp.dll) and the shared files (GTA_SAMP_SHARED_DIR), both under
  // ~/Library/Application Support/saif/samp. Without them (development) the latest client is used, downloaded when missing.
  std::string dir = getenv("GTA_SAMP_DIR") ? getenv("GTA_SAMP_DIR") : "", shared = getenv("GTA_SAMP_SHARED_DIR") ? getenv("GTA_SAMP_SHARED_DIR") : "";
  if (dir.empty() && !saif_samp_latest_client(dir, shared, err)) return false;
  if (!dir_has_client(dir)) { err = "SA-MP client files not found in " + dir + ". Select and download a client in the multiplayer settings."; return false; }
  if (!write_samp_gta_dat(rt, err)) return false;
  rt.vfs.extra_roots_ = {dir};   // samp.saa, SAMP/*.img, fonts and PNGs are read from the game directory by the client
  if (!shared.empty()) rt.vfs.extra_roots_.push_back(shared);
  fprintf(stderr, "[samp] client dir %s, shared %s; command line: %s\n", dir.c_str(), shared.empty() ? "-" : shared.c_str(), cl.c_str());
  return guest_dll_load(rt, dir + "/samp.dll", err);
}

// gGameState (0xc8d4c0) and the camera's screen-fade alpha (TheCamera + 0xbfc = 0xb6fc24) in gta_sa.exe 1.0 US.
static constexpr uint32_t kGameState = 0xc8d4c0, kFadeAlpha = 0xb6fc24, kInitImageList = 0x4083c0, kUserPause = 0xb7cb49, kDrawFadeValue = 0xc3efab;   // kDrawFadeValue: CDraw::FadeValue (alpha of the fade rectangle CDraw::DrawFade draws, 0x53e600)

// The client turns the stock CStreaming::InitImageList (GTA3.IMG / GTA_INT.IMG registration) into a `ret` and expects its own copy of gta.dat to
// register everything; we serve the stock list plus SAMP\* instead (write_samp_gta_dat), so put the original first byte back once the client's
// start-up patching is done (it runs before the game window exists).
void samp_after_window_created(Runtime& rt) {
  if (!samp_enabled()) return;
  uint8_t& b = rt.g.at<uint8_t>(kInitImageList);
  if (b == 0xc3) { b = 0xb8; rt.jit->invalidate(); }
}

// Entering GS_PLAYING_GAME the stock new-game path leaves the screen fully faded out (alpha 255) for the script to fade in. The client draws and
// processes the network from the 2D render step, which the game skips while the screen is black, so nothing would ever start: clear the fade once.
void samp_tick(Runtime& rt) {
  static const bool on = samp_enabled();
  if (static const bool tl = getenv("GTA_TXD_LOG") != nullptr; tl) {   // dev: CTxdStore pool header + flag bytes (SP vs client)
    static uint64_t next = 0; uint64_t now = rt.now_ms();
    if (now >= next) { next = now + 3000; uint32_t p = rt.g.at<uint32_t>(0xc8800c);
      if (p > 0x400000 && p < 0x70000000) { fprintf(stderr, "[txd] state=%u pool=%x objs=%x flags=%x size=%u first=%d:", rt.g.at<uint32_t>(kGameState), p, rt.g.at<uint32_t>(p), rt.g.at<uint32_t>(p + 4), rt.g.at<uint32_t>(p + 8), rt.g.at<int32_t>(p + 12)); uint32_t f = rt.g.at<uint32_t>(p + 4); if (f > 0x400000 && f < 0x70000000) for (int i = 0; i < 16; i++) fprintf(stderr, " %02x", rt.g.at<uint8_t>(f + i)); uint32_t o = rt.g.at<uint32_t>(p), nn = 0, used = 0, sz = rt.g.at<uint32_t>(p + 8); for (uint32_t i = 0; i < sz; i++) { if (rt.g.at<uint32_t>(o + 12 * i)) nn++; if (!(rt.g.at<uint8_t>(f + i) & 0x80)) used++; } { uint32_t mi = rt.g.at<uint32_t>(0xa9b0c8); fprintf(stderr, " | mi0=%x:", mi); if (mi > 0x400000 && mi < 0x70000000) for (int k = 0; k < 28; k++) fprintf(stderr, " %x", rt.g.at<uint32_t>(mi + 4 * k)); fprintf(stderr, " | imgs:"); for (int k = 0; k < 10; k++) { char nm[20] = {}; for (int q = 0; q < 19; q++) { char ch = char(rt.g.at<uint8_t>(0x8e48d8 + 0x30 * k + q)); nm[q] = (ch >= 32 && ch < 127) ? ch : 0; } fprintf(stderr, " [%d]%s", k, nm); } fprintf(stderr, " | c88004:"); for (int k = 0; k < 6; k++) fprintf(stderr, " %04x", rt.g.at<uint16_t>(0xc88004 + 2 * k)); fprintf(stderr, " bc12d0=%u bc12f8=%x", rt.g.at<uint32_t>(0xbc12d0), rt.g.at<uint32_t>(0xbc12f8)); fprintf(stderr, " | dir@bc12c0:"); for (int k = 0; k < 6; k++) fprintf(stderr, " %08x", rt.g.at<uint32_t>(0xbc12c0 + 4 * k)); uint32_t e = rt.g.at<uint32_t>(0xbc12c0); if (e > 0x400000 && e < 0x70000000) { fprintf(stderr, " e0:"); for (int k = 0; k < 8; k++) fprintf(stderr, " %08x", rt.g.at<uint32_t>(e + 4 * k)); } } for (uint32_t id : {0u, 20066u}) { fprintf(stderr, " | si[%u]:", id); for (int k = 0; k < 5; k++) fprintf(stderr, " %08x", rt.g.at<uint32_t>(0x8e4cc0 + 20 * id + 4 * k)); } fprintf(stderr, " | used=%u nonnull=%u slot66=%08x %08x %08x\n", used, nn, rt.g.at<uint32_t>(o + 66 * 12), rt.g.at<uint32_t>(o + 66 * 12 + 4), rt.g.at<uint32_t>(o + 66 * 12 + 8)); } }
  }
  if (static const char* ex = getenv("GTA_EXIT_AT_MS"); ex) { static const uint64_t t0 = rt.now_ms(); if (rt.now_ms() - t0 >= strtoull(ex, nullptr, 10)) { fprintf(stderr, "=== clean exit ===\n"); fflush(stderr); usleep(150000); _exit(0); } }   // dev: clean exit so the log pipe is fully drained
  if (!on && !getenv("GTA_SAMP_LOG_SP")) return;
  // The client's worker thread patches InitImageList asynchronously, possibly after the window exists: keep undoing it until the game has
  // called it (otherwise player.img is never registered and CJ's clothes textures are null).
  static const bool exp_noscripts = getenv("GTA_SAMP_SCRIPTS") == nullptr, exp_unpause = getenv("GTA_SAMP_UNPAUSE") != nullptr;   // experiments
  static bool scripts_off = false;
  if (exp_noscripts && !scripts_off) {
    uint8_t* c = rt.g.ptr(0x53bfc7);
    if (c[0] == 0xe8 && uint32_t(0x53bfc7 + 5 + *reinterpret_cast<int32_t*>(c + 1)) < 0x1000000) { memset(c, 0x90, 5); rt.jit->invalidate(); }   // (the CJ-rebuild stub below may already own this site)
    scripts_off = true;
  }
  // CLEO scripts are processed by CTheScripts::Process (see the stub below); park the singleplayer storyline thread so only they run.
  if (on && mods_active()) {
    uint32_t t = rt.g.at<uint32_t>(0xa8b42c);
    for (int i = 0; i < 64 && t > 0x400000 && t < 0x70000000; i++, t = rt.g.at<uint32_t>(t)) if (rt.g.at<uint32_t>(t + 8) == 0x6e69616d) rt.g.at<uint32_t>(t + 0xcc) = 0x7fffffff;
  }
  // The SP "+respect" / "+fat" / "+stamina" stat popups are not part of SA-MP (the server owns stats): CStats::DisplayScriptStatUpdateMessage
  // (0x55b980) only shows one while this flag is set.
  if (on) rt.g.at<uint8_t>(0x8cde56) = 0;
  // Wanted levels the server sets (3+ stars) make CHeli::UpdateHelis (0x6c79a0) spawn the SP police/news choppers; their gunner spawn goes through
  // CPopulation::AddPed (0x612710), which the client stubs to return NULL, and the heli code then dereferences it (crash at 0x6c6c96). This byte
  // (0x8d338c) zeroes the heli quota in UpdateHelis, so no heli is created.
  if (on) rt.g.at<uint8_t>(0x8d338c) = 0;
  // Other SP world simulations the server owns in SA-MP, switched off by removing their no-argument calls from CGame::Process (the client keeps
  // running the rest of the SP frame): police roadblocks with SWAT cars and cops (CRoadBlocks::GenerateRoadBlocks, wanted-level driven) and
  // gang wars (CGangWars::Update), and the parked-car generators (CTheCarGenerators::Process; police station ones add cops via AddPed, which returns NULL here and crashes at 0x6d1b15). A site is only patched while it still is the original call to the expected function (the client may rewrite
  // sites; re-checked every tick).
  if (on) {
    static const struct { uint32_t site, target; const char* what; } kSpSims[] = {{0x53c1c6, 0x4629e0, "road blocks"}, {0x53c122, 0x446610, "gang wars"}, {0x53c000, 0x49aa00, "car generators"}, {0x53c054, 0x616650, "ambient population"}};
    // CPopulation::Update(false) at 0x53c054 (cdecl, the caller pops the pushed arg): its ambient ped generator calls AddPed, which returns NULL here, and crashes at 0x46ff3e (seen after dying and respawning, when SP resets the ped density).
    for (auto& s : kSpSims) {
      uint8_t* c = rt.g.ptr(s.site);
      if (c[0] != 0xe8 || uint32_t(s.site + 5 + *reinterpret_cast<int32_t*>(c + 1)) != s.target) continue;
      memset(c, 0x90, 5); rt.jit->invalidate(); fprintf(stderr, "[samp] SP %s disabled\n", s.what);
    }
  }
  // The frontend-less start leaves CTimer::m_UserPause set, freezing the world; only the ESC menu (0xba67a4) may pause the game.
  (void)exp_unpause;
  // Unpausing while the client is still joining stalls the join (no further server data is handled), so by default wait until CNetGame's game
  // state (+0x3cc, samp.dll 0.3.7-R5) reaches CONNECTED (0x500: server name received, class selection); GTA_SAMP_UNPAUSE_AFTER_MS forces a fixed delay.
  static const char* unpause_env = getenv("GTA_SAMP_UNPAUSE_AFTER_MS");
  static const uint64_t unpause_after = unpause_env ? strtoull(unpause_env, nullptr, 10) : 1500;
  static uint64_t st9 = 0, connected_at = 0; if (rt.g.at<uint32_t>(kGameState) == 9 && !st9) st9 = rt.now_ms();
  if (on && st9 && !connected_at) { uint32_t ng = rt.g.at<uint32_t>(0x3026eb94); if (ng > 0x400000 && ng < 0x70000000 && rt.g.at<uint32_t>(ng + 0x3cc) == 0x500) connected_at = rt.now_ms(); }
  uint64_t unpause_ref = unpause_env ? st9 : connected_at;
  // The client only opens its socket (and finishes joining) while the game is user-paused. The frontend-less start sets the pause only when the
  // window is inactive at start-up, so hold it ourselves until the unpause below.
  if (on && !unpause_ref && rt.g.at<uint32_t>(kGameState) >= 8 && !rt.g.at<uint8_t>(0xba67a4)) rt.g.at<uint8_t>(kUserPause) = 1;
  if (on && unpause_ref && rt.now_ms() - unpause_ref >= unpause_after && rt.g.at<uint8_t>(kUserPause) && !rt.g.at<uint8_t>(0xba67a4)) rt.g.at<uint8_t>(kUserPause) = 0;
  static bool image_list_done = false;
  if (!image_list_done) {
    uint8_t& b = rt.g.at<uint8_t>(kInitImageList);
    if (b == 0xc3) { b = 0xb8; rt.jit->invalidate(); fprintf(stderr, "[samp] InitImageList patch undone (state %u)\n", rt.g.at<uint32_t>(kGameState)); }
    if (rt.g.at<uint32_t>(kGameState) >= 7) image_list_done = true;
  }
  static const char* df = getenv("GTA_SAMP_DIFF");
  if (df) {   // dev: once, list the exe code bytes the client changed (against the file on disk)
    static bool done = false;
    if (!done && rt.g.at<uint32_t>(kGameState) == 9 && rt.now_ms() > 30000) {
      done = true;
      if (FILE* f = fopen(df, "wb")) { fwrite(rt.g.ptr(0x401000), 1, 0x456000, f); fclose(f); }
    }
  }
  if (static bool fl = getenv("GTA_SAMP_FADE_LOG") != nullptr; fl) {   // dev: camera fade alpha over time
    static uint32_t maxvis = 0, maxlod = 0; { uint32_t v = rt.g.at<uint32_t>(0xb76844), l = rt.g.at<uint32_t>(0xb76840); if (v > maxvis && v < 100000) maxvis = v; if (l > maxlod && l < 100000) maxlod = l; }   // CRenderer visible/lod counts seen since the last print
    static uint64_t next = 0; uint64_t now = rt.now_ms();
    if (now >= next) { next = now + 2000; fprintf(stderr, "[samp] t=%llu state=%u fade=%g gametime=%u userpause=%u codepause=%u menu=%u\n", (unsigned long long)now, rt.g.at<uint32_t>(kGameState), rt.g.at<float>(kFadeAlpha), rt.g.at<uint32_t>(0xb7cb84), rt.g.at<uint8_t>(0xb7cb49), rt.g.at<uint8_t>(0xb7cb48), rt.g.at<uint8_t>(0xba67a4)); fprintf(stderr, "[samp]   samp init=%x netgame_made=%x netgame=%x dfec=%x\n", rt.g.at<uint32_t>(0x3026ebb0), rt.g.at<uint32_t>(0x3026ebb4), rt.g.at<uint32_t>(0x3026eb94), rt.g.at<uint32_t>(0x3026dfec)); fprintf(stderr, "[samp]   cam fade fields b6fc08..b6fc34:"); for (uint32_t a = 0xb6fc08; a < 0xb6fc38; a += 4) fprintf(stderr, " %08x", rt.g.at<uint32_t>(a)); fprintf(stderr, "\n");
      { uint32_t m = rt.g.at<uint32_t>(0xb6f028 + 0x14); uint32_t bp = rt.g.at<uint32_t>(0xb74498); fprintf(stderr, "[samp]   cammat=%x pos=", m); if (m > 0x400000 && m < 0x70000000) fprintf(stderr, "%g,%g,%g", rt.g.at<float>(m + 0x30), rt.g.at<float>(m + 0x34), rt.g.at<float>(m + 0x38)); fprintf(stderr, " bldpool=%x", bp); if (bp > 0x400000 && bp < 0x70000000) { uint32_t f = rt.g.at<uint32_t>(bp + 4), sz = rt.g.at<uint32_t>(bp + 8), used = 0; for (uint32_t i = 0; i < sz; i++) if (!(rt.g.at<uint8_t>(f + i) & 0x80)) used++; fprintf(stderr, " size=%u used=%u", sz, used); } fprintf(stderr, " player=%x stream: memUsed=%u memAvail=%u numReq=%u\n", rt.g.at<uint32_t>(0xb7cd98), rt.g.at<uint32_t>(0x8e4cb4), rt.g.at<uint32_t>(0x8a5a80), rt.g.at<uint32_t>(0x8e4cb8)); { uint32_t ped = rt.g.at<uint32_t>(0xb7cd98), pm = ped > 0x400000 ? rt.g.at<uint32_t>(ped + 0x14) : 0; if (pm > 0x400000 && pm < 0x70000000) fprintf(stderr, "[samp]   ped pos=%g,%g,%g placement=%g,%g,%g\n", rt.g.at<float>(pm + 0x30), rt.g.at<float>(pm + 0x34), rt.g.at<float>(pm + 0x38), rt.g.at<float>(ped + 4), rt.g.at<float>(ped + 8), rt.g.at<float>(ped + 12)); } { uint32_t rc = rt.g.at<uint32_t>(0xc1703c), fr = rc > 0x400000 ? rt.g.at<uint32_t>(rc + 4) : 0; if (fr > 0x400000 && fr < 0x70000000) fprintf(stderr, "[samp]   rwcam frame pos=%g,%g,%g at=%g,%g,%g\n", rt.g.at<float>(fr + 0x80), rt.g.at<float>(fr + 0x84), rt.g.at<float>(fr + 0x88), rt.g.at<float>(fr + 0x70), rt.g.at<float>(fr + 0x74), rt.g.at<float>(fr + 0x78)); } fprintf(stderr, "[samp]   currArea=%u ", rt.g.at<uint32_t>(0xb72914)); fprintf(stderr, "[samp]   flags 9654b0=%u b76850=%u b745c1=%u c8132c=%g ", rt.g.at<uint8_t>(0x9654b0), rt.g.at<uint8_t>(0xb76850), rt.g.at<uint8_t>(0xb745c1), rt.g.at<float>(0xc8132c)); fprintf(stderr, "[samp]   visible=%u lodsvis=%u maxvis=%u maxlod=%u\n", rt.g.at<uint32_t>(0xb76844), rt.g.at<uint32_t>(0xb76840), maxvis, maxlod); maxvis = maxlod = 0; }
      { uint32_t m = rt.g.at<uint32_t>(0xb6f028 + 0x14), sec = rt.g.at<uint32_t>(0x563845);   // dev: CWorld::ms_aSectors (120x120, {buildings, dummies}; the operand at 0x563845 because the SA-MP client moves the array) entity counts around the camera
        if (m > 0x400000 && m < 0x70000000) { int sx = int((rt.g.at<float>(m + 0x30) + 3000.f) / 50.f), sy = int((rt.g.at<float>(m + 0x34) + 3000.f) / 50.f); uint32_t b = 0, d = 0;
          for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++) { int x = sx + dx, y = sy + dy; if (x < 0 || y < 0 || x >= 120 || y >= 120) continue; uint32_t e = sec + (y * 120 + x) * 8;
            for (int k = 0; k < 2; k++) { uint32_t n = rt.g.at<uint32_t>(e + 4 * k), c = 0; while (n > 0x400000 && n < 0x70000000 && c < 5000) { c++; n = rt.g.at<uint32_t>(n + 4); } (k ? d : b) += c; } }
          uint32_t tb = 0, td = 0, nz = 0; for (uint32_t i = 0; i < 14400; i++) for (int k = 0; k < 2; k++) { uint32_t n = rt.g.at<uint32_t>(sec + i * 8 + 4 * k), c = 0; while (n > 0x400000 && n < 0x70000000 && c < 5000) { c++; n = rt.g.at<uint32_t>(n + 4); } (k ? td : tb) += c; if (c) nz++; }
          { uint32_t n = rt.g.at<uint32_t>(sec + (sy * 120 + sx) * 8), mi = 0xa9b0c8; for (int i = 0; i < 4 && n > 0x400000 && n < 0x70000000; i++, n = rt.g.at<uint32_t>(n + 4)) { uint32_t e = rt.g.at<uint32_t>(n); if (e < 0x400000 || e > 0x70000000) break; uint16_t idx = rt.g.at<uint16_t>(e + 0x22); uint32_t m = (mi > 0x400000 && idx < 20000) ? rt.g.at<uint32_t>(mi + 4 * idx) : 0, mx = rt.g.at<uint32_t>(e + 0x14);
            fprintf(stderr, "[samp]   ent %x vt=%x model=%u flags=%08x +1c=%08x scan=%04x area=%u mat=%x pos=%g,%g,%g mi=%x rw=%x\n", e, rt.g.at<uint32_t>(e), idx, rt.g.at<uint32_t>(e + 0x1c), rt.g.at<uint32_t>(e + 0x1c), rt.g.at<uint16_t>(e + 0x2c), rt.g.at<uint8_t>(e + 0x2f), mx, mx > 0x400000 ? rt.g.at<float>(mx + 0x30) : rt.g.at<float>(e + 4), mx > 0x400000 ? rt.g.at<float>(mx + 0x34) : rt.g.at<float>(e + 8), mx > 0x400000 ? rt.g.at<float>(mx + 0x38) : rt.g.at<float>(e + 12), m, m > 0x400000 ? rt.g.at<uint32_t>(m + 0x2c) : 0); } }
          fprintf(stderr, "[samp]   sector(%d,%d) 5x5 buildings=%u dummies=%u | sec=%x world total buildings=%u dummies=%u nonempty lists=%u\n", sx, sy, b, d, sec, tb, td, nz); } }
      fprintf(stderr, "[samp]   hook: ebd8=%x ebac=%x eb30=%x eb94=%x ebd0=%x ebd4=%x ebe0=%x eb40=%x\n", rt.g.at<uint32_t>(0x3026ebd8), rt.g.at<uint32_t>(0x3026ebac), rt.g.at<uint32_t>(0x3026eb30), rt.g.at<uint32_t>(0x3026eb94), rt.g.at<uint32_t>(0x3026ebd0), rt.g.at<uint32_t>(0x3026ebd4), rt.g.at<uint32_t>(0x3026ebe0), rt.g.at<uint32_t>(0x3026eb40));
      { uint32_t ng = rt.g.at<uint32_t>(0x3026eb94), a = 0, b = 0; if (ng > 0x400000 && ng < 0x70000000) { a = rt.g.at<uint32_t>(ng + 0x3de); if (a > 0x400000 && a < 0x70000000) b = rt.g.at<uint32_t>(a + 0x1c); } if (ng > 0x400000 && ng < 0x70000000) { fprintf(stderr, "[samp]   ng:"); for (uint32_t o = 0; o < 0x600; o += 4) fprintf(stderr, " %x", rt.g.at<uint32_t>(ng + o)); fprintf(stderr, "\n"); }
      fprintf(stderr, "[samp]   hook2: netgame=%x +3de=%x [+1c]=%x menu=%u\n", ng, a, b, rt.g.at<uint8_t>(0xba67a4)); }
      if (getenv("GTA_FADE_DUMP")) { fprintf(stderr, "[samp]   fadedump c3ef90:"); for (uint32_t a = 0xc3ef90; a < 0xc3efc0; a += 4) fprintf(stderr, " %x", rt.g.at<uint32_t>(a)); fprintf(stderr, " | b7c4c0:"); for (uint32_t a = 0xb7c4c0; a < 0xb7c4d0; a += 4) fprintf(stderr, " %x", rt.g.at<uint32_t>(a)); fprintf(stderr, " | b6fc50:"); for (uint32_t a = 0xb6fc50; a < 0xb6fc70; a += 4) fprintf(stderr, " %x", rt.g.at<uint32_t>(a)); fprintf(stderr, "\n"); }
      fprintf(stderr, "[samp]   camfade: alpha=%g fading=%u dir=%u c04=%x c08=%g c00=%x time=%u now=%u\n", rt.g.at<float>(0xb6fc24), rt.g.at<uint8_t>(0xb6f079), rt.g.at<uint16_t>(0xb6fc58), rt.g.at<uint32_t>(0xb6fc2c), rt.g.at<float>(0xb6fc30), rt.g.at<uint32_t>(0xb6fc28), rt.g.at<uint32_t>(0xb6fc68), rt.g.at<uint32_t>(0xb7cb84));
      if (g_jit_hit_n) { fprintf(stderr, "[samp]   hits:"); for (int k = 0; k < g_jit_hit_n; k++) { fprintf(stderr, " %x=%u", g_jit_hit_addr[k], g_jit_hits[k]); g_jit_hits[k] = 0; } fprintf(stderr, "\n"); }
      for (auto& th : rt.threads) fprintf(stderr, "[samp]   thread %u state=%d eip=%08x wake_at=%llu\n", th->id, int(th->state), th->cpu->ctx.eip, (unsigned long long)th->wake_at_ms); }
  }
  if (static const bool ml = getenv("GTA_SAMP_MI_LOG") != nullptr; ml && on) {   // dev: model-info lookup used by the client's skin check (samp.dll 0x100a7a40)
    static uint64_t next = 0; uint64_t now = rt.now_ms();
    if (now >= next && rt.g.at<uint32_t>(kGameState) >= 9) { next = now + 4000;
      uint32_t flag = rt.g.at<uint32_t>(0x301a25ac), arr = rt.g.at<uint32_t>(0x30114b08);
      fprintf(stderr, "[mi] flag=%x arr=%x:", flag, arr);
      for (uint32_t id : {0u, 1u, 2u, 7u, 100u, 300u}) { uint32_t mi = flag ? (arr > 0x400000 ? rt.g.at<uint32_t>(arr + id * 4) : 0) : rt.g.at<uint32_t>(0xa9b0c8 + id * 4); fprintf(stderr, " %u->%x(vt=%x)", id, mi, mi > 0x400000 && mi < 0x70000000 ? rt.g.at<uint32_t>(mi) : 0); }
      fprintf(stderr, "\n"); }
  }
  // SetSkin(0): the client turns the game's CClothes::RebuildPlayer (0x5a82c0) into a `ret` and the SP script that would build CJ (SET_PLAYER_MODEL) is
  // off, so model 0 only has its 2-triangle placeholder clump (or the previous skin's) and the player is invisible. Once the ped has been model 0 for a
  // moment, ask the main thread to rebuild CJ: a stub hooked into CGame::Process (where the script update call used to be) runs RebuildPlayer with its
  // original first byte restored. It must run on the main thread: the rebuild streams models and waits, so a nested host call would deadlock.
  if (on && rt.g.at<uint32_t>(kGameState) >= 9) {
    static uint32_t stub = 0; static uint64_t since = 0, next = 0; static uint32_t seen_clump = 0, rebuilt_clump = 0; static bool asked = false;
    uint64_t now = rt.now_ms();
    if (!stub) {
      stub = rt.g.virtual_alloc(0, 0x1000);
      const bool cleo_scripts = mods_active();
      uint8_t* c = rt.g.ptr(stub); size_t n = 0;
      auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t v : b) c[n++] = v; };
      auto imm = [&](uint32_t v) { put({uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}); };
      const uint32_t flag = stub + 0x800;
      if (cleo_scripts) { put({0xe8}); imm(0x46a000 - (stub + n + 4)); }   // CTheScripts::Process: runs the CLEO scripts (the SP main script is parked above)
      put({0x60, 0x80, 0x3d}); imm(flag); put({0x00, 0x0f, 0x84});   // pushad; cmp byte [flag],0; je done (near)
      size_t je = n; n += 4;
      put({0xc6, 0x05}); imm(flag); put({0x00});                  // mov byte [flag],0
      put({0xa0}); imm(0x5a82c0); put({0xa2}); imm(stub + 0x801);   // mov al,[5a82c0]; mov [saved],al
      put({0xc6, 0x05}); imm(0x5a82c0); put({0x56});               // restore the original first byte (push esi)
      // CJ's default singleplayer outfit (the main script's GIVE_PLAYER_CLOTHES calls before BUILD_PLAYER_MODEL): CPedClothesDesc::SetTextureAndModel(
      // tex, model, part) on the player's desc (*(ped+0x480)+4); without it the rebuild gives CJ his underwear.
      static const struct { const char* tex; const char* model; uint8_t part; } kOutfit[] = {{"VEST", "VEST", 0}, {"JEANSDENIM", "JEANS", 2}, {"SNEAKERBINCBLK", "SNEAKER", 3}, {"PLAYER_FACE", "HEAD", 1}};
      put({0xa1}); imm(0xb7cd98); put({0x8b, 0x90, 0x80, 0x04, 0x00, 0x00, 0x8b, 0x72, 0x04});   // mov eax,[ped]; mov edx,[eax+0x480]; mov esi,[edx+4]
      uint32_t str = stub + 0x900;
      for (auto& o : kOutfit) {
        uint32_t tex = str; strcpy(reinterpret_cast<char*>(rt.g.ptr(str)), o.tex); str += uint32_t(strlen(o.tex)) + 1;
        uint32_t mdl = str; strcpy(reinterpret_cast<char*>(rt.g.ptr(str)), o.model); str += uint32_t(strlen(o.model)) + 1;
        put({0x6a, o.part, 0x68}); imm(mdl); put({0x68}); imm(tex); put({0x8b, 0xce, 0xe8}); imm(0x5a8080 - (stub + n + 4));
      }
      put({0x6a, 0x00, 0xff, 0x35}); imm(0xb7cd98); put({0xe8}); imm(0x5a82c0 - (stub + n + 4));   // push 0; push [CWorld::Players[0].ped]; call RebuildPlayer
      put({0x83, 0xc4, 0x08, 0xa0}); imm(stub + 0x801); put({0xa2}); imm(0x5a82c0);   // add esp,8; mov al,[saved]; mov [5a82c0],al
      { uint32_t d = uint32_t(n - je - 4); memcpy(c + je, &d, 4); }
      put({0x61, 0xc3});                                           // done: popad; ret
      uint8_t* site = rt.g.ptr(0x53bfc7);
      if (site[0] == 0x90 || site[0] == 0xe8) { site[0] = 0xe8; uint32_t rel = stub - (0x53bfc7 + 5); memcpy(site + 1, &rel, 4); rt.jit->invalidate(); }
    }
    uint32_t ped = rt.g.at<uint32_t>(0xb7cd98), flagv = rt.g.at<uint8_t>(stub + 0x800);
    if (asked && !flagv) { asked = false; rebuilt_clump = rt.g.at<uint32_t>(ped + 0x18); fprintf(stderr, "[samp] CJ rebuilt, clump now %x\n", rebuilt_clump); }
    if (now >= next && !asked && ped > 0x400000 && ped < 0x70000000) { next = now + 100;
      uint32_t clump = rt.g.at<uint32_t>(ped + 0x18);
      if (rt.g.at<uint16_t>(ped + 0x22) != 0) { since = 0; rebuilt_clump = 0; }
      else if (clump > 0x400000) {
        if (clump != seen_clump || !since) { seen_clump = clump; since = now; }
        if (now - since >= 500 && clump != rebuilt_clump) { fprintf(stderr, "[samp] rebuilding CJ for ped %x (clump %x)\n", ped, clump); rt.g.at<uint8_t>(stub + 0x800) = 1; asked = true; since = 0; }
      }
    }
  }
  if (!on) return;
  static uint32_t last = 0xffffffff;
  static uint64_t playing_since = 0;
  uint32_t st = rt.g.at<uint32_t>(kGameState);
  // The stock new-game path leaves the screen fully faded out (alpha 255) and keeps re-applying it while the game finishes starting up; while
  // that is stuck the 3D scene and the client's 2D step are skipped. Clear it for the first moments of the session; later fades are the server's.
  // The stock new-game path queues a camera fade-out (fading=1, direction out) that the SP script would fade back in. Time stands still while the
  // game is user-paused; on the first unpaused frames the fade-out is applied (alpha 255, fading flag cleared) and nothing fades in again, so the
  // scene pass (skipped at fade status 2) never runs. Fade in once, after the unpause, as soon as the pending fade-out has been consumed.
  static bool faded_in = false;
  if (!faded_in && connected_at && !rt.g.at<uint8_t>(kUserPause) && rt.g.at<float>(kFadeAlpha) >= 255.f && !rt.g.at<uint8_t>(0xb6f079)) { rt.g.at<float>(kFadeAlpha) = 0.f; rt.g.at<uint8_t>(kDrawFadeValue) = 0; faded_in = true; fprintf(stderr, "[samp] fade-in after unpause\n"); }
  static const bool old_fade_clear = getenv("GTA_SAMP_NOFADECLEAR") == nullptr;   // keep clearing a 255 alpha for the first 45 s (the client only starts once the 2D step runs)
  if (old_fade_clear && !connected_at && st == 9 && last == 9 && rt.now_ms() - playing_since < 45000 && rt.g.at<float>(kFadeAlpha) >= 255.f) rt.g.at<float>(kFadeAlpha) = 0.f;
  if (st == last) return;
  last = st;
  if (st == 9) playing_since = rt.now_ms();
  if (old_fade_clear && st == 9 && rt.g.at<float>(kFadeAlpha) >= 255.f) rt.g.at<float>(kFadeAlpha) = 0.f;
}

}  // namespace gta
