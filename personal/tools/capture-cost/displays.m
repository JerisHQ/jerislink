// The displays before and after a run, and putting them back.
//
//   displays list               one line for each display
//   displays check <list>       compares with a kept list; exits 1 and tells what is different
//   displays restore <list>     puts the displays that are still there back, then checks
//
// A line: UUID, main or other, origin and size in points, size in pixels, Hz,
// and the display that it mirrors. Mirroring is only told, not put back.

#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#import <limits.h>
#import <mach-o/dyld.h>
#import <stdlib.h>
#import <unistd.h>

enum { kMost = 32, kTries = 3 };
static const char *const kTried = "CAPTURE_COST_DISPLAYS_TRIED";

static NSString *Name(CGDirectDisplayID display) {
  CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(display);
  if (!uuid) return [NSString stringWithFormat:@"display-%u", display];
  NSString *name = CFBridgingRelease(CFUUIDCreateString(NULL, uuid));
  CFRelease(uuid);
  return name;
}

/// Name and number of every display, or nil when macOS does not tell.
static NSDictionary<NSString *, NSNumber *> *Online(void) {
  CGDirectDisplayID ids[kMost];
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(kMost, ids, &count) != kCGErrorSuccess || count == 0) return nil;
  NSMutableDictionary *online = [NSMutableDictionary dictionary];
  for (uint32_t i = 0; i < count; i++) online[Name(ids[i])] = @(ids[i]);
  return online.count == count ? online : nil;
}

static NSString *ModeText(CGDisplayModeRef mode) {
  return [NSString stringWithFormat:@"points=%zux%zu pixels=%zux%zu hz=%.2f", CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
                                    CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode), CGDisplayModeGetRefreshRate(mode)];
}

static NSArray<NSString *> *List(void) {
  NSDictionary<NSString *, NSNumber *> *online = Online();
  if (!online) return nil;
  NSMutableArray *lines = [NSMutableArray array];
  for (NSString *name in online) {
    CGDirectDisplayID display = online[name].unsignedIntValue;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
    if (!mode) return nil;
    CGPoint origin = CGDisplayBounds(display).origin;
    CGDirectDisplayID mirrored = CGDisplayMirrorsDisplay(display);
    [lines addObject:[NSString stringWithFormat:@"%@ %@ at=%d,%d %@ mirrors=%@", name, display == CGMainDisplayID() ? @"main" : @"other",
                                                (int)origin.x, (int)origin.y, ModeText(mode), mirrored ? Name(mirrored) : @"none"]];
    CGDisplayModeRelease(mode);
  }
  return [lines sortedArrayUsingSelector:@selector(compare:)];
}

/// The lines of a kept list, or nil when it is not one.
static NSArray<NSString *> *Kept(const char *path) {
  NSString *text = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:NULL];
  NSMutableArray *lines = [NSMutableArray array];
  for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
    if (line.length == 0) continue;
    if ([line componentsSeparatedByString:@" "].count != 7) return nil;
    [lines addObject:line];
  }
  return lines.count ? lines : nil;
}

static BOOL Same(NSArray<NSString *> *kept, BOOL tell) {
  NSArray<NSString *> *now = List();
  if (!now) {
    if (tell) printf("macOS does not tell the displays\n");
    return NO;
  }
  if ([kept isEqualToArray:now]) return YES;
  if (!tell) return NO;
  for (NSString *line in kept) if (![now containsObject:line]) printf("before: %s\n", line.UTF8String);
  for (NSString *line in now) if (![kept containsObject:line]) printf("now:    %s\n", line.UTF8String);
  return NO;
}

/// Starts this program again. Returns only when that does not work.
static void Again(const char *argv[], int tried) {
  char path[PATH_MAX];
  uint32_t size = sizeof path;
  if (_NSGetExecutablePath(path, &size) != 0) return;
  setenv(kTried, [NSString stringWithFormat:@"%d", tried].UTF8String, 1);
  fflush(stdout);
  execv(path, (char *const *)argv);
}

/// All of it in one change, until the login session ends.
static BOOL Restore(NSArray<NSString *> *kept) {
  NSDictionary<NSString *, NSNumber *> *online = Online();
  CGDisplayConfigRef change = NULL;
  if (!online || CGBeginDisplayConfiguration(&change) != kCGErrorSuccess) return NO;
  NSMutableDictionary<NSString *, NSNumber *> *added = [online mutableCopy];
  int right = 0;
  for (NSString *line in kept) {
    NSArray<NSString *> *word = [line componentsSeparatedByString:@" "];
    int x = 0, y = 0, width = 0;
    [added removeObjectForKey:word[0]];
    if (!online[word[0]]) {
      printf("not there any more: %s\n", word[0].UTF8String);
      continue;
    }
    if (sscanf(word[2].UTF8String, "at=%d,%d", &x, &y) != 2 || sscanf(word[3].UTF8String, "points=%dx", &width) != 1) {
      CGCancelDisplayConfiguration(change);
      return NO;
    }
    CGDirectDisplayID display = online[word[0]].unsignedIntValue;
    NSString *wanted = [[word subarrayWithRange:NSMakeRange(3, 3)] componentsJoinedByString:@" "];
    CGDisplayModeRef now = CGDisplayCopyDisplayMode(display);
    BOOL other = !now || ![ModeText(now) isEqualToString:wanted];
    if (now) CGDisplayModeRelease(now);
    if (other) {
      NSDictionary *all = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
      NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(display, (__bridge CFDictionaryRef)all));
      BOOL found = NO;
      for (id each in modes) {
        CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
        if (found || ![ModeText(mode) isEqualToString:wanted]) continue;
        found = CGConfigureDisplayWithDisplayMode(change, display, mode, NULL) == kCGErrorSuccess;
      }
      if (!found) printf("no such mode any more: %s %s\n", word[0].UTF8String, wanted.UTF8String);
    }
    CGConfigureDisplayOrigin(change, display, x, y);
    right = MAX(right, x + width);
  }
  // A display that is not in the list must not keep the place of the main one.
  for (NSString *name in added) {
    CGDirectDisplayID display = added[name].unsignedIntValue;
    CGConfigureDisplayOrigin(change, display, right, 0);
    right += (int)CGDisplayBounds(display).size.width;
  }
  return CGCompleteDisplayConfiguration(change, kCGConfigureForSession) == kCGErrorSuccess;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    NSString *what = argc > 1 ? @(argv[1]) : @"";
    if ([what isEqualToString:@"list"] && argc == 2) {
      NSArray<NSString *> *lines = List();
      for (NSString *line in lines) printf("%s\n", line.UTF8String);
      return lines ? 0 : 1;
    }
    BOOL restore = [what isEqualToString:@"restore"];
    if (argc != 3 || !(restore || [what isEqualToString:@"check"])) {
      fprintf(stderr, "usage: displays list | check <list> | restore <list>\n");
      return 2;
    }
    NSArray<NSString *> *kept = Kept(argv[2]);
    if (!kept) {
      fprintf(stderr, "not a list of displays: %s\n", argv[2]);
      return 2;
    }
    const char *text = getenv(kTried);
    int tried = text ? atoi(text) : 0;
    if (restore && tried < kTries && !Same(kept, NO)) {
      printf("putting them back, time %d\n", tried + 1);
      if (!Restore(kept)) printf("macOS did not take the change\n");
      // Another program may move them once more. This one would not see that: after
      // its own change it keeps telling the places it has set. A new one sees them.
      [NSThread sleepForTimeInterval:2];
      Again(argv, tried + 1);
      printf("could not look again\n");
      return 1;
    }
    if (!Same(kept, YES)) return 1;
    printf("the displays are as in the list\n");
    return 0;
  }
}
