// SPDX-License-Identifier: GPL-3.0-or-later

// The display override that lists a Mac's screen sizes. Follows iDroid's tools/fwprep/macos.go,
// with more shapes for the window. Written at every start. The scaling is in the file "mac-scale".
#pragma once
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/beside_root.h"
#include "base/mac_choice.h"

namespace idw::mac_display {

// How large things are, as Windows says it: the pixels of the PC's window that a point of the Mac
// covers, in percent. 0 goes by the scaling of Windows. A running Mac takes it at once
// (wrappers/panel_window.cpp).
inline constexpr unsigned kSizes[] = {100, 125, 150, 175, 200, 250, 300};
inline constexpr wchar_t kFile[] = L"mac-scale";

inline unsigned read(const std::wstring& root) {
  const unsigned long said = strtoul(beside_root::read(root, kFile).c_str(), nullptr, 10);
  for (const unsigned size : kSizes)
    if (size == said) return size;
  return 0;
}
inline bool write(const std::wstring& root, unsigned percent) {
  return beside_root::write(root, kFile, percent ? std::to_string(percent) : "");
}

namespace detail {

// 12 bytes, big-endian (width, height, 1), in base64: 16 letters, without padding.
inline std::string entry(unsigned width, unsigned height) {
  const unsigned char bytes[12] = {0, 0, static_cast<unsigned char>(width >> 8), static_cast<unsigned char>(width),
                                   0, 0, static_cast<unsigned char>(height >> 8), static_cast<unsigned char>(height), 0, 0, 0, 1};
  static const char kLetters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (int i = 0; i < 12; i += 3) {
    const unsigned three = bytes[i] << 16 | bytes[i + 1] << 8 | bytes[i + 2];
    for (int shift = 18; shift >= 0; shift -= 6) out += kLetters[three >> shift & 63];
  }
  return out;
}

inline std::string override_of(const mac_choice::Panel& panel, unsigned percent) {
  static constexpr unsigned kWide[][2] = {{3840, 2400}, {3200, 2000}, {2880, 1800}, {2560, 1600}, {2400, 1500}, {2240, 1400},
                                          {2048, 1280}, {1920, 1200}, {1680, 1050}, {1600, 1000}, {1440, 900}, {1280, 800}};
  static constexpr unsigned kTelevision[][2] = {{3840, 2160}, {3200, 1800}, {2880, 1620}, {2560, 1440}, {2400, 1350},
                                                {2048, 1152}, {1920, 1080}, {1600, 900}, {1440, 810}, {1280, 720}};
  std::string sizes;
  const auto add = [&](const auto& list) {
    for (const auto& size : list)
      if (size[0] <= panel.width && size[1] <= panel.height) sizes += "<data>" + entry(size[0], size[1]) + "</data>";
  };
  if (panel.width * 9 == panel.height * 16) add(kTelevision);
  else add(kWide);
  // And the shapes the PC's window may take, at several widths, for the helper in the Mac to pick a
  // mode by the window's shape and by how large things are to be (mac_helper.h): 16:9 and 16:10,
  // and from 4:3 to 21:9 in steps of 2 %.
  std::vector<unsigned> widths{panel.width};
  for (const unsigned width : {1280u, 1440u, 1600u, 1920u, 2240u, 2560u, 2880u, 3200u})
    if (width < panel.width) widths.push_back(width);
  std::set<std::pair<unsigned, unsigned>> shapes;
  for (const unsigned width : widths) {
    const auto take = [&](unsigned height) {
      if (height <= panel.height) shapes.insert({width, height & ~1u});
    };
    take(width * 9 / 16);
    take(width * 10 / 16);
    for (double ratio = 4.0 / 3; ratio < 2.35; ratio *= 1.02) take(static_cast<unsigned>(width / ratio + 0.5));
  }
  for (const auto& [width, height] : shapes) {
    const std::string one = "<data>" + entry(width, height) + "</data>";
    if (sizes.find(one) == std::string::npos) sizes += one;
  }
  // macOS starts with the size whose width in points is nearest to this many points to a millimetre, halved.
  const bool once = percent ? percent < 200 || panel.width < 2560 : panel.ppi < 190;
  char ppmm[32];
  snprintf(ppmm, sizeof ppmm, "%.2f", panel.ppi / 25.4 * (once ? 2 : 1));
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
         "<plist version=\"1.0\"><dict><key>DisplayProductID</key><integer>41029</integer><key>DisplayProductName</key>"
         "<string>Color LCD</string><key>DisplayVendorID</key><integer>1552</integer><key>IOGFlags</key><integer>4</integer>"
         "<key>display-refresh-rate-policy</key><data>AAAAAAAAAAE=</data><key>scale-resolutions</key><array>" +
         sizes + "</array><key>target-default-ppmm</key><real>" + ppmm + "</real></dict></plist>\n";
}

}  // namespace detail

// Writes the override into the system at `root`, unless it says this already. macOS keeps what it
// chose for a screen in a preference; that one is dropped when what the screen offers changed.
inline void apply(const std::wstring& root) {
  const std::string want = detail::override_of(mac_choice::read(root), read(root));
  std::wstring path = root;
  for (const wchar_t* part : {L"Library", L"Displays", L"Contents", L"Resources", L"Overrides", L"DisplayVendorID-610"}) {
    path += L'\\';
    path += part;
    CreateDirectoryW(path.c_str(), nullptr);
  }
  path += L"\\DisplayProductID-a045";
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  std::string has(32768, '\0');
  DWORD done = 0;
  has.resize(ReadFile(file, has.data(), static_cast<DWORD>(has.size()), &done, nullptr) ? done : 0);
  if (has != want && SetFilePointer(file, 0, nullptr, FILE_BEGIN) == 0 &&
      WriteFile(file, want.data(), static_cast<DWORD>(want.size()), &done, nullptr)) {
    SetEndOfFile(file);
    DeleteFileW((root + L"\\Library\\Preferences\\com.apple.windowserver.displays.plist").c_str());
  }
  CloseHandle(file);
}

}  // namespace idw::mac_display
