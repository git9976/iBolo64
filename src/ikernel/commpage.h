// SPDX-License-Identifier: GPL-3.0-or-later

// The commpages, the kernel's read-only data at fixed guest addresses, and the time base.
#pragma once
#include <cstdint>

namespace idw::ikernel::commpage {

inline constexpr uint64_t kAddress = 0xFFFFFC000ull;
inline constexpr uint64_t kReadOnlyAddress = 0xFFFFF4000ull;
inline constexpr uint64_t kFrequency = 24000000;  // mach_absolute_time() ticks per second
inline constexpr uint32_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint32_t kCpuFamily = 0xDA33D83D;  // A15
inline constexpr uint32_t kCpuFamilyOfMac = 0x1B588BB3;  // M1, as in iDroid

// Maps and fills both pages. False when the memory cannot be had.
bool install();

uint64_t absolute_time();
uint32_t cpu_count();
uint64_t memory_size();
void set_memory_size(uint64_t size);  // of this process; before install()

}  // namespace idw::ikernel::commpage
