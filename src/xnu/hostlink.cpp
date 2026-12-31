// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's panel (panel.h) and one keyboard, the host's. There are no sensors, mice or gamepads.
// The keyboard is attached with the first key pressed on it: while there is one, UIKit looks for the
// view to focus at every change of the screen, and does not show the keyboard for the fingers.
#include "kernel/hostlink.h"

#include <atomic>

#include "identity.h"
#include "iokit_host.h"
#include "panel.h"

namespace idroid::hostlink {

int g_refresh_hz = 60;
DeviceInfo boot_mice[kMice], boot_gamepads[kGamepads];

namespace {

constexpr uint32_t kPresent = 1, kUsb = 8, kModifiers = 0xFF00, kCapsLock = 1 << 16;
constexpr DeviceInfo kKeyboard{0x05AC, 0x0250, kPresent | kUsb | kModifiers | kCapsLock, "6D9A4C52-1B7E-4A63-8F0D-2C5E7B91A304", "Keyboard"};

std::atomic<InputSink> g_sink;
std::atomic<bool (*)(Picture*)> g_lock_picture;
std::atomic<void (*)()> g_unlock_picture;

void copy_picture() {
  const auto lock = g_lock_picture.load();
  Picture p;
  if (!lock || !lock(&p)) return;
  panel::show(p.pixels, p.width, p.height, p.bytes_per_row, p.rgba16f);
  g_unlock_picture.load()();
}

void* take_input(void*) {
  constexpr int kWindow = 1;
  bool attached = false;
  for (uint32_t seen = panel::latest_event();;)
    for (const panel::Event& e : panel::receive(&seen)) {
      if (e.kind == panel::Event::kRefresh) {
        copy_picture();
        panel::refreshed();
        continue;
      }
      Input in{};
      // A Mac's keyboard is built in: its keys go the way of the buttons.
      in.kind = e.kind == panel::Event::kTouch     ? Input::kTouch
                : e.kind == panel::Event::kPointer ? Input::kPointer
                : e.kind == panel::Event::kWheel   ? Input::kWheel
                : e.kind == panel::Event::kKey || identity::mac() ? Input::kKey
                                                                  : Input::kKeyboardKey;
      in.source = kWindow;
      in.a = e.a;
      in.b = e.b;
      in.x = e.x;
      in.y = e.y;
      const InputSink sink = g_sink.load();
      if (!sink) continue;
      if (in.kind == Input::kKeyboardKey && !attached) {
        Input attach{};
        attach.kind = Input::kKeyboard;
        attach.source = kWindow;
        attach.device = &kKeyboard;
        sink(attach);
        attached = true;
      }
      sink(in);
    }
}

}  // namespace

DeviceInfo boot_keyboards[kKeyboards];

void start() {
  static std::atomic<bool> started;
  pthread_t thread;
  if (!started.exchange(true)) create_host_thread(&thread, nullptr, take_input, nullptr);
}
void set_input_sink(InputSink sink) { g_sink = sink; }
void keyboard_leds(unsigned, int, uint32_t) {}

void power(bool on) { panel::power(on); }
void brightness(uint32_t) {}
void set_scanout(bool (*lock)(Picture*), void (*unlock)()) {
  g_unlock_picture = unlock;
  g_lock_picture = lock;
}
void changed(bool on_gpu) {
  if (!on_gpu) copy_picture();
}
void color_matrix(const float*) {}
// The Mac's pointer. Follows iDroid's kernel/hostlink.cpp.
void cursor_image(uint32_t width, uint32_t height, const uint8_t* rgba) { panel::cursor_image(width, height, rgba); }
void cursor_pos(int32_t x, int32_t y, uint32_t width, uint32_t height, uint32_t, uint32_t, bool visible) {
  panel::cursor_at(x, y, width, height, visible);
}

void sensor_interval(Sensor, uint32_t) {}
bool sensor_interval_of(Sensor, uint32_t*) { return false; }

void gamepad_owner(unsigned, int, uint32_t) {}
void gamepad_color(unsigned, uint32_t) {}
void gamepad_motion(unsigned, bool) {}
void gamepad_motor(unsigned, uint32_t) {}
void player_light(unsigned, uint32_t, uint32_t) {}

}  // namespace idroid::hostlink
