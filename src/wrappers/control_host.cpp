// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/control_host.h"

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "base/control_link.h"
#include "base/log.h"
#include "ikernel/app_output.h"
#include "ikernel/pasteboard.h"
#include "wrappers/camera_host.h"
#include "wrappers/clipboard_host.h"
#include "wrappers/helper_host.h"
#include "wrappers/panel_window.h"
#include "xnu/panel.h"
#include "xnu/proc.h"
#include "xnu/signals.h"

namespace idw::control_host {
namespace {

namespace panel = idroid::panel;
using Words = std::vector<std::string>;

constexpr uint32_t kDown = 0, kMove = 1, kUp = 2;
constexpr uint32_t kSideButton = 0x0C << 16 | 0x30;
constexpr DWORD kBetweenTouches = 8, kKeyHeld = 30, kBetweenKeys = 20, kModifierAhead = 15, kButtonHeld = 100;

HANDLE g_pipe = INVALID_HANDLE_VALUE;

// Allows the user of this process alone.
SECURITY_DESCRIPTOR* only_this_user() {
  HANDLE token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return nullptr;
  alignas(TOKEN_USER) char user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  DWORD size;
  wchar_t* sid = nullptr;
  const bool known = GetTokenInformation(token, TokenUser, user, sizeof user, &size) &&
                     ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, &sid);
  CloseHandle(token);
  if (!known) return nullptr;
  const std::wstring rule = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
  LocalFree(sid);
  void* out = nullptr;
  ConvertStringSecurityDescriptorToSecurityDescriptorW(rule.c_str(), SDDL_REVISION_1, &out, nullptr);
  return static_cast<SECURITY_DESCRIPTOR*>(out);
}

float number(const std::string& word) { return strtof(word.c_str(), nullptr); }
DWORD milliseconds(const std::string& word, DWORD most) {
  return static_cast<DWORD>(std::clamp(strtod(word.c_str(), nullptr), 0.0, static_cast<double>(most)));
}

void swipe(float x0, float y0, float x1, float y1, DWORD time) {
  const auto touch = [](uint32_t phase, float x, float y) {
    panel_window::to_panel(&x, &y);
    panel::send({panel::Event::kTouch, 0, phase, std::clamp(x, 0.0f, 1.0f), std::clamp(y, 0.0f, 1.0f)});
  };
  touch(kDown, x0, y0);
  const ULONGLONG began = GetTickCount64();
  for (ULONGLONG passed; (passed = GetTickCount64() - began) < time;) {
    Sleep(static_cast<DWORD>(std::min<ULONGLONG>(kBetweenTouches, time - passed)));
    if (x0 == x1 && y0 == y1) continue;
    const float share = std::min(1.0f, static_cast<float>(GetTickCount64() - began) / static_cast<float>(time));
    touch(kMove, x0 + (x1 - x0) * share, y0 + (y1 - y0) * share);
  }
  touch(kUp, x1, y1);
}
void press_button(uint32_t usage) {
  panel::send({panel::Event::kKey, usage, 1, 0, 0});
  Sleep(kButtonHeld);
  panel::send({panel::Event::kKey, usage, 0, 0, 0});
}
// Usages in hexadecimal, pressed in this order and let go in the other: "e3+19".
void press_keys(const std::string& chord) {
  constexpr uint32_t kKeyboardPage = 7 << 16;
  std::vector<uint32_t> keys;
  for (const char* p = chord.c_str(); *p;) {
    char* end;
    keys.push_back(kKeyboardPage | (strtoul(p, &end, 16) & 0xFF));
    if (*end != '+') break;
    p = end + 1;
  }
  // iOS takes what comes at one moment in any order, and Shift would stay for the next letter.
  for (const uint32_t key : keys) {
    if (key != keys.front()) Sleep(kModifierAhead);
    panel::send({panel::Event::kKeyboardKey, key, 1, 0, 0});
  }
  Sleep(kKeyHeld);
  for (auto key = keys.rbegin(); key != keys.rend(); ++key) {
    if (key != keys.rbegin()) Sleep(kModifierAhead);
    panel::send({panel::Event::kKeyboardKey, *key, 0, 0, 0});
  }
  Sleep(kBetweenKeys);
}

std::string status() {
  const std::vector<idroid::proc::Info> all = idroid::proc::all();
  std::string out = "process " + std::to_string(GetCurrentProcessId()) + "\n";
  out += "guests " + std::to_string(std::count_if(all.begin(), all.end(), [](const auto& p) { return !p.ended; })) + "\n";
  out += std::string("screen ") + (panel::powered() ? "on" : "off") + "\n";
  return out;
}
std::string processes() {
  std::string out;
  for (const idroid::proc::Info& p : idroid::proc::all()) {
    if (p.ended) continue;
    const std::string path = idroid::proc::path_of_pid(p.pid);
    out += std::to_string(p.pid) + "\t" + std::to_string(idroid::proc::host_pid_of(p.pid)) + "\t" + (path.empty() ? p.name : path) + "\n";
  }
  return out;
}

bool picture(std::string* out) {
  constexpr uint32_t kLimit = 5000;
  panel::Frame frame;
  if (!panel::refresh(kLimit) || !panel::copy(&frame)) {
    *out = "there is no picture yet";
    return false;
  }
  frame = panel_window::as_shown(std::move(frame));
  out->append(reinterpret_cast<const char*>(&frame.width), 4);
  out->append(reinterpret_cast<const char*>(&frame.height), 4);
  out->append(reinterpret_cast<const char*>(frame.pixels.data()), frame.pixels.size() * 4);
  return true;
}

bool close_program(const std::string& path, std::string* out) {
  bool any = false;
  for (const idroid::proc::Work& p : idroid::proc::work())
    if (p.path == path) any |= idroid::proc::end_for_memory(p.pid, true);
  if (!any) *out = "it does not run";
  return any;
}

bool perform(const Words& w, std::string* out) {
  const std::string& what = w[0];
  const HWND window = panel_window::window();
  if (what == "status") *out = status();
  else if (what == "ps") *out = processes();
  else if (what == "shot") return picture(out);
  else if (what == "swipe" && w.size() == 6) swipe(number(w[1]), number(w[2]), number(w[3]), number(w[4]), milliseconds(w[5], 60000));
  else if (what == "button" && w.size() == 2) press_button(strtoul(w[1].c_str(), nullptr, 16));
  else if (what == "camera") camera_host::choice_changed();
  else if (what == "apps") return helper_host::ask(w, out);
  else if (what == "launch") {
    if (!panel::powered()) press_button(kSideButton);
    return helper_host::ask(w, out);
  }
  else if (what == "close" && w.size() == 2) return close_program(w[1], out);
  else if (what == "listen") w.size() == 3 ? ikernel::app_output::expect(w[1], w[2]) : ikernel::app_output::forget();
  else if (what == "wake") { if (!panel::powered()) press_button(kSideButton); }
  else if (what == "keys") for (size_t i = 1; i < w.size(); ++i) press_keys(w[i]);
  else if (what == "clipboard") {
    ikernel::pasteboard::Content content;
    if (!ikernel::pasteboard::read(&content)) return *out = "the clipboard cannot be read", false;
    *out = content.text;
  } else if (what == "copy" && w.size() == 2) {
    if (!clipboard_host::give(w[1])) return *out = "the clipboard cannot be written", false;
  } else if (what == "home" || what == "switcher") {
    // As the window does it, and the time it takes.
    if (!window) return *out = "there is no window", false;
    PostMessageW(window, what == "home" ? WM_RBUTTONUP : WM_MBUTTONUP, 0, 0);
    Sleep(what == "home" ? 250 : 1000);
  } else if (what == "rotate") {
    if (!window) return *out = "there is no window", false;
    panel_window::rotate();
  } else if (what == "stop") {
    if (!window || !PostMessageW(window, WM_CLOSE, 0, 0)) return *out = "there is no window", false;
  } else return *out = "unknown request: " + what, false;
  return true;
}

void* serve(void*) {
  for (;;) {
    if (!ConnectNamedPipe(g_pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED && GetLastError() != ERROR_NO_DATA) {
      logf("ikernel: the command line cannot connect (error %lu)", GetLastError());
      return nullptr;
    }
    for (std::string request; control_link::receive(g_pipe, &request);) {
      Words words;
      for (size_t at = 0, end; (end = request.find('\0', at)) != std::string::npos; at = end + 1) words.push_back(request.substr(at, end - at));
      if (words.empty()) break;
      std::string text;
      const bool done = perform(words, &text);
      if (!control_link::send(g_pipe, (done ? control_link::kDone : control_link::kFailed) + text)) break;
    }
    DisconnectNamedPipe(g_pipe);
  }
}

}  // namespace

bool claim(const wchar_t* root) {
  const std::wstring name = control_link::pipe_name(root);
  SECURITY_ATTRIBUTES allowed{sizeof allowed, only_this_user(), FALSE};
  if (name.empty() || !allowed.lpSecurityDescriptor) return true;
  constexpr DWORD kBuffer = 1 << 16;
  g_pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1,
                            kBuffer, kBuffer, 0, &allowed);
  const DWORD error = GetLastError();
  LocalFree(allowed.lpSecurityDescriptor);
  return g_pipe != INVALID_HANDLE_VALUE || (error != ERROR_ACCESS_DENIED && error != ERROR_PIPE_BUSY);
}
bool start() { return g_pipe != INVALID_HANDLE_VALUE && idroid::start_kernel_thread(serve); }

}  // namespace idw::control_host