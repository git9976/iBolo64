// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/block_recorder.h"

#include <windows.h>

#include <string>

#include <dynarmic/interface/A64/shared_code.h>

#include "vm/guest_space.h"
#include "wrappers/guest_cpu.h"

namespace idw::block_recorder {
namespace {

constexpr uint32_t kRoom = 1 << 20;

std::wstring* g_directory;
uint64_t g_guest_code;
uint64_t* g_blocks;
std::atomic<uint32_t> g_count;
std::atomic<bool> g_began;

void add(uint64_t location) {
  const uint32_t at = g_count.fetch_add(1);
  if (at < kRoom) g_blocks[at] = location;
}

}  // namespace

void prepare(const wchar_t* directory, uint64_t guest_code, const std::atomic<uint32_t>* wanted) {
  g_directory = new std::wstring(directory);
  g_guest_code = guest_code;
  g_wanted = wanted;
}

void begin() {
  if (g_began.exchange(true)) return;
  const std::wstring path = *g_directory + L"\\" + std::to_wstring(GetCurrentProcessId()) + L".blocks";
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  const HANDLE section = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, (kRoom + 1) * sizeof(uint64_t), nullptr);
  auto* const view = section ? static_cast<uint64_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0)) : nullptr;
  if (section) CloseHandle(section);
  CloseHandle(file);
  if (!view) return;
  view[0] = g_guest_code;
  g_blocks = view + 1;
  Dynarmic::A64::CodeSharing::own_block = add;
  GuestCpu::invalidate_all(guest_space::kLo, guest_space::g_hi - guest_space::kLo);
}

}  // namespace idw::block_recorder
