// Temporary, for this branch's CI only, removed before review.
//
// Decodes the frames a viewer received and finds stage.m's two bands in them.
//
//   decode h264 | hevc     stdin: <length u32 BE> <Annex B frame>, again and again
//   prints  shown <w>x<h> x=<first edge>,<last edge> y=<first edge>,<last edge>
//
//   decode encoder h264 | hevc <width> <height>     what the encoder that the
//                     host asks for says to one frame of that size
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

static void Measure(CVPixelBufferRef image) {
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
  size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
  int w = (int)CVPixelBufferGetWidth(image), h = (int)CVPixelBufferGetHeight(image);
  double *columns = calloc((size_t)w, sizeof(double)), *rows = calloc((size_t)h, sizeof(double));
  for (int y = 0; y < h; y++) {
    const uint8_t *row = luma + (size_t)y * stride;
    uint32_t sum = 0;
    for (int x = 0; x < w; x++) sum += row[x];
    for (int x = 0; x < w; x++) columns[x] += row[x];
    rows[y] = sum;
  }
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  double left, right, top, bottom;
  Edges(columns, w, &left, &right);
  Edges(rows, h, &top, &bottom);
  printf("shown %dx%d x=%.3f,%.3f y=%.3f,%.3f\n", w, h, left, right, top, bottom);
  free(columns);
  free(rows);
}

static BOOL hevc;
static CMVideoFormatDescriptionRef format;
static VTDecompressionSessionRef session;

static BOOL Configure(NSArray<NSData *> *units) {
  const uint8_t *sets[3];
  size_t sizes[3], count = 0;
  for (NSData *unit in units) {
    sets[count] = unit.bytes;
    sizes[count++] = unit.length;
  }
  CMVideoFormatDescriptionRef next = NULL;
  OSStatus status = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, &next)
                         : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &next);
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

static BOOL Decode(const uint8_t *p, size_t n) {
  static NSMutableDictionary<NSNumber *, NSData *> *sets;
  if (!sets) sets = [NSMutableDictionary dictionary];
  NSArray<NSNumber *> *kinds = hevc ? @[ @32, @33, @34 ] : @[ @7, @8 ];  // VPS, SPS, PPS
  NSMutableData *slices = [NSMutableData data];
  size_t start = 0;
  BOOL open = NO, given = NO;
  for (size_t i = 0; i <= n; i++) {
    BOOL code = i + 3 <= n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1;
    if (!code && i < n) continue;
    if (open) {
      size_t end = i;
      while (end > start && p[end - 1] == 0) end--;  // the fourth byte of the next start code
      if (end > start) {
        NSData *unit = [NSData dataWithBytes:p + start length:end - start];
        int type = hevc ? p[start] >> 1 & 0x3f : p[start] & 0x1f;
        if ([kinds containsObject:@(type)]) {
          sets[@(type)] = unit;
          given = YES;
        }
        if (hevc ? type < 32 : type >= 1 && type <= 5) {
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
  if (given && sets.count == kinds.count && !Configure([sets objectsForKeys:kinds notFoundMarker:NSData.data])) return NO;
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
          Measure(image);
        });
    VTDecompressionSessionWaitForAsynchronousFrames(session);
  }
  if (status != noErr) printf("decode call: %d\n", (int)status);
  if (sample) CFRelease(sample);
  CFRelease(block);
  return done;
}

static int TryEncoder(int width, int height) {
  NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
                         (__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES};
  VTCompressionSessionRef encoder = NULL;
  OSStatus made = VTCompressionSessionCreate(NULL, width, height, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &encoder);
  printf("encoder %s %dx%d: create %d", hevc ? "hevc" : "h264", width, height, (int)made);
  if (made == noErr) {
    CVPixelBufferRef image = NULL;
    NSDictionary *shared = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferCreate(NULL, (size_t)width, (size_t)height, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                        (__bridge CFDictionaryRef)shared, &image);
    VTSessionSetProperty(encoder, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    OSStatus call = VTCompressionSessionEncodeFrameWithOutputHandler(encoder, image, CMTimeMake(0, 60), kCMTimeInvalid, NULL, NULL,
        ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
          printf(", frame %d %zu bytes", (int)status, sample ? CMSampleBufferGetTotalSampleSize(sample) : 0);
        });
    printf(", encode %d", (int)call);
    OSStatus complete = VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid);
    printf(", complete %d", (int)complete);
  }
  printf("\n");
  return 0;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    if (argc == 5) {
      setvbuf(stdout, NULL, _IONBF, 0);
      hevc = strcmp(argv[2], "hevc") == 0;
      alarm(20);  // one that never answers
      return TryEncoder(atoi(argv[3]), atoi(argv[4]));
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    hevc = argc == 2 && strcmp(argv[1], "hevc") == 0;
    uint8_t head[4];
    while (fread(head, 1, 4, stdin) == 4) {
      @autoreleasepool {
        size_t length = (size_t)head[0] << 24 | (size_t)head[1] << 16 | (size_t)head[2] << 8 | head[3];
        NSMutableData *frame = [NSMutableData dataWithLength:length];
        if (fread(frame.mutableBytes, 1, length, stdin) != length) return 1;
        if (!Decode(frame.bytes, length)) printf("not shown\n");
      }
    }
    return 0;
  }
}
