// Temporary, for this branch's CI only, removed before review.
//
// Where does ScreenCaptureKit put a display's picture in a frame of another
// shape, and what is in the border? Shows a white window over each display,
// captures it with several configurations and measures the frame.
//
//   clang -fobjc-arc placement.m -o placement -framework AppKit \
//     -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo -framework CoreGraphics

#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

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
@property(copy, nonatomic) id terminationHandler;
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

static void Pump(double seconds) {
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
  do {
    @autoreleasepool {
      NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                          untilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]
                                             inMode:NSDefaultRunLoopMode
                                            dequeue:YES];
      if (event) [NSApp sendEvent:event];
    }
  } while ([end timeIntervalSinceNow] > 0);
}

// MARK: one captured frame

@interface Grab : NSObject <SCStreamOutput, SCStreamDelegate>
@property(atomic, strong) id frame;        // CVPixelBuffer
@property(atomic, strong) NSString *info;
@property(atomic, strong) NSString *problem;
@property(atomic) int frames;
@end

@implementation Grab
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
  NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  NSDictionary *a = attachments.firstObject;
  if ([a[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
  CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
  if (image == NULL) return;
  CGRect content = CGRectNull, bounding = CGRectNull;
  if (a[SCStreamFrameInfoContentRect]) {
    CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)a[SCStreamFrameInfoContentRect], &content);
  }
  if (a[SCStreamFrameInfoBoundingRect]) {
    CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)a[SCStreamFrameInfoBoundingRect], &bounding);
  }
  self.info = [NSString stringWithFormat:@"contentRect=%.3f,%.3f,%.3fx%.3f contentScale=%@ scaleFactor=%@ boundingRect=%.3f,%.3f,%.3fx%.3f",
      content.origin.x, content.origin.y, content.size.width, content.size.height,
      a[SCStreamFrameInfoContentScale], a[SCStreamFrameInfoScaleFactor],
      bounding.origin.x, bounding.origin.y, bounding.size.width, bounding.size.height];
  self.frame = (__bridge id)image;
  self.frames += 1;
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
  self.problem = [NSString stringWithFormat:@"stopped: %@", error];
}
@end

static Grab *Capture(SCDisplay *display, SCStreamConfiguration *config) {
  Grab *grab = [[Grab alloc] init];
  SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
  SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:grab];
  NSError *error = nil;
  dispatch_queue_t queue = dispatch_queue_create("grab", DISPATCH_QUEUE_SERIAL);
  if (![stream addStreamOutput:grab type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error]) {
    grab.problem = [NSString stringWithFormat:@"addStreamOutput: %@", error];
    return grab;
  }
  [stream startCaptureWithCompletionHandler:^(NSError *e) {
    if (e) grab.problem = [NSString stringWithFormat:@"startCapture: %@", e];
  }];
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:6];
  while (grab.frame == nil && grab.problem == nil && [end timeIntervalSinceNow] > 0) Pump(0.02);
  if (grab.frame) Pump(0.25);  // the newest of the first frames
  if (grab.frame == nil && grab.problem == nil) grab.problem = @"no complete frame in 6 s";
  __block BOOL stopped = NO;
  [stream stopCaptureWithCompletionHandler:^(NSError *e) { stopped = YES; }];
  end = [NSDate dateWithTimeIntervalSinceNow:3];
  while (!stopped && [end timeIntervalSinceNow] > 0) Pump(0.02);
  return grab;
}

// MARK: what is in it

static NSString *Values(CVPixelBufferRef b, int x, int y) {
  const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(b, 0);
  const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(b, 1);
  size_t ls = CVPixelBufferGetBytesPerRowOfPlane(b, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(b, 1);
  const uint8_t *c = chroma + (size_t)(y / 2) * cs + (size_t)(x / 2) * 2;
  return [NSString stringWithFormat:@"%d/%d/%d", luma[(size_t)y * ls + (size_t)x], c[0], c[1]];
}

static NSString *Measure(CVPixelBufferRef b) {
  CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(b, 0);
  size_t stride = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
  int w = (int)CVPixelBufferGetWidth(b), h = (int)CVPixelBufferGetHeight(b);
  int left = w, right = -1, top = h, bottom = -1;
  for (int y = 0; y < h; y++) {
    const uint8_t *row = luma + (size_t)y * stride;
    for (int x = 0; x < w; x++) {
      if (row[x] < 128) continue;
      if (x < left) left = x;
      if (x > right) right = x;
      if (y < top) top = y;
      if (y > bottom) bottom = y;
    }
  }
  NSMutableString *out = [NSMutableString stringWithFormat:@"frame=%dx%d ", w, h];
  if (right < 0) {
    [out appendFormat:@"no bright pixel, centre=%@", Values(b, w / 2, h / 2)];
  } else {
    [out appendFormat:@"picture=%d,%d,%dx%d border left=%d right=%d top=%d bottom=%d", left, top, right - left + 1,
                      bottom - top + 1, left, w - 1 - right, top, h - 1 - bottom];
    int cx = (left + right) / 2, cy = (top + bottom) / 2;
    [out appendFormat:@" centre=%@ corner=%@,%@", Values(b, cx, cy), Values(b, 0, 0), Values(b, w - 1, h - 1)];
    // Y/Cb/Cr across each edge, from three pixels outside to two inside.
    [out appendString:@"\n      top edge:"];
    for (int y = top - 3; y <= top + 2; y++) if (y >= 0) [out appendFormat:@" %d=%@", y, Values(b, cx, y)];
    [out appendString:@"\n      bottom edge:"];
    for (int y = bottom - 2; y <= bottom + 3; y++) if (y < h) [out appendFormat:@" %d=%@", y, Values(b, cx, y)];
    [out appendString:@"\n      left edge:"];
    for (int x = left - 3; x <= left + 2; x++) if (x >= 0) [out appendFormat:@" %d=%@", x, Values(b, x, cy)];
    [out appendString:@"\n      right edge:"];
    for (int x = right - 2; x <= right + 3; x++) if (x < w) [out appendFormat:@" %d=%@", x, Values(b, x, cy)];
  }
  CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  return out;
}

typedef struct {
  const char *name;
  int width, height;
  BOOL video;       // 420v, else 420f
  BOOL stretch;     // preservesAspectRatio = NO
  BOOL black;       // backgroundColor set to black
  CGRect rect;      // destinationRect; null = not set
} Case;

static void Run(SCDisplay *display, Case c) {
  @autoreleasepool {
    SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
    config.width = (size_t)c.width;
    config.height = (size_t)c.height;
    config.minimumFrameInterval = CMTimeMake(1, 60);
    config.queueDepth = 3;
    config.preservesAspectRatio = !c.stretch;
    config.pixelFormat = c.video ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    config.showsCursor = NO;
    config.capturesAudio = NO;
    if (c.black) config.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    if (!CGRectIsNull(c.rect)) config.destinationRect = c.rect;
    NSString *rect = CGRectIsNull(c.rect) ? @"not set" : [NSString stringWithFormat:@"%.0f,%.0f,%.0fx%.0f",
        c.rect.origin.x, c.rect.origin.y, c.rect.size.width, c.rect.size.height];
    Grab *grab = Capture(display, config);
    printf("  %-22s %s%s%s destinationRect=%s\n", c.name, c.video ? "420v" : "420f", c.stretch ? " stretch" : "",
           c.black ? " black" : "", rect.UTF8String);
    if (grab.frame) {
      printf("      %s\n      %s frames=%d\n", Measure((__bridge CVPixelBufferRef)grab.frame).UTF8String,
             grab.info.UTF8String, grab.frames);
    } else {
      printf("      FAILED %s\n", grab.problem.UTF8String);
    }
    fflush(stdout);
  }
}

static void Report(SCDisplay *display, int frameWidth, int frameHeight) {
  CGDirectDisplayID id_ = display.displayID;
  SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
  double scale = filter.pointPixelScale;
  int pw = (int)lround(display.width * scale), ph = (int)lround(display.height * scale);
  CGRect bounds = CGDisplayBounds(id_);
  printf("DISPLAY id=%u points=%ldx%ld pointPixelScale=%.2f pixels=%dx%d bounds=%.0f,%.0f,%.0fx%.0f main=%d\n", id_,
         (long)display.width, (long)display.height, scale, pw, ph, bounds.origin.x, bounds.origin.y, bounds.size.width,
         bounds.size.height, id_ == CGMainDisplayID());

  NSWindow *window = nil;
  for (NSScreen *screen in NSScreen.screens) {
    if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] != id_) continue;
    window = [[NSWindow alloc] initWithContentRect:screen.frame styleMask:NSWindowStyleMaskBorderless
                                           backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.level = CGShieldingWindowLevel();
    window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
    window.backgroundColor = NSColor.whiteColor;
    window.opaque = YES;
    window.hasShadow = NO;
    [window setFrame:screen.frame display:YES];
    [window orderFrontRegardless];
  }
  if (window == nil) printf("  no NSScreen for it: captured as it is\n");
  Pump(0.7);

  // The picture without a border, in the middle, whole pixels.
  double shape = (double)pw / ph;
  int w = frameWidth, h = frameHeight;
  int bx = MAX(0, (int)lround((w - h * shape) / 2)), by = MAX(0, (int)lround((h - w / shape) / 2));
  CGRect centred = CGRectMake(bx, by, w - 2 * bx, h - 2 * by), none = CGRectNull;
  Case cases[] = {
      {"native", pw & ~1, ph & ~1, NO, NO, NO, none},
      {"auto", w, h, NO, NO, NO, none},
      {"auto", w, h, YES, NO, NO, none},
      {"centred", w, h, NO, NO, NO, centred},
      {"centred", w, h, YES, NO, NO, centred},
      {"centred", w, h, NO, NO, YES, centred},
      {"centred", w, h, YES, NO, YES, centred},
      {"origin", w, h, NO, NO, NO, CGRectMake(0, 0, w - 2 * bx, h - 2 * by)},
      {"half size, off centre", w, h, NO, NO, NO, CGRectMake(64, 32, centred.size.width / 2, centred.size.height / 2)},
      {"whole frame", w, h, NO, NO, NO, CGRectMake(0, 0, w, h)},
      {"stretch", w, h, NO, YES, NO, none},
      {"auto, square", 1024, 1024, NO, NO, NO, none},
      {"auto, wide", 2048, 512, NO, NO, NO, none},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) Run(display, cases[i]);
  [window orderOut:nil];
  Pump(0.2);
}

static NSArray<SCDisplay *> *Displays(void) {
  __block NSArray<SCDisplay *> *found = nil;
  __block BOOL done = NO;
  [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                             onScreenWindowsOnly:YES
                                               completionHandler:^(SCShareableContent *content, NSError *error) {
    if (error) printf("shareable content: %s\n", error.description.UTF8String);
    found = content.displays;
    done = YES;
  }];
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:15];
  while (!done && [end timeIntervalSinceNow] > 0) Pump(0.02);
  if (!done) printf("shareable content: no answer in 15 s\n");
  return found;
}

static CGVirtualDisplay *AddDisplay(int width, int height, BOOL hiDPI, unsigned int serial) {
  Class descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor"), displayClass = NSClassFromString(@"CGVirtualDisplay");
  Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings"), modeClass = NSClassFromString(@"CGVirtualDisplayMode");
  if (!descriptorClass || !displayClass || !settingsClass || !modeClass) {
    printf("no virtual display classes on this system\n");
    return nil;
  }
  CGVirtualDisplayDescriptor *d = [[descriptorClass alloc] init];
  d.queue = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
  d.name = [NSString stringWithFormat:@"Probe %dx%d", width, height];
  d.whitePoint = CGPointMake(0.3125, 0.3291);
  d.bluePrimary = CGPointMake(0.1494, 0.0557);
  d.greenPrimary = CGPointMake(0.2559, 0.6983);
  d.redPrimary = CGPointMake(0.6797, 0.3203);
  d.maxPixelsWide = (unsigned int)width;
  d.maxPixelsHigh = (unsigned int)height;
  int ppi = hiDPI ? 220 : 110;
  d.sizeInMillimeters = CGSizeMake(25.4 * width / ppi, 25.4 * height / ppi);
  d.vendorID = 505;
  d.productID = 0;
  d.serialNum = serial;
  if ([d respondsToSelector:@selector(setSerialNumber:)]) d.serialNumber = serial;
  CGVirtualDisplay *display = [[displayClass alloc] initWithDescriptor:d];
  if (!display) {
    printf("virtual display %dx%d: not created\n", width, height);
    return nil;
  }
  CGVirtualDisplaySettings *settings = [[settingsClass alloc] init];
  settings.hiDPI = hiDPI ? 1 : 0;
  settings.rotation = 0;
  settings.modes = @[ [[modeClass alloc] initWithWidth:(unsigned int)(hiDPI ? width / 2 : width)
                                                height:(unsigned int)(hiDPI ? height / 2 : height)
                                           refreshRate:60] ];
  BOOL applied = [display applySettings:settings];
  printf("virtual display %dx%d hiDPI=%d: id=%u applySettings=%d\n", width, height, hiDPI, display.displayID, applied);
  return display;
}

int main(void) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("macOS %s\n", NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
    printf("screen capture permission: %d\n", CGPreflightScreenCaptureAccess());
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    Pump(0.3);

    // The host's encoded size for each (DisplayModeResolver.streamSize).
    struct { int width, height; BOOL hiDPI; int frameWidth, frameHeight; } wanted[] = {
        {1920, 1080, NO, 1920, 1088},
        {2880, 1800, YES, 2880, 1808},
        {5120, 2160, YES, 4432, 1856},
        {3456, 2234, YES, 3456, 2240},
    };
    for (SCDisplay *display in Displays()) {
      SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[] exceptingWindows:@[]];
      int pw = (int)lround(display.width * filter.pointPixelScale), ph = (int)lround(display.height * filter.pointPixelScale);
      int w = (pw + 15) / 16 * 16, h = (ph + 15) / 16 * 16;
      Report(display, w, w == pw && h == ph ? h + 16 : h);
    }
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
      CGVirtualDisplay *virtualDisplay = AddDisplay(wanted[i].width, wanted[i].height, wanted[i].hiDPI, (unsigned int)(i + 1));
      if (!virtualDisplay) continue;
      SCDisplay *found = nil;
      for (int attempt = 0; attempt < 10 && found == nil; attempt++) {
        Pump(0.5);
        for (SCDisplay *display in Displays()) if (display.displayID == virtualDisplay.displayID) found = display;
      }
      if (found) {
        Report(found, wanted[i].frameWidth, wanted[i].frameHeight);
      } else {
        printf("virtual display id=%u: ScreenCaptureKit does not list it\n", virtualDisplay.displayID);
      }
      virtualDisplay = nil;
      Pump(1);
    }
    printf("done\n");
  }
  return 0;
}
