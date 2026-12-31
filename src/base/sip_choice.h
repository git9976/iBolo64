// SPDX-License-Identifier: GPL-3.0-or-later

// System Integrity Protection of a Mac, on by default. "off" in the file "sip" does what
// "csrutil disable" does, and unseals the system volume.
#pragma once
#include <string>

#include "base/beside_root.h"

namespace idw::sip_choice {

inline constexpr wchar_t kFile[] = L"sip";

inline bool off(const std::wstring& root) { return beside_root::read(root, kFile) == "off"; }
inline bool write(const std::wstring& root, bool off) { return beside_root::write(root, kFile, off ? "off" : ""); }

}  // namespace idw::sip_choice
