// For CI only (stop-sharing-ci.js): "Stop Sharing" without the button.
// Loaded into the video service, it ends one of the service's real streams and
// then tells the service what ScreenCaptureKit tells it when somebody at the Mac
// stopped that stream: SCStreamErrorUserStopped (-3817).
//
// JL_STOP_SHARING is a file. The words in it, "picture" and "sound", say which
// streams, one after the other; then it is removed. When the service has taken
// the first report, the viewer's two ports get the word STOP: what the service
// had sent by then arrives before it. After the word "stays" the picture's
// stream goes on when the service ends it, and the service gets an error.
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <arpa/inet.h>
#import <objc/runtime.h>
#import <sys/socket.h>

typedef id (*Init)(id, SEL, SCContentFilter *, SCStreamConfiguration *, id<SCStreamDelegate>);
typedef void (*Stop)(id, SEL, void (^)(NSError *));
static Init realInit;
static Stop realStop;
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

static void mark(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    for (int i = 0; i < 2; i++) {
        struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET, .sin_port = htons(i ? 38146 : 38402), .sin_addr = {htonl(INADDR_LOOPBACK)}};
        sendto(s, "STOP", 4, 0, (struct sockaddr *)&to, sizeof to);
    }
    close(s);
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
        [delegate stream:stream didStopWithError:[NSError errorWithDomain:SCStreamErrorDomain code:SCStreamErrorUserStopped
                                                                  userInfo:@{NSLocalizedDescriptionKey: @"made up by stop-sharing-ci"}]];
        if (first) mark();
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}

static IMP replace(SEL name, IMP with) { return method_setImplementation(class_getInstanceMethod([SCStream class], name), with); }

__attribute__((constructor)) static void begin(void) {
    const char *path = getenv("JL_STOP_SHARING");
    if (!path) return;
    streams = [NSMutableArray new];
    realInit = (Init)replace(@selector(initWithFilter:configuration:delegate:), (IMP)noteStream);
    realStop = (Stop)replace(@selector(stopCaptureWithCompletionHandler:), (IMP)stopStream);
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
