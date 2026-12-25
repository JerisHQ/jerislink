// Shows windows of its own, captures them and writes down how long that took.
// What is measured and why: README.md. judge.mjs reads what this prints.
//
//   capture-cost <width> <height> <hidpi 0|1> [quick] [small]
//   capture-cost self-test | self-test-lock
//
// A display of that many pixels is added and made the main one. `quick` takes
// a few samples of everything, to see that the program works. `small` types
// into a window of just 1600x300 pixels. The self-tests capture nothing; the
// second one has to fail.
//
// Every line printed that starts with { is one JSON object:
//   machine, layers (A, time), rate (A, rate), update (B), done;
//   ended (B: how many pictures the capture of that source had delivered when
//   it was over);
//   late (when a layer came after the 2 s that counted; changes no value);
//   refused (macOS does not allow capturing), failed (the run broke off)

#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <mach/mach_time.h>
#import <sys/sysctl.h>

#import "shots.h"
#import "trim.h"

// MARK: output

static void Print(NSDictionary *line) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:line options:NSJSONWritingSortedKeys error:nil];
  @synchronized(NSApp) {
    fwrite(data.bytes, 1, data.length, stdout);
    fputc('\n', stdout);
    fflush(stdout);
  }
}

__attribute__((noreturn)) static void Fail(NSString *why) {
  Print(@{@"kind": @"failed", @"why": why});
  exit(1);
}

static double Ms(uint64_t ns) { return (double)ns / 1e6; }

static NSString *Sysctl(const char *name) {
  char value[256] = "";
  size_t size = sizeof value;
  return sysctlbyname(name, value, &size, NULL, 0) == 0 ? @(value) : @"";
}

/// The same places and pauses in every run.
static double Random(double from, double to) {
  static uint64_t state = 20261224;
  state = state * 6364136223846793005u + 1442695040888963407u;
  return from + (to - from) * (double)(state >> 40) / (double)(1 << 24);
}

static void Pause(double seconds) { [NSThread sleepForTimeInterval:seconds]; }

static void OnMain(void (^work)(void)) { dispatch_sync(dispatch_get_main_queue(), work); }

static uint64_t In(double seconds) { return Now() + (uint64_t)(seconds * 1e9); }

/// Whether it was signalled by `deadline`.
static BOOL Signalled(dispatch_semaphore_t semaphore, uint64_t deadline) {
  uint64_t now = Now();
  return dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, deadline > now ? (int64_t)(deadline - now) : 0)) == 0;
}

/// Whether everything handed to `queue` so far was worked off by `deadline`.
static BOOL Drained(dispatch_queue_t queue, uint64_t deadline) {
  dispatch_semaphore_t reached = dispatch_semaphore_create(0);
  dispatch_async(queue, ^{ dispatch_semaphore_signal(reached); });
  return Signalled(reached, deadline);
}

/// Pixels that cannot be locked cannot be read: the run does not count.
static void MustLock(CVReturn result) {
  if (result != kCVReturnSuccess) Fail([NSString stringWithFormat:@"a picture could not be locked: %d", result]);
}

// MARK: the display

// Private CoreGraphics classes for a display without hardware, as Chromium's
// tests use them. Looked up by name, so nothing links against them.
@interface CGVirtualDisplayDescriptor : NSObject
@property(nonatomic) unsigned int vendorID, productID, serialNum, serialNumber, maxPixelsWide, maxPixelsHigh;
@property(strong, nonatomic) NSString *name;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) CGPoint redPrimary, greenPrimary, bluePrimary, whitePoint;
@property(strong, nonatomic) id queue;
@end
@interface CGVirtualDisplayMode : NSObject
- (id)initWithWidth:(unsigned int)width height:(unsigned int)height refreshRate:(double)refreshRate;
@end
@interface CGVirtualDisplaySettings : NSObject
@property(strong, nonatomic) NSArray *modes;
@property(nonatomic) unsigned int hiDPI, rotation;
@end
@interface CGVirtualDisplay : NSObject
@property(readonly, nonatomic) unsigned int displayID;
- (id)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(id)settings;
@end

static void Pump(double seconds) {
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static CGVirtualDisplay *AddDisplay(unsigned width, unsigned height, BOOL hiDPI) {
  Class descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor"), displayClass = NSClassFromString(@"CGVirtualDisplay");
  Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings"), modeClass = NSClassFromString(@"CGVirtualDisplayMode");
  if (!descriptorClass || !displayClass || !settingsClass || !modeClass) return nil;
  CGVirtualDisplayDescriptor *d = [[descriptorClass alloc] init];
  d.queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
  d.name = @"Capture cost";
  d.whitePoint = CGPointMake(0.3125, 0.3291);
  d.bluePrimary = CGPointMake(0.1494, 0.0557);
  d.greenPrimary = CGPointMake(0.2559, 0.6983);
  d.redPrimary = CGPointMake(0.6797, 0.3203);
  d.maxPixelsWide = width;
  d.maxPixelsHigh = height;
  double ppi = hiDPI ? 220 : 110;
  d.sizeInMillimeters = CGSizeMake(25.4 * width / ppi, 25.4 * height / ppi);
  d.vendorID = 505;
  // One number for each size: macOS gives a display it knows the mode it had last.
  unsigned serial = width << 16 | height << 1 | (hiDPI ? 1 : 0);
  d.serialNum = serial;
  if ([d respondsToSelector:@selector(setSerialNumber:)]) d.serialNumber = serial;
  CGVirtualDisplay *display = [[displayClass alloc] initWithDescriptor:d];
  if (!display) return nil;
  CGVirtualDisplaySettings *settings = [[settingsClass alloc] init];
  settings.hiDPI = hiDPI ? 1 : 0;
  unsigned scale = hiDPI ? 2 : 1;
  settings.modes = @[[[modeClass alloc] initWithWidth:width / scale height:height / scale refreshRate:60]];
  return [display applySettings:settings] ? display : nil;
}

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

static void SetMode(CGDirectDisplayID display, size_t width, size_t height, BOOL hiDPI) {
  NSDictionary *all = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
  NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(display, (__bridge CFDictionaryRef)all));
  for (id each in modes) {
    CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
    if (CGDisplayModeGetPixelWidth(mode) == width && CGDisplayModeGetPixelHeight(mode) == height &&
        CGDisplayModeGetWidth(mode) == (hiDPI ? width / 2 : width)) {
      CGDisplaySetDisplayMode(display, mode, NULL);
      return;
    }
  }
}

// MARK: the windows

static double refreshes;  // of the desktop's moving square; main thread

/// One colour, and a white square that takes a step in every screen refresh.
@interface Moving : NSView
@property(strong, nonatomic) CADisplayLink *link;
@property(nonatomic) NSRect lane, square;
@property(nonatomic) BOOL counts;
- (void)move:(BOOL)on;
@end

@implementation Moving
- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return YES; }
- (void)move:(BOOL)on {
  [self.link invalidate];
  self.link = on ? [self displayLinkWithTarget:self selector:@selector(step:)] : nil;
  [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)step:(CADisplayLink *)link {
  if (self.counts) refreshes++;
  double side = self.lane.size.width, way = (self.lane.size.height - side) * (1 + sin(link.timestamp * 6)) / 2;
  NSRect old = self.square;
  self.square = NSMakeRect(self.lane.origin.x, self.lane.origin.y + way, side, side);
  [self setNeedsDisplayInRect:old];
  [self setNeedsDisplayInRect:self.square];
}
- (void)drawSquare {
  [NSColor.whiteColor setFill];
  NSRectFill(self.square);
}
@end

@interface Desktop : Moving
@end
@implementation Desktop
- (void)drawRect:(NSRect)dirty {
  [[NSColor colorWithSRGBRed:0 green:80 / 255.0 blue:200 / 255.0 alpha:1] setFill];
  NSRectFill(dirty);
  [self drawSquare];
}
@end

static const NSRect kMarkAt = {{40, 40}, {60, 60}};  // the magenta square, in the window's content, points

@interface Dragged : Moving
@end
@implementation Dragged
- (void)drawRect:(NSRect)dirty {
  [NSColor.whiteColor setFill];
  NSRectFill(self.bounds);
  [[NSColor colorWithSRGBRed:1 green:0 blue:1 alpha:1] setFill];
  NSRectFill(kMarkAt);
  NSString *text = @"The quick brown fox jumps over the lazy dog.\nAnd again.\nAnd once more, in a longer line than before.";
  [text drawAtPoint:NSMakePoint(130, 40) withAttributes:@{NSFontAttributeName: [NSFont systemFontOfSize:15],
                                                          NSForegroundColorAttributeName: NSColor.blackColor}];
  [NSColor.blackColor setFill];
  NSRectFill(self.square);
}
@end

/// Text that grows by one character at a time.
@interface Page : NSView
@property(nonatomic) int typed;
@property(nonatomic) NSSize redraw;  // points: what one character marks as changed
@end
@implementation Page
- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return YES; }
- (void)type {
  self.typed++;
  [self setNeedsDisplayInRect:NSMakeRect(0, 0, self.redraw.width, self.redraw.height)];
}
- (void)drawRect:(NSRect)dirty {
  static NSString *const words = @"the quick brown fox jumps over the lazy dog and packs my box with five dozen jugs of wine ";
  [NSColor.whiteColor setFill];
  NSRectFill(self.bounds);
  NSDictionary *look = @{NSFontAttributeName: [NSFont monospacedSystemFontOfSize:14 weight:NSFontWeightRegular],
                         NSForegroundColorAttributeName: NSColor.blackColor};
  double wide = [@"x" sizeWithAttributes:look].width, high = 20;
  int columns = (int)((self.redraw.width - 24) / wide), rows = (int)((self.redraw.height - 12) / high);
  int page = columns * rows, from = self.typed / page * page;
  for (int i = from; i < self.typed; i += columns) {
    NSMutableString *line = [NSMutableString string];
    for (int k = i; k < MIN(i + columns, self.typed); k++) {
      [line appendFormat:@"%C", [words characterAtIndex:(NSUInteger)k % words.length]];
    }
    [line drawAtPoint:NSMakePoint(10, 6 + (i - from) / columns * high) withAttributes:look];
  }
  int at = self.typed - from;
  [NSColor.systemBlueColor setFill];
  NSRectFill(NSMakeRect(10 + at % columns * wide, 6 + at / columns * high, 2, high - 2));
}
@end

/// What lies behind the text. In every screen refresh macOS has to draw all of
/// it again, and it always looks the same: two layers with the same picture, of
/// which the upper one comes and goes.
@interface Still : NSView
@property(strong, nonatomic) CALayer *upper;
@property(strong, nonatomic) CADisplayLink *link;
- (void)begin;
@end
@implementation Still
- (instancetype)initWithFrame:(NSRect)frame scale:(double)scale {
  self = [super initWithFrame:frame];
  self.layer = [CALayer layer];
  self.wantsLayer = YES;
  size_t wide = (size_t)(frame.size.width * scale), high = (size_t)(frame.size.height * scale);
  CGColorSpaceRef colours = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef paint = CGBitmapContextCreate(NULL, wide, high, 8, 0, colours, (CGBitmapInfo)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
  if (!paint) Fail(@"no memory");
  for (int i = 0; i < 2; i++) {
    CGContextSetRGBFillColor(paint, 0.9, 0.9, 0.8, 1);
    CGContextFillRect(paint, CGRectMake(0, 0, wide, high));
    CGContextSetRGBFillColor(paint, 0.5, 0.5, 0.5, 1);
    for (size_t y = 40; y < high; y += 40) CGContextFillRect(paint, CGRectMake(20, y, wide - 40, 2));
    CGImageRef image = CGBitmapContextCreateImage(paint);
    CALayer *layer = [CALayer layer];
    layer.frame = self.bounds;
    layer.opaque = YES;
    layer.contents = (__bridge id)image;
    CGImageRelease(image);
    [self.layer addSublayer:layer];
    self.upper = layer;
  }
  CGContextRelease(paint);
  CGColorSpaceRelease(colours);
  return self;
}
- (void)begin {
  self.link = [self displayLinkWithTarget:self selector:@selector(step:)];
  [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)step:(CADisplayLink *)link {
  [CATransaction begin];
  [CATransaction setDisableActions:YES];  // at once, not faded
  self.upper.hidden = !self.upper.hidden;
  [CATransaction commit];
}
@end

static NSWindow *Show(NSView *view, NSWindowStyleMask style, NSInteger level) {
  NSWindow *window = [[NSWindow alloc] initWithContentRect:view.frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
  window.releasedWhenClosed = NO;
  window.animationBehavior = NSWindowAnimationBehaviorNone;
  window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
  window.level = level;
  window.title = @"Capture cost";
  window.contentView = view;
  return window;
}

// MARK: one capture

typedef void (^OnPixels)(CVPixelBufferRef image, NSArray *dirty);

@interface Layer : NSObject <SCStreamOutput, SCStreamDelegate>
@property(strong, nonatomic) SCStream *stream;
@property(strong, nonatomic) dispatch_queue_t queue;  // the pictures arrive on it, one after the other
@property(strong, nonatomic) NSCondition *changed;
@property(strong, nonatomic) NSMutableData *pictures;  // Shot; hold `changed`
@property(nonatomic) CGPoint look;                      // px; hold `changed`
@property(copy, nonatomic) OnPixels onPixels;
@property(strong, atomic) NSString *problem;
@property(atomic) uint64_t began, started;              // when asked to start, and when macOS said it had
@property(atomic) int others;                           // what macOS sent without a complete picture
@end

@implementation Layer

- (instancetype)init {
  self = [super init];
  self.changed = [[NSCondition alloc] init];
  self.pictures = [NSMutableData data];
  return self;
}

+ (instancetype)layerWithFilter:(SCContentFilter *)filter width:(size_t)width height:(size_t)height bgra:(BOOL)bgra {
  Layer *layer = [[Layer alloc] init];
  // As the host sets up its capture.
  SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
  config.width = width;
  config.height = height;
  config.minimumFrameInterval = CMTimeMake(1, 60);
  config.queueDepth = 3;
  config.preservesAspectRatio = YES;
  config.pixelFormat = bgra ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  config.showsCursor = !bgra;
  config.capturesAudio = NO;
  config.ignoreShadowsSingleWindow = YES;
  layer.stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:layer];
  layer.queue = dispatch_queue_create("capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
  NSError *error = nil;
  if (![layer.stream addStreamOutput:layer type:SCStreamOutputTypeScreen sampleHandlerQueue:layer.queue error:&error]) {
    Fail([NSString stringWithFormat:@"addStreamOutput: %@", error]);
  }
  return layer;
}

- (void)begin {
  self.began = Now();
  [self.stream startCaptureWithCompletionHandler:^(NSError *error) {
    if (error) self.problem = [NSString stringWithFormat:@"startCapture: %@", error];
    else self.started = Now();
  }];
}

/// How many complete pictures were delivered and worked off.
- (NSUInteger)count {
  [self.changed lock];
  NSUInteger count = self.pictures.length / sizeof(Shot);
  [self.changed unlock];
  return count;
}

/// What macOS has said and sent so far, for a layer that shows nothing.
- (NSString *)soFar {
  NSString *start = self.started ? [NSString stringWithFormat:@"started after %.0f ms", Ms(self.started - self.began)]
                                 : [NSString stringWithFormat:@"not started after %.0f ms", Ms(Now() - self.began)];
  return [NSString stringWithFormat:@"%@, %lu pictures and %d without one, %@", start, (unsigned long)self.count, self.others,
                                    self.problem ?: @"no error"];
}

- (void)end {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [self.stream stopCaptureWithCompletionHandler:^(NSError *error) { dispatch_semaphore_signal(done); }];
  dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}

/// Ends the capture and waits until its last picture is worked off. What went
/// wrong, or nil: only then is it known that no picture is missing at the end.
- (NSString *)endAndDrain {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block NSString *wrong = nil;
  [self.stream stopCaptureWithCompletionHandler:^(NSError *error) {
    if (error) wrong = [NSString stringWithFormat:@"stopCapture: %@", error];
    dispatch_semaphore_signal(done);
  }];
  if (!Signalled(done, In(10))) return @"the capture did not stop within 10 s";
  if (wrong) return wrong;
  return Drained(self.queue, In(10)) ? nil : @"the last pictures were not worked off within 10 s";
}

- (void)use:(SCContentFilter *)filter {
  [self.stream updateContentFilter:filter completionHandler:^(NSError *error) {
    if (error) self.problem = [NSString stringWithFormat:@"updateContentFilter: %@", error];
  }];
}

- (void)lookAt:(CGPoint)place {
  [self.changed lock];
  self.look = place;
  [self.changed unlock];
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
  self.problem = [NSString stringWithFormat:@"stopped: %@", error];
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  uint64_t arrived = Now();
  if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
  NSDictionary *info = ((__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false)).firstObject;
  CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
  if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete || image == NULL) {
    self.others++;
    return;
  }
  static mach_timebase_info_data_t base;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ mach_timebase_info(&base); });
  Shot shot = {.arrived = arrived,
               .shown = [info[SCStreamFrameInfoDisplayTime] unsignedLongLongValue] * base.numer / base.denom};
  if (self.onPixels) {
    self.onPixels(image, info[SCStreamFrameInfoDirtyRects]);
  } else {
    [self.changed lock];
    CGPoint look = self.look;
    [self.changed unlock];
    [Layer see:image at:look into:&shot];
  }
  [self add:shot];
}

- (void)add:(Shot)shot {
  [self.changed lock];
  [self.pictures appendBytes:&shot length:sizeof shot];
  [self.changed broadcast];
  [self.changed unlock];
}

/// Magenta has much of both colour differences, the desktop's blue much of one
/// and little of the other; white, grey and black have neither.
+ (void)see:(CVPixelBufferRef)image at:(CGPoint)place into:(Shot *)shot {
  size_t x = (size_t)place.x / 2, y = (size_t)place.y / 2;
  if (CVPixelBufferGetPlaneCount(image) != 2 || x >= CVPixelBufferGetWidthOfPlane(image, 1) || y >= CVPixelBufferGetHeightOfPlane(image, 1)) return;
  MustLock(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
  const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
  const uint8_t *c = chroma + y * CVPixelBufferGetBytesPerRowOfPlane(image, 1) + x * 2;
  shot->mark = c[0] > 165 && c[1] > 165;
  shot->desktop = c[0] > 155 && c[1] < 115;
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}

/// When the first good picture shown at or after `from` arrived; 0 when none
/// had by `deadline`. A deadline that is over is no wait, only a look.
- (uint64_t)waitForMark:(BOOL)mark shownFrom:(uint64_t)from until:(uint64_t)deadline {
  uint64_t found = 0;
  [self.changed lock];
  for (;;) {
    found = FirstGood(self.pictures.bytes, self.pictures.length / sizeof(Shot), mark, from, deadline);
    uint64_t now = Now();
    if (found || now >= deadline) break;
    [self.changed waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:(double)(deadline - now) / 1e9]];
  }
  [self.changed unlock];
  return found;
}

- (int)countFrom:(uint64_t)from to:(uint64_t)to {
  [self.changed lock];
  const Shot *all = self.pictures.bytes;
  int count = 0;
  for (NSUInteger i = 0; i < self.pictures.length / sizeof(Shot); i++) count += all[i].arrived >= from && all[i].arrived < to;
  [self.changed unlock];
  return count;
}

- (void)forget {
  [self.changed lock];
  self.pictures.length = 0;
  [self.changed unlock];
}

@end

// MARK: what macOS lists

/// The main display and the window, handed to `use` on any thread.
static void List(CGWindowID number, void (^use)(SCDisplay *display, SCWindow *window)) {
  [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
                                               completionHandler:^(SCShareableContent *content, NSError *error) {
    if (!content) Fail([NSString stringWithFormat:@"macOS lists nothing to capture: %@", error]);
    SCDisplay *display = nil;
    SCWindow *window = nil;
    for (SCDisplay *each in content.displays) if (each.displayID == CGMainDisplayID()) display = each;
    for (SCWindow *each in content.windows) if (each.windowID == number) window = each;
    if (!display || !window) Fail(@"macOS does not list the display or the window");
    use(display, window);
  }];
}

static NSString *const kNoList = @"macOS did not list the windows within 10 s";
static NSString *const kNotShown = @"the window's own capture does not show it";

static SCContentFilter *Whole(SCDisplay *display) {
  return [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
}

// MARK: the measurements

@interface Bench : NSObject {
  size_t width, height;
  double scale;
  BOOL quick, small;
  Desktop *desktop;
  Dragged *dragged;
  Page *page;
  NSWindow *under, *window, *paper, *behind;
  NSSize content, size; // of the window without and with its title bar, points
  CGWindowID number;    // the window's
  Layer *picture;
  SCContentFilter *whole;
}
@end

@implementation Bench

- (instancetype)initWithWidth:(size_t)w height:(size_t)h quick:(BOOL)q small:(BOOL)s {
  self = [super init];
  width = w;
  height = h;
  quick = q;
  small = s;
  NSRect screen = NSScreen.screens.firstObject.frame;
  scale = (double)w / screen.size.width;
  desktop = [[Desktop alloc] initWithFrame:screen];
  desktop.lane = NSMakeRect(20, 100, 40, screen.size.height - 200);
  desktop.counts = YES;
  content = NSMakeSize(700, 420);
  dragged = [[Dragged alloc] initWithFrame:NSMakeRect(0, 0, content.width, content.height)];
  dragged.lane = NSMakeRect(640, 20, 30, 380);
  under = Show(desktop, NSWindowStyleMaskBorderless, CGShieldingWindowLevel());
  window = Show(dragged, NSWindowStyleMaskTitled, CGShieldingWindowLevel() + 1);
  // macOS reports the whole window for a character, so `small` has nothing
  // around the area that is drawn again, not even a title bar.
  page = [[Page alloc] initWithFrame:NSMakeRect(0, 0, (small ? 1600 : 1700) / scale, (small ? 300 : 700) / scale)];
  page.redraw = NSMakeSize(1600 / scale, 300 / scale);
  paper = Show(page, small ? NSWindowStyleMaskBorderless : NSWindowStyleMaskTitled, CGShieldingWindowLevel() + 1);
  [under setFrame:screen display:YES];
  [under orderFrontRegardless];
  [window orderFrontRegardless];
  size = window.frame.size;
  number = (CGWindowID)window.windowNumber;
  [desktop move:YES];
  [dragged move:YES];
  return self;
}

/// Puts the window somewhere, right of the desktop's moving square, and tells
/// where the middle of its mark is on the display, in pixels.
- (CGPoint)place {
  __block CGPoint mark;
  OnMain(^{
    NSRect screen = self->under.frame, frame = self->window.frame;
    double x = Random(100, screen.size.width - frame.size.width - 20), y = Random(20, screen.size.height - frame.size.height - 60);
    [self->window setFrameOrigin:NSMakePoint(screen.origin.x + round(x), screen.origin.y + round(y))];
    NSRect at = [self->window convertRectToScreen:[self->dragged convertRect:kMarkAt toView:nil]];
    mark = CGPointMake((NSMidX(at) - screen.origin.x) * self->scale, (NSMaxY(screen) - NSMidY(at)) * self->scale);
  });
  return mark;
}

/// The window's own capture. Its mark is where it is in the window.
- (Layer *)layerOf:(SCWindow *)listed {
  SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:listed];
  Layer *layer = [Layer layerWithFilter:filter width:(size_t)(size.width * scale) height:(size_t)(size.height * scale) bgra:NO];
  double title = size.height - content.height;
  layer.look = CGPointMake(NSMidX(kMarkAt) * scale, (title + NSMidY(kMarkAt)) * scale);
  return layer;
}

- (void)check:(Layer *)layer {
  if (layer.problem) Fail(layer.problem);
}

/// Ends the run when `layer` does not show within 3 s what it has to.
- (void)need:(BOOL)mark in:(Layer *)layer shownFrom:(uint64_t)from orElse:(NSString *)why {
  if (![layer waitForMark:mark shownFrom:from until:In(3)]) Fail([NSString stringWithFormat:@"%@ (%@)", why, [layer soFar]]);
}

- (void)layers {
  int count = quick ? 5 : 100;
  for (int i = 0; i < 2 * count; i++) @autoreleasepool {
    BOOL prepared = i % 2 == 1;
    [picture lookAt:[self place]];
    uint64_t placed = Now();
    // The window is seen before it is taken away, so that "gone" means something.
    [self need:YES in:picture shownFrom:placed orElse:@"the window is not in the picture"];
    __block Layer *layer = nil;
    __block SCContentFilter *without = nil;
    dispatch_semaphore_t listed = dispatch_semaphore_create(0);
    if (prepared) {
      List(number, ^(SCDisplay *display, SCWindow *own) {
        without = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[own]];
        layer = [self layerOf:own];
        dispatch_semaphore_signal(listed);
      });
      if (!Signalled(listed, In(10))) Fail(kNoList);
      [layer begin];
      [self need:YES in:layer shownFrom:0 orElse:kNotShown];
    }
    Pause(Random(0.15, 0.35));
    [picture forget];

    __block uint64_t list = 0;
    uint64_t start = Now(), deadline = start + LIMIT_NS;
    if (prepared) {
      [picture use:without];
    } else {
      List(number, ^(SCDisplay *display, SCWindow *own) {
        list = Now();
        [self->picture use:[[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[own]]];
        layer = [self layerOf:own];
        [layer begin];
        dispatch_semaphore_signal(listed);
      });
      // The deadline holds for the list too: what a list after it starts can
      // only arrive after it. The wait goes on for a while, so that nothing of
      // this request is left for the next one.
      if (!Signalled(listed, deadline + 10 * NSEC_PER_SEC)) Fail(kNoList);
    }
    uint64_t desk = [picture waitForMark:NO shownFrom:start until:deadline];
    uint64_t own = [layer waitForMark:YES shownFrom:start until:deadline];
    [self check:picture];
    [self check:layer];
    Print(@{@"kind": @"layers", @"way": prepared ? @"prepared" : @"cold", @"i": @(i / 2),
            @"list": @(list ? SinceRequest(start, list) : 0), @"desktop": @(SinceRequest(start, desk)), @"window": @(SinceRequest(start, own))});
    if (!desk || !own) [self late:layer since:start way:prepared ? @"prepared" : @"cold" i:i / 2];
    [layer end];
    [picture use:whole];
  }
}

/// After a request that counts as 2000 ms: gives both layers up to 10 s more,
/// so that no capture is stopped before its first picture. The value of the
/// request is written down by then, and this changes nothing about it.
- (void)late:(Layer *)layer since:(uint64_t)start way:(NSString *)way i:(int)i {
  uint64_t last = In(10);
  uint64_t desk = [picture waitForMark:NO shownFrom:start until:last], own = [layer waitForMark:YES shownFrom:start until:last];
  Print(@{@"kind": @"late", @"way": way, @"i": @(i), @"desktop": desk ? @(Ms(desk - start)) : NSNull.null,
          @"window": own ? @(Ms(own - start)) : NSNull.null, @"desktop so far": [picture soFar], @"window so far": [layer soFar]});
}

- (void)rates {
  static const char *const orders[] = {"ops", "spo", "pso", "osp", "sop", "pos"};  // one, prepared, separate
  int rounds = quick ? 2 : 12;
  double seconds = quick ? 1 : 4;
  __block SCContentFilter *without = nil;
  __block SCWindow *listed = nil;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  List(number, ^(SCDisplay *display, SCWindow *own) {
    without = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[own]];
    listed = own;
    dispatch_semaphore_signal(done);
  });
  if (!Signalled(done, In(10))) Fail(kNoList);
  for (int round = 0; round < rounds; round++) {
    for (int k = 0; k < 3; k++) @autoreleasepool {
      char state = orders[round % 6][k];
      uint64_t changed = Now();
      Layer *layer = nil;
      if (state != 'o') {
        layer = [self layerOf:listed];
        [layer begin];
        [self need:YES in:layer shownFrom:0 orElse:kNotShown];
      }
      [picture use:state == 's' ? without : whole];
      [self need:state != 's' in:picture shownFrom:changed orElse:@"the picture did not change"];
      Pause(0.5);
      __block double before = 0, after = 0;
      OnMain(^{ before = refreshes; });
      uint64_t from = Now();
      Pause(seconds);
      uint64_t to = Now();
      OnMain(^{ after = refreshes; });
      double time = (double)(to - from) / 1e9;
      [self check:picture];
      if (layer) [self check:layer];
      Print(@{@"kind": @"rate", @"round": @(round), @"state": state == 'o' ? @"one" : state == 'p' ? @"prepared" : @"two",
              @"picture": @([picture countFrom:from to:to] / time),
              @"window": layer ? @([layer countFrom:from to:to] / time) : NSNull.null,
              @"refreshes": @((after - before) / time)});
      [layer end];
      [picture forget];
    }
  }
  [picture use:whole];
}

/// What one way to grow the areas made of a picture. `total` is the time by one
/// clock, from the start of the first step to the end of the last one; the
/// steps are parts of it. `within` holds all reported areas.
typedef struct {
  Update u;
  uint64_t total;
  Box within;
} Timed;

static NSDictionary *Numbers(Timed t, int64_t missed) {
  Update u = t.u;
  return @{@"total": @(Ms(t.total)), @"areas": @(u.areas), @"boxes": @(u.boxes), @"grown": @(u.grown), @"changed": @(u.changed),
           @"bytes": @(u.bytes), @"grow": @(Ms(u.growNs)), @"read": @(Ms(u.readNs)), @"trim": @(Ms(u.trimNs)), @"pack": @(Ms(u.packNs)),
           @"missed": @(missed)};
}

/// The ways that a series of pictures goes through: each area by itself, and
/// the areas joined, if they are to be compared. Whoever reads a picture first
/// pays for bringing its pixels in, so the two take turns at being first: they
/// change places after every picture in which something changed.
typedef struct {
  Trimmer apart, joined;
  BOOL compare, joinedFirst;
  int count;
} Ways;

static Ways *NewWays(size_t width, size_t height, BOOL compare) {
  Ways *ways = calloc(1, sizeof *ways);
  if (!ways || !TrimmerInit(&ways->apart, (int)width, (int)height, GrowApart) ||
      (compare && !TrimmerInit(&ways->joined, (int)width, (int)height, GrowJoined))) Fail(@"no memory");
  ways->compare = compare;
  return ways;
}

static void FreeWays(Ways *ways) {
  TrimmerFree(&ways->apart);
  if (ways->compare) TrimmerFree(&ways->joined);
  free(ways);
}

/// One picture through these ways: `go` takes the four steps, and `missed`
/// counts what they missed, after both clocks.
static void Measure(Ways *ways, NSString *source, Timed (^go)(Trimmer *), int64_t (^missed)(Trimmer *)) {
  Timed old = {0};
  BOOL joinedFirst = ways->compare && ways->joinedFirst;
  if (joinedFirst) old = go(&ways->joined);
  Timed now = go(&ways->apart);
  if (ways->compare && !joinedFirst) old = go(&ways->joined);
  int64_t without = missed(&ways->apart);
  NSMutableDictionary *line = [Numbers(now, without) mutableCopy];
  Box within = now.within;
  [line addEntriesFromDictionary:@{@"kind": @"update", @"source": source, @"i": @(ways->count++), @"given": @(now.u.given),
                                   @"reported": @(now.u.reported), @"within": @[@(within.x), @(within.y), @(within.w), @(within.h)]}];
  if (ways->compare) {
    line[@"joined"] = Numbers(old, missed(&ways->joined));
    line[@"first"] = joinedFirst ? @"joined" : @"apart";
  }
  Print(line);
  if (now.u.changed || without) ways->joinedFirst = !ways->joinedFirst;
}

static Box Around(const Box *areas, int count) {
  CGRect all = CGRectNull;
  for (int i = 0; i < count; i++) all = CGRectUnion(all, CGRectMake(areas[i].x, areas[i].y, areas[i].w, areas[i].h));
  return count ? (Box){(int)all.origin.x, (int)all.origin.y, (int)all.size.width, (int)all.size.height} : (Box){0, 0, 0, 0};
}

/// One captured picture through the four steps. The clock runs from the areas
/// as macOS hands them over until the picture is let go again: finding the
/// pixels, locking and unlocking them are part of reading, because that is
/// where macOS would wait or copy.
static Timed ReadUpdate(Trimmer *trimmer, CVPixelBufferRef image, NSArray *dirty) {
  Box areas[kMaxBoxes], out[kMaxBoxes];
  int count = 0;
  uint64_t start = Now();
  for (id each in dirty) {
    CGRect r = CGRectZero;
    if ([each isKindOfClass:NSValue.class]) r = [each rectValue];
    else CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)each, &r);
    r = CGRectIntegral(r);
    if (count == kMaxBoxes) Fail(@"more areas than expected");
    areas[count++] = (Box){(int)r.origin.x, (int)r.origin.y, (int)r.size.width, (int)r.size.height};
  }
  uint64_t lock = Now();
  MustLock(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
  const uint8_t *base = CVPixelBufferGetBaseAddress(image);
  size_t rowBytes = CVPixelBufferGetBytesPerRow(image);
  uint64_t locked = Now();
  Update u = TrimUpdate(trimmer, base, rowBytes, areas, count, out, NULL, NULL);
  uint64_t unlock = Now();
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  uint64_t end = Now();

  u.growNs += lock - start;
  u.readNs += (locked - lock) + (end - unlock);
  return (Timed){u, end - start, Around(areas, count)};
}

/// Pixels that differ from the kept picture; if there are any, this one is kept
/// instead. Not part of an update, so it locks the picture for itself, after
/// the clock.
static int64_t CheckAndKeep(Trimmer *trimmer, CVPixelBufferRef image) {
  MustLock(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
  const uint8_t *base = CVPixelBufferGetBaseAddress(image);
  size_t rowBytes = CVPixelBufferGetBytesPerRow(image);
  int64_t missed = CountMissed(trimmer, base, rowBytes);
  if (missed) TrimmerKeep(trimmer, base, rowBytes);
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  return missed;
}

/// The window with the text and the one behind it, in pixels of the display.
static const Box kText = {1120, 900, 1600, 300}, kBehind = {1912, 148, 986, 1724};

- (void)updates {
  OnMain(^{
    [self->desktop move:NO];
    [self->dragged move:NO];
    [self->window orderOut:nil];
    [self->paper center];
    [self->paper orderFrontRegardless];
  });
  [self type:@"captured" characters:quick ? 20 : 500 compare:NO];
  // The smaller display has no room for the rest.
  if (width < 3840) return;
  OnMain(^{
    [self->paper orderOut:nil];
    Still *still = [[Still alloc] initWithFrame:NSMakeRect(0, 0, kBehind.w / self->scale, kBehind.h / self->scale) scale:self->scale];
    self->behind = Show(still, NSWindowStyleMaskBorderless, CGShieldingWindowLevel() + 1);
    self->page = [[Page alloc] initWithFrame:NSMakeRect(0, 0, kText.w / self->scale, kText.h / self->scale)];
    self->page.redraw = self->page.frame.size;
    self->paper = Show(self->page, NSWindowStyleMaskBorderless, CGShieldingWindowLevel() + 1);
    [self put:self->behind x:kBehind.x y:kBehind.y];
    [self put:self->paper x:kText.x y:kText.y];
    [still begin];
  });
  // Twice as many: each way is first in half of the pictures.
  [self type:@"behind" characters:quick ? 40 : 1000 compare:YES];
}

/// The window's top left corner at this pixel of the display, in front of all others.
- (void)put:(NSWindow *)each x:(int)x y:(int)y {
  [each setFrameTopLeftPoint:NSMakePoint(NSMinX(under.frame) + x / scale, NSMaxY(under.frame) - y / scale)];
  [each orderFrontRegardless];
}

- (void)type:(NSString *)source characters:(int)characters compare:(BOOL)compare {
  Pause(1);
  Ways *ways = NewWays(width, height, compare);
  Layer *pixels = [Layer layerWithFilter:whole width:width height:height bgra:YES];
  __block BOOL first = YES;
  pixels.onPixels = ^(CVPixelBufferRef image, NSArray *dirty) {
    if (first) {  // the picture that the next one is compared with
      first = NO;
      CheckAndKeep(&ways->apart, image);
      if (compare) CheckAndKeep(&ways->joined, image);
      return;
    }
    Measure(ways, source, ^(Trimmer *each) { return ReadUpdate(each, image, dirty); }, ^(Trimmer *each) { return CheckAndKeep(each, image); });
  };
  [pixels begin];
  Pause(2);
  [self check:pixels];
  for (int i = 0; i < characters; i++) {
    OnMain(^{ [self->page type]; });
    Pause(Random(0.06, 0.1));
  }
  Pause(0.5);
  [self check:pixels];
  NSString *wrong = [pixels endAndDrain];
  if (wrong) Fail([@"the end of the small updates: " stringByAppendingString:wrong]);
  // The first picture is only compared with, so one more than there are updates.
  Print(@{@"kind": @"ended", @"source": source, @"pictures": @(pixels.count)});
  FreeWays(ways);
}

/// The same without macOS: a block of 24x40 pixels that moves on like text, in
/// the first of these areas. With more than one, the ways are compared.
- (void)madeUp:(NSString *)source areas:(const Box *)areas count:(int)count {
  Box text = areas[0];
  size_t rowBytes = width * 4 + 256;
  uint8_t *base = malloc(rowBytes * height);
  if (!base) Fail(@"no memory");
  Ways *ways = NewWays(width, height, count > 1);
  for (size_t i = 0; i < rowBytes * height; i++) base[i] = (uint8_t)(i % 4 == 3 ? 255 : 230 + i / 97 % 20);
  TrimmerKeep(&ways->apart, base, rowBytes);
  if (ways->compare) TrimmerKeep(&ways->joined, base, rowBytes);
  for (int i = 0; i < (quick ? 20 : 500); i++) @autoreleasepool {
    int column = i % 60, row = i / 60 % 7;
    for (int y = 0; y < 40; y++) {
      uint8_t *at = base + (size_t)(text.y + 5 + row * 41 + y) * rowBytes + (size_t)(text.x + 20 + column * 25) * 4;
      for (int x = 0; x < 24 * 4; x++) if (x % 4 != 3) at[x] = (uint8_t)(((x / 4 * 7) ^ (y * 5) ^ i) % 11 * 25);
    }
    Measure(ways, source, ^(Trimmer *each) {
      Box out[kMaxBoxes];
      uint64_t start = Now();
      Update u = TrimUpdate(each, base, rowBytes, areas, count, out, NULL, NULL);
      return (Timed){u, Now() - start, Around(areas, count)};
    }, ^(Trimmer *each) { return CountMissed(each, base, rowBytes); });
    Pause(0.01);
  }
  FreeWays(ways);
  free(base);
}

- (void)run {
  const Box alone = {200, 300, 1600, 300}, two[] = {kText, kBehind};
  [self madeUp:@"made up" areas:&alone count:1];
  if (width >= 3840) [self madeUp:@"made up behind" areas:two count:2];
  @autoreleasepool { [self capture]; }
  Print(@{@"kind": @"done"});
  exit(0);
}

- (void)capture {
  if (!CGPreflightScreenCaptureAccess()) {
    Print(@{@"kind": @"refused", @"why": @"macOS does not let this program capture the screen"});
  } else {
    dispatch_semaphore_t listed = dispatch_semaphore_create(0);
    List(number, ^(SCDisplay *display, SCWindow *own) {
      self->whole = Whole(display);
      dispatch_semaphore_signal(listed);
    });
    if (!Signalled(listed, In(10))) Fail(kNoList);
    picture = [Layer layerWithFilter:whole width:width height:height bgra:NO];
    [picture begin];
    Pause(2);
    [self check:picture];
    [self layers];
    [self rates];
    [self updates];
    [picture end];
  }
}

@end

// MARK: self-tests, without a screen

static void Expect(BOOL ok, NSString *what) {
  if (!ok) Fail([@"self-test: " stringByAppendingString:what]);
}

/// What shots-test cannot see: how long the waits take, and the reading of a
/// picture of macOS's own kind.
static void SelfTest(void) {
  // Two layers that never come and a list that never comes: 2 s together, not each.
  Layer *desk = [[Layer alloc] init], *own = [[Layer alloc] init];
  uint64_t start = Now(), deadline = start + LIMIT_NS;
  Expect(!Signalled(dispatch_semaphore_create(0), deadline), @"a signal out of nowhere");
  uint64_t none = [desk waitForMark:NO shownFrom:start until:deadline] + [own waitForMark:YES shownFrom:start until:deadline];
  double took = Ms(Now() - start);
  Expect(none == 0, @"a picture out of nowhere");
  Expect(took >= 2000 && took < 3500, [NSString stringWithFormat:@"one deadline for all, but it took %.0f ms", took]);

  // One that comes while the program waits ends the wait; the bad one before it does not.
  start = Now();
  deadline = start + LIMIT_NS;
  __block uint64_t came = 0;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    [own add:(Shot){.arrived = Now(), .shown = Now(), .desktop = 1}];
    Pause(0.1);
    came = Now();
    [own add:(Shot){.arrived = came, .shown = came, .mark = 1}];
  });
  uint64_t found = [own waitForMark:YES shownFrom:start until:deadline];
  Expect(found != 0 && found == came && found - start >= 200 * NSEC_PER_MSEC, @"the first good picture");
  Expect([own.soFar hasSuffix:@"2 pictures and 0 without one, no error"], own.soFar);
  // One that came after the deadline is there, but too late.
  [desk add:(Shot){.arrived = deadline + 1, .shown = deadline, .desktop = 1}];
  Expect([desk waitForMark:NO shownFrom:start until:deadline] == 0, @"a picture after the deadline");

  // A capture is over when its last picture is worked off, not before.
  dispatch_queue_t slow = dispatch_queue_create("slow", DISPATCH_QUEUE_SERIAL);
  __block int worked = 0;
  for (int i = 0; i < 3; i++) dispatch_async(slow, ^{ Pause(0.1); worked++; });
  Expect(Drained(slow, In(10)) && worked == 3, @"the last pictures are waited for");
  dispatch_async(slow, ^{ Pause(0.5); });
  Expect(!Drained(slow, In(0.1)), @"a picture that is still worked on is told");

  // Reading: one pixel, in the area and outside it.
  const int width = 640, height = 360;
  CVPixelBufferRef image = NULL;
  NSDictionary *look = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
  Expect(CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)look, &image) == kCVReturnSuccess, @"no picture");
  Trimmer trimmer = {0};
  Expect(TrimmerInit(&trimmer, width, height, GrowApart), @"no memory");
  NSArray *dirty = @[CFBridgingRelease(CGRectCreateDictionaryRepresentation(CGRectMake(100, 50, 200, 100)))];
  void (^change)(int, int) = ^(int x, int y) {
    MustLock(CVPixelBufferLockBaseAddress(image, 0));
    uint8_t *base = CVPixelBufferGetBaseAddress(image);
    base[(size_t)y * CVPixelBufferGetBytesPerRow(image) + (size_t)x * 4] ^= 1;
    CVPixelBufferUnlockBaseAddress(image, 0);
  };
  CheckAndKeep(&trimmer, image);
  Expect(CheckAndKeep(&trimmer, image) == 0, @"a kept picture differs from itself");
  change(120, 70);
  uint64_t before = Now();
  Timed t = ReadUpdate(&trimmer, image, dirty);
  uint64_t around = Now() - before;
  Update u = t.u;
  Expect(u.changed == 1 && u.boxes == 1 && u.reported == 20000, @"one pixel in the area");
  Expect(t.within.x == 100 && t.within.y == 50 && t.within.w == 200 && t.within.h == 100, @"where the area is");
  Expect(t.total <= around && u.growNs + u.readNs + u.trimNs + u.packNs <= t.total && t.total > 0, @"the steps are parts of the whole time");
  Expect(CheckAndKeep(&trimmer, image) == 0, @"nothing is missed in the area");
  change(400, 300);
  u = ReadUpdate(&trimmer, image, dirty).u;
  Expect(u.changed == 0 && CheckAndKeep(&trimmer, image) == 1, @"a change outside the area is counted as missed");
  // Two areas that overlap: 206 x 106 and 106 x 206, and 56 x 56 of it in both.
  dirty = @[dirty[0], CFBridgingRelease(CGRectCreateDictionaryRepresentation(CGRectMake(250, 100, 100, 200)))];
  change(120, 70);
  change(340, 290);
  u = ReadUpdate(&trimmer, image, dirty).u;
  Expect(u.given == 2 && u.reported == 40000 && u.grown == 2 * 206 * 106 - 56 * 56, @"what two areas share is read once");
  Expect(u.changed == 2 && u.boxes == 2 && CheckAndKeep(&trimmer, image) == 0, @"nothing is missed in two areas");
  TrimmerFree(&trimmer);
  CVPixelBufferRelease(image);
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    if (argc == 2 && strcmp(argv[1], "self-test") == 0) {
      SelfTest();
      printf("self-test: all holds\n");
      return 0;
    }
    if (argc == 2 && strcmp(argv[1], "self-test-lock") == 0) {
      MustLock(kCVReturnInvalidArgument);
      return 0;  // not reached
    }
    BOOL quick = NO, small = NO, known = argc >= 4;
    for (int i = 4; i < argc; i++) {
      if (strcmp(argv[i], "quick") == 0) quick = YES;
      else if (strcmp(argv[i], "small") == 0) small = YES;
      else known = NO;
    }
    if (!known) {
      fprintf(stderr, "usage: capture-cost <width> <height> <hidpi 0|1> [quick] [small]\n");
      return 2;
    }
    unsigned width = (unsigned)atoi(argv[1]), height = (unsigned)atoi(argv[2]);
    BOOL hiDPI = atoi(argv[3]) != 0;
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    Pump(0.3);

    CGVirtualDisplay *display = AddDisplay(width, height, hiDPI);
    if (!display) Fail(@"no display added");
    Pump(1);
    if (!MakeMain(display.displayID)) Fail(@"the added display could not be made the main one");
    for (int i = 0; i < 50 && CGMainDisplayID() != display.displayID; i++) Pump(0.1);
    SetMode(display.displayID, width, height, hiDPI);
    Pump(1.5);
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    size_t pixels[2] = {CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode)};
    NSSize points = NSScreen.screens.firstObject.frame.size;
    NSOperatingSystemVersion system = NSProcessInfo.processInfo.operatingSystemVersion;
    Print(@{@"kind": @"machine", @"model": Sysctl("hw.model"), @"cpu": Sysctl("machdep.cpu.brand_string"),
            @"cores": @(NSProcessInfo.processInfo.activeProcessorCount), @"memory": @(NSProcessInfo.processInfo.physicalMemory >> 20),
            @"macOS": [NSString stringWithFormat:@"%ld.%ld.%ld", system.majorVersion, system.minorVersion, system.patchVersion],
            @"build": Sysctl("kern.osversion"), @"pixels": @[@(pixels[0]), @(pixels[1])], @"points": @[@(points.width), @(points.height)],
            @"hz": @(CGDisplayModeGetRefreshRate(mode)), @"quick": @(quick), @"small": @(small)});
    CGDisplayModeRelease(mode);
    if (CGMainDisplayID() != display.displayID || pixels[0] != width || pixels[1] != height ||
        points.width != (hiDPI ? width / 2 : width)) Fail(@"the main display is not the one asked for");

    Bench *bench = [[Bench alloc] initWithWidth:width height:height quick:quick small:small];
    NSThread *thread = [[NSThread alloc] initWithTarget:bench selector:@selector(run) object:nil];
    thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [thread start];
    [NSApp run];
  }
}
