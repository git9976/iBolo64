// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/app_output.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

#include "vm/guest_space.h"
#include "xnu/shm.h"

namespace idw::ikernel::app_output {
namespace {

namespace shm = idroid::shm;

constexpr uint64_t kSoon = 30000;  // ms

struct Expected {
  shm::Lock lock;
  std::atomic<uint64_t> until;  // 0: none
  char program[1024], pipe[256];
};
Expected* g_expected;
std::atomic<HANDLE> g_pipe{INVALID_HANDLE_VALUE};

// /var is a link into /private.
std::string plain(const std::string& path) {
  constexpr char kPrivate[] = "/private/var/";
  return path.starts_with(kPrivate) ? path.substr(sizeof "/private" - 1) : path;
}

}  // namespace

void init() { shm::root(g_expected); }

void expect(const std::string& program, const std::string& pipe) {
  shm::Hold hold(g_expected->lock);
  snprintf(g_expected->program, sizeof g_expected->program, "%s", plain(program).c_str());
  snprintf(g_expected->pipe, sizeof g_expected->pipe, "%s", pipe.c_str());
  g_expected->until = GetTickCount64() + kSoon;
}
void forget() { g_expected->until = 0; }

bool begin(const std::string& program) {
  if (!g_expected->until.load()) return false;
  std::string name;
  {
    shm::Hold hold(g_expected->lock);
    if (GetTickCount64() > g_expected->until.load()) g_expected->until = 0;
    if (!g_expected->until.load() || plain(program) != g_expected->program) return false;
    g_expected->until = 0;
    name = g_expected->pipe;
  }
  const HANDLE pipe = CreateFileA(name.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) return false;
  // The app does not wait for a reader that is slow; what there is no room for is lost.
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  g_pipe = pipe;
  return true;
}

bool listened() { return g_pipe.load() != INVALID_HANDLE_VALUE; }

void write(uint64_t fd, uint64_t text, uint64_t size) {
  constexpr uint64_t kMost = 256 * 1024;
  if (!listened() || (fd != 1 && fd != 2) || !size) return;
  std::vector<char> copy(std::min(size, kMost));
  DWORD done;
  if (!guest_space::copy_in(copy.data(), text, copy.size())) return;
  if (WriteFile(g_pipe.load(), copy.data(), static_cast<DWORD>(copy.size()), &done, nullptr)) return;
  // Nobody listens any more. Not closed: another thread may be writing.
  g_pipe = INVALID_HANDLE_VALUE;
}

}  // namespace idw::ikernel::app_output
