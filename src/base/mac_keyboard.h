// SPDX-License-Identifier: GPL-3.0-or-later

// A Mac's keyboard layout: the one of Windows, unless one is chosen in the file "mac-keyboard".
#pragma once
#include <windows.h>

#include <cwchar>
#include <string>

#include "base/beside_root.h"

namespace idw::mac_keyboard {

struct Layout {
  const char* name;  // macOS's own (AppleKeyboardLayouts)
  int id;
  unsigned long windows[3];  // the layouts of Windows that have their keys the same
};
// "PC" layouts are macOS's copies of Windows's. Where macOS has none, symbols typed with AltGr
// can be elsewhere (German: @ is Option+L).
inline constexpr Layout kLayouts[] = {
    {"U.S.", 0, {0x409}},
    {"USInternational-PC", 15000, {0x20409}},
    {"British-PC", 250, {0x809, 0x452}},
    {"French-PC", 60, {0x40c}},
    {"Belgian", 6, {0x80c, 0x813, 0x1080c}},
    {"Swiss French", 18, {0x100c}},
    {"CanadianFrench-PC", -19336, {0x1009, 0xc0c}},
    {"Canadian - CSA", 80, {0x11009}},
    {"German", 3, {0x407}},
    {"Austrian", 92, {0xc07}},
    {"Swiss German", 19, {0x807}},
    {"Spanish - ISO", 87, {0x40a, 0xc0a}},
    {"Latin American", 89, {0x80a}},
    {"Italian - Pro", 223, {0x410}},
    {"Portuguese", 10, {0x816}},
    {"Brazilian-ABNT2", 128, {0x416, 0x10416}},
    {"Dutch", 26, {0x413}},
    {"Danish", 9, {0x406}},
    {"Norwegian", 12, {0x414}},
    {"Swedish - Pro", 7, {0x41d}},
    {"Finnish", 17, {0x40b}},
    {"Polish Pro", 30788, {0x415}},
    {"Czech", -14193, {0x405}},
    {"Slovak", -11013, {0x41b}},
    {"Hungarian", 30763, {0x40e}},
    {"Turkish-QWERTY-PC", -36, {0x41f}},
    {"Dvorak", 16300, {0x10409}},
    {"Colemak", 12825, {0x60409}},
};
inline constexpr wchar_t kFile[] = L"mac-keyboard";
// What was last written into the system, so that a layout chosen inside macOS stays.
inline constexpr wchar_t kApplied[] = L"mac-keyboard-applied";

inline const Layout* named(const std::string& name) {
  for (const Layout& layout : kLayouts)
    if (name == layout.name) return &layout;
  return nullptr;
}
// The layout that goes with the one Windows has; the U.S. one for those macOS has no like of.
inline const Layout& of_windows() {
  wchar_t id[KL_NAMELENGTH] = {};
  const unsigned long klid = GetKeyboardLayoutNameW(id) ? wcstoul(id, nullptr, 16) : 0;
  for (const Layout& layout : kLayouts)
    for (const unsigned long windows : layout.windows)
      if (windows && windows == klid) return layout;
  return kLayouts[0];
}
// The chosen one; null: as in Windows.
inline const Layout* chosen(const std::wstring& root) { return named(beside_root::read(root, kFile)); }
inline bool write(const std::wstring& root, const Layout* layout) { return beside_root::write(root, kFile, layout ? layout->name : ""); }

// Writes the layout into the system at `root`, for the login window and for the user, when it is
// not the one written last.
inline void apply(const std::wstring& root) {
  const Layout* const picked = chosen(root);
  const Layout& layout = picked ? *picked : of_windows();
  if (beside_root::read(root, kApplied) == layout.name) return;
  std::string source;
  for (const char* c = layout.name; *c; ++c)
    if (*c != ' ' && *c != '.') source += *c;
  const std::string one = "<dict><key>InputSourceKind</key><string>Keyboard Layout</string><key>KeyboardLayout ID</key><integer>" +
                          std::to_string(layout.id) + "</integer><key>KeyboardLayout Name</key><string>" + layout.name + "</string></dict>";
  const std::string plist =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\"><dict><key>AppleCurrentKeyboardLayoutInputSourceID</key><string>com.apple.keylayout." +
      source + "</string><key>AppleEnabledInputSources</key><array>" + one + "</array><key>AppleSelectedInputSources</key><array>" + one +
      "</array></dict></plist>\n";
  bool written = true;
  for (const wchar_t* place : {L"\\Library\\Preferences", L"\\Users\\darwin\\Library\\Preferences"}) {
    const std::wstring path = root + place + L"\\com.apple.HIToolbox.plist";
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      written = false;
      continue;
    }
    DWORD done = 0;
    written &= WriteFile(file, plist.data(), static_cast<DWORD>(plist.size()), &done, nullptr) && SetEndOfFile(file);
    CloseHandle(file);
  }
  if (written) beside_root::write(root, kApplied, layout.name);
}

}  // namespace idw::mac_keyboard
