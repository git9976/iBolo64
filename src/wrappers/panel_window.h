// SPDX-License-Identifier: GPL-3.0-or-later

// The window with the phone's screen, in the session's host.
//
// The left mouse button is a finger, which starts at the edge when it is pressed near the bottom.
// The wheel scrolls. Escape or the right button goes home, F7 turns the phone on its side and back, F8
// shows the open apps, F9 is the side button, Page Up and Page Down are the volume. Every other key is
// the keyboard's.
#pragma once
#include <cstdint>
#include <string>

#include "xnu/panel.h"

struct HWND__;

namespace idw::panel_window {

struct Options {
  bool window = true;
  std::wstring name;  // of the system, for the title; empty: none
};

// Makes the window, which is shown from the first picture on, for a panel of that size. Closing it
// ends the session, after a call of `closing`.
bool start(const Options& options, void (*closing)(), uint32_t width, uint32_t height);

HWND__* window();

// The part of it that the graphics device draws in; to be shown while its pictures are the screen's.
HWND__* gpu_area();
void show_gpu_area(bool on);

// Turns the phone on its side, its top to the left, or back. The panel itself stays as it is: these two
// turn its picture to how the window shows it, and a place in that picture to the panel's.
void rotate();
idroid::panel::Frame as_shown(idroid::panel::Frame frame);
void to_panel(float* x, float* y);

// The processor's pictures, once panel::init() was called.
bool show_pictures();

}  // namespace idw::panel_window
