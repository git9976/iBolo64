// SPDX-License-Identifier: GPL-3.0-or-later
//
// The layout follows iDroid's kernel/commpage.cpp (GPL-3.0-or-later) and XNU's
// osfmk/arm/cpu_capabilities.h.

#include "ikernel/commpage.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

#include "vm/guest_space.h"
#include "xnu/identity.h"

namespace idw::ikernel::commpage {
namespace {

namespace space = guest_space;

template <typename T>
void put(uint8_t* page, uint32_t offset, T value) {
  memcpy(page + offset, &value, sizeof value);
}

// What the JIT runs, its software fallback included.
uint64_t capabilities(uint32_t cpus) {
  uint64_t c = 0x20 /* 64-byte cache lines */ | 0x80 /* fast thread local storage */ | 0x100 /* AdvSIMD */ |
               0x400 /* VFP */ | 0x800 /* normal memory */ | 0x1000 /* events */ | 0x2000 /* FMA */;
  c |= uint64_t{cpus & 0xFF} << 16;
  c |= 0x01000000 /* AES, SHA-1, SHA-256 */ | 0x02000000 /* LSE */ | 0x04000000 /* CRC32 */;
  return c;
}

uint64_t g_memory = 6ull << 30;  // the phone's

}  // namespace

void set_memory_size(uint64_t size) { g_memory = size; }

uint32_t cpu_count() {
  // The guest keeps CPU numbers in small tables and bit masks.
  return std::clamp<uint32_t>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1, 16);
}

uint64_t memory_size() {
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof status;
  GlobalMemoryStatusEx(&status);
  return std::min<uint64_t>(status.ullTotalPhys & ~(space::kPage - 1), g_memory);
}

uint64_t absolute_time() {
  LARGE_INTEGER now, frequency;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&frequency);
  return static_cast<uint64_t>(static_cast<unsigned __int128>(now.QuadPart) * kFrequency / frequency.QuadPart);
}

bool install() {
  const uint32_t cpus = cpu_count();
  const uint64_t caps = capabilities(cpus);
  for (const uint64_t address : {kAddress, kReadOnlyAddress}) {
    // Shared, so that every process sees one page.
    if (!space::map(address, space::kPage, space::kRead | space::kWrite, true, true)) return false;
    auto* p = reinterpret_cast<uint8_t*>(address);
    memcpy(p, "commpage 64-bit\0", 16);
    put<uint64_t>(p, 0x010, caps);
    put<uint16_t>(p, 0x01E, 3);  // version
    put<uint32_t>(p, 0x020, static_cast<uint32_t>(caps));
    put<uint8_t>(p, 0x022, static_cast<uint8_t>(cpus));
    put<uint8_t>(p, 0x024, 14);  // page shifts
    put<uint8_t>(p, 0x025, 14);
    put<uint16_t>(p, 0x026, 64);  // cache line
    put<uint8_t>(p, 0x02F, 1);    // CPU clusters
    for (uint32_t at : {0x034u, 0x035u, 0x036u}) put<uint8_t>(p, at, static_cast<uint8_t>(cpus));
    put<uint8_t>(p, 0x037, 14);  // kernel page shift
    put<uint64_t>(p, 0x038, memory_size());
    put<uint32_t>(p, 0x080, idroid::identity::mac() ? kCpuFamilyOfMac : kCpuFamily);
    if (address == kAddress) {
      // Offsets 0x88 to 0x98 stay zero: the guest asks for the time with a trap.
      FILETIME now;
      GetSystemTimePreciseAsFileTime(&now);
      const uint64_t wall =
          ((static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime) - 116444736000000000ull) / 10;
      put<uint64_t>(p, 0x0A0, wall - absolute_time() / (kFrequency / 1000000));
    }
    if (!space::protect(address, space::kPage, space::kRead)) return false;
  }
  return true;
}

}  // namespace idw::ikernel::commpage
