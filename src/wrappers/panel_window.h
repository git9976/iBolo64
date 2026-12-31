// SPDX-License-Identifier: GPL-3.0-or-later

// The window with the phone's screen, in the session's host.
//
// The left mouse button is a finger, which starts at the edge when it is pressed near the bottom.
// The wheel scrolls. Escape or the right button goes home, F8 shows the open apps, F9 is the side
// button, Page Up and Page Down are the volume. Every other key is the keyboard's.
//
// Of a Mac every key is the keyboard's (Ctrl is Command, Alt is Option). The mouse is the Mac's
// pointer, and looks like it over the window; or else the left button is a finger on its screen, and
// the mouse stays the PC's. F11 toggles full screen; Ctrl+F11 is the Mac's F11. A Mac's screen
// takes the shape of the window.
#pragma once
#include <cstdint>
#include <string>

struct HWND__;

namespace idw::panel_window {

struct Options {
  bool window = true;
  std::wstring name;  // of the system, for the title; empty: none
  bool mac = false;   // the system is macOS
  bool mouse = false;  // a Mac's pointer follows the mouse
  bool full_screen = false;  // a Mac's window starts over the whole screen
  std::wstring shared;       // of a Mac: the folder of its helper, which hears the window's size there
  std::wstring root;         // of a Mac with a helper: the choice of the size of things is beside it
};

// Makes the window, which is shown from the first picture on, for a panel of that size. Closing it
// ends the session, after a call of `closing`.
bool start(const Options& options, void (*closing)(), uint32_t width, uint32_t height);

HWND__* window();

// The part of it that the graphics device draws in; to be shown while its pictures are the screen's.
HWND__* gpu_area();
void show_gpu_area(bool on);

// The processor's pictures, once panel::init() was called.
bool show_pictures();

}  // namespace idw::panel_window
