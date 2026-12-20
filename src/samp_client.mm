#import "samp_client.h"

#import <CommonCrypto/CommonDigest.h>
#include <sys/stat.h>

#include <string>

NSNotificationName const SaifSampClientsDidChange = @"SaifSampClientsDidChange";

static NSString* const kSelectedKey = @"SampClientVersion";
static NSString* const kDefaultBaseURL = @"https://github.com/saif-runtime/saif-runtime/releases/download/samp-clients/";
static const int kSupportedSchema = 1;
static const uint64_t kMaxZipBytes = 300ull << 20;        // sanity limits on what a manifest may ask for
static const uint64_t kMaxExtractedBytes = 600ull << 20;
static const NSTimeInterval kManifestMaxAge = 600;
static NSString* const kMarker = @".saif-install.json";

// Versions that were played end to end; everything else is listed as Experimental.
static NSSet<NSString*>* tested_versions() { return [NSSet setWithObject:@"0.3.7-R5"]; }

// ---- helpers ----

static NSString* root_dir() {
  if (const char* e = getenv("SAIF_SAMP_ROOT")) return @(e);   // testing: an isolated client folder
  return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/saif/samp"];
}
static NSString* shared_dir() { return [root_dir() stringByAppendingPathComponent:@"shared"]; }
static NSString* version_dir(NSString* ident) { return [[root_dir() stringByAppendingPathComponent:@"versions"] stringByAppendingPathComponent:ident]; }
static NSString* tmp_dir() { return [root_dir() stringByAppendingPathComponent:@"tmp"]; }
static NSString* manifest_path() { return [root_dir() stringByAppendingPathComponent:@"manifest.json"]; }

// Names from the manifest become path components: allow nothing that could point elsewhere.
static BOOL safe_name(id v) {
  if (![v isKindOfClass:NSString.class]) return NO;
  return [[NSPredicate predicateWithFormat:@"SELF MATCHES %@", @"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"] evaluateWithObject:v] && ![v containsString:@".."];
}
static BOOL is_sha256(id v) { return [v isKindOfClass:NSString.class] && [[NSPredicate predicateWithFormat:@"SELF MATCHES %@", @"^[0-9a-f]{64}$"] evaluateWithObject:v]; }

static NSString* sha256_file(NSString* path) {
  FILE* f = fopen(path.fileSystemRepresentation, "rb");
  if (!f) return nil;
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  static const size_t kChunk = 1 << 20;
  void* buf = malloc(kChunk);
  size_t n;
  while ((n = fread(buf, 1, kChunk, f)) > 0) CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
  BOOL bad = ferror(f);
  free(buf);
  fclose(f);
  if (bad) return nil;
  unsigned char d[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(d, &ctx);
  NSMutableString* s = [NSMutableString stringWithCapacity:64];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [s appendFormat:@"%02x", d[i]];
  return s;
}

static BOOL is_regular_file(NSString* path, uint64_t* size) {
  struct stat st;
  if (lstat(path.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode)) return NO;
  if (size) *size = (uint64_t)st.st_size;
  return YES;
}

static NSDictionary* read_json(NSString* path) {
  NSData* d = [NSData dataWithContentsOfFile:path];
  id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  return [j isKindOfClass:NSDictionary.class] ? j : nil;
}

// Runs a system tool; returns its exit status (-1 when it could not be started) and, optionally, what it printed.
static int run_tool(NSString* path, NSArray<NSString*>* args, NSString** output) {
  NSTask* t = [NSTask new];
  t.executableURL = [NSURL fileURLWithPath:path];
  t.arguments = args;
  NSPipe* pipe = [NSPipe pipe];
  t.standardOutput = pipe;
  t.standardError = [NSFileHandle fileHandleWithNullDevice];
  if (![t launchAndReturnError:nil]) return -1;
  NSData* d = [pipe.fileHandleForReading readDataToEndOfFile];
  [t waitUntilExit];
  if (output) *output = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: @"";
  return t.terminationStatus;
}

static NSString* friendly_error(NSError* e) {
  switch (e.code) {
    case NSURLErrorNotConnectedToInternet: return @"No internet connection.";
    case NSURLErrorTimedOut: return @"The download server did not answer in time.";
    case NSURLErrorCannotFindHost:
    case NSURLErrorCannotConnectToHost:
    case NSURLErrorNetworkConnectionLost: return @"Could not reach the download server.";
    default: return e.localizedDescription ?: @"The download failed.";
  }
}

static NSString* size_text(uint64_t bytes) { return [NSByteCountFormatter stringFromByteCount:(long long)bytes countStyle:NSByteCountFormatterCountStyleFile]; }

// ---- manifest entries ----

@interface SaifSampEntry : NSObject
@property(copy) NSString* ident;
@property(copy) NSString* file;
@property uint64_t size;
@property(copy) NSString* sha256;
@end
@implementation SaifSampEntry
@end

static SaifSampEntry* parse_entry(id raw, NSString* ident, BOOL needsId) {
  if (![raw isKindOfClass:NSDictionary.class]) return nil;
  NSDictionary* d = raw;
  NSString* file = d[@"file"];
  if (!safe_name(file) || ![file hasSuffix:@".zip"] || !is_sha256(d[@"sha256"])) return nil;
  if (needsId) {
    if (!safe_name(d[@"id"])) return nil;
    ident = d[@"id"];
  }
  if (![d[@"size"] isKindOfClass:NSNumber.class]) return nil;
  unsigned long long size = [d[@"size"] unsignedLongLongValue];
  if (size == 0 || size > kMaxZipBytes) return nil;
  SaifSampEntry* e = [SaifSampEntry new];
  e.ident = ident;
  e.file = file;
  e.size = size;
  e.sha256 = d[@"sha256"];
  return e;
}

// ---- unpacking (background queue) ----

// Unpacks `zip` into a staging folder, validates it and moves it into place as `dest`. Returns an error message, or nil.
static NSString* install_zip(NSString* zip, SaifSampEntry* entry, BOOL shared, NSString* dest) {
  NSFileManager* fm = NSFileManager.defaultManager;
  NSString* stage = [tmp_dir() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  NSString* out = [stage stringByAppendingPathComponent:@"out"];
  NSString* result = nil;
  do {
    if (![fm createDirectoryAtPath:stage withIntermediateDirectories:YES attributes:nil error:nil]) { result = @"Could not create a temporary folder."; break; }
    // Entry names first: nothing absolute, nothing that climbs out, and a version archive holds exactly samp.dll.
    NSString* listing = nil;
    if (run_tool(@"/usr/bin/unzip", @[ @"-Z1", zip ], &listing) != 0) { result = @"The downloaded archive is damaged."; break; }
    NSMutableArray<NSString*>* names = [NSMutableArray array];
    for (NSString* line in [listing componentsSeparatedByString:@"\n"]) if (line.length) [names addObject:line];
    if (!names.count || names.count > 500) { result = @"The downloaded archive has an unexpected layout."; break; }
    BOOL badName = NO;
    for (NSString* n in names) {
      if ([n hasPrefix:@"/"] || [n containsString:@"\\"] || [n.pathComponents containsObject:@".."]) badName = YES;
    }
    if (badName || (!shared && !([names count] == 1 && [names[0] isEqual:@"samp.dll"]))) { result = @"The downloaded archive has an unexpected layout."; break; }
    if (run_tool(@"/usr/bin/ditto", @[ @"-x", @"-k", zip, out ], nil) != 0) { result = @"Could not unpack the download (is the disk full?)."; break; }

    // Only plain files and folders, bounded in size.
    uint64_t total = 0;
    NSMutableDictionary<NSString*, NSNumber*>* files = [NSMutableDictionary dictionary];
    for (NSString* rel in [fm enumeratorAtPath:out]) {
      NSString* full = [out stringByAppendingPathComponent:rel];
      struct stat st;
      if (lstat(full.fileSystemRepresentation, &st) != 0) { result = @"Could not read the unpacked files."; break; }
      if (S_ISDIR(st.st_mode)) continue;
      if (!S_ISREG(st.st_mode)) { result = @"The downloaded archive contains unexpected items."; break; }
      total += (uint64_t)st.st_size;
      files[rel] = @((unsigned long long)st.st_size);
    }
    if (result) break;
    if (total > kMaxExtractedBytes) { result = @"The downloaded archive is larger than expected."; break; }

    NSMutableDictionary* marker = [NSMutableDictionary dictionaryWithObject:entry.sha256 forKey:@"zip_sha256"];
    if (shared) {
      for (NSString* req in @[ @"samp.saa", @"SAMP/SAMP.img", @"SAMP/SAMP.ide" ])
        if (!files[req]) { result = [NSString stringWithFormat:@"The shared files are incomplete (%@ is missing).", req]; break; }
      if (result) break;
      marker[@"files"] = files;
    } else {
      NSString* dll = [out stringByAppendingPathComponent:@"samp.dll"];
      NSData* head = [[NSFileHandle fileHandleForReadingAtPath:dll] readDataOfLength:2];
      if (files[@"samp.dll"].unsignedLongLongValue < 4096 || head.length != 2 || memcmp(head.bytes, "MZ", 2) != 0) { result = @"samp.dll in the download is not a valid DLL."; break; }
      marker[@"dll_sha256"] = sha256_file(dll) ?: @"";
      marker[@"dll_size"] = files[@"samp.dll"];
    }
    NSData* json = [NSJSONSerialization dataWithJSONObject:marker options:NSJSONWritingSortedKeys error:nil];
    if (![json writeToFile:[out stringByAppendingPathComponent:kMarker] options:NSDataWritingAtomic error:nil]) { result = @"Could not write to the Saif folder."; break; }

    // Swap into place; the old copy stays until the new one is in.
    if (![fm createDirectoryAtPath:dest.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil]) { result = @"Could not create the Saif folder."; break; }
    NSString* old = [stage stringByAppendingPathComponent:@"old"];
    BOOL hadOld = [fm fileExistsAtPath:dest] && [fm moveItemAtPath:dest toPath:old error:nil];
    if (![fm moveItemAtPath:out toPath:dest error:nil]) {
      if (hadOld) [fm moveItemAtPath:old toPath:dest error:nil];
      result = @"Could not install the files.";
      break;
    }
  } while (0);
  [fm removeItemAtPath:stage error:nil];
  return result;
}

// ---- the manager ----

@interface SaifSampClients () <NSURLSessionDownloadDelegate>
@end

@implementation SaifSampClients {
  NSArray<SaifSampEntry*>* _entries;   // manifest order
  SaifSampEntry* _sharedEntry;
  NSString* _manifestLatest;
  NSDate* _manifestFetched;
  BOOL _loading;
  NSString* _selected;
  // running install
  BOOL _busy;
  NSString* _busyId;
  NSString* _pendingSelect;
  NSArray<NSDictionary*>* _steps;   // @{entry, shared}
  uint64_t _doneBytes, _totalBytes;
  double _progress;
  int _lastPercent;
  NSURLSession* _session;
  NSURLSessionDownloadTask* _task;
  NSString* _stepZip;
  NSString* _stepFailure;
  BOOL _stepDownloaded;
  NSString* _installError;
  NSString* _manifestError;
}

+ (instancetype)shared {
  static SaifSampClients* s;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ s = [SaifSampClients new]; });
  return s;
}

- (instancetype)init {
  if ((self = [super init])) {
    NSString* sel = [NSUserDefaults.standardUserDefaults stringForKey:kSelectedKey];
    _selected = safe_name(sel) ? sel : nil;
    [self loadCachedManifest];
  }
  return self;
}

- (void)changed {
  [NSNotificationCenter.defaultCenter postNotificationName:SaifSampClientsDidChange object:self];
}

- (NSString*)selectedId { return _selected; }
- (NSString*)latestId { return _manifestLatest; }
- (BOOL)busy { return _busy; }
- (NSString*)busyId { return _busyId; }
- (double)progress { return _progress; }
- (NSString*)installError { return _installError; }
- (NSString*)manifestError { return _manifestError; }
- (BOOL)loadingManifest { return _loading; }
- (BOOL)isTested:(NSString*)ident { return [tested_versions() containsObject:ident]; }

// ---- manifest ----

- (BOOL)applyManifest:(NSData*)data error:(NSString**)error {
  id j = data.length && data.length <= 262144 ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![j isKindOfClass:NSDictionary.class]) { *error = @"The version list is not valid."; return NO; }
  NSDictionary* m = j;
  if (![m[@"schema"] isKindOfClass:NSNumber.class] || [m[@"schema"] intValue] > kSupportedSchema) { *error = @"The version list needs a newer Saif."; return NO; }
  SaifSampEntry* shared = parse_entry(m[@"shared"], @"shared", NO);
  if (!shared || ![m[@"versions"] isKindOfClass:NSArray.class]) { *error = @"The version list is not valid."; return NO; }
  NSMutableArray* list = [NSMutableArray array];
  NSMutableSet* seen = [NSMutableSet set];
  for (id raw in m[@"versions"]) {
    SaifSampEntry* e = parse_entry(raw, nil, YES);
    if (!e || [seen containsObject:e.ident]) { *error = @"The version list is not valid."; return NO; }
    [seen addObject:e.ident];
    [list addObject:e];
  }
  if (!list.count) { *error = @"The version list is empty."; return NO; }
  NSString* latest = [m[@"latest"] isKindOfClass:NSString.class] && [seen containsObject:m[@"latest"]] ? m[@"latest"] : ((SaifSampEntry*)list.lastObject).ident;
  _entries = list;
  _sharedEntry = shared;
  _manifestLatest = latest;
  return YES;
}

- (void)loadCachedManifest {
  NSString* err = nil;
  NSData* d = [NSData dataWithContentsOfFile:manifest_path()];
  if (d) [self applyManifest:d error:&err];
}

- (SaifSampEntry*)entryFor:(NSString*)ident {
  for (SaifSampEntry* e in _entries) if ([e.ident isEqual:ident]) return e;
  return nil;
}

- (NSURL*)manifestURL {
  NSString* base = kDefaultBaseURL;
  if (const char* e = getenv("SAIF_SAMP_CLIENTS_URL")) base = @(e);   // testing: a local server
  if (![base hasSuffix:@"/"]) base = [base stringByAppendingString:@"/"];
  NSURL* u = [NSURL URLWithString:base];
  BOOL local = [u.host isEqual:@"localhost"] || [u.host isEqual:@"127.0.0.1"];
  if (!u || !([u.scheme isEqual:@"https"] || ([u.scheme isEqual:@"http"] && local))) return [NSURL URLWithString:kDefaultBaseURL];
  return u;
}

- (void)fetchManifestThen:(void (^)(void))done {
  _loading = YES;
  _manifestError = nil;
  [self changed];
  NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:[[self manifestURL] URLByAppendingPathComponent:@"manifest.json"] cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:15];
  NSURLSession* s = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
  [[s dataTaskWithRequest:req completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
    dispatch_async(dispatch_get_main_queue(), ^{
      self->_loading = NO;
      NSString* failure = nil;
      NSInteger code = [resp isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse*)resp).statusCode : 0;
      if (err) failure = friendly_error(err);
      else if (code != 200) failure = [NSString stringWithFormat:@"The download server answered %ld.", (long)code];
      else if ([self applyManifest:data error:&failure]) {
        failure = nil;
        self->_manifestFetched = NSDate.date;
        [NSFileManager.defaultManager createDirectoryAtPath:root_dir() withIntermediateDirectories:YES attributes:nil error:nil];
        [data writeToFile:manifest_path() options:NSDataWritingAtomic error:nil];
      }
      self->_manifestError = failure;
      [self changed];
      done();
    });
  }] resume];
  [s finishTasksAndInvalidate];
}

// ---- what is installed ----

- (BOOL)versionIntact:(NSString*)ident deep:(BOOL)deep {
  if (!safe_name(ident)) return NO;
  NSString* dir = version_dir(ident);
  NSDictionary* m = read_json([dir stringByAppendingPathComponent:kMarker]);
  uint64_t size = 0;
  if (!m || !is_regular_file([dir stringByAppendingPathComponent:@"samp.dll"], &size) || size == 0) return NO;
  if (![m[@"dll_size"] isKindOfClass:NSNumber.class] || [m[@"dll_size"] unsignedLongLongValue] != size) return NO;
  if (deep && ![sha256_file([dir stringByAppendingPathComponent:@"samp.dll"]) isEqual:m[@"dll_sha256"]]) return NO;
  return YES;
}

- (BOOL)sharedIntact {
  NSDictionary* m = read_json([shared_dir() stringByAppendingPathComponent:kMarker]);
  NSDictionary* files = [m[@"files"] isKindOfClass:NSDictionary.class] ? m[@"files"] : nil;
  if (!files.count) return NO;
  for (NSString* rel in files) {
    if (![rel isKindOfClass:NSString.class] || [rel hasPrefix:@"/"] || [rel.pathComponents containsObject:@".."]) return NO;
    uint64_t size = 0;
    if (!is_regular_file([shared_dir() stringByAppendingPathComponent:rel], &size) || size != [files[rel] unsignedLongLongValue]) return NO;
  }
  return files[@"samp.saa"] && files[@"SAMP/SAMP.img"];
}

- (BOOL)isInstalled:(NSString*)ident { return [self versionIntact:ident deep:NO] && [self sharedIntact]; }

// Installed, but the manifest now lists a different archive.
- (BOOL)versionStale:(NSString*)ident {
  SaifSampEntry* e = [self entryFor:ident];
  return e && ![e.sha256 isEqual:read_json([version_dir(ident) stringByAppendingPathComponent:kMarker])[@"zip_sha256"]];
}
- (BOOL)sharedStale {
  return _sharedEntry && ![_sharedEntry.sha256 isEqual:read_json([shared_dir() stringByAppendingPathComponent:kMarker])[@"zip_sha256"]];
}

- (NSArray<NSString*>*)listedIds {
  NSMutableArray* ids = [NSMutableArray array];
  for (SaifSampEntry* e in _entries) [ids addObject:e.ident];
  NSArray* dirs = [NSFileManager.defaultManager contentsOfDirectoryAtPath:[root_dir() stringByAppendingPathComponent:@"versions"] error:nil];
  for (NSString* d in [dirs sortedArrayUsingSelector:@selector(compare:)].reverseObjectEnumerator)
    if (![ids containsObject:d] && [self versionIntact:d deep:NO]) [ids addObject:d];
  return ids;
}

- (uint64_t)downloadSizeFor:(NSString*)ident {
  if ([self isInstalled:ident]) return 0;
  SaifSampEntry* e = [self entryFor:ident];
  if (!e) return 0;
  return ([self versionIntact:ident deep:NO] ? 0 : e.size) + ([self sharedIntact] ? 0 : _sharedEntry.size);
}

// ---- choosing ----

- (void)select:(NSString*)ident {
  _selected = ident;
  [NSUserDefaults.standardUserDefaults setObject:ident forKey:kSelectedKey];
  [self changed];
}

- (void)choose:(NSString*)ident {
  if (_busy || !safe_name(ident)) return;
  if ([self isInstalled:ident]) { [self select:ident]; return; }
  [self installVersion:ident thenSelect:YES];
}

- (void)refreshAndEnsureSelected {
  if (_busy || _loading) return;
  BOOL fresh = _manifestFetched && !_manifestError && -[_manifestFetched timeIntervalSinceNow] < kManifestMaxAge;
  if (fresh) { [self ensureSelected]; return; }
  [self fetchManifestThen:^{ [self ensureSelected]; }];
}

- (void)retry {
  if (_busy || _loading) return;
  [self fetchManifestThen:^{ [self ensureSelected]; }];
}

// The selected version (the latest one the first time, or when the selection is gone) must be installed and current.
- (void)ensureSelected {
  if (_busy) return;
  NSString* target = _selected;
  if (target && !([self entryFor:target] || [self versionIntact:target deep:NO])) target = nil;   // withdrawn from the list and not on disk
  if (!target) target = _manifestLatest;
  if (!target) return;   // never reached the server and nothing installed
  BOOL gameRunning = self.isGameRunning && self.isGameRunning();
  BOOL missing = ![self versionIntact:target deep:YES] || ![self sharedIntact];   // deep: a modified samp.dll is replaced too
  BOOL stale = [self entryFor:target] && ([self versionStale:target] || [self sharedStale]);
  if (missing || (stale && !gameRunning)) [self installVersion:target thenSelect:YES];
  else if (![target isEqual:_selected]) [self select:target];
}

// ---- installing ----

- (void)installVersion:(NSString*)ident thenSelect:(BOOL)sel {
  SaifSampEntry* e = [self entryFor:ident];
  if (!e) {
    _installError = @"This version is not in the version list. Check your internet connection and try again.";
    [self changed];
    return;
  }
  BOOL gameRunning = self.isGameRunning && self.isGameRunning();
  NSMutableArray* steps = [NSMutableArray array];
  BOOL sharedMissing = ![self sharedIntact];
  if (sharedMissing || ([self sharedStale] && !gameRunning)) [steps addObject:@{@"entry" : _sharedEntry, @"shared" : @YES}];
  if (![self versionIntact:ident deep:YES] || [self versionStale:ident]) [steps addObject:@{@"entry" : e, @"shared" : @NO}];
  if (!steps.count) { if (sel) [self select:ident]; return; }
  uint64_t total = 0;
  for (NSDictionary* s in steps) total += ((SaifSampEntry*)s[@"entry"]).size;

  // Disk space (archive + unpacked copy + headroom).
  NSFileManager* fm = NSFileManager.defaultManager;
  NSError* dirErr = nil;
  if (![fm createDirectoryAtPath:root_dir() withIntermediateDirectories:YES attributes:nil error:&dirErr]) {
    _installError = @"Could not create the Saif folder.";
    [self changed];
    return;
  }
  [fm removeItemAtPath:tmp_dir() error:nil];   // leftovers of an interrupted install
  [fm createDirectoryAtPath:tmp_dir() withIntermediateDirectories:YES attributes:nil error:nil];
  NSNumber* avail = [[[NSURL fileURLWithPath:root_dir()] resourceValuesForKeys:@[ NSURLVolumeAvailableCapacityForImportantUsageKey ] error:nil] objectForKey:NSURLVolumeAvailableCapacityForImportantUsageKey];
  if (avail && avail.unsignedLongLongValue < total * 3 + (64ull << 20)) {
    _installError = [NSString stringWithFormat:@"Not enough free disk space (%@ needed).", size_text(total * 3 + (64ull << 20))];
    [self changed];
    return;
  }

  _busy = YES;
  _busyId = ident;
  _pendingSelect = sel ? ident : nil;
  _steps = steps;
  _doneBytes = 0;
  _totalBytes = total;
  _progress = 0;
  _lastPercent = -1;
  _installError = nil;
  [self changed];
  [self runStep:0];
}

- (void)runStep:(NSUInteger)i {
  if (i >= _steps.count) { [self finishInstall:nil]; return; }
  SaifSampEntry* e = _steps[i][@"entry"];
  NSURL* url = [[self manifestURL] URLByAppendingPathComponent:e.file];
  NSURLSessionConfiguration* cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  cfg.timeoutIntervalForRequest = 30;
  _session = [NSURLSession sessionWithConfiguration:cfg delegate:self delegateQueue:NSOperationQueue.mainQueue];
  _stepZip = [tmp_dir() stringByAppendingPathComponent:[NSString stringWithFormat:@"step%lu.zip", (unsigned long)i]];
  _stepFailure = nil;
  _stepDownloaded = NO;
  _task = [_session downloadTaskWithURL:url];
  [_task resume];
}

- (NSUInteger)currentStep {
  for (NSUInteger i = 0; i < _steps.count; i++) if ([_stepZip hasSuffix:[NSString stringWithFormat:@"step%lu.zip", (unsigned long)i]]) return i;
  return 0;
}

- (void)URLSession:(NSURLSession*)s downloadTask:(NSURLSessionDownloadTask*)t didWriteData:(int64_t)n totalBytesWritten:(int64_t)w totalBytesExpectedToWrite:(int64_t)e {
  if (t != _task) return;
  SaifSampEntry* entry = _steps[[self currentStep]][@"entry"];
  if ((uint64_t)w > entry.size + 4096) { _stepFailure = @"The download is larger than expected."; [t cancel]; return; }
  _progress = _totalBytes ? MIN(1.0, double(_doneBytes + (uint64_t)w) / double(_totalBytes)) : 0;
  int pct = int(_progress * 100);
  if (pct != _lastPercent) { _lastPercent = pct; [self changed]; }
}

- (void)URLSession:(NSURLSession*)s downloadTask:(NSURLSessionDownloadTask*)t didFinishDownloadingToURL:(NSURL*)location {
  if (t != _task) return;
  NSInteger code = [t.response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse*)t.response).statusCode : 0;
  if (code != 200) { _stepFailure = [NSString stringWithFormat:@"The download server answered %ld.", (long)code]; return; }
  NSFileManager* fm = NSFileManager.defaultManager;   // the system deletes `location` when this returns
  [fm removeItemAtPath:_stepZip error:nil];
  if (![fm moveItemAtURL:location toURL:[NSURL fileURLWithPath:_stepZip] error:nil]) { _stepFailure = @"Could not store the download."; return; }
  _stepDownloaded = YES;
}

- (void)URLSession:(NSURLSession*)s task:(NSURLSessionTask*)t didCompleteWithError:(NSError*)error {
  if (t != _task) return;
  _task = nil;
  [s finishTasksAndInvalidate];
  if (_stepFailure) { [self finishInstall:_stepFailure]; return; }
  if (error) { [self finishInstall:friendly_error(error)]; return; }
  if (!_stepDownloaded) { [self finishInstall:@"The download failed."]; return; }
  NSUInteger i = [self currentStep];
  NSDictionary* step = _steps[i];
  SaifSampEntry* entry = step[@"entry"];
  BOOL shared = [step[@"shared"] boolValue];
  NSString* zip = _stepZip;
  NSString* dest = shared ? shared_dir() : version_dir(_busyId);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSString* failure = nil;
    uint64_t size = 0;
    if (!is_regular_file(zip, &size) || size != entry.size) failure = @"The download has the wrong size.";
    else if (![sha256_file(zip) isEqual:entry.sha256]) failure = @"The download does not match the version list (checksum mismatch).";
    else failure = install_zip(zip, entry, shared, dest);
    dispatch_async(dispatch_get_main_queue(), ^{
      if (failure) { [self finishInstall:failure]; return; }
      self->_doneBytes += entry.size;
      [self runStep:i + 1];
    });
  });
}

- (void)finishInstall:(NSString*)failure {
  NSString* ident = _busyId;
  BOOL sel = _pendingSelect != nil;
  _busy = NO;
  _busyId = nil;
  _pendingSelect = nil;
  _steps = nil;
  _task = nil;
  [_session invalidateAndCancel];
  _session = nil;
  [NSFileManager.defaultManager removeItemAtPath:tmp_dir() error:nil];
  if (failure) {
    _installError = [NSString stringWithFormat:@"Could not install SA-MP %@: %@", ident, failure];
    [self changed];
    return;
  }
  _progress = 1;
  if (sel) [self select:ident];
  else [self changed];
}

// ---- footer + launch ----

- (NSString*)footerText {
  if (_busy) return [NSString stringWithFormat:@"Downloading SA-MP %@… %d%%", _busyId, int(_progress * 100)];
  if (_selected) {
    if ([self isInstalled:_selected]) return [NSString stringWithFormat:@"Selected: SA-MP %@", _selected];
    return [NSString stringWithFormat:@"SA-MP %@ is not installed", _selected];
  }
  if (_loading) return @"Checking SA-MP versions…";
  if (_installError || _manifestError) return @"SA-MP client unavailable";
  return @"No SA-MP client selected";
}

- (BOOL)prepareLaunch:(NSString**)dir shared:(NSString**)shared error:(NSString**)error {
  if (_busy) {
    *error = [NSString stringWithFormat:@"SA-MP %@ is still downloading (%d%%). Try again when it has finished.", _busyId, int(_progress * 100)];
    return NO;
  }
  if (!_selected || ![self versionIntact:_selected deep:YES] || ![self sharedIntact]) {
    *error = @"The SA-MP client files are missing or damaged. Saif is downloading them again; open the settings (gear icon) to follow the progress.";
    dispatch_async(dispatch_get_main_queue(), ^{ [self retry]; });   // heals a deleted or damaged install
    return NO;
  }
  *dir = version_dir(_selected);
  *shared = shared_dir();
  return YES;
}

// Development runs (no launcher): always the latest version, downloaded when it is not there. Spins the run loop, so main thread only;
// the selection the launcher saved is left alone.
- (BOOL)prepareLatestSynchronously:(NSString**)dir shared:(NSString**)shared error:(NSString**)error {
  auto wait = ^{ while (self->_busy || self->_loading) [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.1]]; };
  _installError = nil;
  [self fetchManifestThen:^{}];
  wait();
  NSString* latest = _manifestLatest;   // an offline run falls back to the cached manifest
  if (!latest) { *error = [NSString stringWithFormat:@"Could not look up the latest SA-MP client. %@", _manifestError ?: @""]; return NO; }
  if (![self versionIntact:latest deep:YES] || ![self sharedIntact] || [self versionStale:latest] || [self sharedStale]) {
    fprintf(stderr, "[samp] downloading SA-MP %s...\n", latest.UTF8String);
    [self installVersion:latest thenSelect:NO];
    wait();
    if (_installError) { *error = _installError; return NO; }
  }
  if (![self versionIntact:latest deep:YES] || ![self sharedIntact]) { *error = @"The SA-MP client files are missing after the download."; return NO; }
  *dir = version_dir(latest);
  *shared = shared_dir();
  return YES;
}

- (void)revealInFinder {
  [NSFileManager.defaultManager createDirectoryAtPath:root_dir() withIntermediateDirectories:YES attributes:nil error:nil];
  [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:root_dir()]];
}
@end

// ---- settings sheet ----

@interface SaifFlippedView : NSView
@end
@implementation SaifFlippedView
- (BOOL)isFlipped { return YES; }
@end

// One selectable row: highlighted when selected, clickable unless disabled.
@interface SaifSampRow : NSView
@property(copy) void (^onClick)(void);
@property(nonatomic) BOOL isSelected;
@property BOOL rowEnabled;
@end

@implementation SaifSampRow
- (instancetype)initWithFrame:(NSRect)f {
  if ((self = [super initWithFrame:f])) {
    self.wantsLayer = YES;
    self.rowEnabled = YES;
    self.accessibilityRole = NSAccessibilityButtonRole;
  }
  return self;
}
- (BOOL)wantsUpdateLayer { return YES; }
- (void)updateLayer {
  [self.effectiveAppearance performAsCurrentDrawingAppearance:^{
    self.layer.cornerRadius = 8;
    self.layer.backgroundColor = [self.isSelected ? [NSColor.controlAccentColor colorWithAlphaComponent:0.12] : [NSColor.labelColor colorWithAlphaComponent:0.045] CGColor];
    self.layer.borderWidth = self.isSelected ? 1.5 : 0;
    self.layer.borderColor = NSColor.controlAccentColor.CGColor;
  }];
}
- (void)setIsSelected:(BOOL)v { _isSelected = v; self.needsDisplay = YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
- (void)mouseDown:(NSEvent*)e { if (self.rowEnabled && self.onClick) self.onClick(); }
- (void)resetCursorRects { if (self.rowEnabled) [self addCursorRect:self.bounds cursor:NSCursor.pointingHandCursor]; }
@end

@implementation SaifSampSettings {
  NSWindow* _sheet;
  NSWindow* _parent;
  NSScrollView* _scroll;
  NSTextField* _status;
  NSButton* _retry;
  id _observer;
}

static NSTextField* make_label(NSString* text, CGFloat size, NSFontWeight w, NSColor* c, NSRect f) {
  NSTextField* t = [NSTextField labelWithString:text];
  t.font = [NSFont systemFontOfSize:size weight:w];
  t.textColor = c;
  t.frame = f;
  return t;
}

- (void)presentOnWindow:(NSWindow*)parent {
  if (parent.attachedSheet) return;
  _parent = parent;
  const CGFloat W = 440, H = 460;
  _sheet = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
  _sheet.releasedWhenClosed = NO;
  NSView* v = _sheet.contentView;
  [v addSubview:make_label(@"Multiplayer settings", 17, NSFontWeightSemibold, NSColor.labelColor, NSMakeRect(24, H - 44, W - 48, 24))];
  [v addSubview:make_label(@"SA-MP client", 12, NSFontWeightSemibold, NSColor.secondaryLabelColor, NSMakeRect(24, H - 78, W - 48, 16))];
  NSTextField* body = make_label(@"The version Saif uses to connect to servers. Pick a different one if a server needs it.", 12, NSFontWeightRegular, NSColor.tertiaryLabelColor, NSMakeRect(24, H - 112, W - 48, 32));
  body.maximumNumberOfLines = 2;
  body.lineBreakMode = NSLineBreakByWordWrapping;
  body.preferredMaxLayoutWidth = W - 48;
  [v addSubview:body];

  _scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(24, 108, W - 48, H - 232)];
  _scroll.hasVerticalScroller = YES;
  _scroll.drawsBackground = NO;
  _scroll.borderType = NSNoBorder;
  _scroll.autohidesScrollers = YES;
  _scroll.documentView = [[SaifFlippedView alloc] initWithFrame:NSMakeRect(0, 0, _scroll.contentSize.width, 10)];
  [v addSubview:_scroll];

  _status = make_label(@"", 12, NSFontWeightRegular, NSColor.secondaryLabelColor, NSMakeRect(24, 62, W - 48 - 70, 32));
  _status.maximumNumberOfLines = 2;
  _status.lineBreakMode = NSLineBreakByTruncatingTail;
  [v addSubview:_status];
  _retry = [NSButton buttonWithTitle:@"Retry" target:self action:@selector(retry:)];
  _retry.controlSize = NSControlSizeSmall;
  _retry.frame = NSMakeRect(W - 24 - 64, 66, 64, 24);
  [v addSubview:_retry];

  NSButton* reveal = [NSButton buttonWithTitle:@"Show in Finder" target:self action:@selector(reveal:)];
  reveal.frame = NSMakeRect(24, 18, 120, 32);
  [v addSubview:reveal];
  NSButton* done = [NSButton buttonWithTitle:@"Done" target:self action:@selector(done:)];
  done.frame = NSMakeRect(W - 24 - 92, 18, 92, 32);
  done.keyEquivalent = @"\r";
  [v addSubview:done];

  [self reload];
  __weak SaifSampSettings* weak = self;
  _observer = [NSNotificationCenter.defaultCenter addObserverForName:SaifSampClientsDidChange object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* n) { [weak reload]; }];
  [parent beginSheet:_sheet completionHandler:^(NSModalResponse r) {
    [NSNotificationCenter.defaultCenter removeObserver:self->_observer];
    self->_observer = nil;
  }];
}

- (void)done:(id)sender { [_parent endSheet:_sheet]; }
- (void)reveal:(id)sender { [SaifSampClients.shared revealInFinder]; }
- (void)retry:(id)sender { [SaifSampClients.shared retry]; }

- (void)reload {
  SaifSampClients* c = SaifSampClients.shared;
  NSView* doc = _scroll.documentView;
  for (NSView* sub in [doc.subviews copy]) [sub removeFromSuperview];
  const CGFloat rowH = 50, gap = 6, w = _scroll.contentSize.width;
  CGFloat y = 0;
  NSArray<NSString*>* ids = c.listedIds;
  for (NSString* ident in ids) {
    BOOL installed = [c isInstalled:ident], selected = [ident isEqual:c.selectedId], downloading = c.busy && [ident isEqual:c.busyId];
    BOOL tested = [c isTested:ident];
    SaifSampRow* row = [[SaifSampRow alloc] initWithFrame:NSMakeRect(0, y, w, rowH)];
    row.isSelected = selected;
    row.rowEnabled = !c.busy;
    row.alphaValue = (c.busy && !downloading) ? 0.5 : 1.0;
    row.accessibilityLabel = [NSString stringWithFormat:@"SA-MP %@%@", ident, selected ? @", selected" : (installed ? @"" : @", not downloaded")];
    __weak SaifSampRow* weakRow = row;
    row.onClick = ^{ if (weakRow) [SaifSampClients.shared choose:ident]; };

    NSMutableArray* tags = [NSMutableArray array];
    if ([ident isEqual:c.latestId]) [tags addObject:@"Latest"];
    if (!tested) [tags addObject:@"Experimental"];
    NSTextField* name = make_label(ident, 14, NSFontWeightSemibold, NSColor.labelColor, NSMakeRect(14, tags.count ? 26 : 16, 200, 18));   // rows are not flipped: y counts from the bottom
    [row addSubview:name];
    if (tags.count) [row addSubview:make_label([tags componentsJoinedByString:@" · "], 11, NSFontWeightMedium, tested ? NSColor.secondaryLabelColor : NSColor.systemOrangeColor, NSMakeRect(14, 8, 220, 14))];

    NSString* symbol = selected ? @"checkmark.circle.fill" : (installed ? @"circle" : @"arrow.down.circle");
    NSColor* tint = selected ? NSColor.controlAccentColor : (installed ? NSColor.tertiaryLabelColor : NSColor.secondaryLabelColor);
    CGFloat right = w - 14;
    if (downloading) {
      NSTextField* pct = make_label([NSString stringWithFormat:@"%d%%", int(c.progress * 100)], 12, NSFontWeightRegular, NSColor.secondaryLabelColor, NSMakeRect(right - 38, (rowH - 16) / 2, 38, 16));
      pct.alignment = NSTextAlignmentRight;
      [row addSubview:pct];
      NSProgressIndicator* bar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(right - 38 - 96, (rowH - 6) / 2, 90, 6)];
      bar.style = NSProgressIndicatorStyleBar;
      bar.indeterminate = NO;
      bar.minValue = 0;
      bar.maxValue = 1;
      bar.doubleValue = c.progress;
      [row addSubview:bar];
    } else {
      NSImageView* icon = [NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil]];
      icon.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:18 weight:NSFontWeightRegular];
      icon.contentTintColor = tint;
      icon.frame = NSMakeRect(right - 22, (rowH - 22) / 2, 22, 22);
      [row addSubview:icon];
      if (!installed) {
        uint64_t bytes = [c downloadSizeFor:ident];
        if (bytes) {
          NSTextField* sz = make_label(size_text(bytes), 12, NSFontWeightRegular, NSColor.secondaryLabelColor, NSMakeRect(right - 22 - 8 - 90, (rowH - 16) / 2, 90, 16));
          sz.alignment = NSTextAlignmentRight;
          [row addSubview:sz];
        }
        row.toolTip = @"Download and use this version";
      }
    }
    [doc addSubview:row];
    y += rowH + gap;
  }
  if (!ids.count) {
    NSTextField* empty = make_label(c.loadingManifest ? @"Loading versions…" : @"No versions available yet.", 13, NSFontWeightRegular, NSColor.secondaryLabelColor, NSMakeRect(0, 8, w, 18));
    [doc addSubview:empty];
    y = 30;
  }
  doc.frame = NSMakeRect(0, 0, w, MAX(y, _scroll.contentSize.height));

  NSString* msg = @"";
  NSColor* color = NSColor.secondaryLabelColor;
  if (c.busy) msg = [NSString stringWithFormat:@"Downloading SA-MP %@…", c.busyId];
  else if (c.installError) { msg = c.installError; color = NSColor.systemRedColor; }
  else if (c.manifestError) { msg = [NSString stringWithFormat:@"Could not load the version list. %@", c.manifestError]; color = NSColor.systemRedColor; }
  else if (c.loadingManifest) msg = @"Checking for versions…";
  _status.stringValue = msg;
  _status.textColor = color;
  _retry.hidden = c.busy || c.loadingManifest || !(c.manifestError || c.installError);
}
@end

// For samp.cpp (plain C++): the latest client for a run without the launcher.
bool saif_samp_latest_client(std::string& dir, std::string& shared, std::string& error) {
  if (!NSThread.isMainThread) { error = "the SA-MP client can only be downloaded from the main thread"; return false; }
  NSString *d = nil, *sh = nil, *e = nil;
  if (![SaifSampClients.shared prepareLatestSynchronously:&d shared:&sh error:&e]) { error = e.UTF8String; return false; }
  dir = d.UTF8String;
  shared = sh.UTF8String;
  return true;
}
