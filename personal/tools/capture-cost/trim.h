// Cuts a small change out of a picture: grow, read, trim, pack. ../README.md, B.
#ifndef CAPTURE_COST_TRIM_H
#define CAPTURE_COST_TRIM_H

#include <stddef.h>
#include <stdint.h>

enum { kMaxBoxes = 256, kGrow = 3, kBoxHead = 16 };  // kBoxHead: bytes that say where a box goes

typedef struct { int x, y, w, h; } Box;

/// Makes the areas larger by `by` on each side, inside the picture, and gives
/// boxes that do not overlap and hold all of them. Returns how many are in
/// `out` (room for kMaxBoxes).
typedef int (*Grow)(const Box *in, int count, int by, int width, int height, Box *out);
/// Each area by itself: of a later one only what no earlier one has. Nothing is
/// in the boxes that is in no area. When they would be too many: GrowJoined.
int GrowApart(const Box *in, int count, int by, int width, int height, Box *out);
/// As it was at first, to compare with: areas that overlap become the smallest
/// box that holds them, with everything between them.
int GrowJoined(const Box *in, int count, int by, int width, int height, Box *out);

typedef struct {
  int width, height;
  Grow grow;
  uint8_t *last;    // the previous picture, BGRA, width * 4 bytes a row
  uint8_t *copy;    // the areas read from the new one, at the same places
  uint8_t *rgb, *packed;
  size_t packedSize;
} Trimmer;

typedef struct {
  int given, areas, boxes;      // areas macOS reported; boxes read; boxes that hold a change
  int64_t reported, grown, changed;  // pixels in each of them; reported: areas that overlap count twice
  size_t bytes;                 // to send
  uint64_t growNs, readNs, trimNs, packNs;
} Update;

uint64_t Now(void);             // ns

int TrimmerInit(Trimmer *t, int width, int height, Grow grow);
void TrimmerFree(Trimmer *t);
/// Takes a whole picture as the previous one.
void TrimmerKeep(Trimmer *t, const uint8_t *pixels, size_t rowBytes);

/// One update. `out` (room for kMaxBoxes) gets the boxes that hold a change;
/// their packed pixels are given to `send`, when there is one.
typedef void (*Send)(void *context, Box box, const uint8_t *packed, size_t size);
Update TrimUpdate(Trimmer *t, const uint8_t *pixels, size_t rowBytes, const Box *areas, int count,
                  Box *out, Send send, void *context);

/// Pixels of the picture that differ from the kept one.
int64_t CountMissed(const Trimmer *t, const uint8_t *pixels, size_t rowBytes);

#endif
