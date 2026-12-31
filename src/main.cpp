// SPDX-License-Identifier: GPL-3.0-or-later

// Runs arm64 Mach-O programs with Windows processes as their kernel.
//
//   ikernel [OPTIONS] PROGRAM [ARGS...]
//
//   --root DIRECTORY       what the program sees as /
//   --no-window            do not show the phone's screen
//   --log                  print every system call
//   --log-of NAMES         print those of these programs (a,b,...)
//   --log-missing          print what iOS asks for and is not here
//   --messages-of NAMES    print what these programs tell iOS's log
//   --no-gpu               draw with the processor
//   --log-gpu              print what the graphics device does
//   --record DIRECTORY     once there is a file "go" in it: write there which code runs (for "ibolo64 order")
//
// A PROGRAM that starts with "/" is a path in the root, any other a path of the host.
#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

#include "base/graphics_choice.h"
#include "base/memory_choice.h"
#include "base/refresh_choice.h"
#include "base/serial_choice.h"
#include "ikernel/path.h"
#include "ikernel/session.h"
#include "wrappers/panel_window.h"
#include "xnu/identity.h"

namespace {

std::string to_utf8(const wchar_t* s) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  std::string out(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
  return out;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  using namespace idw;
  // How the session's host starts the others.
  if (argc == 6 && !wcscmp(argv[1], L"--guest")) ikernel::session::guest(argv + 2);
  ikernel::Process options;
  panel_window::Options screen;
  SetEnvironmentVariableW(idroid::identity::kRootVariable, nullptr);  // not that of whoever started this one
  const wchar_t* root = L"";
  int first = 1;
  for (; first < argc && argv[first][0] == L'-'; ++first) {
    if (!wcscmp(argv[first], L"--log")) options.log = true;
    else if (!wcscmp(argv[first], L"--log-of") && first + 1 < argc) snprintf(options.log_of, sizeof options.log_of, "%s", to_utf8(argv[++first]).c_str());
    else if (!wcscmp(argv[first], L"--messages-of") && first + 1 < argc) snprintf(options.messages_of, sizeof options.messages_of, "%s", to_utf8(argv[++first]).c_str());
    else if (!wcscmp(argv[first], L"--log-missing")) options.log_missing = true;
    else if (!wcscmp(argv[first], L"--no-gpu")) options.gpu = false;
    else if (!wcscmp(argv[first], L"--log-gpu")) options.gpu_log = true;
    else if (!wcscmp(argv[first], L"--record") && first + 1 < argc) swprintf(options.record, std::size(options.record), L"%ls", argv[++first]);
    else if (!wcscmp(argv[first], L"--root") && first + 1 < argc) root = argv[++first];
    else if (!wcscmp(argv[first], L"--no-window")) screen.window = false;
    else break;
  }
  if (first >= argc || argv[first][0] == L'-') {
    fprintf(stderr, "usage: ikernel [OPTIONS] PROGRAM [ARGS...]\n");
    return 2;
  }
  if (*root && !ikernel::path::set_root(root)) {
    fprintf(stderr, "ikernel: the root is not a directory\n");
    return 2;
  }
  if (*root) {
    SetEnvironmentVariableW(idroid::identity::kRootVariable, std::filesystem::absolute(root).c_str());
    screen.name = std::filesystem::absolute(root).parent_path().filename().wstring();
    options.memory = uint64_t{memory_choice::read(root)} << 30;
    options.refresh = refresh_choice::read(root);
    if (!graphics_choice::read(root)) options.gpu = false;
    snprintf(options.serial, sizeof options.serial, "%s", serial_choice::read(root).c_str());
  }
  std::vector<std::string> arguments;
  for (int i = first; i < argc; ++i) arguments.push_back(to_utf8(argv[i]));
  return ikernel::session::host(root, options, screen, arguments);
}
