// SPDX-License-Identifier: GPL-3.0-or-later

// Disk images (.dmg) on a Mac. Follows iDroid's kernel/diskimage.cpp: fwprep unpacks the image
// into /Volumes, shown as a read-only volume.
#pragma once
#include <string>
#include <vector>

#include "ikernel/path.h"

namespace idw::ikernel::disk_images {

// The program that is starting: DiskImageMounter's opening of an image attaches it.
void program_is(const std::string& guest);

// Before `r` is opened for reading. Attaches the image and becomes what tells macOS of the
// volume and opens it; does not return then.
void opening(const path::Resolved& r);

// A Mac's hdiutil attach and detach, which have no driver to talk to: done here, and the program
// becomes a shell that says what hdiutil says. Returns for every other program.
void run_tool(const std::string& program, const std::vector<std::string>& arguments);

// Whether this is the program that announces a volume. Posting that is root's.
bool announces(const std::string& program, const std::vector<std::string>& arguments);

// unmount(2) of an attached image: 0 or a Darwin errno.
int detach(const std::string& guest);

// At the system's start: removes what an earlier one left attached.
void boot(const std::wstring& root);

}  // namespace idw::ikernel::disk_images
