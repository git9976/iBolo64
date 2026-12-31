// SPDX-License-Identifier: GPL-3.0-or-later

#include "panel.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "identity.h"
#include "shm.h"

namespace idroid::panel {
namespace {

constexpr uint32_t kMaxPixels = 3840 * 2160, kEvents = 256;  // the largest screen of a Mac

struct Shared {
  shm::Lock lock;  // of the picture
  uint32_t width, height;
  std::atomic<uint32_t> changes, off, refreshes;
  shm::Lock input;
  std::atomic<uint32_t> sent;
  std::atomic<uint64_t> sent_at;
  Event events[kEvents];
  uint32_t pixels[kMaxPixels];
  shm::Lock cursor;
  std::atomic<uint32_t> cursor_version;
  uint32_t cursor_width, cursor_height, cursor_visible;
  int32_t cursor_x, cursor_y, cursor_shown_width, cursor_shown_height;
  uint32_t cursor_pixels[kCursorSide * kCursorSide];
};
Shared* g_shared;

// What a half float is as a colour, 0 to 255.
struct Halves {
  Halves() {
    for (uint32_t i = 0; i < 65536; ++i) {
      const uint32_t exponent = i >> 10 & 31, fraction = i & 1023;
      const float value = exponent ? std::ldexp(static_cast<float>(1024 + fraction), static_cast<int>(exponent) - 25)
                                   : std::ldexp(static_cast<float>(fraction), -24);
      level[i] = i & 0x8000 ? 0 : static_cast<uint8_t>(std::min(value, 1.0f) * 255 + 0.5f);
    }
  }
  uint8_t level[65536];
};

void note_change() {
  g_shared->changes.fetch_add(1);
  shm::futex_wake_all(&g_shared->changes);
}

}  // namespace

void init() { shm::root(g_shared); }

void show(const uint8_t* pixels, uint32_t width, uint32_t height, uint64_t bytes_per_row, bool half_floats) {
  if (!width || !height || static_cast<uint64_t>(width) * height > kMaxPixels) return;
  bool changed = false;
  {
    shm::Hold hold(g_shared->lock);
    if (width != g_shared->width || height != g_shared->height) {
      g_shared->width = width;
      g_shared->height = height;
      changed = true;
    }
    std::vector<uint32_t> row(width);
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* const from = pixels + y * bytes_per_row;
      if (half_floats) {
        static const Halves halves;
        const auto* s = reinterpret_cast<const uint16_t*>(from);
        for (uint32_t& p : row) {
          p = 0xFF000000u | static_cast<uint32_t>(halves.level[s[0]]) << 16 | static_cast<uint32_t>(halves.level[s[1]]) << 8 |
              halves.level[s[2]];
          s += 4;
        }
      } else {
        memcpy(row.data(), from, width * 4);
        for (uint32_t& p : row) p |= 0xFF000000u;
      }
      uint32_t* const to = g_shared->pixels + static_cast<size_t>(y) * width;
      if (!memcmp(to, row.data(), width * 4)) continue;
      memcpy(to, row.data(), width * 4);
      changed = true;
    }
  }
  if (changed) note_change();
}

void power(bool on) {
  if (g_shared->off.exchange(!on) != !on) note_change();
}
bool powered() { return !g_shared->off.load(); }

bool refresh(uint32_t milliseconds) {
  const uint32_t before = g_shared->refreshes.load();
  send({Event::kRefresh, 0, 0, 0, 0});
  while (g_shared->refreshes.load() == before)
    if (!shm::wait(&g_shared->refreshes, before, milliseconds * 1000000ll)) return false;
  return true;
}
void refreshed() {
  g_shared->refreshes.fetch_add(1);
  shm::futex_wake_all(&g_shared->refreshes);
}

void wait_change(uint32_t* seen) {
  uint32_t now;
  while ((now = g_shared->changes.load()) == *seen) shm::wait(&g_shared->changes, now, -1);
  *seen = now;
}

bool copy(Frame* out) {
  shm::Hold hold(g_shared->lock);
  if (!g_shared->width) return false;
  out->width = g_shared->width;
  out->height = g_shared->height;
  out->pixels.assign(g_shared->pixels, g_shared->pixels + static_cast<size_t>(out->width) * out->height);
  return true;
}

uint64_t idle_time() { return GetTickCount64() - g_shared->sent_at.load(); }

void cursor_image(uint32_t width, uint32_t height, const uint8_t* rgba) {
  if (!width || !height || width > kCursorSide || height > kCursorSide) return;
  shm::Hold hold(g_shared->cursor);
  const size_t bytes = size_t{width} * height * 4;
  if (width == g_shared->cursor_width && height == g_shared->cursor_height && !memcmp(g_shared->cursor_pixels, rgba, bytes)) return;
  g_shared->cursor_width = width;
  g_shared->cursor_height = height;
  memcpy(g_shared->cursor_pixels, rgba, bytes);
  g_shared->cursor_version.fetch_add(1);
}

void cursor_at(int32_t x, int32_t y, uint32_t width, uint32_t height, bool visible) {
  shm::Hold hold(g_shared->cursor);
  if (visible) {
    g_shared->cursor_x = x;
    g_shared->cursor_y = y;
    g_shared->cursor_shown_width = static_cast<int32_t>(width);
    g_shared->cursor_shown_height = static_cast<int32_t>(height);
  }
  if (g_shared->cursor_visible != static_cast<uint32_t>(visible)) {
    g_shared->cursor_visible = visible;
    g_shared->cursor_version.fetch_add(1);
  }
}

void cursor(Cursor* out, uint32_t have) {
  shm::Hold hold(g_shared->cursor);
  out->version = g_shared->cursor_version.load();
  out->visible = g_shared->cursor_visible != 0;
  out->width = g_shared->cursor_width;
  out->height = g_shared->cursor_height;
  out->x = g_shared->cursor_x;
  out->y = g_shared->cursor_y;
  out->shown_width = g_shared->cursor_shown_width;
  out->shown_height = g_shared->cursor_shown_height;
  if (out->version != have) out->pixels.assign(g_shared->cursor_pixels, g_shared->cursor_pixels + size_t{out->width} * out->height);
}

void send(const Event& event) {
  g_shared->sent_at = GetTickCount64();
  {
    shm::Hold hold(g_shared->input);
    g_shared->events[g_shared->sent.load() % kEvents] = event;
    g_shared->sent.fetch_add(1);
  }
  shm::futex_wake_all(&g_shared->sent);
}

uint32_t latest_event() { return g_shared->sent.load(); }

std::vector<Event> receive(uint32_t* seen) {
  while (g_shared->sent.load() == *seen) shm::wait(&g_shared->sent, *seen, -1);
  std::vector<Event> out;
  shm::Hold hold(g_shared->input);
  const uint32_t end = g_shared->sent.load();
  if (end - *seen > kEvents) *seen = end - kEvents;
  while (*seen != end) out.push_back(g_shared->events[(*seen)++ % kEvents]);
  return out;
}

}  // namespace idroid::panel
