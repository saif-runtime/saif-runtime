// Anonymous usage stats: app_start / app_close events to PostHog. No file paths, no game data, no account info;
// the only identifier is a random install UUID. Nothing here may block or break the game: all work is best-effort.
#include "analytics.h"

#import <Foundation/Foundation.h>
#include <sys/sysctl.h>
#include <atomic>
#include <chrono>
#include <cstdlib>

namespace gta {
namespace {
NSString* const kEndpoint = @"https://eu.i.posthog.com/capture/";
NSString* const kKey = @"phc_rmiHvXGQvrNZPEstzU6W32xj3qBUM4Q7MPzU7kGgZTLZ";

std::atomic<bool> g_on{false}, g_closed{false};
NSString* g_id = nil;
NSString* g_state_path = nil;
NSString* g_session = nil;      // random per-launch id
std::chrono::steady_clock::time_point g_start, g_game_start;
std::atomic<bool> g_game{false};
NSURLSession* g_net = nil;

NSString* sysctl_str(const char* name) {
  size_t n = 0;
  if (sysctlbyname(name, nullptr, &n, nullptr, 0) || !n) return @"";
  std::string s(n, 0);
  if (sysctlbyname(name, s.data(), &n, nullptr, 0)) return @"";
  return [NSString stringWithUTF8String:s.c_str()] ?: @"";
}

NSMutableDictionary* read_state() {
  NSMutableDictionary* d = [NSMutableDictionary dictionary];
  NSString* txt = [NSString stringWithContentsOfFile:g_state_path encoding:NSUTF8StringEncoding error:nil];
  for (NSString* line in [txt componentsSeparatedByString:@"\n"]) {
    NSRange r = [line rangeOfString:@"="];
    if (r.location != NSNotFound) d[[line substringToIndex:r.location]] = [line substringFromIndex:r.location + 1];
  }
  return d;
}

void write_state(NSDictionary* d) {
  NSMutableString* s = [NSMutableString string];
  for (NSString* k in d) [s appendFormat:@"%@=%@\n", k, d[k]];
  [s writeToFile:g_state_path atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

// Sends one event; `done` (optional) is signalled when the request finishes either way.
void post_event(NSString* event, NSDictionary* props, dispatch_semaphore_t done) {
  NSMutableDictionary* p = [NSMutableDictionary dictionaryWithDictionary:props];
  p[@"$process_person_profile"] = @NO;   // anonymous event, no person record
  p[@"$geoip_disable"] = @YES;
  p[@"$lib"] = @"saif-core";
  p[@"$session_id"] = g_session;
  p[@"app_version"] = @SAIF_VERSION;
  NSData* body = [NSJSONSerialization dataWithJSONObject:@{@"api_key": kKey, @"event": event, @"distinct_id": g_id, @"properties": p} options:0 error:nil];
  if (!body) { if (done) dispatch_semaphore_signal(done); return; }
  NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:kEndpoint]];
  req.HTTPMethod = @"POST";
  req.HTTPBody = body;
  [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
  [[g_net dataTaskWithRequest:req completionHandler:^(NSData*, NSURLResponse* resp, NSError* err) {
    if (getenv("SAIF_ANALYTICS_DEBUG")) fprintf(stderr, "[analytics] %s -> %ld %s\n", event.UTF8String, (long)((NSHTTPURLResponse*)resp).statusCode, err ? err.localizedDescription.UTF8String : "");
    if (done) dispatch_semaphore_signal(done);
  }] resume];
}

NSString* uuid() { return NSUUID.UUID.UUIDString; }
}  // namespace

void analytics_start(const std::string& support_dir) {
  @try {
    @autoreleasepool {
      if (getenv("SAIF_NO_ANALYTICS")) return;
      // Only the packaged app reports; dev runs of build/saif-core don't (SAIF_ANALYTICS_DEBUG forces it for testing).
      if (![NSBundle.mainBundle.bundlePath hasSuffix:@".app"] && !getenv("SAIF_ANALYTICS_DEBUG")) return;
      if (g_on.exchange(true)) return;
      NSString* dir = [NSString stringWithUTF8String:support_dir.c_str()];
      [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
      g_state_path = [dir stringByAppendingPathComponent:@"analytics.state"];
      NSMutableDictionary* st = read_state();
      g_id = st[@"id"];
      if (g_id.length != 36) g_id = uuid();
      g_session = uuid();
      g_start = std::chrono::steady_clock::now();

      NSURLSessionConfiguration* cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
      cfg.timeoutIntervalForRequest = 4;
      cfg.timeoutIntervalForResource = 6;
      cfg.waitsForConnectivity = NO;
      g_net = [NSURLSession sessionWithConfiguration:cfg];

      int launches = [st[@"launches"] intValue] + 1;
      NSMutableDictionary* props = [NSMutableDictionary dictionaryWithDictionary:@{
        @"os_version": NSProcessInfo.processInfo.operatingSystemVersionString ?: @"",
        @"chip": sysctl_str("machdep.cpu.brand_string"),
        @"model": sysctl_str("hw.model"),
        @"ram_gb": @((int)(NSProcessInfo.processInfo.physicalMemory >> 30)),
        @"locale_region": [NSLocale.currentLocale objectForKey:NSLocaleCountryCode] ?: @"",
        @"launch_count": @(launches),
      }];
      post_event(@"app_start", props, nil);

      write_state(@{@"id": g_id, @"launches": @(launches).stringValue});
    }
  } @catch (...) {}
}

void analytics_game_started() {
  if (!g_on) return;
  g_game_start = std::chrono::steady_clock::now();
  g_game = true;
}

void analytics_close(const char* reason, int exit_code) {
  @try {
    @autoreleasepool {
      if (!g_on || g_closed.exchange(true)) return;
      int minutes = (int)(std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count() / 60.0 + 0.5);
      auto now = std::chrono::steady_clock::now();
      int play = g_game ? (int)(std::chrono::duration<double>(now - g_game_start).count() / 60.0 + 0.5) : 0;
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      post_event(@"app_close", @{@"session_minutes": @(minutes), @"play_minutes": @(play), @"game_started": @((bool)g_game), @"exit_reason": @(reason ?: ""), @"exit_code": @(exit_code)}, done);
      long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC));
      if (getenv("SAIF_ANALYTICS_DEBUG")) fprintf(stderr, "[analytics] close wait %s\n", late ? "timed out" : "ok");   // bounded: never hold up quitting
    }
  } @catch (...) {}
}
}  // namespace gta
