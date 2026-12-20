// Host side of the BASS URL streams SA-MP uses (/audiostream, server radio): AVPlayer does the network and decoding.
#import <AVFoundation/AVFoundation.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include "bass_stream.h"

namespace gta {
namespace {
struct Stream {
  AVPlayer* player;
  bool is3d = false, loop = false, wantPlay = false;
  float vol = 1;
  float minDist = 1, maxDist = 1e9f, pos[3] = {0, 0, 0};
};
std::mutex mu;
std::map<uint32_t, Stream> streams;
uint32_t nextHandle = 0x5a5a0001;
float listener[3] = {0, 0, 0};

void applyVolume(Stream& s) {
  float v = 1;
  if (s.is3d) {
    float dx = s.pos[0] - listener[0], dy = s.pos[1] - listener[1], dz = s.pos[2] - listener[2];
    float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d >= s.maxDist) v = 0;
    else if (d > s.minDist) v = 1 - (d - s.minDist) / std::max(s.maxDist - s.minDist, 0.001f);
  }
  s.player.volume = v * s.vol;
}
}  // namespace

// BASS follows .pls / .m3u playlists by itself; AVPlayer does not, so those are fetched and the first entry is played (playlists may point at playlists).
static bool isPlaylistURL(NSURL* u) {
  NSString* e = u.path.pathExtension.lowercaseString;
  return [e isEqualToString:@"pls"] || [e isEqualToString:@"m3u"];
}
static NSURL* firstPlaylistEntry(NSString* body, NSURL* base) {
  for (NSString* raw in [body componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
    NSString* line = [raw stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    NSRange eq = [line rangeOfString:@"="];
    if ([line.lowercaseString hasPrefix:@"file"] && eq.location != NSNotFound) line = [[line substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    else if (!line.length || [line hasPrefix:@"#"] || [line hasPrefix:@"["] || eq.location != NSNotFound) continue;
    if (!line.length) continue;
    if (NSURL* u = [NSURL URLWithString:line relativeToURL:base]) return u.absoluteURL;
  }
  return nil;
}
static void startItem(uint32_t h, NSURL* u, int depth);
static void resolvePlaylist(uint32_t h, NSURL* u, int depth) {
  NSURLSessionConfiguration* cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  cfg.timeoutIntervalForRequest = 10; cfg.timeoutIntervalForResource = 10;   // also caps a "playlist" that is really an endless stream
  [[[NSURLSession sessionWithConfiguration:cfg] dataTaskWithURL:u completionHandler:^(NSData* data, NSURLResponse*, NSError* err) {
    NSString* body = data.length && data.length < 65536 ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding] : nil;
    NSURL* next = body ? firstPlaylistEntry(body, u) : nil;
    fprintf(stderr, "[bass] stream %x: playlist %s -> %s%s\n", h, u.absoluteString.UTF8String, next ? next.absoluteString.UTF8String : "(not a playlist, playing as is)", err ? " (fetch error)" : "");
    startItem(h, next ?: u, next ? depth + 1 : 99);
  }] resume];
}
static void startItem(uint32_t h, NSURL* u, int depth) {
  if (depth < 4 && isPlaylistURL(u)) { resolvePlaylist(h, u, depth); return; }
  AVPlayer* p = nil; bool play = false;
  { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); if (it == streams.end()) return; p = it->second.player; play = it->second.wantPlay; }
  [p replaceCurrentItemWithPlayerItem:[AVPlayerItem playerItemWithURL:u]];
  if (play) [p play];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
    AVPlayerItem* it = p.currentItem;
    fprintf(stderr, "[bass] stream %x: item status %ld rate %.1f vol %.2f error %s\n", h, (long)it.status, p.rate, p.volume,
            it.error ? it.error.localizedDescription.UTF8String : "none");
  });
}

uint32_t bassStreamCreate(const char* url) {
  @autoreleasepool {
    NSURL* u = [NSURL URLWithString:[NSString stringWithUTF8String:url]];
    if (!u) return 0;
    AVPlayer* p = [[AVPlayer alloc] init];
    uint32_t h;
    { std::lock_guard<std::mutex> l(mu); h = nextHandle++; streams[h].player = p; }
    fprintf(stderr, "[bass] stream %x: %s\n", h, url);
    startItem(h, u, 0);
    return h;
  }
}
uint32_t bassStreamCreateFile(const char* path) {
  @autoreleasepool {
    NSURL* u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    AVPlayerItem* item = u ? [AVPlayerItem playerItemWithURL:u] : nil;
    if (!item || ![[NSFileManager defaultManager] isReadableFileAtPath:u.path]) return 0;
    AVPlayer* p = [AVPlayer playerWithPlayerItem:item];
    std::lock_guard<std::mutex> l(mu);
    uint32_t h = nextHandle++;
    streams[h].player = p;
    // loop: restart when the item ends
    [[NSNotificationCenter defaultCenter] addObserverForName:AVPlayerItemDidPlayToEndTimeNotification object:item queue:nil usingBlock:^(NSNotification*) {
      std::lock_guard<std::mutex> l2(mu);
      auto it = streams.find(h);
      if (it != streams.end() && it->second.loop) { [it->second.player seekToTime:kCMTimeZero]; [it->second.player play]; }
    }];
    return h;
  }
}
void bassStreamPlay(uint32_t h) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); if (it != streams.end()) { it->second.wantPlay = true; applyVolume(it->second); [it->second.player play]; } }
void bassStreamStop(uint32_t h) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); if (it != streams.end()) { it->second.wantPlay = false; [it->second.player pause]; } }
void bassStreamFree(uint32_t h) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it == streams.end()) return;
  [it->second.player pause];
  [it->second.player replaceCurrentItemWithPlayerItem:nil];
  streams.erase(it);
}
void bassStreamSet3D(uint32_t h, const float* pos, float minD, float maxD, bool setAttrs) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it == streams.end()) return;
  Stream& s = it->second;
  s.is3d = true;
  if (pos) for (int i = 0; i < 3; i++) s.pos[i] = pos[i];
  if (setAttrs) { s.minDist = minD; s.maxDist = maxD; }
  applyVolume(s);
}
bool bassStreamValid(uint32_t h) { std::lock_guard<std::mutex> l(mu); return streams.count(h) != 0; }
int bassStreamState(uint32_t h) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it == streams.end()) return 0;
  AVPlayer* p = it->second.player;
  if (p.rate > 0) return 1;
  double d = CMTimeGetSeconds(p.currentItem.asset.duration), t = CMTimeGetSeconds(p.currentTime);
  return (std::isfinite(d) && d > 0 && t >= d - 0.01) || t <= 0 ? 0 : 3;   // stopped at the end or never started; otherwise paused
}
double bassStreamSeconds(uint32_t h) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it == streams.end()) return 0;
  double t = CMTimeGetSeconds(it->second.player.currentTime);
  return std::isfinite(t) ? t : 0;
}
double bassStreamDuration(uint32_t h) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it == streams.end()) return 0;
  double d = CMTimeGetSeconds(it->second.player.currentItem.asset.duration);
  return std::isfinite(d) ? d : 0;
}
void bassStreamSeek(uint32_t h, double seconds) {
  std::lock_guard<std::mutex> l(mu);
  auto it = streams.find(h);
  if (it != streams.end()) [it->second.player seekToTime:CMTimeMakeWithSeconds(seconds, 600) toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero];
}
void bassStreamSetVolume(uint32_t h, float v) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); if (it != streams.end()) { it->second.vol = v; applyVolume(it->second); } }
float bassStreamVolume(uint32_t h) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); return it == streams.end() ? 0 : it->second.vol; }
void bassStreamSetLoop(uint32_t h, bool loop) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); if (it != streams.end()) it->second.loop = loop; }
bool bassStreamLoop(uint32_t h) { std::lock_guard<std::mutex> l(mu); auto it = streams.find(h); return it != streams.end() && it->second.loop; }
void bassSetListener(const float* pos) {
  std::lock_guard<std::mutex> l(mu);
  for (int i = 0; i < 3; i++) listener[i] = pos[i];
  for (auto& [h, s] : streams) applyVolume(s);
}
}  // namespace gta
