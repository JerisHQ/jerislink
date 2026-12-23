// Temporary, for this branch's CI only, never merged.
//
// Something to point at: the main display (one without hardware is added and
// made the main one when a size is given) under a black window with two white
// bands, one across and one down. The edge of each band that faces away from
// the middle of the display is the pointer, so a picture of the display shows
// where the pointer is, to a fraction of a pixel.
//
//   stage main | stage <width> <height> <hidpi 0|1> [<width> <height>]...
//                                       (pixels; the other sizes: modes to change to, not HiDPI)
//   prints  ready points=<w>x<h> pixels=<w>x<h>
//   stdin   where                ->  where <x> <y>      (points from the top left)
//           mode <width> <height>  ->  ready ...
//   and for every click and scroll it gets:  event <name> <x> <y> window=<0|1> waited=<ms>
//                                       (from the time in the event, when it was posted, to here)
//
//   clang -fobjc-arc stage.m -o stage -framework AppKit -framework CoreGraphics

#import <AppKit/AppKit.h>
#import <stdatomic.h>

// Private CoreGraphics classes for a display without hardware, as Chromium's
// tests use them. Looked up by name, so nothing links against them.
@interface CGVirtualDisplayDescriptor : NSObject
@property(nonatomic) unsigned int vendorID;
@property(nonatomic) unsigned int productID;
@property(nonatomic) unsigned int serialNum;
@property(nonatomic) unsigned int serialNumber;
@property(strong, nonatomic) NSString *name;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) unsigned int maxPixelsWide;
@property(nonatomic) unsigned int maxPixelsHigh;
@property(nonatomic) CGPoint redPrimary;
@property(nonatomic) CGPoint greenPrimary;
@property(nonatomic) CGPoint bluePrimary;
@property(nonatomic) CGPoint whitePoint;
@property(strong, nonatomic) id queue;
@end
@interface CGVirtualDisplayMode : NSObject
- (id)initWithWidth:(unsigned int)width height:(unsigned int)height refreshRate:(double)refreshRate;
@end
@interface CGVirtualDisplaySettings : NSObject
@property(strong, nonatomic) NSArray *modes;
@property(nonatomic) unsigned int hiDPI;
@property(nonatomic) unsigned int rotation;
@end
@interface CGVirtualDisplay : NSObject
@property(readonly, nonatomic) unsigned int displayID;
- (id)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(id)settings;
@end

/// Clicks and scrolls as they arrive, before a window is found for them.
static void Say(NSEvent *event) {
  const char *name;
  switch (event.type) {
    case NSEventTypeLeftMouseDown: name = "down"; break;
    case NSEventTypeLeftMouseUp: name = "up"; break;
    case NSEventTypeRightMouseDown: name = "right-down"; break;
    case NSEventTypeRightMouseUp: name = "right-up"; break;
    case NSEventTypeScrollWheel: name = "scroll"; break;
    default: return;
  }
  CGPoint at = event.CGEvent ? CGEventGetLocation(event.CGEvent) : CGPointMake(-1, -1);
  printf("event %s %.4f %.4f window=%d waited=%.0f\n", name, at.x, at.y, event.window != nil,
         (NSProcessInfo.processInfo.systemUptime - event.timestamp) * 1000);
}

static void Pump(double seconds) {
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
  do {
    @autoreleasepool {
      NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                          untilDate:[NSDate dateWithTimeIntervalSinceNow:0.008]
                                             inMode:NSDefaultRunLoopMode
                                            dequeue:YES];
      if (event) {
        Say(event);
        [NSApp sendEvent:event];
      }
    }
  } while ([end timeIntervalSinceNow] > 0);
}

static CGVirtualDisplay *AddDisplay(int width, int height, BOOL hiDPI, int others, const int *other) {
  Class descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor"), displayClass = NSClassFromString(@"CGVirtualDisplay");
  Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings"), modeClass = NSClassFromString(@"CGVirtualDisplayMode");
  if (!descriptorClass || !displayClass || !settingsClass || !modeClass) return nil;
  CGVirtualDisplayDescriptor *d = [[descriptorClass alloc] init];
  d.queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
  d.name = [NSString stringWithFormat:@"Stage %dx%d", width, height];
  d.whitePoint = CGPointMake(0.3125, 0.3291);
  d.bluePrimary = CGPointMake(0.1494, 0.0557);
  d.greenPrimary = CGPointMake(0.2559, 0.6983);
  d.redPrimary = CGPointMake(0.6797, 0.3203);
  int wide = width, high = height;
  for (int i = 0; i < others; i++) {
    wide = MAX(wide, other[2 * i]);
    high = MAX(high, other[2 * i + 1]);
  }
  d.maxPixelsWide = (unsigned int)wide;
  d.maxPixelsHigh = (unsigned int)high;
  int ppi = hiDPI ? 220 : 110;
  d.sizeInMillimeters = CGSizeMake(25.4 * width / ppi, 25.4 * height / ppi);
  d.vendorID = 505;
  d.productID = 0;
  // One number for each size: macOS gives a display it knows the mode it had last.
  unsigned int serial = (unsigned int)width << 16 | (unsigned int)height << 1 | (hiDPI ? 1 : 0);
  d.serialNum = serial;
  if ([d respondsToSelector:@selector(setSerialNumber:)]) d.serialNumber = serial;
  CGVirtualDisplay *display = [[displayClass alloc] initWithDescriptor:d];
  if (!display) return nil;
  CGVirtualDisplaySettings *settings = [[settingsClass alloc] init];
  settings.hiDPI = hiDPI ? 1 : 0;
  settings.rotation = 0;
  NSMutableArray *modes = [NSMutableArray array];
  [modes addObject:[[modeClass alloc] initWithWidth:(unsigned int)(hiDPI ? width / 2 : width)
                                             height:(unsigned int)(hiDPI ? height / 2 : height)
                                        refreshRate:60]];
  for (int i = 0; i < others; i++) {
    [modes addObject:[[modeClass alloc] initWithWidth:(unsigned int)other[2 * i] height:(unsigned int)other[2 * i + 1] refreshRate:60]];
  }
  settings.modes = modes;
  return [display applySettings:settings] ? display : nil;
}

/// The menu bar's display, where the host captures and the helper points.
static BOOL MakeMain(CGDirectDisplayID wanted) {
  CGDirectDisplayID online[16];
  uint32_t count = 0;
  CGDisplayConfigRef change = NULL;
  if (CGGetOnlineDisplayList(16, online, &count) != kCGErrorSuccess) return NO;
  if (CGBeginDisplayConfiguration(&change) != kCGErrorSuccess) return NO;
  CGConfigureDisplayOrigin(change, wanted, 0, 0);
  int32_t x = (int32_t)CGDisplayBounds(wanted).size.width;
  for (uint32_t i = 0; i < count; i++) {
    if (online[i] == wanted) continue;
    CGConfigureDisplayOrigin(change, online[i], x, 0);
    x += (int32_t)CGDisplayBounds(online[i]).size.width;
  }
  return CGCompleteDisplayConfiguration(change, kCGConfigureForSession) == kCGErrorSuccess;
}

/// Another resolution for the main display, as System Settings does it (width
/// and height in pixels; a HiDPI mode has half as many points).
static BOOL SetMode(size_t width, size_t height, BOOL hiDPI) {
  CGDirectDisplayID main = CGMainDisplayID();
  NSDictionary *all = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
  NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(main, (__bridge CFDictionaryRef)all));
  for (id each in modes) {
    CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
    if (CGDisplayModeGetPixelWidth(mode) == width && CGDisplayModeGetPixelHeight(mode) == height &&
        CGDisplayModeGetWidth(mode) == (hiDPI ? width / 2 : width)) {
      return CGDisplaySetDisplayMode(main, mode, NULL) == kCGErrorSuccess;
    }
  }
  for (id each in modes) {
    CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
    printf("has mode %zux%zu points %zux%zu\n", CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode),
           CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode));
  }
  return NO;
}

/// Puts the window over the whole main display and says how large that is.
static BOOL Cover(NSWindow *window) {
  CGDirectDisplayID main = CGMainDisplayID();
  NSScreen *screen = nil;
  for (int i = 0; i < 100 && screen == nil; i++) {
    CGSize size = CGDisplayBounds(main).size;
    for (NSScreen *s in NSScreen.screens) {
      if ([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == main && CGSizeEqualToSize(s.frame.size, size)) screen = s;
    }
    if (screen == nil) Pump(0.1);
  }
  if (screen == nil) {
    printf("failed: no screen for display %u\n", main);
    return NO;
  }
  [window setFrame:screen.frame display:YES];
  [window orderFrontRegardless];
  window.contentView.needsDisplay = YES;
  Pump(0.5);
  CGDisplayModeRef mode = CGDisplayCopyDisplayMode(main);
  printf("ready points=%.0fx%.0f pixels=%zux%zu\n", screen.frame.size.width, screen.frame.size.height,
         CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode));
  CGDisplayModeRelease(mode);
  return YES;
}

static CGPoint Pointer(void) {
  CGEventRef event = CGEventCreate(NULL);
  CGPoint at = CGEventGetLocation(event);
  CFRelease(event);
  return at;
}

@interface StageView : NSView
@property(nonatomic) CGPoint pointer;
@end

@implementation StageView
- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { return YES; }
- (void)drawRect:(NSRect)dirty {
  CGContextRef c = NSGraphicsContext.currentContext.CGContext;
  double w = self.bounds.size.width, h = self.bounds.size.height, band = 16;
  double x = self.pointer.x, y = self.pointer.y;
  CGContextSetShouldAntialias(c, true);
  CGContextSetGrayFillColor(c, 0, 1);
  CGContextFillRect(c, self.bounds);
  CGContextSetGrayFillColor(c, 1, 1);
  CGContextFillRect(c, CGRectMake(x < w / 2 ? x : x - band, 0, band, h));
  CGContextFillRect(c, CGRectMake(0, y < h / 2 ? y : y - band, w, band));
}
- (void)mouseDown:(NSEvent *)event {}
- (void)rightMouseDown:(NSEvent *)event {}
@end

static _Atomic unsigned wanted;  // the mode asked for: width << 16 | height

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    Pump(0.3);

    CGVirtualDisplay *added = nil;
    if (argc >= 4) {
      int other[8] = {0}, others = MIN((argc - 4) / 2, 4);
      for (int i = 0; i < 2 * others; i++) other[i] = atoi(argv[4 + i]);
      added = AddDisplay(atoi(argv[1]), atoi(argv[2]), atoi(argv[3]) != 0, others, other);
      if (!added) {
        printf("failed: no display added\n");
        return 1;
      }
      Pump(1);
      if (!MakeMain(added.displayID)) printf("the new display could not be made the main one\n");
      for (int i = 0; i < 50 && CGMainDisplayID() != added.displayID; i++) Pump(0.1);
      if (CGMainDisplayID() != added.displayID) {
        printf("failed: main display is %u, not %u\n", CGMainDisplayID(), added.displayID);
        return 1;
      }
      if (!SetMode((size_t)atoi(argv[1]), (size_t)atoi(argv[2]), atoi(argv[3]) != 0)) {
        printf("the first mode could not be set; the size below tells which one it has\n");
      }
      Pump(1);
    }

    NSRect whole = NSMakeRect(0, 0, 640, 480);
    StageView *view = [[StageView alloc] initWithFrame:whole];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:whole styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.level = CGShieldingWindowLevel();
    window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
    window.opaque = YES;
    window.hasShadow = NO;
    window.contentView = view;
    if (!Cover(window)) return 1;

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      char line[64];
      while (fgets(line, sizeof line, stdin)) {
        unsigned width, height;
        if (sscanf(line, "mode %u %u", &width, &height) == 2) {
          wanted = width << 16 | height;
          continue;
        }
        CGPoint at = Pointer();
        printf("where %.4f %.4f\n", at.x, at.y);
      }
      exit(0);
    });
    while (1) {
      unsigned next = atomic_exchange(&wanted, 0);
      if (next) {
        if (!SetMode(next >> 16, next & 0xffff, NO)) {
          printf("failed: the mode is not there\n");
          return 1;
        }
        if (!Cover(window)) return 1;
      }
      CGPoint at = Pointer();
      if (!CGPointEqualToPoint(at, view.pointer)) {
        view.pointer = at;
        view.needsDisplay = YES;
      }
      Pump(0.008);
    }
  }
}
