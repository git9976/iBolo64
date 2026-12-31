// SPDX-License-Identifier: GPL-3.0-or-later
//
// Values and layouts follow iDroid's kernel/bsd.cpp and bsd_misc.cpp
// (GPL-3.0-or-later): an iPhone 14 with iOS 27.2.1.

#define _CRT_RAND_S
#include "ikernel/system.h"

#include <stdlib.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

#include "base/log.h"
#include "ikernel/code_signature.h"
#include "ikernel/commpage.h"
#include "ikernel/policy.h"
#include "ikernel/process.h"
#include "ikernel/process_info.h"
#include "ikernel/shared_cache.h"
#include "ikernel/sysctl.h"
#include "kernel/gen/trap_names.inc"
#include "vm/guest_space.h"
#include "xnu/identity.h"
#include "xnu/proc.h"

namespace idw::ikernel::system {
namespace {

using namespace idroid::gen;
using files::Result;
namespace space = guest_space;

constexpr int kEperm = 1, kEfault = 14, kEinval = 22, kEnotsup = 45;

// What SIP allows. On: follows iDroid's kernel/bsd_misc.cpp. Off: everything but
// CSR_ALLOW_APPLE_INTERNAL (0x10).
Result csr_call(uint64_t operation, uint64_t address, uint64_t size) {
  const uint32_t config = idroid::identity::sip_off() ? 0xFEF : 0;
  if (!address || size < sizeof config) return {kEperm};
  if (operation == 1) return {space::copy_out(address, &config, sizeof config) ? 0 : kEfault};  // the active configuration
  uint32_t asked = 0;
  if (operation || !idroid::identity::sip_off()) return {kEperm};
  if (!space::copy_in(&asked, address, sizeof asked)) return {kEfault};
  return {(config & asked) == asked ? 0 : kEperm};
}
Result get_entropy(uint64_t to, uint64_t size) {
  uint32_t bytes[64];
  if (size > sizeof bytes) return {kEinval};
  for (uint32_t& word : bytes) rand_s(&word);
  return {space::copy_out(to, bytes, size) ? 0 : kEfault};
}

Result get_limit(const uint64_t* a) {
  constexpr uint32_t kStack = 3, kFiles = 8;
  constexpr uint64_t kInfinity = INT64_MAX;
  uint64_t limit[2] = {kInfinity, kInfinity};
  const uint32_t which = static_cast<uint32_t>(a[0]) & ~0x1000u;
  if (which > 8) return {kEinval};
  if (which == kFiles) limit[0] = limit[1] = 10240;
  if (which == kStack) limit[0] = limit[1] = 8ull << 20;
  return {space::copy_out(a[1], limit, sizeof limit) ? 0 : kEfault};
}

Result time_of_day(const uint64_t* a) {
  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  const uint64_t us = ((static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime) - 116444736000000000ull) / 10;
  const int64_t value[2] = {static_cast<int64_t>(us / 1000000), static_cast<int64_t>(us % 1000000)};
  const uint64_t ticks = commpage::absolute_time();
  if (a[0] && !space::copy_out(a[0], value, sizeof value)) return {kEfault};
  if (a[2] && !space::copy_out(a[2], &ticks, sizeof ticks)) return {kEfault};
  return {};
}

Result advise(const uint64_t* a) {
  constexpr uint32_t kFreeReusable = 7, kZero = 11;
  const auto advice = static_cast<uint32_t>(a[2]);
  if (!a[1] || (advice != kZero && advice != kFreeReusable)) return {};
  if (advice == kFreeReusable) {
    // The contents are not needed any more. Whole pages only.
    const uint64_t start = space::round_up(a[0]), end = space::round_down(a[0] + a[1]);
    space::Extent e;
    if (start < end && space::contains(start, end - start) && space::extent(start, &e) && !e.shared && e.end >= end &&
        (e.prot & space::kWrite))
      space::zero(start, end - start);
    return {};
  }
  const uint64_t start = space::round_down(a[0]), size = space::round_up(a[0] + a[1]) - start;
  if (!space::contains(start, size)) return {kEinval};
  return {space::zero(start, size) ? 0 : kEinval};
}

// iopolicysys(command, {scope, type, policy}): kept for those who ask again.
Result io_policy(const uint64_t* a) {
  static std::atomic<int32_t> process_policy[3][32];
  thread_local int32_t thread_policy[32];
  int32_t p[3];
  if (!space::copy_in(p, a[1], sizeof p)) return {kEfault};
  if (p[0] < 0 || p[0] > 2 || p[1] < 0 || p[1] >= 32) return {kEinval};
  const bool thread = p[0] == 1;
  if (a[0] == 2) {
    if (thread) thread_policy[p[1]] = p[2];
    else process_policy[p[0]][p[1]] = p[2];
    return {};
  }
  if (a[0] != 1) return {kEinval};
  const int32_t value = thread ? thread_policy[p[1]] : process_policy[p[0]][p[1]].load();
  return {space::copy_out(a[1] + 8, &value, sizeof value) ? 0 : kEfault};
}

uint64_t in_100ns(const FILETIME& t) { return static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

Result resource_usage(const uint64_t* a) {
  const int32_t who = static_cast<int32_t>(a[0]);
  if (who != 0 && who != -1) return {kEinval};
  int64_t usage[18] = {};
  FILETIME created, ended, kernel, user;
  if (!who && GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) {
    usage[0] = static_cast<int64_t>(in_100ns(user) / 10000000);
    usage[1] = static_cast<int64_t>(in_100ns(user) / 10 % 1000000);
    usage[2] = static_cast<int64_t>(in_100ns(kernel) / 10000000);
    usage[3] = static_cast<int64_t>(in_100ns(kernel) / 10 % 1000000);
  }
  return {space::copy_out(a[1], usage, sizeof usage) ? 0 : kEfault};
}

uint64_t thread_ticks() {
  FILETIME created, ended, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user)) return 0;
  return (in_100ns(kernel) + in_100ns(user)) * commpage::kFrequency / 10000000;
}

// memorystatus_control(command, pid, flags, buffer, size)
Result memory_status(const uint64_t* a) {
  constexpr uint32_t kSetPriority = 2;
  const auto command = static_cast<uint32_t>(a[0]);
  int32_t priority = 0;
  if (command != kSetPriority) return {};
  if (!space::copy_in(&priority, a[3], sizeof priority)) return {kEfault};
  return {idroid::proc::set_memory_priority(static_cast<int32_t>(a[1]), priority)};
}

}  // namespace

bool call(int number, const uint64_t* a, Result* result) {
  switch (number) {
    case B_proc_info: *result = process_info(a); return true;
    case B_proc_info_extended_id: {
      const uint64_t b[6] = {a[0], a[1], a[2], a[5], a[6], a[7]};
      *result = process_info(b);
      return true;
    }
    case B_madvise: *result = advise(a); return true;
    case B_msync: case B_msync_nocancel: case B_mlock: case B_munlock: case B_minherit: *result = {}; return true;
    case B_iopolicysys: *result = io_policy(a); return true;
    case B_getrusage: *result = resource_usage(a); return true;
    case B_thread_selfusage: *result = {0, std::max<uint64_t>(thread_ticks(), 1)}; return true;
    case B_memorystatus_get_level: {
      const int32_t level = idroid::proc::memory_pressure().level;
      *result = {a[0] && !space::copy_out(a[0], &level, sizeof level) ? kEfault : 0};
      return true;
    }
    case B_memorystatus_available_memory: {
      const uint64_t bytes = idroid::proc::memory_left();
      *result = {0, bytes};
      return true;
    }
    case B_gethostuuid: {
      const uint8_t uuid[16] = {0x1D, 0x7A, 0x3C, 0x52, 0x90, 0x4E, 0x4B, 0x11, 0x8F, 0x26, 0x6B, 0xD0, 0x5A, 0x17, 0xE3, 0x01};
      *result = {space::copy_out(a[0], uuid, sizeof uuid) ? 0 : kEfault};
      return true;
    }
    case B_reboot:
      if (idroid::proc::self_pid() != 1) {
        *result = {kEperm};
        return true;
      }
      logf("ikernel: the system %s", a[0] & 8 ? "shuts down" : "restarts");
      end_process(a[0] & 8 ? 'H' : 'R');
    case B_memorystatus_control: *result = memory_status(a); return true;
    // Accounting, policies and reports that nothing here acts on.
    case B_record_system_event: case B_proc_rlimit_control: case B_process_policy:
    case B_proc_uuid_policy: case B_usrctl: case B_ledger: case B_vfs_purge: case B_sfi_ctl: case B_sfi_pidctl:
    case B_system_override: case B_telemetry: case B_log_data: case B_debug_syscall_reject:
    case B_debug_syscall_reject_config: case B_coalition_ledger: case B_objc_bp_assist_cfg_np:
    case B_pid_shutdown_sockets: case B_workq_open:
      *result = {};
      return true;
    case B_kas_info: case B_stack_snapshot_with_config: case B_microstackshot: case B_grab_pgo_data:
      *result = {kEnotsup};
      return true;
    case B_crossarch_trap: *result = {kEnotsup}; return true;
    case B_kdebug_typefilter: case B_kdebug_trace: case B_kdebug_trace64: case B_kdebug_trace_string:
      *result = {};
      return true;
    case B_ptrace: *result = {a[0] == 31 ? 0 : kEperm}; return true;  // PT_DENY_ATTACH
    case B_csops: case B_csops_audittoken: *result = code_signature::call(a, number == B_csops_audittoken); return true;
    case B_getrlimit: *result = get_limit(a); return true;
    case B_setrlimit: *result = {}; return true;
    case B_gettimeofday: *result = time_of_day(a); return true;
    case B_sysctl: *result = sysctl::by_number(a); return true;
    case B_sysctlbyname: *result = sysctl::by_name(a); return true;
    case B_shared_region_check_np: {
      const uint64_t base = shared_cache::info().base;
      *result = a[0] == ~0ull ? Result{} : !base ? Result{kEinval}
                : Result{space::copy_out(a[0], &base, sizeof base) ? 0 : kEfault};
      return true;
    }
    case B___mac_syscall: *result = policy::call(a); return true;
    case B_csrctl: *result = csr_call(a[0], a[1], a[2]); return true;
    case B_getentropy: *result = get_entropy(a[0], a[1]); return true;
    default: return false;
  }
}

}  // namespace idw::ikernel::system
