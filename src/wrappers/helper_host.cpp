// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/helper_host.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "ikernel/channels.h"

namespace idw::helper_host {
namespace {

namespace channels = ikernel::channels;
using channels::Host;

uint32_t g_line;  // 0: the helper does not run
uint32_t g_seen;

void hang_up() {
  if (g_line) channels::line_close(g_line);
  g_line = 0;
}

// The newest connection is the one that counts.
void look() {
  for (const uint32_t id : channels::take_changed_lines(Host::kHelper)) {
    if (!channels::line_info(id).exists || id == g_line) continue;
    hang_up();
    g_line = id;
  }
  if (g_line && channels::line_info(g_line).closed) hang_up();
}

// Until `done` says so. False: it took too long.
template <typename F>
bool wait(ULONGLONG limit, F done) {
  constexpr int64_t kLook = 200'000'000;
  const ULONGLONG began = GetTickCount64();
  for (;;) {
    look();
    if (done()) return true;
    if (GetTickCount64() - began >= limit) return false;
    channels::wait_changed_lines(Host::kHelper, &g_seen, kLook);
  }
}

}  // namespace

void start() { channels::go_online(Host::kHelper); }

bool ask(const std::vector<std::string>& words, std::string* out) {
  constexpr ULONGLONG kUntilItRuns = 5000, kLongest = 30000;
  constexpr size_t kPiece = 1 << 20;
  if (!wait(kUntilItRuns, [] { return g_line != 0; })) return *out = "iOS is not ready for this yet", false;
  std::string request(4, '\0');
  for (const std::string& w : words) request += w + '\0';
  const uint32_t length = static_cast<uint32_t>(request.size() - 4);
  memcpy(request.data(), &length, sizeof length);
  channels::line_give(g_line, request.data(), request.size(), {});

  std::string answer;
  std::vector<uint8_t> piece;
  uint32_t size = 0;
  const auto whole = [&] {
    while (g_line && channels::line_take(g_line, kPiece, &piece, nullptr) && !piece.empty()) answer.append(piece.begin(), piece.end());
    if (answer.size() >= sizeof size) memcpy(&size, answer.data(), sizeof size);
    return !g_line || (size && answer.size() >= sizeof size + size);
  };
  const bool in_time = wait(kLongest, whole);
  if (!in_time) hang_up();
  if (!in_time || !g_line) return *out = "iOS does not answer", false;
  *out = answer.substr(sizeof size + 1);
  return answer[sizeof size] == '+';
}

}  // namespace idw::helper_host
