// SPDX-License-Identifier: GPL-3.0-or-later

// Density DevTools subcommands (`ibolo64 dev ...`).
#pragma once
#include <string>
#include <vector>

#include "cli/session.h"

namespace idw::devtools::cli {

int run(const Places& places, const std::vector<std::wstring>& args);

}  // namespace idw::devtools::cli
