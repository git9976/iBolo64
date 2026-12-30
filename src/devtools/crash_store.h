// SPDX-License-Identifier: GPL-3.0-or-later

// Persists structured crash reports as JSON next to the iOS root (<root>/../crashes/).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace idw::devtools::crash_store {

struct Report {
  int32_t pid = 0;
  std::string process_path;
  uint64_t pc = 0;
  uint64_t lr = 0;
  uint64_t fp = 0;
  std::vector<std::string> messages;
  std::vector<std::string> frames;
};

// Saves `report` under `<root>/../crashes/YYYYMMDD-HHMMSS-<pid>.json`. Safe to call on crash path.
void save(const Report& report);

}  // namespace idw::devtools::crash_store
