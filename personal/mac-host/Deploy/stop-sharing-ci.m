// For CI only (stop-sharing-ci.js): "Stop Sharing" without the button.
// Loaded into the video service, it ends one of the service's real streams and
// then tells the service what ScreenCaptureKit tells it when somebody at the Mac
// stopped that stream: SCStreamErrorUserStopped (-3817).
//
// JL_STOP_SHARING is a file. The words in it, "picture" and "sound", say which
// streams, one after the other; then it is removed. After the word "stays" the
// picture's stream goes on when the service ends it, and the service gets an error.
//
// Around the first report the viewer's two ports get three marks, each with the
// milliseconds since the first one: SOON right before the service is told, SHUT
// when it makes the file that says that the stop holds (it has closed its way out
// by then, and has not let go of the lock yet), DONE when it has returned.
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <arpa/inet.h>
#import <objc/runtime.h>
#import <sys/socket.h>

typedef id (*Init)(id, SEL, SCContentFilter *, SCStreamConfiguration *, id<SCStreamDelegate>);
typedef void (*Stop)(id, SEL, void (^)(NSError *));
typedef BOOL (*Create)(id, SEL, NSString *, NSData *, NSDictionary *);
static Init realInit;
static Stop realStop;
static Create realCreate;
static NSMutableArray<NSArray *> *streams;  // name, stream, delegate; the newest last
static _Atomic BOOL stays;

static id noteStream(id self, SEL command, SCContentFilter *filter, SCStreamConfiguration *configuration, id<SCStreamDelegate> delegate) {
    NSString *name = configuration.capturesAudio ? @"sound" : @"picture";
    id stream = realInit(self, command, filter, configuration, delegate);
    if (stream && delegate) {
        @synchronized (streams) { [streams addObject:@[name, stream, delegate]]; }
    }
    return stream;
}

static void stopStream(id self, SEL command, void (^done)(NSError *)) {
    BOOL picture = NO;
    @synchronized (streams) {
        for (NSArray *s in streams) if (s[1] == self) picture = [s[0] isEqual:@"picture"];
    }
    if (picture && stays) done([NSError errorWithDomain:SCStreamErrorDomain code:SCStreamErrorInternalError userInfo:nil]);
    else realStop(self, command, done);
}

static void mark(const char *word) {
    static uint64_t soon;
    static int s = -1;
    if (s < 0) s = socket(AF_INET, SOCK_DGRAM, 0);
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (strcmp(word, "SOON") == 0) soon = now;
    char text[32];
    const int n = snprintf(text, sizeof text, "%s %.3f", word, (now - soon) / 1e6);
    for (int i = 0; i < 2; i++) {
        struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(i ? 38146 : 38402), .sin_addr = {htonl(INADDR_LOOPBACK)}};
        sendto(s, text, n, 0, (struct sockaddr *)&to, sizeof to);
    }
}

static BOOL createFile(id self, SEL command, NSString *path, NSData *contents, NSDictionary *attributes) {
    if ([path containsString:@".plist.stopped-"]) mark("SHUT");
    return realCreate(self, command, path, contents, attributes);
}

static void stopSharing(NSString *name, BOOL first) {
    NSArray *newest = nil;
    @synchronized (streams) {
        for (NSArray *s in streams) if ([s[0] isEqual:name]) newest = [[s retain] autorelease];
    }
    if (!newest) return;
    SCStream *stream = newest[1];
    id<SCStreamDelegate> delegate = newest[2];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    realStop(stream, @selector(stopCaptureWithCompletionHandler:), ^(NSError *error) {
        if (first) mark("SOON");
        [delegate stream:stream didStopWithError:[NSError errorWithDomain:SCStreamErrorDomain code:SCStreamErrorUserStopped
                                                                  userInfo:@{NSLocalizedDescriptionKey: @"made up by stop-sharing-ci"}]];
        if (first) mark("DONE");
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}

static IMP replace(Class class, SEL name, IMP with) { return method_setImplementation(class_getInstanceMethod(class, name), with); }

__attribute__((constructor)) static void begin(void) {
    const char *path = getenv("JL_STOP_SHARING");
    if (!path) return;
    streams = [NSMutableArray new];
    realInit = (Init)replace([SCStream class], @selector(initWithFilter:configuration:delegate:), (IMP)noteStream);
    realStop = (Stop)replace([SCStream class], @selector(stopCaptureWithCompletionHandler:), (IMP)stopStream);
    realCreate = (Create)replace([NSFileManager class], @selector(createFileAtPath:contents:attributes:), (IMP)createFile);
    NSString *file = [[NSString alloc] initWithUTF8String:path];
    [NSThread detachNewThreadWithBlock:^{
        for (;;) {
            @autoreleasepool {
                NSString *words = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil];
                if (words.length) {
                    [NSFileManager.defaultManager removeItemAtPath:file error:nil];
                    BOOL first = YES;
                    for (NSString *word in [words componentsSeparatedByString:@" "]) {
                        if ([word isEqual:@"stays"]) { stays = YES; continue; }
                        stopSharing(word, first);
                        first = NO;
                    }
                }
                usleep(20000);
            }
        }
    }];
}
