// SPDX-License-Identifier: GPL-3.0-or-later

// A script in the Mac user's session: it shares the clipboard's text and fits the screen to the
// PC's window, through files in one folder. Inspired by iDroid's helper (guest/panel/mac-input.c).
#pragma once
#include <string>

namespace idw::ikernel::mac_helper {

// The folder, as the Mac and as Windows below the root name it.
inline constexpr char kFolder[] = "/Library/iBolo64/Shared";
inline constexpr wchar_t kHostFolder[] = L"\\Library\\iBolo64\\Shared";

// Puts the script in the Mac and has its launchd start it. Before the Mac starts.
void install(const std::wstring& root);

}  // namespace idw::ikernel::mac_helper
