// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/panel_window.h"

#include <windows.h>
#include <windowsx.h>
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <set>
#include <utility>

#include "base/log.h"
#include "wrappers/clipboard_host.h"
#include "wrappers/gpu_host.h"
#include "wrappers/pc_keys.h"
#include "xnu/panel.h"
#include "xnu/signals.h"

namespace idw::panel_window {
namespace {

namespace panel = idroid::panel;

constexpr UINT kNewPicture = WM_APP, kGpuArea = WM_APP + 1, kStepNow = WM_APP + 2, kRotate = WM_APP + 3;
constexpr int kStepsPerSecond = 120;  // as a phone looks for fingers
constexpr float kBottom = 0.998f;
constexpr uint32_t kKeyboardPage = 7 << 16;
constexpr uint32_t kDown = 0, kMove = 1, kUp = 2, kCancel = 3;
constexpr uint32_t kConsumer = 0x0C << 16, kPower = kConsumer | 0x30, kHome = kConsumer | 0x40, kLouder = kConsumer | 0xE9, kQuieter = kConsumer | 0xEA;

Options g_options;
void (*g_closing)();
CRITICAL_SECTION g_lock;  // of g_frame
panel::Frame g_frame;
uint32_t g_width, g_height;  // the panel's
std::atomic<bool> g_sideways;  // the phone lies on its side
HWND g_window, g_gpu_area;
bool g_finger_down;
float g_finger_x, g_finger_y;
// Two fingers around the pointer, moved apart or together by the wheel while the button is held.
struct Pinch {
  bool on, upright;
  float apart, wanted;  // in widths of the phone
} g_pinch;
enum Step { kPress, kLetGo, kWait };
std::deque<Step> g_presses;  // of the Home button, still to come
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

BITMAPINFO describe(const panel::Frame& frame) {
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof info.bmiHeader;
  info.bmiHeader.biWidth = static_cast<LONG>(frame.width);
  info.bmiHeader.biHeight = -static_cast<LONG>(frame.height);
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  return info;
}

// The picture's width in heights.
double shape() {
  const double upright = static_cast<double>(g_width) / g_height;
  return g_sideways ? 1 / upright : upright;
}
// Where the picture is in the window: as large as fits, in its own shape. False: nowhere.
bool picture_area(HWND window, RECT* out) {
  RECT area;
  if (!GetClientRect(window, &area) || !area.right || !area.bottom) return false;
  LONG width = area.right, height = area.bottom;
  if (width > height * shape() + 1) width = static_cast<LONG>(height * shape());
  else if (height > width / shape() + 1) height = static_cast<LONG>(width / shape());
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
    panel::Frame turned;
    if (g_sideways) turned = as_shown(g_frame);
    const panel::Frame& frame = g_sideways ? turned : g_frame;
    const BITMAPINFO info = describe(frame);
    SetStretchBltMode(dc, HALFTONE);
    StretchDIBits(dc, area.left, area.top, area.right - area.left, area.bottom - area.top, 0, 0, static_cast<int>(frame.width),
                  static_cast<int>(frame.height), frame.pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    ExcludeClipRect(dc, area.left, area.top, area.right, area.bottom);
  }
  FillRect(dc, &whole, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
  LeaveCriticalSection(&g_lock);
  EndPaint(window, &paint);
}

// At a place of the picture, as all of the below.
void touch(uint32_t phase, float x, float y, uint32_t finger = 0) {
  to_panel(&x, &y);
  panel::send({panel::Event::kTouch, finger, phase, std::clamp(x, 0.0f, 1.0f), std::clamp(y, 0.0f, 1.0f)});
}
void touch_at(HWND window, uint32_t phase, LPARAM where) {
  const float edge = g_sideways ? 0.946f : 0.965f;  // the home indicator is below it
  float x, y;
  if (!place_of(window, {GET_X_LPARAM(where), GET_Y_LPARAM(where)}, &x, &y)) return;
  g_finger_x = x;
  g_finger_y = phase == kDown && y > edge ? kBottom : y;
  touch(phase, g_finger_x, g_finger_y);
}

bool busy() { return g_finger_down || g_wheel.on || !g_presses.empty(); }
void start_steps() { SetEvent(g_steps); }

// The Home button, pressed once or twice: a swipe would have to begin at another edge in the apps that do
// not turn with the phone.
void press_home(int times) {
  constexpr int kHeld = 10, kBetween = 12;  // steps
  if (busy()) return;
  for (int i = 0; i < times; ++i) {
    g_presses.push_back(kPress);
    g_presses.insert(g_presses.end(), kHeld, kWait);
    g_presses.push_back(kLetGo);
    g_presses.insert(g_presses.end(), kBetween, kWait);
  }
  start_steps();
}
void go_home() { press_home(1); }
void show_apps() { press_home(2); }

void pinch_fingers(uint32_t phase) {
  const float half = g_pinch.apart / 2;
  const float dx = g_pinch.upright ? 0 : half * std::min(1.0f, static_cast<float>(1 / shape()));
  const float dy = g_pinch.upright ? half * std::min(1.0f, static_cast<float>(shape())) : 0;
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
  if (g_finger_down || !g_presses.empty()) return;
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

// Whatever moves a finger by itself does so here, kStepsPerSecond times a second.
void step(HWND window) {
  if (g_moved) {
    g_moved = false;
    if (g_finger_down && !g_pinch.on) touch_at(window, kMove, g_moved_to);
  }
  if (g_pinch.on) step_pinch();
  if (g_wheel.on) step_wheel();
  if (!g_presses.empty()) {
    const Step now = g_presses.front();
    g_presses.pop_front();
    if (now != kWait) panel::send({panel::Event::kKey, kHome, now == kPress, 0, 0});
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

void show(HWND window) {
  if (g_options.window && !IsWindowVisible(window)) ShowWindow(window, SW_SHOWNOACTIVATE);
}

void lay_out(HWND window) {
  RECT area;
  if (g_gpu_area && picture_area(window, &area)) {
    MoveWindow(g_gpu_area, area.left, area.top, area.right - area.left, area.bottom - area.top, FALSE);
    gpu_host::resized(g_sideways);
  }
  InvalidateRect(window, nullptr, FALSE);
}

void turn(HWND window) {
  if (busy()) return;
  g_sideways = !g_sideways;
  panel::send({panel::Event::kTurn, g_sideways, 0, 0, 0});
  RECT inner, outer;
  MONITORINFO monitor{};
  monitor.cbSize = sizeof monitor;
  if (!IsZoomed(window) && !IsIconic(window) && GetClientRect(window, &inner) && GetWindowRect(window, &outer) &&
      GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
    // The window lies down too, around its middle, and stays on the screen.
    const RECT& work = monitor.rcWork;
    const LONG across = outer.right - outer.left - inner.right, down = outer.bottom - outer.top - inner.bottom;  // the frame
    const double share = std::min({1.0, static_cast<double>(work.right - work.left - across) / inner.bottom,
                                   static_cast<double>(work.bottom - work.top - down) / inner.right});
    const LONG width = static_cast<LONG>(inner.bottom * share) + across, height = static_cast<LONG>(inner.right * share) + down;
    const LONG left = std::max(work.left, std::min((outer.left + outer.right - width) / 2, work.right - width));
    const LONG top = std::max(work.top, std::min((outer.top + outer.bottom - height) / 2, work.bottom - height));
    SetWindowPos(window, nullptr, left, top, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
  }
  lay_out(window);
}

LRESULT CALLBACK handle(HWND window, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
    case kNewPicture:
      show(window);
      InvalidateRect(window, nullptr, FALSE);
      return 0;
    case kGpuArea:
      ShowWindow(g_gpu_area, w ? SW_SHOWNA : SW_HIDE);
      if (w) show(window);
      return 0;
    case WM_PAINT: draw(window); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: lay_out(window); return 0;
    case kRotate: turn(window); return 0;
    case WM_DPICHANGED: {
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
      } else if (w == VK_F7) {
        if (down) turn(window);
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
  const int height = (work.bottom - work.top) * 85 / 100;
  RECT frame{0, 0, static_cast<LONG>(height * shape()), height};
  constexpr DWORD kStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, GetDpiForSystem());
  const std::wstring title = g_options.name.empty() ? L"iBolo64" : g_options.name + L" - iBolo64";
  g_window = CreateWindowW(kind.lpszClassName, title.c_str(), kStyle, CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left,
                           frame.bottom - frame.top, nullptr, nullptr, kind.hInstance, nullptr);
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
  else ImmAssociateContextEx(g_window, nullptr, 0);  // keys come as they are; iOS has its own input methods
  SetEvent(made);
  if (!g_gpu_area) return nullptr;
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
  g_width = width;
  g_height = height;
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

void rotate() { SendMessageW(g_window, kRotate, 0, 0); }
panel::Frame as_shown(panel::Frame frame) {
  if (!g_sideways) return frame;
  panel::Frame out{frame.height, frame.width, std::vector<uint32_t>(frame.pixels.size())};
  for (uint32_t y = 0; y < out.height; ++y)
    for (uint32_t x = 0; x < out.width; ++x) out.pixels[y * out.width + x] = frame.pixels[x * frame.width + frame.width - 1 - y];
  return out;
}
void to_panel(float* x, float* y) {
  if (g_sideways) *x = 1 - std::exchange(*y, *x);
}

bool show_pictures() { return idroid::start_kernel_thread(watch); }

}  // namespace idw::panel_window
