// SPDX-License-Identifier: GPL-3.0-or-later

// iOS's general pasteboard, where its daemon pasted keeps it: a folder with a list of what there is
// (a keyed archive of a PBItemCollection) and a file for each kind of data. For the session's host.
// A Mac's pasteboard is reached through mac_pasteboard.h, by the same functions.
#pragma once
#include <string>

namespace idw::ikernel::pasteboard {

// The host path of the folder with all pasteboards.
std::wstring folder();

struct Content {
  std::string identity;  // another one with each copy; empty: there is nothing
  std::string text;      // empty: none
};
// False when the list cannot be read, or names a file that is not there: it may be being written.
bool read(Content* out);

// Puts a text there as if it had been copied, and tells iOS. The identity it got; empty: it failed.
std::string write(const std::string& text);

}  // namespace idw::ikernel::pasteboard
