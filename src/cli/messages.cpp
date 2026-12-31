// SPDX-License-Identifier: GPL-3.0-or-later

#include "cli/messages.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <utility>

#include "cli/apps.h"
#include "cli/print.h"

namespace idw::messages {
namespace {

using cli::fail;
using cli::say;
using cli::write;

// The name of the process that an identifier stands for. A word without a dot is that name itself.
bool process_of(const Places& places, const std::string& word, std::string* process, std::string* wrong) {
  if (word.find('.') == std::string::npos) return *process = word, true;
  Session session(places.root);
  if (!session.runs()) return *wrong = "iOS is not running; give the name of the program instead of " + word, false;
  apps::App app;
  if (!apps::find(session, word, &app, wrong)) return false;
  *process = app.process();
  return true;
}

struct Crash {
  std::string who;  // "[12 Program] ", as all lines of a process begin
  std::string text;
};
// Out of what ikernel writes: how the process ended, and with that beginning again, its stack.
std::vector<Crash> crashes(const std::filesystem::path& file, const std::string& process, uint64_t from = 0) {
  constexpr char kOurs[] = "ikernel: ", kMore[] = "ikernel:   ";
  constexpr size_t kLongestName = 24;  // in such a beginning
  std::vector<Crash> out;
  std::ifstream in(file, std::ios::binary);
  in.seekg(static_cast<std::streamoff>(from));
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t space = line.find(' '), end = line.find("] ");
    if (line.empty() || line[0] != '[' || end == std::string::npos || space > end) continue;
    const std::string who = line.substr(0, end + 2), name = line.substr(space + 1, end - space - 1), what = line.substr(end + 2);
    if (!process.empty() && _stricmp(name.c_str(), process.substr(0, kLongestName).c_str())) continue;
    if (what.starts_with(kMore)) {
      for (auto crash = out.rbegin(); crash != out.rend(); ++crash)
        if (crash->who == who) {
          crash->text += "  " + what.substr(sizeof kMore - 1) + "\n";
          break;
        }
      continue;
    }
    if (!what.starts_with(kOurs)) continue;
    int signal = 0;
    const size_t ends = what.find(" ends by signal ");
    if (ends != std::string::npos) signal = atoi(what.c_str() + ends + sizeof " ends by signal " - 1);
    const bool crashed = (signal >= 3 && signal <= 12 && signal != 9) || what.starts_with("ikernel: guest stopped: ") ||
                         what.find(" aborts, reason ") != std::string::npos || what.find(" ends itself, reason ") != std::string::npos;
    if (crashed) out.push_back({who, name + who.substr(0, space) + "]: " + what.substr(sizeof kOurs - 1) + "\n"});
  }
  return out;
}

struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  ~Handle() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
  }
};

}  // namespace

int crash(const Places& places, const std::vector<std::wstring>& words) {
  std::string process, wrong;
  if (words.size() > 2) return fail("crash: [ID]", 2);
  if (words.size() == 2 && !process_of(places, to_utf8(words[1]), &process, &wrong)) return fail(wrong);
  const std::vector<Crash> all = crashes(places.log, process);
  if (all.empty()) say("no crashes since iOS was started");
  for (const Crash& c : all) write(STD_OUTPUT_HANDLE, c.text + "\n");
  return 0;
}

int listen(const Places& places, const std::string& id) {
  constexpr DWORD kRoom = 1 << 20, kUntilItStarts = 30000;
  const std::string name = "\\\\.\\pipe\\ibolo64-output-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
  Handle pipe{CreateNamedPipeA(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, kRoom, 0, nullptr)};
  Handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  OVERLAPPED about{};
  about.hEvent = ready.value;
  if (pipe.value == INVALID_HANDLE_VALUE || !ready.value) return fail("cannot listen");
  const bool connected = !ConnectNamedPipe(pipe.value, &about) && GetLastError() == ERROR_PIPE_CONNECTED;

  apps::App app;
  std::error_code none;
  const uint64_t before = std::filesystem::file_size(places.log, none);
  {
    std::string wrong;
    Session session(places.root);
    if (session.busy()) return fail("another command is still at work");
    if (!session.runs()) return fail("iOS is not running");
    if (!apps::find(session, id, &app, &wrong)) return fail(wrong);
    if (app.runs) {
      write(STD_ERROR_HANDLE, "ibolo64: it ran already and was closed first\n");
      if (!apps::close(session, app, &wrong)) return fail(wrong);
    }
    if (!session.ask({"listen", app.program, name}, &wrong)) return fail(wrong);
    if (!session.ask({"launch", app.id}, &wrong)) {
      std::string unused;
      session.ask({"listen"}, &unused);
      return fail(wrong);
    }
  }
  if (!connected && WaitForSingleObject(ready.value, kUntilItStarts) != WAIT_OBJECT_0) {
    CancelIo(pipe.value);
    WaitForSingleObject(ready.value, INFINITE);
    return fail("the app did not start");
  }

  // Whole lines, so that no letter is cut in two.
  std::string text;
  std::vector<char> piece(1 << 16);
  for (;;) {
    DWORD size = 0;
    ResetEvent(ready.value);
    about.Offset = about.OffsetHigh = 0;
    if (!ReadFile(pipe.value, piece.data(), static_cast<DWORD>(piece.size()), nullptr, &about) && GetLastError() != ERROR_IO_PENDING) break;
    if (!GetOverlappedResult(pipe.value, &about, &size, TRUE)) break;
    text.append(piece.data(), size);
    const size_t end = text.size() > kRoom ? text.size() : text.rfind('\n') + 1;
    if (end) write(STD_OUTPUT_HANDLE, text.substr(0, end));
    text.erase(0, end);
  }
  if (!text.empty()) say(text);
  const std::vector<Crash> why = crashes(places.log, app.process(), none ? 0 : before);
  for (const Crash& c : why) write(STD_ERROR_HANDLE, "ibolo64: it crashed: " + c.text);
  if (why.empty()) write(STD_ERROR_HANDLE, "ibolo64: the app has ended\n");
  return why.empty() ? 0 : 1;
}

}  // namespace idw::messages
