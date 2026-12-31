// SPDX-License-Identifier: GPL-3.0-or-later

// Windows cannot reach a Mac's pasteboard: the helper (mac_helper.h) passes its text through a
// file, an identity on the first line, then the text.
#pragma once
#include <string>

#include "ikernel/pasteboard.h"

namespace idw::ikernel::mac_pasteboard {

// As pasteboard::folder, read and write.
std::wstring folder();
bool read(pasteboard::Content* out);
std::string write(const std::string& text);

}  // namespace idw::ikernel::mac_pasteboard
