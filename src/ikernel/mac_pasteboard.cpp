// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/mac_pasteboard.h"

#include <windows.h>

#include "base/log.h"
#include "ikernel/mac_helper.h"
#include "ikernel/path.h"

namespace idw::ikernel::mac_pasteboard {
namespace {

constexpr wchar_t kText[] = L"\\text";
constexpr DWORD kMostFile = 16 << 20;
// Written over, not replaced: its owner and mode stay.
bool put(const std::wstring& path, const std::string& data) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD done = 0;
  const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &done, nullptr) && SetEndOfFile(file);
  CloseHandle(file);
  return ok;
}

}  // namespace

std::wstring folder() {
  path::Resolved r;
  return path::resolve(mac_helper::kFolder, true, &r) ? std::wstring{} : r.host;
}

bool read(pasteboard::Content* out) {
  *out = {};
  const std::wstring place = folder();
  if (place.empty()) return false;
  const HANDLE file = CreateFileW((place + kText).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
  LARGE_INTEGER size{};
  std::string all;
  DWORD done = 0;
  bool ok = GetFileSizeEx(file, &size) && size.QuadPart <= kMostFile;
  if (ok) {
    all.resize(static_cast<size_t>(size.QuadPart));
    ok = ReadFile(file, all.data(), static_cast<DWORD>(all.size()), &done, nullptr) && done == all.size();
  }
  CloseHandle(file);
  const size_t end = all.find('\n');
  if (!ok || end == std::string::npos) return false;
  out->identity = all.substr(0, end);
  out->text = all.substr(end + 1);
  return true;
}

std::string write(const std::string& text) {
  constexpr int kTries = 10;
  constexpr DWORD kBetween = 20;
  const std::wstring place = folder();
  if (text.empty() || text.size() >= kMostFile - 64 || place.empty()) return {};
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  const std::string identity = "windows-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(now.QuadPart);
  // Whole or not at all: the script may be reading.
  const std::wstring part = place + kText + L".new";
  if (put(part, identity + "\n" + text))
    for (int i = 0; i < kTries; ++i) {
      if (MoveFileExW(part.c_str(), (place + kText).c_str(), MOVEFILE_REPLACE_EXISTING)) return identity;
      Sleep(kBetween);
    }
  logf("ikernel: cannot put a text on the pasteboard (error %lu)", GetLastError());
  DeleteFileW(part.c_str());
  return {};
}

}  // namespace idw::ikernel::mac_pasteboard
