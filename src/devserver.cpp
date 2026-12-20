#include "devserver.h"

#include <capstone/capstone.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <thread>

#include "d3d9.h"
#include "guest.h"
#include "input.h"
#include "jit.h"
#include "log.h"
#include "platform.h"

namespace gta {
uint64_t host_mono_ns();
bool samp_enabled();

namespace {
using Args = std::map<std::string, std::string>;

struct Req {
  std::string cmd;
  Args a;
  std::string reply;
  bool done = false, cancelled = false, needs_present = false;
};

std::atomic<bool> g_on{false}, g_paused{false}, g_exiting{false};
std::atomic<uint64_t> g_frames{0};
std::atomic<uint64_t> g_last_present{0};
std::atomic<double> g_fps{0}, g_frame_ms_avg{0}, g_frame_ms_max{0};
std::atomic<uint64_t> g_start_ns{0}, g_step_target{0};
std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::shared_ptr<Req>> g_q;
std::shared_ptr<Req> g_step_waiter;   // main thread only
std::string g_sock, g_pause_shot;
std::vector<std::pair<uint64_t, std::function<void()>>> g_timers;   // main thread only: {due ms, action}
uint64_t g_ft[256]; uint32_t g_ft_n = 0;                             // main thread only: frame timestamps (ns)

// ---- minimal JSON (flat request objects in, hand-built objects out) -------------------------------------------------------
std::string q(const std::string& s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break; case '\\': o += "\\\\"; break; case '\n': o += "\\n"; break; case '\r': o += "\\r"; break; case '\t': o += "\\t"; break;
      default: if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; } else o += char(c);
    }
  }
  return o + "\"";
}

struct Obj {
  std::string s;
  Obj& raw(const char* k, const std::string& v) { if (!s.empty()) s += ','; s += q(k) + ":" + v; return *this; }
  Obj& str(const char* k, const std::string& v) { return raw(k, q(v)); }
  Obj& u(const char* k, uint64_t v) { return raw(k, std::to_string(v)); }
  Obj& d(const char* k, double v) { char b[32]; snprintf(b, sizeof b, "%.2f", v); return raw(k, b); }
  Obj& b(const char* k, bool v) { return raw(k, v ? "true" : "false"); }
  std::string done() const { return "{" + s + "}"; }
};
std::string ok(Obj o = {}) { Obj r; r.b("ok", true); if (!o.s.empty()) r.s += "," + o.s; return r.done(); }
std::string err(const std::string& m) { Obj r; r.b("ok", false).str("error", m); return r.done(); }

void append_utf8(std::string& o, uint32_t c) {
  if (c < 0x80) o += char(c);
  else if (c < 0x800) { o += char(0xc0 | (c >> 6)); o += char(0x80 | (c & 0x3f)); }
  else { o += char(0xe0 | (c >> 12)); o += char(0x80 | ((c >> 6) & 0x3f)); o += char(0x80 | (c & 0x3f)); }
}

bool parse_obj(const std::string& s, Args& out, std::string& id_raw) {
  size_t i = 0, n = s.size();
  auto ws = [&] { while (i < n && isspace((unsigned char)s[i])) i++; };
  auto str = [&](std::string& o) {
    if (i >= n || s[i] != '"') return false;
    i++;
    while (i < n && s[i] != '"') {
      if (s[i] == '\\' && i + 1 < n) {
        char c = s[++i];
        switch (c) {
          case 'n': o += '\n'; break; case 't': o += '\t'; break; case 'r': o += '\r'; break; case 'b': o += '\b'; break; case 'f': o += '\f'; break;
          case 'u': if (i + 4 < n) { append_utf8(o, uint32_t(strtoul(s.substr(i + 1, 4).c_str(), nullptr, 16))); i += 4; } break;
          default: o += c;
        }
        i++;
      } else o += s[i++];
    }
    if (i >= n) return false;
    i++;
    return true;
  };
  ws();
  if (i >= n || s[i] != '{') return false;
  i++;
  for (;;) {
    ws();
    if (i < n && s[i] == '}') return true;
    std::string k, v;
    if (!str(k)) return false;
    ws(); if (i >= n || s[i] != ':') return false; i++; ws();
    bool is_str = i < n && s[i] == '"';
    if (is_str) { if (!str(v)) return false; }
    else {   // number / bool / null, or a nested value we keep raw
      size_t st = i; int depth = 0;
      while (i < n && (depth > 0 || (s[i] != ',' && s[i] != '}'))) { if (s[i] == '[' || s[i] == '{') depth++; if (s[i] == ']' || s[i] == '}') depth--; i++; }
      v = s.substr(st, i - st);
      while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back();
    }
    if (k == "id") id_raw = is_str ? q(v) : v;
    else out[k] = v;
    ws();
    if (i < n && s[i] == ',') { i++; continue; }
    if (i < n && s[i] == '}') return true;
    return false;
  }
}

uint64_t num(const Args& a, const char* k, uint64_t def) { auto it = a.find(k); return it == a.end() || it->second.empty() ? def : strtoull(it->second.c_str(), nullptr, 0); }
int64_t snum(const Args& a, const char* k, int64_t def) { auto it = a.find(k); return it == a.end() || it->second.empty() ? def : strtoll(it->second.c_str(), nullptr, 0); }
std::string sv(const Args& a, const char* k, const std::string& def = "") { auto it = a.find(k); return it == a.end() ? def : it->second; }

uint64_t now_ms() { return host_mono_ns() / 1000000; }

bool mapped(Runtime& rt, uint32_t a, uint32_t len) {
  uint64_t cur = a, end = uint64_t(a) + len;
  while (cur < end) {
    bool hit = false;
    for (auto& r : rt.g.regions) if (cur >= r.addr && cur < uint64_t(r.addr) + r.size) { cur = uint64_t(r.addr) + r.size; hit = true; break; }
    if (!hit) return false;
  }
  return true;
}

// ---- commands that run on the main thread -------------------------------------------------------------------------------
const char* state_name(int s) { return s == Thread::Ready ? "ready" : s == Thread::Blocked ? "blocked" : "done"; }

std::string cmd_status(Runtime& rt) {
  Obj o;
  o.u("uptime_ms", rt.now_ms() - rt.start_ms).u("frames", g_frames).d("fps", g_fps).b("paused", g_paused).b("user_control", !platform_agent_locked()).b("exiting", rt.exiting).u("exit_code", rt.exit_code);
  o.u("api_calls", rt.api_calls).u("threads", rt.threads.size()).u("game_width", d3d_width()).u("game_height", d3d_height());
  o.u("game_state", rt.g.at<uint32_t>(0xc8d4c0));   // gGameState (gta_sa.exe 1.0 US)
  o.u("log_seq", log_ring_last_seq());
  if (samp_enabled()) {
    uint32_t ng = rt.g.at<uint32_t>(0x3026eb94);   // samp.dll 0.3.7-R5 CNetGame*; +0x3cc = game state (0x500 = connected)
    o.b("samp", true);
    if (ng > 0x400000 && ng < 0x70000000 && mapped(rt, ng, 0x3d0)) o.u("samp_netgame_state", rt.g.at<uint32_t>(ng + 0x3cc));
  }
  return ok(o);
}

std::string cmd_read_mem(Runtime& rt, const Args& a) {
  uint32_t addr = uint32_t(num(a, "addr", 0)), len = uint32_t(num(a, "len", 64));
  if (len > 65536) len = 65536;
  if (!mapped(rt, addr, len)) return err("address range not mapped");
  std::string hex; hex.reserve(len * 2);
  static const char* d = "0123456789abcdef";
  for (uint32_t i = 0; i < len; i++) { uint8_t b = rt.g.at<uint8_t>(addr + i); hex += d[b >> 4]; hex += d[b & 15]; }
  Obj o; o.u("addr", addr).u("len", len).str("hex", hex);
  if (sv(a, "words") == "true" || sv(a, "words") == "1") {
    std::string w;
    for (uint32_t i = 0; i + 4 <= len; i += 4) { char b[16]; snprintf(b, sizeof b, "%08x ", rt.g.at<uint32_t>(addr + i)); w += b; }
    o.str("u32", w);
  }
  return ok(o);
}

std::string cmd_write_mem(Runtime& rt, const Args& a) {
  uint32_t addr = uint32_t(num(a, "addr", 0));
  std::vector<uint8_t> bytes; int hi = -1;
  for (char c : sv(a, "hex")) {
    int v = isdigit((unsigned char)c) ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
    if (v < 0) continue;
    if (hi < 0) hi = v; else { bytes.push_back(uint8_t(hi << 4 | v)); hi = -1; }
  }
  if (hi >= 0 || bytes.empty() || bytes.size() > 65536) return err("hex must be an even number of hex digits (1..65536 bytes)");
  if (!mapped(rt, addr, uint32_t(bytes.size()))) return err("address range not mapped");
  memcpy(rt.g.ptr(addr), bytes.data(), bytes.size());
  if (rt.jit) rt.jit->invalidate_range(addr, uint32_t(bytes.size()));
  return ok(Obj().u("written", bytes.size()));
}

std::string cmd_regs(Runtime& rt, const Args& a) {
  static const char* names[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
  uint32_t stack_words = uint32_t(num(a, "stack", 8));
  std::string arr = "[";
  for (auto& t : rt.threads) {
    if (a.count("thread") && num(a, "thread", 0) != t->id) continue;
    Ctx& c = t->cpu->ctx;
    Obj o;
    o.u("id", t->id).str("state", state_name(t->state)).b("current", t.get() == rt.cur).u("eip", c.eip);
    for (int i = 0; i < 8; i++) o.u(names[i], c.r[i]);
    std::string st;
    if (stack_words && mapped(rt, c.r[4], stack_words * 4)) for (uint32_t i = 0; i < stack_words; i++) { char b[16]; snprintf(b, sizeof b, "%08x ", rt.g.at<uint32_t>(c.r[4] + 4 * i)); st += b; }
    o.str("stack", st);
    if (arr.size() > 1) arr += ',';
    arr += o.done();
  }
  return ok(Obj().raw("threads", arr + "]"));
}

std::string cmd_disasm(Runtime& rt, const Args& a) {
  uint32_t addr = uint32_t(num(a, "addr", 0)), count = uint32_t(num(a, "count", 12));
  if (count > 200) count = 200;
  if (!mapped(rt, addr, 16)) return err("address not mapped");
  uint32_t avail = 16; while (avail < count * 15 && mapped(rt, addr, avail + 16)) avail += 16;
  csh h; cs_open(CS_ARCH_X86, CS_MODE_32, &h);
  cs_insn* ins; size_t n = cs_disasm(h, rt.g.ptr(addr), avail, addr, count, &ins);
  std::string out;
  for (size_t i = 0; i < n; i++) {
    char line[160]; std::string bytes;
    for (int k = 0; k < ins[i].size; k++) { char b[4]; snprintf(b, sizeof b, "%02x", ins[i].bytes[k]); bytes += b; }
    snprintf(line, sizeof line, "%08x  %-20s %s %s\n", (unsigned)ins[i].address, bytes.c_str(), ins[i].mnemonic, ins[i].op_str);
    out += line;
  }
  if (n) cs_free(ins, n);
  cs_close(&h);
  return ok(Obj().str("text", out));
}

std::string cmd_perf(Runtime& rt) {
  Obj o;
  o.d("fps", g_fps).d("frame_ms_avg", g_frame_ms_avg).d("frame_ms_max", g_frame_ms_max).u("frames", g_frames);
  if (rt.jit) {
    auto s = rt.jit->stats();
    o.u("jit_blocks", s.blocks).u("jit_translated_insns", s.insns).u("jit_fallbacks", s.fallbacks).u("jit_flushes", s.flushes);
    std::string fb;
    for (auto& [c, m] : rt.jit->top_fallbacks(15)) fb += m + "=" + std::to_string(c) + " ";
    o.str("jit_top_interpreted", fb);
    std::string sse;
    for (auto& [c, m] : jit_top_sse(40)) sse += m + "=" + std::to_string(c) + " ";
    o.str("jit_top_sse_host", sse);
  }
  std::vector<std::pair<uint64_t, std::string>> v;
  for (auto& [a, d] : rt.thunks) if (d.calls) v.push_back({d.calls, d.name});
  std::sort(v.rbegin(), v.rend());
  std::string top;
  for (size_t i = 0; i < v.size() && i < 12; i++) top += v[i].second + "=" + std::to_string(v[i].first) + " ";
  o.u("api_calls", rt.api_calls).str("top_apis_total", top);
  return ok(o);
}

void schedule(uint64_t delay_ms, std::function<void()> f) { g_timers.push_back({now_ms() + delay_ms, std::move(f)}); }

std::string cmd_input(Runtime&, const Args& a, const std::string& cmd) {
  auto action = sv(a, "action", "press");
  uint64_t hold = num(a, "hold_ms", 80);
  if (cmd == "key") {
    std::string name = sv(a, "key");
    int sc = platform_scancode_from_name(name.c_str());
    if (!sc) return err("unknown key '" + name + "' (use SDL names: A, Return, Space, Escape, Left Shift, Up, F1, ...)");
    if (action == "up") platform_inject_key(sc, false);
    else {
      platform_inject_key(sc, true);
      if (action == "press") schedule(hold, [sc] { platform_inject_key(sc, false); });
    }
    return ok();
  }
  if (cmd == "text") { platform_inject_text(sv(a, "text").c_str()); return ok(); }
  if (cmd == "mouse_move") { platform_inject_mouse_move(int(snum(a, "x", 0)), int(snum(a, "y", 0))); return ok(); }
  if (cmd == "wheel") { platform_inject_mouse_wheel(float(snum(a, "dy", 1))); return ok(); }
  if (cmd == "mouse_look") { platform_inject_mouse_look(float(snum(a, "dx", 0)), float(snum(a, "dy", 0))); return ok(); }
  if (cmd == "mouse_button" || cmd == "click") {
    int b = int(num(a, "button", 1));
    uint64_t delay = 0;
    if (cmd == "click" && a.count("x")) { platform_inject_mouse_move(int(snum(a, "x", 0)), int(snum(a, "y", 0))); delay = 80; }   // let the game see the cursor arrive first
    if (action == "up") platform_inject_mouse_button(b, false);
    else {
      schedule(delay, [b] { platform_inject_mouse_button(b, true); });
      if (action == "press") schedule(delay + hold, [b] { platform_inject_mouse_button(b, false); });
    }
    return ok();
  }
  return err("unknown input command");
}

void run_timers() {
  if (g_timers.empty()) return;
  uint64_t t = now_ms();
  auto due = std::move(g_timers);
  g_timers.clear();
  for (auto& [at, f] : due) { if (at <= t) f(); else g_timers.push_back({at, std::move(f)}); }
}

void finish(const std::shared_ptr<Req>& r, std::string reply) {
  std::lock_guard<std::mutex> lk(g_mu);
  r->reply = std::move(reply); r->done = true;
  g_cv.notify_all();
}

// Execute one queued request. Returns false if it must stay pending (reply sent later by the present hook).
bool execute(Runtime& rt, const std::shared_ptr<Req>& r, bool at_present) {
  const std::string& c = r->cmd; const Args& a = r->a;
  std::string rep;
  if (c == "status") rep = cmd_status(rt);
  else if (c == "read_mem") rep = cmd_read_mem(rt, a);
  else if (c == "write_mem") rep = cmd_write_mem(rt, a);
  else if (c == "regs") rep = cmd_regs(rt, a);
  else if (c == "disasm") rep = cmd_disasm(rt, a);
  else if (c == "perf") rep = cmd_perf(rt);
  else if (c == "set_trace") { rt.trace = sv(a, "on", "true") != "false"; rep = ok(Obj().b("trace", rt.trace)); }
  else if (c == "key" || c == "text" || c == "mouse_move" || c == "mouse_look" || c == "wheel" || c == "mouse_button" || c == "click") rep = cmd_input(rt, a, c);
  else if (c == "screenshot") {
    std::string path = sv(a, "path");
    if (path.empty()) rep = err("path required");
    else if (g_paused) {   // the frame captured when the pause took effect
      std::error_code ec; std::filesystem::copy_file(g_pause_shot, path, std::filesystem::copy_options::overwrite_existing, ec);
      rep = ec ? err("no frame captured at pause: " + ec.message()) : ok(Obj().b("from_pause", true));
    } else if (!at_present) return false;
    else {
      uint32_t w = 0, h = 0;
      rep = d3d_save_screenshot(rt, path.c_str(), uint32_t(num(a, "max_width", 960)), &w, &h) ? ok(Obj().u("width", w).u("height", h).u("frame", g_frames)) : err("screenshot failed (no backbuffer yet?)");
    }
  }
  else if (c == "pause") {
    if (g_paused) rep = ok(Obj().b("already", true));
    else if (!at_present) return false;
    else {
      uint32_t w, h; d3d_save_screenshot(rt, g_pause_shot.c_str(), 960, &w, &h);
      g_paused = true; rt.yield();
      rep = ok(Obj().u("frame", g_frames));
    }
  }
  else if (c == "resume") { g_paused = false; g_step_target = 0; rep = ok(); }
  else if (c == "step") {
    uint64_t n = num(a, "frames", 1);
    g_step_target = g_frames + (n ? n : 1);
    g_step_waiter = r; g_paused = false;
    return false;   // answered by devserver_present once the frame count is reached
  }
  else rep = err("unknown command '" + c + "'");
  finish(r, rep);
  return true;
}

void drain(Runtime& rt, bool at_present) {
  std::vector<std::shared_ptr<Req>> work;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto it = g_q.begin(); it != g_q.end();) {
      if ((*it)->cancelled) { it = g_q.erase(it); continue; }
      if ((*it)->needs_present && !at_present) { ++it; continue; }
      work.push_back(*it); it = g_q.erase(it);
    }
  }
  for (auto& r : work) {
    if (!execute(rt, r, at_present)) {
      if (r->cmd == "step") continue;   // owned by g_step_waiter now
      std::lock_guard<std::mutex> lk(g_mu); g_q.push_front(r);   // not ready yet (screenshot/pause wait for a present)
      r->needs_present = true;
    }
  }
}

// ---- connection handling (off the main thread) ------------------------------------------------------------------------------
std::string run_on_main(const std::string& cmd, const Args& a, int timeout_ms, bool needs_present = false) {
  auto r = std::make_shared<Req>();
  r->cmd = cmd; r->a = a;
  r->needs_present = needs_present || (cmd == "screenshot" && !g_paused) || (cmd == "pause" && !g_paused);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_q.push_back(r);
  }
  std::unique_lock<std::mutex> lk(g_mu);
  if (!g_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return r->done; })) {
    r->cancelled = true;
    return "";
  }
  return r->reply;
}

std::string cmd_logs(const Args& a) {
  size_t n = size_t(num(a, "n", 50));
  uint64_t since = num(a, "since", 0);
  std::string filter = sv(a, "filter");
  std::regex re;
  try { if (!filter.empty()) re = std::regex(filter, std::regex::ECMAScript | std::regex::icase); } catch (...) { return err("bad regex"); }
  auto lines = log_ring_read(since);
  std::vector<const LogLine*> sel;
  for (auto& l : lines) if (filter.empty() || std::regex_search(l.text, re)) sel.push_back(&l);
  std::string out;
  for (size_t i = sel.size() > n ? sel.size() - n : 0; i < sel.size(); i++) out += std::to_string(sel[i]->seq) + "| " + sel[i]->text + "\n";
  return ok(Obj().str("lines", out).u("next_seq", log_ring_last_seq()).u("matched", sel.size()));
}

std::string cmd_wait_log(const Args& a) {
  uint64_t seq = num(a, "since", 0), timeout = num(a, "timeout_ms", 30000), t0 = now_ms();
  std::regex re;
  try { re = std::regex(sv(a, "pattern"), std::regex::ECMAScript | std::regex::icase); } catch (...) { return err("bad regex"); }
  for (;;) {
    for (auto& l : log_ring_read(seq)) {
      seq = l.seq;
      if (std::regex_search(l.text, re)) return ok(Obj().b("matched", true).u("seq", l.seq).str("line", l.text).u("next_seq", log_ring_last_seq()));
    }
    if (g_exiting || now_ms() - t0 >= timeout) return ok(Obj().b("matched", false).u("next_seq", seq));
    usleep(40000);
  }
}

std::string cmd_wait_frames(const Args& a) {
  uint64_t n = num(a, "n", 1), timeout = num(a, "timeout_ms", 30000), start = g_frames, t0 = now_ms();
  while (g_frames < start + n) {
    if (now_ms() - t0 >= timeout) return ok(Obj().b("reached", false).u("frames", g_frames));
    usleep(4000);
  }
  return ok(Obj().b("reached", true).u("frames", g_frames));
}

std::string handle(const std::string& line) {
  Args a; std::string id = "null";
  if (!parse_obj(line, a, id)) return err("bad json");
  std::string cmd = sv(a, "cmd"), rep;
  if (cmd == "logs") rep = cmd_logs(a);
  else if (cmd == "wait_log") rep = cmd_wait_log(a);
  else if (cmd == "wait_frames") rep = cmd_wait_frames(a);
  else if (cmd == "ping") rep = ok(Obj().u("frames", g_frames));
  else {
    int timeout = cmd == "step" ? int(num(a, "timeout_ms", 60000)) + 1000 : cmd == "status" ? 3000 : 15000;
    rep = run_on_main(cmd, a, timeout);
    if (rep.empty()) {
      if (cmd == "status") rep = ok(Obj().b("responsive", false).u("frames", g_frames).d("fps", g_fps).b("paused", g_paused).u("log_seq", log_ring_last_seq()));
      else rep = err(cmd == "screenshot" || cmd == "pause" ? "no frame was presented within the timeout (loading screen, movie, hung or paused?)" : "game main thread did not respond (hung?)");
    }
  }
  return "{\"id\":" + id + "," + rep.substr(1);
}

void serve_conn(int fd) {
  std::string buf; char tmp[4096];
  for (;;) {
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n <= 0) break;
    buf.append(tmp, size_t(n));
    size_t p;
    while ((p = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, p); buf.erase(0, p + 1);
      if (line.empty()) continue;
      std::string rep = handle(line) + "\n";
      const char* d = rep.data(); size_t left = rep.size();
      while (left) { ssize_t w = write(fd, d, left); if (w <= 0) { close(fd); return; } d += w; left -= size_t(w); }
    }
  }
  close(fd);
}
}  // namespace

bool devserver_enabled() { return g_on; }

void devserver_start(Runtime& rt, const std::string& path) {
  g_sock = path; g_pause_shot = path + ".pause.png";
  g_start_ns = host_mono_ns();
  unlink(path.c_str());
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un sa{}; sa.sun_family = AF_UNIX;
  if (path.size() >= sizeof sa.sun_path) { fprintf(stderr, "[dev] socket path too long\n"); return; }
  strcpy(sa.sun_path, path.c_str());
  if (fd < 0 || bind(fd, (sockaddr*)&sa, sizeof sa) || listen(fd, 8)) { fprintf(stderr, "[dev] cannot listen on %s\n", path.c_str()); return; }
  chmod(path.c_str(), 0600);
  g_on = true;
  // Stall watchdog: while no frame has been presented for 300 ms, sample every thread's guest eip every 250 ms.
  std::thread([&rt] {
    for (;;) {
      usleep(250000);
      uint64_t lp = g_last_present.load();
      if (!lp || host_mono_ns() - lp < 300000000ull || g_paused) continue;
      std::string o = "[dev] stall " + std::to_string((host_mono_ns() - lp) / 1000000) + " ms:";
      for (auto& t : rt.threads) { char b[64]; snprintf(b, sizeof b, " t%u/%s eip=%x", unsigned(t->id), state_name(t->state), t->cpu->ctx.eip); o += b; auto it = rt.thunks.find(t->cpu->ctx.eip); if (it != rt.thunks.end()) o += "(" + it->second.name + ")"; }
      fprintf(stderr, "%s\n", o.c_str());
      if (!rt.threads.empty()) {   // return-address candidates on the main thread's stack
        Ctx& c = rt.threads[0]->cpu->ctx; std::string st = "[dev]   main stack:";
        if (mapped(rt, c.r[4], 512 * 4)) for (uint32_t i = 0; i < 512; i++) { uint32_t v = rt.g.at<uint32_t>(c.r[4] + 4 * i); if (v >= 0x401000 && v < 0x860000) { char b[16]; snprintf(b, sizeof b, " %x", v); st += b; } }
        fprintf(stderr, "%s\n", st.c_str());
        char rb[200]; snprintf(rb, sizeof rb, "[dev]   main regs: eax=%x ecx=%x edx=%x ebx=%x esp=%x ebp=%x esi=%x edi=%x eip=%x", c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.eip);
        fprintf(stderr, "%s\n", rb);
        if (mapped(rt, c.eip, 16)) { std::string by = "[dev]   bytes at eip:"; for (int i = 0; i < 16; i++) { char b[8]; snprintf(b, sizeof b, " %02x", rt.g.at<uint8_t>(c.eip + i)); by += b; } fprintf(stderr, "%s\n", by.c_str()); }
      }
    }
  }).detach();
  atexit([] { g_exiting = true; unlink(g_sock.c_str()); });
  std::thread([fd] {
    for (;;) { int c = accept(fd, nullptr, nullptr); if (c < 0) return; std::thread(serve_conn, c).detach(); }
  }).detach();
  fprintf(stderr, "[dev] control socket ready at %s\n", path.c_str());
}

void devserver_tick(Runtime& rt) {
  if (!g_on) return;
  drain(rt, false);
  run_timers();
  while (g_paused && !rt.exiting && !platform_quit_requested()) {   // paused: keep the window alive and serve requests
    platform_pump();
    drain(rt, false);
    run_timers();
    usleep(2000);
  }
}

void devserver_present(Runtime& rt) {
  if (!g_on) return;
  uint64_t t = host_mono_ns();
  g_frames++;
  { static uint64_t lastp = 0; if (lastp && t - lastp > 150000000ull) fprintf(stderr, "[dev] frame spike %.0f ms at frame %llu\n", double(t - lastp) / 1e6, (unsigned long long)g_frames); lastp = t; g_last_present = t; }
  g_ft[g_ft_n++ & 255] = t;
  {   // fps / frame time over the last second
    uint32_t cnt = 0; double mx = 0, sum = 0; uint64_t prev = 0;
    for (uint32_t i = 0; i < 256 && i < g_ft_n; i++) {
      uint64_t ts = g_ft[(g_ft_n - 1 - i) & 255];
      if (t - ts > 1000000000ull) break;
      if (prev) { double ms = double(prev - ts) / 1e6; mx = std::max(mx, ms); sum += ms; }
      prev = ts; cnt++;
    }
    if (cnt > 1) { g_fps = (cnt - 1) * 1000.0 / sum; g_frame_ms_avg = sum / (cnt - 1); g_frame_ms_max = mx; }
  }
  if (g_step_target && g_frames >= g_step_target) {
    uint32_t w, h; d3d_save_screenshot(rt, g_pause_shot.c_str(), 960, &w, &h);
    g_step_target = 0; g_paused = true; rt.yield();
    if (g_step_waiter) { finish(g_step_waiter, ok(Obj().u("frame", g_frames))); g_step_waiter.reset(); }
  }
  drain(rt, true);
}

}  // namespace gta
