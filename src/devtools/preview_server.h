// SPDX-License-Identifier: GPL-3.0-or-later

// Loopback-only HTTP Live Preview studio for Density (`ibolo64 dev preview`).
// Streams live device frames, forwards touch/key input, tails logs & crashes, and triggers reload.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace idw::devtools::preview {

struct Config {
  std::filesystem::path root;
  std::filesystem::path log_file;
  std::filesystem::path watch_path;
  std::string bundle_id;
  uint16_t port = 7070;
  std::function<std::string()> status_json;
  std::function<std::string()> apps_json;
  std::function<std::string(const std::string& bundle_id)> on_launch;
  std::function<std::string(const std::string& bundle_id)> on_terminate;
  std::function<bool(std::string* message)> on_reload;
};

// Runs the Live Preview server on 127.0.0.1:config.port until `stop` becomes true.
int serve(const Config& config, std::atomic<bool>* stop, std::string* error);

}  // namespace idw::devtools::preview
