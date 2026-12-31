// SPDX-License-Identifier: GPL-3.0-or-later

// Liquid Glass of a Mac, off unless "on" in the file "mac-glass" beside the root: it costs the
// graphics card. Follows iDroid's tools/fwprep/macos.go.
#pragma once
#include <windows.h>

#include <string>

#include "base/beside_root.h"

namespace idw::mac_glass {

inline constexpr wchar_t kFile[] = L"mac-glass", kApplied[] = L"mac-glass-applied";

inline bool on(const std::wstring& root) { return beside_root::read(root, kFile) == "on"; }
inline bool write(const std::wstring& root, bool on) { return beside_root::write(root, kFile, on ? "on" : "off"); }

// Changes a key of a preference file of the Mac with its own plutil, run by this program (ikernel):
// macOS keeps such files in a binary form, with other settings that are to stay.
inline bool set_preference(const std::wstring& root, const wchar_t* key, const wchar_t* type_and_value, const wchar_t* domain) {
  wchar_t program[MAX_PATH];
  const DWORD length = GetModuleFileNameW(nullptr, program, MAX_PATH);
  if (!length || length >= MAX_PATH) return false;
  std::wstring folder = root;
  while (!folder.empty() && folder.back() == L'\\') folder.pop_back();  // it would escape the quote
  std::wstring line = L"\"" + std::wstring(program) + L"\" --no-window --no-gpu --root \"" + folder + L"\" /usr/bin/plutil -replace " + key +
                      L" " + type_and_value + L" /Users/darwin/Library/Preferences/" + domain + L".plist";
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  PROCESS_INFORMATION run{};
  if (!CreateProcessW(program, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &run)) return false;
  DWORD code = 1;
  if (WaitForSingleObject(run.hProcess, 60000) == WAIT_OBJECT_0)
    GetExitCodeProcess(run.hProcess, &code);
  else
    TerminateProcess(run.hProcess, 1);
  CloseHandle(run.hThread);
  CloseHandle(run.hProcess);
  return code == 0;
}

// The glass of the icons is a feature flag of the system.
inline bool set_icons(const std::wstring& root, bool on) {
  const std::string plist = std::string(
                                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                                "<plist version=\"1.0\"><dict>") +
                            (on ? "" : "<key>EnhancedGlass</key><dict><key>Enabled</key><false/></dict>") +
                            "<key>debug_placeholder_icons</key><dict><key>Enabled</key><false/></dict>"
                            "<key>interior_debug_content</key><dict><key>Enabled</key><false/></dict></dict></plist>\n";
  const std::wstring path = root + L"\\Library\\Preferences\\FeatureFlags\\Domain\\IconServices.plist";
  // Written over, not replaced: its owner and mode stay.
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD done = 0;
  const bool written = WriteFile(file, plist.data(), static_cast<DWORD>(plist.size()), &done, nullptr) && SetEndOfFile(file);
  CloseHandle(file);
  return written;
}

// Takes a change of the setting into the system, before it starts. What is set in System Settings
// afterwards stays, until this setting changes again.
inline void apply(const std::wstring& root) {
  const bool glass = on(root);
  const std::string applied = beside_root::read(root, kApplied), wanted = glass ? "on" : "off";
  if (applied == wanted || (applied.empty() && !glass)) return;
  const bool written = set_preference(root, L"reduceTransparency", glass ? L"-bool NO" : L"-bool YES", L"com.apple.universalaccess") &&
                       set_preference(root, L"EnhancedBackgroundContrastEnabled", glass ? L"-integer 0" : L"-integer 1", L"com.apple.Accessibility") &&
                       set_icons(root, glass);
  if (written) beside_root::write(root, kApplied, wanted);
}

}  // namespace idw::mac_glass
