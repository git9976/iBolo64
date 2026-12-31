// SPDX-License-Identifier: GPL-3.0-or-later

// Which system runs, following iDroid's kernel/identity.h: fwprep writes a file beside the IOKit
// registry for a firmware that is not the phone's, and a system without one is an iPhone 14's
// with iOS 27.2.1. The session's host names the system's root in the environment, so that every
// process of it reads the same before anything else of it is set up.
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace idroid::identity {

// The environment variable of Windows that holds the root.
inline constexpr wchar_t kRootVariable[] = L"IKERNEL_SYSTEM";
// Set when SIP was turned off for this Mac (base/sip_choice.h), by the session's host.
inline constexpr wchar_t kSipVariable[] = L"IKERNEL_SIP_OFF";

struct Identity {
  char machine[32] = "iPhone14,7";  // hw.machine, hw.product
  char board[32] = "D27AP";         // hw.model, hw.target
  char target_type[32] = "D27";     // hw.targettype
  char hostname[32] = "iPhone";
  char os_build[32] = "24B156";     // kern.osversion
  char os_version[32] = "27.2.1";   // kern.osproductversion
  uint32_t panel_width = 1170, panel_height = 2532, panel_ppi = 460;
};

namespace detail {

inline void apply(Identity& id, const char* key, const char* value) {
  if (!*value) return;
  const auto text = [&](char (&to)[32]) { snprintf(to, sizeof to, "%s", value); };
  if (!strcmp(key, "machine")) text(id.machine);
  else if (!strcmp(key, "board")) text(id.board);
  else if (!strcmp(key, "target_type")) text(id.target_type);
  else if (!strcmp(key, "hostname")) text(id.hostname);
  else if (!strcmp(key, "os_build")) text(id.os_build);
  else if (!strcmp(key, "os_version")) text(id.os_version);
  else if (!strcmp(key, "panel_width")) id.panel_width = strtoul(value, nullptr, 10);
  else if (!strcmp(key, "panel_height")) id.panel_height = strtoul(value, nullptr, 10);
  else if (!strcmp(key, "panel_ppi")) id.panel_ppi = strtoul(value, nullptr, 10);
}

inline Identity load() {
  Identity id;
  wchar_t root[4096];
  const DWORD length = GetEnvironmentVariableW(kRootVariable, root, 4096);
  if (!length || length >= 4096) return id;
  std::wstring directory(root, length);
  while (!directory.empty() && (directory.back() == L'\\' || directory.back() == L'/')) directory.pop_back();
  if (FILE* f = _wfopen((directory + L"\\System\\Library\\Caches\\idroid\\identity").c_str(), L"rb")) {
    char line[256];
    while (fgets(line, sizeof line, f)) {
      for (size_t n = strlen(line); n && static_cast<unsigned char>(line[n - 1]) <= ' '; --n) line[n - 1] = 0;
      if (char* equals = strchr(line, '=')) {
        *equals = 0;
        apply(id, line, equals + 1);
      }
    }
    fclose(f);
  }
  // The size of the screen that was chosen for a Mac, "WxH@PPI" beside the root.
  const size_t cut = directory.find_last_of(L"\\/");
  if (!strncmp(id.machine, "Mac", 3) && cut != std::wstring::npos) {
    if (FILE* f = _wfopen((directory.substr(0, cut + 1) + L"mac-panel").c_str(), L"rb")) {
      unsigned width = 0, height = 0, ppi = 0;
      const int read = fscanf(f, "%ux%u@%u", &width, &height, &ppi);
      fclose(f);
      if (read >= 2 && width >= 320 && height >= 320 && width <= 8192 && height <= 8192) {
        id.panel_width = width;
        id.panel_height = height;
        if (read == 3 && ppi >= 120 && ppi <= 1000) id.panel_ppi = ppi;
      }
    }
  }
  const Identity phone;
  if (!id.panel_width || !id.panel_height || !id.panel_ppi)
    id.panel_width = phone.panel_width, id.panel_height = phone.panel_height, id.panel_ppi = phone.panel_ppi;
  return id;
}

}  // namespace detail

inline const Identity& get() {
  static const Identity kIdentity = detail::load();
  return kIdentity;
}

inline bool phone() { return !strncmp(get().machine, "iPhone", 6); }
inline bool ios() { return phone() || !strncmp(get().machine, "iPad", 4); }
inline bool mac() { return !strncmp(get().machine, "Mac", 3); }
// Read once: a change of the setting holds from the next start on.
inline bool sip_off() {
  static const bool off = GetEnvironmentVariableW(kSipVariable, nullptr, 0) != 0;
  return off;
}
inline bool tv() { return false; }
inline bool homeview() { return false; }

// As in iDroid: what the registry's trees of other devices say for themselves stays.
inline unsigned display_scale() { return 3; }

}  // namespace idroid::identity
