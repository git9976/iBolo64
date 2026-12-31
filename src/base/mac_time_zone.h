// SPDX-License-Identifier: GPL-3.0-or-later

// A Mac keeps the time zone of Windows: its /etc/localtime, a link to the zone's file, is
// pointed there at every start.
#pragma once
#include <windows.h>

#include <filesystem>
#include <string>

#include "base/log.h"

namespace idw::mac_time_zone {

// The name Unicode's tables give the zone of Windows, "Europe/Paris" for one. Empty if unknown.
inline std::string of_windows() {
  DYNAMIC_TIME_ZONE_INFORMATION zone{};
  if (GetDynamicTimeZoneInformation(&zone) == TIME_ZONE_ID_INVALID) return {};
  char country[16] = "001";
  GetLocaleInfoA(LOCALE_USER_DEFAULT, LOCALE_SISO3166CTRYNAME, country, sizeof country);
  // Windows' own ICU.
  using Find = int32_t (*)(const wchar_t*, int32_t, const char*, wchar_t*, int32_t, int*);
  const HMODULE icu = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  const auto find = icu ? reinterpret_cast<Find>(reinterpret_cast<void*>(GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID")))
                        : nullptr;
  wchar_t name[128];
  int status = 0;
  const int32_t length = find ? find(zone.TimeZoneKeyName, -1, country, name, 128, &status) : 0;
  if (length <= 0 || status > 0) return {};
  return {name, name + length};  // ASCII
}

inline void apply(const std::wstring& root) {
  const std::string name = of_windows();
  std::error_code error;
  if (name.empty() || !std::filesystem::is_regular_file(std::filesystem::path(root) / L"usr/share/zoneinfo.default" / name, error))
    return;
  // ikernel's links are files with this in them; writing over one keeps what marks it as such.
  const std::string link = "!idw-link\n/var/db/timezone/zoneinfo/" + name;
  const HANDLE file = CreateFileW((root + L"\\private\\etc\\localtime").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  char now[256] = {};
  DWORD size = 0, written = 0;
  const bool is_link = ReadFile(file, now, sizeof now, &size, nullptr) && std::string(now, size).starts_with("!idw-link\n");
  if (is_link && std::string(now, size) != link) {
    SetFilePointer(file, 0, nullptr, FILE_BEGIN);
    if (!WriteFile(file, link.data(), static_cast<DWORD>(link.size()), &written, nullptr) || !SetEndOfFile(file))
      logf("ikernel: cannot set the time zone (error %lu)", GetLastError());
  }
  CloseHandle(file);
}

}  // namespace idw::mac_time_zone
