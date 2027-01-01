// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/gpu_host.h"

#include <windows.h>

#include "base/log.h"
#include "gpu/host/gpu-host.h"

namespace idw::gpu_host {
namespace {

constexpr uint64_t kSurfaceRam = 1ull << 30;

decltype(&ikernel_gpu_resized) g_resized;
decltype(&ikernel_gpu_stop) g_stop;

template <typename F>
bool load(HMODULE library, const char* name, F* out) {
  *out = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(library, name)));
  return *out != nullptr;
}

}  // namespace

bool start(HWND window, void (*show)(bool on), uint32_t width, uint32_t height, bool verbose, idroid::gpu::Device* out) {
  const HMODULE library = LoadLibraryExW(L"ikernel-gpu.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  decltype(&ikernel_gpu_start) begin;
  if (!library || !load(library, "ikernel_gpu_start", &begin) || !load(library, "ikernel_gpu_resized", &g_resized) ||
      !load(library, "ikernel_gpu_stop", &g_stop)) {
    logf("ikernel: no graphics library (error %lu): the processor draws", GetLastError());
    return false;
  }
  out->pipe = L"\\\\.\\pipe\\ikernel-gpu-" + std::to_wstring(GetCurrentProcessId());
  const IkernelGpuOptions options{out->pipe.c_str(), window, show, width, height, kSurfaceRam, verbose};
  IkernelGpuDevice device{};
  if (!begin(&options, &device)) {
    logf("ikernel: the graphics device cannot be used: the processor draws");
    g_resized = nullptr;
    return false;
  }
  out->record.assign(device.record, device.record + device.record_size);
  out->region = device.region;
  out->surface_ram = device.surface_ram;
  out->surface_ram_size = device.surface_ram_bytes;
  return true;
}

void resized(bool sideways) {
  if (g_resized) g_resized(sideways);
}
void stop() {
  if (g_resized) g_stop();
}

}  // namespace idw::gpu_host
