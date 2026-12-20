// Mod support: only builds on the hardcoded allowlist below are ever loaded into the guest, matched by SHA-256 of the file bytes (never by name).
// Today that is CLEO 5.4.0 and its official plugins, SAMPFUNCS, the SA-MP audio client plugin, SilentPatch SA, SkyGfx, SAMP Graphic Restore, the GTASA Widescreen Fix, Project2DFX (SALodLights) and ModLoader with its standard plugins. CLEO.asi is loaded here like an ASI loader would; its plugins are loaded by CLEO itself
// through LoadLibrary, which asks mod_file_allowed() first.
#include <dirent.h>
#include <strings.h>

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include "win32.h"

namespace gta {

struct AllowedMod { const char* sha256; const char* what; bool samp_only = false; bool needs_shaders = false; };   // needs_shaders: the mod draws with D3D9 shaders, so the device reports shader caps   // samp_only: needs the SA-MP client, so it is skipped in single player (SAMPFUNCS hangs New Game there)
static const AllowedMod kAllowed[] = {
  {"d802a5215f2a5c421998dc6bbf9734819950eed034fa4cfd66e92d8ec9e2dc9e", "CLEO 5.4.0"},
  {"db9d7eabcc06fa49c9acee6edb52a4e0547e6ed10ad99ba324a966f40db9bbc8", "CLEO 5.4.0 SA.Audio"},
  {"12fbe66a2a875bfae956c7c26f89517d6bd0e62efa2bf674ff5abb9ed704870b", "CLEO 5.4.0 SA.DebugUtils"},
  {"2a9b177863c009045214d4e120f1a477ca0f8dfff9654f561b4e0e9694e3bc7c", "CLEO 5.4.0 SA.FileSystemOperations"},
  {"745cf5fd021e9d5759cf52dc10c01fbc40e5f7ecd1fb5524d31c376a3bd9c0a1", "CLEO 5.4.0 SA.GameEntities"},
  {"e9f14a84edc0c95d0e684ac0e19218f7506851c7fb1ec1ff068ac97e16d6938c", "CLEO 5.4.0 SA.IniFiles"},
  {"2bf6256b88b46d1f3fcb2654eb821c249c3c393a889d8eb9599370c0e6c5d640", "CLEO 5.4.0 SA.Input"},
  {"f23d605aa8660fca316df7fb2aad7836a874f582c874907c5e136452003be74e", "CLEO 5.4.0 SA.Math"},
  {"0a6312ee08fc5069e66a97a748886269f40c045868f67ae2a25d339abcee31cc", "CLEO 5.4.0 SA.MemoryOperations"},
  {"24f5505999f94cbbc1859d75b7c61cc59c44f1ef31aceb8320ee2e4190acd572", "CLEO 5.4.0 SA.Text"},
  {"6dcd5ea407872406ca3f7fa30377aca09de7c9e9a4aa79410cfdf92595152845", "SA-MP audio client plugin 0.5-r2 (audio.asi)", true},
  {"30c9e9ef9472f92fb2eb1a5ecc608c99c515122aa7b3e433a00b79b9752e734b", "SA-MP audio client plugin 0.5-r2 (audio.dll)", true},
  {"908e1d12e36ba809a8ce584be0bd29239349968259a5de593f9b0cc71dbb352b", "SilentPatch SA build 34.1"},
  {"c9fe5abc33b5e4548756ea4014b1323245bc7cdf1e018390154679681c342daa", "SkyGfx 4.2b", false, true},
  {"da0e1450d499f596986cfa5054403cf1b01d7833007df96b6af006b9e550106b", "SAMP Graphic Restore"},
  {"31247defdde4dc496a506b5361854423cce88980e10fb1dac1cf25fb7c5c0161", "GTASA Widescreen Fix (ThirteenAG)"},
  {"4ae18dd8d496765328537c42be10dca7f93aaf360244b59406c105b49ba68572", "Project2DFX (SALodLights)"},
  {"4a5394f92c45fce7cf6337b7f5c3299db048d35a1632c2a11ee816e2cf016755", "GTASA Widescreen Fix (ThirteenAG) scripts/GTASA.WidescreenFix.asi"},
  {"0f5a47907ec6311ff62926b8679545d90fc1ab960306ec39a9d8dc1e9c137524", "Project2DFX (SALodLights) newer build"},
  {"990a21dbfefd04075516879c2505fee7973450e45c6eace94d1edd8882338748", "Project2DFX (III.VC.SA.LimitAdjuster)"},
  {"e0dafadc447db615df5319ad1b78c72f1512d3dbd9d05f9d7221144620a608d0", "GTASA.FPV loader (FPV drone mod)"},
  {"70f26093d875c05939dd0fca0f2b22dc5eb671dc80d476fc7324ef552e6b5b16", "GTASA.FPV core (FPV drone mod)"},
  {"01fba7c12cc531d2385dcfc5d49fa6a2d7612147df745a572a6550c763c98659", "libfpv (FPV drone simulator)"},
  {"642fc80f022ef41d9d6c11988de03e3bf32afb4a51b5806f1fecebc4e73c9fb0", "SAMPFUNCS 5.7.1 rel.25 (SA-MP 0.3.7-R5)", true},
  {"3403c4100993f48a36f86f3f93ad3451a6d99cc4394e8f4516011aeb25886d19", "SAMPFUNCS 5.7.1 (SA-MP 0.3.7-R1)", true},
  {"eaa0a0af1e074983e4cfce619ac611d37dfea467265dba10ed94131f968bef0f", "SAMPFUNCS 5.7.1 (SA-MP 0.3.7-R3-1)", true},
  {"81f0e5225fcc4a15f43db1440aade25276261878c50a93afd7c8ee4302590eb3", "SAMPFUNCS 5.7.1 (SA-MP 0.3.DL)", true},
  {"64924c98bdd76b480db2a71a3cda7297620e78307f2cf3b9fe433d80807faa26", "ModLoader v0.3.10"},
  {"f3217d82ac6f036ea6ad7d059cdd2e0b693210f44de55b62cd1c0285864d9c10", "ModLoader v0.3.10 std.asi"},
  {"cace891a95b87e4a0fb5c886acc69c992cc64fbed495140bf839e4e4655922b1", "ModLoader v0.3.10 std.bank"},
  {"8f11cf187ee86e82b6de233ef29feb1d13e3049ce8960e7a2f7549c51774ba13", "ModLoader v0.3.10 std.data"},
  {"443356fb14a416f44771f82c1ac2a034ba5ebabb14225ce0355cb0f953141c2b", "ModLoader v0.3.10 std.dmaudio"},
  {"49a178cf6250c7f3aced363438000f1db9d8a5787b55225896965bcb6c618f75", "ModLoader v0.3.10 std.fx"},
  {"92269636092b8af2c61dbdd9907f9e704745203f5c8b966fd3f2a141e5045e62", "ModLoader v0.3.10 std.movies"},
  {"a24381e1c782f45f69e4bf53811cea22a0b021fe049a72ba106d0396fe4be1c9", "ModLoader v0.3.10 std.scm"},
  {"dc4b337e01792abe63eda4c3a893dc38a83ab304f2730b98353e944557277893", "ModLoader v0.3.10 std.sprites"},
  // Not allowlisted: std.stream (b65afd93..) crashes new-game streaming under Saif; the other ten plugins are fine.
  {"b44987532eebb4f99e65ba4e5c776ee46a33c80ff8611902dbb7e4ecb5dc6cb8", "ModLoader v0.3.10 std.text"},
  {"5d9080075b77d872146318573f97f1de757b32a54aa02600cb33e89c7ba5a052", "ModLoader v0.3.10 std.tracks"},
};

static std::string sha256_hex(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return "";
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  unsigned char buf[1 << 16];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
  bool bad = ferror(f);
  fclose(f);
  if (bad) return "";
  unsigned char d[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(d, &ctx);
  char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
  return hex;
}

static const AllowedMod* find_allowed(const std::string& host_path) {
  std::string h = sha256_hex(host_path);
  if (h.empty()) return nullptr;
  for (auto& a : kAllowed) if (h == a.sha256) return &a;
  return nullptr;
}

bool mod_file_allowed(const std::string& host_path, const char** what) {
  const AllowedMod* a = find_allowed(host_path);
  if (a && what) *what = a->what;
  return a != nullptr;
}

static bool has_ext(const std::string& n, const char* ext) {
  size_t l = strlen(ext);
  return n.size() > l && strcasecmp(n.c_str() + n.size() - l, ext) == 0;
}

std::string& mod_dll_directory() { static std::string d; return d; }

// LoadLibrary at run time (CLEO loading its plugins): maps the file if it is an allowlisted build and runs DllMain(DLL_PROCESS_ATTACH) right away.
uint32_t mod_load_library(Runtime& rt, const std::string& guest_name) {
  if (getenv("SAIF_NO_MODS")) return 0;
  std::string host = rt.vfs.resolve_read(guest_name);
  if (host.empty() && !mod_dll_directory().empty() && guest_name.find_first_of("\\/") == std::string::npos)
    host = rt.vfs.resolve_read(mod_dll_directory() + "\\" + guest_name);
  if (host.empty()) return 0;
  const char* what = nullptr;
  if (!mod_file_allowed(host, &what)) { fprintf(stderr, "[mods] blocked LoadLibrary(%s): not a supported build\n", guest_name.c_str()); return 0; }
  std::string err;
  if (!guest_dll_load(rt, host, err)) { fprintf(stderr, "[mods] %s: %s\n", guest_name.c_str(), err.c_str()); return 0; }
  GuestModule* m = guest_module_at(guest_module_bases().back());
  fprintf(stderr, "[mods] loaded %s (%s)\n", guest_name.c_str(), what);
  if (m->entry) {
    uint32_t ok = rt.call_guest(m->entry, {m->base, 1, 0});
    fprintf(stderr, "[mods] DllMain(%s) returned %u\n", m->name.c_str(), ok);
  }
  return m->base;
}

// Launcher overview: lists the ASIs Saif would load (allowlisted, with what they are) and skip (anything else) without starting the runtime.
void mods_scan(const std::string& game_dir, std::vector<std::string>& supported, std::vector<std::string>& unsupported) {
  supported.clear();
  unsupported.clear();
  auto child = [](const std::string& root, const char* name) -> std::string {
    DIR* d = opendir(root.c_str());
    if (!d) return "";
    std::string r;
    while (dirent* e = readdir(d)) if (!strcasecmp(e->d_name, name)) { r = root + "/" + e->d_name; break; }
    closedir(d);
    return r;
  };
  for (const char* sub : {"", "scripts", "plugins"}) {
    std::string dir = *sub ? child(game_dir, sub) : game_dir;
    if (dir.empty()) continue;
    DIR* d = opendir(dir.c_str());
    if (!d) continue;
    while (dirent* e = readdir(d)) {
      if (!has_ext(e->d_name, ".asi")) continue;
      std::string shown = *sub ? std::string(sub) + "/" + e->d_name : e->d_name;
      if (const AllowedMod* a = find_allowed(dir + "/" + e->d_name)) supported.push_back(shown + " (" + a->what + ")");
      else unsupported.push_back(shown);
    }
    closedir(d);
  }
  auto ci = [](const std::string& a, const std::string& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; };
  std::sort(supported.begin(), supported.end(), ci);
  std::sort(unsupported.begin(), unsupported.end(), ci);
}

static bool g_mods_active = false, g_mods_shaders = false;
bool mods_active() { return g_mods_active; }
bool mods_need_shaders() { return g_mods_shaders; }

// Load the allowlisted ASIs found next to the exe; everything else is reported and skipped.
bool mods_setup(Runtime& rt, std::string& err) {
  if (getenv("SAIF_NO_MODS")) return true;
  for (const char* sub : {"", "scripts", "plugins"}) {
    std::string dir = *sub ? rt.vfs.find_ci(rt.vfs.game_dir_, sub) : rt.vfs.game_dir_;
    if (dir.empty()) continue;
    DIR* d = opendir(dir.c_str());
    if (!d) continue;
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) if (has_ext(e->d_name, ".asi")) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });   // like the ASI loader: CLEO.asi before the ASIs that import it
    for (auto& n : names) {
      std::string path = dir + "/" + n;
      const char* what = nullptr;
      const AllowedMod* am = find_allowed(path);
      if (!am) { fprintf(stderr, "[mods] skipped %s: not a supported build\n", n.c_str()); continue; }
      what = am->what;
      if (am->samp_only && !samp_enabled()) { fprintf(stderr, "[mods] skipped %s (%s): SA-MP only\n", n.c_str(), what); continue; }
      fprintf(stderr, "[mods] loading %s (%s)\n", n.c_str(), what);
      if (!guest_dll_load(rt, path, err)) return false;
      g_mods_active = true;
      if (am->needs_shaders) g_mods_shaders = true;
    }
  }
  return true;
}

}  // namespace gta
