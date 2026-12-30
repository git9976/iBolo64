// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight filesystem watcher for Density auto-install (`dev run --watch`) and Live Preview.
#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace idw::devtools {

class FileWatcher {
 public:
  explicit FileWatcher(std::filesystem::path target);

  // Computes a snapshot of file timestamps and sizes (handles both single files and directories).
  // Returns true if anything changed since the previous snapshot.
  bool poll_changed();
  // Updates baseline snapshot without reporting a change.
  void reset();
  const std::filesystem::path& target() const { return target_; }

 private:
  struct Entry {
    int64_t mtime = 0;
    uint64_t size = 0;
    bool operator==(const Entry& o) const { return mtime == o.mtime && size == o.size; }
  };
  std::map<std::wstring, Entry> snapshot() const;

  std::filesystem::path target_;
  std::map<std::wstring, Entry> last_;
};

}  // namespace idw::devtools
