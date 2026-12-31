// SPDX-License-Identifier: GPL-3.0-or-later

// Texts copied in Windows can be pasted in iOS, or macOS, and the other way round, in the session's
// host. It gets what Windows has when its window comes to the front, not before.
#pragma once
#include <string>

struct HWND__;

namespace idw::clipboard_host {

// `window` is the one with the phone's screen.
bool start(HWND__* window);
// That window has come to the front.
void in_front();
// Puts a text on the clipboard of iOS alone.
bool give(const std::string& text);

}  // namespace idw::clipboard_host
