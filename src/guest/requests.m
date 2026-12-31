// SPDX-License-Identifier: GPL-3.0-or-later

// What the command line asks of iOS itself: which apps there are, and to open one. It runs in
// iDroid's installer, beside register_app.m, and sleeps until the host (src/wrappers/helper_host.cpp)
// asks. A request is the length of its words and these, each with a zero byte after it. An answer is
// its length, '+' or '-', and a text. Declares what it needs of iOS itself, so that no SDK is needed.
typedef signed char BOOL;
typedef unsigned char Byte;

__attribute__((objc_root_class)) @interface NSObject
@end
@interface NSString : NSObject
+ (NSString*)stringWithUTF8String:(const char*)text;
+ (NSString*)stringWithFormat:(NSString*)format, ...;
@property(readonly) const char* UTF8String;
@end
@interface NSConstantString : NSString
@end
@interface NSURL : NSObject
@property(readonly) NSString* path;
@end
@interface NSArray<T> : NSObject
@property(readonly) unsigned long count;
- (T)objectAtIndex:(unsigned long)index;
- (BOOL)containsObject:(id)object;
@end
@interface LSApplicationProxy : NSObject
@property(readonly) NSString *applicationIdentifier, *localizedName, *applicationType, *bundleExecutable;
@property(readonly) NSURL* bundleURL;
@property(readonly) NSArray<NSString*>* appTags;
@end
@interface LSApplicationWorkspace : NSObject
+ (LSApplicationWorkspace*)defaultWorkspace;
- (NSArray<LSApplicationProxy*>*)allInstalledApplications;
- (BOOL)openApplicationWithBundleID:(NSString*)app;
@end

extern Class objc_getClass(const char* name);
extern int open(const char* file, int flags, ...);
extern int close(int file);
extern long read(int file, void* to, unsigned long size);
extern long write(int file, const void* from, unsigned long size);
extern void* malloc(unsigned long size);
extern void* realloc(void* memory, unsigned long size);
extern void free(void* memory);
extern void* memcpy(void* to, const void* from, unsigned long size);
extern unsigned long strlen(const char* text);
extern int strcmp(const char* a, const char* b);
extern int pthread_create(void** thread, const void* attributes, void* (*run)(void*), void* argument);
extern int pthread_detach(void* thread);

enum { kLongestRequest = 4096 };

typedef struct {
  char* data;
  unsigned size, room;
} Text;

static void put(Text* to, NSString* text) {
  const char* const from = text.UTF8String;
  const unsigned size = from ? (unsigned)strlen(from) : 0;
  if (to->size + size > to->room) {
    to->room = (to->size + size) * 2;
    to->data = realloc(to->data, to->room);
  }
  memcpy(to->data + to->size, from, size);
  to->size += size;
}

// Lines of identifier, kind, program and name.
static BOOL list(LSApplicationWorkspace* workspace, Text* out) {
  NSArray<LSApplicationProxy*>* all = [workspace allInstalledApplications];
  for (unsigned long i = 0; i < all.count; ++i) {
    LSApplicationProxy* app = [all objectAtIndex:i];
    if ([app.appTags containsObject:@"hidden"] || !app.applicationIdentifier || !app.bundleExecutable) continue;
    put(out, [NSString stringWithFormat:@"%@\t%@\t%@/%@\t%@\n", app.applicationIdentifier, app.applicationType,
                                        app.bundleURL.path, app.bundleExecutable, app.localizedName]);
  }
  return 1;
}

static BOOL perform(const char* what, const char* app, Text* out) {
  LSApplicationWorkspace* workspace = [(id)objc_getClass("LSApplicationWorkspace") defaultWorkspace];
  if (!strcmp(what, "apps")) return list(workspace, out);
  if (!strcmp(what, "launch") && [workspace openApplicationWithBundleID:[NSString stringWithUTF8String:app]]) return 1;
  put(out, @"iOS did not open it: it may still be starting, or busy");
  return 0;
}

static BOOL transfer(int line, void* memory, unsigned long size, BOOL writes) {
  for (Byte* p = memory; size;) {
    const long n = writes ? write(line, p, size) : read(line, p, size);
    if (n <= 0) return 0;
    p += n;
    size -= (unsigned long)n;
  }
  return 1;
}

static BOOL serve(int line) {
  char request[kLongestRequest + 2];
  unsigned size;
  if (!transfer(line, &size, sizeof size, 0) || size > kLongestRequest || !transfer(line, request, size, 0)) return 0;
  request[size] = request[size + 1] = 0;  // there may be no second word
  Text answer = {malloc(kLongestRequest), 5, kLongestRequest};  // after the length and the sign
  @autoreleasepool {
    BOOL done = 0;
    @try {
      done = perform(request, request + strlen(request) + 1, &answer);
    } @catch (id exception) {  // another iOS may lack something of this
      put(&answer, [NSString stringWithFormat:@"iOS cannot do this: %@", exception]);
    }
    answer.data[4] = done ? '+' : '-';
  }
  const unsigned length = answer.size - 4;
  memcpy(answer.data, &length, sizeof length);
  const BOOL sent = transfer(line, answer.data, answer.size, 1);
  free(answer.data);
  return sent;
}

static void* run(void* unused) {
  const int kReadWrite = 2, kCloseOnExec = 0x1000000;
  // The host hangs up when an answer takes too long.
  for (int line; (line = open("/dev/ibolo64-requests", kReadWrite | kCloseOnExec)) >= 0; close(line))
    while (serve(line)) {}
  return unused;
}

// The installer starts itself with arguments for other work.
__attribute__((constructor)) static void start(int count) {
  void* thread;
  if (count == 1 && !pthread_create(&thread, 0, run, 0)) pthread_detach(thread);
}
