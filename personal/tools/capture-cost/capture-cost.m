// Shows windows of its own, captures them and writes down how long that took.
// What is measured and why: README.md. judge.mjs reads what this prints.
//
//   capture-cost <width> <height> <hidpi 0|1> [quick]
//
// A display of that many pixels is added and made the main one. `quick` takes
// a few samples of everything, to see that the program works.
//
// Every line printed that starts with { is one JSON object:
//   machine, note, layers (A, time), rate (A, rate), update (B), done

#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <mach/mach_time.h>
#import <sys/sysctl.h>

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

static void Note(NSString *text) { Print(@{@"kind": @"note", @"text": text}); }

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

typedef struct {
  uint64_t arrived, shown;  // ns
  BOOL mark, desktop;       // what is at the place looked at
} Picture;

typedef void (^OnPixels)(CVPixelBufferRef image, NSArray *dirty);

@interface Layer : NSObject <SCStreamOutput, SCStreamDelegate>
@property(strong, nonatomic) SCStream *stream;
@property(strong, nonatomic) NSCondition *changed;
@property(strong, nonatomic) NSMutableData *pictures;  // Picture; hold `changed`
@property(nonatomic) CGPoint look;                      // px; hold `changed`
@property(copy, nonatomic) OnPixels onPixels;
@property(strong, atomic) NSString *problem;
@end

@implementation Layer

+ (instancetype)layerWithFilter:(SCContentFilter *)filter width:(size_t)width height:(size_t)height bgra:(BOOL)bgra {
  Layer *layer = [[Layer alloc] init];
  layer.changed = [[NSCondition alloc] init];
  layer.pictures = [NSMutableData data];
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
  dispatch_queue_t queue = dispatch_queue_create("capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
  NSError *error = nil;
  if (![layer.stream addStreamOutput:layer type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error]) {
    Fail([NSString stringWithFormat:@"addStreamOutput: %@", error]);
  }
  return layer;
}

- (void)begin {
  [self.stream startCaptureWithCompletionHandler:^(NSError *error) {
    if (error) self.problem = [NSString stringWithFormat:@"startCapture: %@", error];
  }];
}

- (void)end {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [self.stream stopCaptureWithCompletionHandler:^(NSError *error) { dispatch_semaphore_signal(done); }];
  dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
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
  if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete || image == NULL) return;
  static mach_timebase_info_data_t base;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ mach_timebase_info(&base); });
  Picture picture = {.arrived = arrived,
                     .shown = [info[SCStreamFrameInfoDisplayTime] unsignedLongLongValue] * base.numer / base.denom};
  if (self.onPixels) {
    self.onPixels(image, info[SCStreamFrameInfoDirtyRects]);
  } else {
    [self.changed lock];
    CGPoint look = self.look;
    [self.changed unlock];
    [Layer see:image at:look into:&picture];
  }
  [self.changed lock];
  [self.pictures appendBytes:&picture length:sizeof picture];
  [self.changed broadcast];
  [self.changed unlock];
}

/// Magenta has much of both colour differences, the desktop's blue much of one
/// and little of the other; white, grey and black have neither.
+ (void)see:(CVPixelBufferRef)image at:(CGPoint)place into:(Picture *)picture {
  size_t x = (size_t)place.x / 2, y = (size_t)place.y / 2;
  if (CVPixelBufferGetPlaneCount(image) != 2 || x >= CVPixelBufferGetWidthOfPlane(image, 1) || y >= CVPixelBufferGetHeightOfPlane(image, 1)) return;
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
  const uint8_t *c = chroma + y * CVPixelBufferGetBytesPerRowOfPlane(image, 1) + x * 2;
  picture->mark = c[0] > 165 && c[1] > 165;
  picture->desktop = c[0] > 155 && c[1] < 115;
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}

/// When the first good picture shown at or after `from` arrived; 0 after `seconds`.
- (uint64_t)waitForMark:(BOOL)mark shownFrom:(uint64_t)from atMost:(double)seconds {
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
  uint64_t found = 0;
  NSUInteger next = 0;
  [self.changed lock];
  while (!found) {
    const Picture *all = self.pictures.bytes;
    for (; next < self.pictures.length / sizeof(Picture) && !found; next++) {
      if (all[next].shown >= from && (mark ? all[next].mark : all[next].desktop)) found = all[next].arrived;
    }
    if (!found && ![self.changed waitUntilDate:end]) break;
  }
  [self.changed unlock];
  return found;
}

- (int)countFrom:(uint64_t)from to:(uint64_t)to {
  [self.changed lock];
  const Picture *all = self.pictures.bytes;
  int count = 0;
  for (NSUInteger i = 0; i < self.pictures.length / sizeof(Picture); i++) count += all[i].arrived >= from && all[i].arrived < to;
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

static SCContentFilter *Whole(SCDisplay *display) {
  return [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
}

// MARK: the measurements

@interface Bench : NSObject {
  size_t width, height;
  double scale;
  BOOL quick;
  Desktop *desktop;
  Dragged *dragged;
  Page *page;
  NSWindow *under, *window, *paper;
  NSSize content, size; // of the window without and with its title bar, points
  CGWindowID number;    // the window's
  Layer *picture;
  SCContentFilter *whole;
}
@end

@implementation Bench

- (instancetype)initWithWidth:(size_t)w height:(size_t)h quick:(BOOL)q {
  self = [super init];
  width = w;
  height = h;
  quick = q;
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
  page = [[Page alloc] initWithFrame:NSMakeRect(0, 0, 1700 / scale, 700 / scale)];
  page.redraw = NSMakeSize(1600 / scale, 300 / scale);
  paper = Show(page, NSWindowStyleMaskTitled, CGShieldingWindowLevel() + 1);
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

- (void)layers {
  int count = quick ? 5 : 100;
  for (int i = 0; i < 2 * count; i++) @autoreleasepool {
    BOOL prepared = i % 2 == 1;
    [picture lookAt:[self place]];
    uint64_t placed = Now();
    // The window is seen before it is taken away, so that "gone" means something.
    if (![picture waitForMark:YES shownFrom:placed atMost:3]) Fail(@"the window is not in the picture");
    __block Layer *layer = nil;
    __block SCContentFilter *without = nil;
    dispatch_semaphore_t listed = dispatch_semaphore_create(0);
    if (prepared) {
      List(number, ^(SCDisplay *display, SCWindow *own) {
        without = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[own]];
        layer = [self layerOf:own];
        dispatch_semaphore_signal(listed);
      });
      dispatch_semaphore_wait(listed, DISPATCH_TIME_FOREVER);
      [layer begin];
      if (![layer waitForMark:YES shownFrom:0 atMost:3]) Fail(@"the window's own capture does not show it");
    }
    Pause(Random(0.15, 0.35));
    [picture forget];

    __block uint64_t list = 0;
    uint64_t start = Now();
    if (prepared) {
      [picture use:without];
    } else {
      List(number, ^(SCDisplay *display, SCWindow *own) {
        list = Now() - start;
        [self->picture use:[[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[own]]];
        layer = [self layerOf:own];
        [layer begin];
        dispatch_semaphore_signal(listed);
      });
      dispatch_semaphore_wait(listed, DISPATCH_TIME_FOREVER);
    }
    uint64_t desk = [picture waitForMark:NO shownFrom:start atMost:2];
    uint64_t own = [layer waitForMark:YES shownFrom:start atMost:2];
    [self check:picture];
    [self check:layer];
    Print(@{@"kind": @"layers", @"way": prepared ? @"prepared" : @"cold", @"i": @(i / 2),
            @"list": @(Ms(list)), @"desktop": @(desk ? Ms(desk - start) : 2000), @"window": @(own ? Ms(own - start) : 2000)});
    [layer end];
    [picture use:whole];
  }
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
  dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  for (int round = 0; round < rounds; round++) {
    for (int k = 0; k < 3; k++) @autoreleasepool {
      char state = orders[round % 6][k];
      uint64_t changed = Now();
      Layer *layer = nil;
      if (state != 'o') {
        layer = [self layerOf:listed];
        [layer begin];
        if (![layer waitForMark:YES shownFrom:0 atMost:3]) Fail(@"the window's own capture does not show it");
      }
      [picture use:state == 's' ? without : whole];
      if (![picture waitForMark:state != 's' shownFrom:changed atMost:3]) Fail(@"the picture did not change");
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

static void PrintUpdate(NSString *source, Update u, int64_t missed) {
  Print(@{@"kind": @"update", @"source": source, @"areas": @(u.areas), @"boxes": @(u.boxes), @"reported": @(u.reported),
          @"grown": @(u.grown), @"changed": @(u.changed), @"bytes": @(u.bytes), @"grow": @(Ms(u.growNs)), @"read": @(Ms(u.readNs)),
          @"trim": @(Ms(u.trimNs)), @"pack": @(Ms(u.packNs)), @"missed": @(missed)});
}

- (void)updates {
  OnMain(^{
    [self->desktop move:NO];
    [self->dragged move:NO];
    [self->window orderOut:nil];
    [self->paper center];
    [self->paper orderFrontRegardless];
  });
  Pause(1);
  Trimmer *trimmer = calloc(1, sizeof *trimmer);
  if (!TrimmerInit(trimmer, (int)width, (int)height)) Fail(@"no memory");
  Layer *pixels = [Layer layerWithFilter:whole width:width height:height bgra:YES];
  __block BOOL first = YES;
  pixels.onPixels = ^(CVPixelBufferRef image, NSArray *dirty) {
    Box areas[kMaxBoxes], out[kMaxBoxes];
    int count = 0;
    for (id each in dirty) {
      CGRect r = CGRectZero;
      if ([each isKindOfClass:NSValue.class]) r = [each rectValue];
      else CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)each, &r);
      r = CGRectIntegral(r);
      if (count == kMaxBoxes) Fail(@"more areas than expected");
      areas[count++] = (Box){(int)r.origin.x, (int)r.origin.y, (int)r.size.width, (int)r.size.height};
    }
    // Locking is part of reading: it is where macOS would wait or copy.
    uint64_t start = Now();
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    uint64_t locked = Now() - start;
    const uint8_t *base = CVPixelBufferGetBaseAddress(image);
    size_t rowBytes = CVPixelBufferGetBytesPerRow(image);
    if (first) {
      first = NO;
    } else {
      Update u = TrimUpdate(trimmer, base, rowBytes, areas, count, out, NULL, NULL);
      u.readNs += locked;
      PrintUpdate(@"captured", u, CountMissed(trimmer, base, rowBytes));
    }
    TrimmerKeep(trimmer, base, rowBytes);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  };
  [pixels begin];
  Pause(2);
  [self check:pixels];
  for (int i = 0; i < (quick ? 20 : 500); i++) {
    OnMain(^{ [self->page type]; });
    Pause(Random(0.06, 0.1));
  }
  Pause(0.5);
  [self check:pixels];
  [pixels end];
}

/// The same without macOS: a block of 24x40 pixels that moves on like text.
- (void)madeUp {
  Trimmer trimmer = {0};
  size_t rowBytes = width * 4 + 256;
  uint8_t *base = malloc(rowBytes * height);
  if (!base || !TrimmerInit(&trimmer, (int)width, (int)height)) Fail(@"no memory");
  for (size_t i = 0; i < rowBytes * height; i++) base[i] = (uint8_t)(i % 4 == 3 ? 255 : 230 + i / 97 % 20);
  TrimmerKeep(&trimmer, base, rowBytes);
  for (int i = 0; i < (quick ? 20 : 500); i++) @autoreleasepool {
    int column = i % 60, row = i / 60 % 7;
    Box out[kMaxBoxes], area = {200, 300, 1600, 300};
    for (int y = 0; y < 40; y++) {
      uint8_t *at = base + (size_t)(area.y + 5 + row * 41 + y) * rowBytes + (size_t)(area.x + 20 + column * 25) * 4;
      for (int x = 0; x < 24 * 4; x++) if (x % 4 != 3) at[x] = (uint8_t)(((x / 4 * 7) ^ (y * 5) ^ i) % 11 * 25);
    }
    Update u = TrimUpdate(&trimmer, base, rowBytes, &area, 1, out, NULL, NULL);
    PrintUpdate(@"made up", u, CountMissed(&trimmer, base, rowBytes));
    Pause(0.01);
  }
  TrimmerFree(&trimmer);
  free(base);
}

- (void)run {
  [self madeUp];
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
    dispatch_semaphore_wait(listed, DISPATCH_TIME_FOREVER);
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

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    if (argc < 4) {
      fprintf(stderr, "usage: capture-cost <width> <height> <hidpi 0|1> [quick]\n");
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
            @"hz": @(CGDisplayModeGetRefreshRate(mode)), @"quick": @(argc > 4)});
    CGDisplayModeRelease(mode);
    if (CGMainDisplayID() != display.displayID || pixels[0] != width || pixels[1] != height ||
        points.width != (hiDPI ? width / 2 : width)) Fail(@"the main display is not the one asked for");

    Bench *bench = [[Bench alloc] initWithWidth:width height:height quick:argc > 4];
    NSThread *thread = [[NSThread alloc] initWithTarget:bench selector:@selector(run) object:nil];
    thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [thread start];
    [NSApp run];
  }
}
