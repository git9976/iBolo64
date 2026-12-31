// SPDX-License-Identifier: GPL-3.0-or-later

// Full screen at the start of a Mac: "on" in the file "mac-full-screen" beside the root.
// F11 toggles it while the Mac runs.
#pragma once
#include <string>

#include "base/beside_root.h"

namespace idw::full_screen_choice {

inline constexpr wchar_t kFile[] = L"mac-full-screen";

inline bool on(const std::wstring& root) { return beside_root::read(root, kFile) == "on"; }
inline bool write(const std::wstring& root, bool on) { return beside_root::write(root, kFile, on ? "on" : ""); }

}  // namespace idw::full_screen_choice
