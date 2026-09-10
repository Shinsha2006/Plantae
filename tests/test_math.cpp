// Native runner for plantae_selftest.h. Same assertions the device runs
// at GET /selftest -- this one just needs no ESP32 and no serial cable.
//
//   g++ -std=c++17 -O2 -Wall -o test_math tests/test_math.cpp && ./test_math
//
// There is no host compiler on the development machine as of this writing,
// so the device endpoint is the one that actually runs today. This file is
// here so that stops being true the moment a compiler is installed.
#include <cstdio>
#include "../plantae_selftest.h"

struct Tally { int run = 0; };

static void report(void* ctx, const char* name, bool pass, const char* detail) {
  Tally* t = static_cast<Tally*>(ctx);
  ++t->run;
  std::printf("%s  %s\n", pass ? "ok  " : "FAIL", name);
  if (!pass && detail) std::printf("      %s\n", detail);
}

int main() {
  Tally t;
  const int failed = plantaeSelfTest(report, &t);
  std::printf("\n%d checks, %d failed\n", t.run, failed);
  return failed == 0 ? 0 : 1;
}
