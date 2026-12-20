#pragma once
// SA-MP / open.mp server query over UDP: "info" (name, players, mode, language) plus "ping", for the multiplayer server list.
#import <Foundation/Foundation.h>

@interface SaifQueryResult : NSObject
@property(nonatomic) int ping;   // milliseconds, at least 1
@property(nonatomic) BOOL password;
@property(nonatomic) int players;
@property(nonatomic) int maxPlayers;
@property(nonatomic, copy) NSString* hostname;
@property(nonatomic, copy) NSString* gameMode;
@property(nonatomic, copy) NSString* language;
@property(nonatomic) BOOL textIsUTF8;   // the three strings are valid UTF-8 (or ASCII), so they were not guessed
@end

// Cheap by design: one shared UDP socket, at most 16 servers in flight, one retry, nothing is polled on its own. The caller decides what is worth asking.
@interface SaifQuerier : NSObject
// Called on the main queue, once per requested address; `result` is nil when the server did not answer (after a retry) or could not be resolved.
- (instancetype)initWithHandler:(void (^)(NSString* address, SaifQueryResult* result))handler;
// Replaces the queue of not-yet-started queries with `addresses` ("host:port"). Queries already in flight carry on.
- (void)request:(NSArray<NSString*>*)addresses;
// One-off "client list" query (opcode 'c'): the players on a server right now. `players` is an array of @{@"name": NSString, @"score": NSNumber}, or nil when the
// server did not answer (servers with many players often ignore this opcode). Called on the main queue.
+ (void)fetchPlayers:(NSString*)address completion:(void (^)(NSArray<NSDictionary*>* players))completion;
@end
