// SPDX-License-Identifier: GPL-3.0-or-later
//
// What iOS is told on PCs of different sizes.

#include "xnu/memory_budget.h"

#include <cstdio>

using namespace idroid::memory_budget;

namespace {

int g_failed;

constexpr uint64_t mb(uint64_t n) { return n << 20; }

void expect(const char* what, const State& s, int percent, Bound bound) {
  const Left l = left(s);
  if (l.percent == percent && l.bound == bound) return;
  std::printf("%s: %d%% %s, expected %d%% %s\n", what, l.percent, name(l.bound), percent, name(bound));
  ++g_failed;
}

}  // namespace

int main() {
  constexpr uint64_t kIos = mb(6000);
  expect("32 GB, home screen", {kIos, mb(500), mb(32000), mb(18000), mb(41000), mb(10700)}, 91, Bound::kIos);
  expect("32 GB, iOS full", {kIos, mb(5000), mb(32000), mb(14000), mb(41000), mb(9000)}, 16, Bound::kIos);
  expect("32 GB, a game takes the memory", {kIos, mb(500), mb(32000), mb(4000), mb(41000), mb(9000)}, 13, Bound::kMemory);
  expect("16 GB, home screen", {kIos, mb(500), mb(16000), mb(8000), mb(24000), mb(9000)}, 91, Bound::kIos);
  expect("16 GB, little to promise", {kIos, mb(500), mb(16000), mb(6000), mb(20000), mb(3000)}, 16, Bound::kPromises);
  expect("12 GB, some left", {kIos, mb(500), mb(12000), mb(4200), mb(20000), mb(6000)}, 50, Bound::kMemory);
  expect("8 GB, nearly full", {kIos, mb(500), mb(8000), mb(1400), mb(16000), mb(4000)}, 10, Bound::kMemory);
  expect("nothing beyond what Windows keeps", {kIos, mb(500), mb(8000), mb(700), mb(16000), mb(1000)}, 0, Bound::kMemory);
  expect("more used than allowed", {kIos, mb(7000), mb(32000), mb(9000), mb(41000), mb(9000)}, 0, Bound::kIos);
  expect("nothing used", {kIos, 0, mb(32000), mb(20000), mb(41000), mb(20000)}, 100, Bound::kIos);
  return g_failed != 0;
}