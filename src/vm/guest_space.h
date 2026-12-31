// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's address range, reserved in this process at the addresses the guest
// knows. Guest pages are 16 KiB. Guest "executable" is tracked here only: the host
// never executes guest pages, the JIT reads them.
//
// Private memory is copy-on-write across fork(); shared memory stays shared.
#pragma once
#include <cstddef>
#include <cstdint>

namespace idw::guest_space {

inline constexpr uint64_t kPage = 0x4000;
// Loads and stores ignore the address bits above these, where programs keep tags.
inline constexpr unsigned kAddressBits = 56;
constexpr uint64_t untagged(uint64_t address) { return address & ((uint64_t{1} << kAddressBits) - 1); }
inline constexpr uint64_t kLo = 0x100000000ull;   // end of __PAGEZERO
inline constexpr uint64_t kHiPhone = 0x1800000000ull;  // 96 GiB, as upstream ikernel for iOS
// 192 GiB for a Mac, as iDroid's kernel/vm.h: its JavaScript takes 64 GiB in one piece.
inline constexpr uint64_t kHiMac = 0x3000000000ull;
inline uint64_t g_hi = kHiPhone;  // where the range ends: set by reserve()
// Where other processes map memory into this one, between the default range and malloc's.
// Follows iDroid's kernel/memobj.cpp.
inline constexpr uint64_t kGivenLo = 0x400000000ull, kGivenHi = 0x500000000ull;

enum Prot : uint32_t { kNone = 0, kRead = 1, kWrite = 2, kExec = 4 };

inline uint64_t round_up(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }
inline uint64_t round_down(uint64_t v) { return v & ~(kPage - 1); }
inline bool contains(uint64_t a, uint64_t n) { return a >= kLo && a <= g_hi && n <= g_hi - a; }

// Reserves the range up to `hi`. False when something of the host already lies in it.
bool reserve(uint64_t hi = kHiPhone);
// What is asked when the given range is used where nothing is mapped, to map what another process
// left for this one. True when the address is mapped now.
using Missing = bool (*)(uint64_t address, uint64_t size);
void on_missing(Missing missing);

// Maps zero-filled pages. With fixed, replaces what is at `address`; otherwise
// `address` is a hint. Returns 0 on failure.
uint64_t map(uint64_t address, uint64_t size, uint32_t prot, bool fixed, bool shared = false);
// Maps `size` bytes of a file from `offset`, a multiple of kPage. What lies past the end of
// the file is zero. Private pages come from the file until they are written. A shared,
// writable mapping needs a handle open for writing. The handle may be closed afterwards.
// Returns 0 on failure.
uint64_t map_file(uint64_t address, uint64_t size, uint32_t prot, bool fixed, bool shared, void* file,
                  uint64_t offset);
// Changes the length of an open file, and with it what this process's shared mappings of the file
// reach. False with the host's error on failure.
bool set_file_size(void* file, uint64_t size);
// To be called after a write, which may have made the file longer.
void file_written(void* file);
// Maps zero-filled private pages at the first free place at or after `hint` in
// [low, high), then at one before it. Never replaces anything. Returns 0 on failure.
uint64_t map_between(uint64_t low, uint64_t high, uint64_t hint, uint64_t alignment, uint64_t size, uint32_t prot);
bool unmap(uint64_t address, uint64_t size);
bool protect(uint64_t address, uint64_t size, uint32_t prot);
// The contents become zero, and private pages give their memory back. The range must be mapped.
bool zero(uint64_t address, uint64_t size);

// Whether the range may be used. If so, the caller may then touch it directly.
bool accessible(uint64_t address, uint64_t size, bool write);
bool executable(uint64_t address);

// Checked copies to and from guest memory.
bool copy_in(void* to, uint64_t from, size_t size);
bool copy_out(uint64_t to, const void* from, size_t size);

// Shared memory as an object that can be mapped more than once, in any process. `section` is a
// host handle, the caller's to close.
struct Object {
  void* section;
  uint64_t offset;  // where the memory meant starts in it
  uint64_t length;  // of the section
  uint64_t id;      // the same in every process (see shared_identity)
};
bool create_object(uint64_t size, Object* out);
// Makes the mapped range shared memory, contents and protections as they are.
bool share(uint64_t address, uint64_t size, Object* out);
// Replaces what is at `address`. With `copy`, writes stay in this mapping.
bool map_object(uint64_t address, uint64_t size, uint32_t prot, const Object& object, bool copy);

// The first run of mapped pages that ends above `at`, alike in protection and backing.
struct Extent {
  uint64_t start, end, offset;
  uint32_t prot;
  bool shared;
};
bool extent(uint64_t at, Extent* out);
uint64_t mapped_bytes();

// Names the shared memory at `address` the same way in every process that maps it.
// False for private memory.
bool shared_identity(uint64_t address, uint64_t* object, uint64_t* offset);

}  // namespace idw::guest_space
