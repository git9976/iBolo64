// SPDX-License-Identifier: GPL-3.0-or-later

// Mach's view of guest memory, with iDroid's names (kernel/vm.h). Results are kern_return_t.
#pragma once
#include <cstdint>

#include "vm/guest_space.h"

namespace idroid::vm {

inline constexpr uint64_t kPage = idw::guest_space::kPage;
inline constexpr uint64_t kGuestLo = idw::guest_space::kLo;
inline uint64_t guest_hi() { return idw::guest_space::g_hi; }

using idw::guest_space::round_down;
using idw::guest_space::round_up;
inline bool range_in_guest(uint64_t a, uint64_t n) { return idw::guest_space::contains(a, n); }
inline bool readable(uint64_t a, uint64_t n) { return idw::guest_space::accessible(a, n, false); }
inline bool writable(uint64_t a, uint64_t n) { return idw::guest_space::accessible(a, n, true); }

int map_anon(uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags, int prot);
int protect(uint64_t address, uint64_t size, int prot);
int deallocate(uint64_t address, uint64_t size);
uint64_t mapped_bytes();

// malloc's deferred reclamation buffer: not offered.
int reclaim_allocate(uint32_t size, uint32_t max_size, uint64_t* address, uint64_t* timestamp);
int reclaim_flush(uint32_t max_entries, uint64_t* bytes, uint64_t* timestamp);
int reclaim_resize(uint32_t size, uint64_t* bytes, uint64_t* timestamp);
int reclaim_query(uint64_t* address, uint64_t* size);
int reclaim_update_accounting(uint64_t* bytes, uint64_t* timestamp);

}  // namespace idroid::vm
