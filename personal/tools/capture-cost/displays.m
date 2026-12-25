// The displays before and after a run, and putting them back.
//
//   displays list               one line for each display
//   displays check <list>       compares with a kept list; exits 1 and tells what is different
//   displays restore <list>     puts all of them back in one change, then checks. It changes
//                               nothing, tells why and exits 1 when a display or a mode is gone,
//                               a display is there that is not in the list, or one mirrors
//                               another than in the list
//   displays restore <list> <UUID>
//                               the same while this one display more is there, which is moved to
//                               the right of the others. For the test on a runner only
//   displays other              the list with the main display in another mode, to try "restore"
//                               with. Changes nothing. Exits 3 when it has no other mode, and 1
//                               when macOS does not tell
//
// A line: UUID, main or other, origin and size in points, size in pixels, Hz,
// and the display that it mirrors.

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

static NSString *Mirrors(CGDirectDisplayID display) {
  CGDirectDisplayID mirrored = CGDisplayMirrorsDisplay(display);
  return [@"mirrors=" stringByAppendingString:mirrored ? Name(mirrored) : @"none"];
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
    [lines addObject:[NSString stringWithFormat:@"%@ %@ at=%d,%d %@ %@", name, display == CGMainDisplayID() ? @"main" : @"other",
                                                (int)origin.x, (int)origin.y, ModeText(mode), Mirrors(display)]];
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

/// The mode of a display that reads like this, or NULL. The caller releases it.
static CGDisplayModeRef CopyMode(CGDirectDisplayID display, NSString *wanted) {
  NSDictionary *all = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES};
  NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(display, (__bridge CFDictionaryRef)all));
  for (id each in modes) {
    if ([ModeText((__bridge CGDisplayModeRef)each) isEqualToString:wanted]) return CGDisplayModeRetain((__bridge CGDisplayModeRef)each);
  }
  return NULL;
}

/// Adds one display of the list to the change. Tells what is wrong and returns NO.
static BOOL Add(CGDisplayConfigRef change, NSString *line, NSDictionary<NSString *, NSNumber *> *online, CGRect *place) {
  NSArray<NSString *> *word = [line componentsSeparatedByString:@" "];
  int x = 0, y = 0, width = 0, height = 0;
  if (sscanf(word[2].UTF8String, "at=%d,%d", &x, &y) != 2 || sscanf(word[3].UTF8String, "points=%dx%d", &width, &height) != 2) {
    printf("cannot read: %s\n", line.UTF8String);
    return NO;
  }
  if (!online[word[0]]) {
    printf("not there any more: %s\n", word[0].UTF8String);
    return NO;
  }
  CGDirectDisplayID display = online[word[0]].unsignedIntValue;
  NSString *wanted = [[word subarrayWithRange:NSMakeRange(3, 3)] componentsJoinedByString:@" "];
  CGDisplayModeRef now = CGDisplayCopyDisplayMode(display);
  BOOL right = now && [ModeText(now) isEqualToString:wanted];
  if (now) CGDisplayModeRelease(now);
  if (!right) {
    CGDisplayModeRef mode = CopyMode(display, wanted);
    if (!mode) {
      printf("no such mode any more: %s %s\n", word[0].UTF8String, wanted.UTF8String);
      return NO;
    }
    CGError error = CGConfigureDisplayWithDisplayMode(change, display, mode, NULL);
    CGDisplayModeRelease(mode);
    if (error != kCGErrorSuccess) {
      printf("macOS does not take the mode: %s %s (%d)\n", word[0].UTF8String, wanted.UTF8String, error);
      return NO;
    }
  }
  CGError error = CGConfigureDisplayOrigin(change, display, x, y);
  if (error != kCGErrorSuccess) printf("macOS does not take the place: %s (%d)\n", line.UTF8String, error);
  *place = CGRectMake(x, y, width, height);
  return error == kCGErrorSuccess;
}

/// Whether the displays that are there are those of the list, and mirror what they do in it.
/// Tells every one that does not fit. Only `extra` may be there without being in the list.
static BOOL Fits(NSArray<NSString *> *kept, NSString *extra) {
  NSDictionary<NSString *, NSNumber *> *online = Online();
  NSMutableDictionary<NSString *, NSString *> *mirrors = [NSMutableDictionary dictionary];
  if (extra) mirrors[extra] = @"mirrors=none";
  for (NSString *line in kept) {
    NSArray<NSString *> *word = [line componentsSeparatedByString:@" "];
    mirrors[word[0]] = word[6];
  }
  BOOL fits = online != nil;
  for (NSString *name in online) {
    NSString *before = mirrors[name], *now = Mirrors(online[name].unsignedIntValue);
    if ([now isEqualToString:before]) continue;
    if (before) printf("mirroring is not as in the list: %s %s, now %s\n", name.UTF8String, before.UTF8String, now.UTF8String);
    else printf("not in the list: %s\n", name.UTF8String);
    fits = NO;
  }
  return fits;
}

/// All of it in one change, until the login session ends, or nothing of it.
static BOOL Restore(NSArray<NSString *> *kept, NSString *extra) {
  NSDictionary<NSString *, NSNumber *> *online = Online();
  CGDisplayConfigRef change = NULL;
  if (!online || CGBeginDisplayConfiguration(&change) != kCGErrorSuccess) {
    printf("macOS does not let the displays be changed\n");
    return NO;
  }
  int right = 0;
  BOOL good = YES;
  for (NSString *line in kept) {
    CGRect place = CGRectNull;
    if (!Add(change, line, online, &place)) {
      good = NO;  // the others are looked at too, to tell all that is wrong
      continue;
    }
    right = MAX(right, (int)CGRectGetMaxX(place));
  }
  if (extra && online[extra] && CGConfigureDisplayOrigin(change, online[extra].unsignedIntValue, right, 0) != kCGErrorSuccess) {
    printf("macOS does not take the place: %s\n", extra.UTF8String);
    good = NO;
  }
  if (!Fits(kept, extra) || !good) {
    CGCancelDisplayConfiguration(change);
    return NO;
  }
  CGError error = CGCompleteDisplayConfiguration(change, kCGConfigureForSession);
  if (error != kCGErrorSuccess) printf("macOS did not take the change (%d)\n", error);
  return error == kCGErrorSuccess;
}

/// The list, with the main display in the usable mode that is nearest to its own.
/// Empty when it has no other, nil when macOS does not tell. Changes nothing: "restore"
/// with this list does, to try that "restore" works.
static NSArray<NSString *> *Other(void) {
  NSArray<NSString *> *lines = List();
  NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(CGMainDisplayID(), NULL));
  CGDisplayModeRef now = CGDisplayCopyDisplayMode(CGMainDisplayID());
  if (!lines || modes.count == 0 || !now) return nil;
  NSString *own = ModeText(now), *best = nil;
  double least = 0;
  for (id each in modes) {
    CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
    double wide = (double)CGDisplayModeGetWidth(mode) - (double)CGDisplayModeGetWidth(now);
    double high = (double)CGDisplayModeGetHeight(mode) - (double)CGDisplayModeGetHeight(now);
    double far = fabs(wide) + fabs(high);
    if (far == 0 || !CGDisplayModeIsUsableForDesktopGUI(mode) || (best && far >= least)) continue;
    best = ModeText(mode);
    least = far;
  }
  CGDisplayModeRelease(now);
  if (!best) return @[];
  NSMutableArray *other = [NSMutableArray array];
  for (NSString *line in lines) [other addObject:[line containsString:@" main "] ? [line stringByReplacingOccurrencesOfString:own withString:best] : line];
  return other;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    NSString *what = argc > 1 ? @(argv[1]) : @"";
    BOOL other = [what isEqualToString:@"other"];
    if ((other || [what isEqualToString:@"list"]) && argc == 2) {
      NSArray<NSString *> *lines = other ? Other() : List();
      for (NSString *line in lines) printf("%s\n", line.UTF8String);
      return !lines ? 1 : lines.count ? 0 : 3;
    }
    BOOL restore = [what isEqualToString:@"restore"];
    if (!(argc == 3 && [what isEqualToString:@"check"]) && !(restore && (argc == 3 || argc == 4))) {
      fprintf(stderr, "usage: displays list | other | check <list> | restore <list> [<UUID>]\n");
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
      if (!Restore(kept, argc == 4 ? @(argv[3]) : nil)) {
        puts(tried ? "nothing more was changed" : "nothing was changed");
        return 1;
      }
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
