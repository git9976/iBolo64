// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>
#include <vector>

namespace idw::png {

// Rows of BGRA without gaps, from the top; the alpha is not used.
bool write(const wchar_t* file, uint32_t width, uint32_t height, const void* pixels);
// Same, encoded into memory (for Live Preview HTTP streaming).
bool encode(uint32_t width, uint32_t height, const void* pixels, std::vector<uint8_t>* out);

}  // namespace idw::png
