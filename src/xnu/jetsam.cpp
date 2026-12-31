// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which daemons and extensions may go, and how soon again, follows iDroid's kernel/proc.cpp
// (GPL-3.0-or-later). Applications go as on a phone, by the priorities runningboardd gives.

#include "jetsam.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "identity.h"
#include "log.h"
#include "proc.h"

namespace idroid::jetsam {
namespace {

// Percent of memory available. Windows makes its page file grow when little is left to commit:
// this acts well before that.
constexpr int kCrowded = 35;   // extensions beyond kExtensions go
constexpr int kOnDemand = 22;  // all extensions that iOS starts again when it needs them, applications out of sight
constexpr int kSevere = 14;    // other extensions, WebKit's helpers and idle daemons
constexpr int kCritical = 8;   // daemons at work
constexpr int kExtensions = 16;
// JETSAM_PRIORITY_* as this iOS gives them: 0 suspended, 40 in the background, 100 on the screen.
constexpr int32_t kBackground = 40;
constexpr uint64_t kLeftMs = 10000;  // an application that has just left the screen may be saving its work

bool has(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

bool core(std::string_view path) {
  static constexpr std::string_view kNames[] = {
      "launchd", "SpringBoard", "backboardd", "runningboardd", "configd", "logd", "tccd", "securityd", "notifyd",
      "distnoted", "fseventsd", "containermanagerd", "containermanagerd_system", "cfprefsd", "lsd", "trustd", "timed",
      "powerd", "powerexceptionsd", "UserEventAgent", "mDNSResponder", "audiomxd", "iconservicesagent", "pkd",
      "fontservicesd", "keybagd", "usermanagerd", "MobileFileIntegrity", "apfs_iosd", "syslogd", "bluetoothd", "wifid",
      "WirelessRadioManagerd", "PerfPowerServices", "seld", "aonsensed", "coreauthd", "amfid", "xpcproxy",
      "cameracaptured", "chronod",
      // A Mac's: its screen and the session of its user end with them.
      "WindowServer", "loginwindow", "Dock", "Finder", "hidd", "logind", "coreservicesd", "opendirectoryd", "authd",
      "secinitd", "syspolicyd", "diskarbitrationd", "launchservicesd", "coreaudiod",
  };
  const std::string_view name = path.substr(path.rfind('/') + 1);
  return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames);
}

bool on_demand(std::string_view path) {
  const size_t end = path.find(".appex/");
  if (end == std::string_view::npos || has(path, "/PhotosPosterProvider.appex/")) return false;
  const std::string_view name = path.substr(0, end).substr(path.rfind('/', end) + 1);
  return has(name, "Widget") || has(name, "Poster") || has(name, "Wallpaper") || has(name, "Complication");
}

bool application(std::string_view path) {
  return (path.starts_with("/private/var/containers/Bundle/Application/") || path.starts_with("/Applications/")) && has(path, ".app/") &&
         !has(path, ".appex/") && !has(path, ".xpc/");
}

// The lowest goes first; -1: not at this level.
int tier(const proc::Work& p, int level, uint64_t now) {
  if (p.priority > kBackground) return -1;
  // A Mac swaps and ends next to nothing: its wallpaper never, more than widgets only when the PC is all but full.
  if (identity::mac() && (has(p.path, "Wallpaper") || has(p.path, "wallpaper") || (level >= kCritical && !on_demand(p.path))))
    return -1;
  if (on_demand(p.path)) return 0;
  if (application(p.path)) return level < kOnDemand && p.priority >= 0 && now - p.priority_at >= kLeftMs ? 1 : -1;
  if (level >= kSevere) return -1;
  if (has(p.path, ".appex/")) return 2;
  const bool system = p.path.starts_with("/usr/libexec/") || p.path.starts_with("/System/Library/");
  if (!system || has(p.path, ".app/") || core(p.path)) return -1;
  if (!p.busy) return 2;
  return level < kCritical ? 3 : -1;
}

// One that iOS starts again at once is in use: the wait before it goes again doubles.
class History {
 public:
  bool may_go(const std::string& path, uint64_t now, bool severe) const {
    const auto it = entries_.find(path);
    return it == entries_.end() || now - it->second.at >= (severe ? kWaitMs : wait(it->second));
  }
  void gone(const std::string& path, uint64_t now) {
    const auto [it, fresh] = entries_.try_emplace(path, Entry{now, 0});
    if (fresh) return;
    Entry& e = it->second;
    const uint64_t since = now - e.at;
    if (since >= 2 * wait(e)) e.again = 0;
    else if (since >= wait(e)) e.again = std::min(e.again + 1, 5);
    e.at = now;
  }

 private:
  static constexpr uint64_t kWaitMs = 20000;
  struct Entry {
    uint64_t at;
    int again;
  };
  static uint64_t wait(const Entry& e) { return kWaitMs << e.again; }
  std::unordered_map<std::string, Entry> entries_;
};

}  // namespace

void look() {
  static History history;
  const int level = proc::memory_pressure().level;
  if (level >= kCrowded) return;
  std::vector<proc::Work> running = proc::work();
  // Of applications the one longest out of sight goes first, one at a time: that may do.
  std::stable_sort(running.begin(), running.end(), [](const auto& a, const auto& b) { return a.priority_at < b.priority_at; });
  size_t budget = level < kSevere ? 16 : 8;
  if (level >= kOnDemand) {
    const auto count = std::count_if(running.begin(), running.end(), [](const proc::Work& p) { return on_demand(p.path); });
    budget = static_cast<size_t>(std::clamp<int64_t>(count - kExtensions, 0, 8));
  }
  const uint64_t now = GetTickCount64();
  for (int t = 0; t <= 3; ++t)
    for (const proc::Work& p : running) {
      if (!budget) return;
      if (tier(p, level, now) != t || !history.may_go(p.path, now, level < kSevere)) continue;
      if (!proc::end_for_memory(p.pid, t == 1 || t == 3)) continue;
      budget = t == 1 ? 0 : budget - 1;
      history.gone(p.path, now);
      logf("ikernel: memory is short (%d%% left): process %d ends: %s", level, p.pid, p.path.c_str());
    }
}

}  // namespace idroid::jetsam
