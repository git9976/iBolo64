// SPDX-License-Identifier: GPL-3.0-or-later

// Small services of the host for iDroid's modules.
#include <windows.h>
#include <psapi.h>
#include <winternl.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <vector>

#include "base/world.h"
#include "commpage.h"
#include "ikernel/accounting.h"
#include "ikernel/futex.h"
#include "kernel/gen/trap_names.inc"
#include "lock.h"
#include "log.h"
#include "mig_host.h"
#include "proc.h"
#include "threads.h"
#include "trap.h"
#include "vm.h"
#include "vm/sparse_table.h"

namespace idroid {
namespace {

// An open process, this one without a handle to close.
class ProcessHandle {
 public:
  explicit ProcessHandle(int32_t pid, DWORD access = PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ)
      : own_(pid <= 0 || static_cast<DWORD>(pid) == GetCurrentProcessId()),
        handle_(own_ ? GetCurrentProcess() : OpenProcess(access, FALSE, static_cast<DWORD>(pid))) {}
  ~ProcessHandle() { if (!own_ && handle_) CloseHandle(handle_); }
  ProcessHandle(const ProcessHandle&) = delete;
  ProcessHandle& operator=(const ProcessHandle&) = delete;
  HANDLE get() const { return handle_; }

 private:
  bool own_;
  HANDLE handle_;
};

uint64_t ticks_of(const FILETIME& t) { return static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

// In 100 ns.
bool process_times(HANDLE process, uint64_t* user, uint64_t* system) {
  FILETIME created, exited, kernel_time, user_time;
  if (!process || !GetProcessTimes(process, &created, &exited, &kernel_time, &user_time)) return false;
  *user = ticks_of(user_time);
  *system = ticks_of(kernel_time);
  return true;
}

}  // namespace

void* private_table(size_t size) {
  void* const table = idw::sparse_table::create(size);
  if (!table) fatal("out of memory");
  return table;
}
void clear_private_table(void* table, size_t size) {
  if (!idw::sparse_table::clear(table, size)) fatal("cannot clear a table");
}

void fatal(const char* what) {
  logf("ikernel: %s", what);
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

namespace commpage {

uint64_t wait_until(uint64_t deadline) {
  for (;;) {
    const uint64_t now = absolute_time();
    if (deadline <= now) return 0;
    // Short of the last second a sleep may be late.
    const uint64_t left = deadline - now, second = kFrequency;
    const uint64_t ticks = left > second ? std::min(left - second / 2, 1000 * second) : left;
    idw::ikernel::futex::sleep(static_cast<int64_t>(ticks * 1000 / (kFrequency / 1000000)));
  }
}

}  // namespace commpage

namespace trap {

bool copy_in(void* to, uint64_t from, size_t size) { return idw::guest_space::copy_in(to, from, size); }
bool copy_out(uint64_t to, const void* from, size_t size) { return idw::guest_space::copy_out(to, from, size); }

void task_counters(int host_pid, uint8_t (&task)[96], bool) {
  memset(task, 0, sizeof task);
  const ProcessHandle process(host_pid);
  uint64_t values[6] = {};
  PROCESS_MEMORY_COUNTERS counters{};
  if (process.get() && GetProcessMemoryInfo(process.get(), &counters, sizeof counters)) {
    values[0] = counters.PagefileUsage;
    values[1] = counters.WorkingSetSize;
  }
  uint64_t user, system;
  if (process_times(process.get(), &user, &system)) {
    values[2] = user * 100;
    values[3] = system * 100;
  }
  memcpy(task, values, sizeof values);
}

int32_t audit_auid_of(int32_t session) { return idw::ikernel::accounting::user_of_session(session); }
AuditIdentity audit_identity_of_pid(int32_t pid) {
  const int32_t session = proc::asid_of_pid(pid);
  return {session, audit_auid_of(session)};
}

const char* bsd_name(int n) {
  const char* name = n > 0 && n < static_cast<int>(std::size(gen::kBsd)) ? gen::kBsd[n].name : nullptr;
  return name ? name : "?";
}
const char* mach_name(int n) {
  const char* name = n > 0 && n < static_cast<int>(std::size(gen::kMach)) ? gen::kMach[n].name : nullptr;
  return name ? name : "?";
}

}  // namespace trap

namespace threads {

int spawn_state(const GuestState&, uint32_t) {
  ILOG(kMissing, "ikernel: missing: thread_create_running");
  return EAGAIN;
}

}  // namespace threads

namespace mig {

int ncpu() { return static_cast<int>(commpage::cpu_count()); }
uint64_t memsize() { return commpage::memory_size(); }

void processor_load(uint32_t* ticks, int count) {
  SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION info[64] = {};
  ULONG size = 0;
  if (NtQuerySystemInformation(SystemProcessorPerformanceInformation, info, sizeof info, &size)) return;
  const int n = std::min<int>(count, static_cast<int>(size / sizeof *info));
  for (int i = 0; i < n; ++i) {
    const auto to_ticks = [](int64_t t) { return static_cast<uint32_t>(t / 100000); };
    ticks[i * 4] = to_ticks(info[i].UserTime.QuadPart);
    ticks[i * 4 + 1] = to_ticks(info[i].KernelTime.QuadPart - info[i].IdleTime.QuadPart);  // kernel time counts idle
    ticks[i * 4 + 2] = to_ticks(info[i].IdleTime.QuadPart);
    ticks[i * 4 + 3] = 0;
  }
}

void read_task_mem(int32_t host_pid, uint64_t* virtual_size, uint64_t* resident, uint64_t* resident_peak) {
  *virtual_size = *resident = *resident_peak = 0;
  const ProcessHandle process(host_pid);
  PROCESS_MEMORY_COUNTERS counters{};
  if (!process.get() || !GetProcessMemoryInfo(process.get(), &counters, sizeof counters)) return;
  // On a phone there is no translator: what it uses is not the program's.
  if (!proc::own_memory(host_pid, resident, resident_peak)) {
    *resident = counters.WorkingSetSize;
    *resident_peak = counters.PeakWorkingSetSize;
  }
  *virtual_size = std::max<uint64_t>(host_pid <= 0 ? vm::mapped_bytes() : counters.PagefileUsage, *resident);
}

uint32_t vm_stats(int32_t* out, uint32_t cap, bool* have_occupancy) {
  PERFORMANCE_INFORMATION info{};
  info.cb = sizeof info;
  const bool ok = GetPerformanceInfo(&info, sizeof info);
  uint32_t v[40] = {};
  if (ok) {
    const auto pages = [&](uint64_t n) { return static_cast<uint32_t>(n * info.PageSize / vm::kPage); };
    const uint64_t in_use = info.PhysicalTotal - info.PhysicalAvailable, wired = info.KernelNonpaged;
    v[0] = pages(info.PhysicalAvailable);           // free
    v[1] = pages(in_use > wired ? in_use - wired : 0);  // active
    v[3] = pages(wired);                            // wired
    v[34] = pages(info.SystemCache);                // of files
    v[35] = v[1];                                   // anonymous
  }
  if (have_occupancy) *have_occupancy = ok;
  const uint32_t n = std::min<uint32_t>(cap, 40);
  memcpy(out, v, n * 4);
  return n;
}

void getrusage(int, rusage* out) {
  uint64_t user = 0, system = 0;
  process_times(GetCurrentProcess(), &user, &system);
  *out = {{static_cast<int64_t>(user / 10000000), static_cast<int64_t>(user / 10 % 1000000)},
          {static_cast<int64_t>(system / 10000000), static_cast<int64_t>(system / 10 % 1000000)}};
}

uint32_t resident_pages(uint64_t lo, uint64_t hi, uint64_t limit) {
  constexpr uint64_t kHostPage = 0x1000;
  constexpr size_t kBatch = 512;
  hi = lo + std::min(hi - lo, limit);
  uint32_t resident = 0;
  uint64_t counted = UINT64_MAX;
  for (uint64_t at = lo; at < hi; at += kBatch * kHostPage) {
    PSAPI_WORKING_SET_EX_INFORMATION info[kBatch];
    const size_t n = static_cast<size_t>(std::min<uint64_t>(kBatch, (hi - at) / kHostPage));
    for (size_t i = 0; i < n; ++i) info[i].VirtualAddress = reinterpret_cast<void*>(at + i * kHostPage);
    if (!n || !QueryWorkingSetEx(GetCurrentProcess(), info, static_cast<DWORD>(n * sizeof *info))) break;
    for (size_t i = 0; i < n; ++i) {
      const uint64_t page = (at + i * kHostPage) / vm::kPage;
      if (!info[i].VirtualAttributes.Valid || page == counted) continue;
      counted = page;
      ++resident;
    }
  }
  return resident;
}

bool region_of_process(int32_t host_pid, uint64_t at, memobj::Region* out) {
  const ProcessHandle process(host_pid);
  if (!process.get()) return false;
  for (at = std::max(at, vm::kGuestLo); at < vm::guest_hi();) {
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQueryEx(process.get(), reinterpret_cast<void*>(at), &info, sizeof info)) return false;
    const uint64_t start = reinterpret_cast<uint64_t>(info.BaseAddress), end = start + info.RegionSize;
    if (info.State == MEM_COMMIT) {
      const bool write = info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY);
      *out = {start, end, 0, info.Protect & PAGE_NOACCESS ? 0 : write ? 3 : 1, info.Type == MEM_MAPPED};
      return true;
    }
    at = end;
  }
  return false;
}

bool read_process(int32_t host_pid, uint64_t from, void* to, size_t size) {
  if (!vm::range_in_guest(from, size)) return false;
  if (host_pid <= 0 || static_cast<DWORD>(host_pid) == GetCurrentProcessId()) return trap::copy_in(to, from, size);
  const ProcessHandle process(host_pid);
  SIZE_T got = 0;
  return process.get() && ReadProcessMemory(process.get(), reinterpret_cast<void*>(from), to, size, &got) && got == size;
}

}  // namespace mig
}  // namespace idroid
