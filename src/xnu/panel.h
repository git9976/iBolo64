// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's screen between the process that draws it (backboardd) and the session's host,
// which shows it: one frame and the latest touches and keys, in shared memory.
#pragma once
#include <cstdint>
#include <vector>

namespace idroid::panel {

// Called once in every process.
void init();

struct Frame {
  uint32_t width = 0, height = 0;
  std::vector<uint32_t> pixels;  // 0xFFRRGGBB, from the top left
};

// The drawing side. Rows of BGRA, or of RGBA in half floats.
void show(const uint8_t* pixels, uint32_t width, uint32_t height, uint64_t bytes_per_row, bool half_floats);
void power(bool on);

// The host's side: waits until the frame or the power is another than at `*seen`.
void wait_change(uint32_t* seen);
bool copy(Frame* out);  // false: nothing was drawn yet
bool powered();
// Has the picture that is on the screen now copied, whoever drew it. False: nobody did in that time.
bool refresh(uint32_t milliseconds);

struct Event {
  // kKey: a button of the phone. kPointer and kWheel are a Mac's: its pointer and what turns it.
  enum Kind : uint32_t { kTouch, kKey, kKeyboardKey, kRefresh, kPointer, kWheel } kind;
  uint32_t a, b;  // finger and phase (0 down, 1 move, 2 up), usage page << 16 | usage and down, or the buttons held
  float x, y;     // 0 to 1 from the top left; of kWheel, notches to the left and up
};
void send(const Event& event);
// The events after `*seen`; waits for the first one.
std::vector<Event> receive(uint32_t* seen);
uint32_t latest_event();
void refreshed();  // the answer to a kRefresh
// Milliseconds since the last one.
uint64_t idle_time();

// A Mac's pointer, which the host shows as the PC's own.
struct Cursor {
  uint32_t version = 0;  // of the picture and of whether it is seen
  bool visible = false;
  uint32_t width = 0, height = 0;                 // of the picture
  int32_t x = 0, y = 0, shown_width = 0, shown_height = 0;  // where it is on the panel, and how large
  std::vector<uint32_t> pixels;                   // RGBA, premultiplied; only when the version is new
};
inline constexpr uint32_t kCursorSide = 256;
// The drawing side.
void cursor_image(uint32_t width, uint32_t height, const uint8_t* rgba);
void cursor_at(int32_t x, int32_t y, uint32_t width, uint32_t height, bool visible);
// The host's side. `have`: the version whose picture it has.
void cursor(Cursor* out, uint32_t have);

}  // namespace idroid::panel
