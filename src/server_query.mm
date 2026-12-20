// UDP query client, see server_query.h. ARC. Everything below runs on one serial queue (`q`); results go to the main queue.
#import "server_query.h"

#include "codepage.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

@implementation SaifQueryResult
@end

namespace {
constexpr size_t kMaxInFlight = 16;   // servers asked at once; the rest wait their turn
constexpr double kFirstTimeout = 1.2; // seconds until the single retry
constexpr double kRetryTimeout = 1.5; // seconds until giving up after the retry
constexpr double kPongGrace = 0.25;   // after the info reply, how long to wait for the ping reply
constexpr uint32_t kMaxText = 512;    // sanity cap for the hostname / mode / language strings

double now_s() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e9; }
uint32_t now_us() { return uint32_t(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000); }

struct Target {
  std::string key;   // "a.b.c.d:port", the resolved address
  sockaddr_in sa;
};

struct Pending {
  Target t;
  std::vector<std::string> addresses;   // the names the caller used for it
};

struct Flight {
  Target t;
  std::vector<std::string> addresses;
  int attempt = 0;
  double sentAt = 0, deadline = 0, infoAt = 0;
  bool gotInfo = false;
  int infoRtt = 0, pongRtt = 0;
  SaifQueryResult* info = nil;
};

// "SAMP" + ipv4 + port (little endian) + opcode; the ping opcode carries a 4-byte timestamp that the server echoes back.
size_t build_packet(const sockaddr_in& sa, char op, uint8_t* buf) {
  memcpy(buf, "SAMP", 4);
  memcpy(buf + 4, &sa.sin_addr.s_addr, 4);
  uint16_t port = ntohs(sa.sin_port);
  buf[8] = port & 0xff;
  buf[9] = port >> 8;
  buf[10] = op;
  if (op != 'p') return 11;
  uint32_t t = now_us();
  memcpy(buf + 11, &t, 4);
  return 15;
}

std::string key_of(const sockaddr_in& sa) {
  char ip[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
  return std::string(ip) + ":" + std::to_string(ntohs(sa.sin_port));
}

// Server strings are UTF-8 or a legacy code page (the client sends whatever the server is configured with): strict UTF-8 first, then detection among the usual Windows pages.
NSString* decode_text(const uint8_t* p, size_t n, bool* strict) {
  if (!n) return @"";
  NSData* d = [NSData dataWithBytes:p length:n];
  if (NSString* s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]) return s;
  *strict = false;
  NSString* converted = nil;
  BOOL lossy = NO;
  NSDictionary* opts = @{
    NSStringEncodingDetectionSuggestedEncodingsKey : @[ @(NSWindowsCP1252StringEncoding), @(NSWindowsCP1251StringEncoding), @(NSWindowsCP1250StringEncoding) ],
    NSStringEncodingDetectionUseOnlySuggestedEncodingsKey : @YES,
    NSStringEncodingDetectionAllowLossyKey : @NO,
  };
  [NSString stringEncodingForData:d encodingOptions:opts convertedString:&converted usedLossyConversion:&lossy];
  if (converted) {   // detection sometimes takes Russian for Western text
    std::string s = converted.UTF8String ?: "";
    return gta::is_misread_cyrillic(s) ? @(gta::repair_cyrillic(s).c_str()) : converted;
  }
  return [[NSString alloc] initWithData:d encoding:NSISOLatin1StringEncoding] ?: @"";
}

// Info reply body (after the 11-byte header): u8 password, u16 players, u16 max, then three u32-length-prefixed strings. nil if malformed.
SaifQueryResult* parse_info(const uint8_t* p, size_t n) {
  if (n < 5) return nil;
  SaifQueryResult* r = [SaifQueryResult new];
  r.password = p[0] != 0;
  r.players = p[1] | (p[2] << 8);
  r.maxPlayers = p[3] | (p[4] << 8);
  size_t pos = 5;
  NSString* strings[3];
  bool strict = true;
  for (int i = 0; i < 3; i++) {
    if (n - pos < 4) return nil;
    uint32_t len;
    memcpy(&len, p + pos, 4);
    pos += 4;
    if (len > kMaxText || len > n - pos) return nil;
    strings[i] = decode_text(p + pos, len, &strict);
    pos += len;
  }
  r.hostname = strings[0];
  r.gameMode = strings[1];
  r.language = strings[2];
  r.textIsUTF8 = strict;
  return r;
}

// Client list reply body: u16 count, then per player u8 name length, name, i32 score. nil if malformed.
NSArray<NSDictionary*>* parse_players(const uint8_t* p, size_t n) {
  if (n < 2) return nil;
  size_t count = p[0] | (p[1] << 8), pos = 2;
  NSMutableArray* out = [NSMutableArray array];
  bool strict = true;
  for (size_t i = 0; i < count; i++) {
    if (pos >= n) return nil;
    size_t len = p[pos++];
    if (n - pos < len + 4) return nil;
    NSString* name = decode_text(p + pos, len, &strict);
    pos += len;
    int32_t score;
    memcpy(&score, p + pos, 4);
    pos += 4;
    [out addObject:@{@"name" : name, @"score" : @(score)}];
  }
  return out;
}

// Blocking (runs on a background queue): own socket, one retry, nil when nothing valid arrives.
NSArray<NSDictionary*>* query_players(const std::string& a) {
  size_t colon = a.rfind(':');
  int port = colon == std::string::npos ? 0 : atoi(a.c_str() + colon + 1);
  if (port < 1 || port > 65535) return nil;
  addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(a.substr(0, colon).c_str(), nullptr, &hints, &res) != 0 || !res) return nil;
  sockaddr_in sa = *(sockaddr_in*)res->ai_addr;
  freeaddrinfo(res);
  sa.sin_port = htons(port);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return nil;
  uint8_t pkt[16], buf[2048];
  size_t pn = build_packet(sa, 'c', pkt);
  NSArray* result = nil;
  for (int attempt = 0; attempt < 2 && !result; attempt++) {
    sendto(fd, pkt, pn, 0, (const sockaddr*)&sa, sizeof sa);
    double end = now_s() + 1.5;
    for (double left; (left = end - now_s()) > 0 && !result;) {
      pollfd pfd = {fd, POLLIN, 0};
      if (poll(&pfd, 1, int(left * 1000) + 1) <= 0) break;
      sockaddr_in from;
      socklen_t len = sizeof from;
      ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (sockaddr*)&from, &len);
      if (n < 11 || key_of(from) != key_of(sa) || memcmp(buf, pkt, 11) != 0) continue;
      result = parse_players(buf + 11, size_t(n) - 11);
    }
  }
  close(fd);
  return result;
}
}  // namespace

@implementation SaifQuerier {
  void (^_handler)(NSString*, SaifQueryResult*);
  dispatch_queue_t _q;
  int _fd;
  dispatch_source_t _readSource, _timer;
  bool _timerRunning;
  uint64_t _generation;   // bumped by every request(): hostname lookups that finish late for an old request are not queued
  std::unordered_map<std::string, sockaddr_in> _resolved;   // address as given -> resolved target
  std::vector<Pending> _pending;
  std::unordered_map<std::string, Flight> _flight;
}

- (instancetype)initWithHandler:(void (^)(NSString*, SaifQueryResult*))handler {
  if (!(self = [super init])) return nil;
  _handler = [handler copy];
  _q = dispatch_queue_create("saif.server-query", DISPATCH_QUEUE_SERIAL);
  _fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (_fd >= 0) {
    fcntl(_fd, F_SETFL, fcntl(_fd, F_GETFL) | O_NONBLOCK);
    _readSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, _fd, 0, _q);
    dispatch_source_set_event_handler(_readSource, ^{ [self readable]; });
    dispatch_resume(_readSource);
  }
  _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _q);   // created suspended, runs only while there is work
  dispatch_source_set_timer(_timer, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), 100 * NSEC_PER_MSEC, 30 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(_timer, ^{ [self tick]; });
  return self;
}

+ (void)fetchPlayers:(NSString*)address completion:(void (^)(NSArray<NSDictionary*>*))completion {
  std::string a = address.UTF8String;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    NSArray* r = query_players(a);
    dispatch_async(dispatch_get_main_queue(), ^{ completion(r); });
  });
}

- (void)request:(NSArray<NSString*>*)addresses {
  NSArray* list = [addresses copy];
  dispatch_async(_q, ^{
    uint64_t gen = ++_generation;
    _pending.clear();
    for (NSString* address in list) [self enqueue:address generation:gen];
    [self pump];
  });
}

- (void)deliver:(const std::vector<std::string>&)addresses result:(SaifQueryResult*)r {
  for (const std::string& a : addresses) {
    NSString* address = @(a.c_str());
    dispatch_async(dispatch_get_main_queue(), ^{ _handler(address, r); });
  }
}

- (void)enqueue:(NSString*)address generation:(uint64_t)gen {
  std::string a = address.UTF8String;
  auto known = _resolved.find(a);
  if (known != _resolved.end()) {
    [self add:a target:known->second];
    return;
  }
  size_t colon = a.rfind(':');
  int port = colon == std::string::npos ? 0 : atoi(a.c_str() + colon + 1);
  if (port < 1 || port > 65535) {
    [self deliver:{a} result:nil];
    return;
  }
  std::string host = a.substr(0, colon);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    sockaddr_in sa = {};
    bool ok = getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res && res->ai_family == AF_INET;
    if (ok) {
      sa = *(sockaddr_in*)res->ai_addr;
      sa.sin_port = htons(port);
    }
    if (res) freeaddrinfo(res);
    dispatch_async(_q, ^{
      if (ok) _resolved[a] = sa;
      if (gen != _generation) return;   // superseded while resolving
      if (ok) {
        [self add:a target:sa];
        [self pump];
      } else [self deliver:{a} result:nil];
    });
  });
}

- (void)add:(const std::string&)address target:(const sockaddr_in&)sa {
  std::string key = key_of(sa);
  auto inflight = _flight.find(key);
  if (inflight != _flight.end()) {   // already being asked: share the answer
    auto& v = inflight->second.addresses;
    if (std::find(v.begin(), v.end(), address) == v.end()) v.push_back(address);
    return;
  }
  for (Pending& p : _pending) {
    if (p.t.key != key) continue;
    if (std::find(p.addresses.begin(), p.addresses.end(), address) == p.addresses.end()) p.addresses.push_back(address);
    return;
  }
  _pending.push_back({{key, sa}, {address}});
}

- (void)send:(Flight&)f {
  uint8_t buf[16];
  for (char op : {'p', 'i'}) {   // ping first so its timestamp is as fresh as possible
    size_t n = build_packet(f.t.sa, op, buf);
    sendto(_fd, buf, n, 0, (const sockaddr*)&f.t.sa, sizeof f.t.sa);   // a failed send just ends in a timeout
  }
  f.sentAt = now_s();
  f.deadline = f.sentAt + (f.attempt == 0 ? kFirstTimeout : kRetryTimeout);
}

- (void)pump {
  while (_flight.size() < kMaxInFlight && !_pending.empty() && _fd >= 0) {
    Pending p = std::move(_pending.front());
    _pending.erase(_pending.begin());
    Flight f;
    f.t = p.t;
    f.addresses = std::move(p.addresses);
    [self send:f];
    _flight[f.t.key] = std::move(f);
  }
  if (_fd < 0) {   // no socket: nothing can be asked
    for (Pending& p : _pending) [self deliver:p.addresses result:nil];
    _pending.clear();
  }
  if ((!_flight.empty() || !_pending.empty()) && !_timerRunning) {
    _timerRunning = true;
    dispatch_resume(_timer);
  }
}

- (void)finish:(const std::string&)key {
  auto it = _flight.find(key);
  if (it == _flight.end()) return;
  Flight f = std::move(it->second);
  _flight.erase(it);
  f.info.ping = f.pongRtt > 0 ? f.pongRtt : MAX(1, f.infoRtt);   // the info round trip stands in for servers that ignore pings
  [self deliver:f.addresses result:f.info];
}

- (void)tick {
  double now = now_s();
  std::vector<std::string> done, failed;
  for (auto& kv : _flight) {
    Flight& f = kv.second;
    if (f.gotInfo) {
      if (now >= f.infoAt + kPongGrace) done.push_back(kv.first);
    } else if (now >= f.deadline) {
      if (f.attempt == 0) {
        f.attempt = 1;
        [self send:f];
      } else failed.push_back(kv.first);
    }
  }
  for (const std::string& k : done) [self finish:k];
  for (const std::string& k : failed) {
    auto it = _flight.find(k);
    [self deliver:it->second.addresses result:nil];
    _flight.erase(it);
  }
  [self pump];
  if (_flight.empty() && _pending.empty() && _timerRunning) {
    _timerRunning = false;
    dispatch_suspend(_timer);
  }
}

- (void)readable {
  uint8_t buf[1500];
  for (;;) {
    sockaddr_in from;
    socklen_t len = sizeof from;
    ssize_t n = recvfrom(_fd, buf, sizeof buf, 0, (sockaddr*)&from, &len);
    if (n < 0) break;
    [self handle:buf length:size_t(n) from:from];
  }
}

- (void)handle:(const uint8_t*)buf length:(size_t)n from:(const sockaddr_in&)from {
  auto it = _flight.find(key_of(from));
  if (it == _flight.end() || n < 11) return;   // not something we asked
  Flight& f = it->second;
  uint8_t expect[16];
  build_packet(f.t.sa, 'i', expect);
  if (memcmp(buf, expect, 10) != 0) return;    // header must echo what we sent
  double now = now_s();
  if (buf[10] == 'p' && n >= 15) {
    uint32_t sent;
    memcpy(&sent, buf + 11, 4);
    uint32_t rtt = now_us() - sent;   // wraps correctly
    if (rtt < 10000000) f.pongRtt = MAX(1, int((rtt + 500) / 1000));
    if (f.gotInfo) [self finish:it->first];
  } else if (buf[10] == 'i' && !f.gotInfo) {
    SaifQueryResult* r = parse_info(buf + 11, n - 11);
    if (!r) return;
    f.info = r;
    f.gotInfo = true;
    f.infoAt = now;
    f.infoRtt = int((now - f.sentAt) * 1000 + 0.5);
    if (f.pongRtt > 0) [self finish:it->first];
  }
}

@end
