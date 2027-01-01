// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm/sparse_table.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>

#include "base/log.h"
#include "base/promised.h"

namespace idw::sparse_table {
namespace {

constexpr uint64_t kStep = 0x4000;

struct Table {
  std::atomic<uint64_t> start, end;
};
// Without constructors: tables are made while other files' variables are still being set up.
constinit Table g_tables[4]{};
constinit std::atomic<int> g_count{0};

// First touch of a part. Takes no lock, as whoever touches it may hold any.
LONG CALLBACK on_fault(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD& e = *info->ExceptionRecord;
  if (e.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
  const uint64_t address = e.ExceptionInformation[1];
  for (const Table& t : g_tables) {
    const uint64_t start = t.start.load(std::memory_order_acquire), end = t.end.load(std::memory_order_acquire);
    if (address < start || address >= end) continue;
    const DWORD error = GetLastError();
    const uint64_t from = address & ~(kStep - 1), to = std::min(from + kStep, end);
    // Two threads may do this at once: what is there already stays as it is.
    if (!when_promised([&] { return VirtualAlloc(reinterpret_cast<void*>(from), to - from, MEM_COMMIT, PAGE_READWRITE) != nullptr; })) {
      logf("ikernel: out of memory (error %lu)", GetLastError());
      __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    SetLastError(error);
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void* create(size_t size) {
  static const bool listening = AddVectoredExceptionHandler(1, on_fault) != nullptr;
  if (!listening) return nullptr;
  const int slot = g_count.fetch_add(1);
  if (slot >= static_cast<int>(std::size(g_tables))) return nullptr;
  void* const table = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_READWRITE);
  if (!table) return nullptr;
  const auto start = reinterpret_cast<uint64_t>(table);
  g_tables[slot].start.store(start, std::memory_order_release);
  g_tables[slot].end.store(start + size, std::memory_order_release);
  return table;
}

bool clear(void* table, size_t size) { return VirtualFree(table, size, MEM_DECOMMIT) != 0; }

}  // namespace idw::sparse_table