// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rules for addresses and errors follow iDroid's kernel/vm.cpp (GPL-3.0-or-later).

#include "vm.h"

#include <algorithm>
#include <iterator>

#include "wrappers/guest_cpu.h"

namespace idroid::vm {
namespace {

namespace space = idw::guest_space;
using idw::GuestCpu;

constexpr int kSuccess = 0, kInvalidAddress = 1, kNoSpace = 3, kInvalidArgument = 4, kNotSupported = 46;
constexpr uint32_t kAnywhere = 1, kOverwrite = 0x4000;
// Where an address may be chosen. malloc's memory lies apart from everything else.
constexpr uint64_t kDefaultHint = 0x310000000ull, kDefaultEnd = 0x400000000ull;
constexpr uint64_t kHeapStart = 0x500000000ull, kHeapEnd = 0x780000000ull;

// malloc's tags and those of other heaps.
bool heap_tag(uint32_t tag) {
  constexpr uint8_t kTags[] = {2, 3, 4, 7, 9, 12, 13, 42, 43, 45, 51, 53, 70, 88, 89, 100};
  return std::find(std::begin(kTags), std::end(kTags), tag) != std::end(kTags);
}

// The pages that hold any byte of the range. False when there is no such range.
bool whole_pages(uint64_t* address, uint64_t* size) {
  uint64_t end;
  if (__builtin_add_overflow(*address, *size, &end) || end > UINT64_MAX - kPage) return false;
  const uint64_t start = round_down(*address);
  *size = round_up(end) - start;
  *address = start;
  return space::contains(start, *size);
}

}  // namespace

int map_anon(uint64_t* at, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  uint64_t address = *at;
  if (!size) return kInvalidArgument;
  if (size > space::g_hi - space::kLo) return kNoSpace;
  size = round_up(size);
  if (flags & kAnywhere) {
    // Low bits of the mask may be anything within a page; more of it asks for alignment.
    uint64_t alignment = kPage;
    while (alignment <= mask && alignment < space::g_hi) alignment <<= 1;
    const bool heap = heap_tag(flags >> 24);
    const uint64_t low = heap ? kHeapStart : space::kLo, high = heap ? kHeapEnd : kDefaultEnd;
    const uint64_t hint = address >= low && address < high ? address : heap ? kHeapStart : kDefaultHint;
    address = space::map_between(low, high, hint, alignment, size, static_cast<uint32_t>(prot));
    // On a Mac, what has no room there goes above the heap (as iDroid's kernel/vm.cpp).
    if (!address && space::g_hi == space::kHiMac)
      address = space::map_between(kHeapEnd, space::g_hi, kHeapEnd, alignment, size, static_cast<uint32_t>(prot));
    if (!address) return kNoSpace;
  } else {
    if (address < space::kLo || (address & (kPage - 1)) || (address & mask)) return kInvalidAddress;
    if (!space::contains(address, size)) return kNoSpace;
    if (flags & kOverwrite) {
      if (!space::map(address, size, static_cast<uint32_t>(prot), true)) return kNoSpace;
      GuestCpu::invalidate_all(address, size);
    } else if (!space::map_between(address, address + size, address, kPage, size, static_cast<uint32_t>(prot))) {
      return kNoSpace;
    }
  }
  *at = address;
  return kSuccess;
}

int protect(uint64_t address, uint64_t size, int prot) {
  if (!size) return kSuccess;
  if (!whole_pages(&address, &size) || !space::protect(address, size, static_cast<uint32_t>(prot) & 7))
    return kInvalidAddress;
  GuestCpu::invalidate_all(address, size);
  return kSuccess;
}

int deallocate(uint64_t address, uint64_t size) {
  if (size && whole_pages(&address, &size)) {
    space::unmap(address, size);
    GuestCpu::invalidate_all(address, size);
  }
  return kSuccess;
}

uint64_t mapped_bytes() { return space::mapped_bytes(); }

int reclaim_allocate(uint32_t, uint32_t, uint64_t*, uint64_t*) { return kNotSupported; }
int reclaim_flush(uint32_t, uint64_t*, uint64_t*) { return kNotSupported; }
int reclaim_resize(uint32_t, uint64_t*, uint64_t*) { return kNotSupported; }
int reclaim_query(uint64_t*, uint64_t*) { return kNotSupported; }
int reclaim_update_accounting(uint64_t*, uint64_t*) { return kNotSupported; }

}  // namespace idroid::vm
