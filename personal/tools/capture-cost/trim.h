// Cuts a small change out of a picture: grow, read, trim, pack. ../README.md, B.
#ifndef CAPTURE_COST_TRIM_H
#define CAPTURE_COST_TRIM_H

#include <stddef.h>
#include <stdint.h>

enum { kMaxBoxes = 256, kGrow = 3, kBoxHead = 16 };  // kBoxHead: bytes that say where a box goes

typedef struct { int x, y, w, h; } Box;

typedef struct {
  int width, height;
  uint8_t *last;    // the previous picture, BGRA, width * 4 bytes a row
  uint8_t *copy;    // the areas read from the new one, at the same places
  uint8_t *rgb, *packed;
  size_t packedSize;
} Trimmer;

typedef struct {
  int areas, boxes;             // after growing; that hold a change
  int64_t reported, grown, changed;  // pixels in the areas and in the boxes
  size_t bytes;                 // to send
  uint64_t growNs, readNs, trimNs, packNs;
} Update;

uint64_t Now(void);             // ns

int TrimmerInit(Trimmer *t, int width, int height);
void TrimmerFree(Trimmer *t);
/// Takes a whole picture as the previous one.
void TrimmerKeep(Trimmer *t, const uint8_t *pixels, size_t rowBytes);

/// Larger by `by` on each side, inside the picture, overlapping ones made one.
/// Returns how many are in `out` (room for kMaxBoxes).
int GrowBoxes(const Box *in, int count, int by, int width, int height, Box *out);

/// One update. `out` (room for kMaxBoxes) gets the boxes that hold a change;
/// their packed pixels are given to `send`, when there is one.
typedef void (*Send)(void *context, Box box, const uint8_t *packed, size_t size);
Update TrimUpdate(Trimmer *t, const uint8_t *pixels, size_t rowBytes, const Box *areas, int count,
                  Box *out, Send send, void *context);

/// Pixels of the picture that differ from the kept one.
int64_t CountMissed(const Trimmer *t, const uint8_t *pixels, size_t rowBytes);

#endif
