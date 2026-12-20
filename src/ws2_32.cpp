// Winsock on host BSD sockets (used by the SA-MP client's RakNet UDP). Guest SOCKET == host fd. Host sockets are always
// O_NONBLOCK; "blocking" guest sockets are emulated with block_until so one waiting socket never stalls the other guest threads.
// Registered by ordinal ("#N", wsock32/ws2_32 share them) and by name.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <set>

#include "win32.h"

namespace gta {

static int g_wsa_err = 0;
static const bool g_net_log = getenv("GTA_NET_LOG") != nullptr;   // dev: log socket activity
#include <ctime>
#include <cstdarg>
static void nlog(const char* fmt, ...) {   // GTA_NET_LOG: wall-clock stamped so lines can be matched against a guest plugin's own log
  time_t t = time(nullptr); struct tm tmv; localtime_r(&t, &tmv);
  fprintf(stderr, "[net %02d:%02d:%02d] ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}
// Which guest module/offsets are on the stack (the callers that led here): lets a log say which plugin code closed a socket.
static std::string guest_stack_modules(Runtime& rt) {
  std::string out; int n = 0;
  uint32_t sp = rt.cpu().esp();
  for (int i = 0; i < 600 && n < 14; i++) {
    uint32_t v = rt.g.at<uint32_t>(sp + 4 * i);
    if (GuestModule* m = guest_module_at_address(v)) { char b[64]; snprintf(b, sizeof b, " %s+0x%x", m->name.c_str(), v - m->base); out += b; n++; }
  }
  return out;
}
static void ndump(const char* tag, int fd, const uint8_t* p, ssize_t n) {   // GTA_NET_LOG: payload of TCP traffic (1-byte messages are the plugin's own wake-ups and are skipped)
  if (n <= 1) return;
  char hex[3 * 24 + 1] = {}, txt[65] = {};
  for (int i = 0; i < 24 && i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", p[i]);
  for (int i = 0; i < 64 && i < n; i++) txt[i] = p[i] >= 32 && p[i] < 127 ? char(p[i]) : '.';
  nlog("%s fd=%d %zd bytes: %s| %s\n", tag, fd, n, hex, txt);
}
static std::set<int>& user_nonblock() { static std::set<int> s; return s; }

static int wsa_from_errno(int e) {
  switch (e) {
    case EAGAIN: return 10035;
    case EINPROGRESS: return 10036;
    case EALREADY: return 10037;
    case ENOTSOCK: return 10038;
    case EBADF: return 10038;
    case EMSGSIZE: return 10040;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return 10042;
    case EPROTONOSUPPORT: return 10043;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ECONNABORTED: return 10053;
    case ECONNRESET: return 10054;
    case ENOBUFS: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    case EACCES: return 10013;
    default: return 10022;
  }
}
static uint32_t fail(int e = errno) { g_wsa_err = wsa_from_errno(e); return 0xffffffff; }

// Windows sockaddr_in {u16 family; u16 port(be); u32 addr(be); u8 zero[8]} <-> BSD sockaddr_in (leading sin_len)
static bool to_host(Runtime& rt, uint32_t p, uint32_t len, sockaddr_in& out) {
  if (!p || len < 8) return false;
  memset(&out, 0, sizeof out);
  out.sin_len = sizeof out;
  out.sin_family = rt.g.at<uint16_t>(p);
  out.sin_port = rt.g.at<uint16_t>(p + 2);
  out.sin_addr.s_addr = rt.g.at<uint32_t>(p + 4);
  return true;
}
static void to_guest(Runtime& rt, const sockaddr_in& in, uint32_t p, uint32_t lenp) {
  if (!p) return;
  uint32_t cap = lenp ? rt.g.at<uint32_t>(lenp) : 16;
  uint8_t tmp[16] = {};
  uint16_t fam = in.sin_family, port = in.sin_port;
  memcpy(tmp, &fam, 2); memcpy(tmp + 2, &port, 2); memcpy(tmp + 4, &in.sin_addr.s_addr, 4);
  memcpy(rt.g.ptr(p), tmp, cap < 16 ? cap : 16);
  if (lenp) rt.g.at<uint32_t>(lenp) = 16;
}

static bool poll_one(int fd, short ev) { pollfd p{fd, ev, 0}; return poll(&p, 1, 0) > 0 && (p.revents & (ev | POLLHUP | POLLERR)); }

// Run `again` (re-executes the API when the socket is ready) for sockets in guest-blocking mode.
static uint32_t would_block(Runtime& rt, int fd, short ev) {
  if (user_nonblock().count(fd)) return fail(EAGAIN);
  rt.block_until([fd, ev] { return poll_one(fd, ev); });
  return 0;
}

#define WSA(ord, name, nargs, ...)                                                            \
  static uint32_t wsa_##name(Runtime& rt) __VA_ARGS__                                         \
  static ApiReg _wo_##name("ws2_32!#" #ord, nargs, wsa_##name);                               \
  static ApiReg _wn_##name("ws2_32!" #name, nargs, wsa_##name);

WSA(115, WSAStartup, 2, { memset(rt.g.ptr(rt.arg(1)), 0, 400); rt.g.at<uint16_t>(rt.arg(1)) = rt.arg(0) ? uint16_t(rt.arg(0)) : 0x0202; rt.g.at<uint16_t>(rt.arg(1) + 2) = 0x0202; return 0; })
WSA(116, WSACleanup, 0, { return 0; })
WSA(111, WSAGetLastError, 0, { return g_wsa_err; })
WSA(112, WSASetLastError, 1, { g_wsa_err = rt.arg(0); return 0; })
WSA(8, htonl, 1, { return htonl(rt.arg(0)); })
WSA(9, htons, 1, { return htons(uint16_t(rt.arg(0))); })
WSA(14, ntohl, 1, { return ntohl(rt.arg(0)); })
WSA(15, ntohs, 1, { return ntohs(uint16_t(rt.arg(0))); })
WSA(11, inet_addr, 1, { in_addr a; if (!inet_aton(rt.str(rt.arg(0)).c_str(), &a)) return 0xffffffff; return a.s_addr; })
WSA(12, inet_ntoa, 1, {
  static uint32_t buf = 0;
  if (!buf) buf = rt.g.heap_alloc(32);
  in_addr a; a.s_addr = rt.arg(0);
  strcpy((char*)rt.g.ptr(buf), inet_ntoa(a));
  return buf;
})
WSA(23, socket, 3, {
  int fd = ::socket(rt.arg(0), rt.arg(1), rt.arg(2));
  if (g_net_log) fprintf(stderr, "[net] socket(%u,%u,%u) -> %d\n", rt.arg(0), rt.arg(1), rt.arg(2), fd);
  if (fd < 0) return fail();
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  return fd;
})
WSA(3, closesocket, 1, { int fd = rt.arg(0); if (g_net_log) nlog("closesocket fd=%d (guest caller 0x%08x)\n", fd, rt.g.at<uint32_t>(rt.cpu().esp())); user_nonblock().erase(fd); return ::close(fd) ? fail() : 0; })
WSA(22, shutdown, 2, {
  if (g_net_log) {
    int pending = 0; ::ioctl(rt.arg(0), FIONREAD, &pending);
    pollfd pf{int(rt.arg(0)), POLLIN, 0}; poll(&pf, 1, 0);
    nlog("shutdown fd=%u how=%u pending=%d revents=0x%x stack:%s\n", rt.arg(0), rt.arg(1), pending, pf.revents, guest_stack_modules(rt).c_str());
  }
  return ::shutdown(rt.arg(0), rt.arg(1)) ? fail() : 0; })
WSA(2, bind, 3, {
  sockaddr_in a; if (!to_host(rt, rt.arg(1), rt.arg(2), a)) return fail(EINVAL);
  int r = ::bind(rt.arg(0), (sockaddr*)&a, sizeof a);
  if (g_net_log) fprintf(stderr, "[net] bind fd=%u port=%u -> %d (errno %d)\n", rt.arg(0), ntohs(a.sin_port), r, r ? errno : 0);
  return r ? fail() : 0;
})
WSA(4, connect, 3, {
  int fd = rt.arg(0);
  sockaddr_in a; if (!to_host(rt, rt.arg(1), rt.arg(2), a)) return fail(EINVAL);
  if (g_net_log) nlog("connect fd=%d -> %s:%u\n", fd, inet_ntoa(a.sin_addr), ntohs(a.sin_port));
  if (::connect(fd, (sockaddr*)&a, sizeof a) == 0) return 0;
  if (errno == EISCONN && !user_nonblock().count(fd)) return 0;   // second pass after waiting for writability
  if (errno == EINPROGRESS || errno == EALREADY) {
    if (user_nonblock().count(fd)) return fail(EAGAIN);
    rt.block_until([fd] { return poll_one(fd, POLLOUT); });
    return 0;
  }
  return fail();
})
WSA(13, listen, 2, { return ::listen(rt.arg(0), rt.arg(1)) ? fail() : 0; })
WSA(1, accept, 3, {
  int fd = rt.arg(0); sockaddr_in a; socklen_t l = sizeof a;
  int c = ::accept(fd, (sockaddr*)&a, &l);
  if (c < 0) { if (errno == EAGAIN) return would_block(rt, fd, POLLIN); return fail(); }
  fcntl(c, F_SETFL, fcntl(c, F_GETFL) | O_NONBLOCK);
  to_guest(rt, a, rt.arg(1), rt.arg(2));
  return c;
})
WSA(19, send, 4, {
  ssize_t n = ::send(rt.arg(0), rt.g.ptr(rt.arg(1)), rt.arg(2), rt.arg(3));
  if (g_net_log) nlog("send fd=%u len=%u -> %zd (errno %d)\n", rt.arg(0), rt.arg(2), n, n < 0 ? errno : 0);
  if (n < 0) { if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLOUT); return fail(); }
  return n;
})
WSA(20, sendto, 6, {
  sockaddr_in a; bool has = to_host(rt, rt.arg(4), rt.arg(5), a);
  if (g_net_log && has) fprintf(stderr, "[net] sendto fd=%u len=%u -> %s:%u\n", rt.arg(0), rt.arg(2), inet_ntoa(a.sin_addr), ntohs(a.sin_port));
  ssize_t n = ::sendto(rt.arg(0), rt.g.ptr(rt.arg(1)), rt.arg(2), rt.arg(3), has ? (sockaddr*)&a : nullptr, has ? sizeof a : 0);
  if (n < 0) { if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLOUT); return fail(); }
  return n;
})
WSA(16, recv, 4, {
  ssize_t n = ::recv(rt.arg(0), rt.g.ptr(rt.arg(1)), rt.arg(2), rt.arg(3));
  if (g_net_log && !(n < 0 && errno == EAGAIN)) nlog("recv fd=%u len=%u -> %zd (errno %d)\n", rt.arg(0), rt.arg(2), n, n < 0 ? errno : 0);
  if (n < 0) { if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLIN); return fail(); }
  return n;
})
WSA(17, recvfrom, 6, {
  sockaddr_in a; socklen_t l = sizeof a; memset(&a, 0, sizeof a);
  ssize_t n = ::recvfrom(rt.arg(0), rt.g.ptr(rt.arg(1)), rt.arg(2), rt.arg(3), (sockaddr*)&a, &l);
  if (n < 0) { if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLIN); return fail(); }
  if (g_net_log) fprintf(stderr, "[net] recvfrom fd=%u -> %zd bytes from %s:%u\n", rt.arg(0), n, inet_ntoa(a.sin_addr), ntohs(a.sin_port));
  to_guest(rt, a, rt.arg(4), rt.arg(5));
  return n;
})
WSA(6, getsockname, 3, {
  sockaddr_in a; socklen_t l = sizeof a;
  if (::getsockname(rt.arg(0), (sockaddr*)&a, &l)) return fail();
  to_guest(rt, a, rt.arg(1), rt.arg(2)); return 0;
})
WSA(5, getpeername, 3, {
  sockaddr_in a; socklen_t l = sizeof a;
  if (::getpeername(rt.arg(0), (sockaddr*)&a, &l)) return fail();
  to_guest(rt, a, rt.arg(1), rt.arg(2)); return 0;
})
WSA(10, ioctlsocket, 3, {
  uint32_t cmd = rt.arg(1), argp = rt.arg(2);
  if (cmd == 0x8004667e) { if (rt.g.at<uint32_t>(argp)) user_nonblock().insert(rt.arg(0)); else user_nonblock().erase(rt.arg(0)); return 0; }   // FIONBIO
  if (cmd == 0x4004667f) { int n = 0; ::ioctl(rt.arg(0), FIONREAD, &n); rt.g.at<uint32_t>(argp) = n; return 0; }                              // FIONREAD
  return fail(EINVAL);
})
WSA(21, setsockopt, 5, {
  uint32_t level = rt.arg(1), opt = rt.arg(2), val = rt.arg(3), len = rt.arg(4);
  if (level == 0xffff && (opt == 4 || opt == 0x20 || opt == 0x1001 || opt == 0x1002) && len >= 4) {   // REUSEADDR BROADCAST SNDBUF RCVBUF
    int v = rt.g.at<int32_t>(val);
    ::setsockopt(rt.arg(0), SOL_SOCKET, opt, &v, sizeof v);
  } else if (level == 6 && opt == 1 && len >= 4) {   // TCP_NODELAY
    int v = rt.g.at<int32_t>(val); ::setsockopt(rt.arg(0), IPPROTO_TCP, 1, &v, sizeof v);
  }
  return 0;   // everything else (timeouts, linger, DF) is accepted and ignored
})
WSA(7, getsockopt, 5, {
  uint32_t level = rt.arg(1), opt = rt.arg(2), val = rt.arg(3), lenp = rt.arg(4);
  int v = 0; socklen_t l = sizeof v;
  if (level == 0xffff && (opt == 0x1007 || opt == 4 || opt == 0x20 || opt == 0x1001 || opt == 0x1002)) ::getsockopt(rt.arg(0), SOL_SOCKET, opt, &v, &l);
  if (val && lenp && rt.g.at<uint32_t>(lenp) >= 4) { rt.g.at<int32_t>(val) = v; rt.g.at<uint32_t>(lenp) = 4; }
  return 0;
})
WSA(57, gethostname, 2, { std::string h = "saif"; strncpy((char*)rt.g.ptr(rt.arg(0)), h.c_str(), rt.arg(1)); return 0; })
WSA(52, gethostbyname, 1, {
  static uint32_t blk = 0;
  if (!blk) blk = rt.g.heap_alloc(512);
  std::string name = rt.str(rt.arg(0));
  addrinfo hints{}, *res = nullptr; hints.ai_family = AF_INET;
  if (getaddrinfo(name.c_str(), nullptr, &hints, &res) || !res) { g_wsa_err = 11001; return 0; }
  uint32_t ip = ((sockaddr_in*)res->ai_addr)->sin_addr.s_addr; freeaddrinfo(res);
  // layout: hostent(16) | aliases[1] | addr_list[2] | ip | name
  uint32_t aliases = blk + 16, list = blk + 20, ipp = blk + 28, np = blk + 32;
  rt.g.at<uint32_t>(blk) = np; rt.g.at<uint32_t>(blk + 4) = aliases;
  rt.g.at<uint16_t>(blk + 8) = 2; rt.g.at<uint16_t>(blk + 10) = 4; rt.g.at<uint32_t>(blk + 12) = list;
  rt.g.at<uint32_t>(aliases) = 0; rt.g.at<uint32_t>(list) = ipp; rt.g.at<uint32_t>(list + 4) = 0;
  rt.g.at<uint32_t>(ipp) = ip;
  strncpy((char*)rt.g.ptr(np), name.c_str(), 400);
  return blk;
})
// fd_set is {u32 count; u32 sockets[64]}
WSA(18, select, 5, {
  uint32_t sets[3] = {rt.arg(1), rt.arg(2), rt.arg(3)}, tv = rt.arg(4);
  static const short ev[3] = {POLLIN, POLLOUT, POLLPRI};
  std::vector<pollfd> pf;
  for (int k = 0; k < 3; k++) if (sets[k]) for (uint32_t i = 0, n = rt.g.at<uint32_t>(sets[k]); i < n && i < 64; i++) pf.push_back({int(rt.g.at<uint32_t>(sets[k] + 4 + 4 * i)), ev[k], 0});
  std::vector<std::pair<int, short>> want;
  for (auto& p : pf) want.push_back({p.fd, p.events});
  auto probe = [](const std::vector<std::pair<int, short>>& w) { std::vector<pollfd> v; for (auto& x : w) v.push_back({x.first, x.second, 0}); return v; };
  auto v = probe(want);
  int n = v.empty() ? 0 : poll(v.data(), v.size(), 0);
  if (n == 0) {
    int64_t ms = tv ? int64_t(rt.g.at<int32_t>(tv)) * 1000 + rt.g.at<int32_t>(tv + 4) / 1000 : -1;
    if (rt.cur->timed_out) { rt.cur->timed_out = false; }
    else if (ms != 0) {
      rt.block_until([want, probe] { auto v = probe(want); return !v.empty() && poll(v.data(), v.size(), 0) > 0; }, ms);
      return 0;
    }
    for (int k = 0; k < 3; k++) if (sets[k]) rt.g.at<uint32_t>(sets[k]) = 0;
    return 0;
  }
  size_t idx = 0;
  int ready = 0;
  for (int k = 0; k < 3; k++) {
    if (!sets[k]) continue;
    uint32_t cnt = rt.g.at<uint32_t>(sets[k]), out = 0;
    for (uint32_t i = 0; i < cnt && i < 64; i++, idx++) {
      bool r = v[idx].revents & (ev[k] | POLLHUP | POLLERR);
      if (r) { rt.g.at<uint32_t>(sets[k] + 4 + 4 * out++) = v[idx].fd; ready++; }
    }
    rt.g.at<uint32_t>(sets[k]) = out;
  }
  return ready;
})
WSA(151, __WSAFDIsSet, 2, {
  uint32_t s = rt.arg(0), set = rt.arg(1);
  for (uint32_t i = 0, n = rt.g.at<uint32_t>(set); i < n && i < 64; i++) if (rt.g.at<uint32_t>(set + 4 + 4 * i) == s) return 1;
  return 0;
})

// Extended calls used without overlapped I/O (Boost.Asio's reactor): same semantics as socket/send/recv, scatter/gather over WSABUF {len, ptr}.
static ApiReg _wn_WSASocketA("ws2_32!WSASocketA", 6, wsa_socket);   // (af, type, protocol, info, group, flags): arguments 0-2 are socket()'s
static ApiReg _wn_WSASend("ws2_32!WSASend", 7, [](Runtime& rt) -> uint32_t {   // (s, bufs, count, sent*, flags, overlapped, completion)
  uint32_t total = 0;
  for (uint32_t i = 0; i < rt.arg(2); i++) {
    uint32_t len = rt.g.at<uint32_t>(rt.arg(1) + 8 * i), ptr = rt.g.at<uint32_t>(rt.arg(1) + 8 * i + 4);
    if (!len) continue;
    ssize_t n = ::send(rt.arg(0), rt.g.ptr(ptr), len, 0);
    if (g_net_log && !(n < 0 && errno == EAGAIN)) { nlog("WSASend fd=%u len=%u -> %zd (errno %d)\n", rt.arg(0), len, n, n < 0 ? errno : 0); if (n > 0) ndump("  out", rt.arg(0), rt.g.ptr(ptr), n); }
    if (n < 0) { if (total) break; if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLOUT); return fail(); }
    total += n;
    if (uint32_t(n) < len) break;
  }
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = total;
  return 0;
});
static ApiReg _wn_WSARecv("ws2_32!WSARecv", 7, [](Runtime& rt) -> uint32_t {   // (s, bufs, count, received*, flags*, overlapped, completion)
  uint32_t total = 0;
  for (uint32_t i = 0; i < rt.arg(2); i++) {
    uint32_t len = rt.g.at<uint32_t>(rt.arg(1) + 8 * i), ptr = rt.g.at<uint32_t>(rt.arg(1) + 8 * i + 4);
    if (!len) continue;
    ssize_t n = ::recv(rt.arg(0), rt.g.ptr(ptr), len, 0);
    if (g_net_log && !(n < 0 && errno == EAGAIN)) { nlog("WSARecv fd=%u len=%u -> %zd (errno %d)\n", rt.arg(0), len, n, n < 0 ? errno : 0); if (n > 0) ndump("  in ", rt.arg(0), rt.g.ptr(ptr), n); }
    if (n < 0) { if (total) break; if (errno == EAGAIN) return would_block(rt, rt.arg(0), POLLIN); return fail(); }
    total += n;
    if (uint32_t(n) < len) break;
  }
  if (rt.arg(3)) rt.g.at<uint32_t>(rt.arg(3)) = total;
  if (rt.arg(4)) rt.g.at<uint32_t>(rt.arg(4)) = 0;
  return 0;
});
static ApiReg _wn_WSAAddressToStringA("ws2_32!WSAAddressToStringA", 5, [](Runtime& rt) -> uint32_t {   // (sockaddr*, len, info, char* out, DWORD* outlen): "a.b.c.d[:port]"
  sockaddr_in a;
  if (!to_host(rt, rt.arg(0), rt.arg(1), a) || !rt.arg(3) || !rt.arg(4)) { g_wsa_err = 10022; return 0xffffffff; }
  std::string str = inet_ntoa(a.sin_addr);
  if (a.sin_port) str += ":" + std::to_string(ntohs(a.sin_port));
  if (rt.g.at<uint32_t>(rt.arg(4)) < str.size() + 1) { rt.g.at<uint32_t>(rt.arg(4)) = str.size() + 1; g_wsa_err = 10014; return 0xffffffff; }
  memcpy(rt.g.ptr(rt.arg(3)), str.c_str(), str.size() + 1);
  rt.g.at<uint32_t>(rt.arg(4)) = str.size() + 1;
  return 0;
});

// int getaddrinfo(node, service, const ADDRINFOA* hints, ADDRINFOA** res): IPv4 only. Windows ADDRINFOA = {flags, family, socktype, protocol, addrlen, canonname*, addr*, next*} (32 bytes).
static ApiReg _wn_getaddrinfo("ws2_32!getaddrinfo", 4, [](Runtime& rt) -> uint32_t {
  std::string node = rt.str(rt.arg(0)), svc = rt.str(rt.arg(1));
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  if (uint32_t h = rt.arg(2)) { hints.ai_flags = rt.g.at<uint32_t>(h) & 7; hints.ai_socktype = rt.g.at<uint32_t>(h + 8); hints.ai_protocol = rt.g.at<uint32_t>(h + 12); }
  if (g_net_log) fprintf(stderr, "[net] getaddrinfo(%s, %s)\n", node.c_str(), svc.c_str());
  int rc = ::getaddrinfo(node.empty() ? nullptr : node.c_str(), svc.empty() ? nullptr : svc.c_str(), &hints, &res);
  if (rc || !res) { g_wsa_err = rc == EAI_SERVICE ? 10109 : 11001; return g_wsa_err; }   // WSATYPE_NOT_FOUND / WSAHOST_NOT_FOUND
  uint32_t head = 0, prev = 0;
  for (addrinfo* a = res; a; a = a->ai_next) {
    if (a->ai_family != AF_INET) continue;
    uint32_t n = rt.g.heap_alloc(48), sa = n + 32;
    memset(rt.g.ptr(n), 0, 48);
    rt.g.at<uint32_t>(n + 4) = 2; rt.g.at<uint32_t>(n + 8) = a->ai_socktype; rt.g.at<uint32_t>(n + 12) = a->ai_protocol;
    rt.g.at<uint32_t>(n + 16) = 16; rt.g.at<uint32_t>(n + 24) = sa;
    sockaddr_in* in = (sockaddr_in*)a->ai_addr;
    to_guest(rt, *in, sa, 0);
    if (prev) rt.g.at<uint32_t>(prev + 28) = n; else head = n;
    prev = n;
  }
  freeaddrinfo(res);
  if (!head) { g_wsa_err = 11001; return g_wsa_err; }
  rt.g.at<uint32_t>(rt.arg(3)) = head;
  return 0;
});
static ApiReg _wn_freeaddrinfo("ws2_32!freeaddrinfo", 1, [](Runtime&) -> uint32_t { return 0; });   // nodes live in the guest heap; a few dozen bytes per lookup

}  // namespace gta
