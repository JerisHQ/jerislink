// The displays before and after a run, and putting them back.
//
//   displays list               one line for each display
//   displays check <list>       compares with a kept list; exits 1 and tells what is different
//   displays restore <list>     puts all of them back in one change, then checks. When one is
//                               gone, or a mode, it changes nothing, tells so and exits 1
//   displays other              the list with the main display in another mode, to try "restore"
//                               with; exits 1 when it has no other. Changes nothing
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

/// A display that is not in the list is moved only when it is in the place of the main one.
static BOOL MoveAway(CGDisplayConfigRef change, NSArray<NSString *> *kept, NSDictionary<NSString *, NSNumber *> *online, CGRect mainPlace, int right) {
  for (NSString *name in online) {
    BOOL listed = NO;
    for (NSString *line in kept) listed |= [line hasPrefix:[name stringByAppendingString:@" "]];
    CGDirectDisplayID display = online[name].unsignedIntValue;
    CGRect place = CGDisplayBounds(display);
    if (listed || !CGRectIntersectsRect(place, mainPlace)) continue;
    CGError error = CGConfigureDisplayOrigin(change, display, right, 0);
    printf("not in the list, and in the place of the main one: %s, from %d,%d to %d,0 (%d)\n", name.UTF8String, (int)place.origin.x, (int)place.origin.y, right, error);
    if (error != kCGErrorSuccess) return NO;
    right += (int)place.size.width;
  }
  return YES;
}

/// All of it in one change, until the login session ends, or nothing of it.
static BOOL Restore(NSArray<NSString *> *kept) {
  NSDictionary<NSString *, NSNumber *> *online = Online();
  CGDisplayConfigRef change = NULL;
  if (!online || CGBeginDisplayConfiguration(&change) != kCGErrorSuccess) {
    printf("macOS does not let the displays be changed\n");
    return NO;
  }
  CGRect mainPlace = CGRectNull;
  int right = 0;
  BOOL good = YES;
  for (NSString *line in kept) {
    CGRect place = CGRectNull;
    if (!Add(change, line, online, &place)) {
      good = NO;  // the others are looked at too, to tell all that is wrong
      continue;
    }
    if ([line containsString:@" main "]) mainPlace = place;
    right = MAX(right, (int)CGRectGetMaxX(place));
  }
  if (!good || !MoveAway(change, kept, online, mainPlace, right)) {
    CGCancelDisplayConfiguration(change);
    return NO;
  }
  CGError error = CGCompleteDisplayConfiguration(change, kCGConfigureForSession);
  if (error != kCGErrorSuccess) printf("macOS did not take the change (%d)\n", error);
  return error == kCGErrorSuccess;
}

/// The list, with the main display in the usable mode that is nearest to its own.
/// Changes nothing: "restore" with this list does, to try that "restore" works.
static NSArray<NSString *> *Other(void) {
  NSArray<NSString *> *lines = List();
  CGDisplayModeRef now = CGDisplayCopyDisplayMode(CGMainDisplayID());
  if (!lines || !now) return nil;
  NSString *own = ModeText(now), *best = nil;
  double least = 0;
  for (id each in CFBridgingRelease(CGDisplayCopyAllDisplayModes(CGMainDisplayID(), NULL))) {
    CGDisplayModeRef mode = (__bridge CGDisplayModeRef)each;
    double wide = (double)CGDisplayModeGetWidth(mode) - (double)CGDisplayModeGetWidth(now);
    double high = (double)CGDisplayModeGetHeight(mode) - (double)CGDisplayModeGetHeight(now);
    double far = fabs(wide) + fabs(high);
    if (far == 0 || !CGDisplayModeIsUsableForDesktopGUI(mode) || (best && far >= least)) continue;
    best = ModeText(mode);
    least = far;
  }
  CGDisplayModeRelease(now);
  if (!best) return nil;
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
      return lines ? 0 : 1;
    }
    BOOL restore = [what isEqualToString:@"restore"];
    if (argc != 3 || !(restore || [what isEqualToString:@"check"])) {
      fprintf(stderr, "usage: displays list | other | check <list> | restore <list>\n");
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
      if (!Restore(kept)) {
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
