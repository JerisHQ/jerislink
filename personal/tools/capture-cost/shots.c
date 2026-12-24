#include "shots.h"

uint64_t FirstGood(const Shot *shots, size_t count, int mark, uint64_t from, uint64_t deadline) {
  for (size_t i = 0; i < count; i++) {
    if (shots[i].shown < from || !(mark ? shots[i].mark : shots[i].desktop)) continue;
    return shots[i].arrived <= deadline ? shots[i].arrived : 0;
  }
  return 0;
}

double SinceRequest(uint64_t start, uint64_t then) {
  if (then == 0 || then > start + LIMIT_NS) then = start + LIMIT_NS;
  return (double)(then - start) / 1e6;
}
