#pragma once
// SA-MP client files: downloaded from the "samp-clients" GitHub release into ~/Library/Application Support/saif/samp, never bundled.
//   shared/             files common to every version (samp.saa, SAMP/*, fonts, bass.dll...)
//   versions/<id>/      samp.dll of one version
//   manifest.json       last good copy of the release manifest (works offline)
// Every download is checked against the manifest (size + sha256) and unpacked into a staging folder before it replaces anything.
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

extern NSNotificationName const SaifSampClientsDidChange;   // posted on the main thread whenever anything below changes

@interface SaifSampClients : NSObject
+ (instancetype)shared;

@property(readonly, copy) NSString* selectedId;      // nil until a version was installed and chosen
@property(readonly, copy) NSString* latestId;        // from the manifest; nil before it was ever loaded
@property(readonly) NSArray<NSString*>* listedIds;   // manifest order, plus installed versions the manifest no longer lists
@property(readonly) BOOL busy;                       // a download/install is running
@property(readonly, copy) NSString* busyId;
@property(readonly) double progress;                 // 0...1 of the running install
@property(readonly, copy) NSString* installError;    // last install failure, cleared by the next attempt
@property(readonly, copy) NSString* manifestError;   // last failure to load the version list
@property(readonly) BOOL loadingManifest;
@property(copy) BOOL (^isGameRunning)(void);         // shared files are not replaced under a running game

- (BOOL)isInstalled:(NSString*)ident;                // files present and the right size (cheap)
- (BOOL)isTested:(NSString*)ident;
- (uint64_t)downloadSizeFor:(NSString*)ident;        // bytes still to download to use `ident` (0 when installed or unknown)

// The multiplayer window was opened: load the manifest (at most every 10 minutes), then make sure the selected version is installed;
// the first time that is the latest version.
- (void)refreshAndEnsureSelected;
- (void)retry;                                       // reload the manifest regardless of age
- (void)choose:(NSString*)ident;                     // select an installed version, or download it and select it when done

// Footer text, e.g. "Selected: SA-MP 0.3.7-R5" or "Downloading SA-MP 0.3.7-R5… 42%".
- (NSString*)footerText;
// Full integrity check of what the game is about to load. On success the two folders to pass to the runtime.
- (BOOL)prepareLaunch:(NSString**)dir shared:(NSString**)shared error:(NSString**)error;
- (BOOL)prepareLatestSynchronously:(NSString**)dir shared:(NSString**)shared error:(NSString**)error;   // development runs, see samp.cpp
- (void)revealInFinder;
@end

// "Multiplayer settings" sheet: the version switcher.
@interface SaifSampSettings : NSObject
- (void)presentOnWindow:(NSWindow*)window;
@end
