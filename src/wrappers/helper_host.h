// SPDX-License-Identifier: GPL-3.0-or-later

// The host's end of the line to our helper in iOS (src/guest/requests.m), which does what only a
// program in iOS can do: list and open apps.
#pragma once
#include <string>
#include <vector>

namespace idw::helper_host {

void start();
// Waits for the answer. False: `*out` says why not. For one thread at a time.
bool ask(const std::vector<std::string>& words, std::string* out);

}  // namespace idw::helper_host
