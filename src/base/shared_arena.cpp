// SPDX-License-Identifier: GPL-3.0-or-later

#include "base/shared_arena.h"

#include "base/promised.h"

namespace idw::shared_arena {
namespace {

constexpr uint64_t kBase = 0x2800000000ull;  // above the guest's range and xnu/shm
constexpr size_t kHeaderSize = 64;
constexpr DWORD kOwnerCheckMs = 100;

struct Header {
  std::atomic<uint64_t> next_id;
};
Header* g_header;

bool process_alive(uint32_t pid) {
  const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!process) return GetLastError() != ERROR_INVALID_PARAMETER;  // cannot tell: assume it runs
  const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return alive;
}

}  // namespace

bool init(HANDLE* section) {
  const bool fresh = !*section;
  constexpr size_t whole = kSize + kHeaderSize;
  if (fresh) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    *section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, whole, nullptr);
    if (!*section) return false;
  }
  if (!when_promised([&] {
        g_header = static_cast<Header*>(
            MapViewOfFileEx(*section, FILE_MAP_ALL_ACCESS, 0, 0, whole, reinterpret_cast<void*>(kBase)));
        return g_header != nullptr;
      }))
    return false;
  if (fresh) g_header->next_id = 1;
  return true;
}

void* memory() { return reinterpret_cast<char*>(g_header) + kHeaderSize; }

uint64_t next_id() { return g_header->next_id.fetch_add(1); }

void Lock::lock() {
  const uint32_t self = GetCurrentProcessId();
  ULONGLONG since = 0;
  for (unsigned spins = 0;; ++spins) {
    uint32_t holder = 0;
    if (owner_.compare_exchange_weak(holder, self, std::memory_order_acquire)) return;
    if (spins < 200) {
      YieldProcessor();
      continue;
    }
    Sleep(spins < 1000 ? 0 : 1);
    if (!holder || holder == self) continue;
    const ULONGLONG now = GetTickCount64();
    if (!since) since = now;
    if (now - since < kOwnerCheckMs) continue;
    since = now;
    if (!process_alive(holder) && owner_.compare_exchange_strong(holder, self, std::memory_order_acquire)) return;
  }
}

void Lock::unlock() { owner_.store(0, std::memory_order_release); }

}  // namespace idw::shared_arena
