// Changes in areas that overlap, touch, stand apart or are at the edge: what is
// sent, put into the viewer's old picture, has to give the new one, and no
// pixel is read or sent twice.
//
//   cc -O2 -Wall -Wextra -Werror test/trim-test.c trim.c -lz -o trim-test && ./trim-test

#include "../trim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { W = 401, H = 233, STRIDE = W * 4 + 60 };

static uint8_t shown[W * H * 4];     // the viewer's picture
static uint8_t picture[STRIDE * H];  // the new one, as macOS gives it
static int failures;

static void Check(int ok, const char *what, const char *where, int round) {
  if (ok) return;
  failures++;
  printf("FAIL %s: %s (round %d)\n", where, what, round);
}

typedef struct { const char *where; int round; } Test;

static void Draw(void *context, Box b, const uint8_t *packed, size_t size) {
  static uint8_t rgb[W * H * 3];
  const Test *test = context;
  uLongf length = sizeof rgb;
  int ok = uncompress(rgb, &length, packed, size) == Z_OK && length == (uLongf)b.w * (uLongf)b.h * 3;
  Check(ok, "packed pixels have the size of their box", test->where, test->round);
  if (!ok) return;
  const uint8_t *from = rgb;
  for (int y = b.y; y < b.y + b.h; y++) {
    for (int x = b.x; x < b.x + b.w; x++, from += 3) {
      uint8_t *to = shown + (y * W + x) * 4;
      to[0] = from[2];
      to[1] = from[1];
      to[2] = from[0];
    }
  }
}

static int Random(int below) { return rand() % below; }

/// Takes the picture as it is as the one before, here and at the viewer.
static void Keep(Trimmer *t) {
  TrimmerKeep(t, picture, STRIDE);
  for (int y = 0; y < H; y++) memcpy(shown + y * W * 4, picture + y * STRIDE, W * 4);
}

static uint8_t wanted[H][W];  // 1: the pixel is in an area, made larger by kGrow

/// Returns how many are.
static int64_t Want(const Box *areas, int count) {
  int64_t all = 0;
  memset(wanted, 0, sizeof wanted);
  for (int i = 0; i < count; i++) {
    Box a = areas[i];
    if (a.w <= 0 || a.h <= 0) continue;
    for (int y = a.y - kGrow; y < a.y + a.h + kGrow; y++) {
      for (int x = a.x - kGrow; x < a.x + a.w + kGrow; x++) {
        if (x < 0 || y < 0 || x >= W || y >= H) continue;
        all += !wanted[y][x];
        wanted[y][x] = 1;
      }
    }
  }
  return all;
}

/// The boxes that are read hold every pixel of the areas, none of them twice.
/// `only`: and nothing else. After Want.
static void CheckRead(Grow grow, const Box *areas, int count, int only, const char *where, int round) {
  static uint8_t reads[H][W];
  Box boxes[kMaxBoxes];
  memset(reads, 0, sizeof reads);
  int n = grow(areas, count, kGrow, W, H, boxes), inside = n >= 0 && n <= kMaxBoxes;
  for (int i = 0; i < n && inside; i++) {
    Box b = boxes[i];
    inside = b.w > 0 && b.h > 0 && b.x >= 0 && b.y >= 0 && b.x + b.w <= W && b.y + b.h <= H;
    for (int y = b.y; y < b.y + b.h && inside; y++) for (int x = b.x; x < b.x + b.w; x++) reads[y][x] += reads[y][x] < 2;
  }
  Check(inside, "the boxes that are read are inside the picture", where, round);
  int64_t left = 0, twice = 0, more = 0;
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      left += wanted[y][x] && reads[y][x] == 0;
      twice += reads[y][x] > 1;
      more += !wanted[y][x] && reads[y][x] > 0;
    }
  }
  Check(left == 0, "every pixel of the areas is read", where, round);
  Check(twice == 0, "no pixel is read twice", where, round);
  Check(!only || more == 0, "nothing else is read", where, round);
}

/// One update after another picture was drawn: nothing missed, nothing wrong at the viewer.
static Update CheckUpdate(Trimmer *t, const Box *areas, int count, const char *where, int round) {
  Box out[kMaxBoxes];
  Test test = {where, round};
  Update u = TrimUpdate(t, picture, STRIDE, areas, count, out, Draw, &test);
  Check(CountMissed(t, picture, STRIDE) == 0, "nothing is missed", where, round);
  int same = 1;
  for (int y = 0; y < H && same; y++) same = memcmp(shown + y * W * 4, picture + y * STRIDE, W * 4) == 0;
  Check(same, "the viewer has the new picture", where, round);
  Check(u.given == count && u.boxes <= u.areas && u.changed <= u.grown, "boxes are inside the areas", where, round);
  return u;
}

/// Areas of one kind. Nothing changes, then every pixel of them, then single ones.
/// `apart`: how many boxes are read; `joined`: how many pixels are read when areas
/// that overlap become one box. -1: too many areas to tell.
static void Case(const char *where, const Box *areas, int count, int apart, int64_t joined) {
  Trimmer t, one;
  if (!TrimmerInit(&t, W, H, GrowApart) || !TrimmerInit(&one, W, H, GrowJoined)) abort();
  int64_t all = Want(areas, count);
  CheckRead(GrowApart, areas, count, apart >= 0, where, 0);
  CheckRead(GrowJoined, areas, count, 0, where, 1);

  Keep(&t);
  TrimmerKeep(&one, picture, STRIDE);
  Update u = CheckUpdate(&t, areas, count, where, 2);
  Check(u.boxes == 0 && u.bytes == 0, "no change, nothing to send", where, 2);
  if (apart >= 0) Check(u.areas == apart && u.grown == all, "how much is read", where, 2);
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) if (wanted[y][x]) picture[y * STRIDE + x * 4] ^= 1;
  u = CheckUpdate(&t, areas, count, where, 3);
  if (apart >= 0) Check(u.boxes == apart && u.changed == all, "every pixel is sent once", where, 3);
  // The same picture in the way it was before.
  Box out[kMaxBoxes];
  u = TrimUpdate(&one, picture, STRIDE, areas, count, out, NULL, NULL);
  Check(CountMissed(&one, picture, STRIDE) == 0, "nothing is missed when they are joined", where, 4);
  if (joined >= 0) Check(u.grown == joined, "how much is read when they are joined", where, 4);
  // The corners of each area, one after the other.
  for (int i = 0; i < count; i++) {
    int xs[2] = {areas[i].x - kGrow, areas[i].x + areas[i].w + kGrow - 1}, ys[2] = {areas[i].y - kGrow, areas[i].y + areas[i].h + kGrow - 1};
    for (int k = 0; k < 4; k++) {
      int x = xs[k % 2], y = ys[k / 2];
      if (x < 0 || y < 0 || x >= W || y >= H || !wanted[y][x]) continue;
      picture[y * STRIDE + x * 4 + 1] ^= 1;
      u = CheckUpdate(&t, areas, count, where, 5);
      Check(u.boxes == 1 && u.changed == 1, "one pixel is one box", where, 5);
    }
  }
  TrimmerFree(&t);
  TrimmerFree(&one);
}

static void Cases(void) {
#define CASE(where, apart, joined, ...) \
  do { \
    const Box areas[] = {__VA_ARGS__}; \
    Case(where, areas, (int)(sizeof areas / sizeof *areas), apart, joined); \
  } while (0)
  CASE("one", 1, 56 * 36, {20, 30, 50, 30});
  CASE("apart", 2, 56 * 36 + 26 * 26, {20, 30, 50, 30}, {200, 100, 20, 20});
  // Grown they are 1 pixel apart, touch, or share 1.
  CASE("next to each other, 7 between", 2, 2 * 56 * 36, {20, 30, 50, 30}, {77, 30, 50, 30});
  CASE("next to each other, 6 between", 2, 2 * 56 * 36, {20, 30, 50, 30}, {76, 30, 50, 30});
  CASE("next to each other, 5 between", 2, 111 * 36, {20, 30, 50, 30}, {75, 30, 50, 30});
  CASE("next to each other, touching", 2, 106 * 36, {20, 30, 50, 30}, {70, 30, 50, 30});
  CASE("one below the other, touching", 2, 56 * 66, {20, 30, 50, 30}, {20, 60, 50, 30});
  CASE("corner at corner", 3, 106 * 66, {20, 30, 50, 30}, {70, 60, 50, 30});
  CASE("overlapping at a corner", 3, 86 * 56, {20, 30, 50, 30}, {50, 50, 50, 30});
  CASE("a cross", 3, 206 * 206, {20, 100, 200, 20}, {100, 10, 20, 200});
  CASE("the same twice", 1, 56 * 36, {20, 30, 50, 30}, {20, 30, 50, 30});
  CASE("one in the other", 1, 206 * 106, {20, 30, 200, 100}, {60, 60, 20, 20});
  CASE("one around the other", 5, 206 * 106, {60, 60, 20, 20}, {20, 30, 200, 100});
  CASE("a row, each over the next", 3, 126 * 36, {20, 30, 50, 30}, {50, 30, 50, 30}, {80, 30, 60, 30});
  // A box around two that overlap reaches a third that touches neither.
  CASE("a third between two", 3, 206 * 206, {20, 20, 200, 20}, {20, 20, 20, 200}, {100, 100, 20, 20});
  CASE("at the corners of the picture", 4, 4 * 13 * 13, {0, 0, 10, 10}, {W - 10, 0, 10, 10}, {0, H - 10, 10, 10}, {W - 10, H - 10, 10, 10});
  CASE("at the sides of the picture", 4, 2 * 13 * 36 + 2 * 56 * 13,
       {0, 100, 10, 30}, {W - 10, 100, 10, 30}, {150, 0, 50, 10}, {150, H - 10, 50, 10});
  CASE("over the edge", 2, 13 * 13 + 23 * 13, {-20, -20, 30, 30}, {W - 20, H - 10, 60, 60});
  CASE("the whole picture and one in it", 1, W * H, {0, 0, W, H}, {100, 100, 20, 20});
  CASE("nothing in it", 0, 0, {20, 30, 0, 30}, {20, 30, 50, 0}, {0, 0, 0, 0}, {50, 50, -20, 20});
  CASE("outside of the picture", 0, 0, {W + 10, 20, 30, 30}, {20, -60, 30, 30});
  CASE("nothing in it, next to one", 1, 56 * 36, {40, 40, 0, 0}, {20, 30, 50, 30}, {W, H, 0, 0});
#undef CASE
  Case("no area", NULL, 0, 0, 0);

  // Many small ones: apart, then each over its neighbours, then more than fit.
  Box many[600];
  for (int i = 0; i < 240; i++) many[i] = (Box){5 + i % 20 * 19, 5 + i / 20 * 18, 4, 4};
  Case("240 small ones, apart", many, 240, 240, 240 * 10 * 10);
  for (int i = 0; i < 60; i++) many[i] = (Box){5 + i % 20 * 6, 5 + i / 20 * 6, 4, 4};
  Case("60 small ones, each over the next", many, 60, 60, (19 * 6 + 10) * (2 * 6 + 10));
  // They cannot be told one by one. They are joined as before, and still nothing is missed.
  for (int i = 0; i < 600; i++) many[i] = (Box){3 + i % 40 * 9, 3 + i / 40 * 9, 2, 2};
  Case("600 small ones", many, 600, -1, -1);
}

static void RandomAreas(Grow grow, const char *where) {
  Trimmer t;
  if (!TrimmerInit(&t, W, H, grow)) abort();
  Keep(&t);
  for (int round = 0; round < 3000; round++) {
    Box areas[300];
    int count = round % 100 == 99 ? 300 : 1 + Random(6), changes = 0;
    for (int i = 0; i < count; i++) {
      areas[i] = (Box){Random(W), Random(H), 0, 0};
      areas[i].w = 1 + Random(count == 300 ? 3 : W - areas[i].x);
      areas[i].h = 1 + Random(count == 300 ? 3 : H - areas[i].y);
    }
    // Changes up to kGrow outside of an area count as reported.
    for (int i = 0; i < count; i++) {
      for (int k = Random(5); k > 0; k--) {
        int x = areas[i].x - kGrow + Random(areas[i].w + 2 * kGrow), y = areas[i].y - kGrow + Random(areas[i].h + 2 * kGrow);
        if (x < 0 || y < 0 || x >= W || y >= H) continue;
        picture[y * STRIDE + x * 4 + Random(3)] ^= (uint8_t)(1 + Random(255));
        changes++;
      }
    }
    int64_t all = Want(areas, count);
    CheckRead(grow, areas, count, grow == GrowApart && count < 300, where, round);
    Update u = CheckUpdate(&t, areas, count, where, round);
    Check(changes > 0 || u.boxes == 0, "no change, nothing to send", where, round);
    if (grow == GrowApart && count < 300) Check(u.grown == all, "the pixels of the areas, each once", where, round);
  }
  TrimmerFree(&t);
}

/// Typing in a small window on a 4K display, while macOS reports a large area
/// behind it in which no pixel changes, as on a real Mac. The same picture in both ways.
static void SomethingBehind(void) {
  enum { WIDE = 3840, HIGH = 2160 };
  static const char *const where = "something behind";
  const Box areas[] = {{1120, 900, 1600, 300}, {1912, 148, 986, 1724}};
  uint8_t *base = calloc(WIDE * HIGH, 4);
  if (!base) abort();
  for (int way = 0; way < 2; way++) {
    Trimmer t;
    Box out[kMaxBoxes];
    if (!TrimmerInit(&t, WIDE, HIGH, way ? GrowJoined : GrowApart)) abort();
    memset(base, 230, WIDE * HIGH * 4);
    TrimmerKeep(&t, base, WIDE * 4);
    // A letter left of the area behind, one across its side, one over it.
    static const int places[] = {1200, 1900, 2600};
    for (int i = 0; i < 3; i++) {
      for (int y = 1000; y < 1040; y++) memset(base + (y * WIDE + places[i]) * 4, 10 + i, 24 * 4);
      Update u = TrimUpdate(&t, base, WIDE * 4, areas, 2, out, NULL, NULL);
      Check(CountMissed(&t, base, WIDE * 4) == 0, "nothing is missed", where, i);
      Check(u.changed == 24 * 40, "the letter is sent once", where, i);
      Check(u.given == 2 && u.reported == 1600 * 300 + 986 * 1724, "what is reported", where, i);
      Check(u.grown == (way ? 1784 * 1730 : 1606 * 306 + 992 * 1730 - 814 * 306), "what is read", where, i);
    }
    TrimmerFree(&t);
  }
  free(base);
}

int main(void) {
  srand(1);
  for (int i = 0; i < STRIDE * H; i++) picture[i] = (uint8_t)(i % 4 == 3 ? 255 : Random(4) * 60);
  Cases();
  RandomAreas(GrowApart, "random, apart");
  RandomAreas(GrowJoined, "random, joined");
  SomethingBehind();

  // One pixel, exactly.
  static const char *const where = "one area";
  Trimmer t;
  if (!TrimmerInit(&t, W, H, GrowApart)) return 1;
  TrimmerKeep(&t, picture, STRIDE);
  picture[100 * STRIDE + 200 * 4] ^= 1;
  Box area = {150, 90, 100, 50}, out[kMaxBoxes];
  Update u = TrimUpdate(&t, picture, STRIDE, &area, 1, out, NULL, NULL);
  Check(u.boxes == 1 && out[0].x == 200 && out[0].y == 100 && out[0].w == 1 && out[0].h == 1, "one pixel is one box", where, 0);
  Check(u.reported == 5000 && u.grown == 106 * 56 && u.changed == 1, "pixel counts", where, 0);

  // Further out than kGrow: missed, and counted.
  picture[100 * STRIDE + (150 - kGrow - 1) * 4] ^= 1;
  u = TrimUpdate(&t, picture, STRIDE, &area, 1, out, NULL, NULL);
  Check(u.boxes == 0 && CountMissed(&t, picture, STRIDE) == 1, "a change outside is missed and counted", where, 1);

  TrimmerFree(&t);
  printf("trim: %d failures\n", failures);
  return failures != 0;
}
