// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <windows.h>

#include <string>

#include "cli/session.h"

namespace idw::cli {

// UTF-8 in files and pipes; a console shows every letter whatever its code page.
inline void write(DWORD where, const std::string& text) {
  const HANDLE to = GetStdHandle(where);
  DWORD mode, done;
  if (GetConsoleMode(to, &mode)) {
    const std::wstring wide = to_wide(text);
    WriteConsoleW(to, wide.data(), static_cast<DWORD>(wide.size()), &done, nullptr);
  } else {
    WriteFile(to, text.data(), static_cast<DWORD>(text.size()), &done, nullptr);
  }
}
inline void say(const std::string& text) { write(STD_OUTPUT_HANDLE, text + "\n"); }
inline int fail(const std::string& text, int code = 1) {
  write(STD_ERROR_HANDLE, "ibolo64: " + text + "\n");
  return code;
}

}  // namespace idw::cli
