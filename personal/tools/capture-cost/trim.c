#include "trim.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

uint64_t Now(void) {
#ifdef __APPLE__
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
#endif
}

static int Min(int a, int b) { return a < b ? a : b; }
static int Max(int a, int b) { return a > b ? a : b; }
static int64_t Area(const Box *boxes, int count) {
  int64_t sum = 0;
  for (int i = 0; i < count; i++) sum += (int64_t)boxes[i].w * boxes[i].h;
  return sum;
}

int TrimmerInit(Trimmer *t, int width, int height, Grow grow) {
  size_t pixels = (size_t)width * (size_t)height;
  t->width = width;
  t->height = height;
  t->grow = grow;
  t->packedSize = compressBound((uLong)(pixels * 3));
  t->last = calloc(pixels, 4);
  t->copy = calloc(pixels, 4);
  t->rgb = malloc(pixels * 3);
  t->packed = malloc(t->packedSize);
  if (!t->last || !t->copy || !t->rgb || !t->packed) return 0;
  // Every page is there before the clock runs.
  memset(t->copy, 1, pixels * 4);
  memset(t->rgb, 1, pixels * 3);
  memset(t->packed, 1, t->packedSize);
  return 1;
}

void TrimmerFree(Trimmer *t) {
  free(t->last);
  free(t->copy);
  free(t->rgb);
  free(t->packed);
  memset(t, 0, sizeof *t);
}

void TrimmerKeep(Trimmer *t, const uint8_t *pixels, size_t rowBytes) {
  size_t row = (size_t)t->width * 4;
  for (int y = 0; y < t->height; y++) memcpy(t->last + (size_t)y * row, pixels + (size_t)y * rowBytes, row);
}

static int Overlap(Box a, Box b) {
  return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static Box Union(Box a, Box b) {
  int x = Min(a.x, b.x), y = Min(a.y, b.y);
  return (Box){x, y, Max(a.x + a.w, b.x + b.w) - x, Max(a.y + a.h, b.y + b.h) - y};
}

/// One area larger by `by` on each side, inside the picture. 0: nothing is left of it.
static int GrowBox(Box in, int by, int width, int height, Box *out) {
  int x0 = Max(0, in.x - by), y0 = Max(0, in.y - by);
  int x1 = Min(width, in.x + in.w + by), y1 = Min(height, in.y + in.h + by);
  *out = (Box){x0, y0, x1 - x0, y1 - y0};
  return in.w > 0 && in.h > 0 && x1 > x0 && y1 > y0;
}

/// `box` without what `hole` has of it, when they overlap: up to four boxes.
static int Cut(Box box, Box hole, Box *out) {
  int right = box.x + box.w, bottom = box.y + box.h, n = 0;
  int x0 = Max(box.x, hole.x), x1 = Min(right, hole.x + hole.w);
  int y0 = Max(box.y, hole.y), y1 = Min(bottom, hole.y + hole.h);
  if (y0 > box.y) out[n++] = (Box){box.x, box.y, box.w, y0 - box.y};
  if (x0 > box.x) out[n++] = (Box){box.x, y0, x0 - box.x, y1 - y0};
  if (x1 < right) out[n++] = (Box){x1, y0, right - x1, y1 - y0};
  if (y1 < bottom) out[n++] = (Box){box.x, y1, box.w, bottom - y1};
  return n;
}

int GrowApart(const Box *in, int count, int by, int width, int height, Box *out) {
  int n = 0;
  for (int i = 0; i < count; i++) {
    Box box, rest[4];
    if (!GrowBox(in[i], by, width, height, &box)) continue;
    if (n == kMaxBoxes) return GrowJoined(in, count, by, width, height, out);
    // out[first] and after it: what is left of this area.
    int first = n;
    out[n++] = box;
    for (int k = 0; k < first; k++) {
      for (int p = first; p < n;) {
        if (!Overlap(out[p], out[k])) {
          p++;
          continue;
        }
        int pieces = Cut(out[p], out[k], rest);
        out[p] = out[--n];
        if (n + pieces > kMaxBoxes) return GrowJoined(in, count, by, width, height, out);
        for (int r = 0; r < pieces; r++) out[n++] = rest[r];
      }
    }
  }
  return n;
}

int GrowJoined(const Box *in, int count, int by, int width, int height, Box *out) {
  int n = 0;
  for (int i = 0; i < count; i++) {
    Box box;
    if (!GrowBox(in[i], by, width, height, &box)) continue;
    // A larger box can overlap boxes that the smaller one did not.
    for (int k = 0; k < n;) {
      if (Overlap(box, out[k])) {
        box = Union(box, out[k]);
        out[k] = out[--n];
        k = 0;
      } else {
        k++;
      }
    }
    if (n == kMaxBoxes) {  // too many: one for all
      for (int k = 0; k < n; k++) box = Union(box, out[k]);
      n = 0;
    }
    out[n++] = box;
  }
  return n;
}

/// The smallest box in `area` that holds every pixel that is not as before.
static int Changed(const Trimmer *t, Box area, Box *out) {
  size_t row = (size_t)t->width * 4;
  int top = -1, bottom = -1, left = area.w, right = -1;
  for (int y = area.y; y < area.y + area.h; y++) {
    const uint8_t *new = t->copy + (size_t)y * row + (size_t)area.x * 4;
    const uint8_t *old = t->last + (size_t)y * row + (size_t)area.x * 4;
    if (memcmp(new, old, (size_t)area.w * 4) == 0) continue;
    if (top < 0) top = y;
    bottom = y;
    int x = 0;
    while (x < left && memcmp(new + x * 4, old + x * 4, 4) == 0) x++;
    left = Min(left, x);
    x = area.w - 1;
    while (x > right && memcmp(new + x * 4, old + x * 4, 4) == 0) x--;
    right = Max(right, x);
  }
  if (top < 0) return 0;
  *out = (Box){area.x + left, top, right - left + 1, bottom - top + 1};
  return 1;
}

Update TrimUpdate(Trimmer *t, const uint8_t *pixels, size_t rowBytes, const Box *areas, int count,
                  Box *out, Send send, void *context) {
  Update u = {0};
  size_t row = (size_t)t->width * 4;
  Box grown[kMaxBoxes];

  uint64_t start = Now();
  u.areas = t->grow(areas, count, kGrow, t->width, t->height, grown);
  uint64_t read = Now();
  for (int i = 0; i < u.areas; i++) {
    Box a = grown[i];
    size_t at = (size_t)a.x * 4;
    for (int y = a.y; y < a.y + a.h; y++) {
      memcpy(t->copy + (size_t)y * row + at, pixels + (size_t)y * rowBytes + at, (size_t)a.w * 4);
    }
  }
  uint64_t trim = Now();
  for (int i = 0; i < u.areas; i++) {
    Box box;
    if (!Changed(t, grown[i], &box)) continue;
    size_t at = (size_t)box.x * 4;
    for (int y = box.y; y < box.y + box.h; y++) {
      memcpy(t->last + (size_t)y * row + at, t->copy + (size_t)y * row + at, (size_t)box.w * 4);
    }
    out[u.boxes++] = box;
  }
  uint64_t pack = Now();
  uint64_t sending = 0;
  for (int i = 0; i < u.boxes; i++) {
    Box b = out[i];
    uint8_t *to = t->rgb;
    for (int y = b.y; y < b.y + b.h; y++) {
      const uint8_t *from = t->copy + (size_t)y * row + (size_t)b.x * 4;
      for (int x = 0; x < b.w; x++, from += 4, to += 3) {
        to[0] = from[2];
        to[1] = from[1];
        to[2] = from[0];
      }
    }
    uLongf size = t->packedSize;
    if (compress2(t->packed, &size, t->rgb, (uLong)(to - t->rgb), 1) != Z_OK) abort();
    u.bytes += size + kBoxHead;
    if (send) {
      uint64_t from = Now();
      send(context, b, t->packed, size);
      sending += Now() - from;
    }
  }
  uint64_t end = Now();

  u.growNs = read - start;
  u.readNs = trim - read;
  u.trimNs = pack - trim;
  u.packNs = end - pack - sending;
  u.given = count;
  u.reported = Area(areas, count);
  u.grown = Area(grown, u.areas);
  u.changed = Area(out, u.boxes);
  return u;
}

int64_t CountMissed(const Trimmer *t, const uint8_t *pixels, size_t rowBytes) {
  size_t row = (size_t)t->width * 4;
  int64_t missed = 0;
  for (int y = 0; y < t->height; y++) {
    const uint8_t *new = pixels + (size_t)y * rowBytes, *old = t->last + (size_t)y * row;
    if (memcmp(new, old, row) == 0) continue;
    for (int x = 0; x < t->width; x++) missed += memcmp(new + x * 4, old + x * 4, 4) != 0;
  }
  return missed;
}
