// SPDX-License-Identifier: GPL-3.0-or-later

// A Mac's screen size: "WIDTHxHEIGHT@PPI" in the file "mac-panel" beside the root, read by
// ikernel and fwprep. Default: the MacBook Air's, as in iDroid.
#pragma once
#include <cstdio>
#include <string>

#include "base/beside_root.h"

namespace idw::mac_choice {

struct Panel {
  unsigned width, height, ppi;
  bool operator==(const Panel&) const = default;
};
// From the lightest to draw. A screen of 190 ppi or more is drawn at twice its size in points.
inline constexpr Panel kPanels[] = {{1440, 900, 144}, {1920, 1080, 160}, {2560, 1600, 227}, {2880, 1800, 220}, {3840, 2160, 220}};
inline constexpr Panel kOfTheMac = {2560, 1600, 227};
inline constexpr wchar_t kFile[] = L"mac-panel";
// GB of memory: what a new Mac gets.
inline constexpr unsigned kMemory = 8;

inline Panel read(const std::wstring& root) {
  Panel p{};
  if (sscanf(beside_root::read(root, kFile).c_str(), "%ux%u@%u", &p.width, &p.height, &p.ppi) != 3 || p.width < 320 || p.height < 320)
    return kOfTheMac;
  return p;
}
inline bool write(const std::wstring& root, const Panel& p) {
  return beside_root::write(root, kFile, p == kOfTheMac ? "" : std::to_string(p.width) + "x" + std::to_string(p.height) + "@" + std::to_string(p.ppi));
}

}  // namespace idw::mac_choice
