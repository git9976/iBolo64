// SPDX-License-Identifier: GPL-3.0-or-later
//
// How much memory iOS is told it has left. All in bytes, so that a large PC with little left in
// percent is not taken for a phone that is full.

#pragma once

#include <algorithm>
#include <cstdint>

namespace idroid::memory_budget {

struct State {
  uint64_t limit, used;                // what iOS may use, and what its programs do, without the translator
  uint64_t memory, memory_left;        // of the PC
  uint64_t promises, promises_left;    // what Windows can promise in all (memory and page file)
};
enum class Bound { kIos, kMemory, kPromises };
struct Left {
  int percent;  // of what iOS may use
  Bound bound;  // what is shortest
};

constexpr uint64_t kKeptPart = 10;  // one part in ten of the PC's own is left to Windows

constexpr uint64_t beyond(uint64_t left, uint64_t kept) { return left > kept ? left - kept : 0; }

constexpr Left left(const State& s) {
  Left result{0, Bound::kIos};
  uint64_t bytes = beyond(s.limit, s.used);
  if (const uint64_t m = beyond(s.memory_left, s.memory / kKeptPart); m < bytes) bytes = m, result.bound = Bound::kMemory;
  if (const uint64_t p = beyond(s.promises_left, s.promises / kKeptPart); p < bytes) bytes = p, result.bound = Bound::kPromises;
  if (s.limit) result.percent = static_cast<int>(std::min<uint64_t>(bytes * 100 / s.limit, 100));
  return result;
}

constexpr const char* name(Bound b) {
  return b == Bound::kIos ? "of iOS's own" : b == Bound::kMemory ? "by the PC's memory" : "by what Windows can promise";
}

}  // namespace idroid::memory_budget