#include "vfs.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace gta {

static std::string lower(std::string s) {
  for (auto& c : s) c = tolower((unsigned char)c);
  return s;
}
static bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }
static void mkdirs(const std::string& p) {
  for (size_t i = 1; i < p.size(); i++)
    if (p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}

Vfs::Vfs(std::string game_dir, std::string save_dir) : game_dir_(std::move(game_dir)), overlay_(save_dir + "/overlay") {
  mkdirs(overlay_ + "/x");
}

std::string Vfs::normalize(const std::string& in) const {
  std::string p = in;
  std::replace(p.begin(), p.end(), '\\', '/');
  if (p.size() >= 2 && p[1] == ':') {
    if (p.size() >= 3 && p[2] == '/') p = p.substr(2);
    else { std::string c = cwd; std::replace(c.begin(), c.end(), '\\', '/'); p = c.substr(2) + "/" + p.substr(2); }
  } else if (p.empty() || p[0] != '/') {
    std::string c = cwd; std::replace(c.begin(), c.end(), '\\', '/');
    p = c.substr(2) + "/" + p;
  }
  std::vector<std::string> parts, out;
  size_t i = 0;
  while (i <= p.size()) {
    size_t j = p.find('/', i);
    if (j == std::string::npos) j = p.size();
    parts.push_back(p.substr(i, j - i));
    i = j + 1;
  }
  for (auto& s : parts) {
    if (s != "." && s != "..") while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();  // Win32 ignores trailing spaces/dots
    if (s.empty() || s == ".") continue;
    if (s == "..") { if (!out.empty()) out.pop_back(); continue; }
    out.push_back(s);
  }
  std::string r;
  for (auto& s : out) r += "/" + s;
  return r.empty() ? "/" : r;
}

std::string Vfs::find_ci(const std::string& root, const std::string& rel) {
  std::string cur = root;
  size_t i = 0;
  while (i < rel.size()) {
    while (i < rel.size() && rel[i] == '/') i++;
    size_t j = rel.find('/', i);
    if (j == std::string::npos) j = rel.size();
    if (j == i) break;
    std::string comp = rel.substr(i, j - i);
    i = j;
    std::string direct = cur + "/" + comp;
    if (exists(direct)) { cur = direct; continue; }
    auto it = dircache_.find(cur);
    if (it == dircache_.end()) {
      auto& m = dircache_[cur];
      if (DIR* d = opendir(cur.c_str())) {
        while (auto* e = readdir(d)) m[lower(e->d_name)] = e->d_name;
        closedir(d);
      }
      it = dircache_.find(cur);
    }
    auto f = it->second.find(lower(comp));
    if (f == it->second.end()) return "";
    cur += "/" + f->second;
  }
  return cur;
}

static bool under_root(const std::string& n, std::string& rel) {
  if (lower(n.substr(0, 4)) == "/gta" && (n.size() == 4 || n[4] == '/')) { rel = n.substr(4); return true; }
  return false;
}

std::string Vfs::resolve_read(const std::string& gp) {
  std::string n = normalize(gp), rel;
  if (!overrides_.empty()) { auto o = overrides_.find(lower(n)); if (o != overrides_.end()) return o->second; }
  std::string ov = find_ci(overlay_, n);
  if (!ov.empty() && exists(ov)) return ov;
  if (under_root(n, rel)) {
    std::string g = find_ci(game_dir_, rel);
    if (!g.empty() && exists(g)) return g;
    for (auto& xr : extra_roots_) { g = find_ci(xr, rel); if (!g.empty() && exists(g)) return g; }
  }
  return "";
}

std::string Vfs::resolve_write(const std::string& gp, bool keep_existing) {
  std::string n = normalize(gp), rel;
  std::string existing = find_ci(overlay_, n);
  std::string target = (!existing.empty() && exists(existing)) ? existing : overlay_ + n;
  if (!exists(target)) {
    mkdirs(target);
    if (keep_existing && under_root(n, rel)) {
      std::string g = find_ci(game_dir_, rel);
      if (!g.empty() && exists(g)) {  // copy-on-write
        FILE* a = fopen(g.c_str(), "rb");
        FILE* b = fopen(target.c_str(), "wb");
        if (a && b) { char buf[1 << 16]; size_t k; while ((k = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, k, b); }
        if (a) fclose(a);
        if (b) fclose(b);
      }
    }
  }
  return target;
}

bool Vfs::is_dir(const std::string& gp) {
  std::string n = normalize(gp), rel;
  std::string ov = find_ci(overlay_, n);
  struct stat st;
  if (!ov.empty() && stat(ov.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
  if (under_root(n, rel)) {
    std::string g = find_ci(game_dir_, rel);
    if (!g.empty() && stat(g.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
    for (auto& xr : extra_roots_) { g = find_ci(xr, rel); if (!g.empty() && stat(g.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true; }
  }
  return false;
}

}  // namespace gta
