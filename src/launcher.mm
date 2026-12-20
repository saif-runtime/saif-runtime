// Native AppKit launcher shown when the app is started without arguments: pick the GTA: San Andreas folder, press Launch Game.
// Runs in-process before SDL is initialised; returning true hands the chosen folder to the runtime on the same (main) thread.
#import <Cocoa/Cocoa.h>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include <algorithm>
#include <string>
#include <vector>

#include "launcher.h"
#include "log.h"
#include "samp_client.h"
#include "codepage.h"
#include "server_query.h"

namespace gta { void mods_scan(const std::string& game_dir, std::vector<std::string>& supported, std::vector<std::string>& unsupported); }

static NSString* const kWebsiteURL = @"https://saif-runtime.github.io/";
static NSString* const kGameDirKey = @"GameDirectory";
static const off_t kKnownExeSize = 14383616;   // v1.0 US build, the only one analysed so far

// Case-insensitive lookup of gta_sa.exe in `dir`; returns its size, or -1 if missing.
static off_t find_exe_size(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return -1;
  off_t size = -1;
  while (dirent* e = readdir(d)) {
    if (strcasecmp(e->d_name, "gta_sa.exe")) continue;
    struct stat st;
    if (!stat((dir + "/" + e->d_name).c_str(), &st)) size = st.st_size;
    break;
  }
  closedir(d);
  return size;
}

static NSString* const kServerListURL = @"https://api.open.mp/servers/full";
static NSString* const kNicknameKey = @"MultiplayerNickname";
static NSString* const kFavoritesKey = @"MultiplayerFavorites";   // array of favoriteRecord: dictionaries
static const NSUInteger kMaxNicknameLength = 24;   // SA-MP limit
static const NSTimeInterval kQueryTTL = 30;           // a live answer is reused this long (10 s for the selected server)
static const NSTimeInterval kSelectedQueryTTL = 10;

// One row of the open.mp server list (/servers/full -> "core").
@interface SaifServer : NSObject
@property(copy) NSString* address;
@property(copy) NSString* hostname;
@property(copy) NSString* gameMode;
@property(copy) NSString* language;
@property(copy) NSString* version;
@property int playerCount;
@property int maxPlayers;
@property BOOL hasPassword;
@property BOOL usingOmp;
@property BOOL offline;   // a favorite that the latest list does not contain
@property BOOL manual;    // added by address; has no data until the server is queried
@property BOOL live;      // the numbers below come from a UDP query
@property BOOL unreachable;   // the last query got no answer
@property int pingMs;     // 0 = not measured
@end

@implementation SaifServer
@end
// The list (and favorites saved from it) can have Russian names misread as Western text; one field that shows it, or a Russian language, gives away the whole row.
static void repair_server_text(SaifServer* s) {
  std::string name = s.hostname.UTF8String ?: "", mode = s.gameMode.UTF8String ?: "", lang = s.language.UTF8String ?: "";
  if (!gta::is_misread_cyrillic(name) && !gta::is_misread_cyrillic(mode) && !gta::is_misread_cyrillic(lang) && gta::codepage_for_text("", lang) != 1251) return;
  s.hostname = @(gta::repair_cyrillic(name).c_str());
  s.gameMode = @(gta::repair_cyrillic(mode).c_str());
  s.language = @(gta::repair_cyrillic(lang).c_str());
}


static NSString* json_string(id v) { return [v isKindOfClass:NSString.class] ? v : @""; }
static int json_int(id v) { return [v isKindOfClass:NSNumber.class] ? [v intValue] : 0; }
static BOOL json_bool(id v) { return [v isKindOfClass:NSNumber.class] && [v boolValue]; }

// Server names come from untrusted servers: keep them on one line.
static NSString* one_line(NSString* s) {
  NSArray* parts = [s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet];
  return [[parts componentsJoinedByString:@" "] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
}

// "host" or "host:port" (port defaults to 7777). Returns the normalized "host:port", or nil with a message in *error.
static NSString* parse_server_address(NSString* input, NSString** error) {
  NSString* s = [input stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  for (NSString* scheme in @[ @"samp://", @"omp://" ])
    if ([s.lowercaseString hasPrefix:scheme]) s = [s substringFromIndex:scheme.length];
  while ([s hasSuffix:@"/"]) s = [s substringToIndex:s.length - 1];
  NSString* host = s;
  int port = 7777;
  NSRange colon = [s rangeOfString:@":" options:NSBackwardsSearch];
  if (colon.location != NSNotFound) {
    host = [s substringToIndex:colon.location];
    NSString* p = [s substringFromIndex:colon.location + 1];
    port = p.intValue;
    if (!p.length || p.length > 5 || [p rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location != NSNotFound || port < 1 || port > 65535) {
      *error = @"The port must be a number from 1 to 65535.";
      return nil;
    }
  }
  NSString* label = @"[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?";
  BOOL ok = host.length && host.length <= 253 && [[NSPredicate predicateWithFormat:@"SELF MATCHES %@", [NSString stringWithFormat:@"^%@(\\.%@)*$", label, label]] evaluateWithObject:host];
  if (ok && [[NSPredicate predicateWithFormat:@"SELF MATCHES %@", @"^[0-9]+(\\.[0-9]+){3}$"] evaluateWithObject:host]) {   // looks like an IPv4 address: check the octets
    for (NSString* octet in [host componentsSeparatedByString:@"."]) if (octet.intValue > 255) ok = NO;
  }
  if (!ok) {
    *error = @"Enter a hostname or IPv4 address, optionally followed by :port.";
    return nil;
  }
  return [NSString stringWithFormat:@"%@:%d", host.lowercaseString, port];
}

// Borderless text button with a pointing-hand cursor.
@interface SaifLinkButton : NSButton
@end
@implementation SaifLinkButton
- (void)resetCursorRects { [self addCursorRect:self.bounds cursor:NSCursor.pointingHandCursor]; }
@end

// Name column cell: the server name and, right after it, a grey warning icon when the server did not answer its query.
@interface SaifNameCell : NSTableCellView
- (void)setName:(NSString*)name unreachable:(BOOL)unreachable;
@end

@implementation SaifNameCell
- (instancetype)initWithFrame:(NSRect)f {
  if (!(self = [super initWithFrame:f])) return nil;
  NSTextField* label = [NSTextField labelWithString:@""];
  label.lineBreakMode = NSLineBreakByTruncatingTail;
  [self addSubview:label];
  self.textField = label;
  NSImageView* icon = [NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:@"exclamationmark.triangle.fill" accessibilityDescription:@"No response from the server"]];
  icon.imageScaling = NSImageScaleProportionallyDown;
  icon.contentTintColor = NSColor.secondaryLabelColor;
  icon.hidden = YES;
  [self addSubview:icon];
  self.imageView = icon;
  return self;
}
- (void)setName:(NSString*)name unreachable:(BOOL)unreachable {
  self.textField.stringValue = name;
  self.textField.textColor = unreachable ? NSColor.tertiaryLabelColor : NSColor.labelColor;
  self.imageView.hidden = !unreachable;
  self.needsLayout = YES;
}
- (void)layout {
  [super layout];
  const CGFloat iconSize = 14, gap = 4;
  BOOL icon = !self.imageView.hidden;
  CGFloat room = MAX(0, NSWidth(self.bounds) - (icon ? iconSize + gap : 0));
  CGFloat w = MIN(room, ceil(self.textField.attributedStringValue.size.width) + 4);   // the label hugs its text so the icon can follow it
  self.textField.frame = NSMakeRect(0, 0, w, NSHeight(self.bounds));
  self.imageView.frame = NSMakeRect(w + 2, floor((NSHeight(self.bounds) - iconSize) / 2), iconSize, iconSize);
}
@end

// Ping column cell: the number (a normal label, so it lines up with the other columns) and, to its right, a four-stripe signal meter
// that lights up and takes its color by ping.
@interface SaifPingCell : NSTableCellView
@property(nonatomic) int pingMs;   // 0 = unknown
@end

static int ping_stripes(int ms) { return ms <= 0 ? 0 : ms <= 60 ? 4 : ms <= 120 ? 3 : ms <= 200 ? 2 : 1; }
static const CGFloat kStripeW = 3, kStripeGap = 2, kMeterPad = 8, kMeterSpacing = 4;
static const CGFloat kMeterW = 4 * kStripeW + 3 * kStripeGap;

@implementation SaifPingCell
- (instancetype)initWithFrame:(NSRect)f {
  if (!(self = [super initWithFrame:f])) return nil;
  NSTextField* label = [NSTextField labelWithString:@""];
  label.alignment = NSTextAlignmentCenter;
  label.lineBreakMode = NSLineBreakByClipping;
  [self addSubview:label];
  self.textField = label;
  return self;
}
- (void)layout {
  [super layout];
  self.textField.frame = NSMakeRect(0, 0, MAX(0, NSWidth(self.bounds) - kMeterPad - kMeterW - kMeterSpacing), NSHeight(self.bounds));
}
- (void)setPingMs:(int)ms {
  _pingMs = ms;
  self.textField.stringValue = ms > 0 ? @(ms).stringValue : @"–";
  self.textField.textColor = ms > 0 ? NSColor.labelColor : NSColor.tertiaryLabelColor;
  self.needsLayout = YES;
  self.needsDisplay = YES;
}
- (void)setBackgroundStyle:(NSBackgroundStyle)style {   // set by the row: emphasized while it is selected
  [super setBackgroundStyle:style];
  self.needsDisplay = YES;
}
- (void)drawRect:(NSRect)dirty {
  BOOL selected = self.backgroundStyle == NSBackgroundStyleEmphasized;
  int lit = ping_stripes(_pingMs);
  NSColor* on = lit >= 3 ? NSColor.systemGreenColor : lit == 2 ? NSColor.systemOrangeColor : NSColor.systemRedColor;
  NSColor* off = [(selected ? NSColor.alternateSelectedControlTextColor : NSColor.tertiaryLabelColor) colorWithAlphaComponent:selected ? 0.3 : 0.5];
  CGFloat x = NSWidth(self.bounds) - kMeterPad - kMeterW, base = floor((NSHeight(self.bounds) - 11.5) / 2);
  for (int i = 0; i < 4; i++) {
    [(i < lit ? on : off) setFill];
    [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x + i * (kStripeW + kStripeGap), base, kStripeW, 4 + i * 2.5) xRadius:1 yRadius:1] fill];
  }
}
@end

// Rows of the player list sheet: @{name, score}, highest score first.
@interface SaifPlayerSource : NSObject <NSTableViewDataSource>
@property(strong) NSArray* players;
@end

@implementation SaifPlayerSource
- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv { return self.players.count; }
- (id)tableView:(NSTableView*)tv objectValueForTableColumn:(NSTableColumn*)col row:(NSInteger)row {
  return self.players[row][col.identifier];
}
@end

@interface SaifLauncher : NSObject <NSApplicationDelegate, NSWindowDelegate, NSTableViewDataSource, NSTableViewDelegate, NSTextFieldDelegate, NSMenuDelegate>
@property(strong) NSWindow* window;
@property(strong) NSTextField* pathLabel;
@property(strong) NSMutableArray<NSView*>* checkViews;   // checklist rows, rebuilt by renderChecklist
@property BOOL gameGood;
@property(copy) NSString* gameText;
@property(strong) NSArray<NSString*>* modsGood;
@property(strong) NSArray<NSString*>* modsBad;
@property(strong) NSWindow* modsSheet;
@property(strong) NSButton* startButton;
@property(strong) NSButton* multiplayerButton;
@property(strong) NSWindow* mpWindow;
@property(strong) NSTableView* serverTable;
@property(strong) NSTextField* nicknameField;
@property(strong) NSTextField* mpStatusLabel;
@property(strong) SaifLinkButton* mpPoweredLink;
@property(strong) NSTextField* sampLabel;   // bottom right: "Selected: SA-MP x"
@property(strong) NSButton* sampCog;
@property(strong) SaifSampSettings* sampSettings;
@property(strong) NSButton* refreshButton;
@property(strong) NSScrollView* serverScroll;
@property(strong) NSButton* connectButton;
@property(strong) NSButton* favoriteButton;
@property(strong) NSMutableDictionary* favorites;   // address -> favoriteRecord
@property(strong) NSWindow* addSheet;
@property(strong) NSWindow* passwordSheet;
@property(strong) NSSecureTextField* passwordField;
@property(strong) SaifServer* pendingServer;
@property(strong) NSWindow* playersSheet;
@property(strong) NSTextField* playersStatus;
@property(strong) NSProgressIndicator* playersSpinner;
@property(strong) NSTableView* playersTable;
@property(strong) NSScrollView* playersScroll;
@property(strong) SaifPlayerSource* playersSource;
@property(strong) NSTextField* playersSubtitle;
@property NSUInteger playersRequest;   // bumped per sheet, so a late answer for a closed sheet is dropped
@property(strong) NSWindow* connectingSheet;   // "Connecting…" feedback while the game process boots
@property(strong) NSTask* gameTask;   // the running multiplayer game, if any
@property(strong) NSTextField* addServerField;
@property(strong) NSTextField* addServerHint;
@property(strong) NSButton* addServerButton;
@property(strong) NSArray* servers;   // SaifServer, as fetched
@property(strong) NSArray* shownServers;   // `servers` in the table's sort order
@property BOOL fetching;
@property(strong) SaifQuerier* querier;
@property(strong) NSMutableDictionary* live;       // address -> SaifQueryResult, or NSNull when the server did not answer
@property(strong) NSMutableDictionary* liveTime;   // address -> CFAbsoluteTime of that answer
@property(strong) NSDictionary* rowOfAddress;      // address -> row in shownServers
@property BOOL forceNextQuery;                     // Refresh: ignore the cache once
@property NSInteger menuRow;   // row the context menu was opened on
@property(copy, nonatomic) NSString* gameDir;
@property BOOL started;
@property(strong) id sparkle;   // SPUStandardUpdaterController when Sparkle.framework is embedded (release builds)
@end

@implementation SaifLauncher

- (NSTextField*)label:(NSString*)text size:(CGFloat)size weight:(NSFontWeight)w color:(NSColor*)c frame:(NSRect)f {
  NSTextField* t = [NSTextField labelWithString:text];
  t.font = [NSFont systemFontOfSize:size weight:w];
  t.textColor = c;
  t.frame = f;
  return t;
}

- (void)build {
  NSRect frame = NSMakeRect(0, 0, 520, 360);
  self.window = [[NSWindow alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"Saif";
  self.window.delegate = self;
  self.window.titlebarAppearsTransparent = YES;
  self.window.movableByWindowBackground = YES;
  NSView* v = self.window.contentView;

  NSImageView* icon = [[NSImageView alloc] initWithFrame:NSMakeRect(220, 252, 80, 80)];
  icon.image = NSApp.applicationIconImage;
  [v addSubview:icon];

  NSTextField* title = [self label:@"Saif Runtime v" SAIF_VERSION size:20 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(20, 216, 480, 28)];
  title.alignment = NSTextAlignmentCenter;
  [v addSubview:title];
  NSButton* web = [NSButton buttonWithTitle:@"" target:self action:@selector(openWebsite:)];
  web.bezelStyle = NSBezelStyleHelpButton;
  web.toolTip = @"Open the Saif website";
  CGFloat tw = [title.stringValue sizeWithAttributes:@{NSFontAttributeName : title.font}].width;
  web.frame = NSMakeRect(260 + tw / 2 + 8, 218, 24, 24);
  [v addSubview:web];
  NSTextField* sub = [self label:@"Native macOS runtime for GTA: San Andreas." size:12 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(20, 196, 480, 18)];
  sub.alignment = NSTextAlignmentCenter;
  [v addSubview:sub];

  [v addSubview:[self label:@"GAME FOLDER" size:11 weight:NSFontWeightSemibold color:NSColor.secondaryLabelColor frame:NSMakeRect(40, 160, 300, 16)]];
  self.pathLabel = [self label:@"" size:13 weight:NSFontWeightRegular color:NSColor.labelColor frame:NSMakeRect(40, 128, 330, 30)];
  self.pathLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
  self.pathLabel.maximumNumberOfLines = 2;
  [v addSubview:self.pathLabel];
  NSButton* choose = [NSButton buttonWithTitle:@"Choose…" target:self action:@selector(choose:)];
  choose.frame = NSMakeRect(380, 130, 100, 28);
  [v addSubview:choose];

  self.checkViews = [NSMutableArray array];

  self.multiplayerButton = [NSButton buttonWithTitle:@"Multiplayer" target:self action:@selector(openMultiplayer:)];
  self.multiplayerButton.frame = NSMakeRect(60, 30, 190, 40);
  self.multiplayerButton.bezelStyle = NSBezelStyleRounded;
  self.multiplayerButton.controlSize = NSControlSizeLarge;
  [v addSubview:self.multiplayerButton];

  self.startButton = [NSButton buttonWithTitle:@"Launch Singleplayer" target:self action:@selector(start:)];
  self.startButton.frame = NSMakeRect(270, 30, 190, 40);
  self.startButton.bezelStyle = NSBezelStyleRounded;
  self.startButton.controlSize = NSControlSizeLarge;
  self.startButton.bezelColor = NSColor.orangeColor;
  self.startButton.keyEquivalent = @"\r";
  [v addSubview:self.startButton];

  NSString* saved = [NSUserDefaults.standardUserDefaults stringForKey:kGameDirKey];
  [self setGameDir:saved];
  [self.window center];
}

// Release bundles embed Sparkle.framework (tools/package_app.sh); it is loaded at runtime so dev builds need no framework.
- (BOOL)startSparkle {
  if (getenv("SAIF_NO_UPDATE_CHECK")) return NO;
  NSString* path = [NSBundle.mainBundle.privateFrameworksPath stringByAppendingPathComponent:@"Sparkle.framework"];
  NSBundle* fw = [NSBundle bundleWithPath:path];
  Class cls = fw && [fw load] ? NSClassFromString(@"SPUStandardUpdaterController") : nil;
  if (!cls || ![NSBundle.mainBundle objectForInfoDictionaryKey:@"SUPublicEDKey"]) return NO;
  [NSUserDefaults.standardUserDefaults removeObjectForKey:@"SUSkippedVersion"];   // "Skip This Version" only lasts until the next launch
  self.sparkle = [[cls alloc] performSelector:@selector(initWithUpdaterDelegate:userDriverDelegate:) withObject:nil withObject:nil];
  // Sparkle's own schedule is once a day; the launcher is opened rarely, so also check at every launch (silent unless an update exists).
  [[self.sparkle valueForKey:@"updater"] performSelector:@selector(checkForUpdatesInBackground)];
  return self.sparkle != nil;
}

- (void)checkForUpdates:(id)sender {
  [self.sparkle performSelector:@selector(checkForUpdates:) withObject:nil];
}

// Dev builds have no Sparkle: the menu item is disabled there.
- (BOOL)validateMenuItem:(NSMenuItem*)item {
  return item.action != @selector(checkForUpdates:) || self.sparkle != nil;
}

- (void)showAbout:(id)sender {
  NSMutableParagraphStyle* ps = [NSMutableParagraphStyle new];
  ps.alignment = NSTextAlignmentCenter;
  ps.paragraphSpacing = 4;
  NSDictionary* base = @{NSFontAttributeName : [NSFont systemFontOfSize:11], NSForegroundColorAttributeName : NSColor.labelColor, NSParagraphStyleAttributeName : ps};
  NSMutableAttributedString* credits = [NSMutableAttributedString new];
  auto add = ^(NSString* text, NSString* link) {
    NSMutableDictionary* a = [base mutableCopy];
    if (link) a[NSLinkAttributeName] = [NSURL URLWithString:link];
    [credits appendAttributedString:[[NSAttributedString alloc] initWithString:text attributes:a]];
  };
  add(@"Run GTA: San Andreas natively on Apple Silicon.\n", nil);
  add(@"Author: ", nil);
  add(@"@musa11971", @"https://github.com/musa11971");
  add(@"\n", nil);
  add(@"Website", kWebsiteURL);
  add(@"  ·  ", nil);
  add(@"Report an issue", @"https://github.com/saif-runtime/saif-runtime/issues");
  [NSApp orderFrontStandardAboutPanelWithOptions:@{
    @"ApplicationName" : @"Saif Runtime",
    @"ApplicationVersion" : @SAIF_VERSION,
    @"Version" : @"",
    @"Credits" : credits,
  }];
}

// Opens (creating if needed) a folder under ~/Library/Application Support/saif in Finder.
static void open_support_folder(NSString* sub) {
  NSString* dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/saif"];
  if (sub.length) dir = [dir stringByAppendingPathComponent:sub];
  [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:dir]];
}

- (void)openSaves:(id)sender { open_support_folder(@"overlay/Users/player/Documents/GTA San Andreas User Files"); }
- (void)openGallery:(id)sender { open_support_folder(@"overlay/Users/player/Documents/GTA San Andreas User Files/Gallery"); }
- (void)openDataFolder:(id)sender { open_support_folder(@""); }

- (void)showLog:(id)sender {
  NSString* path = @(gta::log_path().c_str());
  if ([NSFileManager.defaultManager fileExistsAtPath:path]) [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:path] ]];
  else [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:@(gta::log_dir().c_str())]];
}

- (void)copyDiagnostics:(id)sender {
  NSString* text = [NSString stringWithContentsOfFile:@(gta::log_path().c_str()) encoding:NSUTF8StringEncoding error:nil];
  if (!text.length) text = @"(no log yet)";
  if (text.length > 200000) text = [text substringFromIndex:text.length - 200000];   // keep the tail
  [NSPasteboard.generalPasteboard clearContents];
  [NSPasteboard.generalPasteboard setString:text forType:NSPasteboardTypeString];
  NSAlert* a = [NSAlert new];
  a.messageText = @"Diagnostics copied";
  a.informativeText = @"The latest log is on your clipboard. Paste it into your GitHub issue.";
  [a runModal];
}

- (void)reportIssue:(id)sender {
  [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"https://github.com/saif-runtime/saif-runtime/issues"]];
}

- (void)setGameDir:(NSString*)dir {
  _gameDir = [dir copy];
  off_t size = dir.length ? find_exe_size(dir.UTF8String) : -1;
  BOOL ok = size >= 0;
  self.pathLabel.stringValue = dir.length ? [dir stringByAbbreviatingWithTildeInPath] : @"No folder selected";
  self.pathLabel.textColor = dir.length ? NSColor.labelColor : NSColor.tertiaryLabelColor;
  self.startButton.enabled = ok;
  self.multiplayerButton.enabled = ok;
  // Checklist: game folder, then the supported / unsupported mods Saif would load or skip.
  if (!dir.length) { self.gameGood = NO; self.gameText = @"Choose the folder where GTA: San Andreas is installed"; }
  else if (!ok) { self.gameGood = NO; self.gameText = @"No gta_sa.exe found in this folder"; }
  else if (size != kKnownExeSize) { self.gameGood = NO; self.gameText = @"Unsupported gta_sa.exe (only the v1.0 US build is tested)"; }
  else { self.gameGood = YES; self.gameText = @"Valid game folder"; }
  NSMutableArray* good = [NSMutableArray array];
  NSMutableArray* bad = [NSMutableArray array];
  if (ok) {
    std::vector<std::string> g, b;
    gta::mods_scan(dir.UTF8String, g, b);
    for (auto& n : g) [good addObject:@(n.c_str())];
    for (auto& n : b) [bad addObject:@(n.c_str())];
  }
  self.modsGood = good;
  self.modsBad = bad;
  [self renderChecklist];
}

- (void)renderChecklist {
  NSView* v = self.window.contentView;
  for (NSView* c in self.checkViews) [c removeFromSuperview];
  [self.checkViews removeAllObjects];
  struct Row { BOOL good; NSString* text; int help; };   // help: 0 none, 1 supported list, 2 unsupported list
  std::vector<Row> rows;
  rows.push_back({self.gameGood, self.gameText, 0});
  NSUInteger ng = self.modsGood.count, nb = self.modsBad.count;
  if (ng) rows.push_back({YES, [NSString stringWithFormat:@"%lu supported mod%s detected", (unsigned long)ng, ng == 1 ? "" : "s"], 1});
  if (nb) rows.push_back({NO, [NSString stringWithFormat:@"%lu unsupported mod%s detected (will be skipped)", (unsigned long)nb, nb == 1 ? "" : "s"], 2});
  for (size_t i = 0; i < rows.size(); i++) {
    const Row& r = rows[i];
    CGFloat y = 107 - 16 * i;
    NSImageView* iv = [[NSImageView alloc] initWithFrame:NSMakeRect(40, y, 14, 14)];
    iv.imageScaling = NSImageScaleProportionallyUpOrDown;
    iv.image = [NSImage imageWithSystemSymbolName:r.good ? @"checkmark.circle.fill" : @"xmark.circle.fill" accessibilityDescription:nil];
    iv.contentTintColor = r.good ? NSColor.systemGreenColor : NSColor.systemRedColor;
    NSTextField* l = [self label:r.text size:12 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(60, y - 1, 420, 16)];
    l.lineBreakMode = NSLineBreakByTruncatingTail;
    [v addSubview:iv]; [v addSubview:l];
    [self.checkViews addObject:iv]; [self.checkViews addObject:l];
    if (r.help) {
      CGFloat tw = [r.text sizeWithAttributes:@{NSFontAttributeName : l.font}].width;
      NSButton* help = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"questionmark.circle" accessibilityDescription:@"Show mods"] target:self action:@selector(showMods:)];
      help.bordered = NO;
      help.imageScaling = NSImageScaleProportionallyDown;
      help.contentTintColor = NSColor.tertiaryLabelColor;
      help.tag = r.help;
      help.toolTip = r.help == 1 ? @"Show the supported mods" : @"Show the unsupported mods";
      help.frame = NSMakeRect(60 + tw + 6, y + 1, 12, 12);
      [v addSubview:help];
      [self.checkViews addObject:help];
    }
  }
}

// Sheet listing the mods behind one checklist row.
- (void)showMods:(NSButton*)sender {
  if (self.window.attachedSheet) return;
  BOOL good = sender.tag == 1;
  NSArray<NSString*>* mods = good ? self.modsGood : self.modsBad;
  NSWindow* sheet = [[[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 440, 360) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
  sheet.releasedWhenClosed = NO;
  NSView* v = sheet.contentView;
  [v addSubview:[self label:good ? @"Supported mods" : @"Unsupported mods" size:17 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(24, 314, 392, 24)]];
  NSTextField* body = [self label:good ? @"Saif has tested these builds. They load when you launch the game." : @"Saif only loads mod builds it has tested. These files are skipped, so the game runs without them."
                                  size:13 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(24, 270, 392, 40)];
  body.maximumNumberOfLines = 2;
  body.lineBreakMode = NSLineBreakByWordWrapping;
  body.preferredMaxLayoutWidth = 392;
  [v addSubview:body];
  NSScrollView* sv = [[NSScrollView alloc] initWithFrame:NSMakeRect(24, 64, 392, 196)];
  sv.hasVerticalScroller = YES;
  sv.borderType = NSBezelBorder;
  CGFloat rowH = 24, H = MAX(196, rowH * mods.count + 8);
  NSView* doc = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 376, H)];
  for (NSUInteger i = 0; i < mods.count; i++) {
    CGFloat y = H - 4 - rowH * (i + 1);
    NSImageView* iv = [[NSImageView alloc] initWithFrame:NSMakeRect(10, y + 5, 14, 14)];
    iv.imageScaling = NSImageScaleProportionallyUpOrDown;
    iv.image = [NSImage imageWithSystemSymbolName:good ? @"checkmark.circle.fill" : @"xmark.circle.fill" accessibilityDescription:nil];
    iv.contentTintColor = good ? NSColor.systemGreenColor : NSColor.systemRedColor;
    NSTextField* l = [self label:mods[i] size:12 weight:NSFontWeightRegular color:NSColor.labelColor frame:NSMakeRect(32, y + 3, 336, 18)];
    l.lineBreakMode = NSLineBreakByTruncatingMiddle;
    l.toolTip = mods[i];
    [doc addSubview:iv]; [doc addSubview:l];
  }
  sv.documentView = doc;
  [v addSubview:sv];
  NSButton* done = [NSButton buttonWithTitle:@"Done" target:self action:@selector(closeModsSheet:)];
  done.frame = NSMakeRect(324, 20, 92, 32);
  done.keyEquivalent = @"\r";
  [v addSubview:done];
  self.modsSheet = sheet;
  [self.window beginSheet:sheet completionHandler:nil];
}

- (void)closeModsSheet:(id)sender { [self.window endSheet:self.modsSheet]; self.modsSheet = nil; }

- (void)choose:(id)sender {
  NSOpenPanel* p = [NSOpenPanel openPanel];
  p.canChooseDirectories = YES;
  p.canChooseFiles = NO;
  p.allowsMultipleSelection = NO;
  p.message = @"Select your GTA: San Andreas folder";
  p.prompt = @"Select";
  if (self.gameDir.length) p.directoryURL = [NSURL fileURLWithPath:self.gameDir];
  if ([p runModal] != NSModalResponseOK) return;
  [self setGameDir:p.URL.path];
  if (find_exe_size(p.URL.path.UTF8String) >= 0) [NSUserDefaults.standardUserDefaults setObject:p.URL.path forKey:kGameDirKey];
}

- (void)openWebsite:(id)sender {
  [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:kWebsiteURL]];
}

- (void)start:(id)sender {
  self.started = YES;
  [self.window orderOut:nil];
  [NSApp stop:nil];
  // stop: only takes effect after an event is processed
  NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
  [NSApp postEvent:e atStart:YES];
}

// ---- Multiplayer window: nickname + open.mp server list ----

- (void)buildMultiplayer {
  const CGFloat W = 1000, H = 640, kHeader = 56, kFooter = 28;
  self.mpWindow = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  self.mpWindow.title = @"Saif";
  self.mpWindow.delegate = self;
  self.mpWindow.releasedWhenClosed = NO;
  self.mpWindow.contentMinSize = NSMakeSize(760, 360);
  NSView* v = self.mpWindow.contentView;

  NSButton* back = [NSButton buttonWithTitle:@"Back" image:[NSImage imageWithSystemSymbolName:@"chevron.left" accessibilityDescription:nil] target:self action:@selector(backToMain:)];
  back.imagePosition = NSImageLeft;
  back.bezelStyle = NSBezelStyleRounded;
  back.frame = NSMakeRect(16, H - 43, 84, 30);
  back.autoresizingMask = NSViewMinYMargin;
  [v addSubview:back];

  NSImageView* logo = [[NSImageView alloc] initWithFrame:NSMakeRect(114, H - 46, 36, 36)];
  logo.image = NSApp.applicationIconImage;
  logo.autoresizingMask = NSViewMinYMargin;
  [v addSubview:logo];
  NSTextField* title = [self label:@"Multiplayer" size:18 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(156, H - 40, 200, 24)];
  title.autoresizingMask = NSViewMinYMargin;
  [v addSubview:title];

  // Server actions, enabled while a row is selected 
  CGFloat tx = 156 + [title.stringValue sizeWithAttributes:@{NSFontAttributeName : title.font}].width + 20;
  auto iconButton = ^NSButton*(NSString* symbol, NSString* tip, CGFloat x) {
    NSButton* b = [NSButton buttonWithTitle:@"" image:[NSImage imageWithSystemSymbolName:symbol accessibilityDescription:tip] target:self action:@selector(connectSelected:)];
    b.imagePosition = NSImageOnly;
    b.bezelStyle = NSBezelStyleRounded;
    b.toolTip = tip;
    b.enabled = NO;
    b.frame = NSMakeRect(x, H - 43, 40, 30);
    b.autoresizingMask = NSViewMinYMargin;
    [v addSubview:b];
    return b;
  };
  self.connectButton = iconButton(@"play.fill", @"Connect to server", tx);
  self.connectButton.action = @selector(connectSelected:);
  self.favoriteButton = iconButton(@"star", @"Add to favorites", tx + 48);
  self.favoriteButton.action = @selector(toggleFavoriteSelected:);

  self.refreshButton = [NSButton buttonWithTitle:@"" image:[NSImage imageWithSystemSymbolName:@"arrow.clockwise" accessibilityDescription:@"Refresh server list"] target:self action:@selector(refreshServers:)];
  self.refreshButton.imagePosition = NSImageOnly;
  self.refreshButton.bezelStyle = NSBezelStyleRounded;
  self.refreshButton.toolTip = @"Refresh server list";
  self.refreshButton.frame = NSMakeRect(W - 16 - 40, H - 43, 40, 30);
  self.refreshButton.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  [v addSubview:self.refreshButton];

  NSButton* add = [NSButton buttonWithTitle:@"" image:[NSImage imageWithSystemSymbolName:@"plus" accessibilityDescription:@"Add server manually"] target:self action:@selector(showAddServer:)];
  add.imagePosition = NSImageOnly;
  add.bezelStyle = NSBezelStyleRounded;
  add.toolTip = @"Add server manually";
  add.frame = NSMakeRect(W - 16 - 40 - 8 - 40, H - 43, 40, 30);
  add.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  [v addSubview:add];

  CGFloat fieldX = W - 16 - 40 - 8 - 40 - 12 - 220;
  self.nicknameField = [NSTextField textFieldWithString:[NSUserDefaults.standardUserDefaults stringForKey:kNicknameKey] ?: @""];
  self.nicknameField.placeholderString = @"Nickname";
  self.nicknameField.frame = NSMakeRect(fieldX, H - 42, 220, 28);
  self.nicknameField.delegate = self;
  self.nicknameField.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  [v addSubview:self.nicknameField];
  NSTextField* nickLabel = [self label:@"Nickname" size:12 weight:NSFontWeightMedium color:NSColor.secondaryLabelColor frame:NSMakeRect(fieldX - 68, H - 38, 62, 18)];
  nickLabel.alignment = NSTextAlignmentRight;
  nickLabel.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  [v addSubview:nickLabel];

  NSBox* line = [[NSBox alloc] initWithFrame:NSMakeRect(0, H - kHeader, W, 1)];
  line.boxType = NSBoxSeparator;
  line.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [v addSubview:line];

  NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, kFooter, W, H - kHeader - kFooter)];
  scroll.hasVerticalScroller = YES;
  scroll.hasHorizontalScroller = NO;   // the columns always fit the window
  scroll.horizontalScrollElasticity = NSScrollElasticityNone;
  scroll.borderType = NSNoBorder;
  scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  self.serverScroll = scroll;
  self.live = [NSMutableDictionary dictionary];
  self.liveTime = [NSMutableDictionary dictionary];
  self.querier = [[SaifQuerier alloc] initWithHandler:^(NSString* address, SaifQueryResult* r) { [self queryDone:address result:r]; }];
  scroll.contentView.postsBoundsChangedNotifications = YES;
  [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(tableScrolled:) name:NSViewBoundsDidChangeNotification object:scroll.contentView];
  self.favorites = [NSMutableDictionary dictionary];
  for (id e in [NSUserDefaults.standardUserDefaults arrayForKey:kFavoritesKey]) {
    if ([e isKindOfClass:NSDictionary.class] && json_string(e[@"address"]).length) self.favorites[e[@"address"]] = e;
  }
  self.serverTable = [[NSTableView alloc] initWithFrame:scroll.bounds];
  self.serverTable.dataSource = self;
  self.serverTable.delegate = self;
  self.serverTable.rowHeight = 24;
  self.serverTable.intercellSpacing = NSMakeSize(8, 0);   // column widths below exclude this gap
  self.serverTable.usesAlternatingRowBackgroundColors = YES;
  self.serverTable.allowsColumnReordering = NO;
  self.serverTable.style = NSTableViewStyleFullWidth;
  self.serverTable.columnAutoresizingStyle = NSTableViewUniformColumnAutoresizingStyle;
  NSMenu* rowMenu = [[NSMenu alloc] initWithTitle:@""];
  rowMenu.delegate = self;
  self.serverTable.menu = rowMenu;
  self.serverTable.target = self;
  self.serverTable.doubleAction = @selector(connectSelected:);
  // Every column except the lock icon shrinks and grows with the window; the minimums add up to less than the window's minimum width.
  struct Col { NSString* ident; NSString* title; CGFloat width; CGFloat minWidth; BOOL sortable; };
  const Col cols[] = {
    {@"flags", @"", 40, 40, NO},   // favorite star, then password lock
    {@"name", @"Name", 320, 140, NO},
    {@"players", @"Players", 90, 76, YES},
    {@"ping", @"Ping", 72, 56, NO},
    {@"mode", @"Mode", 180, 90, NO},
    {@"language", @"Language", 110, 70, NO},
    {@"version", @"Version", 130, 80, NO},
  };
  for (const Col& c : cols) {
    NSTableColumn* tc = [[NSTableColumn alloc] initWithIdentifier:c.ident];
    tc.title = c.title;
    tc.width = c.width;
    tc.minWidth = c.minWidth;
    if (c.minWidth == c.width) tc.maxWidth = c.width;
    tc.resizingMask = c.minWidth == c.width ? NSTableColumnNoResizing : NSTableColumnAutoresizingMask;
    if (c.sortable) tc.sortDescriptorPrototype = [NSSortDescriptor sortDescriptorWithKey:@"playerCount" ascending:NO];
    [self.serverTable addTableColumn:tc];
  }
  scroll.documentView = self.serverTable;
  self.serverTable.autoresizingMask = NSViewWidthSizable;   // the table (and its columns) always match the window width
  self.serverTable.frame = NSMakeRect(0, 0, scroll.contentSize.width, 0);
  [self.serverTable sizeToFit];
  [v addSubview:scroll];
  // Fullest servers first, like the open.mp launcher.
  self.serverTable.sortDescriptors = @[ [NSSortDescriptor sortDescriptorWithKey:@"playerCount" ascending:NO] ];

  self.mpStatusLabel = [self label:@"" size:11 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(16, 6, 100, 16)];
  [v addSubview:self.mpStatusLabel];
  // "<status> · powered by <link>": the label is sized to its text and the link sits right after it (see setMPStatus:).
  self.mpPoweredLink = [[[SaifLinkButton alloc] initWithFrame:NSMakeRect(116, 6, 130, 16)] autorelease];
  self.mpPoweredLink.bordered = NO;
  self.mpPoweredLink.alignment = NSTextAlignmentLeft;
  self.mpPoweredLink.attributedTitle = [[[NSAttributedString alloc] initWithString:@"saif-runtime.github.io" attributes:@{NSFontAttributeName : [NSFont systemFontOfSize:11], NSForegroundColorAttributeName : NSColor.secondaryLabelColor}] autorelease];
  self.mpPoweredLink.toolTip = @"Open the Saif website";
  self.mpPoweredLink.target = self;
  self.mpPoweredLink.action = @selector(openWebsite:);
  [v addSubview:self.mpPoweredLink];
  [self setMPStatus:@""];

  // Bottom right: the selected SA-MP client and a cog that opens the multiplayer settings.
  self.sampCog = [NSButton buttonWithTitle:@"" image:[NSImage imageWithSystemSymbolName:@"gearshape" accessibilityDescription:@"Multiplayer settings"] target:self action:@selector(openMultiplayerSettings:)];
  self.sampCog.bordered = NO;
  self.sampCog.contentTintColor = NSColor.tertiaryLabelColor;
  self.sampCog.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:12 weight:NSFontWeightRegular];
  self.sampCog.toolTip = @"Multiplayer settings";
  self.sampCog.frame = NSMakeRect(W - 16 - 18, 5, 18, 18);
  self.sampCog.autoresizingMask = NSViewMinXMargin;
  [v addSubview:self.sampCog];
  self.sampLabel = [self label:@"" size:11 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(W - 16 - 18 - 6 - 100, 6, 100, 16)];
  self.sampLabel.alignment = NSTextAlignmentRight;
  self.sampLabel.autoresizingMask = NSViewMinXMargin;
  [v addSubview:self.sampLabel];
  SaifSampClients.shared.isGameRunning = ^BOOL { return self.gameTask.isRunning; };
  [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(updateSampFooter) name:SaifSampClientsDidChange object:nil];
  [self updateSampFooter];
  [self.mpWindow center];
}

- (void)updateSampFooter {
  if (!self.sampLabel) return;
  NSString* text = SaifSampClients.shared.footerText;
  self.sampLabel.stringValue = text;
  CGFloat w = ceil([text sizeWithAttributes:@{NSFontAttributeName : self.sampLabel.font}].width) + 4;
  NSRect f = self.sampLabel.frame;
  CGFloat right = self.sampCog.frame.origin.x - 6;
  f.size.width = w;
  f.origin.x = right - w;
  self.sampLabel.frame = f;
}

- (void)openMultiplayerSettings:(id)sender {
  if (!self.sampSettings) self.sampSettings = [[[SaifSampSettings alloc] init] autorelease];
  [self.sampSettings presentOnWindow:self.mpWindow];
}

- (void)openMultiplayer:(id)sender {
  if (!self.mpWindow) [self buildMultiplayer];
  [self.window orderOut:nil];
  [self.mpWindow makeKeyAndOrderFront:nil];
  [self applySort];   // shows the favorites right away
  if (!self.servers && !self.fetching) [self fetchServers];
  [SaifSampClients.shared refreshAndEnsureSelected];   // the first time: downloads the latest SA-MP client
}

- (void)backToMain:(id)sender {
  [self.querier request:@[]];   // drop what has not started
  [self.mpWindow orderOut:nil];
  [self.window makeKeyAndOrderFront:nil];
}

// Refresh starts from scratch: every ping is cleared (they pop up again as the queries come back) and the cache is ignored once.
- (void)refreshServers:(id)sender {
  if (self.fetching) return;
  [self.querier request:@[]];   // drop queries that have not started
  [self.live removeAllObjects];
  [self.liveTime removeAllObjects];
  for (SaifServer* s in self.shownServers) {
    s.pingMs = 0;
    s.live = NO;
    s.unreachable = NO;
  }
  [self.serverTable reloadDataForRowIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.shownServers.count)] columnIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.serverTable.numberOfColumns)]];   // keeps the selection
  self.forceNextQuery = YES;
  [self fetchServers];
}

// Footer text; "powered by <website link>" always follows it.
- (void)setMPStatus:(NSString*)text {
  self.mpStatusLabel.stringValue = text.length ? [text stringByAppendingString:@" · powered by"] : @"powered by";
  CGFloat w = ceil([self.mpStatusLabel.stringValue sizeWithAttributes:@{NSFontAttributeName : self.mpStatusLabel.font}].width) + 4;
  NSRect f = self.mpStatusLabel.frame;
  f.size.width = w;
  self.mpStatusLabel.frame = f;
  NSRect l = self.mpPoweredLink.frame;
  l.origin.x = f.origin.x + w;
  self.mpPoweredLink.frame = l;
}

// Footer text for the loaded list (empty before the first successful load).
- (NSString*)serverCountText {
  if (!self.servers) return @"";
  NSInteger players = 0;
  for (SaifServer* s in self.servers) players += s.playerCount;
  NSNumberFormatter* nf = [[NSNumberFormatter new] autorelease];
  nf.numberStyle = NSNumberFormatterDecimalStyle;
  return [NSString stringWithFormat:@"%@ servers · %@ players online", [nf stringFromNumber:@(self.servers.count)], [nf stringFromNumber:@(players)]];
}

- (void)fetchServers {
  if (self.fetching) return;
  self.fetching = YES;
  self.refreshButton.enabled = NO;
  [self setTableBusy:YES];
  [self setMPStatus:@"Loading servers…"];
  NSURLSessionConfiguration* cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  cfg.timeoutIntervalForRequest = 20;
  cfg.timeoutIntervalForResource = 30;
  NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg];
  NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:getenv("SAIF_SERVER_LIST_URL") ? @(getenv("SAIF_SERVER_LIST_URL")) : kServerListURL]];
  [req setValue:@"saif-core/" SAIF_VERSION forHTTPHeaderField:@"User-Agent"];
  [[session dataTaskWithRequest:req completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
    NSMutableArray* list = nil;
    NSString* failure = nil;
    if (err) failure = err.localizedDescription;
    else if (!data.length || ![resp isKindOfClass:NSHTTPURLResponse.class] || ((NSHTTPURLResponse*)resp).statusCode != 200) failure = @"the server list service returned an error";
    else {
      id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
      if (![json isKindOfClass:NSArray.class]) failure = @"unexpected reply from the server list service";
      else {
        list = [NSMutableArray arrayWithCapacity:[json count]];
        for (id item in json) {
          id core = [item isKindOfClass:NSDictionary.class] ? item[@"core"] : nil;
          if (![core isKindOfClass:NSDictionary.class] || !json_string(core[@"ip"]).length) continue;
          SaifServer* s = [[SaifServer new] autorelease];
          s.address = json_string(core[@"ip"]);
          s.hostname = one_line(json_string(core[@"hn"]));
          s.gameMode = one_line(json_string(core[@"gm"]));
          s.language = one_line(json_string(core[@"la"]));
          s.version = one_line(json_string(core[@"vn"]));
          s.playerCount = json_int(core[@"pc"]);
          s.maxPlayers = json_int(core[@"pm"]);
          s.hasPassword = json_bool(core[@"pa"]);
          s.usingOmp = json_bool(core[@"omp"]);
          repair_server_text(s);
          [list addObject:s];
        }
      }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      self.fetching = NO;
      self.refreshButton.enabled = YES;
      [self setTableBusy:NO];
      if (failure) {
        [self setMPStatus:[self serverCountText]];   // no notice: favorites and added servers just carry on
        [self scheduleQuery];   // favorites and visible rows can still be asked directly
        return;
      }
      self.servers = list;
      [self refreshFavoriteRecords];
      [self applySort];
      [self setMPStatus:[self serverCountText]];
    });
  }] resume];
  [session finishTasksAndInvalidate];
}

// ---- Add a server by address (e.g. one that is not publicly listed): it becomes a favorite without list data ----

- (void)showAddServer:(id)sender {
  if (self.mpWindow.attachedSheet) return;
  NSWindow* sheet = [[[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 420, 210) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
  sheet.releasedWhenClosed = NO;
  NSView* v = sheet.contentView;
  [v addSubview:[self label:@"Add server" size:17 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(24, 164, 372, 24)]];
  NSTextField* body = [self label:@"Add a server that is not publicly listed. It is saved to your favorites." size:13 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(24, 126, 372, 34)];
  body.maximumNumberOfLines = 2;
  body.lineBreakMode = NSLineBreakByWordWrapping;
  body.preferredMaxLayoutWidth = 372;
  [v addSubview:body];
  self.addServerField = [NSTextField textFieldWithString:@""];
  self.addServerField.placeholderString = @"hostname:port";
  self.addServerField.frame = NSMakeRect(24, 92, 372, 28);
  self.addServerField.delegate = self;
  [v addSubview:self.addServerField];
  self.addServerHint = [self label:@"Example: 127.0.0.1:7777" size:12 weight:NSFontWeightRegular color:NSColor.tertiaryLabelColor frame:NSMakeRect(24, 66, 372, 18)];
  [v addSubview:self.addServerHint];
  NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(cancelAddServer:)];
  cancel.frame = NSMakeRect(212, 20, 84, 32);
  cancel.keyEquivalent = @"\033";
  [v addSubview:cancel];
  self.addServerButton = [NSButton buttonWithTitle:@"Add" target:self action:@selector(confirmAddServer:)];
  self.addServerButton.frame = NSMakeRect(304, 20, 92, 32);
  self.addServerButton.keyEquivalent = @"\r";
  self.addServerButton.enabled = NO;
  [v addSubview:self.addServerButton];
  sheet.initialFirstResponder = self.addServerField;
  self.addSheet = sheet;
  [self.mpWindow beginSheet:sheet completionHandler:nil];
}

- (void)addServerFieldChanged {
  NSString* text = [self.addServerField.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  NSString* error = nil;
  BOOL valid = parse_server_address(text, &error) != nil;
  self.addServerButton.enabled = valid;
  if (!text.length || valid) {
    self.addServerHint.stringValue = @"Example: 127.0.0.1:7777";
    self.addServerHint.textColor = NSColor.tertiaryLabelColor;
  } else {
    self.addServerHint.stringValue = error;
    self.addServerHint.textColor = NSColor.systemRedColor;
  }
}

- (void)cancelAddServer:(id)sender {
  [self.mpWindow endSheet:self.addSheet];
  self.addSheet = nil;
}

- (void)confirmAddServer:(id)sender {
  NSString* error = nil;
  NSString* address = parse_server_address(self.addServerField.stringValue, &error);
  if (!address) return;
  [self cancelAddServer:nil];
  if (!self.favorites[address]) {
    SaifServer* listed = nil;
    for (SaifServer* s in self.servers) if ([s.address isEqual:address]) { listed = s; break; }
    self.favorites[address] = listed ? [self favoriteRecord:listed]   // already in the public list: a normal favorite
                                     : @{@"address" : address, @"hostname" : [NSString stringWithFormat:@"No information (%@)", address], @"gameMode" : @"-", @"language" : @"-", @"version" : @"-",
                                         @"maxPlayers" : @0, @"hasPassword" : @NO, @"usingOmp" : @NO, @"manual" : @YES};
    [self saveFavorites];
  }
  [self applySort];
  NSUInteger idx = [self.shownServers indexOfObjectPassingTest:^BOOL(SaifServer* s, NSUInteger i, BOOL* stop) { return [s.address isEqual:address]; }];
  if (idx == NSNotFound) return;
  [self.serverTable selectRowIndexes:[NSIndexSet indexSetWithIndex:idx] byExtendingSelection:NO];
  [self.serverTable scrollRowToVisible:idx];
}

// ---- Live data (UDP) ----
// The public list is only a cache, so the table asks servers directly, but sparingly: favorites (incl. manual ones), the selected
// server and the rows currently on screen, once the table has been still for a moment, and never the same server twice within 30 s
// (10 s for the selected one). Refresh asks again regardless. Nothing is polled in the background.

- (void)applyLive:(SaifServer*)s {
  id l = self.live[s.address];
  if (!l) return;
  if (l == NSNull.null) {
    s.unreachable = YES;
    s.live = NO;
    s.pingMs = 0;
    return;
  }
  SaifQueryResult* r = l;
  s.unreachable = NO;
  s.live = YES;
  s.pingMs = r.ping;
  s.playerCount = r.players;
  s.maxPlayers = r.maxPlayers;
  s.hasPassword = r.password;
  if (s.manual || r.textIsUTF8) {   // the server's own strings are live; when they are not UTF-8 they are guesses, so the list's (better decoded) ones stay
    if (r.hostname.length) s.hostname = one_line(r.hostname);
    if (r.gameMode.length) s.gameMode = one_line(r.gameMode);
    if (r.language.length) s.language = one_line(r.language);
  }
}

- (void)queryDone:(NSString*)address result:(SaifQueryResult*)r {
  self.live[address] = r ?: (id)NSNull.null;
  self.liveTime[address] = @(CFAbsoluteTimeGetCurrent());
  NSNumber* row = self.rowOfAddress[address];
  if (!row || row.integerValue >= (NSInteger)self.shownServers.count) return;
  SaifServer* s = self.shownServers[row.integerValue];
  [self applyLive:s];
  if (r && [self isFavorite:s]) {   // keep what is saved for favorites current (a manual server gets its real name here)
    NSDictionary* rec = [self favoriteRecord:s];
    if (![self.favorites[s.address] isEqual:rec]) {
      self.favorites[s.address] = rec;
      [self saveFavorites];
    }
  }
  // Updated in place: the table is not re-sorted under the user's cursor.
  [self.serverTable reloadDataForRowIndexes:[NSIndexSet indexSetWithIndex:row.integerValue] columnIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.serverTable.numberOfColumns)]];
}

- (void)tableScrolled:(NSNotification*)n { [self scheduleQuery]; }

- (void)scheduleQuery {
  [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(queryVisibleRows) object:nil];
  [self performSelector:@selector(queryVisibleRows) withObject:nil afterDelay:0.3 inModes:@[ NSRunLoopCommonModes ]];
}

- (void)queryVisibleRows {
  if (!self.mpWindow.isVisible || !self.shownServers.count) return;
  BOOL force = self.forceNextQuery;
  self.forceNextQuery = NO;
  CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
  NSMutableArray* want = [NSMutableArray array];
  NSMutableSet* seen = [NSMutableSet set];
  auto consider = ^(NSInteger row, NSTimeInterval ttl) {
    if (row < 0 || row >= (NSInteger)self.shownServers.count) return;
    NSString* address = ((SaifServer*)self.shownServers[row]).address;
    if ([seen containsObject:address]) return;
    [seen addObject:address];
    NSNumber* t = self.liveTime[address];
    if (!force && t && now - t.doubleValue < ttl) return;
    [want addObject:address];
  };
  consider(self.serverTable.selectedRow, kSelectedQueryTTL);
  for (NSInteger i = 0; i < (NSInteger)self.shownServers.count && [self isFavorite:self.shownServers[i]]; i++) consider(i, kQueryTTL);   // favorites are pinned on top
  NSRange vis = [self.serverTable rowsInRect:self.serverScroll.contentView.bounds];
  for (NSUInteger i = vis.location; i < NSMaxRange(vis); i++) consider(i, kQueryTTL);
  [self.querier request:want];
}

// Greys the table out while a refresh is running.
- (void)setTableBusy:(BOOL)busy {
  [NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
    ctx.duration = 0.2;
    self.serverScroll.animator.alphaValue = busy ? 0.35 : 1.0;
  }];
  self.serverTable.enabled = !busy;
}

- (BOOL)isFavorite:(SaifServer*)s { return self.favorites[s.address] != nil; }

- (NSDictionary*)favoriteRecord:(SaifServer*)s {
  return @{@"address" : s.address, @"hostname" : s.hostname, @"gameMode" : s.gameMode, @"language" : s.language, @"version" : s.version,
           @"maxPlayers" : @(s.maxPlayers), @"hasPassword" : @(s.hasPassword), @"usingOmp" : @(s.usingOmp), @"manual" : @(s.manual)};
}

// Written on every change (and flushed) so favorites survive a quit or crash right after.
- (void)saveFavorites {
  [NSUserDefaults.standardUserDefaults setObject:self.favorites.allValues forKey:kFavoritesKey];
  [NSUserDefaults.standardUserDefaults synchronize];
}

// Keeps the stored copy of each favorite current with the latest list.
- (void)refreshFavoriteRecords {
  BOOL changed = NO;
  for (SaifServer* s in self.servers) {
    if (!self.favorites[s.address]) continue;
    NSDictionary* rec = [self favoriteRecord:s];
    if ([self.favorites[s.address] isEqual:rec]) continue;
    self.favorites[s.address] = rec;
    changed = YES;
  }
  if (changed) [self saveFavorites];
}

- (void)toggleFavorite:(SaifServer*)s {
  if (![self isFavorite:s]) {
    self.favorites[s.address] = [self favoriteRecord:s];
    [self saveFavorites];
    [self applySort];
    return;
  }
  if (self.mpWindow.attachedSheet) return;
  NSAlert* a = [[[NSAlert alloc] init] autorelease];
  a.messageText = @"Remove from favorites?";
  a.informativeText = s.manual ? [NSString stringWithFormat:@"“%@” was added manually and is not in the public list, so removing it deletes it from the table.", s.hostname]
                               : [NSString stringWithFormat:@"“%@” will no longer be pinned to the top of the list.", s.hostname];
  NSButton* remove = [a addButtonWithTitle:@"Remove"];
  remove.hasDestructiveAction = YES;
  [a addButtonWithTitle:@"Cancel"];
  [a beginSheetModalForWindow:self.mpWindow completionHandler:^(NSModalResponse r) {
    if (r != NSAlertFirstButtonReturn) return;
    [self.favorites removeObjectForKey:s.address];
    [self saveFavorites];
    [self applySort];
  }];
}

- (void)toggleFavoriteSelected:(id)sender {
  NSInteger row = self.serverTable.selectedRow;
  if (row >= 0 && row < (NSInteger)self.shownServers.count) [self toggleFavorite:self.shownServers[row]];
}

- (void)toggleFavoriteFromMenu:(id)sender {
  if (self.menuRow >= 0 && self.menuRow < (NSInteger)self.shownServers.count) [self toggleFavorite:self.shownServers[self.menuRow]];
}

// Table rows: the fetched list plus any favorite the list lacks, in the table's sort order with favorites pinned on top.
- (void)applySort {
  NSInteger sel = self.serverTable.selectedRow;
  NSString* keep = sel >= 0 && sel < (NSInteger)self.shownServers.count ? ((SaifServer*)self.shownServers[sel]).address : nil;

  NSMutableArray* all = [NSMutableArray arrayWithArray:self.servers];
  NSMutableSet* listed = [NSMutableSet set];
  for (SaifServer* s in self.servers) [listed addObject:s.address];
  for (NSString* address in self.favorites) {
    if ([listed containsObject:address]) continue;
    NSDictionary* d = self.favorites[address];
    SaifServer* s = [[SaifServer new] autorelease];
    s.address = address;
    s.hostname = json_string(d[@"hostname"]);
    s.gameMode = json_string(d[@"gameMode"]);
    s.language = json_string(d[@"language"]);
    s.version = json_string(d[@"version"]);
    s.maxPlayers = json_int(d[@"maxPlayers"]);
    s.hasPassword = json_bool(d[@"hasPassword"]);
    s.usingOmp = json_bool(d[@"usingOmp"]);
    s.manual = json_bool(d[@"manual"]);
    repair_server_text(s);
    s.offline = self.servers != nil && !s.manual;   // before the first fetch nothing is known to be offline; manual servers have no list data to be missing from
    [all addObject:s];
  }
  for (SaifServer* s in all) [self applyLive:s];
  NSArray* sorted = [all sortedArrayUsingDescriptors:self.serverTable.sortDescriptors];
  NSMutableArray* rows = [NSMutableArray arrayWithCapacity:sorted.count];
  for (SaifServer* s in sorted) if ([self isFavorite:s]) [rows addObject:s];
  for (SaifServer* s in sorted) if (![self isFavorite:s]) [rows addObject:s];
  self.shownServers = rows;
  NSMutableDictionary* index = [NSMutableDictionary dictionaryWithCapacity:rows.count];
  for (NSUInteger i = 0; i < rows.count; i++) index[((SaifServer*)rows[i]).address] = @(i);
  self.rowOfAddress = index;
  [self.serverTable reloadData];
  if (keep) {
    NSUInteger idx = [rows indexOfObjectPassingTest:^BOOL(SaifServer* s, NSUInteger i, BOOL* stop) { return [s.address isEqual:keep]; }];
    if (idx != NSNotFound) {
      [self.serverTable selectRowIndexes:[NSIndexSet indexSetWithIndex:idx] byExtendingSelection:NO];
      [self.serverTable scrollRowToVisible:idx];
    }
  }
  [self updateServerActions];
  [self scheduleQuery];
}

- (void)updateServerActions {
  NSInteger row = self.serverTable.selectedRow;
  BOOL selected = row >= 0 && row < (NSInteger)self.shownServers.count;
  BOOL fav = selected && [self isFavorite:self.shownServers[row]];
  self.connectButton.enabled = selected;
  self.favoriteButton.enabled = selected;
  NSString* tip = fav ? @"Remove from favorites" : @"Add to favorites";
  self.favoriteButton.image = [NSImage imageWithSystemSymbolName:fav ? @"star.slash" : @"star" accessibilityDescription:tip];
  self.favoriteButton.toolTip = tip;
}

// Right-click menu on a server row (same as the open.mp launcher's "Copy Server Info").
- (void)menuNeedsUpdate:(NSMenu*)menu {
  [menu removeAllItems];
  NSInteger row = self.serverTable.clickedRow;
  self.menuRow = row;
  if (row < 0 || row >= (NSInteger)self.shownServers.count) return;
  [self.serverTable selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:NO];
  BOOL fav = [self isFavorite:self.shownServers[row]];
  struct Item { NSString* title; NSString* symbol; SEL action; };
  const Item items[] = {
    {@"Connect", @"play.fill", @selector(connectFromMenu:)},
    {fav ? @"Remove from Favorites" : @"Add to Favorites", fav ? @"star.slash" : @"star", @selector(toggleFavoriteFromMenu:)},
    {@"Player List", @"person.2", @selector(showPlayerList:)},
    {@"Copy Server Info", @"doc.on.doc", @selector(copyServerInfo:)},
  };
  for (const Item& i : items) {
    NSMenuItem* mi = [menu addItemWithTitle:i.title action:i.action keyEquivalent:@""];
    mi.target = self;
    mi.image = [NSImage imageWithSystemSymbolName:i.symbol accessibilityDescription:nil];
  }
}

- (void)copyServerInfo:(id)sender {
  if (self.menuRow < 0 || self.menuRow >= (NSInteger)self.shownServers.count) return;
  SaifServer* s = self.shownServers[self.menuRow];
  // Same fields and order as the open.mp launcher, which writes 9999 when a server has no ping.
  NSString* info = [NSString stringWithFormat:@"HostName: %@\nAddress: %@\nPlayers: %d / %d\nPing: %d\nMode: %@\nLanguage: %@\nUsing open.mp: %@",
                                              s.hostname, s.address, s.playerCount, s.maxPlayers, s.pingMs > 0 ? s.pingMs : 9999, s.gameMode, s.language, s.usingOmp ? @"Yes" : @"No"];
  [NSPasteboard.generalPasteboard clearContents];
  [NSPasteboard.generalPasteboard setString:info forType:NSPasteboardTypeString];
}

- (void)tableViewSelectionDidChange:(NSNotification*)n {
  [self updateServerActions];
  [self scheduleQuery];
}

// ---- Player list (UDP client list query) ----

- (void)showPlayerList:(id)sender {
  if (self.mpWindow.attachedSheet || self.menuRow < 0 || self.menuRow >= (NSInteger)self.shownServers.count) return;
  SaifServer* s = self.shownServers[self.menuRow];
  NSWindow* sheet = [[[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 420, 420) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
  sheet.releasedWhenClosed = NO;
  NSView* v = sheet.contentView;
  [v addSubview:[self label:@"Player list" size:17 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(24, 374, 372, 24)]];
  NSString* name = one_line(s.hostname).length ? one_line(s.hostname) : s.address;
  self.playersSubtitle = [self label:name size:13 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(24, 350, 372, 18)];
  self.playersSubtitle.lineBreakMode = NSLineBreakByTruncatingTail;
  [v addSubview:self.playersSubtitle];

  self.playersSource = [SaifPlayerSource new];
  NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(24, 64, 372, 276)];
  scroll.hasVerticalScroller = YES;
  scroll.borderType = NSBezelBorder;
  NSTableView* t = [[NSTableView alloc] initWithFrame:scroll.bounds];
  t.dataSource = self.playersSource;
  t.usesAlternatingRowBackgroundColors = YES;
  t.allowsColumnReordering = NO;
  t.allowsColumnResizing = NO;
  t.allowsMultipleSelection = YES;
  t.columnAutoresizingStyle = NSTableViewFirstColumnOnlyAutoresizingStyle;
  NSTableColumn* nameCol = [[NSTableColumn alloc] initWithIdentifier:@"name"];
  nameCol.title = @"Name";
  nameCol.width = 260;
  NSTableColumn* scoreCol = [[NSTableColumn alloc] initWithIdentifier:@"score"];
  scoreCol.title = @"Score";
  scoreCol.width = 80;
  scoreCol.minWidth = 80;
  scoreCol.maxWidth = 80;
  [scoreCol.dataCell setAlignment:NSTextAlignmentRight];
  [scoreCol.headerCell setAlignment:NSTextAlignmentRight];
  [t addTableColumn:nameCol];
  [t addTableColumn:scoreCol];
  scroll.documentView = t;
  scroll.hidden = YES;
  [v addSubview:scroll];
  self.playersTable = t;
  self.playersScroll = scroll;

  self.playersStatus = [self label:@"" size:13 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(40, 180, 340, 40)];
  self.playersStatus.alignment = NSTextAlignmentCenter;
  self.playersStatus.maximumNumberOfLines = 2;
  self.playersStatus.lineBreakMode = NSLineBreakByWordWrapping;
  self.playersStatus.hidden = YES;
  [v addSubview:self.playersStatus];
  self.playersSpinner = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(194, 190, 32, 32)];
  self.playersSpinner.style = NSProgressIndicatorStyleSpinning;
  [self.playersSpinner startAnimation:nil];
  [v addSubview:self.playersSpinner];

  NSButton* close = [NSButton buttonWithTitle:@"Close" target:self action:@selector(closePlayerList:)];
  close.frame = NSMakeRect(304, 20, 92, 32);
  close.keyEquivalent = @"\r";
  [v addSubview:close];
  self.playersSheet = sheet;
  [self.mpWindow beginSheet:sheet completionHandler:nil];

  NSUInteger request = ++self.playersRequest;
  [SaifQuerier fetchPlayers:s.address completion:^(NSArray<NSDictionary*>* players) {
    if (request != self.playersRequest || !self.playersSheet) return;
    [self.playersSpinner stopAnimation:nil];
    self.playersSpinner.hidden = YES;
    if (!players) {
      self.playersStatus.stringValue = @"The server did not send a player list.\nServers with many players often don't.";
      self.playersStatus.hidden = NO;
      return;
    }
    self.playersSource.players = [players sortedArrayUsingComparator:^NSComparisonResult(NSDictionary* a, NSDictionary* b) {
      return [b[@"score"] compare:a[@"score"]];
    }];
    self.playersSubtitle.stringValue = [NSString stringWithFormat:@"%@ \u2013 %lu player%@", name, (unsigned long)players.count, players.count == 1 ? @"" : @"s"];
    if (!players.count) {
      self.playersStatus.stringValue = @"No players online.";
      self.playersStatus.hidden = NO;
      return;
    }
    [self.playersTable reloadData];
    self.playersScroll.hidden = NO;
  }];
}

- (void)closePlayerList:(id)sender {
  self.playersRequest++;
  [self.mpWindow endSheet:self.playersSheet];
  self.playersSheet = nil;
}

// ---- Connecting ----

- (void)connectSelected:(id)sender {
  NSInteger row = self.serverTable.clickedRow >= 0 && sender == self.serverTable ? self.serverTable.clickedRow : self.serverTable.selectedRow;
  if (row < 0 || row >= (NSInteger)self.shownServers.count) return;
  [self connectToServer:self.shownServers[row]];
}

- (void)connectFromMenu:(id)sender {
  if (self.menuRow < 0 || self.menuRow >= (NSInteger)self.shownServers.count) return;
  [self connectToServer:self.shownServers[self.menuRow]];
}

- (void)connectToServer:(SaifServer*)s {
  if (self.mpWindow.attachedSheet || !self.multiplayerButton.enabled) return;
  if (self.gameTask.isRunning) {
    NSAlert* a = [NSAlert new];
    a.messageText = @"The game is already running";
    a.informativeText = @"Close the running game before connecting to another server.";
    [a addButtonWithTitle:@"OK"];
    [a beginSheetModalForWindow:self.mpWindow completionHandler:nil];
    return;
  }
  if (!getenv("GTA_SAMP_DIR")) {   // a development override skips the managed client
    NSString *dir = nil, *shared = nil, *problem = nil;
    if (![SaifSampClients.shared prepareLaunch:&dir shared:&shared error:&problem]) {
      NSAlert* a = [NSAlert new];
      a.messageText = @"The SA-MP client isn't ready";
      a.informativeText = problem ?: @"";
      [a addButtonWithTitle:@"OK"];
      [a beginSheetModalForWindow:self.mpWindow completionHandler:nil];
      return;
    }
  }
  // SA-MP's own rules for names: 3-20 characters from this set.
  NSString* nick = [self.nicknameField.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
  NSCharacterSet* allowed = [NSCharacterSet characterSetWithCharactersInString:@"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789[]().$@_="];
  if (nick.length < 3 || nick.length > 20 || [nick rangeOfCharacterFromSet:allowed.invertedSet].location != NSNotFound) {
    NSAlert* a = [NSAlert new];
    a.messageText = @"Choose a nickname";
    a.informativeText = @"A nickname is 3 to 20 characters: letters, numbers and [ ] ( ) . $ @ _ =";
    [a addButtonWithTitle:@"OK"];
    [a beginSheetModalForWindow:self.mpWindow completionHandler:^(NSModalResponse r) { [self.mpWindow makeFirstResponder:self.nicknameField]; }];
    return;
  }
  if (s.hasPassword) [self askPasswordFor:s];
  else [self launchMultiplayer:s password:nil nickname:nick];
}

- (void)askPasswordFor:(SaifServer*)s {
  self.pendingServer = s;
  NSWindow* sheet = [[[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 420, 190) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
  sheet.releasedWhenClosed = NO;
  NSView* v = sheet.contentView;
  [v addSubview:[self label:@"Password required" size:17 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(24, 144, 372, 24)]];
  NSTextField* body = [self label:[NSString stringWithFormat:@"%@ is password protected.", one_line(s.hostname).length ? one_line(s.hostname) : s.address] size:13 weight:NSFontWeightRegular color:NSColor.secondaryLabelColor frame:NSMakeRect(24, 106, 372, 34)];
  body.maximumNumberOfLines = 2;
  body.lineBreakMode = NSLineBreakByTruncatingTail;
  [v addSubview:body];
  self.passwordField = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(24, 72, 372, 28)];
  self.passwordField.placeholderString = @"Password";
  self.passwordField.delegate = self;
  [v addSubview:self.passwordField];
  NSButton* cancel = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(cancelPassword:)];
  cancel.frame = NSMakeRect(212, 20, 84, 32);
  cancel.keyEquivalent = @"\033";
  [v addSubview:cancel];
  NSButton* go = [NSButton buttonWithTitle:@"Connect" target:self action:@selector(confirmPassword:)];
  go.frame = NSMakeRect(304, 20, 92, 32);
  go.keyEquivalent = @"\r";
  [v addSubview:go];
  sheet.initialFirstResponder = self.passwordField;
  self.passwordSheet = sheet;
  [self.mpWindow beginSheet:sheet completionHandler:nil];
}

- (void)cancelPassword:(id)sender {
  [self.mpWindow endSheet:self.passwordSheet];
  self.passwordSheet = nil;
  self.passwordField = nil;
  self.pendingServer = nil;
}

- (void)confirmPassword:(id)sender {
  SaifServer* s = self.pendingServer;
  NSString* pw = self.passwordField.stringValue;
  if (!pw.length) return;
  [self cancelPassword:nil];
  [self launchMultiplayer:s password:pw nickname:[self.nicknameField.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet]];
}

// The game runs as its own process (this executable with the game folder as argument, which skips the launcher), so the server list stays open
// and a crash or exit of the game does not affect it. The runtime reads the GTA_SAMP* variables when it starts (samp.cpp).
- (void)launchMultiplayer:(SaifServer*)s password:(NSString*)pw nickname:(NSString*)nick {
  NSMutableDictionary* env = [NSProcessInfo.processInfo.environment mutableCopy];
  env[@"GTA_SAMP"] = s.address;
  env[@"GTA_SAMP_NAME"] = nick;
  if (pw.length) env[@"GTA_SAMP_PASS"] = pw;
  else [env removeObjectForKey:@"GTA_SAMP_PASS"];
  if (!getenv("GTA_CODEPAGE")) {   // the text encoding the server writes in: from its name and language, else the Mac's language
    NSString* text = [NSString stringWithFormat:@"%@ %@", s.hostname ?: @"", s.gameMode ?: @""];
    uint32_t cp = gta::codepage_for_text(text.UTF8String ?: "", s.language.UTF8String ?: "");
    env[@"GTA_CODEPAGE"] = [NSString stringWithFormat:@"%u", cp ? cp : gta::codepage_for_system()];
  }
  if (!getenv("GTA_SAMP_DIR")) {   // checked again right before starting: the files may have changed since the Connect click
    NSString *dir = nil, *shared = nil, *problem = nil;
    if (![SaifSampClients.shared prepareLaunch:&dir shared:&shared error:&problem]) {
      NSAlert* a = [NSAlert new];
      a.messageText = @"The SA-MP client isn't ready";
      a.informativeText = problem ?: @"";
      [a addButtonWithTitle:@"OK"];
      [a beginSheetModalForWindow:self.mpWindow completionHandler:nil];
      return;
    }
    env[@"GTA_SAMP_DIR"] = dir;
    env[@"GTA_SAMP_SHARED_DIR"] = shared;
  }
  NSTask* t = [NSTask new];
  t.executableURL = NSBundle.mainBundle.executableURL;
  t.arguments = @[ self.gameDir ];
  t.environment = env;
  t.terminationHandler = ^(NSTask* done) {
    dispatch_async(dispatch_get_main_queue(), ^{ if (self.gameTask == done) self.gameTask = nil;
      if (self.connectingSheet) { [self.mpWindow endSheet:self.connectingSheet]; self.connectingSheet = nil; } });
  };
  NSError* err = nil;
  if (![t launchAndReturnError:&err]) {
    NSAlert* a = [NSAlert new];
    a.messageText = @"Couldn't start the game";
    a.informativeText = err.localizedDescription ?: @"";
    [a addButtonWithTitle:@"OK"];
    [a beginSheetModalForWindow:self.mpWindow completionHandler:nil];
    return;
  }
  self.gameTask = t;
  [self showConnectingFor:s];
}

// The game window takes 1-2 s to appear; a small sheet with a spinner shows the click registered (also blocks a second click).
- (void)showConnectingFor:(SaifServer*)s {
  if (self.connectingSheet) return;
  NSWindow* sheet = [[[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 220, 70) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO] autorelease];
  sheet.releasedWhenClosed = NO;
  NSView* v = sheet.contentView;
  NSProgressIndicator* spin = [[[NSProgressIndicator alloc] initWithFrame:NSMakeRect(24, 19, 32, 32)] autorelease];
  spin.style = NSProgressIndicatorStyleSpinning;
  [v addSubview:spin];
  [spin startAnimation:nil];
  [v addSubview:[self label:@"Connecting…" size:15 weight:NSFontWeightSemibold color:NSColor.labelColor frame:NSMakeRect(70, 24, 130, 22)]];
  self.connectingSheet = sheet;
  [self.mpWindow beginSheet:sheet completionHandler:nil];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    if (self.connectingSheet != sheet) return;
    [self.mpWindow endSheet:sheet];
    self.connectingSheet = nil;
  });
}

- (NSInteger)numberOfRowsInTableView:(NSTableView*)tv { return self.shownServers.count; }

- (void)tableView:(NSTableView*)tv sortDescriptorsDidChange:(NSArray*)old { [self applySort]; }

- (NSView*)tableView:(NSTableView*)tv viewForTableColumn:(NSTableColumn*)col row:(NSInteger)row {
  if (row < 0 || row >= (NSInteger)self.shownServers.count) return nil;
  SaifServer* s = self.shownServers[row];
  NSString* ident = col.identifier;
  if ([ident isEqual:@"flags"]) {
    NSView* cell = [tv makeViewWithIdentifier:ident owner:self];
    if (!cell) {
      cell = [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 40, 24)] autorelease];
      cell.identifier = ident;
      for (int i = 0; i < 2; i++) {   // tag 1: star (fixed slot), tag 2: lock (fixed slot)
        NSImageView* iv = [[[NSImageView alloc] initWithFrame:NSMakeRect(i ? 22 : 4, 5, 14, 14)] autorelease];
        iv.tag = i + 1;
        iv.imageScaling = NSImageScaleProportionallyDown;
        iv.contentTintColor = i ? NSColor.secondaryLabelColor : [NSColor colorWithSRGBRed:1.0 green:0.78 blue:0.0 alpha:1.0];
        [cell addSubview:iv];
      }
    }
    ((NSImageView*)[cell viewWithTag:1]).image = [self isFavorite:s] ? [NSImage imageWithSystemSymbolName:@"star.fill" accessibilityDescription:@"Favorite"] : nil;
    ((NSImageView*)[cell viewWithTag:2]).image = s.hasPassword ? [NSImage imageWithSystemSymbolName:@"lock.fill" accessibilityDescription:@"Password protected"] : nil;
    return cell;
  }
  if ([ident isEqual:@"name"]) {
    SaifNameCell* c = [tv makeViewWithIdentifier:ident owner:self];
    if (!c) {
      c = [[[SaifNameCell alloc] initWithFrame:NSMakeRect(0, 0, 320, 24)] autorelease];
      c.identifier = ident;
    }
    [c setName:s.hostname unreachable:s.unreachable];
    c.toolTip = [NSString stringWithFormat:@"%@\n%@", s.hostname, s.address];
    return c;
  }
  if ([ident isEqual:@"ping"]) {
    SaifPingCell* c = [tv makeViewWithIdentifier:ident owner:self];
    if (!c) {
      c = [[[SaifPingCell alloc] initWithFrame:NSMakeRect(0, 0, 72, 24)] autorelease];
      c.identifier = ident;
    }
    c.pingMs = s.pingMs;
    c.toolTip = s.pingMs > 0 ? [NSString stringWithFormat:@"%d ms", s.pingMs] : nil;
    return c;
  }
  NSTextField* t = [tv makeViewWithIdentifier:ident owner:self];
  if (!t) {
    t = [NSTextField labelWithString:@""];
    t.identifier = ident;
    t.lineBreakMode = NSLineBreakByTruncatingTail;
  }
  NSString* text = @"";
  NSColor* color = NSColor.secondaryLabelColor;
  NSTextAlignment align = NSTextAlignmentLeft;
  if ([ident isEqual:@"players"]) {
    BOOL unknown = ((s.offline || s.manual) && !s.live) || s.unreachable;
    text = unknown ? @"–" : [NSString stringWithFormat:@"%d / %d", s.playerCount, s.maxPlayers];
    color = s.unreachable ? NSColor.tertiaryLabelColor : NSColor.labelColor;
    align = NSTextAlignmentCenter;
  }
  else if ([ident isEqual:@"mode"]) text = s.gameMode;
  else if ([ident isEqual:@"language"]) text = s.language;
  else if ([ident isEqual:@"version"]) text = s.version;
  t.stringValue = text;
  t.textColor = color;
  t.alignment = align;
  return t;
}

- (void)controlTextDidChange:(NSNotification*)n {
  if (n.object == self.addServerField) { [self addServerFieldChanged]; return; }
  if (n.object != self.nicknameField) return;
  NSString* nick = self.nicknameField.stringValue;
  if (nick.length > kMaxNicknameLength) {
    nick = [nick substringToIndex:kMaxNicknameLength];
    self.nicknameField.stringValue = nick;
  }
  [NSUserDefaults.standardUserDefaults setObject:nick forKey:kNicknameKey];
}

- (void)windowWillClose:(NSNotification*)n {
  if (!self.started) [NSApp stop:nil];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)app { return NO; }

@end

static void install_menu() {
  NSString* name = NSProcessInfo.processInfo.processName;
  NSMenu* bar = [NSMenu new];
  NSMenuItem* appItem = [NSMenuItem new];
  [bar addItem:appItem];
  NSMenu* m = [NSMenu new];
  [m addItemWithTitle:[@"About " stringByAppendingString:name] action:@selector(showAbout:) keyEquivalent:@""];
  [m addItemWithTitle:@"Check for Updates…" action:@selector(checkForUpdates:) keyEquivalent:@""];
  [m addItem:NSMenuItem.separatorItem];
  [m addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
  [m addItem:NSMenuItem.separatorItem];
  [m addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
  appItem.submenu = m;
  NSMenuItem* fileItem = [NSMenuItem new];
  [bar addItem:fileItem];
  NSMenu* f = [[NSMenu alloc] initWithTitle:@"File"];
  [f addItemWithTitle:@"Open Saves & Settings Folder" action:@selector(openSaves:) keyEquivalent:@""];
  [f addItemWithTitle:@"Open Camera Gallery Folder" action:@selector(openGallery:) keyEquivalent:@""];
  [f addItemWithTitle:@"Open Saif Data Folder" action:@selector(openDataFolder:) keyEquivalent:@""];
  fileItem.submenu = f;
  // Without an Edit menu the text fields get no Cmd+X/C/V/A/Z (AppKit routes them through menu key equivalents).
  NSMenuItem* editItem = [NSMenuItem new];
  [bar addItem:editItem];
  NSMenu* e = [[NSMenu alloc] initWithTitle:@"Edit"];
  [e addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
  [[e addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"] setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagShift];
  [e addItem:NSMenuItem.separatorItem];
  [e addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
  [e addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
  [e addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
  [e addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
  editItem.submenu = e;
  NSMenuItem* helpItem = [NSMenuItem new];
  [bar addItem:helpItem];
  NSMenu* h = [[NSMenu alloc] initWithTitle:@"Help"];
  [h addItemWithTitle:@"Saif Website" action:@selector(openWebsite:) keyEquivalent:@""];
  [h addItem:NSMenuItem.separatorItem];
  [h addItemWithTitle:@"Copy Diagnostics" action:@selector(copyDiagnostics:) keyEquivalent:@""];
  [h addItemWithTitle:@"Show Log in Finder" action:@selector(showLog:) keyEquivalent:@""];
  [h addItemWithTitle:@"Report an Issue…" action:@selector(reportIssue:) keyEquivalent:@""];
  helpItem.submenu = h;
  NSApp.helpMenu = h;
  NSApp.mainMenu = bar;
}

namespace gta {

bool launcher_run(std::string& game_dir) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    install_menu();
    SaifLauncher* l = [SaifLauncher new];
    NSApp.delegate = l;
    [l build];
    [l startSparkle];
    [l.window makeKeyAndOrderFront:nil];
    if (getenv("SAIF_OPEN_MULTIPLAYER") && l.multiplayerButton.enabled) [l openMultiplayer:nil];   // testing aid
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp run];
    if (!l.started || !l.gameDir.length) return false;
    game_dir = l.gameDir.UTF8String;
    return true;
  }
}

}  // namespace gta
