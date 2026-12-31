// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/panel_window.h"

#include <windows.h>
#include <windowsx.h>
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <deque>
#include <set>
#include <string>
#include <vector>

#include "base/log.h"
#include "base/mac_display.h"
#include "wrappers/clipboard_host.h"
#include "wrappers/gpu_host.h"
#include "wrappers/pc_keys.h"
#include "xnu/panel.h"
#include "xnu/signals.h"

namespace idw::panel_window {
namespace {

namespace panel = idroid::panel;

constexpr UINT kNewPicture = WM_APP, kGpuArea = WM_APP + 1, kStepNow = WM_APP + 2;
constexpr int kStepsPerSecond = 120;  // as a phone looks for fingers
constexpr UINT_PTR kScreenTimer = 3;
constexpr UINT kScreenEvery = 250;    // ms between looks at the shape of a Mac's picture
// In the system menu of a Mac's window: how large its things are. Below the numbers of Windows, in
// steps of 16.
constexpr UINT kMenuSmaller = 0x10, kMenuLarger = 0x20, kMenuAsWindows = 0x30;
constexpr long kPointsLeast = 1024;  // narrower, macOS's windows do not fit
constexpr float kBottom = 0.998f;
constexpr uint32_t kKeyboardPage = 7 << 16;
constexpr uint32_t kDown = 0, kMove = 1, kUp = 2, kCancel = 3;
constexpr uint32_t kConsumer = 0x0C << 16, kPower = kConsumer | 0x30, kLouder = kConsumer | 0xE9, kQuieter = kConsumer | 0xEA;

Options g_options;
void (*g_closing)();
CRITICAL_SECTION g_lock;  // of g_frame
panel::Frame g_frame;
uint32_t g_width, g_height;  // the panel's
// Of the picture on it: a Mac may draw in another mode, of another shape.
uint32_t g_screen_width, g_screen_height;
bool g_sizing;       // the window is being dragged to another size
std::string g_told;  // the last size of it that a Mac heard
HWND g_window, g_gpu_area;
bool g_finger_down;
float g_finger_x, g_finger_y;
// Two fingers around the pointer, moved apart or together by the wheel while the button is held.
struct Pinch {
  bool on, upright;
  float apart, wanted;  // in widths of the screen
} g_pinch;
struct Step {
  uint32_t phase;
  float y;
};
std::deque<Step> g_gesture;  // of a finger in the middle, still to come
// The wheel holds a finger.
struct Wheel {
  bool on, down;
  float x, y, pointer_y, left;  // the way still to go
  int still;  // steps without moving, or lifted
} g_wheel;
HANDLE g_steps;  // an event: steps are wanted
std::atomic<bool> g_step_waits;
// Where the mouse has moved the finger. It may tell far more often than a screen feels.
bool g_moved;
LPARAM g_moved_to;
std::set<uint32_t> g_keys;  // held on the keyboard
// A Mac's mouse.
uint32_t g_buttons;  // held, a bit each: left, right, middle, back, forward
bool g_pointer_moved;
bool g_full_screen, g_f11_of_mac;
// Full screen without the keys: it is held above the task bar until another window comes in front.
bool g_held_on_top;
HWND g_front_then;
constexpr uint32_t kLeftCtrl = 0xE3, kRightCtrl = 0xE4;  // what they type (pc_keys): Command and Control
WINDOWPLACEMENT g_windowed;                            // where it was before the whole screen
POINT g_pointer_to;                  // in the window, not yet sent
float g_pointer_x = 0, g_pointer_y;  // where the Mac was last told it is
uint64_t g_pointer_moved_at;
// Its pointer as one of the PC's: the picture the Mac shows, at the size of the window.
panel::Cursor g_mac_cursor;
HCURSOR g_cursor;
int g_cursor_width, g_cursor_hot_x, g_cursor_hot_y;  // what g_cursor was made with
// The point that points, of each picture of the Mac's pointer, as measured; and where else.
struct Hot {
  int x, y, other_x, other_y;
  POINT other_at;
};
std::map<uint64_t, Hot> g_hots;
uint64_t g_cursor_picture;                   // which of them g_mac_cursor shows
int g_seen_x, g_seen_y;                      // where the Mac's pointer was last seen
uint64_t g_seen_since;
int g_hot_x, g_hot_y;                                // in points of the panel
bool g_follows;                                      // the timer that looks at it runs

BITMAPINFO describe(const panel::Frame& frame) {
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof info.bmiHeader;
  info.bmiHeader.biWidth = static_cast<LONG>(frame.width);
  info.bmiHeader.biHeight = -static_cast<LONG>(frame.height);
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  return info;
}

// Where the picture is in the window: as large as fits, in its own shape. False: nowhere.
bool picture_area(HWND window, RECT* out) {
  RECT area;
  if (!GetClientRect(window, &area) || !area.right || !area.bottom) return false;
  LONG width = area.right, height = area.bottom;
  const double shape = static_cast<double>(g_screen_width) / g_screen_height;
  if (width > height * shape + 1) width = static_cast<LONG>(height * shape);
  else if (height > width / shape + 1) height = static_cast<LONG>(width / shape);
  const LONG left = (area.right - width) / 2, top = (area.bottom - height) / 2;
  *out = {left, top, left + width, top + height};
  return true;
}
// A point of the window as shares of the picture.
bool place_of(HWND window, POINT at, float* x, float* y) {
  RECT area;
  if (!picture_area(window, &area) || area.right == area.left || area.bottom == area.top) return false;
  *x = static_cast<float>(at.x - area.left) / static_cast<float>(area.right - area.left);
  *y = static_cast<float>(at.y - area.top) / static_cast<float>(area.bottom - area.top);
  return true;
}

void draw(HWND window) {
  PAINTSTRUCT paint;
  const HDC dc = BeginPaint(window, &paint);
  RECT whole, area;
  GetClientRect(window, &whole);
  const bool shown = picture_area(window, &area) && panel::powered();
  EnterCriticalSection(&g_lock);
  if (shown && g_frame.width) {
    const BITMAPINFO info = describe(g_frame);
    SetStretchBltMode(dc, HALFTONE);
    StretchDIBits(dc, area.left, area.top, area.right - area.left, area.bottom - area.top, 0, 0, static_cast<int>(g_frame.width),
                  static_cast<int>(g_frame.height), g_frame.pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    ExcludeClipRect(dc, area.left, area.top, area.right, area.bottom);
  }
  FillRect(dc, &whole, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
  LeaveCriticalSection(&g_lock);
  EndPaint(window, &paint);
}

void touch(uint32_t phase, float x, float y, uint32_t finger = 0) {
  panel::send({panel::Event::kTouch, finger, phase, std::clamp(x, 0.0f, 1.0f), std::clamp(y, 0.0f, 1.0f)});
}
void touch_at(HWND window, uint32_t phase, LPARAM where) {
  constexpr float kEdge = 0.965f;  // the home indicator is below it
  float x, y;
  if (!place_of(window, {GET_X_LPARAM(where), GET_Y_LPARAM(where)}, &x, &y)) return;
  g_finger_x = x;
  g_finger_y = phase == kDown && y > kEdge && !g_options.mac ? kBottom : y;  // a Mac has no gesture at its edge
  touch(phase, g_finger_x, g_finger_y);
}

bool busy() { return g_finger_down || g_wheel.on || !g_gesture.empty(); }
void start_steps() { SetEvent(g_steps); }

// A finger from the bottom edge up by `way`, which rests there for some steps.
void swipe_up(float way, int rest) {
  constexpr int kSteps = 22;
  if (busy()) return;
  g_gesture.push_back({kDown, kBottom});
  for (int i = 1; i <= kSteps; ++i) g_gesture.push_back({kMove, kBottom - way * static_cast<float>(i) / kSteps});
  for (int i = 0; i < rest; ++i) g_gesture.push_back({kMove, kBottom - way - (i & 1 ? 0.001f : 0.0f)});
  g_gesture.push_back({kUp, kBottom - way});
  start_steps();
}
void go_home() { swipe_up(0.6f, 0); }
void show_apps() { swipe_up(0.4f, 84); }

void pinch_fingers(uint32_t phase) {
  const float half = g_pinch.apart / 2;
  const float dx = g_pinch.upright ? 0 : half;
  const float dy = g_pinch.upright ? half * static_cast<float>(g_width) / static_cast<float>(g_height) : 0;
  // Both stay on the screen, at the same distance from each other.
  const float x = std::clamp(g_finger_x, dx + 0.03f, 0.97f - dx), y = std::clamp(g_finger_y, dy + 0.03f, 0.97f - dy);
  touch(phase, x - dx, y - dy, 0);
  touch(phase, x + dx, y + dy, 1);
}
void end_pinch() {
  g_pinch.on = false;
  pinch_fingers(kUp);
}
void pinch(int turned, bool upright) {
  constexpr float kNearest = 0.12f, kFarthest = 0.9f, kPerNotch = 1.15f;
  const float factor = std::pow(kPerNotch, static_cast<float>(turned) / WHEEL_DELTA);
  if (g_pinch.on && (g_pinch.wanted * factor < kNearest || g_pinch.wanted * factor > kFarthest)) {
    // No room left: the fingers are set down again, as a hand would do it.
    g_pinch.apart = g_pinch.wanted;
    pinch_fingers(kMove);
    pinch_fingers(kUp);
    g_pinch.on = false;
  } else if (!g_pinch.on) {
    touch(kCancel, g_finger_x, g_finger_y);  // the one finger so far; lifted, it would be a tap
  }
  if (!g_pinch.on) {
    const float start = turned > 0 ? 0.2f : 0.6f;
    g_pinch = {true, upright, start, start};
    pinch_fingers(kDown);
    start_steps();
  }
  g_pinch.wanted = std::clamp(g_pinch.wanted * factor, kNearest, kFarthest);
}
void step_pinch() {
  const float left = g_pinch.wanted - g_pinch.apart;
  if (left == 0) return;
  g_pinch.apart = std::abs(left) < 0.002f ? g_pinch.wanted : g_pinch.apart + left * 0.2f;
  pinch_fingers(kMove);
}

void end_wheel() {
  if (g_wheel.down) touch(kUp, g_wheel.x, g_wheel.y);
  g_wheel = {};
}
// A finger near the pointer that follows the wheel evenly, rests and is lifted. At the edge of the
// screen it is set down again on the other side, as a hand would do it.
void put_wheel_finger(float way) {
  g_wheel.y = way < 0 ? std::clamp(g_wheel.pointer_y, 0.55f, 0.8f) : std::clamp(g_wheel.pointer_y, 0.2f, 0.45f);
  g_wheel.down = true;
  g_wheel.still = 0;
  touch(kDown, g_wheel.x, g_wheel.y);
}
void wheel(HWND window, int turned, LPARAM where) {
  constexpr float kStep = 0.06f, kFarthest = 1.5f;
  if (g_finger_down || !g_gesture.empty()) return;
  const float way = kStep * static_cast<float>(turned) / WHEEL_DELTA;
  if (!g_wheel.on) {
    POINT at{GET_X_LPARAM(where), GET_Y_LPARAM(where)};
    float x, y;
    ScreenToClient(window, &at);
    if (!place_of(window, at, &x, &y)) return;
    g_wheel = {true, false, std::clamp(x, 0.05f, 0.95f), 0, y, 0, 0};
    put_wheel_finger(way);
    start_steps();
  }
  if (g_wheel.left * way < 0) g_wheel.left = 0;  // the other way: at once
  g_wheel.left = std::clamp(g_wheel.left + way, -kFarthest, kFarthest);
}
void step_wheel() {
  constexpr float kTop = 0.1f, kLow = 0.9f, kShare = 0.16f, kMost = 0.035f;
  constexpr int kRest = 14, kAway = 3;  // steps
  if (!g_wheel.down) {
    if (++g_wheel.still >= kAway) put_wheel_finger(g_wheel.left);
    return;
  }
  float way = std::clamp(g_wheel.left * kShare, -kMost, kMost);
  if (std::abs(g_wheel.left) < 0.0008f) way = g_wheel.left;
  if (way != 0) {
    g_wheel.left -= way;
    g_wheel.y += way;
    g_wheel.still = 0;
    touch(kMove, g_wheel.x, g_wheel.y);
    if (g_wheel.left != 0 && (g_wheel.y < kTop || g_wheel.y > kLow)) {
      touch(kUp, g_wheel.x, g_wheel.y);
      g_wheel.down = false;
    }
    return;
  }
  // iOS takes the speed from the last places: a finger that rests has none.
  touch(kMove, g_wheel.x, g_wheel.y + (g_wheel.still & 1 ? 0.0004f : 0.0f));
  if (++g_wheel.still >= kRest) end_wheel();
}

// ---- a Mac ----

void send_pointer(HWND window) {
  g_pointer_moved = false;
  float x, y;
  if (!place_of(window, g_pointer_to, &x, &y)) return;
  g_pointer_x = std::clamp(x, 0.0f, 1.0f);
  g_pointer_y = std::clamp(y, 0.0f, 1.0f);
  panel::send({panel::Event::kPointer, g_buttons, 1 /* an absolute place */, g_pointer_x, g_pointer_y});
}
void point_at(LPARAM where) {
  g_pointer_to = {GET_X_LPARAM(where), GET_Y_LPARAM(where)};
  g_pointer_moved = true;
  g_pointer_moved_at = GetTickCount64();
  start_steps();  // no more often than a screen is drawn: a mouse tells far more
}
void press_buttons(HWND window, uint32_t buttons, LPARAM where) {
  if (buttons == g_buttons) return;
  if (!g_buttons) SetCapture(window);
  g_buttons = buttons;
  point_at(where);
  send_pointer(window);  // at once, where it was pressed
  if (!g_buttons && GetCapture() == window) ReleaseCapture();
}
void release_buttons(HWND window) {
  if (!g_buttons) return;
  g_buttons = 0;
  panel::send({panel::Event::kPointer, 0, 1, g_pointer_x, g_pointer_y});
  if (GetCapture() == window) ReleaseCapture();
}

// Pictures of the Mac's are of red, green, blue and alpha, with the colours already scaled by
// alpha; a cursor of Windows wants blue first and the colours as they are.
HCURSOR make_cursor(const panel::Cursor& from, int width, int height, int hot_x, int hot_y) {
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof info.bmiHeader;
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  void* bits = nullptr;
  const HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!color) return nullptr;
  auto* to = static_cast<uint8_t*>(bits);
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x, to += 4) {
      // The average of the points of the picture that fall on this one.
      const uint32_t left = x * from.width / width, top = y * from.height / height;
      const uint32_t right = std::max<uint32_t>(left + 1, (x + 1) * from.width / width);
      const uint32_t bottom = std::max<uint32_t>(top + 1, (y + 1) * from.height / height);
      uint32_t sum[4] = {};
      for (uint32_t j = top; j < bottom; ++j)
        for (uint32_t i = left; i < right; ++i) {
          const uint32_t pixel = from.pixels[size_t{j} * from.width + i];
          for (int c = 0; c < 4; ++c) sum[c] += pixel >> (8 * c) & 0xFF;
        }
      const uint32_t count = (right - left) * (bottom - top), alpha = sum[3] / count;
      for (int c = 0; c < 3; ++c)
        to[2 - c] = static_cast<uint8_t>(alpha ? std::min<uint32_t>(sum[c] / count * 255 / alpha, 255) : 0);
      to[3] = static_cast<uint8_t>(alpha);
    }
  const std::vector<uint8_t> none(static_cast<size_t>((width + 15) / 16 * 2) * height);  // alpha says what is seen
  const HBITMAP mask = CreateBitmap(width, height, 1, 1, none.data());
  ICONINFO icon{FALSE, static_cast<DWORD>(hot_x), static_cast<DWORD>(hot_y), mask, color};
  const HCURSOR cursor = mask ? static_cast<HCURSOR>(CreateIconIndirect(&icon)) : nullptr;
  if (mask) DeleteObject(mask);
  DeleteObject(color);
  return cursor;
}

// What the mouse shows over the picture: the Mac's pointer, nothing when the Mac hides it, and
// the PC's arrow until the Mac has said what its own is like.
bool show_cursor(HWND window) {
  POINT at;
  RECT area;
  if (!GetCursorPos(&at) || WindowFromPoint(at) != window || !ScreenToClient(window, &at) || !picture_area(window, &area) ||
      (!g_buttons && !PtInRect(&area, at)) || !g_mac_cursor.version || (g_mac_cursor.visible && !g_cursor))
    return false;
  SetCursor(g_mac_cursor.visible ? g_cursor : nullptr);
  return true;
}
// The Mac says where the picture of its pointer is, not which point of it points. That is where
// the mouse was, once both have rested. A Mac that lags gives a wrong one, so what is known of a
// picture changes only when two places agree on another.
void find_hot_spot(const panel::Cursor& c) {
  const uint64_t now = GetTickCount64();
  if (c.x != g_seen_x || c.y != g_seen_y) g_seen_x = c.x, g_seen_y = c.y, g_seen_since = now;
  if (g_pointer_moved || now - g_pointer_moved_at < 400 || now - g_seen_since < 400) return;
  const POINT at{std::lround(g_pointer_x * g_screen_width), std::lround(g_pointer_y * g_screen_height)};
  const int x = at.x - c.x, y = at.y - c.y;
  if (x < 0 || y < 0 || x >= c.shown_width || y >= c.shown_height) return;
  const auto [found, fresh] = g_hots.try_emplace(g_cursor_picture, Hot{x, y, x, y, at});
  Hot& hot = found->second;
  if (fresh || (x == hot.x && y == hot.y)) return;
  if (x != hot.other_x || y != hot.other_y) hot.other_x = x, hot.other_y = y, hot.other_at = at;
  else if (std::abs(at.x - hot.other_at.x) + std::abs(at.y - hot.other_at.y) > 16) hot.x = x, hot.y = y;
}
// Looks at the Mac's pointer, and makes the PC's like it.
void follow_cursor(HWND window) {
  const uint32_t have = g_mac_cursor.version;
  panel::cursor(&g_mac_cursor, have);
  const panel::Cursor& c = g_mac_cursor;
  RECT area;
  if (!c.visible || !c.width || !c.height || c.pixels.size() != size_t{c.width} * c.height || c.shown_width <= 0 ||
      !picture_area(window, &area)) {
    if (c.version != have) show_cursor(window);
    return;
  }
  if (c.version != have || !g_cursor_picture) {
    g_cursor_picture = 0xCBF29CE484222325u ^ c.width;  // FNV-1a
    for (const uint32_t pixel : c.pixels) g_cursor_picture = (g_cursor_picture ^ pixel) * 0x100000001B3u;
  }
  find_hot_spot(c);
  if (const auto found = g_hots.find(g_cursor_picture); found != g_hots.end()) g_hot_x = found->second.x, g_hot_y = found->second.y;
  const double scale = static_cast<double>(area.right - area.left) / g_screen_width;
  const int width = std::clamp(static_cast<int>(std::lround(c.shown_width * scale)), 1, static_cast<int>(panel::kCursorSide));
  const int height = std::clamp(static_cast<int>(std::lround(c.shown_height * scale)), 1, static_cast<int>(panel::kCursorSide));
  const int hot_x = std::min(static_cast<int>(std::lround(g_hot_x * scale)), width - 1);
  const int hot_y = std::min(static_cast<int>(std::lround(g_hot_y * scale)), height - 1);
  if (g_cursor && c.version == have && width == g_cursor_width && std::abs(hot_x - g_cursor_hot_x) < 2 &&
      std::abs(hot_y - g_cursor_hot_y) < 2)
    return;
  const HCURSOR next = make_cursor(c, width, height, hot_x, hot_y);
  if (!next) return;
  const HCURSOR last = g_cursor;
  g_cursor = next;
  g_cursor_width = width;
  g_cursor_hot_x = hot_x;
  g_cursor_hot_y = hot_y;
  show_cursor(window);
  if (last) DestroyCursor(last);
}

// Whatever moves a finger by itself does so here, kStepsPerSecond times a second.
void step(HWND window) {
  if (g_pointer_moved) send_pointer(window);
  if (g_moved) {
    g_moved = false;
    if (g_finger_down && !g_pinch.on) touch_at(window, kMove, g_moved_to);
  }
  if (g_pinch.on) step_pinch();
  if (g_wheel.on) step_wheel();
  if (!g_gesture.empty()) {
    touch(g_gesture.front().phase, 0.5f, g_gesture.front().y);
    g_gesture.pop_front();
  }
  if (!g_finger_down && !busy()) ResetEvent(g_steps);
}
void* give_steps(void*) {
  const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER frequency, now;
  QueryPerformanceFrequency(&frequency);
  const int64_t period = frequency.QuadPart / kStepsPerSecond;
  for (int64_t next = 0;;) {
    WaitForSingleObject(g_steps, INFINITE);
    QueryPerformanceCounter(&now);
    if (next < now.QuadPart) next = now.QuadPart + (next < now.QuadPart - period ? 0 : period);
    LARGE_INTEGER left;
    left.QuadPart = -std::max<int64_t>((next - now.QuadPart) * 10000000 / frequency.QuadPart, 1);
    if (timer && SetWaitableTimer(timer, &left, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep(1);
    next += period;
    if (!g_step_waits.exchange(true)) PostMessageW(g_window, kStepNow, 0, 0);
  }
}
void type(uint32_t usage, bool down) {
  if (down ? g_keys.insert(usage).second : g_keys.erase(usage) != 0)
    panel::send({panel::Event::kKeyboardKey, kKeyboardPage | usage, down, 0, 0});
}
void release_keys() {
  while (!g_keys.empty()) type(*g_keys.begin(), false);
}

uint32_t button_of(WPARAM key) {
  switch (key) {
    case VK_F9: return kPower;
    case VK_PRIOR: return kLouder;
    case VK_NEXT: return kQuieter;
    default: return 0;
  }
}

// Over the whole screen there is no title bar: a small one with its buttons comes down when the
// pointer rests at the middle of the top edge, where a Mac's menu bar has nothing.
constexpr UINT_PTR kBarTimer = 2;
constexpr UINT kBarEvery = 100, kBarAfter = 6, kBarStays = 8;  // ms, and ticks of them
constexpr int kBarButton = 46, kBarHeight = 32;                  // at 96 dpi
enum BarButton { kSmaller, kLarger, kMinimize, kWindowed, kClose, kBarButtons };
HWND g_bar;
int g_bar_hovered = -1;
uint32_t g_at_top, g_away;  // ticks

void set_full_screen(HWND window, bool full);
void change_size(HWND window, int step);

int scaled(HWND window, int size) { return MulDiv(size, static_cast<int>(GetDpiForWindow(window)), 96); }

void hide_bar() {
  if (g_bar) ShowWindow(g_bar, SW_HIDE);
  g_at_top = g_away = 0;
  g_bar_hovered = -1;
}

void draw_bar(HWND bar) {
  constexpr wchar_t kGlyphs[kBarButtons] = {0xE71F, 0xE8A3, 0xE921, 0xE923, 0xE8BB};  // zoom, then a title bar's
  PAINTSTRUCT paint;
  const HDC dc = BeginPaint(bar, &paint);
  const HFONT font = CreateFontW(-scaled(bar, 10), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
  const HGDIOBJ old = SelectObject(dc, font);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  const int width = scaled(bar, kBarButton), height = scaled(bar, kBarHeight);
  for (int i = 0; i < kBarButtons; ++i) {
    RECT at{i * width, 0, (i + 1) * width, height};
    const HBRUSH fill = CreateSolidBrush(i != g_bar_hovered ? RGB(32, 32, 32) : i == kClose ? RGB(196, 43, 28) : RGB(70, 70, 70));
    FillRect(dc, &at, fill);
    DeleteObject(fill);
    DrawTextW(dc, &kGlyphs[i], 1, &at, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
  }
  SelectObject(dc, old);
  DeleteObject(font);
  EndPaint(bar, &paint);
}

LRESULT CALLBACK handle_bar(HWND bar, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;  // the keys stay the Mac's
    case WM_MOUSEMOVE:
      if (const int over = GET_X_LPARAM(l) / scaled(bar, kBarButton); over != g_bar_hovered) {
        g_bar_hovered = over;
        InvalidateRect(bar, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONUP: {
      const HWND window = GetWindow(bar, GW_OWNER);
      const int over = GET_X_LPARAM(l) / scaled(bar, kBarButton);
      if (over == kSmaller || over == kLarger) return change_size(window, over == kSmaller ? -1 : 1), 0;  // it stays
      hide_bar();
      if (over == kMinimize) ShowWindow(window, SW_MINIMIZE);
      else if (over == kWindowed) set_full_screen(window, false);
      else if (over == kClose) PostMessageW(window, WM_CLOSE, 0, 0);
      return 0;
    }
    case WM_PAINT: draw_bar(bar); return 0;
    default: return DefWindowProcW(bar, message, w, l);
  }
}

// A window of a program that did not have the keys cannot take them, and the task bar then stays
// over the whole screen. Windows allows it when the app was just used; else it is held on top.
void take_front(HWND window) {
  if (SetForegroundWindow(window) && GetForegroundWindow() == window) return;
  g_front_then = GetForegroundWindow();
  g_held_on_top = SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE) != 0;
}
void let_go_of_top(HWND window) {
  if (!g_held_on_top) return;
  g_held_on_top = false;
  SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// Every kBarEvery ms over the whole screen: whether the bar is to come or to go.
void watch_bar(HWND window) {
  POINT at;
  RECT all;
  if (!GetCursorPos(&at) || !GetWindowRect(window, &all)) return;
  const HWND in_front = GetForegroundWindow();
  const bool front = in_front == window;
  // Another window came in front, or this one was clicked: an ordinary window again.
  if (g_held_on_top && in_front && in_front != g_front_then) let_go_of_top(window);
  if (g_bar && IsWindowVisible(g_bar)) {
    RECT near_bar;
    GetWindowRect(g_bar, &near_bar);
    InflateRect(&near_bar, scaled(window, 16), scaled(window, 16));
    if (front && PtInRect(&near_bar, at)) g_away = 0;
    else if (++g_away >= kBarStays) hide_bar();
    return;
  }
  const LONG middle = (all.left + all.right) / 2, reach = (all.right - all.left) / 8;
  const bool there = front && at.y <= all.top + 1 && std::abs(at.x - middle) <= reach && GetKeyState(VK_LBUTTON) >= 0;
  g_at_top = there ? g_at_top + 1 : 0;
  if (g_at_top < kBarAfter) return;
  if (!g_bar) {
    WNDCLASSW kind{};
    kind.lpfnWndProc = handle_bar;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    kind.lpszClassName = L"iBolo64Bar";
    RegisterClassW(&kind);
    g_bar = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kind.lpszClassName, nullptr, WS_POPUP, 0, 0, 0, 0, window, nullptr,
                            kind.hInstance, nullptr);
  }
  const int width = scaled(window, kBarButton) * kBarButtons;
  SetWindowPos(g_bar, HWND_TOP, middle - width / 2, all.top, width, scaled(window, kBarHeight), SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// Over the whole screen it is on, the task bar included, or back to where it was.
void set_full_screen(HWND window, bool full) {
  if (full == g_full_screen) return;
  const LONG style = GetWindowLongW(window, GWL_STYLE);
  if (full) {
    MONITORINFO monitor{};
    monitor.cbSize = sizeof monitor;
    g_windowed.length = sizeof g_windowed;
    if (!GetWindowPlacement(window, &g_windowed) || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor)) return;
    g_full_screen = true;
    // The system menu and the minimize box are not drawn; the task bar's button needs them.
    SetWindowLongW(window, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX);
    const RECT& r = monitor.rcMonitor;
    SetWindowPos(window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED | SWP_NOACTIVATE);
    SetTimer(window, kBarTimer, kBarEvery, nullptr);
    return;
  }
  g_full_screen = false;
  KillTimer(window, kBarTimer);
  let_go_of_top(window);
  hide_bar();
  SetWindowLongW(window, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
  // A window that was not shown yet would stay hidden.
  if (g_windowed.showCmd != SW_SHOWMAXIMIZED) g_windowed.showCmd = SW_SHOWNORMAL;
  if (!IsWindowVisible(window)) g_windowed.showCmd = SW_HIDE;
  SetWindowPlacement(window, &g_windowed);
  SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}
// Its screen's size may have changed, or it was moved to another one.
void refit_full_screen(HWND window) {
  MONITORINFO monitor{};
  monitor.cbSize = sizeof monitor;
  if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor)) return;
  const RECT& r = monitor.rcMonitor;
  SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

void show(HWND window) {
  if (!g_options.window || IsWindowVisible(window)) return;
  ShowWindow(window, g_full_screen ? SW_SHOW : SW_SHOWNOACTIVATE);
  if (g_full_screen) take_front(window);  // at once, to cover the task bar
}

void key_of_mac(HWND window, UINT message, WPARAM w, LPARAM l) {
  const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN, extended = l >> 24 & 1;
  if (down && l & 1 << 30) return;  // macOS repeats keys itself
  // AltGr comes as a left Ctrl, which no one pressed, and the right Alt at the same moment.
  if (w == VK_CONTROL && !extended) {
    MSG next;
    if (PeekMessageW(&next, window, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE) && next.wParam == VK_MENU && next.lParam & 1 << 24 &&
        next.time == static_cast<DWORD>(GetMessageTime()))
      return;
  }
  // Every key is the keyboard's, placed as for iOS: Ctrl is Command and Alt is Option.
  if (const uint32_t usage = pc_keys::usage_of(l >> 16 & 0xFF, extended)) type(usage, down);
}

// The graphics device's part of the window goes where the picture is.
void place_picture(HWND window) {
  RECT area;
  if (g_gpu_area && picture_area(window, &area)) {
    MoveWindow(g_gpu_area, area.left, area.top, area.right - area.left, area.bottom - area.top, FALSE);
    gpu_host::resized();
  }
  InvalidateRect(window, nullptr, FALSE);
}

// The percent of the window's pixels that a point of the Mac covers: the choice, or Windows's.
unsigned size_of_things(HWND window) {
  const unsigned chosen = mac_display::read(g_options.root);
  return chosen ? chosen : static_cast<unsigned>(MulDiv(100, static_cast<int>(GetDpiForWindow(window)), 96));
}

// The size of the window's inside and the points to have across it, for the helper in a Mac
// (ikernel/mac_helper.h), which gives its screen that shape and size.
void tell_size(HWND window) {
  constexpr int kTries = 10;
  RECT area;
  if (g_options.shared.empty() || IsIconic(window) || !GetClientRect(window, &area) || !area.right || !area.bottom) return;
  const long points = std::max(kPointsLeast, area.right * 100 / static_cast<long>(size_of_things(window)));
  const std::string said = std::to_string(area.right) + "x" + std::to_string(area.bottom) + " " + std::to_string(points);
  if (said == g_told) return;
  const std::wstring file = g_options.shared + L"\\window", part = file + L".new";
  const HANDLE handle = CreateFileW(part.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return;
  DWORD done = 0;
  const bool written = WriteFile(handle, said.data(), static_cast<DWORD>(said.size()), &done, nullptr);
  CloseHandle(handle);
  for (int i = 0; written && i < kTries; ++i) {
    if (MoveFileExW(part.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      g_told = said;
      return;
    }
    Sleep(10);  // the helper is reading it
  }
}

// One step smaller (-1) or larger (1), or as in Windows (0). A step that this window cannot show is
// not taken.
void change_size(HWND window, int step) {
  RECT area;
  if (g_options.root.empty() || !GetClientRect(window, &area) || !area.right) return;
  unsigned percent = 0;
  if (step) {
    // From all the pixels of the screen as points, to the fewest points.
    const unsigned least = area.right * 100 / g_width, most = std::max<unsigned>(least, area.right * 100 / kPointsLeast);
    const unsigned now = std::clamp(size_of_things(window), least, most);
    if (step < 0 ? now <= least : now >= most) return;
    for (const unsigned size : mac_display::kSizes)
      if (step < 0 ? size < now : size > now) {
        percent = size;
        if (step > 0) break;  // the first above; below, the last one
      }
    if (!percent) return;
  }
  mac_display::write(g_options.root, percent);
  tell_size(window);
}

// The shape of a Mac's picture: what its helper last said, for as long as it goes on saying it.
void look_at_screen(HWND window) {
  constexpr uint64_t kForgotten = 60ull * 10'000'000;  // of FILETIME
  const auto ticks = [](const FILETIME& t) { return uint64_t{t.dwHighDateTime} << 32 | t.dwLowDateTime; };
  const std::wstring file = g_options.shared + L"\\screen";
  uint32_t width = g_width, height = g_height;
  WIN32_FILE_ATTRIBUTE_DATA about{};
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &about) && ticks(now) < ticks(about.ftLastWriteTime) + kForgotten) {
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return;
    char said[32] = {};
    DWORD done = 0;
    const bool read = ReadFile(handle, said, sizeof said - 1, &done, nullptr);
    CloseHandle(handle);
    if (!read || sscanf(said, "%ux%u", &width, &height) != 2 || width < 320 || height < 320) return;
  }
  if (width == g_screen_width && height == g_screen_height) return;
  g_screen_width = width;
  g_screen_height = height;
  place_picture(window);
}

// What of the window's messages is a Mac's alone. False: as for a phone.
bool handle_mac(HWND window, UINT message, WPARAM w, LPARAM l, LRESULT* result) {
  *result = 0;
  switch (message) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
      if (w == VK_F4 && message == WM_SYSKEYDOWN) return false;  // closes the window
      // F11 goes over the whole screen and back. Ctrl+F11 is the Mac's F11: its Ctrl, which the
      // Mac has as Command or Control already, is let go of first.
      if (w == VK_F11) {
        const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN, again = down && (l & 1 << 30);
        if (down && !again) {
          g_f11_of_mac = GetKeyState(VK_CONTROL) < 0;
          if (g_f11_of_mac) type(kLeftCtrl, false), type(kRightCtrl, false);
          else set_full_screen(window, !g_full_screen);
        }
        if (!g_f11_of_mac) return true;
      }
      key_of_mac(window, message, w, l);
      return true;
    case WM_TIMER:
      if (w == kScreenTimer) {
        look_at_screen(window);
        if (!g_sizing) tell_size(window);  // the chosen size of things may be another
        return true;
      }
      if (w != kBarTimer) break;
      watch_bar(window);
      return true;
    case WM_ENTERSIZEMOVE: g_sizing = true; return false;
    case WM_EXITSIZEMOVE:
      g_sizing = false;
      tell_size(window);
      return false;
    case WM_SIZE:
      if (!g_sizing) tell_size(window);  // not at every step of a drag
      return false;
    case WM_DISPLAYCHANGE:
      if (g_full_screen) refit_full_screen(window);
      return false;
    case WM_SYSCOMMAND:
      switch (w & 0xFFF0) {
        case kMenuSmaller: change_size(window, -1); return true;
        case kMenuLarger: change_size(window, 1); return true;
        case kMenuAsWindows: change_size(window, 0); return true;
        default: return (w & 0xFFF0) == SC_KEYMENU;  // Alt is for the Mac, not for a menu
      }
    case WM_RBUTTONUP: case WM_MBUTTONUP:
      if (!g_options.mouse) return true;  // no home gesture and no list of apps
      break;
    case WM_MOUSEWHEEL:
      panel::send({panel::Event::kWheel, 0, 0, 0, static_cast<float>(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA});
      return true;
    case WM_MOUSEHWHEEL:
      panel::send({panel::Event::kWheel, 0, 0, -static_cast<float>(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA, 0});
      return true;
    default: break;
  }
  if (!g_options.mouse) return false;  // the left button is a finger, and the PC's arrow stays
  const bool other = HIWORD(w) == XBUTTON2;  // of the X button messages
  switch (message) {
    case WM_LBUTTONDOWN: press_buttons(window, g_buttons | 1, l); return true;
    case WM_LBUTTONUP: press_buttons(window, g_buttons & ~1u, l); return true;
    case WM_RBUTTONDOWN: press_buttons(window, g_buttons | 2, l); return true;
    case WM_RBUTTONUP: press_buttons(window, g_buttons & ~2u, l); return true;
    case WM_MBUTTONDOWN: press_buttons(window, g_buttons | 4, l); return true;
    case WM_MBUTTONUP: press_buttons(window, g_buttons & ~4u, l); return true;
    case WM_XBUTTONDOWN: press_buttons(window, g_buttons | (other ? 16u : 8u), l); *result = TRUE; return true;
    case WM_XBUTTONUP: press_buttons(window, g_buttons & ~(other ? 16u : 8u), l); *result = TRUE; return true;
    case WM_MOUSEMOVE: point_at(l); return true;
    case WM_CAPTURECHANGED:
      if (reinterpret_cast<HWND>(l) != window) release_buttons(window);
      return true;
    case WM_KILLFOCUS: release_buttons(window); return false;
    case WM_SETCURSOR:
      if (LOWORD(l) != HTCLIENT || !show_cursor(window)) return false;
      *result = TRUE;
      return true;
    case WM_TIMER: follow_cursor(window); return true;
    default: return false;
  }
}

LRESULT CALLBACK handle(HWND window, UINT message, WPARAM w, LPARAM l) {
  if (g_options.mac) {
    LRESULT result;
    if (handle_mac(window, message, w, l, &result)) return result;
  }
  switch (message) {
    case kNewPicture:
      show(window);
      // Not sooner: with the first picture the memory of the panel is there, the Mac's pointer with it.
      if (g_options.mouse && !g_follows) g_follows = SetTimer(window, 1, 30, nullptr) != 0;
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    case kGpuArea:
      ShowWindow(g_gpu_area, w ? SW_SHOWNA : SW_HIDE);
      if (w) show(window);
      return 0;
    case WM_PAINT: draw(window); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: place_picture(window); return 0;
    case WM_DPICHANGED: {
      if (g_full_screen) {
        refit_full_screen(window);
        return 0;
      }
      const RECT& to = *reinterpret_cast<const RECT*>(l);
      SetWindowPos(window, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_LBUTTONDOWN:
      end_wheel();
      if (busy()) return 0;
      SetCapture(window);
      g_finger_down = true;
      g_moved = false;
      touch_at(window, kDown, l);
      start_steps();
      return 0;
    case WM_MOUSEMOVE:
      g_moved = true;
      g_moved_to = l;
      return 0;
    case WM_LBUTTONUP:
      if (!g_finger_down) return 0;
      g_finger_down = false;
      if (g_pinch.on) {
        end_pinch();
      } else {
        if (g_moved) touch_at(window, kMove, l);  // apps do not draw to where a finger is lifted
        touch_at(window, kUp, l);
      }
      ReleaseCapture();
      return 0;
    case WM_RBUTTONUP: go_home(); return 0;
    case WM_MBUTTONUP: show_apps(); return 0;
    case WM_MOUSEWHEEL:
      if (g_finger_down) pinch(GET_WHEEL_DELTA_WPARAM(w), GET_KEYSTATE_WPARAM(w) & MK_SHIFT);
      else wheel(window, GET_WHEEL_DELTA_WPARAM(w), l);
      return 0;
    case WM_SETFOCUS: clipboard_host::in_front(); return 0;
    case WM_KILLFOCUS: release_keys(); return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: {
      if (w == VK_F4 && message == WM_SYSKEYDOWN) break;  // closes the window
      const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN, again = down && (l & 1 << 30);
      if (again) return 0;  // iOS repeats keys itself
      if (const uint32_t button = button_of(w)) {
        panel::send({panel::Event::kKey, button, down, 0, 0});
      } else if (w == VK_ESCAPE) {
        if (down) go_home();
      } else if (w == VK_F8) {
        if (down) show_apps();
      } else if (const uint32_t usage = pc_keys::usage_of(l >> 16 & 0xFF, l >> 24 & 1)) {
        type(usage, down);
      }
      return 0;
    }
    case kStepNow:
      g_step_waits = false;
      step(window);
      return 0;
    case WM_CLOSE:
      logf("ikernel: the window was closed");
      ShowWindow(window, SW_HIDE);
      g_closing();
      // Not ExitProcess: the graphics library still has threads, which its destructors do not expect.
      TerminateProcess(GetCurrentProcess(), 0);
    default: break;
  }
  return DefWindowProcW(window, message, w, l);
}

void* run_window(void* made) {
  WNDCLASSW kind{};
  kind.lpfnWndProc = handle;
  kind.hInstance = GetModuleHandleW(nullptr);
  kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  kind.hIcon = LoadIconW(kind.hInstance, MAKEINTRESOURCEW(1));
  kind.lpszClassName = L"iBolo64Panel";
  RegisterClassW(&kind);
  RECT work;
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const double shape = static_cast<double>(g_width) / g_height;
  const int height = (work.bottom - work.top) * 85 / 100;
  RECT frame{0, 0, static_cast<LONG>(height * shape), height};
  constexpr DWORD kStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, GetDpiForSystem());
  const std::wstring title = g_options.name.empty() ? L"iBolo64" : g_options.name + L" - iBolo64";
  g_window = CreateWindowW(kind.lpszClassName, title.c_str(), kStyle, CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left,
                           frame.bottom - frame.top, nullptr, nullptr, kind.hInstance, nullptr);
  if (g_window && !g_options.root.empty()) {
    const HMENU menu = GetSystemMenu(g_window, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuSmaller, L"Smaller items");
    AppendMenuW(menu, MF_STRING, kMenuLarger, L"Larger items");
    AppendMenuW(menu, MF_STRING, kMenuAsWindows, L"Size as in Windows");
  }
  if (g_window && g_options.full_screen) set_full_screen(g_window, true);
  WNDCLASSW inner{};
  inner.lpfnWndProc = DefWindowProcW;
  inner.hInstance = kind.hInstance;
  inner.lpszClassName = L"iBolo64Screen";
  RegisterClassW(&inner);
  RECT area;
  // Disabled, so that the pointer is the outer window's.
  if (g_window && picture_area(g_window, &area))
    g_gpu_area = CreateWindowW(inner.lpszClassName, nullptr, WS_CHILD | WS_DISABLED, area.left, area.top,
                               area.right - area.left, area.bottom - area.top, g_window, nullptr, kind.hInstance, nullptr);
  if (!g_gpu_area) logf("ikernel: no window (error %lu)", GetLastError());
  else ImmAssociateContextEx(g_window, nullptr, 0);  // keys come as they are; the system has its own input methods
  SetEvent(made);
  if (!g_gpu_area) return nullptr;
  if (!g_options.shared.empty()) {
    tell_size(g_window);
    SetTimer(g_window, kScreenTimer, kScreenEvery, nullptr);
  }
  for (MSG message; GetMessageW(&message, nullptr, 0, 0) > 0;) DispatchMessageW(&message);
  return nullptr;
}

void* watch(void*) {
  bool shown = false;
  for (uint32_t seen = 0;;) {
    panel::wait_change(&seen);
    panel::Frame next;
    if (!panel::copy(&next)) continue;
    if (!shown) logf("ikernel: the screen has its first picture, %u by %u", next.width, next.height);
    EnterCriticalSection(&g_lock);
    std::swap(g_frame, next);
    LeaveCriticalSection(&g_lock);
    shown = true;
    PostMessageW(g_window, kNewPicture, 0, 0);
  }
}

}  // namespace

bool start(const Options& options, void (*closing)(), uint32_t width, uint32_t height) {
  g_options = options;
  g_closing = closing;
  g_width = g_screen_width = width;
  g_height = g_screen_height = height;
  // Of the whole process: the thread that draws for the GPU asks for the size of the window too,
  // and would get it in points, from which Windows then enlarges the picture.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  InitializeCriticalSection(&g_lock);
  const HANDLE made = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_steps = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!made || !g_steps || !idroid::start_kernel_thread(run_window, made) || !idroid::start_kernel_thread(give_steps)) return false;
  WaitForSingleObject(made, INFINITE);
  CloseHandle(made);
  return g_gpu_area != nullptr;
}

HWND window() { return g_window; }
HWND gpu_area() { return g_gpu_area; }
void show_gpu_area(bool on) { PostMessageW(g_window, kGpuArea, on, 0); }

bool show_pictures() { return idroid::start_kernel_thread(watch); }

}  // namespace idw::panel_window
