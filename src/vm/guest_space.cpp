// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm/guest_space.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

#include "base/log.h"
#include "base/promised.h"
#include "base/shared_arena.h"
#include "vm/sparse_table.h"

namespace idw::guest_space {
namespace {

constexpr uint64_t kPages = (kHi - kLo) / kPage;
constexpr uint64_t kHostPage = 0x1000;
constexpr uint8_t kUsed = 0x80;
// Reserved only: a program may map far more than it touches, and the host counts every page it
// backs. The first use, which faults, gets memory for the pages around it (see usable).
constexpr uint8_t kLazy = 0x40;
// Of a private view, not written since it was mapped. The host counts such pages from the moment
// they are writable, so they are read-only until the first write (see make_writable).
constexpr uint8_t kClean = 0x20;
// Of a large private view that is not mapped here yet: the host promises the page tables of a view
// at once, for all of its size. It is mapped piece by piece, when something of a piece is used.
constexpr uint8_t kAway = 0x10;
constexpr uint64_t kAwayFrom = 0x800000, kPiece = 0x400000;
constexpr uint64_t kWriteStep = 0x10000;
constexpr uint64_t kLazyFrom = 0x40000, kLazyStep = 0x10000;
constexpr uint64_t kDefaultHint = 0x310000000ull;  // above the shared cache

// One byte per guest page: kUsed plus its protection. Zero pages cost nothing.
std::atomic<uint8_t>* g_pages;
SRWLOCK g_lock = SRWLOCK_INIT;

enum class Backing : uint8_t {
  kPrivate,  // a host allocation
  kShared,   // a view of a section, seen by every process that has it
  kCopy,     // a private view of a file: pages leave the file when written
};
// One host allocation or one view. The end of a file can fall inside a guest page, so
// regions are multiples of the host page only.
struct Region {
  uint64_t size;
  HANDLE section;
  uint64_t offset;
  uint64_t object;
  Backing backing;
  bool read_only;  // a shared view of a file not open for writing
  uint64_t length;  // of the section, in bytes
  // Of a shared mapping of a file: which file. The part past its end is private memory with
  // this set, until the file is longer (see refit).
  FILE_ID_INFO file{};
  bool away = false;  // not mapped yet: a placeholder, with kAway set for its pages

  bool of_file() const { return file.VolumeSerialNumber != 0; }
};
std::map<uint64_t, Region> g_regions;
// Unused ranges by start. Each is exactly one host placeholder, and no two touch.
std::map<uint64_t, uint64_t> g_free;
// The files with shared mappings that reach past their end.
std::vector<FILE_ID_INFO> g_outgrown;
std::atomic<bool> g_any_outgrown;

// These have no import library entry in every toolchain.
decltype(&VirtualAlloc2) g_alloc2;
decltype(&MapViewOfFile3) g_map3;
decltype(&UnmapViewOfFile2) g_unmap2;

struct Exclusive {
  Exclusive() { AcquireSRWLockExclusive(&g_lock); }
  ~Exclusive() { ReleaseSRWLockExclusive(&g_lock); }
};
struct Shared {
  Shared() { AcquireSRWLockShared(&g_lock); }
  ~Shared() { ReleaseSRWLockShared(&g_lock); }
};

void* host(uint64_t address) { return reinterpret_cast<void*>(address); }
uint64_t index_of(uint64_t address) { return (address - kLo) / kPage; }

DWORD host_protection(uint32_t prot, Backing backing = Backing::kPrivate) {
  if (prot & kWrite) return backing == Backing::kCopy ? PAGE_WRITECOPY : PAGE_READWRITE;
  return prot & (kRead | kExec) ? PAGE_READONLY : PAGE_NOACCESS;
}

// What the host allows for a page with this entry in the table.
DWORD host_protection_of(uint8_t page, Backing backing) {
  if (backing == Backing::kCopy && (page & kClean) && (page & kWrite)) return PAGE_READONLY;
  return host_protection(page & 7, backing);
}

bool aligned_range(uint64_t address, uint64_t size) {
  return size && !(address & (kPage - 1)) && !(size & (kPage - 1)) && contains(address, size);
}

void mark(uint64_t address, uint64_t size, uint8_t value) {
  const uint64_t first = index_of(address), count = size / kPage;
  for (uint64_t i = 0; i < count; ++i) g_pages[first + i].store(value, std::memory_order_release);
}

// The same, for pages whose memory stays as it is.
void mark_protection(uint64_t address, uint64_t size, uint32_t prot) {
  const uint64_t first = index_of(address), count = size / kPage;
  for (uint64_t i = first; i < first + count; ++i)
    g_pages[i].store(static_cast<uint8_t>((g_pages[i].load() & (kLazy | kClean | kAway)) | kUsed | prot), std::memory_order_release);
}

// Calls f(from, to, flags) for each run of pages that have memory and the same flags. The range
// can start or end inside a guest page.
template <typename F>
void each_backed(uint64_t address, uint64_t end, F f) {
  for (uint64_t at = address; at < end;) {
    constexpr uint8_t kFlags = kLazy | kClean;
    const uint8_t flags = g_pages[index_of(at)].load() & kFlags;
    uint64_t stop = at;
    while (stop < end && (g_pages[index_of(stop)].load() & kFlags) == flags) stop = std::min(round_down(stop) + kPage, end);
    if (!(flags & kLazy)) f(at, stop, flags);
    at = stop;
  }
}

// A failed host call in the middle of a change leaves the tables wrong.
void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  logf("ikernel: guest memory: host error %lu at line %d", GetLastError(), line);
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

bool split_placeholder(uint64_t address, uint64_t size) {
  return VirtualFree(host(address), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

// Records a placeholder as unused and joins it with its neighbours.
void give_back(uint64_t address, uint64_t size) {
  uint64_t start = address, end = address + size;
  auto next = g_free.lower_bound(address);
  if (next != g_free.end() && next->first == end) {
    end += next->second;
    next = g_free.erase(next);
  }
  if (next != g_free.begin()) {
    const auto before = std::prev(next);
    if (before->first + before->second == start) {
      start = before->first;
      g_free.erase(before);
    }
  }
  if (end - start != size) require(VirtualFree(host(start), end - start, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS));
  g_free[start] = end - start;
}

// Cuts a placeholder of exactly this range out of the unused one around it.
void take(uint64_t address, uint64_t size) {
  const auto it = std::prev(g_free.upper_bound(address));
  const uint64_t start = it->first, end = start + it->second;
  if (start != address || end != address + size) require(split_placeholder(address, size));
  g_free.erase(it);
  if (start < address) g_free[start] = address - start;
  if (address + size < end) g_free[address + size] = end - address - size;
}

void map_view(uint64_t address, const Region& r) {
  if (r.away) {
    g_regions[address] = r;
    return;
  }
  const ULONG protection = r.backing == Backing::kCopy || r.read_only ? PAGE_READONLY : PAGE_READWRITE;
  // A view may not reach past the last byte of a file; the host fills up the page.
  require(when_promised([&] {
    return g_map3(r.section, nullptr, host(address), r.offset, std::min(r.size, r.length - r.offset),
                  MEM_REPLACE_PLACEHOLDER, protection, nullptr, 0) != nullptr;
  }));
  g_regions[address] = r;
}

HANDLE duplicate(HANDLE h) {
  HANDLE copy = nullptr;
  require(DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS));
  return copy;
}

void restore_protection(uint64_t address, uint64_t size, Backing backing) {
  const uint64_t end = address + size;
  for (uint64_t a = address; a < end;) {
    const DWORD wanted = host_protection_of(g_pages[index_of(a)].load(), backing);
    uint64_t stop = a;
    while (stop < end && host_protection_of(g_pages[index_of(stop)].load(), backing) == wanted) stop = std::min(round_down(stop) + kPage, end);
    DWORD old;
    require(when_promised([&] { return VirtualProtect(host(a), stop - a, wanted, &old) != 0; }));
    a = stop;
  }
}

// Maps the pieces that are away of what the range touches. With the lock held alone.
void bring(uint64_t address, uint64_t size) {
  const uint64_t end = address + size;
  auto it = g_regions.upper_bound(address);
  if (it != g_regions.begin()) --it;
  while (it != g_regions.end() && it->first < end) {
    const uint64_t start = it->first, stop = start + it->second.size;
    if (!it->second.away || stop <= address) {
      ++it;
      continue;
    }
    const Region r = it->second;
    const uint64_t from = std::max(start, std::max(start, address) & ~(kPiece - 1));
    const uint64_t to = std::min(stop, (std::min(stop, end) + kPiece - 1) & ~(kPiece - 1));
    if (from != start || to != stop) require(split_placeholder(from, to - from));
    auto part = [&](uint64_t first, uint64_t last, bool away) {
      if (first >= last) return;
      Region piece = r;
      piece.size = last - first;
      piece.section = duplicate(r.section);
      piece.offset += first - start;
      piece.away = away;
      map_view(first, piece);
    };
    g_regions.erase(it);
    part(start, from, true);
    part(from, to, false);
    part(to, stop, true);
    CloseHandle(r.section);
    // The first and the last page may be in two regions: those have one mapping, and go together.
    for (uint64_t a = from; a < to; a += kPage) g_pages[index_of(a)].fetch_and(static_cast<uint8_t>(~kAway));
    restore_protection(from, to - from, r.backing);
    it = g_regions.lower_bound(to);
  }
}

// Private memory in a placeholder of exactly this range.
bool map_private(uint64_t address, uint64_t size, uint32_t prot) {
  const bool lazy = size >= kLazyFrom;
  if (!when_promised([&] {
        return g_alloc2(nullptr, host(address), size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | (lazy ? 0 : MEM_COMMIT),
                        host_protection(prot), nullptr, 0) != nullptr;
      }))
    return false;
  g_regions[address] = {size, nullptr, 0, 0, Backing::kPrivate, false, 0};
  mark(address, size, static_cast<uint8_t>(kUsed | prot | (lazy ? kLazy : 0)));
  return true;
}

// Gives the lazy page at `address` memory, and those near it that are alike. With the lock held,
// shared at least: doing it twice does no harm.
bool back_page(uint64_t address) {
  const auto region = std::prev(g_regions.upper_bound(address));
  const uint8_t page = g_pages[index_of(address)].load();
  if (!(page & kLazy)) return true;
  const uint64_t step = address & ~(kLazyStep - 1);
  const uint64_t low = std::max(step, region->first), high = std::min(step + kLazyStep, region->first + region->second.size);
  uint64_t from = round_down(address), to = from + kPage;
  while (from > low && g_pages[index_of(from - kPage)].load() == page) from -= kPage;
  while (to < high && g_pages[index_of(to)].load() == page) to += kPage;
  if (!when_promised([&] { return VirtualAlloc(host(from), to - from, MEM_COMMIT, host_protection(page & 7)) != nullptr; })) return false;
  for (uint64_t a = from; a < to; a += kPage) g_pages[index_of(a)].fetch_and(static_cast<uint8_t>(~kLazy));
  return true;
}

// Lets the page at `address` of a private view be written, and those near it that are alike. With
// the lock held, shared at least.
bool make_writable(uint64_t address) {
  const uint8_t page = g_pages[index_of(address)].load();
  if (!(page & kClean)) return true;
  const uint64_t low = address & ~(kWriteStep - 1), high = low + kWriteStep;
  uint64_t from = round_down(address), to = from + kPage;
  while (from > low && g_pages[index_of(from - kPage)].load() == page) from -= kPage;
  while (to < high && g_pages[index_of(to)].load() == page) to += kPage;
  for (auto it = std::prev(g_regions.upper_bound(from)); it != g_regions.end() && it->first < to; ++it) {
    const uint64_t start = std::max(it->first, from), stop = std::min(it->first + it->second.size, to);
    DWORD old;
    if (start < stop && !when_promised([&] {
          return VirtualProtect(host(start), stop - start, host_protection(page & 7, it->second.backing), &old) != 0;
        }))
      return false;
  }
  for (uint64_t a = from; a < to; a += kPage) g_pages[index_of(a)].fetch_and(static_cast<uint8_t>(~kClean));
  return true;
}

// Whether something of the range is away, so that bring() has to come first.
bool any_away(uint64_t address, uint64_t size) {
  if (!g_pages || !size || !contains(address, size)) return false;
  for (uint64_t i = index_of(address), last = index_of(address + size - 1); i <= last; ++i)
    if (g_pages[i].load(std::memory_order_acquire) & kAway) return true;
  return false;
}

// The lock, shared, with all of the range mapped that is in use.
struct SharedWith {
  SharedWith(uint64_t address, uint64_t size) {
    AcquireSRWLockShared(&g_lock);
    while (any_away(address, size)) {
      ReleaseSRWLockShared(&g_lock);
      {
        Exclusive guard;
        bring(address, size);
      }
      AcquireSRWLockShared(&g_lock);
    }
  }
  ~SharedWith() { ReleaseSRWLockShared(&g_lock); }
};

// accessible() with the lock held.
bool usable(uint64_t address, uint64_t size, bool write) {
  if (!g_pages || !size || !contains(address, size)) return false;
  const uint64_t first = index_of(address), last = index_of(address + size - 1);
  const uint8_t wanting = kLazy | kAway | (write ? kClean : 0);
  bool prepare = false;
  for (uint64_t i = first; i <= last; ++i) {
    const uint8_t page = g_pages[i].load(std::memory_order_acquire);
    if (!(page & kUsed) || !(page & (write ? kWrite : kRead | kWrite | kExec))) return false;
    prepare |= (page & wanting) != 0;
  }
  for (uint64_t i = first; prepare && i <= last; ++i)
    if (!back_page(kLo + i * kPage) || (write && !make_writable(kLo + i * kPage))) return false;
  return true;
}

using SavedPages = std::vector<std::pair<uint64_t, std::vector<uint8_t>>>;

// The pages of a private view that differ from the file: unmapping it loses them.
SavedPages changed_pages(const Region& r, uint64_t start, uint64_t from, uint64_t to) {
  SavedPages saved;
  if (from >= to) return saved;
  constexpr uint64_t kGranularity = 0x10000;
  const uint64_t offset = r.offset + (from - start), aligned = offset & ~(kGranularity - 1);
  void* const original = MapViewOfFile(r.section, FILE_MAP_READ, static_cast<DWORD>(aligned >> 32),
                                       static_cast<DWORD>(aligned),
                                       std::min(offset + (to - from), r.length) - aligned);
  require(original != nullptr);
  DWORD old;
  require(VirtualProtect(host(from), to - from, PAGE_READONLY, &old));
  const uint8_t* source = static_cast<const uint8_t*>(original) + (offset - aligned);
  for (uint64_t a = from; a < to; a += kHostPage, source += kHostPage) {
    if (g_pages[index_of(a)].load() & kClean) continue;
    const auto* page = static_cast<const uint8_t*>(host(a));
    if (memcmp(page, source, kHostPage)) saved.emplace_back(a, std::vector<uint8_t>(page, page + kHostPage));
  }
  UnmapViewOfFile(original);
  return saved;
}

// Makes the range unused, whatever is in it.
void clear(uint64_t address, uint64_t size) {
  const uint64_t end = address + size;
  // What goes as a whole need not come first.
  bring(address, kPage);
  bring(end - kPage, kPage);
  mark(address, size, 0);
  auto it = g_regions.upper_bound(address);
  if (it != g_regions.begin()) --it;
  while (it != g_regions.end() && it->first < end) {
    const uint64_t start = it->first, stop = start + it->second.size;
    if (stop <= address) {
      ++it;
      continue;
    }
    const Region r = it->second;
    const uint64_t from = std::max(start, address), to = std::min(stop, end);
    it = g_regions.erase(it);
    if (!r.section) {
      require(split_placeholder(from, to - from));
      auto keep = [&](uint64_t first, uint64_t last) {
        if (first >= last) return;
        Region& left = g_regions[first] = r;
        left.size = last - first;
        if (r.of_file()) left.offset += first - start;
      };
      keep(start, from);
      keep(to, stop);
    } else {
      // A view goes as a whole; what is left of it is mapped again. The lock keeps
      // other threads' faults on those pages waiting (see copy_in).
      SavedPages before, after;
      if (r.backing == Backing::kCopy) {
        before = changed_pages(r, start, start, from);
        after = changed_pages(r, start, to, stop);
      }
      if (!r.away) require(g_unmap2(GetCurrentProcess(), host(start), MEM_PRESERVE_PLACEHOLDER));
      if (from != start || to != stop) require(split_placeholder(from, to - from));
      auto keep = [&](uint64_t first, uint64_t last, const SavedPages& pages) {
        if (first >= last) return;
        map_view(first, {last - first, duplicate(r.section), r.offset + (first - start), r.object, r.backing,
                         r.read_only, r.length, r.file});
        for (const auto& [at, bytes] : pages) {
          DWORD old;
          require(when_promised([&] { return VirtualProtect(host(at), bytes.size(), PAGE_WRITECOPY, &old) != 0; }));
          memcpy(host(at), bytes.data(), bytes.size());
        }
        restore_protection(first, last - first, r.backing);
      };
      keep(start, from, before);
      keep(to, stop, after);
      CloseHandle(r.section);
    }
    give_back(from, to - from);
    it = g_regions.lower_bound(to);
  }
}

bool same_file(const FILE_ID_INFO& a, const FILE_ID_INFO& b) {
  return a.VolumeSerialNumber == b.VolumeSerialNumber && !memcmp(&a.FileId, &b.FileId, sizeof a.FileId);
}
FILE_ID_INFO identity_of(HANDLE file) {
  FILE_ID_INFO id{};
  if (!GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof id)) id = {};
  return id;
}

// A section of the whole file as it is now. Null for an empty file, or on failure.
HANDLE open_section(HANDLE file, bool shared, bool* read_only) {
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  *read_only = false;
  HANDLE section = CreateFileMappingW(file, &inherit, shared ? PAGE_READWRITE : PAGE_WRITECOPY, 0, 0, nullptr);
  if (section || !shared) return section;
  *read_only = true;
  return CreateFileMappingW(file, &inherit, PAGE_READONLY, 0, 0, nullptr);
}

// How much of a mapping of `size` bytes lies in a file of `length`, in whole host pages.
uint64_t part_in_file(uint64_t offset, uint64_t size, uint64_t length) {
  return offset < length ? std::min(size, (length - offset + kHostPage - 1) & ~(kHostPage - 1)) : 0;
}

// Maps a file into a placeholder of exactly this range: `r` describes the part in the file, of
// r.size bytes, and what follows is private memory. The table of pages is the caller's.
void place_file(uint64_t address, uint64_t size, const Region& r) {
  const uint64_t in_file = r.size;
  if (in_file && in_file < size) require(split_placeholder(address, in_file));
  if (in_file) map_view(address, r);
  if (in_file == size) return;
  require(when_promised([&] {
    return g_alloc2(nullptr, host(address + in_file), size - in_file, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                    PAGE_READWRITE, nullptr, 0) != nullptr;
  }));
  Region& rest = g_regions[address + in_file] = {size - in_file, nullptr, 0, 0, Backing::kPrivate, false, 0};
  if (!r.of_file()) return;
  rest.offset = r.offset + in_file;
  rest.object = r.object;
  rest.file = r.file;
  if (std::none_of(g_outgrown.begin(), g_outgrown.end(), [&](const FILE_ID_INFO& f) { return same_file(f, r.file); }))
    g_outgrown.push_back(r.file);
  g_any_outgrown = true;
}

void restore_protections(uint64_t address, uint64_t size) {
  for (auto it = g_regions.find(address); it != g_regions.end() && it->first < address + size; ++it)
    restore_protection(it->first, it->second.size, it->second.backing);
}

// Changes a file's length with `resize`, if given, and makes the shared mappings of it in this
// process reach as far as the file does. The host shortens no file that is mapped, and its views
// do not grow; on XNU a mapping follows the file. Other threads' faults wait for the lock.
bool refit(HANDLE file, const FILE_ID_INFO& id, const uint64_t* resize) {
  auto change = [&] {
    FILE_END_OF_FILE_INFO end;
    if (resize) end.EndOfFile.QuadPart = static_cast<int64_t>(*resize);
    return !resize || SetFileInformationByHandle(file, FileEndOfFileInfo, &end, sizeof end);
  };
  struct Piece {
    uint64_t address, size, offset, object;
    int regions;
  };
  std::vector<Piece> pieces;
  bool outgrown = false;
  for (const auto& [start, r] : g_regions) {
    if (!r.of_file() || !same_file(r.file, id)) continue;
    outgrown |= !r.section;
    if (!pieces.empty()) {
      Piece& last = pieces.back();
      if (last.address + last.size == start && last.offset + last.size == r.offset && last.object == r.object) {
        last.size += r.size;
        ++last.regions;
        continue;
      }
    }
    pieces.push_back({start, r.size, r.offset, r.object, 1});
  }
  LARGE_INTEGER before{}, length{};
  GetFileSizeEx(file, &before);
  bool done = change();
  DWORD error = done ? 0 : GetLastError();
  if (pieces.empty() || (!done && error != ERROR_USER_MAPPED_FILE)) {
    SetLastError(error);
    return done;
  }
  GetFileSizeEx(file, &length);
  if (done && (!outgrown || (resize && length.QuadPart == before.QuadPart))) return true;

  for (const Piece& p : pieces) {
    for (auto it = g_regions.find(p.address); it != g_regions.end() && it->first < p.address + p.size;) {
      if (it->second.section) {
        require(g_unmap2(GetCurrentProcess(), host(it->first), MEM_PRESERVE_PLACEHOLDER));
        CloseHandle(it->second.section);
      } else {
        require(split_placeholder(it->first, it->second.size));
      }
      it = g_regions.erase(it);
    }
    if (p.regions > 1) require(VirtualFree(host(p.address), p.size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS));
  }
  if (!done) {
    done = change();
    error = done ? 0 : GetLastError();
    GetFileSizeEx(file, &length);
  }
  std::erase_if(g_outgrown, [&](const FILE_ID_INFO& f) { return same_file(f, id); });
  const uint64_t end = static_cast<uint64_t>(length.QuadPart);
  bool read_only = false;
  HANDLE section = nullptr;
  if (end) {
    // The caller's handle may be for writing only.
    const HANDLE both = ReOpenFile(file, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    section = open_section(both != INVALID_HANDLE_VALUE ? both : file, true, &read_only);
    if (both != INVALID_HANDLE_VALUE) CloseHandle(both);
    if (!section) logf("ikernel: guest memory: a file that changed its length cannot be mapped again: host error %lu", GetLastError());
  }
  for (const Piece& p : pieces) {
    bool writable = false;
    for (uint64_t a = round_down(p.address); a < p.address + p.size; a += kPage)
      writable |= (g_pages[index_of(a)].load() & kWrite) != 0;
    const bool possible = section && !(read_only && writable);
    const uint64_t in_file = possible ? part_in_file(p.offset, p.size, end) : 0;
    place_file(p.address, p.size, {in_file, in_file ? duplicate(section) : nullptr, p.offset, p.object, Backing::kShared, read_only, end, id});
    for (uint64_t a = round_down(p.address); a < p.address + p.size; a += kPage)
      g_pages[index_of(a)].fetch_and(static_cast<uint8_t>(~(kLazy | kClean)));
    restore_protections(p.address, p.size);
  }
  if (section) CloseHandle(section);
  g_any_outgrown = !g_outgrown.empty();
  SetLastError(error);
  return done;
}

// First use of a lazy page, by translated code or by ikernel itself. Everything in this file
// that touches guest memory with the lock held gives it memory beforehand.
LONG CALLBACK on_fault(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& e = *info->ExceptionRecord;
  if (e.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const uint64_t address = e.ExceptionInformation[1];
  const bool write = e.ExceptionInformation[0] == 1;
  if (!contains(address, 1)) return EXCEPTION_CONTINUE_SEARCH;
  SharedWith guard(address, 1);
  const uint8_t page = g_pages[index_of(address)].load();
  if (!(page & kUsed) || !(page & (write ? kWrite : kRead | kWrite | kExec))) return EXCEPTION_CONTINUE_SEARCH;
  if (page & kLazy) return back_page(address) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
  if (write && (page & kClean)) return make_writable(address) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
  // Another thread may have been faster.
  MEMORY_BASIC_INFORMATION now;
  if (!VirtualQuery(host(address), &now, sizeof now) || now.State != MEM_COMMIT) return EXCEPTION_CONTINUE_SEARCH;
  const DWORD needed = write ? PAGE_READWRITE | PAGE_WRITECOPY : PAGE_READWRITE | PAGE_WRITECOPY | PAGE_READONLY;
  return now.Protect & needed ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

uint64_t find_free(uint64_t hint, uint64_t size) {
  auto search = [&](uint64_t from) -> uint64_t {
    auto it = g_free.upper_bound(from);
    if (it != g_free.begin()) --it;
    for (; it != g_free.end(); ++it) {
      const uint64_t start = std::max(it->first, from), end = it->first + it->second;
      if (start < end && end - start >= size) return start;
    }
    return 0;
  };
  if (const uint64_t found = search(contains(hint, size) ? round_down(hint) : kDefaultHint)) return found;
  return search(kLo);
}

template <typename F>
bool load_function(HMODULE module, const char* name, F* out) {
  *out = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(module, name)));
  return *out != nullptr;
}

}  // namespace

bool reserve() {
  if (g_pages) return true;
  const HMODULE module = GetModuleHandleW(L"kernelbase.dll");
  if (!load_function(module, "VirtualAlloc2", &g_alloc2) || !load_function(module, "MapViewOfFile3", &g_map3) ||
      !load_function(module, "UnmapViewOfFile2", &g_unmap2))
    return false;
  void* const table = sparse_table::create(kPages);
  if (!table) return false;
  if (!g_alloc2(nullptr, host(kLo), kHi - kLo, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)) return false;
  g_free[kLo] = kHi - kLo;
  g_pages = static_cast<std::atomic<uint8_t>*>(table);
  return AddVectoredExceptionHandler(1, on_fault) != nullptr;
}

uint64_t map(uint64_t address, uint64_t size, uint32_t prot, bool fixed, bool shared) {
  if (!size || size > kHi - kLo) return 0;
  size = round_up(size);
  if (fixed && !aligned_range(address, size)) return 0;
  // Shared memory can fail for want of memory: ask before anything is replaced.
  HANDLE section = nullptr;
  if (shared) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    when_promised([&] {
      section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                   static_cast<DWORD>(size), nullptr);
      return section != nullptr;
    });
    if (!section) return 0;
  }
  Exclusive guard;
  if (fixed) {
    clear(address, size);
  } else {
    address = find_free(address, size);
    if (!address) {
      if (section) CloseHandle(section);
      return 0;
    }
  }
  take(address, size);
  if (shared) {
    map_view(address, {size, section, 0, shared_arena::next_id(), Backing::kShared, false, size});
    DWORD old;
    require(VirtualProtect(host(address), size, host_protection(prot), &old));
  } else {
    if (!map_private(address, size, prot)) {
      give_back(address, size);
      return 0;
    }
    return address;
  }
  mark(address, size, static_cast<uint8_t>(kUsed | prot));
  return address;
}

uint64_t map_between(uint64_t low, uint64_t high, uint64_t hint, uint64_t alignment, uint64_t size, uint32_t prot) {
  if (!size || size > kHi - kLo) return 0;
  size = round_up(size);
  low = std::max(low, kLo);
  high = std::min(high, kHi);
  auto search = [&](uint64_t from) -> uint64_t {
    auto it = g_free.upper_bound(from);
    if (it != g_free.begin()) --it;
    for (; it != g_free.end() && it->first < high; ++it) {
      const uint64_t start = (std::max(it->first, from) + alignment - 1) & ~(alignment - 1);
      const uint64_t end = std::min(it->first + it->second, high);
      if (start < end && end - start >= size) return start;
    }
    return 0;
  };
  Exclusive guard;
  uint64_t address = search(std::max(round_down(hint), low));
  if (!address && hint > low) address = search(low);
  if (!address) return 0;
  take(address, size);
  if (!map_private(address, size, prot)) {
    give_back(address, size);
    return 0;
  }
  return address;
}

uint64_t map_file(uint64_t address, uint64_t size, uint32_t prot, bool fixed, bool shared, void* file,
                  uint64_t offset) {
  if (!size || size > kHi - kLo || (offset & (kPage - 1))) return 0;
  size = round_up(size);
  if (fixed && !aligned_range(address, size)) return 0;
  LARGE_INTEGER length;
  if (!GetFileSizeEx(file, &length)) return 0;
  const uint64_t end = static_cast<uint64_t>(length.QuadPart);
  const uint64_t in_file = part_in_file(offset, size, end);
  if (!in_file && !shared) return map(address, size, prot, fixed);
  bool read_only = false;
  const HANDLE section = in_file ? open_section(file, shared, &read_only) : nullptr;
  if (in_file && (!section || (read_only && (prot & kWrite)))) {
    if (section) CloseHandle(section);
    return 0;
  }
  const FILE_ID_INFO id = shared ? identity_of(file) : FILE_ID_INFO{};
  Exclusive guard;
  if (fixed) {
    clear(address, size);
  } else {
    address = find_free(address, size);
    if (!address) {
      if (section) CloseHandle(section);
      return 0;
    }
  }
  take(address, size);
  // Only whole guest pages are away: the end of a file may be inside one.
  const bool away = !shared && in_file == size && size >= kAwayFrom && end - offset >= size;
  Region r{in_file, section, offset, shared_arena::next_id(), shared ? Backing::kShared : Backing::kCopy, read_only, end, id};
  r.away = away;
  place_file(address, size, r);
  mark(address, size, static_cast<uint8_t>(kUsed | prot | (shared ? 0 : kClean) | (away ? kAway : 0)));
  if (!away) restore_protections(address, size);
  return address;
}

bool set_file_size(void* file, uint64_t size) {
  const FILE_ID_INFO id = identity_of(file);
  Exclusive guard;
  return refit(file, id, &size);
}

void file_written(void* file) {
  if (!g_any_outgrown.load(std::memory_order_relaxed)) return;
  const FILE_ID_INFO id = identity_of(file);
  Exclusive guard;
  if (std::none_of(g_outgrown.begin(), g_outgrown.end(), [&](const FILE_ID_INFO& f) { return same_file(f, id); })) return;
  // Only when the file now has bytes that a mapping shows as private memory.
  LARGE_INTEGER length;
  if (!GetFileSizeEx(file, &length)) return;
  for (const auto& [start, r] : g_regions) {
    if (r.section || !r.of_file() || !same_file(r.file, id)) continue;
    if (r.offset < static_cast<uint64_t>(length.QuadPart)) {
      refit(file, id, nullptr);
      return;
    }
  }
}

bool unmap(uint64_t address, uint64_t size) {
  size = round_up(size);
  if (!aligned_range(address, size)) return false;
  Exclusive guard;
  clear(address, size);
  return true;
}

bool protect(uint64_t address, uint64_t size, uint32_t prot) {
  size = round_up(size);
  if (!aligned_range(address, size)) return false;
  Exclusive guard;
  const uint64_t first = index_of(address), count = size / kPage, end = address + size;
  for (uint64_t i = 0; i < count; ++i)
    if (!(g_pages[first + i].load(std::memory_order_relaxed) & kUsed)) return false;
  // The host changes one allocation at a time. What is away gets its protection when it is mapped.
  for (auto it = std::prev(g_regions.upper_bound(address)); it != g_regions.end() && it->first < end; ++it) {
    if (it->second.away) continue;
    const uint64_t from = std::max(it->first, address), to = std::min(it->first + it->second.size, end);
    bool ok = true;
    each_backed(from, to, [&](uint64_t start, uint64_t stop, uint8_t flags) {
      DWORD old;
      const DWORD wanted = host_protection_of(static_cast<uint8_t>(flags | prot), it->second.backing);
      ok &= when_promised([&] { return VirtualProtect(host(start), stop - start, wanted, &old) != 0; });
    });
    if (!ok) return false;
  }
  mark_protection(address, size, prot);
  return true;
}

bool zero(uint64_t address, uint64_t size) {
  size = round_up(size);
  if (!aligned_range(address, size)) return false;
  Exclusive guard;
  const uint64_t end = address + size;
  for (uint64_t a = address; a < end; a += kPage)
    if (!(g_pages[index_of(a)].load() & kUsed)) return false;
  bring(address, size);
  for (auto it = std::prev(g_regions.upper_bound(address)); it != g_regions.end() && it->first < end; ++it) {
    const uint64_t from = std::max(it->first, address), to = std::min(it->first + it->second.size, end);
    if (it->second.backing == Backing::kPrivate && !((from | to) & (kPage - 1))) {
      require(VirtualFree(host(from), to - from, MEM_DECOMMIT));
      for (uint64_t a = from; a < to; a += kPage) g_pages[index_of(a)].fetch_or(kLazy);
      continue;
    }
    DWORD old;
    require(when_promised([&] { return VirtualProtect(host(from), to - from, host_protection(kWrite, it->second.backing), &old) != 0; }));
    memset(host(from), 0, to - from);
    for (uint64_t a = from; a < to; a = round_down(a) + kPage) g_pages[index_of(a)].fetch_and(static_cast<uint8_t>(~kClean));
    restore_protection(from, to - from, it->second.backing);
  }
  return true;
}

bool accessible(uint64_t address, uint64_t size, bool write) {
  SharedWith guard(address, size);
  return usable(address, size, write);
}

bool executable(uint64_t address) {
  return g_pages && contains(address, 4) &&
         (g_pages[index_of(address)].load(std::memory_order_acquire) & (kUsed | kExec)) == (kUsed | kExec);
}

bool copy_in(void* to, uint64_t from, size_t size) {
  if (!size) return true;
  from = untagged(from);
  SharedWith guard(from, size);
  if (!usable(from, size, false)) return false;
  memcpy(to, host(from), size);
  return true;
}

bool copy_out(uint64_t to, const void* from, size_t size) {
  if (!size) return true;
  to = untagged(to);
  SharedWith guard(to, size);
  if (!usable(to, size, true)) return false;
  memcpy(host(to), from, size);
  return true;
}

bool create_object(uint64_t size, Object* out) {
  size = round_up(size);
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  HANDLE section = nullptr;
  when_promised([&] {
    section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                 static_cast<DWORD>(size), nullptr);
    return section != nullptr;
  });
  if (!section) return false;
  *out = {section, 0, size, shared_arena::next_id()};
  return true;
}

bool share(uint64_t address, uint64_t size, Object* out) {
  size = round_up(size);
  if (!aligned_range(address, size)) return false;
  Object fresh;
  Exclusive guard;
  const uint64_t first = index_of(address), count = size / kPage;
  for (uint64_t i = 0; i < count; ++i)
    if (!(g_pages[first + i].load(std::memory_order_relaxed) & kUsed)) return false;
  bring(address, size);
  const auto it = std::prev(g_regions.upper_bound(address));
  const Region& r = it->second;
  if (r.backing == Backing::kShared && !r.read_only && address + size <= it->first + r.size) {
    *out = {duplicate(r.section), r.offset + (address - it->first), r.length, r.object};
    return true;
  }
  if (!create_object(size, &fresh)) return false;
  void* const staged = MapViewOfFile(fresh.section, FILE_MAP_WRITE, 0, 0, size);
  if (!staged) {
    CloseHandle(fresh.section);
    return false;
  }
  for (uint64_t i = 0; i < count; ++i) require(back_page(address + i * kPage));
  // From here on other threads' writes fault and wait for the lock (see copy_out).
  std::vector<uint8_t> pages(count);
  for (uint64_t i = 0; i < count; ++i) pages[i] = g_pages[first + i].load(std::memory_order_relaxed) & static_cast<uint8_t>(~kClean);
  const uint64_t end = address + size;
  for (auto at = it; at != g_regions.end() && at->first < end; ++at) {
    const uint64_t from = std::max(at->first, address), to = std::min(at->first + at->second.size, end);
    DWORD old;
    require(VirtualProtect(host(from), to - from, PAGE_READONLY, &old));
  }
  memcpy(staged, host(address), size);
  UnmapViewOfFile(staged);
  clear(address, size);
  take(address, size);
  map_view(address, {size, duplicate(fresh.section), 0, fresh.id, Backing::kShared, false, size});
  for (uint64_t i = 0; i < count; ++i) g_pages[first + i].store(pages[i], std::memory_order_release);
  restore_protection(address, size, Backing::kShared);
  *out = fresh;
  return true;
}

bool map_object(uint64_t address, uint64_t size, uint32_t prot, const Object& object, bool copy) {
  size = round_up(size);
  if (!aligned_range(address, size) || object.offset > object.length || size > object.length - object.offset)
    return false;
  const Backing backing = copy ? Backing::kCopy : Backing::kShared;
  Exclusive guard;
  clear(address, size);
  take(address, size);
  map_view(address, {size, duplicate(object.section), object.offset, object.id, backing, false, object.length});
  const uint8_t entry = static_cast<uint8_t>(kUsed | prot | (copy ? kClean : 0));
  DWORD old;
  require(when_promised([&] { return VirtualProtect(host(address), size, host_protection_of(entry, backing), &old) != 0; }));
  mark(address, size, entry);
  return true;
}

bool extent(uint64_t at, Extent* out) {
  at = std::max(round_down(at), kLo);
  if (at >= kHi) return false;
  Shared guard;
  auto it = g_regions.upper_bound(at);
  if (it != g_regions.begin() && std::prev(it)->first + std::prev(it)->second.size > at) --it;
  if (it == g_regions.end()) return false;
  auto page_at = [](uint64_t a) { return static_cast<uint8_t>(g_pages[index_of(a)].load() & ~(kLazy | kClean | kAway)); };
  const uint8_t page = page_at(std::max(at, it->first));
  // The pieces of one mapping are one.
  const auto one = [](const auto& a, const auto& b) {
    return a.second.section && a.second.object == b.second.object && a.first + a.second.size == b.first && a.second.offset + a.second.size == b.second.offset;
  };
  auto low = it, high = it;
  while (low != g_regions.begin() && one(*std::prev(low), *low)) --low;
  while (std::next(high) != g_regions.end() && one(*high, *std::next(high))) ++high;
  uint64_t start = std::max(at, round_down(it->first)), end = start;
  const uint64_t stop = round_up(high->first + high->second.size);
  while (start > low->first && page_at(start - kPage) == page) start -= kPage;
  while (end < stop && page_at(end) == page) end += kPage;
  *out = {start, end, low->second.offset + (start - low->first), page & 7u, it->second.backing == Backing::kShared};
  return true;
}

uint64_t mapped_bytes() {
  Shared guard;
  uint64_t bytes = 0;
  for (const auto& [start, r] : g_regions) bytes += r.size;
  return bytes;
}

bool shared_identity(uint64_t address, uint64_t* object, uint64_t* offset) {
  Shared guard;
  auto it = g_regions.upper_bound(address);
  if (it == g_regions.begin()) return false;
  --it;
  if (it->second.backing != Backing::kShared || address - it->first >= it->second.size) return false;
  *object = it->second.object;
  *offset = it->second.offset + (address - it->first);
  return true;
}

}  // namespace idw::guest_space
