// SPDX-License-Identifier: GPL-3.0-or-later

// The graphics device, in the session's host: ikernel-gpu.dll beside the program holds it and
// answers the guests' processes (third_party/idroid/gpu/host).
#pragma once
#include <cstdint>

#include "xnu/gpu.h"

struct HWND__;

namespace idw::gpu_host {

// Makes the device, which draws the screen in `window`. `show` is told when there is a picture of
// its own to see and when there is not. False: the system draws with the processor.
bool start(HWND__* window, void (*show)(bool on), uint32_t width, uint32_t height, bool verbose, idroid::gpu::Device* out);
void resized(bool sideways);  // the window was; whether it shows the phone on its side
void stop();                  // before the process ends

}  // namespace idw::gpu_host
