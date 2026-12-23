// Temporary, for this branch's CI only, removed before review.
//
// Decodes the H.264 a viewer received and finds stage.m's two bands in it.
//
//   decode <file>     records of <point u32 BE> <length u32 BE> <Annex B frame>;
//                     point 0: only decoded, later frames need it
//   prints  point=<n> frame=<w>x<h> x=<first edge>,<last edge> y=<first edge>,<last edge>
//
//   clang -O2 -fobjc-arc decode.m -o decode -framework Foundation \
//     -framework CoreMedia -framework CoreVideo -framework VideoToolbox

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

/// Both edges of the bright band in a profile, in pixels: pixel k covers
/// k...k+1, and an edge is where the profile crosses half way.
static void Edges(const double *v, int n, double *first, double *last) {
  int peak = 0;
  double low = v[0];
  for (int k = 1; k < n; k++) {
    if (v[k] > v[peak]) peak = k;
    if (v[k] < low) low = v[k];
  }
  double half = (v[peak] + low) / 2;
  int a = peak, b = peak;
  while (a > 0 && v[a - 1] >= half) a--;
  while (b < n - 1 && v[b + 1] >= half) b++;
  double before = a > 0 ? v[a - 1] : low, after = b < n - 1 ? v[b + 1] : low;
  *first = (a - 1) + 0.5 + (half - before) / (v[a] - before);
  *last = b + 0.5 + (v[b] - half) / (v[b] - after);
}

static void Measure(CVPixelBufferRef image, unsigned point) {
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
  size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
  int w = (int)CVPixelBufferGetWidth(image), h = (int)CVPixelBufferGetHeight(image);
  double *columns = calloc((size_t)w, sizeof(double)), *rows = calloc((size_t)h, sizeof(double));
  for (int y = 0; y < h; y++) {
    const uint8_t *row = luma + (size_t)y * stride;
    for (int x = 0; x < w; x++) {
      columns[x] += row[x];
      rows[y] += row[x];
    }
  }
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  double left, right, top, bottom;
  Edges(columns, w, &left, &right);
  Edges(rows, h, &top, &bottom);
  printf("point=%u frame=%dx%d x=%.3f,%.3f y=%.3f,%.3f\n", point, w, h, left, right, top, bottom);
  free(columns);
  free(rows);
}

static CMVideoFormatDescriptionRef format;
static VTDecompressionSessionRef session;

static BOOL Configure(NSData *sps, NSData *pps) {
  const uint8_t *sets[] = {sps.bytes, pps.bytes};
  size_t sizes[] = {sps.length, pps.length};
  CMVideoFormatDescriptionRef next = NULL;
  OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &next);
  if (status != noErr) {
    printf("parameter sets refused: %d\n", (int)status);
    return NO;
  }
  if (session && CMFormatDescriptionEqual(next, format)) {
    CFRelease(next);
    return YES;
  }
  if (session) {
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    session = NULL;
  }
  if (format) CFRelease(format);
  format = next;
  NSDictionary *pixels = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
  status = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)pixels, NULL, &session);
  if (status != noErr) printf("no decoder: %d\n", (int)status);
  return status == noErr;
}

static BOOL Decode(const uint8_t *p, size_t n, unsigned point) {
  static NSData *sps, *pps;
  NSMutableData *slices = [NSMutableData data];
  size_t start = 0;
  BOOL open = NO, sets = NO;
  for (size_t i = 0; i <= n; i++) {
    BOOL code = i + 3 <= n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1;
    if (!code && i < n) continue;
    if (open) {
      size_t end = i;
      while (end > start && p[end - 1] == 0) end--;  // the fourth byte of the next start code
      if (end > start) {
        NSData *unit = [NSData dataWithBytes:p + start length:end - start];
        int type = p[start] & 0x1f;
        if (type == 7) { sps = unit; sets = YES; }
        if (type == 8) { pps = unit; sets = YES; }
        if (type >= 1 && type <= 5) {
          uint32_t length = CFSwapInt32HostToBig((uint32_t)unit.length);
          [slices appendBytes:&length length:4];
          [slices appendData:unit];
        }
      }
    }
    if (code) {
      start = i + 3;
      open = YES;
      i += 2;
    }
  }
  if (sets && sps && pps && !Configure(sps, pps)) return NO;
  if (!session || slices.length == 0) return NO;
  CMBlockBufferRef block = NULL;
  CMSampleBufferRef sample = NULL;
  size_t size = slices.length;
  if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, kCMBlockBufferAssureMemoryNowFlag, &block) != noErr) return NO;
  CMBlockBufferReplaceDataBytes(slices.bytes, block, 0, size);
  OSStatus status = CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &size, &sample);
  __block BOOL done = NO;
  if (status == noErr) {
    status = VTDecompressionSessionDecodeFrameWithOutputHandler(session, sample, 0, NULL,
        ^(OSStatus result, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime at, CMTime duration) {
          if (result != noErr || image == NULL) {
            printf("frame not decoded: %d\n", (int)result);
            return;
          }
          done = YES;
          if (point) Measure(image, point);
        });
    VTDecompressionSessionWaitForAsynchronousFrames(session);
  }
  if (status != noErr) printf("decode call: %d\n", (int)status);
  if (sample) CFRelease(sample);
  CFRelease(block);
  return done;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    NSData *file = argc == 2 ? [NSData dataWithContentsOfFile:@(argv[1])] : nil;
    if (!file) return 2;
    const uint8_t *p = file.bytes;
    size_t at = 0, frames = 0, failed = 0;
    while (at + 8 <= file.length) {
      @autoreleasepool {
        uint32_t point = (uint32_t)p[at] << 24 | p[at + 1] << 16 | p[at + 2] << 8 | p[at + 3];
        uint32_t length = (uint32_t)p[at + 4] << 24 | p[at + 5] << 16 | p[at + 6] << 8 | p[at + 7];
        at += 8;
        if (at + length > file.length) break;
        frames++;
        if (!Decode(p + at, length, point)) failed++;
        at += length;
      }
    }
    printf("decoded=%zu failed=%zu\n", frames - failed, failed);
    return failed ? 1 : 0;
  }
}
