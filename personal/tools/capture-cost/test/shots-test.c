// The 2 s of a request, for the list of windows and both layers together.
//
//   cc -O2 -Wall -Wextra -Werror test/shots-test.c shots.c -o shots-test && ./shots-test

#include "../shots.h"

#include <stdio.h>

static int failures;
#define EXPECT(what) \
  do { \
    if (!(what)) { \
      printf("%s:%d: %s\n", __FILE__, __LINE__, #what); \
      failures++; \
    } \
  } while (0)

static const uint64_t kMs = 1000000, kStart = 5000 * (uint64_t)1000000;

static Shot At(uint64_t ms, int mark, int desktop) {
  return (Shot){.arrived = kStart + ms * kMs, .shown = kStart + ms * kMs - kMs, .mark = mark, .desktop = desktop};
}

int main(void) {
  const uint64_t deadline = kStart + LIMIT_NS;

  // The first good one counts, not the first and not the last.
  Shot shots[] = {At(10, 0, 0), At(20, 1, 0), At(30, 0, 1), At(40, 0, 1), At(50, 1, 0)};
  EXPECT(FirstGood(shots, 5, 0, kStart, deadline) == kStart + 30 * kMs);
  EXPECT(FirstGood(shots, 5, 1, kStart, deadline) == kStart + 20 * kMs);
  EXPECT(FirstGood(shots, 1, 1, kStart, deadline) == 0);
  EXPECT(FirstGood(NULL, 0, 1, kStart, deadline) == 0);

  // Shown before the request, though it arrived after it: an old picture.
  Shot old[] = {{.arrived = kStart + 5 * kMs, .shown = kStart - 1, .mark = 1}, At(25, 1, 0)};
  EXPECT(FirstGood(old, 1, 1, kStart, deadline) == 0);
  EXPECT(FirstGood(old, 2, 1, kStart, deadline) == kStart + 25 * kMs);
  old[0].shown = kStart;
  EXPECT(FirstGood(old, 2, 1, kStart, deadline) == kStart + 5 * kMs);

  // One limit, from the request: at 2 s it is still there, after it is not.
  Shot late = At(2000, 1, 0);
  EXPECT(FirstGood(&late, 1, 1, kStart, deadline) == deadline);
  late.arrived++;
  EXPECT(FirstGood(&late, 1, 1, kStart, deadline) == 0);

  // The list of windows came after 2.3 s and the window's picture 40 ms later.
  // Waiting 2 s from the list on would have called that 2340 ms.
  late = At(2340, 1, 0);
  EXPECT(SinceRequest(kStart, FirstGood(&late, 1, 1, kStart, deadline)) == 2000);

  EXPECT(SinceRequest(kStart, 0) == 2000);
  EXPECT(SinceRequest(kStart, kStart) == 0);
  EXPECT(SinceRequest(kStart, kStart + 46300000) == 46.3);
  EXPECT(SinceRequest(kStart, deadline) == 2000);
  EXPECT(SinceRequest(kStart, deadline + 1) == 2000);
  EXPECT(SinceRequest(kStart, deadline + 500 * kMs) == 2000);

  printf("shots: %d failures\n", failures);
  return failures != 0;
}
