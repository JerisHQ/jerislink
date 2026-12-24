// Random changes in random areas: what is sent, put into the viewer's old
// picture, has to give the new one.
//
//   cc -O2 -Wall -Wextra -Werror test/trim-test.c trim.c -lz -o trim-test && ./trim-test

#include "../trim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { W = 401, H = 233, STRIDE = W * 4 + 60 };

static uint8_t shown[W * H * 4];     // the viewer's picture
static int failures;

static void Check(int ok, const char *what, int round) {
  if (ok) return;
  failures++;
  printf("FAIL %s (round %d)\n", what, round);
}

static void Draw(void *context, Box b, const uint8_t *packed, size_t size) {
  static uint8_t rgb[W * H * 3];
  uLongf length = sizeof rgb;
  int ok = uncompress(rgb, &length, packed, size) == Z_OK && length == (uLongf)b.w * (uLongf)b.h * 3;
  Check(ok, "packed pixels have the size of their box", *(int *)context);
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

int main(void) {
  static uint8_t picture[STRIDE * H];
  Trimmer t;
  Box out[kMaxBoxes];
  srand(1);
  if (!TrimmerInit(&t, W, H)) return 1;
  for (int i = 0; i < STRIDE * H; i++) picture[i] = (uint8_t)(i % 4 == 3 ? 255 : Random(4) * 60);
  TrimmerKeep(&t, picture, STRIDE);
  for (int y = 0; y < H; y++) memcpy(shown + y * W * 4, picture + y * STRIDE, W * 4);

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
    Update u = TrimUpdate(&t, picture, STRIDE, areas, count, out, Draw, &round);
    Check(CountMissed(&t, picture, STRIDE) == 0, "nothing is missed", round);
    for (int y = 0; y < H; y++) {
      if (memcmp(shown + y * W * 4, picture + y * STRIDE, W * 4) != 0) {
        Check(0, "the viewer has the new picture", round);
        break;
      }
    }
    Check(changes > 0 || u.boxes == 0, "no change, nothing to send", round);
    Check(u.changed <= u.grown, "boxes are inside the areas", round);
    Box grown[kMaxBoxes];
    int n = GrowBoxes(areas, count, kGrow, W, H, grown);
    for (int i = 0; i < n; i++) {
      Check(grown[i].x >= 0 && grown[i].y >= 0 && grown[i].x + grown[i].w <= W && grown[i].y + grown[i].h <= H,
            "grown areas are inside the picture", round);
      for (int k = 0; k < i; k++) {
        Check(grown[i].x >= grown[k].x + grown[k].w || grown[k].x >= grown[i].x + grown[i].w ||
              grown[i].y >= grown[k].y + grown[k].h || grown[k].y >= grown[i].y + grown[i].h,
              "grown areas do not overlap", round);
      }
    }
  }

  // One pixel, exactly.
  TrimmerKeep(&t, picture, STRIDE);
  picture[100 * STRIDE + 200 * 4] ^= 1;
  Box area = {150, 90, 100, 50};
  Update u = TrimUpdate(&t, picture, STRIDE, &area, 1, out, NULL, NULL);
  Check(u.boxes == 1 && out[0].x == 200 && out[0].y == 100 && out[0].w == 1 && out[0].h == 1, "one pixel is one box", -1);
  Check(u.reported == 5000 && u.grown == 106 * 56 && u.changed == 1, "pixel counts", -1);

  // Further out than kGrow: missed, and counted.
  picture[100 * STRIDE + (150 - kGrow - 1) * 4] ^= 1;
  u = TrimUpdate(&t, picture, STRIDE, &area, 1, out, NULL, NULL);
  Check(u.boxes == 0 && CountMissed(&t, picture, STRIDE) == 1, "a change outside is missed and counted", -1);

  TrimmerFree(&t);
  printf("trim: %d failures\n", failures);
  return failures != 0;
}
