// SPDX-License-Identifier: GPL-3.0-or-later

#include "base/full_screen_choice.h"
#include "base/pointer_choice.h"
#include "base/mac_display.h"
#include "base/mac_glass.h"
#include "base/mac_keyboard.h"
#include "base/mac_time_zone.h"
#include "base/sip_choice.h"
#include "ikernel/disk_images.h"
#include "ikernel/mac_helper.h"
#include "ikernel/tty.h"
#include "ikernel/volumes.h"
#include "ikernel/session.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "base/log.h"
#include "base/shared_arena.h"
#include "base/world.h"
#include "ikernel/commpage.h"
#include "ikernel/exec.h"
#include "ikernel/futex.h"
#include "ikernel/identity.h"
#include "ikernel/accounting.h"
#include "ikernel/audio.h"
#include "ikernel/channels.h"
#include "ikernel/loader.h"
#include "ikernel/parcels.h"
#include "ikernel/file_events.h"
#include "ikernel/file_locks.h"
#include "ikernel/network_settings.h"
#include "ikernel/path.h"
#include "ikernel/policy.h"
#include "ikernel/semaphores.h"
#include "ikernel/shared_cache.h"
#include "ikernel/sysctl.h"
#include "ikernel/threads.h"
#include "kernel/hostlink.h"
#include "kernel/iokit.h"
#include "kernel/iosurface.h"
#include "vm/guest_space.h"
#include "wrappers/block_recorder.h"
#include "wrappers/gpu_host.h"
#include "wrappers/guest_cpu.h"
#include "wrappers/camera_host.h"
#include "wrappers/clipboard_host.h"
#include "wrappers/control_host.h"
#include "wrappers/network_host.h"
#include "wrappers/shared_folder_host.h"
#include "wrappers/sound_host.h"
#include "wrappers/translation_store.h"
#include "xnu/fd_events.h"
#include "xnu/gpu.h"
#include "xnu/identity.h"
#include "xnu/iokit_host.h"
#include "xnu/jetsam.h"
#include "xnu/log.h"
#include "xnu/memobj.h"
#include "xnu/panel.h"
#include "xnu/proc.h"
#include "xnu/shm.h"
#include "xnu/signals.h"

namespace idw::ikernel::session {
namespace {

namespace shm = idroid::shm;

constexpr int kCannotRun = 126;
constexpr uint64_t kInUse = 2000;  // ms after a touch in which nothing is translated ahead of its use
constexpr int kTranslatingProcesses = 2, kTranslatingThreads = 3;  // each: a process emits one block at a time

struct Session {
  Process options;
  wchar_t root[4096];  // empty: no files
  idroid::host::KeyStoreKey key;
  // The one request to the host at a time.
  shm::Lock lock;
  std::atomic<uint32_t> asked, answered;
  const void* start;
  uint32_t started;
  uint64_t guest_code;
  std::atomic<uint32_t> recording;
};
Session* g_session;
HANDLE g_sections[3];  // the two that attach_memory() maps, and shared translations or none
HANDLE g_job;          // the host's: ends every process with it
Process g_process;

// Shared memory, in the same order in every process.
bool attach_memory() {
  return world::init() && shared_arena::init(&g_sections[0]) && futex::init(!g_sections[1]) && shm::init(&g_sections[1]);
}
void set_up(int32_t first_pid, const idroid::gpu::Device* gpu = nullptr) {
  const bool starts_session = first_pid != 0;
  shm::root(g_session);
  // Before the registry, which has it.
  if (!starts_session) idroid::hostlink::g_refresh_hz = static_cast<int>(g_session->options.refresh);
  shared_arena::Lock* code_locks;
  shm::root(code_locks, GuestCpu::kSharedCodeLocks);
  uint64_t key = 0, code = 0;
  // Of iOS alone: other programs have no system libraries.
  if (first_pid == 1) code = shared_cache::signature() + (gpu != nullptr);
  if (code) g_session->guest_code = code;
  std::vector<uint64_t> first;
  const HANDLE kept = first_pid == 1 ? translation_store::open(path::beside_root(L"translations").c_str(), code, &key, &first) : nullptr;
  if (!first.empty()) logf("ikernel: %zu often used blocks come first", first.size());
  if ((starts_session || g_sections[2]) && !GuestCpu::init_shared_code(&g_sections[2], code_locks, kept, key, code, first))
    logf("ikernel: no memory to share translations in (error %lu)", GetLastError());
  idroid::proc::init(first_pid);
  sysctl::init();
  idroid::memobj::init();
  idroid::fd_events::init();
  identity::init();
  policy::init();
  channels::init();
  tty::init();
  volumes::init();
  file_events::init();
  parcels::init();
  idroid::gpu::init(gpu);  // before the registry, which has it
  idroid::iosurface::init();
  idroid::iokit::init_panel_power();
  idroid::iokit::init_input();
  idroid::iokit::init();
  accounting::init();
  semaphores::init();
  file_locks::init();
  idroid::panel::init();
  if (!audio::init()) logf("ikernel: no memory for the sound devices");
}

// Ends every guest and writes what is kept for the next session. Whoever comes second waits.
void finish() {
  static std::once_flag once;
  std::call_once(once, [] {
    gpu_host::stop();
    TerminateJobObject(g_job, 0);
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION guests{};
    for (int i = 0; i < 300; ++i) {
      if (!QueryInformationJobObject(g_job, JobObjectBasicAccountingInformation, &guests, sizeof guests, nullptr) || !guests.ActiveProcesses) break;
      Sleep(10);
    }
    GuestCpu::close_shared_code();
  });
}

// `start` is null for a process that only translates.
uint32_t create_process(const void* start) {
  wchar_t program[MAX_PATH * 4], command[MAX_PATH * 4 + 80];
  if (!GetModuleFileNameW(nullptr, program, static_cast<DWORD>(std::size(program)))) return 0;
  swprintf(command, std::size(command), L"\"%ls\" --guest %llx %llx %llx %llx", program,
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_sections[0])),
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_sections[1])),
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_sections[2])),
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(start)));
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof startup;
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  startup.StartupInfo.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  startup.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  // It is in the job from the start: it ends with this process, whenever that is.
  alignas(16) char attributes[256];
  SIZE_T size = sizeof attributes;
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes);
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) ||
      !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &g_job, sizeof g_job, nullptr, nullptr))
    return 0;
  PROCESS_INFORMATION process;
  // It inherits the sections and the futex events under the values they have here.
  if (!CreateProcessW(program, command, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | (start ? 0 : BELOW_NORMAL_PRIORITY_CLASS), nullptr, nullptr, &startup.StartupInfo,
                      &process)) {
    logf("ikernel: cannot start a process (error %lu)", GetLastError());
    return 0;
  }
  // Windows slows down processes without a window, and here nearly all of the work is done by such.
  PROCESS_POWER_THROTTLING_STATE speed{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0};
  SetProcessInformation(process.hProcess, ProcessPowerThrottling, &speed, sizeof speed);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return process.dwProcessId;
}

// After a new version of this program: translates what the one before had, beside everything else, so
// that programs do not have to wait for it when they are first opened.
[[noreturn]] void translate_again() {
  const uint64_t began = GetTickCount64();
  shared_cache::Info cache;
  if (!shared_cache::map(&cache)) {
    std::wstring file;
    uint32_t kind;
    for (size_t i = 0; GuestCpu::program_at(i, &file, &kind); ++i) {
      loader::Image image;
      if (!file.empty()) loader::map_image(path::beside_root(file), static_cast<loader::Kind>(kind), 0, &image);
    }
    std::vector<std::thread> threads;
    for (int i = 0; i < kTranslatingThreads; ++i)
      threads.emplace_back([] {
        GuestCpu cpu([](GuestCpu&, uint32_t, void*) {}, nullptr);
        while (cpu.translate_again())
          while (idroid::panel::idle_time() < kInUse) Sleep(100);
      });
    for (std::thread& t : threads) t.join();
    if (g_session->options.log_missing) logf("ikernel: translated again after %.1f s", static_cast<double>(GetTickCount64() - began) / 1000);
  }
  TerminateProcess(GetCurrentProcess(), 0);
  __builtin_trap();
}

void* serve(void*) {
  for (uint32_t done = 0;; ++done) {
    while (g_session->asked.load() == done) shm::wait(&g_session->asked, done, -1);
    g_session->started = create_process(g_session->start);
    g_session->answered.store(done + 1);
    shm::futex_wake_all(&g_session->answered);
  }
}

}  // namespace

uint32_t start_process(const void* start) {
  shm::Hold hold(g_session->lock);
  g_session->start = start;
  const uint32_t before = g_session->answered.load();
  g_session->asked.fetch_add(1);
  shm::futex_wake_all(&g_session->asked);
  while (g_session->answered.load() == before) shm::wait(&g_session->answered, before, -1);
  return g_session->started;
}

int host(const wchar_t* root, const Process& options, const panel_window::Options& screen, const std::vector<std::string>& arguments) {
  const bool launchd = arguments[0] == "/sbin/launchd";
  const int32_t first = launchd ? 1 : 2;
  commpage::set_memory_size(options.memory);
  idroid::hostlink::g_refresh_hz = static_cast<int>(options.refresh);
  if (*root && !control_host::claim(root) && launchd) {
    logf("ikernel: iOS already runs with this root");
    return kCannotRun;
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  g_job = CreateJobObjectW(nullptr, nullptr);
  const HANDLE ends = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
  JOBOBJECT_ASSOCIATE_COMPLETION_PORT port{nullptr, ends};
  if (!attach_memory() || !g_job || !ends ||
      !SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
      !SetInformationJobObject(g_job, JobObjectAssociateCompletionPortInformation, &port, sizeof port)) {
    logf("ikernel: cannot set up (error %lu)", GetLastError());
    return kCannotRun;
  }
  const auto& phone = idroid::identity::get();
  idroid::gpu::Device gpu;
  gpu.camera = *root && camera_host::installed(root);
  panel_window::Options window = screen;
  window.mac = idroid::identity::mac();
  window.mouse = window.mac && !(*root && pointer_choice::touch(root));
  window.full_screen = window.mac && *root && full_screen_choice::on(root);
  SetEnvironmentVariableW(idroid::identity::kSipVariable, window.mac && *root && sip_choice::off(root) ? L"1" : nullptr);
  // A Mac has /Volumes on its Data volume, which the firmware's system volume comes without.
  if (window.mac && *root) {
    CreateDirectoryW((std::wstring(root) + L"\\Volumes").c_str(), nullptr);
    mac_display::apply(root);
    mac_keyboard::apply(root);
    if (launchd) mac_glass::apply(root);  // not for the programs it runs itself
    if (launchd) disk_images::boot(root);
    if (launchd) mac_helper::install(root);
    if (launchd) window.shared = std::wstring(root) + mac_helper::kHostFolder;
    if (launchd) window.root = root;
    if (launchd) tty::boot(root);
    if (launchd) mac_time_zone::apply(root);
  }
  const bool shows = panel_window::start(window, finish, phone.panel_width, phone.panel_height);
  if (launchd && !options.gpu) logf("ikernel: graphics acceleration is off: the processor draws");
  const bool has_gpu = shows && launchd && options.gpu &&
                       gpu_host::start(panel_window::gpu_area(), panel_window::show_gpu_area, phone.panel_width, phone.panel_height,
                                       options.gpu_log, &gpu);
  set_up(first, has_gpu ? &gpu : nullptr);
  g_session->options = options;
  if (options.log_missing) idroid::g_log_mask |= static_cast<uint32_t>(idroid::Log::kMissing);
  if (wcslen(root) >= std::size(g_session->root)) {
    logf("ikernel: the root's path is too long");
    return kCannotRun;
  }
  wcscpy(g_session->root, root);
  if (*root && !idroid::host::load_key_store_key(g_session->key)) logf("ikernel: no key for the keychain (error %lu)", GetLastError());
  for (const DWORD which : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE})
    SetHandleInformation(GetStdHandle(which), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

  if (launchd) {
    network_settings::prepare();
    idroid::gpu::write_corevideo_alignment();
  }
  network_host::start();
  sound_host::start(root);
  if (*root) camera_host::start(root);
  if (*root) shared_folder_host::start();
  if (shows && *root) clipboard_host::start(panel_window::window());
  control_host::start();
  exec::Start* const start = exec::first_program(first, arguments);
  const uint32_t process = create_process(start);
  if (!process || !idroid::start_kernel_thread(serve) || (shows && !panel_window::show_pictures())) return kCannotRun;
  const HANDLE running = OpenProcess(SYNCHRONIZE, FALSE, process);
  idroid::proc::fork_started(first, process);
  exec::go(start);
  if (const size_t blocks = GuestCpu::blocks_to_translate()) {
    logf("ikernel: this is a new version: %zu blocks are translated again in the background", blocks);
    for (int i = 0; i < kTranslatingProcesses; ++i) create_process(nullptr);
  }
  for (uint64_t looked = 0;;) {
    if (launchd && GetTickCount64() - looked >= 1000) {
      looked = GetTickCount64();
      idroid::proc::measure_memory();
      idroid::jetsam::look();
      if (*options.record && !g_session->recording.load() && GetFileAttributesW((std::wstring(options.record) + L"\\go").c_str()) != INVALID_FILE_ATTRIBUTES)
        g_session->recording.store(1);
    }
    DWORD message = 0;
    ULONG_PTR key;
    OVERLAPPED* about = nullptr;
    {
      world::Blocking blocking;
      constexpr DWORD kLook = 1000;  // in case a message is lost
      GetQueuedCompletionStatus(ends, &message, &key, &about, kLook);
    }
    if (message == JOB_OBJECT_MSG_EXIT_PROCESS || message == JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS)
      idroid::proc::host_process_ended(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(about)));
    else if (!message && WaitForSingleObject(running, 0) == WAIT_OBJECT_0)
      idroid::proc::host_process_ended(process);
    int32_t status = 0;
    if (idroid::proc::ended(first, &status)) {
      finish();
      const int code = status & 0x7F ? 128 + (status & 0x7F) : status >> 8 & 0xFF;
      // Not by returning: the graphics library still has threads, which its destructors do not expect.
      fflush(nullptr);
      if (has_gpu) TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
      return code;
    }
  }
}

void guest(wchar_t** arguments) {
  const auto number = [](const wchar_t* text) { return static_cast<uintptr_t>(wcstoull(text, nullptr, 16)); };
  if (!guest_space::reserve(idroid::identity::mac() ? guest_space::kHiMac : guest_space::kHiPhone)) {
    logf("ikernel: cannot reserve the guest address range (error %lu)", GetLastError());
    ExitProcess(kCannotRun);
  }
  g_sections[0] = reinterpret_cast<HANDLE>(number(arguments[0]));
  g_sections[1] = reinterpret_cast<HANDLE>(number(arguments[1]));
  g_sections[2] = reinterpret_cast<HANDLE>(number(arguments[2]));
  if (!attach_memory()) {
    logf("ikernel: cannot reach the session (error %lu)", GetLastError());
    ExitProcess(kCannotRun);
  }
  set_up(0);
  for (const HANDLE section : g_sections)
    if (section) CloseHandle(section);  // the views stay
  g_process = g_session->options;
  commpage::set_memory_size(g_process.memory);
  idroid::iokit::set_serial(g_process.serial);
  if (g_process.log_missing) idroid::g_log_mask |= static_cast<uint32_t>(idroid::Log::kMissing);
  if (g_session->root[0]) path::set_root(g_session->root);
  if (!number(arguments[3])) translate_again();
  if (*g_process.record) block_recorder::prepare(g_process.record, g_session->guest_code, &g_session->recording);
  idroid::host::use_key_store_key(g_session->key);
  idroid::signals_init();
  threads::init(g_process);
  exec::enter(g_process, reinterpret_cast<exec::Start*>(number(arguments[3])));
}

}  // namespace idw::ikernel::session
