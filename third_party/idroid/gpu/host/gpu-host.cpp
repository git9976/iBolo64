// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU's host for ikernel's guests: a library in the session's first process (gpu-host.h).
//
// It holds reims-vgpu's graphics device (libreims_vgpu, on this host's Vulkan) and does for
// each guest process what the guest's accelerator kext does on a Mac: the device's start, the
// control ring (every create, destroy, grant and close, and their answers), the region's
// blocks, the context numbers and resource-id chunks, the queues' doorbells and the wake of a
// process's completion thread. A guest process reaches it through ikernel (kernel/gpu.cpp,
// kernel/gpu_link.h), which carries the calls of its Metal bundle on the accelerator's user
// client here as they are, and maps the region's blocks the process is given out of the
// region's file.
//
// Shared events cross processes as the kext carries them (RgfxSharedEventUserClient.hpp): a
// port's Export and Import are posted here, and the driver takes the device's
// SHARED_EVENT_NAMES. The display's part in them is here too: a context of this process's own
// holds each event a swap names, so it learns the values the GPU gives it and sets it once
// the swap's surface is off the glass (kEventWait, kEventSignal).
//
// With --display the panel's pictures go to the screen as the GPU drew them (display_out.hpp,
// kernel/display_link.h): the device has a window, an image reader's, and a swap's surface is
// presented to it (kPresent) by the IOSurface's id, as the framebuffer driver presents one.
//
// IOSurfaces go in place (surface blocks, the kext's RgfxAcceleratorContexts.cpp and
// RgfxAcceleratorLocks.cpp): the surfaces' memory is one file of this process's making, the
// "surface RAM", which ikernel allocates every surface from (kSurfaceRam) and the device has as
// its guest's memory map. A surface's block names its pages there, cached: the GPU keeps its
// own copy of the surface, and the pages and that copy meet only at a CPU lock of the surface
// (kSurfaceLock) and at the block's release. No frame is copied to or from the pages.
//
// What it does not do yet, and answers kIOReturnUnsupported: pages blocks, the Shared pool and
// Private blocks, scanouts, batches,
// shared textures, surface blocks that are copies (the three-input form), uncached blocks in
// place, dormant blocks, a surface's seeds. From bit 3 the driver takes shared events, commit
// ordering and, for cached surfaces, surface ordering.
//
// The kext's rules it follows are those of reims-vgpu's guest/kext/src (RgfxAccelerator*.cpp),
// and it builds that tree's plain headers.
#include <windows.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "reims_graphics_wire.h"
#include "reims_vgpu.h"

#include "RgfxContextSlots.hpp"
#include "RgfxDeferredAnswers.hpp"
#include "RgfxFeatures.hpp"
#include "RgfxIdChunks.hpp"
#include "RgfxQueuePublish.hpp"
#include "RgfxRegionSpans.hpp"
#include "RgfxSharedEventPorts.hpp"
#include "RgfxSharedPipelines.hpp"
#include "RgfxSubmitGate.hpp"
#include "RgfxUserClientABI.hpp"

#include "gpu_link.h"

#include "gpu-host.h"

#include "control_wait.hpp"
#include "display_events.hpp"
#include "display_window.hpp"
#include "frame_trace.hpp"
#include "surface_writes.hpp"
#include "queue_waiters.hpp"

namespace {

using namespace idroid;

constexpr int32_t kIOReturnSuccess = 0;
constexpr int32_t kIOReturnInternalError = static_cast<int32_t>(0xE00002BC);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnTimeout = static_cast<int32_t>(0xE00002D6);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// The guest's page: a block's granularity, as the arm64 kext's.
constexpr uint64_t kPage = 0x4000;
// The largest lifecycle message and answer (ReimsGraphics.hpp).
constexpr uint32_t kLifecycleMessageMax = RGFX_CONTROL_RING_DATA_SIZE / 2;
constexpr uint32_t kLifecycleReplyMax = 128;
constexpr uint32_t kContextNumberLimit = uint32_t{1} << (64 - RGFX_CONTEXT_OBJ_ID_SHIFT);
// The display's context's one block: its listen queue's two rings, each a half of it.
constexpr uint64_t kDisplayBlock = 0x10000;
// The surface RAM's place among the device's guest physical addresses (none is 0), and a
// surface block's parts (RgfxSurfaceBlocks.hpp): the span its holders map, the hold room, the
// runs, one run a surface here.
constexpr uint64_t kSurfaceRamBase = 0x100000000ull;
constexpr uint64_t kSurfaceSpan = kPage;
constexpr uint64_t kSurfaceRunsFrom = kSurfaceSpan + RGFX_SURFACE_HOLD_ROOM;
constexpr uint64_t kSurfaceTotal = kSurfaceRunsFrom + 0x1000;
constexpr uint64_t kSurfaceTaken = (kSurfaceTotal + kPage - 1) & ~(kPage - 1);
constexpr uint64_t kSurfaceClientsAt = 12, kSurfaceGenAt = 16;  // in the block's header
constexpr uint32_t kDisplayRing = 0x4000;
// The record ikernel reads a device from (kernel/gpu.cpp).
struct Record {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
constexpr uint32_t kRecordMagic = 0x56444749;

bool g_verbose = false;
bool g_trace_frames = false;  // --trace-frames: display stages on CLOCK_MONOTONIC
bool g_trace = false;  // --trace: a line for each command buffer the GPU completed, with what it holds
bool g_trace_draws = false;  // --trace-draws: --trace, with each render pass's fragment functions
bool g_trace_pipelines = false;  // Correlate device-loss records even when a command buffer never completes.
bool g_batch = true;  // --no-batch: the bundle's messages one a call, as before SubmitBatch

std::string format_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char line[512];
  va_list again;
  va_copy(again, ap);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  std::string out;
  if (n >= static_cast<int>(sizeof line)) {
    out.resize(static_cast<size_t>(n) + 1);
    vsnprintf(&out[0], out.size(), fmt, again);
    out.pop_back();
  } else if (n > 0) {
    out.assign(line, static_cast<size_t>(n));
  }
  va_end(again);
  return out;
}

void say(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char line[512];
  va_list again;
  va_copy(again, ap);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n >= static_cast<int>(sizeof line)) {  // a long one (--trace's lines)
    std::string all(static_cast<size_t>(n) + 1, 0);
    vsnprintf(&all[0], all.size(), fmt, again);
    fprintf(stderr, "gpu-host: %s\n", all.c_str());
  } else {
    fprintf(stderr, "gpu-host: %s\n", line);
  }
  va_end(again);
}
#define VERBOSE(...) \
  do { \
    if (g_verbose) say(__VA_ARGS__); \
  } while (0)

uint64_t load64(volatile uint8_t* p) {
  return __atomic_load_n(reinterpret_cast<volatile uint64_t*>(p), __ATOMIC_SEQ_CST);
}
uint32_t load32(volatile uint8_t* p) {
  return __atomic_load_n(reinterpret_cast<volatile uint32_t*>(p), __ATOMIC_SEQ_CST);
}
void store64(volatile uint8_t* p, uint64_t v) {
  __atomic_store_n(reinterpret_cast<volatile uint64_t*>(p), v, __ATOMIC_SEQ_CST);
}
void store32(volatile uint8_t* p, uint32_t v) {
  __atomic_store_n(reinterpret_cast<volatile uint32_t*>(p), v, __ATOMIC_SEQ_CST);
}

// The clock the completion records' gpu_start_ns/gpu_end_ns are taken on: metal2vulkan's runtime
// counts CLOCK_MONOTONIC on Android, and the pinned reims-vgpu forwards those times unchanged
// (Domain::Device - an offset between the clocks leaves a run's length as it is), so the third time
// of a latency is read on CLOCK_MONOTONIC too. CLOCK_MONOTONIC_RAW here would measure the NTP slew
// between the two clocks as well as the delay, which is the one thing this line exists to tell
// apart.
static uint64_t record_now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

constexpr uint64_t kProducer = offsetof(RgfxRingHeader, producer);
constexpr uint64_t kConsumer = offsetof(RgfxRingHeader, consumer);
constexpr uint64_t kConsumerIdle = offsetof(RgfxRingHeader, consumer_idle);
constexpr uint64_t kArmed = offsetof(RgfxRingHeader, armed);

// Borrowed for one post only: a local wire struct, or this connection's receive packet.
// Even a deferred post copies the whole message into the ring before returning.
struct ControlMessage {
  const uint8_t* data;
  size_t size;
};

template <typename T>
ControlMessage bytes_of(const T& message) {
  static_assert(sizeof(T) >= sizeof(RgfxMsgHeader));
  return {reinterpret_cast<const uint8_t*>(&message), sizeof(T)};
}

// A connection is a pipe's end. Whether the peer of one that owes us nothing has gone.
bool peer_gone(HANDLE link) {
  DWORD waiting;
  return !PeekNamedPipe(link, nullptr, 0, nullptr, &waiting, nullptr) || waiting != 0;
}

void name_thread(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }
struct Queue {
  RgfxQueueCreate create;
  uint64_t last_producer = 0;  // the completion ring's producer at the last look
  uint64_t completed = 0;      // the last command buffer its completion ring says is complete
  uint64_t posted_seen = 0;    // -v: the submission ring's producer at the last look (0: none yet)
};

// A surface's block in place: the region block that names its pages, and who holds it.
struct SurfaceBlock {
  uint32_t surface = 0;  // its IOSurfaceID
  uint64_t offset = 0;   // the block's, in the region
  uint64_t size = 0;     // the bytes its holders use
  uint64_t serial = 0;
  uint64_t ram_offset = 0, length = 0;  // its pages in the surface RAM
  std::map<uint64_t, int> holds;        // client -> its asks not yet let go; none and not `making`
                                        // or `releasing`: the device refused its release
  bool making = true;                   // its SURFACE_PAGES is not answered yet
  bool releasing = false;               // its BLOCK_RELEASE is not answered yet
  uint64_t cpu_gen = 0;                 // advances on CPU write locks and publications
  bool syncing = false;                 // a CPU lock of it is making its pages current
  bool written = false;                 // a command buffer wrote it since the pages were last made current
  SurfaceWrites::List writes;  // (queue, seqno) of the buffers that write it, not retired
};

// A shared event's port, by its name: what the kext keeps of one (RgfxPortName), and the
// display's event made of it.


// A guest process's client: its context, its blocks and its queues.
struct Client {
  uint64_t id = 0;
  uint64_t key = 0;
  std::string name;  // its process, for the log
  int connections = 0;
  int calls = 0;  // in flight
  std::atomic<bool> closed{false};  // its close has begun: no call starts
  bool drained = false;  // close_context finished, including calls already in flight
  bool has_context = false;
  uint32_t context = 0;
  uint32_t first_unit = 0, units = 0;  // its run of the GPU's addresses (RgfxContextSlots.hpp)
  std::map<uint64_t, uint64_t> blocks;  // region offset -> bytes
  // Under blocks_lock_. A guest can retry a failed allocation thousands of times a second.
  uint64_t block_misses = 0, last_miss_log_ns = 0;
  std::vector<Queue> queues;
  uint64_t creating_queue = 0;
  uint64_t wakes = 0;
  std::condition_variable wakes_changed;  // guarded by Host::lock_: wakes, closed, or calls == 0
  // A second's command buffers, for the log: how many completed, and the GPU's time for them.
  uint64_t gpu_buffers = 0, gpu_ns = 0, gpu_longest_ns = 0, gpu_first_ns = 0;
  // The delivery of completions, as the record's own times say: from the GPU ending a command
  // buffer to this process reading its completion record. 1 ms buckets to 255, the rest in the
  // last one: the distribution says whether the wait is the GPU or the delivery.
  uint64_t lat_ms[256] = {};
  uint64_t lat_count = 0, lat_sum_ms = 0, lat_max_ms = 0, lat_run_ns = 0, lat_first_ns = 0;
  std::map<uint64_t, std::pair<uint64_t, uint64_t>> calls_noted;  // op << 32 | selector -> count, microseconds
  std::map<uint32_t, uint64_t> submits_noted;  // -v: a Submit's message type -> count
  uint64_t refusal_cache_hits = 0;             // -v: cached pipeline refusals answered without posting
  std::chrono::steady_clock::time_point calls_since;
  // And what was in the command buffers it posted meanwhile: encoders by kind, draws, bytes.
  uint64_t posted_buffers = 0, posted_bytes = 0, passes = 0, computes = 0, blits = 0, draws = 0, dispatches = 0;
};

// How long a present waits for its picture before it goes on without it.
constexpr int kPresentDrawnMs = 50;

class Host {
 public:
  bool start(DisplayWindow* display, uint64_t surface_ram_bytes) {
    display_out_ = display;
    RvgMemoryRange ram_range = {};
    RvgMemoryMap ram_map = {&ram_range, 1};
    if (surface_ram_bytes) {
      // The surfaces' memory: a section ikernel's processes map their surfaces from, all of it
      // mapped here for the device, for as long as the process lives.
      ram_section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        static_cast<DWORD>(surface_ram_bytes >> 32),
                                        static_cast<DWORD>(surface_ram_bytes), nullptr);
      void* const at = ram_section_ ? MapViewOfFile(ram_section_, FILE_MAP_WRITE, 0, 0, 0) : nullptr;
      if (!at) {
        say("no surface RAM of %llu MiB (error %lu): surfaces are copied", (unsigned long long)(surface_ram_bytes >> 20),
            GetLastError());
        if (ram_section_) CloseHandle(ram_section_);
        ram_section_ = nullptr;
      } else {
        ram_size_ = surface_ram_bytes;
        ram_range.physical_address = kSurfaceRamBase;
        ram_range.physical_length = surface_ram_bytes;
        ram_range.host_address = at;
      }
    }
    RvgGraphicsCallbacks cb = {};
    cb.struct_size = sizeof cb;
    cb.ctx = this;
    cb.raise_interrupt = &Host::raise;
    RvgGraphicsDeviceConfig config = {};
    config.struct_size = sizeof config;
    config.callbacks = &cb;
    config.guest_arch = RVG_GUEST_ARCH_ARM64;
    // The display's window: the library draws what is presented into it.
    RvgWindowConfig window = {};
    window.struct_size = sizeof window;
    if (display) {
      window.mode_width = static_cast<uint16_t>(display->width());
      window.mode_height = static_cast<uint16_t>(display->height());
      rvg_win32_set_native_window(display->window());
      config.window = &window;
    }
    if (ram_size_) config.memory_map = &ram_map;
    RvgStatus status = rvg_graphics_device_create(&config, &device_);
    if (status != RVG_OK || !device_) {
      say("no graphics device (status %u)", status);
      return false;
    }
    region_ = static_cast<volatile uint8_t*>(rvg_graphics_device_region(device_, &size_));
    // The framebuffer driver's start (ReimsGraphics::start): the device checked, reset, its
    // features taken, the control rings' counts taken as they stand, then the driver ready.
    if (read_reg(RGFX_REG_MAGIC) != RGFX_MAGIC || read_reg(RGFX_REG_VERSION) != RGFX_VERSION) {
      say("not the device, or not wire version %u", RGFX_VERSION);
      return false;
    }
    uint64_t size = (static_cast<uint64_t>(read_reg(RGFX_REG_REGION_SIZE_HI)) << 32) |
                    read_reg(RGFX_REG_REGION_SIZE_LO);
    if (!region_ || size != size_ || size_ <= RGFX_CONTEXT_ALLOCATIONS_OFFSET + RGFX_CURSOR_SPAN) {
      say("a region of %llu bytes, the register says %llu", (unsigned long long)size_,
          (unsigned long long)size);
      return false;
    }
    features_ = (static_cast<uint64_t>(read_reg(RGFX_REG_FEATURES_HI)) << 32) |
                read_reg(RGFX_REG_FEATURES_LO);
    features_ext_ = read_reg(RGFX_REG_FEATURES_EXT);
    // A freshly created device already starts in RGFX_STATUS_RESET; avoid a redundant
    // reset cycle (and its empty rt-diag dump) during boot.
    if (read_reg(RGFX_REG_STATUS) != RGFX_STATUS_RESET)
      write_reg(RGFX_REG_STATUS, RGFX_STATUS_RESET);
    // Surfaces in place need both of the device: its use of their pages, and a cache of its own.
    surfaces_in_place_ = ram_size_ != 0 && (features_ & RGFX_FEATURE_SURFACE_PAGES) &&
                         (features_ & RGFX_FEATURE_SURFACE_CACHE);
    // Negotiate commit ordering whenever offered (needed for cross-queue ordering such as async
    // replaceRegion: uploads even when surfaces are copied). For cached surfaces in place, also
    // negotiate surface ordering: an import-time wait cannot order later writes to the same
    // texture.
    uint32_t carried = RGFX_FEATURE_SHARED_EVENT_NAMES | RGFX_FEATURE_COMMIT_ORDER;
    if (surfaces_in_place_) carried |= RGFX_FEATURE_SURFACE_ORDER;
    write_reg(RGFX_REG_DRIVER_FEATURES_LO, static_cast<uint32_t>(features_) & carried);
    constexpr uint64_t kCarriedHi = RGFX_FEATURE_PIPELINE_KEYS | RGFX_FEATURE_PIPELINE_ANSWERS;
    write_reg(RGFX_REG_DRIVER_FEATURES_HI, static_cast<uint32_t>((features_ & kCarriedHi) >> 32));
    produced_ = load64(ring0_submit() + kProducer);
    consumed_ = load64(ring0_complete() + kConsumer);
    write_reg(RGFX_REG_STATUS, RGFX_STATUS_DRIVER_READY);
    if (read_reg(RGFX_REG_STATUS) != RGFX_STATUS_DRIVER_READY) {
      say("the device did not take DRIVER_READY");
      return false;
    }
    taken_ = (static_cast<uint64_t>(read_reg(RGFX_REG_DRIVER_FEATURES_HI)) << 32) |
             read_reg(RGFX_REG_DRIVER_FEATURES_LO);
    if (taken_ & RGFX_FEATURE_PIPELINE_KEYS)
      shared_pipelines_ = std::make_unique<SharedPipelines>();
    arm_control();
    region_section_ = rvg_graphics_device_region_section(device_);
    if (!region_section_) {
      say("the region has no section");
      return false;
    }
    const uint64_t end = (size_ - RGFX_CURSOR_SPAN) & ~(kPage - 1);
    free_[RGFX_CONTEXT_ALLOCATIONS_OFFSET] = end - RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    service_ = std::thread([this] { service_loop(); });
    if (surfaces_in_place_) block_worker_ = std::thread([this] { release_loop(); });
    if (shared_pipelines_ && (taken_ & RGFX_FEATURE_PIPELINE_ANSWERS))
      seed_shared_pipelines();
    RgfxDeviceInfo info;
    memcpy(&info, const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET, sizeof info);
    // A context's units hold twice the device's largest buffer.
    context_units_ = rgfxContextUnitsFor(
        info.version == RGFX_DEVICE_INFO_VERSION ? info.sizes[RGFX_DEVICE_INFO_MAX_BUFFER_LENGTH] : 0);
    say("wire %u, region %llu MiB, features 0x%llx ext 0x%x, taken 0x%llx, device info "
        "version %u",
        RGFX_VERSION, (unsigned long long)(size_ >> 20), (unsigned long long)features_,
        features_ext_, (unsigned long long)taken_, info.version);
    say("surfaces: %s (surface RAM %llu MiB, linear textures' rows aligned to %u bytes)",
        surfaces_in_place_ ? "in place, cached" : "copied", (unsigned long long)(ram_size_ >> 20),
        info.version == RGFX_DEVICE_INFO_VERSION ? info.min_linear_alignment_bgra8 : 0);
    return true;
  }

  // What ikernel's processes know of the device: the record of kHello.
  std::vector<uint8_t> record() const {
    Record r = {};
    r.magic = kRecordMagic;
    r.wire_version = RGFX_VERSION;
    r.region_size = size_;
    r.features = features_;
    r.taken = taken_;
    r.features_ext = features_ext_;
    r.device_info_size = sizeof(RgfxDeviceInfo);
    r.video_caps_size = sizeof(RgfxVideoCaps);
    std::vector<uint8_t> bytes(sizeof r + r.device_info_size + r.video_caps_size);
    memcpy(bytes.data(), &r, sizeof r);
    memcpy(bytes.data() + sizeof r, const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET,
           r.device_info_size + r.video_caps_size);
    return bytes;
  }
  HANDLE region_section() const { return region_section_; }
  // Null where surfaces are copied.
  HANDLE surface_ram(uint64_t* size) const {
    *size = surfaces_in_place_ ? ram_size_ : 0;
    return surfaces_in_place_ ? ram_section_ : nullptr;
  }

  // Per display connection, in milliseconds. -v separates time waiting for the
  // producer from the window copy and posting the release.
  struct SwapTimes {
    double since = 0, wait = 0, copy = 0, release = 0;
    unsigned count = 0;

    void note(double start, double ready, double copied, double end) {
      if (!count) since = start;
      wait += ready - start;
      copy += copied - ready;
      release += end - copied;
      if (++count < 2 || end - since < 1000) return;
      say("swaps: %u frames, mean wait %.2f ms, copy %.2f ms, release %.2f ms",
          count, wait / count, copy / count, release / count);
      *this = {};
    }
  };

  // One connection, to its end.
  void serve(HANDLE fd) {
    SwapTimes swaps;
    Client* client = nullptr;
    std::vector<uint8_t> packet(sizeof(gpulink::Request) + gpulink::kStructMax);
    std::vector<uint8_t> struct_out;
    for (;;) {
      DWORD n = 0;
      if (!ReadFile(fd, packet.data(), static_cast<DWORD>(packet.size()), &n, nullptr)) break;
      gpulink::Request rq;
      if (static_cast<size_t>(n) < sizeof rq) break;
      memcpy(&rq, packet.data(), sizeof rq);
      if (rq.magic != gpulink::kMagic || rq.scalars_in > gpulink::kScalars ||
          rq.scalars_out > gpulink::kScalars ||
          sizeof rq + rq.struct_in_size != static_cast<size_t>(n))
        break;
      gpulink::Reply rp = {};
      struct_out.clear();
      switch (rq.op) {
        case gpulink::kHello: struct_out = record(); break;
        case gpulink::kOpen:
          if (client) {
            rp.result = kIOReturnBadArgument;
            break;
          }
          client = new_client(fd);
          rp.client = client->id;
          rp.key = client->key;
          break;
        case gpulink::kAttach:
          if (client || !(client = attach(rq.client, rq.key))) {
            rp.result = kIOReturnNotOpen;
          }
          break;
        case gpulink::kEventPort: {
          std::lock_guard<std::mutex> hold(lock_);
          if (!(taken_ & RGFX_FEATURE_SHARED_EVENT_NAMES)) {
            rp.result = kIOReturnUnsupported;
            break;
          }
          rp.scalars_out = 1;
          rp.out[0] = ++event_names_;
          events_[rp.out[0]] = EventPort{};
          break;
        }
        case gpulink::kEventUnname:
          event_unname(rq.in[0]);
          break;
        case gpulink::kEventWait:
          rp.scalars_out = 1;
          rp.result = display_wait(fd, rq.in[0], rq.in[1], rq.in[2], &rp.out[0]);
          break;
        case gpulink::kEventSignal:
          rp.result = display_signal(rq.in[0], rq.in[1]);
          break;
        case gpulink::kSwap: {
          if ((rq.scalars_in != 8 && rq.scalars_in != 10) || !rq.in[0] || rq.in[0] > UINT32_MAX ||
              rq.in[5] > UINT32_MAX || (rq.scalars_in == 10 && rq.in[8] > UINT32_MAX)) {
            rp.result = kIOReturnBadArgument;
            break;
          }
          uint64_t now = 0;
          const double start = g_verbose ? trace_now_ms() : 0;
          double ready = 0, copied_at = 0;
          std::optional<FrameTrace> frame;
          if (g_trace_frames)
            frame.emplace(say, record_now_ns, "swap", static_cast<uint32_t>(rq.in[0]), rq.in[1],
                          rq.in[3], rq.in[4], rq.in[6], rq.in[7]);
          rp.scalars_out = 1;
          bool unwaited = false;
          const auto epoch = hide_epoch_.load(std::memory_order_relaxed);
          auto result = gpulink::run_swap(
              [&] {
                // No wait for the frame's render here: the device shows a present once the
                // command buffers that write its surface, and the one that signals the render's
                // event (in[3], in[4]), are submitted to the GPU, and its one queue runs the
                // window's copy after them (reims-vgpu's present.rs, "The frame's signal").
                // Waiting for the render's event here held every frame for the GPU, the
                // completion's post and this thread's wake in turn before the copy was even
                // queued.
                if (frame) frame->mark(FrameTrace::Ready);
                return true;
              },
              [&](uint64_t* copied) {
                if (g_verbose) ready = trace_now_ms();
                // The copy runs behind the frame's render on the GPU, so it waits as long as the
                // render's event would have (in[5]) and the copy's own time after it.
                RgfxPresentSurfaceWait signal = {};
                signal.event_obj_id = display_event(rq.in[3]);
                signal.value = rq.in[4];
                signal.timeout_ms = static_cast<uint32_t>(rq.in[5]);
                const bool ok = present(static_cast<uint32_t>(rq.in[0]), copied, rq.in[1], rq.in[2], epoch,
                                        rq.scalars_in == 10 ? static_cast<uint32_t>(rq.in[8]) : 0,
                                        rq.scalars_in == 10 ? rq.in[9] : 0,
                                        frame ? &*frame : nullptr,
                                        static_cast<int>(std::min<uint64_t>(rq.in[5], kSwapWaitMaxMs)),
                                        signal.event_obj_id ? &signal : nullptr) == kIOReturnSuccess;
                // The panel link reads the surface's pages where the device declined the
                // picture: they hold the frame only once its render has finished.
                if (!ok)
                  unwaited = display_wait(fd, rq.in[3], rq.in[4], rq.in[5], &now) != kIOReturnSuccess;
                if (frame) frame->mark(FrameTrace::Returned);
                return ok;
              },
              [&] {
                if (g_verbose) copied_at = trace_now_ms();
                return display_signal(rq.in[6], rq.in[7]) == kIOReturnSuccess;
              });
          // A declined picture whose render's wait failed is the failed wait it was before the
          // present went first: the kernel logs it and presents on its own.
          if (result == gpulink::SwapResult::Panel && unwaited) result = gpulink::SwapResult::WaitFailed;
          rp.out[0] = static_cast<uint64_t>(result);
          // Read -v's end before any log write and finish the frame trace before the -v
          // summary, so neither log's formatting is charged to a release interval.
          const double end = g_verbose && result == gpulink::SwapResult::Released ? trace_now_ms() : 0;
          if (frame) frame->finish(static_cast<uint64_t>(result));
          if (g_verbose && result == gpulink::SwapResult::Released)
            swaps.note(start, ready, copied_at, end);
          break;
        }
        case gpulink::kPresent: {
          std::optional<FrameTrace> frame;
          if (g_trace_frames) {
            frame.emplace(say, record_now_ns, "present", static_cast<uint32_t>(rq.in[0]),
                          rq.scalars_in > 1 ? rq.in[1] : 0);
            frame->mark(FrameTrace::Ready);  // no producer wait in this request
          }
          rp.scalars_out = 1;
          rp.result = present(static_cast<uint32_t>(rq.in[0]), &rp.out[0], rq.scalars_in > 1 ? rq.in[1] : 0,
                              rq.scalars_in > 2 ? rq.in[2] : 0, hide_epoch_.load(std::memory_order_relaxed),
                              rq.scalars_in > 3 ? static_cast<uint32_t>(rq.in[3]) : 0,
                              rq.scalars_in > 4 ? rq.in[4] : 0, frame ? &*frame : nullptr);
          if (frame) {
            frame->mark(FrameTrace::Returned);
            frame->finish(static_cast<uint32_t>(rp.result));
          }
          break;
        }
        case gpulink::kSurfacePublish: {
          if (rq.scalars_in != 1 || !rq.in[0] || rq.in[0] > UINT32_MAX) {
            rp.result = kIOReturnBadArgument;
            break;
          }
          // Export is not another CPU lock. Never wait for a writer or
          // replace a dirty device image with the contents of the pages.
          std::lock_guard<std::mutex> hold(surface_lock_);
          auto it = surfaces_.find(static_cast<uint32_t>(rq.in[0]));
          if (it != surfaces_.end()) {
            SurfaceBlock& b = it->second;
            if (!b.making && !b.releasing && !b.syncing && !b.written && b.writes.empty())
              store64(region_ + b.offset + kSurfaceGenAt, ++b.cpu_gen);
          }
          rp.result = kIOReturnSuccess;
          break;
        }
        case gpulink::kSurfaceLock:
          rp.result = surface_lock(fd, static_cast<uint32_t>(rq.in[0]), rq.in[1] != 0);
          break;
        case gpulink::kSurfacePoll: {
          // A buffer's deallocator may still owe us its block after the last
          // IOSurface reference goes away, sometimes on this very guest thread.
          // Keep making, syncing and releasing blocks busy until actually erased.
          std::lock_guard<std::mutex> hold(surface_lock_);
          rp.scalars_out = 1;
          for (uint32_t i = 0; i < rq.scalars_in; ++i) {
            if (!surfaces_.count(static_cast<uint32_t>(rq.in[i]))) rp.out[0] |= uint64_t{1} << i;
          }
          break;
        }
        case gpulink::kSurfaceClientGone: {
          std::lock_guard<std::mutex> hold(lock_);
          const uint64_t id = rq.in[0];
          if (rq.scalars_in != 1 || !id || id > client_ids_) {
            rp.result = kIOReturnBadArgument;
            break;
          }
          auto it = clients_.find(id);
          rp.scalars_out = 1;
          if (it == clients_.end() || it->second->drained) rp.out[0] = id;
          break;
        }
        case gpulink::kSurfaceGone:
          rp.result = surface_gone(fd, static_cast<uint32_t>(rq.in[0]));
          break;
        case gpulink::kEventExport:
        case gpulink::kEventImport:
        case gpulink::kMethod:
          if (!client) {
            rp.result = kIOReturnNotOpen;
            break;
          }
          rp.scalars_out = rq.scalars_out;
          rp.result = call(*client, fd, rq, packet.data() + sizeof rq, rp, struct_out);
          if (rp.result != kIOReturnSuccess)
            VERBOSE("client %llu: op %u selector %#x -> %#x", (unsigned long long)client->id, rq.op,
                    rq.selector, rp.result);
          break;
        default:
          rp.result = kIOReturnUnsupported;
      }
      rp.struct_out_size = static_cast<uint32_t>(struct_out.size());
      if (!send_packet(fd, rp, struct_out)) break;
    }
    if (client) detach(client);
    CloseHandle(fd);
  }

 private:
  static constexpr uint32_t kDeferredAnswers = 256;
  static constexpr uint32_t kDeferredPerContext = 64;
  using DeferredAnswers = RgfxDeferredAnswers<kDeferredAnswers, kDeferredPerContext, kLifecycleReplyMax>;
  using SharedPipelines = RgfxSharedPipelines<256, 8>;

  struct Waiter {
    Waiter(uint32_t type, uint32_t sent_type, bool seed = false, uint32_t seed_order = 0)
        : type(type), sent_type(sent_type), seed(seed), seed_order(seed_order) {}
    uint32_t type;
    uint32_t sent_type;  // the message's
    bool seed;
    uint32_t seed_order;
    std::condition_variable changed;
    std::vector<uint8_t> reply;
    bool done = false;
  };

  using SizeDescKey = std::array<uint8_t, sizeof(RgfxTextureDescriptor)>;
  struct SizeDescHash {
    size_t operator()(const SizeDescKey& k) const {
      // Hash the full binary descriptor in blocks, including any embedded zeros.
      return std::hash<std::string_view>{}({reinterpret_cast<const char*>(k.data()), k.size()});
    }
  };
  static constexpr size_t kSizeCacheGenMax = 8192;

  // Keep both generations' buckets across rotations (size_cache_lock_ held).
  static SizeDescKey make_size_key(const uint8_t* desc_bytes) {
    RgfxTextureDescriptor desc = {};
    memcpy(&desc, desc_bytes, sizeof desc);
    // HEAP_TEXTURE_SIZE_AND_ALIGN ignores swizzle and reserved_2c (reims_graphics_wire.h).
    desc.swizzle = 0;
    desc.reserved_2c = 0;
    SizeDescKey key;
    memcpy(key.data(), &desc, key.size());
    return key;
  }

  void rotate_size_cache() {
    size_cache_cur_.swap(size_cache_prev_);
    size_cache_cur_.clear();
  }

  bool lookup_size_cache(const SizeDescKey& key, RgfxSizeAndAlign* out_val) {
    std::lock_guard<std::mutex> hold(size_cache_lock_);
    auto it = size_cache_cur_.find(key);
    if (it != size_cache_cur_.end()) {
      *out_val = it->second;
      return true;
    }
    auto pit = size_cache_prev_.find(key);
    if (pit == size_cache_prev_.end()) return false;
    // Detach before rotating: the old generation may be cleared beneath this hit.
    auto node = size_cache_prev_.extract(pit);
    *out_val = node.mapped();
    if (size_cache_cur_.size() >= kSizeCacheGenMax) rotate_size_cache();
    size_cache_cur_.insert(std::move(node));
    return true;
  }

  void store_size_cache(const SizeDescKey& key, const RgfxSizeAndAlign& val) {
    std::lock_guard<std::mutex> hold(size_cache_lock_);
    if (size_cache_cur_.size() >= kSizeCacheGenMax) {
      // A concurrent answer for an existing key must not age out the previous generation.
      if (size_cache_cur_.count(key)) return;
      rotate_size_cache();
    }
    size_cache_cur_.try_emplace(key, val);
  }

  // ---- the device --------------------------------------------------------------------------

  uint32_t read_reg(uint32_t offset) { return rvg_graphics_device_mmio_read(device_, offset); }
  void write_reg(uint32_t offset, uint32_t value) {
    rvg_graphics_device_mmio_write_taking(device_, offset, value);
  }
  volatile uint8_t* ring0_submit() const { return region_ + RGFX_CONTROL_SUBMIT_OFFSET; }
  volatile uint8_t* ring0_complete() const { return region_ + RGFX_CONTROL_COMPLETE_OFFSET; }
  void arm_control() {
    store32(ring0_complete() + kArmed, 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  }

  static void raise(void* ctx, uint32_t vector) {
    Host* h = static_cast<Host*>(ctx);
    if (vector != RGFX_CONTROL_VECTOR) return;
    // Its own lock, held around no call into the device: the library raises inside a
    // register write too.
    std::lock_guard<std::mutex> hold(h->irq_lock_);
    h->raised_++;
    h->irq_changed_.notify_all();
  }

  // The framebuffer driver's interrupt service: the control ring's answers taken and handed to
  // their waiters, the ring armed and looked at again; then the accelerator's look at the
  // queues' rings (RgfxAccelerator::queueInterrupt), which wakes a process's completion thread
  // for a ring whose producer moved and that holds records the process has not taken.
  void service_loop() {
    name_thread(L"gpu service");
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    uint64_t serviced = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> hold(irq_lock_);
        irq_changed_.wait(hold, [&] { return raised_ != serviced; });
        serviced = raised_;
      }
      struct PendingReply {
        uint64_t seqno;
        uint32_t type;
        std::vector<uint8_t> bytes;
      };
      std::vector<PendingReply> pending_replies;
      bool copied = false;
      auto flush_control = [&]() {
        if (copied) {
          copy_changed_.notify_all();
          copied = false;
        }
        if (!pending_replies.empty()) {
          bool deferred_answered = false;
          {
            std::lock_guard<std::mutex> hold(lock_);
            for (auto& msg : pending_replies) {
              auto it = waiters_.find(msg.seqno);
              if (it != waiters_.end()) {
                if (it->second.seed && msg.type == RGFX_EVT_PIPELINE_REFLECTION) {
                  if (shared_pipelines_)
                    shared_pipelines_->seed(msg.bytes.data(), static_cast<uint32_t>(msg.bytes.size()),
                                            it->second.seed_order++);
                  continue;
                }
                if (it->second.type == msg.type) {
                  it->second.reply = std::move(msg.bytes);
                  it->second.done = true;
                  it->second.changed.notify_one();
                  if (it->second.sent_type == RGFX_CMD_BLOCK_RELEASE) returns_changed_.notify_one();
                }
                continue;
              }
              RgfxMsgHeader mh = {};
              memcpy(&mh, msg.bytes.data(), sizeof mh);
              bool refused = false;
              uint8_t refused_key[DeferredAnswers::kKeyBytes] = {};
              if (msg.bytes.size() >= sizeof(RgfxMsgHeader) &&
                  deferred_answers_.answer(mh, msg.bytes.data() + sizeof(RgfxMsgHeader),
                                           static_cast<uint32_t>(msg.bytes.size() - sizeof(RgfxMsgHeader)),
                                           &refused, refused_key)) {
                if (shared_pipelines_)
                  shared_pipelines_->answered(msg.bytes.data(), static_cast<uint32_t>(msg.bytes.size()),
                                              refused ? refused_key : nullptr);
                deferred_answered = true;
              }
            }
            pending_replies.clear();
          }
          if (deferred_answered) deferred_changed_.notify_all();
        }
      };
      for (;;) {
        uint64_t produced = load64(ring0_complete() + kProducer);
        while (consumed_ != produced) {
          volatile uint8_t* rec = ring0_complete() + RGFX_RING_HEADER_SIZE + consumed_ % data;
          RgfxMsgHeader h = {};
          memcpy(&h, const_cast<uint8_t*>(rec), sizeof(uint32_t) * 2);
          if (h.size < 8 || h.size % 8 || h.size > data - consumed_ % data) {
            say("a broken record on the control completion ring (type %u, size %u)", h.type, h.size);
            abort();
          }
          // A draw notice needs only its header. Keep a plain COMPLETE on the stack too:
          // only one not answering a present needs to join the owned replies below. Copy
          // before giving the ring back, but take present_lock_ only after doing so.
          const auto* record = const_cast<const uint8_t*>(rec);
          std::vector<uint8_t> bytes;
          RgfxComplete complete;
          const bool plain = h.type == RGFX_EVT_COMPLETE && h.size == sizeof complete;
          if (plain) {
            memcpy(&complete, record, sizeof complete);
            h.seqno = complete.header.seqno;
          } else if (h.type == kPresentCopied && h.size >= sizeof h) {
            memcpy(&h.seqno, record + offsetof(RgfxMsgHeader, seqno), sizeof h.seqno);
          } else if (h.type != RGFX_MSG_PAD && h.size >= sizeof h) {
            bytes.assign(record, record + h.size);
            memcpy(&h.seqno, bytes.data() + offsetof(RgfxMsgHeader, seqno), sizeof h.seqno);
          }
          consumed_ += h.size;
          store64(ring0_complete() + kConsumer, consumed_);
          if (h.type == RGFX_MSG_PAD || h.size < sizeof h) continue;
          if (h.type == kPresentCopied) {
            {
              std::lock_guard<std::mutex> hold(present_lock_);
              auto pending = copies_.find(h.seqno);
              if (pending != copies_.end()) {
                pending->second = CopyState::kDrawn;
                copied = true;
              }
            }
            if (copied) flush_control();
            continue;
          }
          if (h.type == RGFX_EVT_COMPLETE) {
            if (present_answered(h.seqno, plain ? complete.status : status_of(bytes))) continue;
            if (plain) {
              bytes.resize(sizeof complete);
              memcpy(bytes.data(), &complete, sizeof complete);
            }
          }
          pending_replies.push_back({h.seqno, h.type, std::move(bytes)});
          if (pending_replies.size() >= 64) flush_control();
        }
        flush_control();
        arm_control();
        if (load64(ring0_complete() + kProducer) == consumed_) break;
      }
      take_display_ring();
      std::vector<std::string> deferred_logs;
      {
        std::lock_guard<std::mutex> hold(lock_);
        for (auto& [id, c] : clients_) {
          bool client_woke = false;
          for (Queue& q : c->queues) {
            volatile uint8_t* complete = region_ + q.create.complete_offset;
            uint64_t producer = load64(complete + kProducer);
            if (g_verbose) note_posted(*c, q);
            if (producer == q.last_producer) continue;
            const bool moved = note_completed(*c, q, complete, producer, &deferred_logs);
            if (moved) queue_waiters_.completed(q.create.obj_id, q.completed);
            q.last_producer = producer;
            if (producer != load64(complete + kConsumer)) {
              c->wakes++;
              client_woke = true;
            }
          }
          if (client_woke) c->wakes_changed.notify_all();
        }
      }
      for (const std::string& line : deferred_logs) say("%s", line.c_str());
    }
  }

  // The display's listen queue's completion ring (the service thread's): each value another
  // holder gave one of the display's events, taken as the control ring's answers are.
  void take_display_ring() {
    const uint64_t at = display_complete_.load();
    if (!at) return;
    volatile uint8_t* ring = region_ + at;
    std::array<RgfxEventSignalled, 64> signals;
    size_t count = 0;
    auto flush_signals = [&] {
      if (!count) return;
      bool advanced = false;
      {
        std::lock_guard<std::mutex> hold(lock_);
        for (size_t i = 0; i < count; ++i)
          if (display_events_.advance(signals[i].obj_id, signals[i].value)) advanced = true;
      }
      count = 0;
      if (advanced) events_changed_.notify_all();
    };
    for (;;) {
      const uint64_t produced = load64(ring + kProducer);
      while (display_consumed_ != produced) {
        volatile uint8_t* rec = ring + RGFX_RING_HEADER_SIZE + display_consumed_ % kDisplayRing;
        uint32_t words[2];
        memcpy(words, const_cast<uint8_t*>(rec), sizeof words);
        if (words[1] < 8 || words[1] % 8 || words[1] > kDisplayRing - display_consumed_ % kDisplayRing) {
          flush_signals();  // the valid prefix has already been consumed
          say("a broken record on the display's ring (type %u, size %u)", words[0], words[1]);
          display_complete_.store(0);
          return;
        }
        RgfxEventSignalled s = {};
        if (words[0] == RGFX_EVT_EVENT_SIGNALLED && words[1] >= sizeof s)
          memcpy(&s, const_cast<uint8_t*>(rec), sizeof s);
        if (s.obj_id) signals[count++] = s;  // snapshot before publishing reusable ring space
        display_consumed_ += words[1];
        store64(ring + kConsumer, display_consumed_);
        if (count == signals.size()) flush_signals();
      }
      flush_signals();  // wake dependents before arming or taking another producer snapshot
      store32(ring + kArmed, 1);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      if (load64(ring + kProducer) == display_consumed_) break;
    }
  }

  // Posts `message` (its header's type set) on the control ring as the kext's postLifecycle
  // does, stamping its size and seqno, and waits for its answer of `reply_type` where that is
  // not 0: until it comes, or `gone` says the asker has (kIOReturnAborted; the message is
  // posted all the same).
  // Computes wrap padding and waits until `pad + size` bytes are free on ring 0 (post_lock_ held).
  uint64_t wait_ring0_room(uint64_t size) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    const uint64_t left = data - produced_ % data;
    const uint64_t pad = left < size ? left : 0;
    for (int spins = 0; data - (produced_ - load64(ring0_submit() + kConsumer)) < pad + size;
         spins++) {
      if (load32(ring0_submit() + kConsumerIdle) == 1) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
      std::this_thread::sleep_for(std::chrono::microseconds(spins < 100 ? 50 : 1000));
    }
    return pad;
  }

  // Copies an optional wrap pad and `message` into ring 0 without publishing producer (post_lock_ held).
  uint32_t write_ring0_record(ControlMessage message, uint64_t seqno, uint64_t pad) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    if (pad) {
      uint32_t words[2] = {RGFX_MSG_PAD, static_cast<uint32_t>(pad)};
      memcpy(const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data), words,
             sizeof words);
      produced_ += pad;
    }
    RgfxMsgHeader h;
    memcpy(&h, message.data, sizeof h);
    h.size = static_cast<uint32_t>(message.size);
    h.seqno = seqno;
    // As in post_run, stamp only the unpublished copy, never the caller's bytes.
    uint8_t* at = const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data);
    memcpy(at, message.data, message.size);
    memcpy(at, &h, sizeof h);
    produced_ += message.size;
    return h.type;
  }

  // Publishes `produced_` on ring 0 and wakes the consumer if idle (post_lock_ held).
  void publish_ring0() {
    store64(ring0_submit() + kProducer, produced_);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (load32(ring0_submit() + kConsumerIdle) == 1) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
  }

  // post_lock_ held. Even a deferred release publishes its record before the guest returns.
  uint64_t submit_control(ControlMessage message, uint32_t reply_type, bool is_seed = false,
                          uint32_t seed_order = 0) {
    const uint64_t seqno = ++seqno_;
    const uint64_t pad = wait_ring0_room(message.size);
    const uint32_t type = write_ring0_record(message, seqno, pad);
    if (reply_type != 0) {
      std::lock_guard<std::mutex> hold(lock_);
      waiters_.try_emplace(seqno, reply_type, type, is_seed, seed_order);
    }
    publish_ring0();
    return seqno;
  }

  template <typename Gone>
  int32_t await_control(uint64_t seqno, std::vector<uint8_t>* reply, const std::atomic<bool>* closed,
                        Gone gone) {
    std::unique_lock<std::mutex> hold(lock_);
    // Only this caller erases its stable node, after the final wait.
    auto it = waiters_.find(seqno);
    Waiter& waiter = it->second;
    const bool answered = wait_for_control_reply(hold, waiter.changed, waiter.done, closed, gone);
    if (answered && reply) *reply = std::move(waiter.reply);
    waiters_.erase(it);
    return answered ? kIOReturnSuccess : kIOReturnAborted;
  }

  template <typename Gone>
  int32_t post(ControlMessage message, uint32_t reply_type, std::vector<uint8_t>* reply,
               uint64_t* out_seqno, Gone gone, bool is_seed = false, uint32_t seed_order = 0,
               const std::atomic<bool>* closed = nullptr) {
    uint64_t seqno;
    {
      std::lock_guard<std::mutex> posting(post_lock_);
      seqno = submit_control(message, reply_type, is_seed, seed_order);
    }
    if (out_seqno) *out_seqno = seqno;
    return reply_type ? await_control(seqno, reply, closed, gone) : kIOReturnSuccess;
  }
  int32_t post(ControlMessage message, uint32_t reply_type = 0, std::vector<uint8_t>* reply = nullptr) {
    return post(message, reply_type, reply, nullptr, [] { return false; });
  }

  // Posts a pipeline create onto the control ring without waiting, reserving a deferred slot
  // and publishing its seqno before the device can observe the message. Returns kIOReturnNoResources
  // without touching the ring or seqno when the context or table has no free slot.
  int32_t post_deferred(uint32_t context, ControlMessage message, uint64_t* out_seqno,
                        const uint8_t* key) {
    std::lock_guard<std::mutex> posting(post_lock_);
    const uint64_t pad = wait_ring0_room(message.size);
    int slot = -1;
    {
      std::lock_guard<std::mutex> hold(lock_);
      slot = deferred_answers_.reserve(context, key);
    }
    if (slot < 0) return kIOReturnNoResources;
    const uint64_t seqno = ++seqno_;
    __atomic_store_n(deferred_answers_.seqnoOf(slot), seqno, __ATOMIC_RELEASE);
    write_ring0_record(message, seqno, pad);
    publish_ring0();
    if (out_seqno) *out_seqno = seqno;
    return kIOReturnSuccess;
  }

  void seed_shared_pipelines() {
    constexpr uint32_t kSeedBatch = 64;
    static_assert(kSeedBatch * SharedPipelines::kKeyedReplyBytes <= RGFX_CONTROL_RING_DATA_SIZE / 4,
                  "a seed's answers leave the completion ring room");
    uint32_t handed = 0;
    while (handed < SharedPipelines::kSeeds) {
      RgfxPipelineAnswersQuery query = {};
      query.header.type = RGFX_CMD_PIPELINE_ANSWERS;
      query.first = handed;
      query.most = kSeedBatch;
      std::vector<uint8_t> reply;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      const int32_t r = post(bytes_of(query), RGFX_EVT_COMPLETE, &reply, nullptr,
                             [&] { return std::chrono::steady_clock::now() >= deadline; },
                             true, handed);
      const uint32_t count = reply.size() >= sizeof(RgfxComplete) ? status_of(reply) : 0;
      if (r != kIOReturnSuccess || reply.size() < sizeof(RgfxComplete) || count > kSeedBatch) {
        VERBOSE("pipeline answers stopped at %u (result %d, count %u)", handed, r, count);
        break;
      }
      handed += count;
      if (count < kSeedBatch) break;
    }
    uint32_t kept = 0;
    {
      std::lock_guard<std::mutex> hold(lock_);
      kept = shared_pipelines_->size();
    }
    VERBOSE("pipeline answers: %u from earlier runs, %u kept", handed, kept);
  }

  // Posts `count` whole messages lying back to back at `messages`, each header's type and size
  // set, which no one waits for, on the control ring in their order under one hold of it, and
  // rings its doorbell once after them (the kext's postRun).
  void post_run(const uint8_t* messages, uint32_t count) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    std::lock_guard<std::mutex> posting(post_lock_);
    for (uint32_t i = 0; i < count; i++) {
      RgfxMsgHeader h = {};
      memcpy(&h, messages, sizeof h);
      h.seqno = ++seqno_;
      const uint64_t left = data - produced_ % data;
      const uint64_t pad = left < h.size ? left : 0;
      // Room for it: the host takes what is published so far as the ring is rung.
      for (int spins = 0; data - (produced_ - load64(ring0_submit() + kConsumer)) < pad + h.size; spins++) {
        store64(ring0_submit() + kProducer, produced_);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (load32(ring0_submit() + kConsumerIdle) == 1) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
        std::this_thread::sleep_for(std::chrono::microseconds(spins < 100 ? 50 : 1000));
      }
      if (pad) {
        uint32_t words[2] = {RGFX_MSG_PAD, static_cast<uint32_t>(pad)};
        memcpy(const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data), words,
               sizeof words);
        produced_ += pad;
      }
      uint8_t* at = const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data);
      memcpy(at, messages, h.size);
      memcpy(at, &h, sizeof h);
      produced_ += h.size;
      messages += h.size;
    }
    store64(ring0_submit() + kProducer, produced_);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (load32(ring0_submit() + kConsumerIdle) == 1) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
  }

  // A pipeline create's identity, for refused_pipelines_: its type, the libraries its
  // functions come from (the client's own obj_ids for them, stable across its retries), and
  // everything from the first name offset on - the descriptor proper and the message tail
  // (names, constants, layouts). Excluded: the header and the new pipeline's obj_id, which
  // the client picks afresh for every attempt. False for layouts this does not know (mesh).
  bool pipeline_refusal_key(uint32_t type, const uint8_t* message, uint64_t size, uint64_t* key) {
    size_t skip;
    if (type == RGFX_CMD_RENDER_PIPELINE_CREATE && size >= sizeof(RgfxRenderPipelineCreate))
      skip = offsetof(RgfxRenderPipelineCreate, vertex_name_offset);
    else if (type == RGFX_CMD_COMPUTE_PIPELINE_CREATE && size >= sizeof(RgfxComputePipelineCreate))
      skip = offsetof(RgfxComputePipelineCreate, name_offset);
    else
      return false;
    if (size <= skip) return false;
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const uint8_t* p, size_t n) {
      for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
      }
    };
    mix(reinterpret_cast<const uint8_t*>(&type), sizeof type);
    if (type == RGFX_CMD_RENDER_PIPELINE_CREATE) {
      RgfxRenderPipelineCreate m;
      memcpy(&m, message, sizeof m);
      mix(reinterpret_cast<const uint8_t*>(&m.vertex_library_obj_id), sizeof m.vertex_library_obj_id);
      mix(reinterpret_cast<const uint8_t*>(&m.fragment_library_obj_id), sizeof m.fragment_library_obj_id);
    } else {
      RgfxComputePipelineCreate m;
      memcpy(&m, message, sizeof m);
      mix(reinterpret_cast<const uint8_t*>(&m.function_library_obj_id), sizeof m.function_library_obj_id);
    }
    mix(message + skip, static_cast<size_t>(size - skip));
    *key = h ? h : 1;
    return true;
  }

  // A pipeline the device would not make: what draws with it stays blank or garbled (a
  // wallpaper, a widget), or its process aborts. Said without --verbose, with the client and
  // the function, at most 64 times a run.
  void pipeline_refused(const std::string& client, uint32_t type, const uint8_t* message, uint64_t size,
                        uint32_t status) {
    static std::atomic<uint32_t> refused{0};
    uint32_t n = ++refused;
    if (n > 64) return;
    std::string name, targets;
    if (type == RGFX_CMD_RENDER_PIPELINE_CREATE && size >= sizeof(RgfxRenderPipelineCreate)) {
      RgfxRenderPipelineCreate m;
      memcpy(&m, message, sizeof m);
      // Metal's numbers: the format, then the blend's source, destination and operation, of color and alpha.
      for (uint32_t i = 0; i < m.color_attachment_count && i < 8; ++i) {
        const RgfxColorAttachmentDesc& c = m.colors[i];
        if (!c.pixel_format) continue;
        char text[96];
        snprintf(text, sizeof text, ", color %u format %u", i, c.pixel_format);
        targets += text;
        if (!c.blending_enabled) continue;
        snprintf(text, sizeof text, " blend %u,%u,%u %u,%u,%u", c.source_rgb_blend_factor, c.destination_rgb_blend_factor,
                 c.rgb_blend_operation, c.source_alpha_blend_factor, c.destination_alpha_blend_factor, c.alpha_blend_operation);
        targets += text;
      }
      if (m.fragment_name_offset <= size && m.fragment_name_len <= size - m.fragment_name_offset)
        name.assign(reinterpret_cast<const char*>(message) + m.fragment_name_offset, m.fragment_name_len);
    } else if (type == RGFX_CMD_COMPUTE_PIPELINE_CREATE && size >= sizeof(RgfxComputePipelineCreate)) {
      RgfxComputePipelineCreate m;
      memcpy(&m, message, sizeof m);
      if (m.name_offset <= size && m.name_len <= size - m.name_offset)
        name.assign(reinterpret_cast<const char*>(message) + m.name_offset, m.name_len);
    }
    say("pipeline refused: client %s, %s pipeline %s%s: status %u%s", client.c_str(),
        type == RGFX_CMD_RENDER_PIPELINE_CREATE ? "render" : type == RGFX_CMD_COMPUTE_PIPELINE_CREATE ? "compute" : "other",
        name.empty() ? "(unnamed)" : name.c_str(), targets.c_str(), status, n == 64 ? " (no more of these this run)" : "");
  }

  static uint32_t status_of(const std::vector<uint8_t>& reply) {
    RgfxComplete complete = {};
    if (reply.size() < sizeof complete) return RGFX_STATUS_INVALID_ARGUMENT;
    memcpy(&complete, reply.data(), sizeof complete);
    return complete.status;
  }

  // ---- clients -----------------------------------------------------------------------------

  // Who is at the other end of `link`, for the log: its Windows process.
  static std::string peer_name(HANDLE link) {
    ULONG pid = 0;
    return GetNamedPipeClientProcessId(link, &pid) ? "process " + std::to_string(pid) : "?";
  }

  Client* new_client(HANDLE peer) {
    auto c = std::make_unique<Client>();
    c->name = peer_name(peer);
    const uint64_t key = std::random_device{}() | uint64_t{std::random_device{}()} << 32;
    std::lock_guard<std::mutex> hold(lock_);
    c->id = ++client_ids_;
    c->key = key ^ (c->id * 0x9e3779b97f4a7c15ull);
    c->connections = 1;
    Client* raw = c.get();
    clients_[c->id] = std::move(c);
    VERBOSE("client %llu opened (%s)", (unsigned long long)raw->id, raw->name.c_str());
    return raw;
  }

  Client* attach(uint64_t id, uint64_t key) {
    std::lock_guard<std::mutex> hold(lock_);
    auto it = clients_.find(id);
    if (it == clients_.end() || it->second->key != key || it->second->closed) return nullptr;
    it->second->connections++;
    return it->second.get();
  }

  // A connection of the client's ended: the client's close, at the first that does, and its
  // end at the last.
  void detach(Client* c) {
    bool closer = false;
    {
      std::unique_lock<std::mutex> hold(lock_);
      if (!c->closed) {
        c->closed = true;
        queue_waiters_.cancel(c->id);
        closer = true;
        c->wakes_changed.notify_all();
        deferred_changed_.notify_all();
        for (auto& [seqno, waiter] : waiters_) waiter.changed.notify_one();
        // Its calls in flight leave first: each sees the close at its next look.
        c->wakes_changed.wait(hold, [&] { return c->calls == 0; });
      }
    }
    if (closer) close_context(*c);
    std::lock_guard<std::mutex> hold(lock_);
    if (closer) c->drained = true;
    if (--c->connections == 0) {
      VERBOSE("client %llu gone (%s)", (unsigned long long)c->id, c->name.c_str());
      clients_.erase(c->id);
    }
  }

  // The context's close, as the kext's at a process's end: its queues no longer watched and
  // destroyed, its CONTEXT_CLOSE answered, then its id chunks and blocks free again.
  void close_context(Client& c) {
    std::vector<Queue> queues;
    std::map<uint64_t, uint64_t> blocks;
    bool had;
    {
      std::lock_guard<std::mutex> hold(lock_);
      queues.swap(c.queues);
      blocks.swap(c.blocks);
      if (!queues.empty()) queue_waiters_.removed();
      had = c.has_context;
    }
    if (!had) return;
    surface_let_go_all(c);
    for (const Queue& q : queues) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = q.create.obj_id;
      post(bytes_of(destroy));
    }
    RgfxContextClose close = {};
    close.header.type = RGFX_CMD_CONTEXT_CLOSE;
    close.context = c.context;
    std::vector<uint8_t> reply;
    post(bytes_of(close), RGFX_EVT_COMPLETE, &reply);
    const uint32_t status = status_of(reply);
    if (status != RGFX_STATUS_OK)
      say("context %u: its close was answered %u", c.context, status);
    // Before its slot is another's: the releases name the context.
    surfaces_release_unheld(c);
    // Once the device has answered, OpenContext and ResourceIds can reuse the slots
    // and chunks even while the detached blocks are still waiting to be cleared.
    {
      std::lock_guard<std::mutex> hold(lock_);
      deferred_answers_.drop(c.context);
      deferred_changed_.notify_all();
      rgfxIdChunksHand(id_owners_, RGFX_RESOURCE_ID_SMALL_CHUNKS, &c, nullptr);
      rgfxContextSlotsGive(slots_, c.first_unit, c.units);
      c.has_context = false;
    }
    if (!blocks.empty()) {
      {
        std::lock_guard<std::mutex> reclaim(blocks_lock_);
        reclaiming_ += static_cast<uint32_t>(blocks.size());
      }
      for (const auto& [offset, bytes] : blocks) {
        zero_block(offset, bytes);
        {
          std::lock_guard<std::mutex> reclaim(blocks_lock_);
          give_block(offset, bytes);
          --reclaiming_;
        }
        blocks_changed_.notify_all();
      }
    }
    VERBOSE("context %u closed (%zu queues, %zu blocks)", c.context, queues.size(), blocks.size());
  }

  // ikernel has already unmapped a freed block. A device release may still take a whole
  // frame, so don't serialize the guest's frees on those replies. Keep the range out of
  // free_ until the device confirms release AND the pages have been cleared. With surfaces
  // in place, the display's blocks retire separately through surface_drop().
  struct BlockReturn {
    Client* owner;
    uint64_t seqno, offset, bytes;
  };

  static constexpr uint64_t kDeferredBlock = 4 * 1024 * 1024;
  static constexpr size_t kReturnSlots = 8;

  // Under blocks_lock_. Keep the synchronous Free guarantee under pressure:
  // the next Alloc can need these exact pages, even if the reply takes longer
  // than the budget for waiting on unrelated releases. Use the last free span
  // as a cheap sufficient test, leaving room for a full batch and alignment.
  // The offset's low bit is at least as large as the original alignment.
  bool room_to_defer(uint64_t offset) const {
    if (free_.empty() || !offset) return false;
    const uint64_t align = offset & -offset;
    const uint64_t spare = free_.rbegin()->second;
    return spare >= align - 1 && spare - (align - 1) >= returns_.size() * kDeferredBlock;
  }

  void finish_return(const BlockReturn& block) {
    std::vector<uint8_t> reply;
    bool asked = false;
    await_control(block.seqno, &reply, nullptr, [&] {
      if (!asked) asked = present_none("a block's release waits", block.offset);
      return false;
    });
    const auto status = status_of(reply);
    if (status == RGFX_STATUS_OK) {
      reclaim_block(block.offset, block.bytes);
    } else {
      say("context %u: the release of the block at %#llx was answered %u; it stays held",
          block.owner->context, (unsigned long long)block.offset, status);
    }
  }

  void return_block(Client& c, const RgfxBlockRelease& release, bool had_queue) {
    BlockReturn block{&c, 0, release.offset, release.size};
    {
      std::lock_guard<std::mutex> posting(post_lock_);
      block.seqno = submit_control(bytes_of(release), RGFX_EVT_COMPLETE);
    }
    // Never hold the producer lock while taking the allocator lock or waiting.
    if (surfaces_in_place_ && !had_queue && block.bytes <= kDeferredBlock) {
      std::lock_guard<std::mutex> blocks(blocks_lock_);
      if (room_to_defer(block.offset)) {
        std::lock_guard<std::mutex> hold(lock_);
        if (!c.closed && returns_count_ < returns_.size()) {
          ++c.calls;  // Pin this context through the reply, including across detach().
          returns_[returns_count_] = block;
          ++returns_count_;
          returns_changed_.notify_one();
          return;
        }
      }
    }
    finish_return(block);
  }

  // A slow earlier release must not hold back an already answered one.
  // Only this worker takes these waiters out of the map (lock_ held).
  size_t ready_return() const {
    const size_t end = returns_count_;
    for (size_t i = 0; i < end; ++i)
      if (waiters_.at(returns_[i].seqno).done) return i;
    return end;
  }

  // Both locks held. Keep the order of the other entries: new arrivals
  // must never overtake an answered release while a context is closing.
  void pop_return(size_t i) {
    Client& owner = *returns_[i].owner;
    std::move(returns_.begin() + i + 1, returns_.begin() + returns_count_, returns_.begin() + i);
    --returns_count_;
    blocks_changed_.notify_all();  // A refused reply also changes which spans can become free.
    if (--owner.calls == 0 && owner.closed) owner.wakes_changed.notify_all();
  }

  void release_loop() {
    name_thread(L"gpu blocks");
    std::unique_lock<std::mutex> hold(lock_);
    for (;;) {
      returns_changed_.wait(hold, [&] { return returns_count_ != 0; });
      size_t i;
      if (!returns_changed_.wait_for(hold, std::chrono::milliseconds(200), [&] {
            i = ready_return();
            return i < returns_count_;
          })) {
        const uint64_t offset = returns_[0].offset;
        hold.unlock();
        present_none("a block's release waits", offset);
        hold.lock();
        continue;
      }
      const BlockReturn block = returns_[i];
      hold.unlock();
      finish_return(block);
      // Publish removal under the allocator's wait mutex too.
      std::lock_guard<std::mutex> blocks(blocks_lock_);
      hold.lock();
      pop_return(i);
    }
  }

  // ---- blocks (blocks_lock_ held) ----------------------------------------------------------

  struct BlockDeadline {
    std::chrono::steady_clock::time_point until{};
    uint64_t through = UINT64_MAX;  // fixed at the first wait, before releasing blocks_lock_
  };

  // Where would the caller's earlier frees offer a first fit?
  // Expand each such block into the free spans on either side, then merge
  // the at most eight intervals. No page is actually handed out here.
  std::optional<uint64_t> pending_fit(const Client& caller, uint64_t through,
                                      uint64_t bytes, uint64_t align) const {
    std::array<std::pair<uint64_t, uint64_t>, kReturnSlots> spans;
    size_t n = 0;
    for (size_t i = 0; i < returns_count_; ++i) {
      const auto& block = returns_[i];
      if (block.owner != &caller || block.seqno > through) continue;
      uint64_t lo = block.offset, hi = lo + block.bytes;
      auto next = free_.lower_bound(lo);
      if (next != free_.end() && next->first == hi) hi += next->second;
      if (next != free_.begin()) {
        const auto& prev = *std::prev(next);
        if (prev.first + prev.second == lo) lo = prev.first;
      }
      spans[n++] = {lo, hi};
    }
    std::sort(spans.begin(), spans.begin() + n);
    uint64_t at = 0, end = 0;
    for (size_t i = 0; i < n; ++i) {
      const auto [lo, hi] = spans[i];
      if (!i || lo > end) at = (lo + align - 1) & ~(align - 1);
      end = std::max(end, hi);
      if (at <= end && end - at >= bytes) return at;
    }
    return std::nullopt;
  }

  // Unrelated GPU work may need the allocating thread to progress. Give it
  // one bounded wait. The caller's own useful releases used to be synchronous:
  // wait for those as well as page clearing, returning regularly to check gone().
  bool wait_for_blocks(std::unique_lock<std::mutex>& blocks, BlockDeadline& deadline,
                       const Client* caller = nullptr, uint64_t bytes = 0, uint64_t align = 0) {
    constexpr auto interval = std::chrono::milliseconds(200);
    if (!returns_count_ && !reclaiming_) return false;
    const auto now = std::chrono::steady_clock::now();
    if (deadline.until == std::chrono::steady_clock::time_point{}) {
      deadline.until = now + interval;
      deadline.through = 0;
      for (size_t i = 0; i < returns_count_; ++i)
        deadline.through = std::max(deadline.through, returns_[i].seqno);
    }
    if (now < deadline.until) blocks_changed_.wait_until(blocks, deadline.until);
    else if (reclaiming_ || (caller && pending_fit(*caller, deadline.through, bytes, align)))
      blocks_changed_.wait_for(blocks, interval);
    else return false;
    return true;
  }

  bool take_block(uint64_t bytes, uint64_t align, uint64_t* offset,
                  const Client* caller = nullptr, uint64_t through = UINT64_MAX) {
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      const uint64_t at = (it->first + align - 1) & ~(align - 1);
      if (at < it->first || at - it->first > it->second || it->second - (at - it->first) < bytes) continue;
      // Taking a later fit now can permanently split the span a subsequent
      // larger allocation needs. Retry after the earlier release completes,
      // before changing free_. An earlier or equally good free fit can proceed.
      if (caller && returns_count_) {
        auto earlier = pending_fit(*caller, through, bytes, align);
        if (earlier && *earlier < at) return false;
      }
      const uint64_t lo = it->first, len = it->second;
      free_.erase(it);
      if (at > lo) free_[lo] = at - lo;
      if (lo + len > at + bytes) free_[at + bytes] = lo + len - (at + bytes);
      *offset = at;
      return true;
    }
    return false;
  }

  // Reclaim detached pages before taking blocks_lock_ so madvise/memset never stalls
  // other clients' allocations or surface creation.
  void zero_block(uint64_t offset, uint64_t bytes) {
    uint8_t* at = const_cast<uint8_t*>(region_) + offset;
    memset(at, 0, bytes);
  }

  // Zeroes detached pages off blocks_lock_, then returns the range to free_ and wakes waiters.
  void reclaim_block(uint64_t offset, uint64_t bytes) {
    {
      std::lock_guard<std::mutex> hold(blocks_lock_);
      ++reclaiming_;
    }
    zero_block(offset, bytes);
    {
      std::lock_guard<std::mutex> hold(blocks_lock_);
      give_block(offset, bytes);
      --reclaiming_;
    }
    blocks_changed_.notify_all();
  }

  // Returns an already-zeroed block to free_ (blocks_lock_ held).
  void give_block(uint64_t offset, uint64_t bytes) {
    auto next = free_.lower_bound(offset);
    if (next != free_.end() && next->first == offset + bytes) {
      bytes += next->second;
      next = free_.erase(next);
    }
    if (next != free_.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        prev->second += bytes;
        return;
      }
    }
    free_[offset] = bytes;
  }

  // Whether [offset, offset + length) lies in one of the client's blocks (lock_ held).
  static bool in_blocks(const Client& c, uint64_t offset, uint64_t length) {
    auto it = c.blocks.upper_bound(offset);
    if (it == c.blocks.begin()) return false;
    --it;
    return offset - it->first <= it->second && length <= it->second - (offset - it->first);
  }

  // ---- a client's calls ----------------------------------------------------------------------

  // Stops watching the client's queue `obj_id` and posts its destroy, where it is one of its
  // queues (the kext's destroyQueueIfTracked).
  bool destroy_queue_if_tracked(Client& c, uint64_t obj_id) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = std::find_if(c.queues.begin(), c.queues.end(),
                             [&](const Queue& q) { return q.create.obj_id == obj_id; });
      if (it == c.queues.end()) return false;
      c.queues.erase(it);
      queue_waiters_.removed();
    }
    RgfxObjectDestroy destroy = {};
    destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
    destroy.obj_id = obj_id;
    post(bytes_of(destroy));
    return true;
  }

  int32_t call(Client& c, HANDLE fd, const gpulink::Request& rq,
               const uint8_t* struct_in, gpulink::Reply& rp, std::vector<uint8_t>& struct_out) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (c.closed) return kIOReturnNotOpen;
      c.calls++;
    }
    const auto began = g_verbose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    int32_t r = dispatch(c, fd, rq, struct_in, rp, struct_out);
    const uint64_t took =
        g_verbose
            ? std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count()
            : 0;
    std::string call_log;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (--c.calls == 0 && c.closed) c.wakes_changed.notify_all();
      if (g_verbose) call_log = note_call(c, rq.op, rq.selector, took);
    }
    if (!call_log.empty()) say("%s", call_log.c_str());
    return r;
  }

  // -v: once a second while a client calls, its calls by operation and selector: how many, and
  // how long they took here in all (lock_ held). The wait for completions is listed apart and is
  // in neither sum: it is the process's completion thread asleep until its next completion, which
  // fills every second, with the screen still or at its full rate.
  std::string note_call(Client& c, uint32_t op, uint32_t selector, uint64_t micros) {
    const auto now = std::chrono::steady_clock::now();
    if (c.calls_noted.empty()) c.calls_since = now;
    auto& one = c.calls_noted[(uint64_t{op} << 32) | selector];
    one.first++;
    one.second += micros;
    if (now - c.calls_since < std::chrono::seconds(1)) return {};
    constexpr uint64_t kAsleep = (uint64_t{gpulink::kMethod} << 32) | kRgfxAccelMethodWaitCompletions;
    std::string all, asleep;
    uint64_t count = 0, sum = 0;
    for (const auto& [key, v] : c.calls_noted) {
      char text[80];
      snprintf(text, sizeof text, " %u/%#x:%llux%.1fms", static_cast<unsigned>(key >> 32),
               static_cast<unsigned>(key & 0xffffffff), (unsigned long long)v.first, v.second / 1e3);
      if (key == kAsleep) {
        asleep = std::string(" asleep for completions:") + text;
        continue;
      }
      all += text;
      count += v.first, sum += v.second;
    }
    if (!c.submits_noted.empty()) all += "; submits by type";
    for (const auto& [type, n] : c.submits_noted) all += " " + std::to_string(type) + ":" + std::to_string(n);
    c.submits_noted.clear();
    if (c.refusal_cache_hits) {
      all += "; refusal cache hits " + std::to_string(c.refusal_cache_hits);
      c.refusal_cache_hits = 0;
    }
    if (!all.empty() && !asleep.empty()) all += ";";
    all += asleep;
    std::string line = format_log(
        "calls: %s: %llu in %.2f s, %.1f ms here;%s", c.name.c_str(), (unsigned long long)count,
        std::chrono::duration<double>(now - c.calls_since).count(), sum / 1e3, all.c_str());
    c.calls_noted.clear();
    return line;
  }

  int32_t dispatch(Client& c, HANDLE fd, const gpulink::Request& rq,
                   const uint8_t* struct_in, gpulink::Reply& rp, std::vector<uint8_t>& struct_out) {
    const uint64_t* in = rq.in;
    uint64_t* out = rp.out;
    const uint32_t n_in = rq.scalars_in, n_out = rq.scalars_out;
    // The device's feature word as the kext answers it: bits 0 to 2 as the host offers them,
    // and from bit 3 those the driver took.
    const uint64_t word = (features_ & 7) | (taken_ & ~uint64_t{7});
    auto gone = [&] {
      if (peer_gone(fd)) return true;
      return c.closed.load();
    };
    if (rq.op != gpulink::kMethod) return event_call(c, rq, rp, gone);
    switch (rq.selector) {
      case kRgfxAccelMethodFeatures:
        if (n_in != 0 || n_out != 3) return kIOReturnBadArgument;
        out[0] = word;
        // surface_block only accepts cached blocks. Tell the bundle to check their rows
        // against the cache's copy alignment. A linear texture's stricter alignment sends
        // Safari tiles to private copies that the compositor cannot share with WebKit.
        if (surfaces_in_place_) out[0] |= RGFX_FEATURE_SURFACE_CACHE_EVERY;
        out[1] = kRgfxKextFeatureZeroedBlocks | kRgfxKextFeatureContextSpan | batch_features_ |
                 kRgfxKextFeatureDeferredAnswers |
                 (taken_ & RGFX_FEATURE_PIPELINE_KEYS ? uint64_t{kRgfxKextFeatureSharedPipelines} : 0) |
                 (taken_ & RGFX_FEATURE_SHARED_EVENT_NAMES ? uint64_t{kRgfxKextFeatureSharedEvents} : 0);
        out[2] = kRgfxSelectorMap;
        return kIOReturnSuccess;
      case kRgfxAccelMethodDeviceInfo: {
        const uint64_t all = sizeof(RgfxDeviceInfo) + sizeof(RgfxVideoCaps);
        if (n_in != 0 || rq.struct_in_size != 0 ||
            (rq.struct_out_max != sizeof(RgfxDeviceInfo) && rq.struct_out_max != all))
          return kIOReturnBadArgument;
        const uint8_t* info = const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET;
        struct_out.assign(info, info + rq.struct_out_max);
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodOpenContext: {
        // Five outputs, or a sixth of the span. A bundle that asks for five picks through
        // RGFX_CONTEXT_VA_SPAN, so its context holds that span. The doorbell page is a
        // feature this kext's word lacks.
        const bool span_asked = n_out == 6;
        if (n_in != 0 || (n_out != 5 && !span_asked)) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(lock_);
        if (!c.has_context) {
          const uint32_t want = span_asked ? context_units_ : kRgfxContextOldSpanUnits;
          uint32_t first = 0;
          if (!rgfxContextSlotsTake(slots_, want, true, &first)) {
            say("every context slot is held (%u of %u units free, %u asked)", slots_.freeUnits,
                kRgfxContextUnits, want);
            return kIOReturnNoResources;
          }
          c.first_unit = first;
          c.units = want;
          c.context = next_context_;
          next_context_ = next_context_ + 1 < kContextNumberLimit ? next_context_ + 1 : 1;
          c.has_context = true;
          VERBOSE("client %llu: context %u at unit %u (%u units)", (unsigned long long)c.id, c.context,
                  first, want);
        }
        const uint64_t span = static_cast<uint64_t>(c.units) * RGFX_CONTEXT_VA_UNIT;
        if (!span_asked && span < RGFX_CONTEXT_VA_SPAN) return kIOReturnBadArgument;
        out[0] = c.context;
        out[1] = static_cast<uint64_t>(c.context) << RGFX_CONTEXT_OBJ_ID_SHIFT;
        out[2] = rgfxContextBase(c.first_unit);
        out[3] = 0;  // the window's base: ikernel's, in the process
        out[4] = size_;
        if (span_asked) out[5] = span;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodResourceIds: {
        if (n_out != 1 && n_out != 2) return kIOReturnBadArgument;
        RgfxIdGrant g;
        {
          std::lock_guard<std::mutex> hold(lock_);
          if (!c.has_context) return kIOReturnBadArgument;
          g = rgfxIdChunkGrant(id_owners_, word, &c);
        }
        if (g.first < 0) {
          say("context %u: every resource-id chunk is held", c.context);
          return kIOReturnNoResources;
        }
        // The device learns of the chunk before the process does.
        RgfxResourceIdChunk grant = {};
        grant.header.type = g.type;
        grant.context = c.context;
        grant.chunk = g.chunk;
        post(bytes_of(grant));
        out[0] = g.firstId;
        if (n_out == 2) out[1] = static_cast<uint64_t>(g.units) * RGFX_RESOURCE_ID_SMALL_CHUNK;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodAlloc: {
        if (n_in != 2 || n_out != 1) return kIOReturnBadArgument;
        const uint64_t size = in[0], align = std::max<uint64_t>(in[1], kPage);
        if (size == 0 || size > size_ || (align & (align - 1)) != 0 || align > size_)
          return kIOReturnBadArgument;
        const uint64_t bytes = (size + kPage - 1) & ~(kPage - 1);
        uint64_t offset = 0;
        BlockDeadline deadline{};
        {
          std::unique_lock<std::mutex> blocks(blocks_lock_);
          for (;;) {
            {
              std::lock_guard<std::mutex> hold(lock_);
              if (!c.has_context) return kIOReturnBadArgument;
              if (take_block(bytes, align, &offset, &c, deadline.through)) {
                c.blocks[offset] = bytes;
                break;
              }
            }
            if (!wait_for_blocks(blocks, deadline, &c, bytes, align)) {
              // Preserve the first failure and count retries. Never write the log while other
              // clients are waiting for this allocator (including the thread returning memory).
              const uint64_t misses = ++c.block_misses;
              const uint64_t now = record_now_ns();
              if (misses == 1 || now - c.last_miss_log_ns >= 1000000000ull) {
                c.last_miss_log_ns = now;
                uint64_t left = 0, largest = 0;
                for (const auto& range : free_) {
                  left += range.second;
                  largest = std::max(largest, range.second);
                }
                blocks.unlock();
                say("context %u: no room for a block of %llu bytes (%llu misses, %llu KiB free, largest %llu KiB)",
                    c.context, (unsigned long long)bytes, (unsigned long long)misses,
                    (unsigned long long)(left >> 10), (unsigned long long)(largest >> 10));
              }
              return kIOReturnNoMemory;
            }
            blocks.unlock();
            const bool is_gone = gone();
            blocks.lock();
            if (is_gone) return kIOReturnAborted;
          }
        }
        // Its grant is on the control ring before the process learns of the block.
        RgfxBlockGrant grant = {};
        grant.header.type = RGFX_CMD_BLOCK_GRANT;
        grant.context = c.context;
        grant.offset = offset;
        grant.size = bytes;
        post(bytes_of(grant));
        out[0] = offset;
        rp.map_offset = offset;
        rp.map_size = bytes;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodFree: {
        if (n_in != 1) return kIOReturnBadArgument;
        uint64_t bytes = 0;
        bool had_queue = false;
        {
          std::lock_guard<std::mutex> hold(lock_);
          auto it = c.blocks.find(in[0]);
          if (it == c.blocks.end()) return kIOReturnBadArgument;
          bytes = it->second;
          // No longer the client's to name. A queue whose ring lies in it is the client's to
          // destroy first; one left is no longer watched.
          c.blocks.erase(it);
          auto in_block = [&](uint64_t at) { return at >= in[0] && at - in[0] < bytes; };
          auto rm = std::remove_if(c.queues.begin(), c.queues.end(), [&](const Queue& q) {
            return in_block(q.create.submit_offset) || in_block(q.create.complete_offset);
          });
          if (rm != c.queues.end()) {
            had_queue = true;
            c.queues.erase(rm, c.queues.end());
            queue_waiters_.removed();
          }
        }
        // Given out again once the device has answered its release OK.
        RgfxBlockRelease release = {};
        release.header.type = RGFX_CMD_BLOCK_RELEASE;
        release.context = c.context;
        release.offset = in[0];
        release.size = bytes;
        return_block(c, release, had_queue);
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodQueueCreate: {
        const bool flagged = n_in == 7;
        if ((n_in != 6 && !flagged) || n_out != (flagged ? 2u : 1u)) return kIOReturnBadArgument;
        if (flagged && in[6] > UINT32_MAX) return kIOReturnBadArgument;
        const uint32_t granted = flagged ? rgfxQueueFlagsGranted(static_cast<uint32_t>(in[6]), word) : 0;
        struct {
          RgfxQueueCreate create;
          RgfxQueueCreateFlags tail;
        } message = {};
        RgfxQueueCreate& open = message.create;
        open.header.type = RGFX_CMD_QUEUE_CREATE;
        open.obj_id = in[0];
        open.submit_offset = in[1];
        open.complete_offset = in[2];
        open.submit_data_size = static_cast<uint32_t>(in[3]);
        open.complete_data_size = static_cast<uint32_t>(in[4]);
        open.priority = static_cast<uint32_t>(in[5]);
        open.vector = RGFX_CONTROL_VECTOR;
        message.tail.flags = granted;
        {
          std::lock_guard<std::mutex> hold(lock_);
          // The queue's id is in the context's range, and each of its rings lies in one of
          // the client's own blocks.
          if (!c.has_context || (open.obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context ||
              !in_blocks(c, open.submit_offset, RGFX_RING_HEADER_SIZE + uint64_t{open.submit_data_size}) ||
              !in_blocks(c, open.complete_offset, RGFX_RING_HEADER_SIZE + uint64_t{open.complete_data_size}))
            return kIOReturnBadArgument;
          // Watched before the device has it, so no completion comes before the watch.
          Queue q;
          q.create = open;
          q.last_producer = load64(region_ + open.complete_offset + kProducer);
          c.queues.push_back(q);
        }
        std::vector<uint8_t> reply;
        post(granted ? bytes_of(message) : bytes_of(open), RGFX_EVT_COMPLETE, &reply);
        const uint32_t status = status_of(reply);
        if (status != RGFX_STATUS_OK) {
          std::lock_guard<std::mutex> hold(lock_);
          auto it = std::find_if(c.queues.begin(), c.queues.end(),
                                 [&](const Queue& q) { return q.create.obj_id == open.obj_id; });
          if (it != c.queues.end()) {
            c.queues.erase(it);
            queue_waiters_.removed();
          }
        }
        out[0] = status;
        if (flagged) out[1] = granted;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodQueueDestroy:
        if (n_in != 1) return kIOReturnBadArgument;
        destroy_queue_if_tracked(c, in[0]);
        return kIOReturnSuccess;
      case kRgfxAccelMethodSubmit: {
        const uint64_t flags = n_in >= 1 ? in[0] : 0;
        const bool shared_asked = (flags & kRgfxSubmitShared) != 0;
        const bool defer_asked = (flags & kRgfxSubmitDeferred) != 0;
        const bool shaped = shared_asked
            ? (n_in == 1 + kRgfxSubmitKeyWords && n_out == 2 && !defer_asked)
            : (n_in <= 1 && n_out == 1);
        if (!shaped || (flags & ~uint64_t{kRgfxSubmitDeferred | kRgfxSubmitShared}) != 0)
          return kIOReturnBadArgument;
        const uint64_t size = rq.struct_in_size;
        if (size < sizeof(RgfxMsgHeader) + sizeof(uint64_t) || size % 8 || size > kLifecycleMessageMax)
          return kIOReturnBadArgument;
        uint32_t type = 0;
        uint64_t obj_id = 0;
        memcpy(&type, struct_in, sizeof type);
        memcpy(&obj_id, struct_in + sizeof(RgfxMsgHeader), sizeof obj_id);
        const bool pipeline = rgfxSubmitIsPipelineCreate(type);
        // Creates and destroys of the client's own objects only.
        if (!c.has_context || !rgfxSubmitAdmitted(type) || (obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context ||
            ((defer_asked || shared_asked) && !pipeline))
          return kIOReturnBadArgument;
        // A destroy of one of the client's queues goes the way QueueDestroy does.
        if (rgfxSubmitRoutesQueueDestroy(type) && destroy_queue_if_tracked(c, obj_id)) {
          out[0] = 0;
          return kIOReturnSuccess;
        }
        // The region the message names lies in the client's own blocks.
        RgfxRegionSpan spans[kRgfxMaxRegionSpans];
        const int span_count = rgfxRegionSpans(type, struct_in, size, spans);
        if (span_count < 0) return kIOReturnBadArgument;
        {
          std::lock_guard<std::mutex> hold(lock_);
          for (int i = 0; i < span_count; i++)
            if (!in_blocks(c, spans[i].offset, spans[i].length)) return kIOReturnBadArgument;
        }
        if (type == RGFX_CMD_HEAP_TEXTURE_SIZE_AND_ALIGN && size == sizeof(RgfxHeapTextureSizeAndAlign)) {
          const SizeDescKey key = make_size_key(struct_in + offsetof(RgfxHeapTextureSizeAndAlign, desc));
          RgfxSizeAndAlign ans = {};
          bool answered = lookup_size_cache(key, &ans);
          if (!answered &&
              rvg_graphics_device_heap_texture_size(device_, struct_in, size,
                                                    reinterpret_cast<uint8_t*>(&ans), sizeof(ans)) == RVG_OK &&
              ans.header.type == RGFX_EVT_SIZE_AND_ALIGN) {
            ans.header.seqno = 0;
            if (ans.status == RGFX_STATUS_OK) store_size_cache(key, ans);
            answered = true;
          }
          if (answered) {
            ans.header.seqno = 0;
            const auto* raw = reinterpret_cast<const uint8_t*>(&ans);
            const size_t n = std::min<size_t>({sizeof(ans), rq.struct_out_max, kLifecycleReplyMax});
            out[0] = 0;
            struct_out.assign(raw, raw + n);
            return kIOReturnSuccess;
          }
        }
        // A pipeline create the device has recently refused: answer from the cache with a
        // fresh seqno and the current pipeline's obj_id, without posting it for translation
        // again. Entries expire after kRefusalCacheTtl so a transient refusal (e.g. sampler
        // index exhaustion) can recover once capacity returns.
        uint64_t refusal_key = 0;
        if (!defer_asked && pipeline &&
            pipeline_refusal_key(type, struct_in, size, &refusal_key)) {
          std::vector<uint8_t> cached;
          {
            std::lock_guard<std::mutex> hold(lock_);
            auto it = refused_pipelines_.find(refusal_key);
            if (it != refused_pipelines_.end()) {
              if (std::chrono::steady_clock::now() - it->second.at < kRefusalCacheTtl) {
                cached = it->second.reply;
                if (g_verbose) c.refusal_cache_hits++;
              } else {
                refused_pipelines_.erase(it);
              }
            }
          }
          if (cached.size() >= sizeof(RgfxPipelineReflection)) {
            uint64_t seqno;
            {
              std::lock_guard<std::mutex> posting(post_lock_);
              seqno = ++seqno_;
            }
            RgfxPipelineReflection refl;
            memcpy(&refl, cached.data(), sizeof refl);
            refl.header.seqno = seqno;
            refl.obj_id = obj_id;
            memcpy(cached.data(), &refl, sizeof refl);
            out[0] = seqno;
            if (shared_asked) out[1] = 0;
            const size_t n = std::min<size_t>({cached.size(), rq.struct_out_max, kLifecycleReplyMax});
            struct_out.assign(cached.begin(), cached.begin() + static_cast<ptrdiff_t>(n));
            return kIOReturnSuccess;
          }
        }
        // The answers the client waits for (the kext's submitMethod).
        uint32_t reply_type = 0;
        if (rgfxSubmitIsPipelineCreate(type))
          reply_type = RGFX_EVT_PIPELINE_REFLECTION;
        else if (type == RGFX_CMD_HEAP_TEXTURE_SIZE_AND_ALIGN)
          reply_type = RGFX_EVT_SIZE_AND_ALIGN;
        else if (type == RGFX_CMD_SAMPLER_CREATE)
          reply_type = RGFX_EVT_SAMPLER_STATE;
        else if (type == RGFX_CMD_ICB_CREATE)
          reply_type = RGFX_EVT_ICB_STATE;
        else if (type == RGFX_CMD_RATE_MAP_CREATE || type == RGFX_CMD_RATE_MAP_RESET)
          reply_type = RGFX_EVT_RATE_MAP_STATE;
        else if (type == RGFX_CMD_RATE_MAP_QUERY)
          reply_type = RGFX_EVT_RATE_MAP_ANSWER;
        else if (type == RGFX_CMD_FUNCTION_HANDLE_CREATE || type == RGFX_CMD_FUNCTION_TABLE_CREATE)
          reply_type = RGFX_EVT_FUNCTION_POINTER_STATE;
        else if (type == RGFX_CMD_LIBRARY_CREATE || type == RGFX_CMD_LIBRARY_LOOKUP ||
                 type == RGFX_CMD_ARGUMENT_LAYOUT || type == RGFX_CMD_DYNAMIC_LIBRARY_CREATE ||
                 type == RGFX_CMD_PAGES_BUFFER_ADDRESS ||
                 (type == RGFX_CMD_LIBRARY_FROM_REGION && last_library_chunk(struct_in, size)))
          reply_type = RGFX_EVT_COMPLETE;
        if (g_trace || (g_trace_pipelines && pipeline)) note_texture(struct_in, size);
        if (g_verbose) {
          // For the client's `calls:` line: which messages still come one a call.
          std::lock_guard<std::mutex> hold(lock_);
          c.submits_noted[type]++;
        }
        std::vector<uint8_t> reply;
        uint64_t seqno = 0;
        if (type == RGFX_CMD_TEXTURE_FROM_IOSURFACE && size >= sizeof(RgfxTextureFromIOSurface)) {
          RgfxTextureFromIOSurface texture;
          memcpy(&texture, struct_in, sizeof texture);
          constexpr uint32_t kShaderRead = 1;
          if (texture.desc.usage == kShaderRead && !wait_for_surface_writers(c, texture.iosurface_id, gone))
            return kIOReturnAborted;  // no view was posted
        }
        bool deferred = false, shared_hit = false;
        RgfxPipelineReflection kept = {};
        uint8_t shared_key[kRgfxSubmitKeyWords * sizeof(uint64_t)] = {};
        if (shared_asked) memcpy(shared_key, &in[1], sizeof shared_key);
        bool found_shared = false;
        if (shared_asked && shared_pipelines_) {
          std::lock_guard<std::mutex> hold(lock_);
          found_shared = shared_pipelines_->find(shared_key, 0, obj_id, &kept);
        }
        int32_t r = kIOReturnSuccess;
        if (defer_asked || found_shared) {
          r = post_deferred(c.context, {struct_in, size}, &seqno, shared_asked ? shared_key : nullptr);
          deferred = (r == kIOReturnSuccess);
          if (r == kIOReturnNoResources) r = kIOReturnSuccess;
          if (deferred && shared_asked) {
            shared_hit = true;
            kept.header.seqno = seqno;
            const auto bytes = bytes_of(kept);
            reply.assign(bytes.data, bytes.data + bytes.size);
          }
        }
        if (!deferred && r == kIOReturnSuccess) {
          r = post({struct_in, size}, reply_type, &reply, &seqno, gone, false, 0, &c.closed);
          if (r == kIOReturnSuccess && pipeline && shared_pipelines_) {
            std::lock_guard<std::mutex> hold(lock_);
            shared_pipelines_->learn(reply.data(), static_cast<uint32_t>(reply.size()));
          }
        }
        bool closed_since;
        {
          std::lock_guard<std::mutex> hold(lock_);
          closed_since = c.closed;
        }
        const bool posted = (r == kIOReturnSuccess || r == kIOReturnAborted);
        if (rgfxSubmitDestroysBehind(type, posted, r == kIOReturnAborted, closed_since)) {
          // Not answered for an asker that has gone, or made for a context that is closing:
          // destroyed, so the device keeps nothing of it.
          RgfxObjectDestroy destroy = {};
          destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
          destroy.obj_id = obj_id;
          post(bytes_of(destroy));
        }
        if (deferred && closed_since) {
          std::lock_guard<std::mutex> hold(lock_);
          deferred_answers_.forget(seqno);
        }
        // Only the device's own refusal: the reflection's status, not a transport error or an
        // asker that went away.
        if (!deferred && reply_type == RGFX_EVT_PIPELINE_REFLECTION && r == kIOReturnSuccess) {
          RgfxPipelineReflection reflection = {};
          if (reply.size() >= sizeof reflection) {
            memcpy(&reflection, reply.data(), sizeof reflection);
            if (reflection.status != RGFX_PIPELINE_OK) {
              pipeline_refused(c.name, type, struct_in, size, reflection.status);
              if (refusal_key) {
                std::lock_guard<std::mutex> hold(lock_);
                const auto now = std::chrono::steady_clock::now();
                if (refused_pipelines_.size() >= 512) {
                  for (auto it = refused_pipelines_.begin(); it != refused_pipelines_.end();)
                    it = (now - it->second.at >= kRefusalCacheTtl) ? refused_pipelines_.erase(it) : ++it;
                  if (refused_pipelines_.size() >= 512) refused_pipelines_.clear();
                }
                refused_pipelines_[refusal_key] = {reply, now};
              }
            }
          }
        }
        if (r != kIOReturnSuccess) return r;
        if (type == RGFX_CMD_HEAP_TEXTURE_SIZE_AND_ALIGN && size == sizeof(RgfxHeapTextureSizeAndAlign) &&
            reply.size() >= sizeof(RgfxSizeAndAlign)) {
          RgfxSizeAndAlign ans = {};
          memcpy(&ans, reply.data(), sizeof(ans));
          if (ans.header.type == RGFX_EVT_SIZE_AND_ALIGN && ans.status == RGFX_STATUS_OK) {
            ans.header.seqno = 0;
            store_size_cache(make_size_key(struct_in + offsetof(RgfxHeapTextureSizeAndAlign, desc)), ans);
          }
        }
        out[0] = seqno;
        if (shared_asked) out[1] = shared_hit ? 1 : 0;
        const size_t n = std::min<size_t>({reply.size(), rq.struct_out_max, kLifecycleReplyMax});
        struct_out.assign(reply.begin(), reply.begin() + static_cast<ptrdiff_t>(n));
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodTakeAnswers: {
        if (!c.has_context || n_in != 1 || n_out != 1 || rq.struct_out_max == 0)
          return kIOReturnBadArgument;
        const uint64_t wait_for = in[0];
        const uint32_t cap = static_cast<uint32_t>(std::min<uint64_t>(rq.struct_out_max, gpulink::kStructMax));
        std::unique_lock<std::mutex> hold(lock_);
        constexpr auto kPeerCheck = std::chrono::milliseconds(200);
        auto next_check = std::chrono::steady_clock::now() + kPeerCheck;
        while (wait_for != 0 && !c.closed &&
               deferred_answers_.state(c.context, wait_for) == DeferredAnswers::kWaiting) {
          deferred_changed_.wait_until(hold, next_check);
          if (c.closed || deferred_answers_.state(c.context, wait_for) != DeferredAnswers::kWaiting)
            break;
          if (std::chrono::steady_clock::now() >= next_check) {
            hold.unlock();
            const bool is_gone = peer_gone(fd);
            hold.lock();
            next_check = std::chrono::steady_clock::now() + kPeerCheck;
            if (is_gone) break;
          }
        }
        struct_out.resize(cap);
        uint32_t count = 0;
        const uint32_t used = deferred_answers_.take(c.context, struct_out.data(), cap, &count);
        struct_out.resize(used);
        out[0] = count;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodSubmitBatch: {
        // The client's messages no one waits for, in one call (the kext's submitBatchMethod):
        // each checked as Submit checks one, all before any is posted.
        const bool publishes = n_in == 3;
        const uint64_t size = rq.struct_in_size;
        if (!c.has_context || (n_in != 0 && !publishes) || n_out != (publishes ? 2u : 1u) || size == 0 ||
            size > kRgfxSubmitBatchBytes || (publishes && (in[2] & ~uint64_t{kRgfxPublishFlags}) != 0))
          return kIOReturnBadArgument;
        auto header_at = [&](uint64_t at) {
          RgfxMsgHeader h;
          memcpy(&h, struct_in + at, sizeof h);
          return h;
        };
        auto obj_at = [&](uint64_t at) {
          uint64_t obj_id = 0;
          memcpy(&obj_id, struct_in + at + sizeof(RgfxMsgHeader), sizeof obj_id);
          return obj_id;
        };
        uint32_t count = 0;
        for (uint64_t at = 0; at < size; count++) {
          if (size - at < sizeof(RgfxMsgHeader) + sizeof(uint64_t)) return kIOReturnBadArgument;
          const RgfxMsgHeader h = header_at(at);
          if (h.size == 0 || h.size != rgfxSubmitBatchSize(h.type) || h.size > size - at)
            return kIOReturnBadArgument;
          if ((obj_at(at) >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context) return kIOReturnBadArgument;
          at += h.size;
        }
        if (g_trace)
          for (uint64_t at = 0; at < size; at += header_at(at).size) note_texture(struct_in + at, header_at(at).size);
        auto queue_listed = [&](uint64_t obj_id) {
          std::lock_guard<std::mutex> hold(lock_);
          return std::any_of(c.queues.begin(), c.queues.end(),
                             [&](const Queue& q) { return q.create.obj_id == obj_id; });
        };
        // In their order: the runs between the client's queues' destroys under one hold of the
        // ring each, and each queue's destroy routed as Submit routes it.
        uint64_t from_at = 0, at = 0;
        for (uint32_t i = 0, from = 0; i <= count; i++) {
          if (i < count && !(rgfxSubmitRoutesQueueDestroy(header_at(at).type) && queue_listed(obj_at(at)))) {
            at += header_at(at).size;
            continue;
          }
          if (i > from) post_run(struct_in + from_at, i - from);
          if (i < count) {
            if (!destroy_queue_if_tracked(c, obj_at(at))) post_run(struct_in + at, 1);
            at += header_at(at).size;
          }
          from = i + 1;
          from_at = at;
        }
        // The creates posted for a context that closed since: destroyed behind them.
        if (c.closed.load()) {
          at = 0;
          for (uint32_t i = 0; i < count; i++) {
            if (rgfxSubmitDestroysBehind(header_at(at).type, true, false, true)) {
              RgfxObjectDestroy destroy = {};
              destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
              destroy.obj_id = obj_at(at);
              post(bytes_of(destroy));
            }
            at += header_at(at).size;
          }
        }
        // The queue's command buffer after every message, as the bundle would publish it once
        // the call returned (RgfxQueuePublish.hpp).
        if (publishes) {
          struct Ring {
            volatile uint8_t* header;
            void storeProducer(uint64_t producer) { store64(header + kProducer, producer); }
            void fullFence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
            uint32_t consumerIdle() { return load32(header + kConsumerIdle); }
          };
          bool kept = false, rings = false;
          uint32_t word = 0;
          {
            std::lock_guard<std::mutex> hold(lock_);
            auto it = std::find_if(c.queues.begin(), c.queues.end(),
                                   [&](const Queue& q) { return q.create.obj_id == in[0]; });
            if (it != c.queues.end() && it->create.submit_offset <= UINT32_MAX) {
              Ring ring = {region_ + it->create.submit_offset};
              kept = true;
              rings = rgfxQueuePublish(ring, static_cast<uint32_t>(it->create.submit_offset), in[1], in[2], &word);
            }
          }
          const double before = g_trace ? trace_now_ms() : 0;
          if (rings) write_reg(RGFX_REG_DOORBELL, word);
          if (g_trace)
            say("pub %s: producer %llu flags %llu rung %d at %.2f, write took %.2f", c.name.c_str(),
                (unsigned long long)in[1], (unsigned long long)in[2], rings, before, trace_now_ms() - before);
          out[1] = kept ? 1 : 0;
        }
        out[0] = count;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodDoorbell: {
        if (n_in != 1 || in[0] > UINT32_MAX) return kIOReturnBadArgument;
        // A queue's ring, never the control ring, which is this process's alone.
        if (in[0] == RGFX_CONTROL_RING_ID) return kIOReturnBadArgument;
        if (g_trace) say("bell %s: %llu at %.2f", c.name.c_str(), (unsigned long long)in[0], trace_now_ms());
        write_reg(RGFX_REG_DOORBELL, static_cast<uint32_t>(in[0]));
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodWaitCompletions: {
        if ((n_in != 1 && n_in != 2) || n_out != 1) return kIOReturnBadArgument;
        std::unique_lock<std::mutex> hold(lock_);
        constexpr auto kPeerCheck = std::chrono::milliseconds(200);
        auto next_check = std::chrono::steady_clock::now() + kPeerCheck;
        while (c.wakes == in[0] && !c.closed) {
          c.wakes_changed.wait_until(hold, next_check);
          if (c.wakes != in[0] || c.closed) break;
          if (std::chrono::steady_clock::now() >= next_check) {
            hold.unlock();
            const bool is_gone = peer_gone(fd);
            hold.lock();
            next_check = std::chrono::steady_clock::now() + kPeerCheck;
            if (is_gone) break;
          }
        }
        out[0] = c.wakes;
        if (c.closed) return kIOReturnNotOpen;
        return c.wakes == in[0] ? kIOReturnAborted : kIOReturnSuccess;
      }
      case kRgfxAccelMethodSurfaceBlock:
        // In place alone, as ikernel names the surface's pages in the surface RAM (two inputs
        // more than the bundle's six); a copy is the process's own to keep.
        if (n_in != 8 || n_out != 5) return kIOReturnUnsupported;
        return surface_block(c, in, struct_in, rq.struct_in_size, rp, gone);
      case kRgfxAccelMethodSurfaceBlockRelease:
        if (n_in != 1) return kIOReturnBadArgument;
        return surface_let_go(c, in[0]);
      case kRgfxAccelMethodSurfaceWrites: {
        // queue, seqno, count, then (block, IOSurfaceID) each: a command buffer's writes of
        // surfaces, which a CPU lock of one waits for.
        uint64_t words[3] = {};
        if (rq.struct_in_size < sizeof words || rq.struct_in_size % 8) return kIOReturnBadArgument;
        memcpy(words, struct_in, sizeof words);
        if (words[2] > (rq.struct_in_size - sizeof words) / 16) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(surface_lock_);
        for (uint64_t i = 0; i < words[2]; ++i) {
          uint64_t pair[2];
          memcpy(pair, struct_in + sizeof words + i * 16, sizeof pair);
          auto it = surfaces_.find(static_cast<uint32_t>(pair[1]));
          if (it == surfaces_.end() || it->second.offset != pair[0]) continue;
          it->second.written = true;
          surface_writes_.add(it->second.writes, words[0], words[1]);
        }
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodSurfaceRetire: {
        if (n_in != 2) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(surface_lock_);
        surface_writes_.retire(in[0], in[1]);
        // Keep current lifetime/disconnect progress wakes separate from writer targeting.
        if (surface_retire_waiters_) surface_changed_.notify_all();
        return kIOReturnSuccess;
      }
      default:
        return kIOReturnUnsupported;
    }
  }

  // ---- shared events' ports -------------------------------------------------------------------

  // A port's Export or Import by the client (the kext's RgfxSharedEventUserClient), posted as
  // the client's own asks are.
  template <typename Gone>
  int32_t event_call(Client& c, const gpulink::Request& rq, gpulink::Reply& rp, Gone gone) {
    const bool exporting = rq.op == gpulink::kEventExport;
    if (rq.scalars_in != 4 || rq.scalars_out != (exporting ? 1u : 2u)) return kIOReturnBadArgument;
    const uint64_t name = rq.in[0], ctx = rq.in[1], event = rq.in[2], listen = rq.in[3];
    if (!rgfxPortIdsInContext(ctx, event, listen)) return kIOReturnBadArgument;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (!c.has_context || c.context != ctx ||
          std::none_of(c.queues.begin(), c.queues.end(),
                       [&](const Queue& q) { return q.create.obj_id == listen; }))
        return kIOReturnBadArgument;
      auto it = events_.find(name);
      if (it == events_.end()) return kIOReturnBadArgument;
      if (exporting) {
        if (it->second.exported || it->second.exporting) return kIOReturnExclusiveAccess;
        it->second.exporting = true;
      } else if (!it->second.exported) {
        return kIOReturnNotReady;
      }
    }
    std::vector<uint8_t> reply;
    if (exporting) {
      const int32_t r = post(bytes_of(rgfxSharedEventNameMessage(event, name, listen)),
                             RGFX_EVT_COMPLETE, &reply, nullptr, gone);
      const uint32_t status = r == kIOReturnSuccess ? status_of(reply) : uint32_t{RGFX_STATUS_REFUSED};
      const bool named = r == kIOReturnSuccess && status == RGFX_STATUS_OK;
      {
        std::lock_guard<std::mutex> hold(lock_);
        auto it = events_.find(name);
        if (it != events_.end()) {
          it->second.exporting = false;
          it->second.exported = named;
        }
      }
      // A name posted and refused, or not answered, may still be taken: let go of behind it.
      if (!named) post(bytes_of(rgfxSharedEventUnnameMessage(name)));
      VERBOSE("context %u: event %#llx is port %llu's (status %u)", c.context,
              (unsigned long long)event, (unsigned long long)name, status);
      rp.out[0] = status;
      return r;
    }
    const int32_t r = post(bytes_of(rgfxSharedEventImportMessage(event, name, listen)),
                           RGFX_EVT_SHARED_EVENT_VALUE, &reply, nullptr, gone);
    if (r == kIOReturnAborted) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = event;
      post(bytes_of(destroy));
    }
    if (r != kIOReturnSuccess) return r;
    RgfxSharedEventValue answer = {};
    if (reply.size() < sizeof answer) return kIOReturnInternalError;
    memcpy(&answer, reply.data(), sizeof answer);
    rp.out[0] = answer.status;
    rp.out[1] = answer.value;
    return kIOReturnSuccess;
  }

  // No process holds the port: its name goes, and the display's event of it.
  void event_unname(uint64_t name) {
    EventPort e;
    bool found = false;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it != events_.end()) {
        found = true;
        e = it->second;
        display_events_.unlink(it->second);
        events_.erase(it);
        events_changed_.notify_all();
      }
    }
    if (!found) return;
    if (!e.display_obj && !e.exported && !e.exporting) return;
    // Invalidate the host port and wake its waiters before waiting for an
    // unrelated display operation. Its device object still lives until this
    // lock orders the destroy after any signal already being published.
    std::lock_guard<std::mutex> display(display_lock_);
    if (e.display_obj) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = e.display_obj;
      post(bytes_of(destroy));
    }
    if (e.exported || e.exporting) post(bytes_of(rgfxSharedEventUnnameMessage(name)));
  }

  // ---- surfaces in place --------------------------------------------------------------------

  // The command buffers a queue's completion ring says are complete, from its last look to
  // `producer` (lock_ held, the service thread): true where its count moved.
  static double trace_now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  // --trace: the size of each texture a client's message makes, by its object.
  void note_texture(const uint8_t* message, uint64_t size) {
    RgfxMsgHeader h;
    memcpy(&h, message, sizeof h);
    uint64_t obj_id = 0;
    memcpy(&obj_id, message + sizeof h, sizeof obj_id);
    std::pair<uint32_t, uint32_t> wh = {0, 0};
    uint32_t format = 0;
    // Where a buffer's bytes are in the region, for a kernel's uniforms.
    auto place = [&](uint64_t id, uint64_t at) {
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (where_.size() > 200000) where_.clear();
      where_[id] = at;
    };
    auto placed = [&](uint64_t id, uint64_t* at) {
      std::lock_guard<std::mutex> hold(trace_lock_);
      auto it = where_.find(id);
      if (it != where_.end()) *at = it->second;
      return it != where_.end();
    };
    if (h.type == RGFX_CMD_HEAP_OVER_HOST_MEMORY && size >= sizeof(RgfxHeapOverHostMemory)) {
      RgfxHeapOverHostMemory m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.region_offset);
    } else if (h.type == RGFX_CMD_HEAP_OVER_PAGES && size >= sizeof(RgfxHeapOverPages)) {
      RgfxHeapOverPages m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.block_offset);
    } else if (h.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY && size >= sizeof(RgfxBufferOverHostMemory)) {
      RgfxBufferOverHostMemory m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.region_offset);
    } else if (h.type == RGFX_CMD_BUFFER_OVER_PAGES && size >= sizeof(RgfxBufferOverPages)) {
      RgfxBufferOverPages m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.block_offset + m.offset);
    } else if (h.type == RGFX_CMD_BUFFER_AT_OFFSET && size >= sizeof(RgfxBufferAtOffset)) {
      RgfxBufferAtOffset m;
      memcpy(&m, message, sizeof m);
      uint64_t heap = 0;
      if (placed(m.heap_obj_id, &heap)) place(obj_id, heap + m.offset);
      return;
    } else if (h.type == RGFX_CMD_BUFFER_MANAGED_AT_OFFSET && size >= sizeof(RgfxBufferManagedAtOffset)) {
      RgfxBufferManagedAtOffset m;
      memcpy(&m, message, sizeof m);
      uint64_t heap = 0;
      if (placed(m.heap_obj_id, &heap)) place(obj_id, heap + m.offset);
      return;
    }
    // How the texture was made, for --trace-draws: h in a heap, p on its own, b over a buffer,
    // l linear over a buffer, i an IOSurface's, m managed, s shared, x a shared one opened,
    // v a view.
    char kind = 0;
    bool memoryless = false;  // (MTLStorageModeMemoryless: the letter in upper case)
    if (h.type == RGFX_CMD_TEXTURE_CREATE && size >= sizeof(RgfxTextureCreate)) {
      RgfxTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = m.heap_obj_id ? 'h' : 'p';
      memoryless = ((m.desc.options >> 4) & 0xf) == 3;
    } else if (h.type == RGFX_CMD_TEXTURE_FROM_IOSURFACE && size >= sizeof(RgfxTextureFromIOSurface)) {
      RgfxTextureFromIOSurface m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'i';
    } else if (h.type == RGFX_CMD_MANAGED_TEXTURE_CREATE && size >= sizeof(RgfxManagedTextureCreate)) {
      RgfxManagedTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'm';
    } else if (h.type == RGFX_CMD_TEXTURE_FROM_BUFFER && size >= sizeof(RgfxTextureFromBuffer)) {
      RgfxTextureFromBuffer m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'b';
    } else if (h.type == RGFX_CMD_LINEAR_TEXTURE_FROM_BUFFER && size >= sizeof(RgfxLinearTextureFromBuffer)) {
      RgfxLinearTextureFromBuffer m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'l';
    } else if (h.type == RGFX_CMD_SHARED_TEXTURE_CREATE && size >= sizeof(RgfxSharedTextureCreate)) {
      RgfxSharedTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 's';
    } else if (h.type == RGFX_CMD_SHARED_TEXTURE_IMPORT && size >= sizeof(RgfxSharedTextureImport)) {
      kind = 'x';
    } else if (h.type == RGFX_CMD_COMPUTE_PIPELINE_CREATE && size >= sizeof(RgfxComputePipelineCreate)) {
      RgfxComputePipelineCreate m;
      memcpy(&m, message, sizeof m);
      if (m.name_offset > size || m.name_len > size - m.name_offset) return;
      if (g_trace_pipelines)
        say("pipeline 0x%llx compute %.*s", (unsigned long long)obj_id, (int)m.name_len, message + m.name_offset);
      if (!g_trace) return;
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (names_.size() > 20000) names_.clear();
      names_[obj_id] = std::string(reinterpret_cast<const char*>(message) + m.name_offset, m.name_len);
      return;
    } else if (h.type == RGFX_CMD_RENDER_PIPELINE_CREATE && size >= sizeof(RgfxRenderPipelineCreate)) {
      RgfxRenderPipelineCreate m;
      memcpy(&m, message, sizeof m);
      if (m.fragment_name_offset > size || m.fragment_name_len > size - m.fragment_name_offset) return;
      if (g_trace_pipelines) {
        if (m.vertex_name_offset > size || m.vertex_name_len > size - m.vertex_name_offset) return;
        say("pipeline 0x%llx vertex %.*s fragment %.*s", (unsigned long long)obj_id,
            (int)m.vertex_name_len, message + m.vertex_name_offset,
            (int)m.fragment_name_len, message + m.fragment_name_offset);
      }
      if (!g_trace) return;
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (names_.size() > 20000) names_.clear();
      names_[obj_id] = std::string(reinterpret_cast<const char*>(message) + m.fragment_name_offset, m.fragment_name_len);
      return;
    } else if (h.type == RGFX_CMD_TEXTURE_VIEW && size >= sizeof(RgfxTextureView)) {
      RgfxTextureView m;
      memcpy(&m, message, sizeof m);
      std::lock_guard<std::mutex> hold(trace_lock_);
      auto it = sizes_.find(m.parent_obj_id);
      if (it != sizes_.end()) sizes_[obj_id] = it->second;
      formats_[obj_id] = m.pixel_format;
      kinds_[obj_id] = 'v';
      return;
    } else {
      return;
    }
    std::lock_guard<std::mutex> hold(trace_lock_);
    if (sizes_.size() > 200000) sizes_.clear(), formats_.clear(), kinds_.clear();
    sizes_[obj_id] = wh;
    formats_[obj_id] = format;
    kinds_[obj_id] = memoryless ? static_cast<char>(toupper(kind)) : kind;
  }

  bool note_completed(Client& c, Queue& q, volatile uint8_t* complete, uint64_t producer,
                      std::vector<std::string>* deferred_logs) {
    const uint64_t data = q.create.complete_data_size;
    if (!data || producer - q.last_producer > data) return false;  // (overrun: nothing to read whole)
    bool moved = false;
    for (uint64_t at = q.last_producer; at + 8 <= producer;) {
      uint32_t words[2];
      memcpy(words, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof words);
      if (words[1] < 8 || words[1] % 8 || words[1] > data - at % data) break;
      if (g_trace && words[1] >= sizeof(RgfxMsgHeader)) {
        RgfxMsgHeader h;
        memcpy(&h, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof h);
        deferred_logs->push_back(format_log(
            "rec %s: seq %llu %s at %.2f", c.name.c_str(), (unsigned long long)h.seqno,
            words[0] == RGFX_EVT_CB_COMPLETE ? "complete" : words[0] == RGFX_EVT_CB_SUBMITTED ? "submitted" :
            words[0] == RGFX_EVT_CB_SCHEDULED ? "scheduled" : "other", trace_now_ms()));
      }
      if (words[0] == RGFX_EVT_CB_COMPLETE && words[1] >= sizeof(RgfxMsgHeader)) {
        RgfxMsgHeader h;
        memcpy(&h, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof h);
        if (h.seqno > q.completed) {
          q.completed = h.seqno;
          moved = true;
        }
        RgfxCbComplete done;
        if (g_verbose && words[1] >= sizeof done) {
          memcpy(&done, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof done);
          note_delivery(c, done.gpu_start_ns, done.gpu_end_ns, deferred_logs);
          note_gpu_time(c, done.gpu_start_ns, done.gpu_end_ns, deferred_logs);
          if (g_trace) {
            std::lock_guard<std::mutex> tracing(trace_lock_);
            if (!trace_base_ns_) trace_base_ns_ = done.gpu_start_ns;
            auto it = posted_text_.find({q.create.obj_id, h.seqno});
            deferred_logs->push_back(format_log(
                "cb %s: seq %llu from %.1f ms ran %.1f ms:%s", c.name.c_str(), (unsigned long long)h.seqno,
                (static_cast<double>(done.gpu_start_ns) - static_cast<double>(trace_base_ns_)) / 1e6,
                (done.gpu_end_ns - done.gpu_start_ns) / 1e6, it != posted_text_.end() ? it->second.c_str() : " ?"));
            if (it != posted_text_.end()) posted_text_.erase(it);
            if (posted_text_.size() > 4096) posted_text_.clear();
          }
        }
      }
      at += words[1];
    }
    return moved;
  }

  // -v: what a client posted on a queue since the last look (lock_ held, the service thread):
  // its command buffers' encoders and draws, counted for the second's line of the log. The
  // ring's producer is where a record ends, so a look begins where the last one ended.
  void note_posted(Client& c, Queue& q) {
    // Keep the decision outside the op loop. The normal -v scan needs neither
    // the trace's snapshot nor its per-op formatting and texture lookups.
    if (g_trace) scan_posted<true>(c, q);
    else scan_posted<false>(c, q);
  }

  template <bool trace>
  void scan_posted(Client& c, Queue& q) {
    const bool trace_draws = trace && g_trace_draws;
    volatile uint8_t* ring = region_ + q.create.submit_offset;
    const uint64_t data = q.create.submit_data_size;
    const uint64_t producer = load64(ring + kProducer);
    if (!data || !q.posted_seen || producer - q.posted_seen > data) {  // (the first look, or an overrun)
      q.posted_seen = producer;
      return;
    }
    static constexpr size_t kPostedScratchCap = 256u << 10;
    for (uint64_t at = q.posted_seen; at + 8 <= producer;) {
      const uint8_t* entry = const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at % data);
      uint32_t words[2];
      memcpy(words, entry, sizeof words);
      if (words[1] < 8 || words[1] % 8 || words[1] > data - at % data || words[1] > producer - at) break;
      // A command buffer, in the ring or (too large for it) in a block the ring's record names.
      const uint8_t* bytes = nullptr;
      size_t length = 0;
      uint64_t seqno = 0;
      if (words[0] == RGFX_CMD_COMMAND_BUFFER && words[1] >= sizeof(RgfxCommandBuffer)) {
        bytes = entry;
        length = words[1];
      } else if (words[0] == RGFX_CMD_COMMAND_BUFFER_IN_REGION && words[1] >= sizeof(RgfxCommandBufferInRegion)) {
        RgfxCommandBufferInRegion ref;
        memcpy(&ref, entry, sizeof ref);
        seqno = ref.header.seqno;
        if (ref.byte_length >= sizeof(RgfxCommandBuffer) && ref.byte_length <= (64u << 20) &&
            ref.region_offset <= size_ && ref.byte_length <= size_ - ref.region_offset) {
          bytes = const_cast<uint8_t*>(region_ + ref.region_offset);
          length = ref.byte_length;
        }
      }
      if (bytes) {
        // -v only counts tags. Copy each op header once, never its payload. Tracing also
        // reads bodies, so keep the snapshot for it: the producer can reuse these bytes.
        std::vector<uint8_t> large_record;
        auto& record = length <= kPostedScratchCap ? posted_scratch_ : large_record;
        if constexpr (trace) {
          record.resize(length);
          memcpy(record.data(), bytes, length);
          bytes = record.data();
          if (words[0] == RGFX_CMD_COMMAND_BUFFER) {
            RgfxMsgHeader mh;
            memcpy(&mh, bytes, sizeof mh);
            seqno = mh.seqno;
          }
        }
        ++c.posted_buffers;
        c.posted_bytes += length;
        std::string text;  // --trace: its encoders, and each render pass's first colour and draws
        std::string kernel;  // the compute encoder's, as last set
        uint32_t pass_draws = 0;
        bool in_pass = false;
        uint32_t pipeline_draws = 0;  // the pass's draws when its last pipeline was set
        auto end_pass = [&] {
          if (in_pass) text += ":" + std::to_string(pass_draws) + "d";
          in_pass = false, pass_draws = 0, pipeline_draws = 0;
        };
        for (uint64_t o = sizeof(RgfxCommandBuffer); o + sizeof(RgfxOpHeader) <= length;) {
          RgfxOpHeader h;
          memcpy(&h, bytes + o, sizeof h);
          // The op is the record's, whole: a length past it is a record cut short, and its
          // body is not read.
          if (h.len < sizeof h || h.len % 8 || h.len > length - o) break;
          if (h.tag == 1) {
            ++c.passes;
            if constexpr (trace) {
              end_pass();
              in_pass = true;
              RgfxRenderPassDesc desc = {};
              RgfxRenderPassColorAttachment color = {};
              if (h.len >= sizeof h + sizeof desc) memcpy(&desc, record.data() + o + sizeof h, sizeof desc);
              if (desc.color_count && h.len >= sizeof h + sizeof desc + sizeof color)
                memcpy(&color, record.data() + o + sizeof h + sizeof desc, sizeof color);
              std::pair<uint32_t, uint32_t> wh = {0, 0};
              uint32_t format = 0;
              char kind = '?';
              {
                std::lock_guard<std::mutex> tracing(trace_lock_);
                auto it = sizes_.find(color.texture_obj_id);
                if (it != sizes_.end()) wh = it->second;
                auto f = formats_.find(color.texture_obj_id);
                if (f != formats_.end()) format = f->second;
                auto k = kinds_.find(color.texture_obj_id);
                if (k != kinds_.end() && k->second) kind = k->second;
              }
              char one[96];
              if (trace_draws) {  // which texture: the low bits of its object, its format and kind
                snprintf(one, sizeof one, " #%llx/f%u%c", (unsigned long long)(color.texture_obj_id & 0xffff), format, kind);
                text += one;
              }
              snprintf(one, sizeof one, "%sR%ux%u/%c%c%s", trace_draws ? "" : " ", wh.first, wh.second,
                       color.load_action == 1 ? 'L' : color.load_action == 2 ? 'C' : '-',
                       color.store_action == 1 ? 'S' : color.store_action == 0 ? '-' : 'r',
                       desc.depth.texture_obj_id || desc.stencil.texture_obj_id ? "+ds" : "");
              text += one;
              // The pass's other colour attachments, each with its index.
              for (uint32_t i = 1; trace_draws && i < desc.color_count && i < 8; i++) {
                RgfxRenderPassColorAttachment more = {};
                if (h.len < sizeof h + sizeof desc + (i + 1) * sizeof more) break;
                memcpy(&more, record.data() + o + sizeof h + sizeof desc + i * sizeof more, sizeof more);
                if (!more.texture_obj_id) continue;
                std::lock_guard<std::mutex> tracing(trace_lock_);
                auto f = formats_.find(more.texture_obj_id);
                auto k = kinds_.find(more.texture_obj_id);
                snprintf(one, sizeof one, "+%u#%llx/f%u%c/%c%c", i, (unsigned long long)(more.texture_obj_id & 0xffff),
                         f != formats_.end() ? f->second : 0, k != kinds_.end() && k->second ? k->second : '?',
                         more.load_action == 1 ? 'L' : more.load_action == 2 ? 'C' : '-',
                         more.store_action == 1 ? 'S' : more.store_action == 0 ? '-' : 'r');
                text += one;
              }
            }
          } else if (h.tag == 2) {
            ++c.computes;
            if (trace) end_pass(), text += " C";
          } else if (h.tag == 3) {
            ++c.blits;
            if (trace) end_pass(), text += " B";
          } else if (trace && (h.tag == 5 || h.tag == 6) && h.len >= sizeof h + 16) {
            uint64_t body[2];
            memcpy(body, record.data() + o + sizeof h, sizeof body);
            char one[80];
            snprintf(one, sizeof one, " %s(%llx,%llu)", h.tag == 5 ? "signal" : "wait", (unsigned long long)body[0],
                     (unsigned long long)body[1]);
            end_pass(), text += one;
          } else if (trace_draws && h.tag == RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE && h.len >= sizeof h + 8) {
            // --trace-draws: the fragment function of each pipeline a pass sets, and how many
            // draws it had (the count follows the name of the one before).
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = names_.find(id);
            if (pass_draws != pipeline_draws) text += "*" + std::to_string(pass_draws - pipeline_draws);
            pipeline_draws = pass_draws;
            text += " {" + (it != names_.end() ? it->second : std::string("?")) + "}";
          } else if (trace_draws && h.tag == RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE && h.len >= sizeof h + 16) {
            uint64_t d[2];  // the texture, the index
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = sizes_.find(d[0]);
            auto f = formats_.find(d[0]);
            char one[96];
            auto k = kinds_.find(d[0]);
            snprintf(one, sizeof one, " t%llu=#%llx:%ux%u/f%u%c", (unsigned long long)d[1], (unsigned long long)(d[0] & 0xffff),
                     it != sizes_.end() ? it->second.first : 0, it != sizes_.end() ? it->second.second : 0,
                     f != formats_.end() ? f->second : 0, k != kinds_.end() && k->second ? k->second : '?');
            text += one;
          } else if (trace_draws && h.tag == RGFX_OP_RENDER_SET_SCISSOR_RECT && h.len >= sizeof h + 32) {
            uint64_t d[4];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            char one[96];
            snprintf(one, sizeof one, " s%llu,%llu+%llux%llu", (unsigned long long)d[0], (unsigned long long)d[1],
                     (unsigned long long)d[2], (unsigned long long)d[3]);
            text += one;
          } else if (trace && h.tag == RGFX_OP_COMPUTE_SET_COMPUTE_PIPELINE_STATE && h.len >= sizeof h + 8) {
            // A compute encoder's kernel, the textures it is given and what it dispatches.
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = names_.find(id);
            kernel = it != names_.end() ? it->second : std::string("?");
            text += "[" + kernel + "]";
          } else if (trace && h.tag == RGFX_OP_COMPUTE_SET_TEXTURE && h.len >= sizeof h + 16) {
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = sizes_.find(id);
            auto f = formats_.find(id);
            char one[64];
            snprintf(one, sizeof one, " t%ux%u/f%u", it != sizes_.end() ? it->second.first : 0,
                     it != sizes_.end() ? it->second.second : 0, f != formats_.end() ? f->second : 0);
            text += one;
            if (trace_draws) {
              snprintf(one, sizeof one, "#%llx", (unsigned long long)(id & 0xffff));
              text += one;
            }
          } else if (trace && h.tag == RGFX_OP_COMPUTE_SET_IMAGEBLOCK_WIDTH && h.len >= sizeof h + 16) {
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            text += " block" + std::to_string(d[0]) + "x" + std::to_string(d[1]);
          } else if (trace && h.tag == RGFX_OP_COMPUTE_SET_THREADGROUP_MEMORY_LENGTH && h.len >= sizeof h + 16) {
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            text += " mem" + std::to_string(d[0]);
          } else if (trace && h.tag == RGFX_OP_COMPUTE_SET_BUFFERS && h.len >= sizeof h + 16) {
            // The kernel's uniforms as the client has them now: the first few of each kernel.
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            for (uint64_t k = 0; k < d[1] && sizeof h + 16 + (k + 1) * 16 <= h.len; ++k) {
              uint64_t b[2];
              memcpy(b, record.data() + o + sizeof h + 16 + k * 16, sizeof b);
              std::lock_guard<std::mutex> tracing(trace_lock_);
              auto at = where_.find(b[0]);
              if (at == where_.end() || at->second + b[1] + 256 > size_ || shown_[kernel]++ >= 6) continue;
              uint32_t words[64];
              memcpy(words, const_cast<uint8_t*>(region_ + at->second + b[1]), sizeof words);
              std::string all;
              for (uint32_t w : words) {
                float f;
                memcpy(&f, &w, 4);
                char one[40];
                if (w == 0) snprintf(one, sizeof one, " 0");
                else if (w < 65536) snprintf(one, sizeof one, " #%u", w);
                else snprintf(one, sizeof one, " %.6g", f);
                all += one;
              }
              say("uniforms of %s at index %llu:%s", kernel.c_str(), (unsigned long long)(d[0] + k), all.c_str());
            }
          } else if (trace && (h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADGROUPS || h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADS) &&
                     h.len >= sizeof h + 48) {
            uint64_t d[6];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            char one[80];
            snprintf(one, sizeof one, " %s%llux%llu*%llux%llu", h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADS ? "grid" : "groups",
                     (unsigned long long)d[0], (unsigned long long)d[1], (unsigned long long)d[3], (unsigned long long)d[4]);
            text += one;
            ++c.dispatches;
          } else if (trace && h.tag == 8) {
            end_pass(), text += " ask";
          } else if (h.tag >= 4102 && h.tag <= 4113) {
            ++c.draws, ++pass_draws;
          } else if (h.tag >= 8205 && h.tag <= 8208) {
            ++c.dispatches;
          }
          o += h.len;
        }
        if constexpr (trace) {
          end_pass();
          char tail[40];
          snprintf(tail, sizeof tail, " (%zu bytes)", record.size());
          std::lock_guard<std::mutex> tracing(trace_lock_);
          posted_text_[{q.create.obj_id, seqno}] = text + tail;
        }
      }
      at += words[1];
    }
    q.posted_seen = producer;
  }

  // A completion's delivery: from the GPU's end of a command buffer (the record's own time) to
  // this look at its record, both on record_now_ns's clock. 1 ms buckets; the line is printed once
  // a second of observations. Costs a clock read and an array increment per completion, and changes
  // no wait, poll or present.
  //
  // The gap is an upper bound, not the delivery itself: the decoder splits a command buffer between
  // encoders by itself (reims-vgpu's decode/split.rs), and the record's end falls before the last
  // part's own end by the GPU's waits between parts (wire.rs RgfxCbComplete), so a gap measured
  // from it counts those waits too. The host cannot tell such a buffer apart: it does not offer
  // RGFX_FEATURE_CB_PARTS, so no RGFX_CMD_COMMAND_BUFFER_PART reaches it.
  void note_delivery(Client& c, uint64_t start_ns, uint64_t end_ns,
                     std::vector<std::string>* deferred_logs) {
    if (!end_ns || end_ns < start_ns) return;
    const uint64_t now = record_now_ns();
    if (now < end_ns) return;
    const uint64_t gap_ms = (now - end_ns) / 1000000ull;
    ++c.lat_count;
    c.lat_sum_ms += gap_ms;
    if (gap_ms > c.lat_max_ms) c.lat_max_ms = gap_ms;
    ++c.lat_ms[gap_ms < 255 ? gap_ms : 255];
    c.lat_run_ns += end_ns - start_ns;
    if (!c.lat_first_ns) c.lat_first_ns = now;
    if (now - c.lat_first_ns < 1000000000ull) return;
    // A ceiling rank, so that a percentile of a small sample is a bucket that holds a sample (p50 of
    // one is that one), and a flag each so bucket 0 - under a millisecond - is reported as 0 rather
    // than read as "not found".
    auto rank = [](uint64_t n, uint64_t p) { return (n * p + 99) / 100; };
    const uint64_t want50 = rank(c.lat_count, 50), want95 = rank(c.lat_count, 95), want99 = rank(c.lat_count, 99);
    uint64_t p50 = 0, p95 = 0, p99 = 0, seen = 0;
    bool got50 = false, got95 = false, got99 = false;
    for (int i = 0; i < 256; ++i) {
      seen += c.lat_ms[i];
      if (!got50 && seen >= want50) { p50 = static_cast<uint64_t>(i); got50 = true; }
      if (!got95 && seen >= want95) { p95 = static_cast<uint64_t>(i); got95 = true; }
      if (!got99 && seen >= want99) { p99 = static_cast<uint64_t>(i); got99 = true; }
    }
    deferred_logs->push_back(format_log(
        "delivery (an upper bound: a buffer split between encoders counts its later parts): %s: %llu "
        "completions over a %.1f s window, the GPU ran %.1f ms of them, each seen this long after the "
        "GPU ended it: p50 %llu ms, p95 %llu ms, p99 %llu ms, max %llu ms, mean %llu ms",
        c.name.c_str(), (unsigned long long)c.lat_count, (now - c.lat_first_ns) / 1e9,
        c.lat_run_ns / 1e6, (unsigned long long)p50, (unsigned long long)p95,
        (unsigned long long)p99, (unsigned long long)c.lat_max_ms,
        (unsigned long long)(c.lat_sum_ms / (c.lat_count ? c.lat_count : 1))));
    c.lat_first_ns = now;
    memset(c.lat_ms, 0, sizeof c.lat_ms);
    c.lat_count = c.lat_sum_ms = c.lat_max_ms = c.lat_run_ns = 0;
  }

  // -v: once a second while a client's command buffers complete, how many did and how long
  // the GPU ran for them (as the device says: its clock's start and end of each).
  //
  // The window is the host's clock, as it is for the delivery above. The device's start and end
  // say how long a buffer ran, not when this process read its completion, and the two can be far
  // apart: an old submit reaped late, or the service thread catching up after a stall, hands over
  // a start from well before. Latched from such a start the window is already past a second at its
  // first sample, so the line fires at once on a handful of buffers and reports that buffer's age
  // as the span it covers - "4 command buffers in 8079.96 s" for about a second of observing them.
  void note_gpu_time(Client& c, uint64_t start_ns, uint64_t end_ns,
                     std::vector<std::string>* deferred_logs) {
    if (!start_ns || end_ns < start_ns) return;
    const uint64_t now = record_now_ns();
    ++c.gpu_buffers;
    c.gpu_ns += end_ns - start_ns;
    if (end_ns - start_ns > c.gpu_longest_ns) c.gpu_longest_ns = end_ns - start_ns;
    if (!c.gpu_first_ns) c.gpu_first_ns = now;
    if (now - c.gpu_first_ns < 1000000000ull) return;
    deferred_logs->push_back(format_log(
        "the GPU: %s: %llu command buffers in %.2f s, %.1f ms of the GPU's time (longest %.1f); posted %llu "
        "(%llu KiB): %llu render passes, %llu draws, %llu blit and %llu compute encoders, %llu dispatches",
        c.name.c_str(), (unsigned long long)c.gpu_buffers, (now - c.gpu_first_ns) / 1e9, c.gpu_ns / 1e6,
        c.gpu_longest_ns / 1e6, (unsigned long long)c.posted_buffers, (unsigned long long)(c.posted_bytes >> 10),
        (unsigned long long)c.passes, (unsigned long long)c.draws, (unsigned long long)c.blits,
        (unsigned long long)c.computes, (unsigned long long)c.dispatches));
    c.gpu_buffers = c.gpu_ns = c.gpu_longest_ns = c.gpu_first_ns = 0;
    c.posted_buffers = c.posted_bytes = c.passes = c.computes = c.blits = c.draws = c.dispatches = 0;
  }

  // Whether the buffer `seqno` of queue `queue` still runs (lock_ held): not where the queue
  // is gone.
  bool still_runs(uint64_t queue, uint64_t seqno) {
    // QueueCreate admits only IDs in the owning context's range.
    const uint64_t context = queue >> RGFX_CONTEXT_OBJ_ID_SHIFT;
    for (auto& [id, c] : clients_) {
      if (c->context != context) continue;
      for (const Queue& q : c->queues)
        if (q.create.obj_id == queue) return q.completed < seqno;
    }
    return false;
  }

  // A read-only IOSurface view can reach the compositor before another context's
  // render pass finishes. The two queues do not order the first sample after that write.
  template <typename Gone>
  bool wait_for_surface_writers(const Client& c, uint32_t surface, Gone gone) {
    SurfaceWrites::Targets targets;
    {
      std::lock_guard<std::mutex> hold(surface_lock_);
      auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) return true;
      for (const auto& w : it->second.writes)
        if ((w.first >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context) targets.add(w);
    }
    if (targets.empty()) return true;
    std::unique_lock<std::mutex> queues(lock_);
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(500);
    constexpr auto kPeerCheck = std::chrono::milliseconds(100);
    auto next_check = start + kPeerCheck;
    for (;;) {
      if (c.closed) return false;
      auto pending = targets.pending([&](uint64_t queue, uint64_t seq) { return still_runs(queue, seq); });
      if (!pending || std::chrono::steady_clock::now() >= deadline) {
        if (pending) VERBOSE("surface %u: a read view still has pending writes after 500 ms", surface);
        // Completion can beat detach and the periodic peer check. Look at the
        // dispatch's peer before posting a view for a blocked reader.
        queues.unlock();
        return !gone();
      }
      queue_waiters_.wait_until(queues, pending->first, pending->second, std::min(deadline, next_check), c.id);
      // If all connections are busy, no sibling may have reached detach yet.
      if (std::chrono::steady_clock::now() >= next_check) {
        queues.unlock();
        if (gone()) return false;
        queues.lock();
        next_check = std::chrono::steady_clock::now() + kPeerCheck;
      }
    }
  }

  // The kext's selector 0x109, in place: the block of the surface in[4], whose pages are the
  // in[7] bytes of the surface RAM from in[6]. A new block names them to the device, cached; a
  // block there is shared with the asker's context.
  template <typename Gone>
  int32_t surface_block(Client& c, const uint64_t* in, const uint8_t* struct_in, uint32_t struct_in_size,
                        gpulink::Reply& rp, Gone gone) {
    const uint64_t size = in[2], ram_offset = in[6], length = in[7];
    const uint32_t surface = static_cast<uint32_t>(in[4]);
    // Cached alone: this device lays no texture over a surface's pages (rt), and refuses a
    // block that is not.
    if (!surfaces_in_place_ || in[3] != 1 || in[5] == 0 || !surface) return kIOReturnUnsupported;
    if (size == 0 || size > kSurfaceSpan || length == 0 || ram_offset % kPage || length % kPage ||
        ram_offset > ram_size_ || length > ram_size_ - ram_offset)
      return kIOReturnUnsupported;
    const bool with_layout = struct_in_size >= sizeof(RgfxSurfacePagesLayout);
    std::unique_lock<std::mutex> hold(surface_lock_);
    uint64_t offset = 0;
    BlockDeadline deadline{};
    for (;;) {
      auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) {
        // A present needs surface_lock_ too. If reclamation is busy, let it through and
        // recheck whether another client made the block while we waited.
        std::unique_lock<std::mutex> blocks(blocks_lock_, std::try_to_lock);
        if (!blocks) {
          hold.unlock();
          std::lock(hold, blocks);
          if (surfaces_.count(surface)) continue;
        }
        if (take_block(kSurfaceTaken, kPage, &offset, &c, deadline.through)) break;
        hold.unlock();
        if (!wait_for_blocks(blocks, deadline, &c, kSurfaceTaken, kPage)) return kIOReturnNoResources;
        blocks.unlock();
        if (gone()) return kIOReturnAborted;
        hold.lock();
        continue;
      }
      SurfaceBlock& b = it->second;
      if (b.making || b.releasing) {
        ++surface_retire_waiters_;
        surface_changed_.wait_for(hold, std::chrono::milliseconds(200));
        --surface_retire_waiters_;
        if (gone()) return kIOReturnAborted;
        continue;
      }
      if (b.ram_offset != ram_offset || b.length != length || b.size != size) return kIOReturnBadArgument;
      if (b.holds[c.id]++ == 0) {
        RgfxBlockGrant share = {};
        share.header.type = RGFX_CMD_BLOCK_SHARE;
        share.context = c.context;
        share.offset = b.offset;
        share.size = b.size;
        post(bytes_of(share));
        store32(region_ + b.offset + kSurfaceClientsAt, static_cast<uint32_t>(b.holds.size()));
      }
      rp.out[0] = b.offset, rp.out[1] = b.size, rp.out[2] = b.serial, rp.out[3] = 0, rp.out[4] = 1;
      rp.map_offset = b.offset;
      rp.map_size = kSurfaceSpan;
      return kIOReturnSuccess;
    }
    SurfaceBlock& b = surfaces_[surface];
    b.surface = surface;
    b.offset = offset;
    b.size = size;
    b.serial = ++surface_serials_;
    b.ram_offset = ram_offset;
    b.length = length;
    // The part the holders map and the hold room zeroed (the header's generation and the hold
    // word with them), then the pages' one run.
    memset(const_cast<uint8_t*>(region_) + offset, 0, kSurfaceTaken);
    store32(region_ + offset + kSurfaceClientsAt, 1);
    RgfxPageRun run = {kSurfaceRamBase + ram_offset, length};
    memcpy(const_cast<uint8_t*>(region_) + offset + kSurfaceRunsFrom, &run, sizeof run);
    hold.unlock();
    struct {
      RgfxSurfacePages pages;
      RgfxSurfacePagesCache cache;
      RgfxSurfacePagesLayout layout;
    } message = {};
    static_assert(sizeof(RgfxSurfacePages) == RGFX_SURFACE_PAGES_CACHE_OFFSET, "the cache's part follows");
    static_assert(offsetof(decltype(message), layout) == RGFX_SURFACE_PAGES_LAYOUT_OFFSET, "then the layout");
    message.pages.header.type = RGFX_CMD_SURFACE_PAGES;
    message.pages.context = c.context;
    message.pages.run_count = 1;
    message.pages.block_offset = offset;
    message.pages.block_size = kSurfaceTotal;
    message.pages.runs_offset = offset + kSurfaceRunsFrom;
    message.pages.length = length;
    message.cache.flags = RGFX_SURFACE_PAGES_CACHED;
    if (with_layout) memcpy(&message.layout, struct_in, sizeof message.layout);
    auto bytes = bytes_of(message);
    if (!with_layout) bytes.size = RGFX_SURFACE_PAGES_LAYOUT_OFFSET;
    std::vector<uint8_t> reply;
    const int32_t r = post(bytes, RGFX_EVT_COMPLETE, &reply, nullptr, gone);
    const uint32_t status = r == kIOReturnSuccess ? status_of(reply) : RGFX_STATUS_REFUSED;
    if (r != kIOReturnSuccess || status != RGFX_STATUS_OK) {
      {
        hold.lock();
        if (r == kIOReturnSuccess && ++surfaces_refused_ <= 8)
          say("surface %u: the device refused its pages (status %u): it is copied", surface, status);
        // (One not answered may be the device's yet: its block is not given out again.)
        surface_writes_.forget(surfaces_.at(surface).writes);
        surfaces_.erase(surface);
        surface_changed_.notify_all();
        hold.unlock();
      }
      if (r == kIOReturnSuccess) reclaim_block(offset, kSurfaceTaken);
      return r == kIOReturnSuccess ? kIOReturnUnsupported : r;
    }
    hold.lock();
    b.making = false;
    surfaces_by_offset_.emplace(offset, &b);
    b.holds[c.id] = 1;
    RgfxBlockGrant share = {};
    share.header.type = RGFX_CMD_BLOCK_SHARE;
    share.context = c.context;
    share.offset = offset;
    share.size = size;
    post(bytes_of(share));
    surface_changed_.notify_all();
    rp.out[0] = offset, rp.out[1] = size, rp.out[2] = b.serial, rp.out[3] = 1, rp.out[4] = 1;
    rp.map_offset = offset;
    rp.map_size = kSurfaceSpan;
    VERBOSE("surface %u: block %#llx in place, %llu KiB at %#llx%s", surface, (unsigned long long)offset,
            (unsigned long long)(length >> 10), (unsigned long long)ram_offset, with_layout ? "" : ", no layout");
    return kIOReturnSuccess;
  }

  // The kext's selector 8: the client lets go of one ask of the block at `offset`.
  int32_t surface_let_go(Client& c, uint64_t offset) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    auto it = surfaces_by_offset_.find(offset);
    if (it == surfaces_by_offset_.end() || it->second->releasing) return kIOReturnBadArgument;
    SurfaceBlock& b = *it->second;
    auto mine = b.holds.find(c.id);
    if (mine == b.holds.end()) return kIOReturnBadArgument;
    if (--mine->second == 0) surface_drop(c, b, hold);
    return kIOReturnSuccess;
  }

  // Drop all of this client's asks. Returns with the lock released. The last holder
  // releases the block, the device writing its cached pixels before it answers.
  void surface_drop(Client& c, SurfaceBlock& b, std::unique_lock<std::mutex>& hold) {
    b.holds.erase(c.id);
    if (!b.holds.empty()) {
      RgfxBlockGrant unshare = {};
      unshare.header.type = RGFX_CMD_BLOCK_UNSHARE;
      unshare.context = c.context;
      unshare.offset = b.offset;
      unshare.size = b.size;
      post(bytes_of(unshare));
      store32(region_ + b.offset + kSurfaceClientsAt, static_cast<uint32_t>(b.holds.size()));
      hold.unlock();
      return;
    }
    b.releasing = true;
    const uint32_t surface = b.surface;
    const uint64_t offset = b.offset;
    // Wait for any in-flight CPU lock sync before releasing and reclaiming the block.
    while (b.syncing) surface_changed_.wait(hold);
    hold.unlock();
    surface_release(c, surface, offset);
  }

  // The release of surface `surface`'s block, which nobody holds and which is marked `releasing`.
  // The device refuses it while an object of any context lies in the block. The block then stays
  // the surface's, with the device's copy of the pixels: a lock still makes the pages current, a
  // process may ask for the block again, and both release queries keep the pages from another surface,
  // since the release asked again writes that copy to them.
  bool surface_release(Client& c, uint32_t surface, uint64_t offset) {
    RgfxBlockRelease release = {};
    release.header.type = RGFX_CMD_BLOCK_RELEASE;
    release.context = c.context;
    release.offset = offset;
    release.size = kSurfaceTotal;
    std::vector<uint8_t> reply;
    // As a block's free: the display lets go of the surface it shows where the release waits.
    bool asked = false;
    post(bytes_of(release), RGFX_EVT_COMPLETE, &reply, nullptr, [&] {
      if (!asked) asked = present_none("a surface block's release waits", release.offset);
      return false;
    });
    const uint32_t status = status_of(reply);
    if (status == RGFX_STATUS_OK) {
      {
        std::lock_guard<std::mutex> hold(surface_lock_);
        surfaces_by_offset_.erase(offset);
        surface_writes_.forget(surfaces_.at(surface).writes);
        surfaces_.erase(surface);
      }
      surface_changed_.notify_all();
      reclaim_block(offset, kSurfaceTaken);
      return true;
    }
    {
      std::lock_guard<std::mutex> hold(surface_lock_);
      surfaces_[surface].releasing = false;
      VERBOSE("surface %u: the release of its block at %#llx was answered %u; asked again at a context's close",
              surface, (unsigned long long)offset, status);
    }
    surface_changed_.notify_all();
    return false;
  }

  // After the close of `c`'s context, the releases the device refused, asked again: a process that
  // ends with textures over its surfaces has them until the close. One whose object is another
  // context's is refused again, and asked at that one's close.
  void surfaces_release_unheld(Client& c) {
    size_t released = 0, kept = 0;
    std::unique_lock<std::mutex> hold(surface_lock_);
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
      SurfaceBlock& b = it->second;
      const uint32_t surface = it->first;
      if (b.making || b.releasing || !b.holds.empty()) {
        ++it;
        continue;
      }
      if (b.syncing) {  // (a CPU lock makes the pages current: after it)
        ++surface_retire_waiters_;
        surface_changed_.wait(hold);
        --surface_retire_waiters_;
        it = surfaces_.lower_bound(surface);
        continue;
      }
      b.releasing = true;
      const uint64_t offset = b.offset;
      hold.unlock();
      ++(surface_release(c, surface, offset) ? released : kept);
      hold.lock();
      it = surfaces_.upper_bound(surface);
    }
    if (released || kept)
      VERBOSE("context %u: after its close %zu surface blocks released, %zu refused again", c.context, released, kept);
  }

  // A client's end: every block it holds, let go.
  void surface_let_go_all(Client& c) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    for (auto it = surfaces_.begin(); it != surfaces_.end();) {
      SurfaceBlock& b = it->second;
      if (b.making || b.releasing || !b.holds.count(c.id)) {
        ++it;
        continue;
      }
      // detach 已等到此客户端的调用全部结束，不会再新增持有。解锁后表项可能已被删除或复用。
      const uint32_t surface = it->first;
      surface_drop(c, b, hold);
      hold.lock();
      it = surfaces_.upper_bound(surface);
    }
  }

  // A CPU's lock of a surface (IOSurface's lock, as its device cache's control function hears
  // of it): the command buffers that write the surface are waited for, the device's copy is
  // written to the pages where one of them wrote it since, and a lock to write moves the
  // surface's CPU generation, which has the device read the pages again at their next use.
  int32_t surface_lock(HANDLE fd, uint32_t surface, bool read_only) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    constexpr auto kSurfacePeerCheck = std::chrono::milliseconds(200);
    auto next_check = std::chrono::steady_clock::now() + kSurfacePeerCheck;
    for (;;) {
      auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) return kIOReturnSuccess;  // no block: the pages are the surface
      SurfaceBlock& b = it->second;
      if (!b.making && !b.releasing && !b.syncing) break;  // (one lock at a time makes the pages current)
      surface_changed_.wait_until(hold, next_check);
      if (std::chrono::steady_clock::now() >= next_check) {
        hold.unlock();
        const bool is_gone = peer_gone(fd);
        hold.lock();
        next_check = std::chrono::steady_clock::now() + kSurfacePeerCheck;
        if (is_gone) return kIOReturnAborted;
      }
    }
    SurfaceBlock& b = surfaces_[surface];
    // Retiring a command can empty the queue of writes while its pixels still need downloading.
    // 只有没有待完成的写入、也没有要回读的像素，才可在持锁期间直接完成。
    const bool written = b.written;
    if (!written && b.writes.empty()) {
      if (!read_only) store64(region_ + b.offset + kSurfaceGenAt, ++b.cpu_gen);
      return kIOReturnSuccess;
    }
    b.syncing = true;
    // The writes named so far, each until its buffer is complete, retired, or its queue gone.
    const std::vector<std::pair<uint64_t, uint64_t>> writes = b.writes;
    const uint64_t serial = b.serial, offset = b.offset;
    b.written = false;
    hold.unlock();
    int32_t result = kIOReturnSuccess;
    if (!writes.empty()) {
      SurfaceWrites::Targets targets;
      for (const auto& w : writes) targets.add(w);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      constexpr auto kQueuePeerCheck = std::chrono::milliseconds(100);
      auto next_qcheck = std::chrono::steady_clock::now() + kQueuePeerCheck;
      std::unique_lock<std::mutex> queues(lock_);
      while (result == kIOReturnSuccess) {
        auto pending = targets.pending([&](uint64_t queue, uint64_t seq) { return still_runs(queue, seq); });
        if (!pending) break;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          if (++surface_waits_out_ <= 8)
            say("surface %u: a CPU lock goes on with a command buffer that writes it not complete after 5 s",
                surface);
          break;
        }
        queue_waiters_.wait_until(queues, pending->first, pending->second, std::min(deadline, next_qcheck));
        if (std::chrono::steady_clock::now() >= next_qcheck) {
          queues.unlock();
          const bool is_gone = peer_gone(fd);
          queues.lock();
          next_qcheck = std::chrono::steady_clock::now() + kQueuePeerCheck;
          if (is_gone) result = kIOReturnAborted;
        }
      }
    }
    if (written && result == kIOReturnSuccess) {
      RgfxSurfaceDownload download = {};
      download.header.type = RGFX_CMD_SURFACE_DOWNLOAD;
      download.block_offset = offset;
      std::vector<uint8_t> reply;
      result = post(bytes_of(download), RGFX_EVT_COMPLETE, &reply, nullptr, [&] { return peer_gone(fd); });
      if (result == kIOReturnSuccess && status_of(reply) != RGFX_STATUS_OK && ++surface_downloads_refused_ <= 8)
        say("surface %u: the device's copy was not written to its pages (status %u)", surface, status_of(reply));
    }
    hold.lock();
    auto it = surfaces_.find(surface);
    if (it != surfaces_.end() && it->second.serial == serial) {  // (not another block of the surface's since)
      SurfaceBlock& now = it->second;
      now.syncing = false;
      if (result == kIOReturnSuccess) {
        // The writes waited for are done with.
        surface_writes_.downloaded(now.writes, writes);
        if (!read_only) store64(region_ + now.offset + kSurfaceGenAt, ++now.cpu_gen);
      } else if (written) {
        now.written = true;
      }
    }
    surface_changed_.notify_all();
    return result;
  }

  // A surface is gone from every process: its memory is given out again once no block names
  // it. kIOReturnTimeout where one still does after a while (a holder that has not ended).
  int32_t surface_gone(HANDLE fd, uint32_t surface) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    constexpr auto kGonePeerCheck = std::chrono::milliseconds(100);
    auto next_check = std::chrono::steady_clock::now() + kGonePeerCheck;
    while (surfaces_.count(surface)) {
      if (std::chrono::steady_clock::now() >= deadline) return kIOReturnTimeout;
      surface_changed_.wait_until(hold, std::min(deadline, next_check));
      if (!surfaces_.count(surface)) break;
      if (std::chrono::steady_clock::now() >= next_check) {
        hold.unlock();
        const bool is_gone = peer_gone(fd);
        hold.lock();
        next_check = std::chrono::steady_clock::now() + kGonePeerCheck;
        if (is_gone) return kIOReturnAborted;
      }
    }
    return kIOReturnSuccess;
  }

  // ---- the display's events -------------------------------------------------------------------

  // The display's context and its listen queue, made at the first event a swap names
  // (display_lock_ held).
  bool display_start() {
    if (display_queue_) return true;
    if (display_failed_) return false;
    display_failed_ = true;
    uint64_t offset = 0;
    uint32_t context;
    BlockDeadline deadline{};
    {
      std::unique_lock<std::mutex> blocks(blocks_lock_);
      while (!take_block(kDisplayBlock, kPage, &offset)) {
        if (!wait_for_blocks(blocks, deadline)) {
          say("the display: no room for its queue's rings");
          return false;
        }
      }
    }
    {
      std::lock_guard<std::mutex> hold(lock_);
      context = next_context_;
      next_context_ = next_context_ + 1 < kContextNumberLimit ? next_context_ + 1 : 1;
    }
    RgfxBlockGrant grant = {};
    grant.header.type = RGFX_CMD_BLOCK_GRANT;
    grant.context = context;
    grant.offset = offset;
    grant.size = kDisplayBlock;
    post(bytes_of(grant));
    RgfxQueueCreate open = {};
    open.header.type = RGFX_CMD_QUEUE_CREATE;
    open.obj_id = (static_cast<uint64_t>(context) << RGFX_CONTEXT_OBJ_ID_SHIFT) | 1;
    open.submit_offset = offset;
    open.complete_offset = offset + kDisplayBlock / 2;
    open.submit_data_size = kDisplayRing;
    open.complete_data_size = kDisplayRing;
    open.vector = RGFX_CONTROL_VECTOR;
    // Its ring is taken from before the device has the queue.
    display_consumed_ = load64(region_ + open.complete_offset + kConsumer);
    store32(region_ + open.complete_offset + kArmed, 1);
    display_complete_.store(open.complete_offset);
    std::vector<uint8_t> reply;
    post(bytes_of(open), RGFX_EVT_COMPLETE, &reply);
    if (status_of(reply) != RGFX_STATUS_OK) {
      say("the display: its queue's create was answered %u", status_of(reply));
      display_complete_.store(0);
      return false;
    }
    std::lock_guard<std::mutex> hold(lock_);
    display_context_ = context;
    display_queue_ = open.obj_id;
    display_failed_ = false;
    say("the display holds context %u", context);
    return true;
  }

  // The display's event of the port `name` names, made at the first ask: 0 where the port
  // names no event.
  uint64_t display_event(uint64_t name) {
    // Reject host-only names without waiting for an unrelated device post.
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return 0;
    }
    std::lock_guard<std::mutex> display(display_lock_);
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return 0;
      if (it->second.display_obj) return it->second.display_obj;
    }
    if (!display_start()) return 0;
    const uint64_t obj = (static_cast<uint64_t>(display_context_) << RGFX_CONTEXT_OBJ_ID_SHIFT) | ++display_ids_;
    {
      // Known before the device has it, so no value of it comes unknown.
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return 0;
      display_events_.link(it->second, obj);
    }
    std::vector<uint8_t> reply;
    post(bytes_of(rgfxSharedEventImportMessage(obj, name, display_queue_)), RGFX_EVT_SHARED_EVENT_VALUE,
         &reply);
    RgfxSharedEventValue answer = {};
    if (reply.size() >= sizeof answer) memcpy(&answer, reply.data(), sizeof answer);
    std::lock_guard<std::mutex> hold(lock_);
    auto it = events_.find(name);
    if (it == events_.end() || it->second.display_obj != obj) return 0;
    EventPort& e = it->second;
    if (reply.size() < sizeof answer || answer.status != RGFX_STATUS_OK) {
      say("the display: no event of port %llu (status %u)", (unsigned long long)name, answer.status);
      display_events_.unlink(e);
      return 0;
    }
    e.imported(answer.value);
    VERBOSE("the display: event %#llx of port %llu, at %llu", (unsigned long long)obj,
            (unsigned long long)name, (unsigned long long)answer.value);
    return obj;
  }

  int32_t display_wait(HANDLE fd, uint64_t name, uint64_t value,
                       uint64_t timeout_ms, uint64_t* now) {
    // An unrelated import can hold display_lock_ across a control-ring reply.
    // Once imported, both the value and the port's lifetime are covered by lock_.
    std::unique_lock<std::mutex> hold(lock_);
    if (auto it = events_.find(name); it == events_.end() || !it->second.display_ready) {
      hold.unlock();  // display_event takes display_lock_ before lock_
      if (!display_event(name)) return kIOReturnNotReady;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    constexpr auto kEventPeerCheck = std::chrono::milliseconds(200);
    auto next_check = std::chrono::steady_clock::now() + kEventPeerCheck;
    if (!hold.owns_lock()) hold.lock();
    for (;;) {
      auto it = events_.find(name);
      if (it == events_.end()) return kIOReturnAborted;
      *now = it->second.value;
      if (*now >= value) return kIOReturnSuccess;
      if (std::chrono::steady_clock::now() >= deadline) return kIOReturnTimeout;
      events_changed_.wait_until(hold, std::min(deadline, next_check));
      if (std::chrono::steady_clock::now() >= next_check) {
        hold.unlock();
        const bool is_gone = peer_gone(fd);
        hold.lock();
        next_check = std::chrono::steady_clock::now() + kEventPeerCheck;
        if (is_gone) return kIOReturnAborted;
      }
    }
  }

  int32_t display_signal(uint64_t name, uint64_t value) {
    uint64_t obj = 0;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return kIOReturnNotReady;
      // A ready import needs no second display-lock round trip. The snapshot
      // still has to pass the lifetime check below before anything is posted.
      if (it->second.display_ready) obj = it->second.display_obj;
    }
    if (!obj) obj = display_event(name);
    if (!obj) return kIOReturnNotReady;
    // The port can be unnamed after the lookup releases display_lock_. Keep its
    // imported object alive until the set is posted, in the same order as destroy.
    std::lock_guard<std::mutex> display(display_lock_);
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.display_ready || it->second.display_obj != obj)
        return kIOReturnNotReady;
    }
    RgfxSharedEventSetValue set = {};
    set.header.type = RGFX_CMD_SHARED_EVENT_SET_VALUE;
    set.obj_id = obj;
    set.value = value;
    post(bytes_of(set));
    std::lock_guard<std::mutex> hold(lock_);
    auto it = events_.find(name);
    if (it != events_.end() && it->second.value < value) it->second.value = value;
    events_changed_.notify_all();
    return kIOReturnSuccess;
  }

  // A swap's surface to the screen: the device draws its own picture of the IOSurface into
  // the window (the image reader's), whose images go to the app. The device answers once it
  // shows it, which nothing here waits for; a surface it refused (it holds no texture of it:
  // one the CPU drew) is not asked for again until another was shown, and goes the caller's way.
  // Surface 0 is none: the display lets go of the one it showed.
  //
  // The library reports a window draw against the control-ring sequence number of the
  // source it read. A late notice belongs to that present even if the surface ID is reused.
  //
  // `since_ns`, where nonzero, is when the compositor gave the swap (CLOCK_MONOTONIC) and
  // `period_ns` the panel's refresh period: a present reports to the frame hint (frame_hint.hpp)
  // how long its frame took from there to the window's picture when it drew, or how long the
  // wait took to time out otherwise (which still reaches ADPF; only drawn frames enter the
  // swap-to-picture statistics). `swap`, where nonzero, is the swap's id, which the display tells
  // of once the frame is on the glass (kShown); `not_before_ns`, where nonzero, the time the
  // screen is not to show the picture before.
  //
  // `signal`, where given, is the frame's render event as the display holds it and its value:
  // the device shows the present no sooner than a command buffer that signals it is submitted
  // to the GPU, or the event reaches it, or its timeout passes (RgfxPresentSurfaceWait).
  // `render_ms` is how long its render may take before the copy's own wait starts.
  int32_t present(uint32_t surface, uint64_t* copied, uint64_t since_ns, uint64_t period_ns,
                  uint64_t epoch, uint32_t swap, uint64_t not_before_ns, FrameTrace* frame = nullptr,
                  int render_ms = 0, const RgfxPresentSurfaceWait* signal = nullptr) {
    *copied = 0;
    if (!display_out_) return kIOReturnUnsupported;
    if (surface == 0) {
      // A replacement connection may hide while an older swap waits on its producer.
      std::lock_guard<std::mutex> hold(present_lock_);
      PresentStage stage(frame);
      stage.locked();
      hide_epoch_.fetch_add(1, std::memory_order_relaxed);
      display_out_->hide();
      if (shown_surface_) stage.posted(post_present(0));
      return kIOReturnSuccess;
    }
    std::unique_lock<std::mutex> hold(present_lock_);
    PresentStage stage(frame);
    stage.locked();
    if (epoch != hide_epoch_.load(std::memory_order_relaxed) || surface == refused_surface_)
      return kIOReturnUnsupported;
    // Before the device has the present: its frame may come to the image reader at once, and
    // while the layer is hidden that drops it.
    const uint64_t seqno = stage.posted(post_present(surface, signal));
    auto pending = copies_.emplace(seqno, CopyState::kPending).first;
    const int drawn_ms = kPresentDrawnMs + render_ms;
    copy_changed_.wait_for(hold, std::chrono::milliseconds(drawn_ms),
                           [&] { return pending->second != CopyState::kPending; });
    const CopyState state = pending->second;
    if (frame) {
      frame->mark(FrameTrace::Notified);
      frame->state = state == CopyState::kDrawn ? "drawn" : state == CopyState::kRefused ? "refused" : "pending";
    }
    copies_.erase(pending);
    if (state == CopyState::kRefused) {
      return kIOReturnUnsupported;
    }
    const bool drawn = state == CopyState::kDrawn;
    if (drawn) {
      display_out_->show();
      *copied = 1;
    } else {
      // Its picture may be drawn yet, after the next present is posted: the display then cannot
      // tell that frame from the next present's, and gives it no time.
      if (++presents_not_drawn_ <= 10 || presents_not_drawn_ % 256 == 0)
        say("the display: no copy of surface %u's present after %d ms (%llu so far)", surface, drawn_ms,
            (unsigned long long)presents_not_drawn_.load());
    }
    hold.unlock();
    return kIOReturnSuccess;
  }

  // The display shows no surface, where it showed one. `why` for the log, null for none.
  bool present_none(const char* why, uint64_t releasing = 0, FrameTrace* frame = nullptr) {
    std::lock_guard<std::mutex> hold(present_lock_);
    PresentStage stage(frame);
    stage.locked();
    if (!shown_surface_) return false;
    // A release can wait on other GPU work. Clearing an unrelated surface
    // before its window copy would lose the last frame until the next swap.
    if (releasing && shown_block_ && releasing != shown_block_) return false;
    if (why) VERBOSE("the display lets go of surface %u: %s", shown_surface_, why);
    stage.posted(post_present(0));
    return true;
  }

  // `signal`, where given, goes after the generation's place, and says so where the surface is
  // not in place and has none (RGFX_PRESENT_WAIT_NO_GEN): a generation of 0 would still fill a
  // cache that holds none yet.
  uint64_t post_present(uint32_t surface, const RgfxPresentSurfaceWait* signal = nullptr) {  // present_lock_ held
    struct {
      RgfxPresentSurface show;
      RgfxPresentSurfaceGen gen;
      RgfxPresentSurfaceWait signal;
    } message = {};
    static_assert(offsetof(decltype(message), gen) == RGFX_PRESENT_SURFACE_GEN_OFFSET, "the generation follows");
    static_assert(offsetof(decltype(message), signal) == RGFX_PRESENT_SURFACE_WAIT_OFFSET, "the signal follows");
    message.show.header.type = RGFX_CMD_PRESENT_SURFACE;
    message.show.iosurface_id = surface;
    message.show.transaction_id = ++present_ids_;
    // A surface in place is shown as of its CPU generation: the device reads its pages first
    // where a CPU wrote them since it last did.
    bool cached = false;
    shown_block_ = 0;
    if (surface) {
      std::lock_guard<std::mutex> hold(surface_lock_);
      auto it = surfaces_.find(surface);
      if (it != surfaces_.end() && !it->second.making && !it->second.releasing) {
        cached = true;
        shown_block_ = it->second.offset;
        message.gen.cpu_gen = it->second.cpu_gen;
      }
    }
    uint64_t seqno = 0;
    if (signal) {
      message.signal = *signal;
      if (!cached) message.signal.flags |= RGFX_PRESENT_WAIT_NO_GEN;
    }
    const size_t size = signal ? sizeof message : cached ? RGFX_PRESENT_SURFACE_WAIT_OFFSET : sizeof message.show;
    post(ControlMessage{reinterpret_cast<const uint8_t*>(&message), size},
         0, nullptr, &seqno, [] { return false; });
    presents_[seqno] = surface;
    shown_surface_ = surface;
    shown_seqno_ = seqno;
    return seqno;
  }

  // The control ring's answer `seqno`, where it is a present's (the service thread).
  bool present_answered(uint64_t seqno, uint32_t status) {
    std::lock_guard<std::mutex> hold(present_lock_);
    auto it = presents_.find(seqno);
    if (it == presents_.end()) return false;
    if (status == RGFX_STATUS_OK) {
      refused_surface_ = 0;
    } else {
      // A refused replacement leaves the previous surface on the display.
      if (seqno == shown_seqno_) shown_block_ = 0;
      refused_surface_ = it->second;
      if (auto pending = copies_.find(seqno); pending != copies_.end()) {
        pending->second = CopyState::kRefused;
        copy_changed_.notify_all();
      }
      if (++presents_refused_ <= 10 || presents_refused_ % 256 == 0)
        say("the display: the present of surface %u was answered %u (%u so far)", it->second, status,
            presents_refused_);
    }
    presents_.erase(it);
    return true;
  }

  // Whether a LIBRARY_FROM_REGION message is its library's last chunk, the one the device
  // answers.
  static bool last_library_chunk(const uint8_t* message, uint64_t size) {
    RgfxLibraryFromRegion chunk;
    if (size < sizeof chunk) return false;
    memcpy(&chunk, message, sizeof chunk);
    const uint64_t end = chunk.chunk_offset + chunk.byte_length;
    return end < chunk.chunk_offset || end >= chunk.total_length;
  }

  static bool send_packet(HANDLE link, const gpulink::Reply& rp, const std::vector<uint8_t>& struct_out) {
    static thread_local std::vector<uint8_t> whole;
    whole.resize(sizeof rp + struct_out.size());
    memcpy(whole.data(), &rp, sizeof rp);
    if (!struct_out.empty()) memcpy(whole.data() + sizeof rp, struct_out.data(), struct_out.size());
    DWORD done;
    return WriteFile(link, whole.data(), static_cast<DWORD>(whole.size()), &done, nullptr) && done == whole.size();
  }

  RvgGraphicsDevice* device_ = nullptr;
  volatile uint8_t* region_ = nullptr;
  uint64_t size_ = 0;
  HANDLE region_section_ = nullptr;  // the library's
  uint64_t features_ = 0, taken_ = 0;
  uint32_t features_ext_ = 0;

  std::mutex irq_lock_;  // raised_
  std::condition_variable irq_changed_;
  uint64_t raised_ = 0;
  std::vector<uint8_t> posted_scratch_;  // reused by service_loop's note_posted()
  std::thread service_;
  uint64_t consumed_ = 0;  // the control completion ring's count (the service thread's)

  std::mutex post_lock_;  // the control ring's producer side
  std::mutex trace_lock_;  // --trace: the three below
  std::map<uint64_t, std::pair<uint32_t, uint32_t>> sizes_;           // a texture's width and height
  std::unordered_map<uint64_t, std::string> names_;  // a compute pipeline's function, by its object
  std::unordered_map<uint64_t, uint32_t> formats_;   // a texture's pixel format
  std::unordered_map<uint64_t, char> kinds_;         // how a texture was made (note_texture)
  std::unordered_map<uint64_t, uint64_t> where_;     // a heap's or a buffer's place in the region
  std::unordered_map<std::string, int> shown_;       // how often a kernel's uniforms were printed
  std::map<std::pair<uint64_t, uint64_t>, std::string> posted_text_;  // (queue, seqno): what a buffer holds
  uint64_t trace_base_ns_ = 0;
  // The batched submits this host offers the bundle (--no-batch: none), kRgfxKextFeature bits.
  const uint64_t batch_features_ = g_batch ? kRgfxKextFeatureSubmitBatch | kRgfxKextFeatureQueuePublish : 0;
  uint64_t produced_ = 0;
  uint64_t seqno_ = 0;

  // Reclaiming pages can take milliseconds. Keep it off the completion thread's lock_.
  // Take blocks_lock_ before lock_, and never wait for it while holding surface_lock_.
  std::mutex blocks_lock_;
  std::condition_variable blocks_changed_;
  uint32_t reclaiming_ = 0;  // detached blocks currently being zeroed off blocks_lock_
  std::map<uint64_t, uint64_t> free_;  // region offset -> bytes, no two adjacent

  std::mutex lock_;  // all below, and every Client
  QueueWaiters queue_waiters_;  // CPU locks and cross-context reads
  std::condition_variable events_changed_;   // events_ (display_wait)
  std::condition_variable deferred_changed_;
  std::map<uint64_t, Waiter> waiters_;
  std::thread block_worker_;
  std::condition_variable returns_changed_;
  // Changes take blocks_lock_ then lock_. Either lock suffices for reading.
  std::array<BlockReturn, kReturnSlots> returns_{};
  size_t returns_count_ = 0;
  DeferredAnswers deferred_answers_;
  std::unique_ptr<SharedPipelines> shared_pipelines_;
  // Pipeline creates the device refused, by pipeline_refusal_key below: the reflection reply
  // bytes plus insertion time, replayed with a fresh seqno and current obj_id until
  // kRefusalCacheTtl elapses (so transient refusals such as sampler-index exhaustion recover).
  struct RefusedPipeline {
    std::vector<uint8_t> reply;
    std::chrono::steady_clock::time_point at;
  };
  static constexpr auto kRefusalCacheTtl = std::chrono::seconds(30);
  std::unordered_map<uint64_t, RefusedPipeline> refused_pipelines_;
  std::map<uint64_t, std::unique_ptr<Client>> clients_;
  uint64_t client_ids_ = 0;
  RgfxContextSlots slots_ = kRgfxContextSlotsEmpty;
  uint32_t context_units_ = kRgfxContextOldSpanUnits;
  uint32_t next_context_ = 1;
  const void* id_owners_[RGFX_RESOURCE_ID_SMALL_CHUNKS] = {};
  DisplayEvents display_events_;
  std::map<uint64_t, EventPort> events_;  // the shared events' ports, by name
  uint64_t event_names_ = 0;              // the last name given
  uint32_t display_context_ = 0;
  uint64_t display_queue_ = 0;  // its listen queue's id, 0 before the display's start

  std::mutex display_lock_;  // the display's start, its events' making, and a port's end
  bool display_failed_ = false;
  uint64_t display_ids_ = 1;  // the last id given in its context; 1 is its queue
  std::atomic<uint64_t> display_complete_{0};  // its completion ring's offset, 0 for none
  uint64_t display_consumed_ = 0;              // the service thread's count of that ring

  HANDLE ram_section_ = nullptr;  // the surface RAM's
  uint64_t ram_size_ = 0;  // its bytes, 0 for none
  bool surfaces_in_place_ = false;
  std::mutex surface_lock_;  // all below; before lock_, and held over no wait for the device
  std::condition_variable surface_changed_;
  size_t surface_retire_waiters_ = 0;  // under surface_lock_
  std::map<uint32_t, SurfaceBlock> surfaces_;  // by IOSurfaceID
  // Selector 8 only knows the offset. Map nodes stay put from successful creation
  // through any refused releases, until the device accepts the release.
  std::unordered_map<uint64_t, SurfaceBlock*> surfaces_by_offset_;
  SurfaceWrites surface_writes_;
  uint64_t surface_serials_ = 0;
  uint32_t surfaces_refused_ = 0, surface_downloads_refused_ = 0, surface_waits_out_ = 0;

  DisplayWindow* display_out_ = nullptr;  // where presented surfaces go
  static constexpr uint32_t kPresentCopied = 0x49444350;  // IDCP, CompleteAnswer::android_copy_notice
  static constexpr uint64_t kSwapWaitMaxMs = 60000;  // the most of a swap's wait a present adds to it
  std::atomic<uint64_t> presents_not_drawn_{0};
  enum class CopyState : uint8_t { kPending, kDrawn, kRefused };
  std::atomic<uint64_t> hide_epoch_{0};  // advanced under present_lock_, sampled before waiting
  std::mutex present_lock_;  // all below; held over a present's post, and under no other lock
  std::condition_variable copy_changed_;
  std::map<uint64_t, CopyState> copies_;  // one entry per caller waiting for its own draw
  uint32_t present_ids_ = 0;
  std::map<uint64_t, uint32_t> presents_;  // the presents not yet answered: seqno -> surface
  uint32_t refused_surface_ = 0;
  uint32_t shown_surface_ = 0;  // the last asked for, 0 for none
  uint64_t shown_seqno_ = 0;
  uint64_t shown_block_ = 0;    // its in-place block's offset, 0 if unknown
  uint32_t presents_refused_ = 0;

  std::mutex size_cache_lock_;
  std::unordered_map<SizeDescKey, RgfxSizeAndAlign, SizeDescHash> size_cache_cur_, size_cache_prev_;
};

}  // namespace

extern "C" bool ikernel_gpu_start(const IkernelGpuOptions* options, IkernelGpuDevice* device) {
  static Host host;
  static DisplayWindow display(*options);
  static std::wstring name;
  static std::vector<uint8_t> record;
  g_verbose = options->verbose;
  name = options->pipe;
  if (!host.start(&display, options->surface_ram_bytes)) return false;
  record = host.record();
  *device = {record.data(), static_cast<uint32_t>(record.size()), host.region_section(), nullptr, 0};
  device->surface_ram = host.surface_ram(&device->surface_ram_bytes);
  // The next connection's end is there before the last one is served: a caller finds one always.
  const auto end = [] {
    constexpr DWORD kSize = sizeof(gpulink::Request) + gpulink::kStructMax;
    return CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, kSize, kSize, 0, nullptr);
  };
  const HANDLE first = end();
  if (first == INVALID_HANDLE_VALUE) {
    say("no pipe (error %lu)", GetLastError());
    return false;
  }
  std::thread([first, end] {
    name_thread(L"gpu listener");
    for (HANDLE link = first;;) {
      if (!ConnectNamedPipe(link, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
        DisconnectNamedPipe(link);  // its caller has gone already
        continue;
      }
      HANDLE next;
      while ((next = end()) == INVALID_HANDLE_VALUE) Sleep(10);
      std::thread([link] {
        name_thread(L"gpu client");
        host.serve(link);
      }).detach();
      link = next;
    }
  }).detach();
  return true;
}

extern "C" void ikernel_gpu_resized(bool sideways) { rvg_win32_redraw(sideways); }
extern "C" void ikernel_gpu_stop() { rvg_quiesce_for_exit(2500); }
