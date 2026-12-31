// SPDX-License-Identifier: GPL-3.0-or-later
//
// Memory entries are Windows sections. A process that makes one also gives the session's first
// process a handle to it, which keeps the section alive and from which any other process can
// take a handle of its own. Errors follow iDroid's kernel/memobj.cpp (GPL-3.0-or-later).

#include "memobj.h"

#include <windows.h>

#include <algorithm>
#include <vector>

#include "kernel/ipc.h"
#include "log.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"
#include "wrappers/guest_cpu.h"

namespace idroid::memobj {
namespace {

namespace space = idw::guest_space;

constexpr int kSuccess = 0, kInvalidAddress = 1, kNoSpace = 3, kInvalidArgument = 4, kFailure = 5,
              kResourceShortage = 6;
constexpr uint32_t kMaxEntries = 16384;
constexpr uint32_t kAnywhere = 1, kOverwrite = 0x4000, kReturnDataAddress = 0x100000;
constexpr uint32_t kNamedCreate = 0x020000, kPurgable = 0x040000;

struct Entry {
  bool used;
  bool made;  // NAMED_CREATE: memory of its own
  bool purgable;
  HANDLE section;  // in the first process
  uint64_t offset, size, length, object;
};
// Memory one process mapped into another, taken at its first use. Follows iDroid's
// kernel/memobj.cpp.
struct Given {
  int32_t pid;     // of the process it is for; 0: free
  HANDLE section;  // in the first process
  uint64_t address, size, offset, length, object;
  uint32_t prot;
  bool copy;
};
constexpr uint32_t kMaxGiven = 4096;
struct Table {
  shm::Lock lock;
  uint32_t keeper;  // the first process
  Entry entries[kMaxEntries];
  uint64_t next_given;
  Given given[kMaxGiven];
};
Table* g_table;

HANDLE keeper(Table& t) {
  return OpenProcess(PROCESS_DUP_HANDLE, FALSE, t.keeper);
}

bool lookup(uint64_t index, Entry* out) {
  if (index >= kMaxEntries) return false;
  shm::Hold hold(g_table->lock);
  *out = g_table->entries[index];
  return out->used;
}

int add(const space::Object& object, uint64_t size, bool made, bool purgable, uint32_t* index) {
  const HANDLE process = keeper(*g_table);
  HANDLE kept = nullptr;
  const bool ok = process && DuplicateHandle(GetCurrentProcess(), object.section, process, &kept, 0, FALSE,
                                             DUPLICATE_SAME_ACCESS);
  if (process) CloseHandle(process);
  if (!ok) return kResourceShortage;
  shm::Hold hold(g_table->lock);
  for (uint32_t i = 1; i < kMaxEntries; ++i) {
    Entry& e = g_table->entries[i];
    if (e.used) continue;
    e = {true, made, purgable, kept, object.offset, size, object.length, object.id};
    *index = i;
    return kSuccess;
  }
  return kResourceShortage;
}

// Finds the place asked for, as map_anon does, and leaves it unmapped memory of this size.
int choose(uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags) {
  return vm::map_anon(address, size, mask, flags & (kAnywhere | kOverwrite | 0xFF000000u), 0);
}

int map_object(const space::Object& object, uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags,
               bool copy, int prot) {
  if (const int kr = choose(address, size, mask, flags)) return kr;
  if (!space::map_object(*address, size, static_cast<uint32_t>(prot), object, copy)) {
    vm::deallocate(*address, size);
    return kNoSpace;
  }
  return kSuccess;
}

// Takes what another process gave this one in the range: called at the first use of it.
bool take_given(uint64_t address, uint64_t size) {
  static SRWLOCK one = SRWLOCK_INIT;  // of this process: the others wait for what one takes
  AcquireSRWLockExclusive(&one);
  const int32_t self = proc::self_pid();
  for (uint32_t i = 0; i < kMaxGiven; ++i) {
    Given given;
    {
      shm::Hold hold(g_table->lock);
      given = g_table->given[i];
      if (given.pid != self || given.address >= address + size || address >= given.address + given.size) continue;
      g_table->given[i].pid = 0;
    }
    space::Object object{nullptr, given.offset, given.length, given.object};
    const HANDLE process = keeper(*g_table);
    if (process && DuplicateHandle(process, given.section, GetCurrentProcess(), &object.section, 0, TRUE,
                                   DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
      uint64_t at = given.address;
      if (map_object(object, &at, given.size, 0, kOverwrite, given.copy, static_cast<int>(given.prot)))
        logf("ikernel: cannot take memory at %#llx", static_cast<unsigned long long>(given.address));
      CloseHandle(object.section);
    }
    if (process) CloseHandle(process);
  }
  space::Extent there;
  const bool mapped = space::extent(address, &there) && there.start <= address;
  ReleaseSRWLockExclusive(&one);
  return mapped;
}

// Leaves `object` for the process of `pid`, at an address of the given range.
int give(int32_t pid, const space::Object& object, uint64_t size, uint64_t mask, int prot, bool copy, uint64_t* address) {
  if (size > space::kGivenHi - space::kGivenLo) return kNoSpace;
  const uint64_t align = mask && !(mask & (mask + 1)) && mask + 1 > vm::kPage ? mask + 1 : vm::kPage;
  const HANDLE process = keeper(*g_table);
  HANDLE kept = nullptr;
  const bool ok = process && DuplicateHandle(GetCurrentProcess(), object.section, process, &kept, 0, FALSE,
                                             DUPLICATE_SAME_ACCESS);
  int kr = ok ? kResourceShortage : kFailure;
  if (ok) {
    shm::Hold hold(g_table->lock);
    for (uint32_t i = 0; i < kMaxGiven; ++i) {
      Given& g = g_table->given[i];
      proc::Info info;
      if (g.pid && proc::info_of(g.pid, &info)) continue;
      if (g.pid) DuplicateHandle(process, g.section, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      uint64_t at = (std::max(g_table->next_given, space::kGivenLo) + align - 1) & ~(align - 1);
      if (at + size > space::kGivenHi) at = space::kGivenLo;
      g_table->next_given = at + size;
      g = {pid, kept, at, size, object.offset, object.length, object.id, static_cast<uint32_t>(prot), copy};
      *address = at;
      kr = kSuccess;
      break;
    }
    if (kr) DuplicateHandle(process, kept, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
  }
  if (process) CloseHandle(process);
  return kr;
}

}  // namespace

void init() {
  if (shm::root(g_table)) g_table->keeper = GetCurrentProcessId();
  space::on_missing(take_given);
}

void* open_keeper() { return keeper(*g_table); }

Ledger ledger_of(uint64_t index) {
  Entry e;
  if (!lookup(index & 0xFFFFFFFF, &e) || !e.made) return Ledger::kNone;
  return e.purgable ? Ledger::kPurgeable : Ledger::kTagged;
}

int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name) {
  *name = 0;
  const int prot = static_cast<int>(permission & 7);
  const uint64_t denied = static_cast<uint64_t>(7 & ~prot) << 32;
  uint64_t parent_data = 0;
  space::Object object{};
  uint64_t length = vm::round_up(*size + (offset & (vm::kPage - 1)));
  bool made = false;
  if (!*size || length < *size) return kInvalidArgument;
  if (parent && ipc::kobject_of(parent, &parent_data) == mig::Kobj::kMemEntry) {
    // A part of another entry.
    Entry e;
    if (!lookup(entry_index(parent_data), &e)) return kInvalidArgument;
    const uint64_t start = vm::round_down(offset);
    if (start >= e.size || length > vm::round_up(e.size) - start) return kInvalidArgument;
    const HANDLE process = keeper(*g_table);
    const bool ok = process && DuplicateHandle(process, e.section, GetCurrentProcess(), &object.section, 0, TRUE,
                                               DUPLICATE_SAME_ACCESS);
    if (process) CloseHandle(process);
    if (!ok) return kFailure;
    object.offset = e.offset + start;
    object.length = e.length;
    object.id = e.object;
  } else if (permission & kNamedCreate) {
    length = vm::round_up(*size);
    made = true;
    if (!space::create_object(length, &object)) return kResourceShortage;
  } else {
    // Memory of this task: it becomes shared where it is.
    if (!space::share(vm::round_down(offset), length, &object)) return kInvalidAddress;
  }
  uint32_t index = 0;
  const int kr = add(object, length, made, permission & kPurgable, &index);
  CloseHandle(object.section);
  if (kr) return kr;
  *name = ipc::kobject_port(mig::Kobj::kMemEntry, denied | index);
  *size = length;
  return kSuccess;
}

void port_gone(uint64_t data) {
  const uint64_t index = entry_index(data);
  if (index >= kMaxEntries) return;
  HANDLE section = nullptr;
  {
    shm::Hold hold(g_table->lock);
    Entry& e = g_table->entries[index];
    if (!e.used) return;
    section = e.section;
    e.used = false;
  }
  if (const HANDLE process = keeper(*g_table)) {
    DuplicateHandle(process, section, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    CloseHandle(process);
  }
}

int map_entry(uint64_t index, uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags, uint64_t offset,
              bool copy, int prot) {
  Entry e;
  if (!lookup(index, &e)) return kInvalidArgument;
  prot = prot & kExactProt ? prot & 7 : prot & 7 ? prot & 7 : 3;
  const uint64_t within = offset & (vm::kPage - 1), start = offset - within;
  if (!size) size = e.size - std::min(e.size, start);
  size = vm::round_up(size + within);
  if (!size || start > e.size || size > e.size - start) return kInvalidArgument;
  space::Object object{nullptr, e.offset + start, e.length, e.object};
  const HANDLE process = keeper(*g_table);
  const bool ok = process && DuplicateHandle(process, e.section, GetCurrentProcess(), &object.section, 0, TRUE,
                                             DUPLICATE_SAME_ACCESS);
  if (process) CloseHandle(process);
  if (!ok) return kFailure;
  const int kr = map_object(object, address, size, mask, flags, copy, prot);
  CloseHandle(object.section);
  if (!kr && (flags & kReturnDataAddress)) *address += within;
  return kr;
}

int remap(uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags, uint64_t from, bool copy, int* prot,
          int* max, bool prot_given) {
  if (!size) return kInvalidArgument;
  const uint64_t within = from & (vm::kPage - 1);
  from -= within;
  size = vm::round_up(size + within);
  Region source;
  if (!vm::range_in_guest(from, size) || !region(from, &source) || source.lo > from) return kInvalidAddress;
  const int to_prot = prot_given ? *prot : source.prot;
  int kr;
  if (copy || (!(source.prot & 2) && !source.shared)) {
    // A copy; memory that nobody writes is as good as shared.
    std::vector<uint8_t> bytes(size);
    if (!space::copy_in(bytes.data(), from, size)) return kInvalidAddress;
    if ((kr = vm::map_anon(address, size, mask, flags & (kAnywhere | kOverwrite | 0xFF000000u), 3))) return kr;
    space::copy_out(*address, bytes.data(), size);
    vm::protect(*address, size, to_prot);
  } else {
    space::Object object;
    if (!space::share(from, size, &object)) return kInvalidAddress;
    kr = map_object(object, address, size, mask, flags, false, to_prot);
    CloseHandle(object.section);
    if (kr) return kr;
  }
  if (!prot_given) {
    *prot = source.prot;
    *max = 7;
  }
  if (flags & kReturnDataAddress) *address += within;
  return kSuccess;
}

int map_entry_remote(int target_task, uint64_t index, uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags,
                     uint64_t offset, bool copy, int prot) {
  const int32_t pid = ipc::pid_of_task(target_task);
  if (pid < 0) return kInvalidArgument;
  if (pid == proc::self_pid()) return map_entry(index, address, size, mask, flags, offset, copy, prot);
  Entry e;
  if (!lookup(index, &e)) return kInvalidArgument;
  prot = prot & kExactProt ? prot & 7 : prot & 7 ? prot & 7 : 3;
  const uint64_t within = offset & (vm::kPage - 1), start = offset - within;
  if (!size) size = e.size - std::min(e.size, start);
  size = vm::round_up(size + within);
  if (!size || start > e.size || size > e.size - start) return kInvalidArgument;
  space::Object object{nullptr, e.offset + start, e.length, e.object};
  const HANDLE process = keeper(*g_table);
  const bool ok = process && DuplicateHandle(process, e.section, GetCurrentProcess(), &object.section, 0, TRUE,
                                             DUPLICATE_SAME_ACCESS);
  if (process) CloseHandle(process);
  if (!ok) return kFailure;
  const int kr = give(pid, object, size, mask, prot, copy, address);
  CloseHandle(object.section);
  if (!kr && (flags & kReturnDataAddress)) *address += within;
  return kr;
}

int remap_remote(int target_task, uint64_t* address, uint64_t size, uint64_t mask, uint32_t flags, uint64_t from, bool copy,
                 int* prot, int* max, bool prot_given) {
  const int32_t pid = ipc::pid_of_task(target_task);
  if (pid < 0) return kInvalidArgument;
  if (pid == proc::self_pid()) return remap(address, size, mask, flags, from, copy, prot, max, prot_given);
  if (!size) return kInvalidArgument;
  const uint64_t within = from & (vm::kPage - 1);
  from -= within;
  size = vm::round_up(size + within);
  Region source;
  if (!vm::range_in_guest(from, size) || !region(from, &source) || source.lo > from) return kInvalidAddress;
  const int to_prot = prot_given ? *prot : source.prot;
  space::Object object{};
  if (copy) {
    std::vector<uint8_t> bytes(size);
    if (!space::copy_in(bytes.data(), from, size)) return kInvalidAddress;
    if (!space::create_object(size, &object)) return kResourceShortage;
    void* const view = MapViewOfFile(object.section, FILE_MAP_WRITE, 0, 0, size);
    if (view) memcpy(view, bytes.data(), size), UnmapViewOfFile(view);
    if (!view) {
      CloseHandle(object.section);
      return kResourceShortage;
    }
  } else if (!space::share(from, size, &object)) {
    return kInvalidAddress;
  }
  const int kr = give(pid, object, size, mask, to_prot, false, address);
  CloseHandle(object.section);
  if (kr) return kr;
  if (!prot_given) {
    *prot = source.prot;
    *max = 7;
  }
  if (flags & kReturnDataAddress) *address += within;
  return kSuccess;
}

int vm_copy(uint64_t from, uint64_t size, uint64_t to) {
  if (!size) return kSuccess;
  std::vector<uint8_t> bytes(size);
  if (!space::copy_in(bytes.data(), from, size) || !space::copy_out(to, bytes.data(), size)) return kInvalidAddress;
  idw::GuestCpu::invalidate_all(to, size);
  return kSuccess;
}

bool region(uint64_t at, Region* out) {
  space::Extent e;
  if (!space::extent(at, &e)) return false;
  *out = {e.start, e.end, e.offset, static_cast<int>(e.prot), e.shared};
  return true;
}

}  // namespace idroid::memobj
