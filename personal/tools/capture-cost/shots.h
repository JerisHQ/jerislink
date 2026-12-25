// When a layer was there, told from the times of its pictures. ../README.md, A.
#ifndef CAPTURE_COST_SHOTS_H
#define CAPTURE_COST_SHOTS_H

#include <stddef.h>
#include <stdint.h>

/// Not there after 2 s counts as 2000 ms. One limit for the whole request: the
/// list of windows and both layers.
#define LIMIT_NS ((uint64_t)2000000000)

typedef struct {
  uint64_t arrived, shown;  // ns
  int mark, desktop;        // what is at the place looked at
} Shot;

/// When the first good picture arrived: shown at or after `from`, with the
/// window's mark or the desktop in it. 0 when none had arrived by `deadline`.
uint64_t FirstGood(const Shot *shots, size_t count, int mark, uint64_t from, uint64_t deadline);

/// From the request to `then` in ms; 2000 for never (0) and for later than that.
double SinceRequest(uint64_t start, uint64_t then);

#endif
