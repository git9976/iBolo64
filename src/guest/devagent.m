// SPDX-License-Identifier: GPL-3.0-or-later
//
// Density guest devagent daemon: runs inside iOS as user mobile (uid 501) without any Apple SDK.
// Pattern inspired by x86sim's host/openurl/own.m (GPL-3.0-or-later): drives FrontBoard and
// LaunchServices directly so the Windows host CLI can launch, terminate, list, and open URLs.
//
// Queue directory:   /private/var/mobile/Library/DensityDevAgent/queue
// Results directory: /private/var/mobile/Library/DensityDevAgent/results
// Each job file is a newline-separated command written atomically (renamed from *.part):
//   ping
//   listapps
//   launch\n<bundle-id>\n<url-or-empty>\n<wait-debugger:0|1>[\nenv:K=V...][\narg:VALUE...]
//   terminate\n<bundle-id>
//   openurl\n<url>
//   uninstall\n<bundle-id>

typedef signed char BOOL;
typedef void* dispatch_queue_t;
typedef void* dispatch_semaphore_t;
typedef unsigned long long dispatch_time_t;

@class NSString, NSArray, NSError;

__attribute__((objc_root_class)) @interface NSObject
+ (instancetype)alloc;
+ (instancetype)new;
- (instancetype)init;
- (BOOL)respondsToSelector:(SEL)sel;
- (NSString*)description;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char*)s;
+ (instancetype)stringWithFormat:(NSString*)fmt, ...;
- (const char*)UTF8String;
- (unsigned long)length;
- (BOOL)hasPrefix:(NSString*)prefix;
- (BOOL)hasSuffix:(NSString*)suffix;
- (BOOL)isEqualToString:(NSString*)other;
- (NSString*)substringFromIndex:(unsigned long)from;
- (NSString*)stringByAppendingPathComponent:(NSString*)comp;
- (NSArray*)componentsSeparatedByString:(NSString*)sep;
- (NSString*)stringByReplacingOccurrencesOfString:(NSString*)target withString:(NSString*)replacement;
+ (instancetype)stringWithContentsOfFile:(NSString*)path encoding:(unsigned long)enc error:(NSError**)err;
- (BOOL)writeToFile:(NSString*)path atomically:(BOOL)useAuxiliaryFile encoding:(unsigned long)enc error:(NSError**)err;
@end
@interface NSConstantString : NSString
@end
@interface NSError : NSObject
- (NSString*)localizedDescription;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString*)str;
- (NSString*)path;
- (NSString*)scheme;
@end
@interface NSNumber : NSObject
+ (instancetype)numberWithBool:(BOOL)v;
+ (instancetype)numberWithInt:(int)v;
@end
@interface NSArray<T> : NSObject
@property(readonly) unsigned long count;
- (T)objectAtIndex:(unsigned long)idx;
- (NSArray*)sortedArrayUsingSelector:(SEL)sel;
@end
@interface NSMutableArray : NSArray
+ (instancetype)array;
- (void)addObject:(id)obj;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id*)objects forKeys:(const id*)keys count:(unsigned long)count;
@end
@interface NSMutableDictionary : NSDictionary
+ (instancetype)dictionary;
- (void)setObject:(id)obj forKey:(id)key;
@end
@interface NSFileManager : NSObject
+ (NSFileManager*)defaultManager;
- (BOOL)createDirectoryAtPath:(NSString*)path withIntermediateDirectories:(BOOL)create attributes:(NSDictionary*)attrs error:(NSError**)err;
- (NSArray<NSString*>*)contentsOfDirectoryAtPath:(NSString*)path error:(NSError**)err;
- (BOOL)removeItemAtPath:(NSString*)path error:(NSError**)err;
- (BOOL)moveItemAtPath:(NSString*)src toPath:(NSString*)dst error:(NSError**)err;
@end
@interface LSApplicationProxy : NSObject
- (NSString*)bundleIdentifier;
- (NSString*)localizedName;
- (NSString*)shortVersionString;
- (NSString*)applicationType;
- (NSURL*)bundleURL;
- (NSURL*)dataContainerURL;
@end
@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (NSArray*)allInstalledApplications;
- (NSArray*)applicationsAvailableForHandlingURLScheme:(NSString*)scheme;
- (BOOL)unregisterApplication:(NSURL*)url;
@end
@interface FBSOpenApplicationOptions : NSObject
+ (instancetype)optionsWithDictionary:(NSDictionary*)dict;
@end
@interface FBSOpenApplicationService : NSObject
+ (instancetype)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString*)bundleID withOptions:(FBSOpenApplicationOptions*)options completion:(void (^)(id process, NSError* error))completion;
@end
@interface FBSSystemService : NSObject
+ (instancetype)sharedService;
- (void)terminateApplication:(NSString*)bundleID forReason:(long)reason andReport:(BOOL)report withDescription:(NSString*)desc;
@end
@interface BSProcessHandle : NSObject
- (int)pid;
@end

extern Class objc_getClass(const char* name);
extern dispatch_semaphore_t dispatch_semaphore_create(long value);
extern long dispatch_semaphore_signal(dispatch_semaphore_t dsema);
extern long dispatch_semaphore_wait(dispatch_semaphore_t dsema, dispatch_time_t timeout);
extern dispatch_time_t dispatch_time(dispatch_time_t when, long long delta);
extern unsigned usleep(unsigned useconds);
extern int strcmp(const char* a, const char* b);
extern char* strchr(const char* s, int c);
extern void NSLog(NSString* fmt, ...);

static const unsigned long kUTF8 = 4;
static const long long kNsecPerSec = 1000000000LL;

static NSString* sanitize(NSString* s) {
  if (!s) return @"";
  s = [s stringByReplacingOccurrencesOfString:@"\t" withString:@" "];
  s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
  return [s stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
}

static void write_result(NSString* results_dir, NSString* job, NSString* body) {
  NSString* tmp = [results_dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.part", job]];
  NSString* dst = [results_dir stringByAppendingPathComponent:job];
  [body writeToFile:tmp atomically:0 encoding:kUTF8 error:0];
  [[NSFileManager defaultManager] moveItemAtPath:tmp toPath:dst error:0];
}

static NSString* cmd_listapps(void) {
  Class wsCls = objc_getClass("LSApplicationWorkspace");
  if (!wsCls) return @"-no LSApplicationWorkspace\n";
  id ws = [wsCls defaultWorkspace];
  NSArray* apps = [ws allInstalledApplications];
  NSMutableArray* lines = [NSMutableArray array];
  for (unsigned long i = 0; i < apps.count; ++i) {
    id p = [apps objectAtIndex:i];
    NSString* bid = [p respondsToSelector:@selector(bundleIdentifier)] ? [p bundleIdentifier] : @"";
    if (!bid || !bid.length) continue;
    NSString* type = [p respondsToSelector:@selector(applicationType)] ? [p applicationType] : @"";
    NSString* name = [p respondsToSelector:@selector(localizedName)] ? [p localizedName] : @"";
    NSString* ver = [p respondsToSelector:@selector(shortVersionString)] ? [p shortVersionString] : @"";
    NSString* bpath = [p respondsToSelector:@selector(bundleURL)] ? [[p bundleURL] path] : @"";
    NSString* dpath = [p respondsToSelector:@selector(dataContainerURL)] ? [[p dataContainerURL] path] : @"";
    NSString* line = [NSString stringWithFormat:@"%@\t%@\t%@\t%@\t%@\t%@\n",
                                                sanitize(bid), sanitize(type), sanitize(name), sanitize(ver),
                                                sanitize(bpath), sanitize(dpath)];
    [lines addObject:line];
  }
  NSString* out = @"+";
  for (unsigned long i = 0; i < lines.count; ++i) {
    out = [NSString stringWithFormat:@"%@%@", out, [lines objectAtIndex:i]];
  }
  return out;
}

static NSString* cmd_launch(NSString* bid, NSString* url_str, BOOL wait_dbg, NSMutableArray* args, NSMutableDictionary* env) {
  Class svcCls = objc_getClass("FBSOpenApplicationService");
  Class optsCls = objc_getClass("FBSOpenApplicationOptions");
  if (!svcCls || !optsCls) return @"-no FrontBoardServices\n";

  NSMutableDictionary* dict = [NSMutableDictionary dictionary];
  [dict setObject:[NSNumber numberWithBool:1] forKey:@"__UnlockDevice"];
  [dict setObject:[NSNumber numberWithBool:0] forKey:@"__ActivateSuspended"];
  if (url_str && url_str.length) {
    NSURL* u = [NSURL URLWithString:url_str];
    if (u) [dict setObject:u forKey:@"__PayloadURL"];
  }
  if (wait_dbg) {
    [env setObject:@"wait" forKey:@"IBOLO64_DEBUG"];
    [env setObject:@"1" forKey:@"OS_ACTIVITY_DT_MODE"];
  }
  if (args.count) [dict setObject:args forKey:@"__Arguments"];
  if (env) [dict setObject:env forKey:@"__Environment"];

  id svc = [svcCls serviceWithDefaultShellEndpoint];
  id opts = [optsCls optionsWithDictionary:dict];
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block NSString* reply = @"-FrontBoard timed out\n";
  [svc openApplication:bid
           withOptions:opts
            completion:^(id process, NSError* error) {
              if (error) {
                NSString* msg = [error localizedDescription] ? [error localizedDescription] : [error description];
                reply = [NSString stringWithFormat:@"-%@\n", sanitize(msg)];
              } else {
                int pid = (process && [process respondsToSelector:@selector(pid)]) ? [process pid] : -1;
                reply = [NSString stringWithFormat:@"+%d\n", pid];
              }
              dispatch_semaphore_signal(done);
            }];
  dispatch_semaphore_wait(done, dispatch_time(0, 60LL * kNsecPerSec));
  return reply;
}

static NSString* cmd_terminate(NSString* bid) {
  Class cls = objc_getClass("FBSSystemService");
  if (!cls) return @"-no FBSSystemService\n";
  id svc = [cls sharedService];
  [svc terminateApplication:bid forReason:5 andReport:0 withDescription:@"density dev terminate"];
  return @"+ok\n";
}

static NSString* cmd_openurl(NSString* url_str) {
  NSURL* url = [NSURL URLWithString:url_str];
  if (!url || ![url scheme]) return @"-invalid URL\n";
  Class wsCls = objc_getClass("LSApplicationWorkspace");
  if (!wsCls) return @"-no LSApplicationWorkspace\n";
  id ws = [wsCls defaultWorkspace];
  NSArray* apps = [ws applicationsAvailableForHandlingURLScheme:[url scheme]];
  NSString* bid = 0;
  if (apps && apps.count) {
    id p = [apps objectAtIndex:0];
    bid = [p bundleIdentifier];
  }
  if (!bid) {
    NSString* scheme = [url scheme];
    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) bid = @"com.apple.mobilesafari";
  }
  if (!bid) return [NSString stringWithFormat:@"-no app handles scheme %@\n", sanitize([url scheme])];
  return cmd_launch(bid, url_str, 0, [NSMutableArray array], [NSMutableDictionary dictionary]);
}

static NSString* cmd_uninstall(NSString* bid) {
  Class wsCls = objc_getClass("LSApplicationWorkspace");
  if (!wsCls) return @"-no LSApplicationWorkspace\n";
  id ws = [wsCls defaultWorkspace];
  NSArray* apps = [ws allInstalledApplications];
  for (unsigned long i = 0; i < apps.count; ++i) {
    id p = [apps objectAtIndex:i];
    if ([bid isEqualToString:[p bundleIdentifier]]) {
      if ([[p applicationType] isEqualToString:@"System"]) return @"-cannot uninstall system app\n";
      NSURL* url = [p bundleURL];
      if (!url) return @"-no bundle URL\n";
      BOOL ok = [ws unregisterApplication:url];
      return ok ? [NSString stringWithFormat:@"+%@\n", sanitize([url path])] : @"-unregisterApplication failed\n";
    }
  }
  return @"-app not found\n";
}

static NSString* handle_job(NSString* text) {
  NSArray* lines = [text componentsSeparatedByString:@"\n"];
  if (!lines.count) return @"-empty job\n";
  NSString* op = [lines objectAtIndex:0];
  if ([op isEqualToString:@"ping"]) return @"+pong\n";
  if ([op isEqualToString:@"listapps"]) return cmd_listapps();
  if ([op isEqualToString:@"launch"] && lines.count >= 2) {
    NSString* bid = [lines objectAtIndex:1];
    NSString* url = lines.count >= 3 ? [lines objectAtIndex:2] : @"";
    BOOL wait_dbg = (lines.count >= 4 && [[lines objectAtIndex:3] isEqualToString:@"1"]);
    NSMutableArray* args = [NSMutableArray array];
    NSMutableDictionary* env = [NSMutableDictionary dictionary];
    for (unsigned long i = 4; i < lines.count; ++i) {
      NSString* line = [lines objectAtIndex:i];
      if ([line hasPrefix:@"arg:"]) {
        [args addObject:[line substringFromIndex:4]];
      } else if ([line hasPrefix:@"env:"]) {
        NSString* kv = [line substringFromIndex:4];
        const char* raw = [kv UTF8String];
        const char* eq = raw ? strchr(raw, '=') : 0;
        if (eq) {
          unsigned long pos = (unsigned long)(eq - raw);
          char kbuf[256];
          if (pos < sizeof kbuf) {
            for (unsigned long j = 0; j < pos; ++j) kbuf[j] = raw[j];
            kbuf[pos] = 0;
            NSString* k = [NSString stringWithUTF8String:kbuf];
            NSString* v = [NSString stringWithUTF8String:eq + 1];
            [env setObject:v forKey:k];
          }
        }
      }
    }
    return cmd_launch(bid, url, wait_dbg, args, env);
  }
  if ([op isEqualToString:@"terminate"] && lines.count >= 2) return cmd_terminate([lines objectAtIndex:1]);
  if ([op isEqualToString:@"openurl"] && lines.count >= 2) return cmd_openurl([lines objectAtIndex:1]);
  if ([op isEqualToString:@"uninstall"] && lines.count >= 2) return cmd_uninstall([lines objectAtIndex:1]);
  return [NSString stringWithFormat:@"-unknown command: %@\n", sanitize(op)];
}

int main(void) {
  NSString* base = @"/private/var/mobile/Library/DensityDevAgent";
  NSString* queue = [base stringByAppendingPathComponent:@"queue"];
  NSString* results = [base stringByAppendingPathComponent:@"results"];
  NSFileManager* fm = [NSFileManager defaultManager];
  [fm createDirectoryAtPath:queue withIntermediateDirectories:1 attributes:0 error:0];
  [fm createDirectoryAtPath:results withIntermediateDirectories:1 attributes:0 error:0];
  NSLog(@"density-devagent started");
  for (;;) {
    @autoreleasepool {
      NSArray<NSString*>* jobs = [[fm contentsOfDirectoryAtPath:queue error:0] sortedArrayUsingSelector:@selector(compare:)];
      for (unsigned long i = 0; i < jobs.count; ++i) {
        NSString* job = [jobs objectAtIndex:i];
        if ([job hasSuffix:@".part"] || [job hasPrefix:@"."]) continue;
        NSString* path = [queue stringByAppendingPathComponent:job];
        NSString* text = [NSString stringWithContentsOfFile:path encoding:kUTF8 error:0];
        [fm removeItemAtPath:path error:0];
        if (!text) continue;
        NSString* reply = handle_job(text);
        write_result(results, job, reply);
      }
    }
    usleep(200000);
  }
  return 0;
}
