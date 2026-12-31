// SPDX-License-Identifier: GPL-3.0-or-later

// An app to install (tests/app/build.ps1): shows how often it was opened, which it keeps in its
// preferences, and whether it can use the keychain. It writes that, too, for "ibolo64 launch ID --log".
// With CRASH it ends itself after some seconds. Declares what it needs of iOS itself, so that no SDK is
// needed.
typedef signed char BOOL;
typedef double CGFloat;
typedef struct { CGFloat x, y, width, height; } CGRect;
typedef const void* CFTypeRef;

__attribute__((objc_root_class)) @interface NSObject
+ (instancetype)alloc;
- (instancetype)init;
- (void)performSelector:(SEL)what withObject:(id)object afterDelay:(double)seconds;
@end
@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString*)format, ...;
@end
@interface NSConstantString : NSString
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id*)objects forKeys:(const id*)keys count:(unsigned long)count;
@end
@interface NSUserDefaults : NSObject
+ (NSUserDefaults*)standardUserDefaults;
- (long)integerForKey:(NSString*)key;
- (void)setInteger:(long)value forKey:(NSString*)key;
@end
@interface UIColor : NSObject
+ (UIColor*)whiteColor;
+ (UIColor*)systemGreenColor;
@end
@interface UIScreen : NSObject
+ (UIScreen*)mainScreen;
@property(readonly) CGRect bounds;
@end
@interface UIView : NSObject
- (instancetype)initWithFrame:(CGRect)frame;
@property(strong) UIColor* backgroundColor;
- (void)addSubview:(UIView*)view;
@end
@interface UILabel : UIView
@property(strong) NSString* text;
@property(strong) UIColor* textColor;
@property long textAlignment, numberOfLines;
@end
@interface UIViewController : NSObject
@property(strong) UIView* view;
@end
@interface UIWindow : UIView
@property(strong) UIViewController* rootViewController;
- (void)makeKeyAndVisible;
@end
@interface UIResponder : NSObject
@end

extern int printf(const char*, ...);
extern void abort(void);
extern void NSLog(NSString*, ...);
extern int UIApplicationMain(int, char**, NSString*, NSString*);
extern int SecItemAdd(CFTypeRef, CFTypeRef*);
extern CFTypeRef kSecClass, kSecClassGenericPassword, kSecAttrAccount, kSecAttrService;

@interface Delegate : UIResponder
@property(strong) UIWindow* window;
@end
@implementation Delegate
- (BOOL)application:(id)application didFinishLaunchingWithOptions:(id)options {
  NSUserDefaults* kept = [NSUserDefaults standardUserDefaults];
  long opened = [kept integerForKey:@"opened"] + 1;
  [kept setInteger:opened forKey:@"opened"];
  id keys[] = {(__bridge id)kSecClass, (__bridge id)kSecAttrAccount, (__bridge id)kSecAttrService};
  id values[] = {(__bridge id)kSecClassGenericPassword, @"account", @"service"};
  int status = SecItemAdd((__bridge CFTypeRef)[NSDictionary dictionaryWithObjects:values forKeys:keys count:3], 0);
  CGRect bounds = [UIScreen mainScreen].bounds;
  self.window = [[UIWindow alloc] initWithFrame:bounds];
  UIViewController* controller = [[UIViewController alloc] init];
  UILabel* label = [[UILabel alloc] initWithFrame:bounds];
  label.text = [NSString stringWithFormat:@"Installed app\nopened %ld times\nkeychain %d", opened, status];
  label.textColor = [UIColor whiteColor];
  label.backgroundColor = [UIColor systemGreenColor];
  label.textAlignment = 1;
  label.numberOfLines = 0;
  controller.view = label;
  self.window.rootViewController = controller;
  [self.window makeKeyAndVisible];
  printf("printed: opened %ld times\n", opened);
  NSLog(@"logged: keychain %d", status);
#ifdef CRASH
  [(NSObject*)self performSelector:@selector(crash) withObject:0 afterDelay:5];
#endif
  return 1;
}
- (void)crash { abort(); }
@end

int main(int argc, char** argv) { return UIApplicationMain(argc, argv, 0, @"Delegate"); }