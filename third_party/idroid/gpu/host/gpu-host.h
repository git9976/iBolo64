// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU's host as a library of its own (ikernel-gpu.dll), which the session's first process
// loads: only that process holds the device, and the guests' processes call it through a pipe
// (kernel/gpu_link.h).
#pragma once
#include <windows.h>

#include <stdint.h>

struct IkernelGpuOptions {
  const wchar_t* pipe;  // the name to answer at
  HWND window;          // what the phone's screen is drawn in; shown and hidden through `show`
  void (*show)(bool on);
  uint32_t width, height;  // the panel's
  uint64_t surface_ram_bytes;
  bool verbose;
};
// Handles of this process, which its other processes duplicate, and the device record.
struct IkernelGpuDevice {
  const uint8_t* record;
  uint32_t record_size;
  HANDLE region;
  HANDLE surface_ram;  // null: surfaces are copied
  uint64_t surface_ram_bytes;
};

extern "C" {
__declspec(dllexport) bool ikernel_gpu_start(const IkernelGpuOptions* options, IkernelGpuDevice* device);
// The window has another size, or shows the phone on its side (its top to the left) or upright from now on.
__declspec(dllexport) void ikernel_gpu_resized(bool sideways);
// Before the process ends: writes the compiled pipelines to the disk.
__declspec(dllexport) void ikernel_gpu_stop();
}
