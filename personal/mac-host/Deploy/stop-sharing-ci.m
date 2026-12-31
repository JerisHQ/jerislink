// For CI only (stop-sharing-ci.js): "Stop Sharing" without somebody who clicks.
// Loaded into the video service, it ends one of the service's real streams and
// then tells the service what ScreenCaptureKit tells it when somebody at the Mac
// stopped that stream: SCStreamErrorUserStopped (-3817).
//
// JL_STOP_SHARING is a file. The words in it, "picture" and "sound", say which
// streams, one after the other; then it is removed.
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <objc/runtime.h>

typedef id (*Init)(id, SEL, SCContentFilter *, SCStreamConfiguration *, id<SCStreamDelegate>);
static Init realInit;
static NSMutableArray<NSArray *> *streams;  // name, stream, delegate; the newest last

static id noteStream(id self, SEL command, SCContentFilter *filter, SCStreamConfiguration *configuration, id<SCStreamDelegate> delegate) {
    NSString *name = configuration.capturesAudio ? @"sound" : @"picture";
    id stream = realInit(self, command, filter, configuration, delegate);
    if (stream && delegate) {
        @synchronized (streams) { [streams addObject:@[name, stream, delegate]]; }
    }
    return stream;
}

static void stopSharing(NSString *name) {
    NSArray *newest = nil;
    @synchronized (streams) {
        for (NSArray *s in streams) if ([s[0] isEqual:name]) newest = [[s retain] autorelease];
    }
    if (!newest) return;
    SCStream *stream = newest[1];
    id<SCStreamDelegate> delegate = newest[2];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [stream stopCaptureWithCompletionHandler:^(NSError *error) {
        [delegate stream:stream didStopWithError:[NSError errorWithDomain:SCStreamErrorDomain code:SCStreamErrorUserStopped
                                                                  userInfo:@{NSLocalizedDescriptionKey: @"made up by stop-sharing-ci"}]];
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}

__attribute__((constructor)) static void begin(void) {
    const char *path = getenv("JL_STOP_SHARING");
    if (!path) return;
    streams = [NSMutableArray new];
    Method method = class_getInstanceMethod([SCStream class], @selector(initWithFilter:configuration:delegate:));
    realInit = (Init)method_setImplementation(method, (IMP)noteStream);
    NSString *file = [[NSString alloc] initWithUTF8String:path];
    [NSThread detachNewThreadWithBlock:^{
        for (;;) {
            @autoreleasepool {
                NSString *words = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil];
                if (words.length) {
                    [NSFileManager.defaultManager removeItemAtPath:file error:nil];
                    for (NSString *name in [words componentsSeparatedByString:@" "]) stopSharing(name);
                }
                usleep(20000);
            }
        }
    }];
}
