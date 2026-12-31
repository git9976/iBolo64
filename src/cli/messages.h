// SPDX-License-Identifier: GPL-3.0-or-later

// What an app writes while somebody listens, and why programs have crashed. Nothing here makes an
// app write more than it does by itself, but for the one that listen() opens.
#pragma once
#include <string>
#include <vector>

#include "cli/session.h"

namespace idw::messages {

// These return exit codes. The command "crash", with its words.
int crash(const Places& places, const std::vector<std::wstring>& words);
// Opens an app and prints what it writes, until it ends.
int listen(const Places& places, const std::string& id);

}  // namespace idw::messages
