// SPDX-License-Identifier: GPL-3.0-or-later

#include "shm.h"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstring>

#include "base/promised.h"
#include "ikernel/futex.h"
#include "log.h"

namespace idroid::shm {
namespace {

namespace futex = idw::ikernel::futex;

constexpr uint64_t kBase = 0x2000000000ull;  // above the guest's range
constexpr uint64_t kSize = 2ull << 30;       // address space; every process pays 1/512 of it in page tables
constexpr uint64_t kStep = 1 << 20;          // memory is added in steps of this
constexpr size_t kHeader = 16;
constexpr unsigned kMinShift = 6;     // 64 bytes with the header
constexpr unsigned kClasses = 4 * 28;  // four sizes to each doubling
constexpr DWORD kOwnerCheckMs = 200;
constexpr unsigned kMaxRoots = 32;

struct Block {
  uint32_t size_class;
  uint32_t used;
  Block* next;  // while free
};
static_assert(sizeof(Block) == kHeader);

struct FreeList {
  Lock lock;
  Block* head;
};
struct Arena {
  Lock grow;
  uint64_t top, backed;  // offsets: the end of what is handed out, and of the memory there
  FreeList free[kClasses];
  void* roots[kMaxRoots];
};
Arena* const g_arena = reinterpret_cast<Arena*>(kBase);
bool g_attached;       // another process made the memory
unsigned g_roots = 0;  // asked for so far

size_t class_size(unsigned c) {
  const size_t base = size_t{1} << (kMinShift + c / 4);
  return base + base / 4 * (c % 4);
}
unsigned class_of(size_t size) {
  if (size <= size_t{1} << kMinShift) return 0;
  const unsigned shift = std::bit_width(size - 1) - 1;
  const size_t base = size_t{1} << shift;
  return (shift - kMinShift) * 4 + static_cast<unsigned>((size - base + base / 4 - 1) / (base / 4));
}

[[noreturn]] void out_of_memory(size_t size) {
  logf("ikernel: shared kernel memory is exhausted (%zu bytes wanted, error %lu)", size, GetLastError());
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

void back(uint64_t from, uint64_t to) {
  if (!idw::when_promised([&] { return VirtualAlloc(reinterpret_cast<void*>(kBase + from), to - from, MEM_COMMIT, PAGE_READWRITE) != nullptr; }))
    out_of_memory(to - from);
}

bool thread_alive(uint32_t id) {
  const HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, id);
  if (!thread) return GetLastError() != ERROR_INVALID_PARAMETER;  // cannot tell: assume it runs
  const bool alive = WaitForSingleObject(thread, 0) == WAIT_TIMEOUT;
  CloseHandle(thread);
  return alive;
}

void* take(size_t size, bool clear) {
  const unsigned c = class_of(size + kHeader);
  if (c >= kClasses) out_of_memory(size);
  const size_t whole = class_size(c);
  Block* block;
  {
    Hold hold(g_arena->free[c].lock);
    block = g_arena->free[c].head;
    if (block) g_arena->free[c].head = block->next;
  }
  if (block) {
    if (clear) memset(block + 1, 0, size);
  } else {
    Hold hold(g_arena->grow);
    const uint64_t at = g_arena->top, end = at + whole;
    if (end > kSize) out_of_memory(size);
    if (end > g_arena->backed) {
      const uint64_t to = std::min((end + kStep - 1) & ~(kStep - 1), kSize);
      back(g_arena->backed, to);
      g_arena->backed = to;
    }
    g_arena->top = end;
    block = reinterpret_cast<Block*>(kBase + at);
    block->size_class = c;
  }
  block->used = 1;
  block->next = nullptr;
  return block + 1;
}

}  // namespace

bool init(void** section) {
  g_attached = *section != nullptr;
  if (!g_attached) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    *section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE | SEC_RESERVE,
                                  static_cast<DWORD>(kSize >> 32), static_cast<DWORD>(kSize), nullptr);
    if (!*section) return false;
  }
  void* view = nullptr;
  idw::when_promised([&] {
    view = MapViewOfFileEx(*section, FILE_MAP_ALL_ACCESS, 0, 0, kSize, g_arena);
    return view != nullptr;
  });
  if (view != g_arena) return false;
  if (g_attached) return true;
  if (!VirtualAlloc(view, kStep, MEM_COMMIT, PAGE_READWRITE)) return false;
  g_arena->top = (sizeof(Arena) + 63) & ~uint64_t{63};
  g_arena->backed = kStep;
  return true;
}

bool next_root(void** p, size_t size, bool reserved) {
  if (g_roots == kMaxRoots) out_of_memory(size);
  void*& root = g_arena->roots[g_roots++];
  if (!g_attached) root = reserved ? reserve(size) : alloc(size);
  *p = root;
  return !g_attached;
}

void* alloc(size_t size) { return take(size, true); }
void* alloc_raw(size_t size) { return take(size, false); }

void free(void* p) {
  if (!p) return;
  Block* block = static_cast<Block*>(p) - 1;
  if (!block->used || block->size_class >= kClasses) {
    logf("ikernel: bad free of shared kernel memory %p", p);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
  }
  block->used = 0;
  FreeList& list = g_arena->free[block->size_class];
  Hold hold(list.lock);
  block->next = list.head;
  list.head = block;
}

void* reserve(size_t size) {
  size = (size + kStep - 1) & ~(kStep - 1);
  Hold hold(g_arena->grow);
  // Tables come first, right after the memory in use so far: what is left of its last step
  // is given up.
  const uint64_t at = g_arena->backed;
  if (at + size > kSize) out_of_memory(size);
  g_arena->top = g_arena->backed = at + size;
  return reinterpret_cast<void*>(kBase + at);
}

void commit(void* p, size_t size) {
  const uint64_t at = reinterpret_cast<uint64_t>(p) - kBase;
  back(at, at + size);
}

void Lock::lock() {
  const uint32_t self = GetCurrentThreadId();  // a multiple of 4
  for (unsigned spins = 0; spins < 200; ++spins) {
    uint32_t seen = 0;
    if (s_.compare_exchange_weak(seen, self, std::memory_order_acquire)) return;
    YieldProcessor();
  }
  for (;;) {
    uint32_t seen = s_.load();
    if (!seen) {
      // Others may sleep still: whoever has slept keeps the mark.
      if (s_.compare_exchange_weak(seen, self | 1, std::memory_order_acquire)) return;
      continue;
    }
    if (!(seen & 1)) {
      if (!s_.compare_exchange_weak(seen, seen | 1)) continue;
      seen |= 1;
    }
    if (wait(&s_, seen, int64_t{kOwnerCheckMs} * 1000000)) continue;
    if (s_.load() == seen && !thread_alive(seen & ~1u) &&
        s_.compare_exchange_strong(seen, self | 1, std::memory_order_acquire))
      return;
  }
}

bool Lock::try_lock() {
  uint32_t seen = 0;
  return s_.compare_exchange_strong(seen, GetCurrentThreadId(), std::memory_order_acquire);
}

void Lock::unlock() {
  if (s_.exchange(0, std::memory_order_release) & 1) futex_wake_one(&s_);
}

void futex_wake_one(std::atomic<uint32_t>* word) { futex::wake_word(word, 1); }
void futex_wake_all(std::atomic<uint32_t>* word) { futex::wake_word(word, UINT32_MAX); }

bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t timeout_ns, bool* interrupted) {
  const futex::Result r = futex::wait_word(word, expect, timeout_ns, interrupted != nullptr);
  if (interrupted) *interrupted = r == futex::Result::kInterrupted;
  if (r == futex::Result::kNoSlot) Sleep(1);
  return r != futex::Result::kTimeout;
}

}  // namespace idroid::shm
