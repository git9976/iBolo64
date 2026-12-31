// SPDX-License-Identifier: GPL-3.0-or-later

// The PC's mouse in a Mac: a mouse (default), or a finger, like iDroid's touchscreen mode.
// In the file "pointer" beside the root.
#pragma once
#include <string>

#include "base/beside_root.h"

namespace idw::pointer_choice {

inline constexpr wchar_t kFile[] = L"pointer";

inline bool touch(const std::wstring& root) { return beside_root::read(root, kFile) == "touch"; }
inline bool write(const std::wstring& root, bool touch) { return beside_root::write(root, kFile, touch ? "touch" : ""); }

}  // namespace idw::pointer_choice
