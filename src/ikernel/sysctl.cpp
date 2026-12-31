// SPDX-License-Identifier: GPL-3.0-or-later
//
// Values and layouts follow iDroid's kernel/bsd_sysctl.cpp (GPL-3.0-or-later): an iPhone 14 with
// iOS 27.2.1.

#define _CRT_RAND_S
#include "ikernel/sysctl.h"

#include <stdlib.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <variant>
#include <vector>

#include "base/log.h"
#include "ikernel/commpage.h"
#include "ikernel/interfaces.h"
#include "vm/guest_space.h"
#include "xnu/identity.h"
#include "ikernel/tty.h"
#include "xnu/proc.h"
#include "xnu/shm.h"

namespace idw::ikernel::sysctl {
namespace {

using files::Result;
namespace space = guest_space;
namespace proc = idroid::proc;
// A Mac's answers below follow iDroid's kernel/bsd_sysctl.cpp.
namespace device = idroid::identity;

constexpr int kEperm = 1, kEnoent = 2, kEnomem = 12, kEfault = 14, kEinval = 22, kEnametoolong = 63;

struct Text { const char* value; };
struct Int { int32_t value; };
struct Quad { int64_t value; };
struct Time { int64_t seconds, microseconds; };
struct Bytes32 { uint8_t value[32]; };
struct ClockRate { int32_t ticks_per_second, tick_microseconds, adjust, statistics, profile; };
using Value = std::variant<Text, Int, Quad, Time, Bytes32, ClockRate>;

// Values that programs have written, for all of them to read. A variable that is not in the list
// below comes into being by being written.
struct Kept {
  char name[96];
  bool set;
  uint32_t size;
  uint8_t value[256];
};
constexpr int kMostKept = 256;
struct Store {
  idroid::shm::Lock lock;
  char boot_session[37];
  int count;
  Kept kept[kMostKept];
};
Store* g_kept;

Value cpus() { return Int{static_cast<int32_t>(commpage::cpu_count())}; }
Value one() { return Int{1}; }
Value zero() { return Int{0}; }
Value zero_quad() { return Quad{0}; }
Value short_memory() { return Int{static_cast<int32_t>(std::min<uint64_t>(commpage::memory_size(), INT32_MAX))}; }

Value free_memory_percent() { return Int{proc::memory_pressure().level}; }

int64_t microseconds_now() {
  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  return static_cast<int64_t>(
      ((static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime) - 116444736000000000ull) / 10);
}
Value boot_time() {
  const int64_t us = microseconds_now() - static_cast<int64_t>(GetTickCount64()) * 1000;
  return Time{us / 1000000, 0};
}

struct Entry {
  const char* name;
  int id[2];  // the number of a classic variable; {0, 0}: none, one is made up from the index
  Value (*get)();
};

const Entry kEntries[] = {
    {"kern.ostype", {1, 1}, []() -> Value { return Text{"Darwin"}; }},
    {"kern.osrelease", {1, 2}, []() -> Value { return Text{"27.2.0"}; }},
    {"kern.maxvnodes", {1, 5}, []() -> Value { return Int{150000}; }},
    {"kern.osrevision", {1, 3}, []() -> Value { return Int{199506}; }},
    {"kern.version", {1, 4}, []() -> Value {
       return Text{device::mac() ? "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; "
                                   "root:xnu-13432.42.3~28/RELEASE_ARM64_T8103"
                                 : "Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; "
                                   "root:xnu-13432.42.3~28/RELEASE_ARM64_T8110"};
     }},
    {"kern.maxproc", {1, 6}, []() -> Value { return Int{2000}; }},
    {"kern.maxfiles", {1, 7}, []() -> Value { return Int{150000}; }},
    {"kern.argmax", {1, 8}, []() -> Value { return Int{1048576}; }},
    {"kern.securelevel", {1, 9}, zero},
    {"kern.hostname", {1, 10}, []() -> Value { return Text{device::get().hostname}; }},
    {"kern.clockrate", {1, 12}, []() -> Value { return ClockRate{100, 10000, 0, 100, 100}; }},
    {"kern.boottime", {1, 21}, boot_time},
    {"kern.uuid", {0, 0}, []() -> Value { return Text{"2E2AB47B-9C29-3D5B-9F11-2F6E6C2C1A27"}; }},
    {"kern.darkboot", {0, 0}, zero},
    {"kern.safeboot", {0, 0}, zero},
    {"kern.roots_installed", {0, 0}, zero},
    {"kern.prng.scheduled_reseed_count", {0, 0}, zero_quad},
    {"vm.pagesize", {0, 0}, []() -> Value { return Int{16384}; }},
    {"vm.task_no_footprint_for_debug", {0, 0}, zero},
    {"security.mac.sandbox.audio_active", {0, 0}, zero},
    {"kern.maxfilesperproc", {1, 29}, []() -> Value { return Int{10240}; }},
    {"kern.usrstack64", {1, 59}, []() -> Value { return Quad{0x170000000}; }},
    {"kern.osversion", {1, 65}, []() -> Value { return Text{device::get().os_build}; }},
    {"kern.osproductversion", {0, 0}, []() -> Value { return Text{device::get().os_version}; }},
    {"kern.osproductversioncompat", {0, 0}, []() -> Value { return Text{device::get().os_version}; }},
    {"kern.osreleasetype", {0, 0}, []() -> Value { return Text{"User"}; }},
    {"kern.secure_kernel", {0, 0}, one},
    // There is no Bluetooth controller: bluetoothd stays up without one only in a virtual machine.
    // It would exit again and again otherwise, and Settings wait for it.
    {"kern.hv_vmm_present", {0, 0}, []() -> Value { return Int{proc::path_of_pid(proc::self_pid()) == "/usr/sbin/bluetoothd"}; }},
    {"kern.willshutdown", {0, 0}, zero},
    {"kern.development", {0, 0}, zero},
    {"kern.wq_max_threads", {0, 0}, []() -> Value { return Int{512}; }},
    {"kern.osvariant_status", {0, 0}, zero_quad},
    {"kern.dyld_system_flags", {0, 0}, zero_quad},
    {"kern.dyld_flags", {0, 0}, zero_quad},
    {"kern.bootargs", {0, 0}, []() -> Value { return Text{""}; }},
    {"kern.osbuildconfig", {0, 0}, []() -> Value { return Text{"user"}; }},
    {"kern.initproc_spawned", {0, 0}, one},
    {"kern.minimalboot", {0, 0}, zero},
    {"kern.exclaves_status", {0, 0}, []() -> Value { return Int{0xFF}; }},  // not supported
    {"hw.osenvironment", {0, 0}, []() -> Value { return Text{""}; }},
    {"hw.target", {0, 0}, []() -> Value { return Text{device::get().board}; }},
    {"hw.features.allows_security_research", {0, 0}, zero},
    {"security.mac.lockdown_mode_state", {0, 0}, zero},
    {"hw.machine", {6, 1}, []() -> Value { return Text{device::mac() ? "arm64" : device::get().machine}; }},
    {"hw.model", {6, 2}, []() -> Value { return Text{device::mac() ? device::get().machine : device::get().board}; }},
    {"hw.product", {0, 0}, []() -> Value { return Text{device::get().machine}; }},
    {"hw.targettype", {0, 0}, []() -> Value { return Text{device::get().target_type}; }},
    {"hw.ncpu", {6, 3}, cpus},
    {"hw.byteorder", {6, 4}, []() -> Value { return Int{1234}; }},
    {"hw.physmem", {6, 5}, short_memory},
    {"hw.usermem", {6, 6}, short_memory},
    {"hw.pagesize", {6, 7}, []() -> Value { return Quad{16384}; }},
    {"hw.pagesize32", {0, 0}, []() -> Value { return Quad{16384}; }},
    {"hw.memsize", {6, 24}, []() -> Value { return Quad{static_cast<int64_t>(commpage::memory_size())}; }},
    {"hw.availcpu", {6, 25}, cpus},
    {"hw.activecpu", {0, 0}, cpus},
    {"hw.physicalcpu", {0, 0}, cpus},
    {"hw.physicalcpu_max", {0, 0}, cpus},
    {"hw.logicalcpu", {0, 0}, cpus},
    {"hw.logicalcpu_max", {0, 0}, cpus},
    {"hw.nperflevels", {0, 0}, one},
    {"hw.cputype", {0, 0}, []() -> Value { return Int{0x0100000C}; }},
    {"hw.cpusubtype", {0, 0}, []() -> Value { return Int{2}; }},
    {"hw.cpu64bit_capable", {0, 0}, one},
    {"hw.cpufamily", {0, 0}, []() -> Value { return Int{static_cast<int32_t>(device::mac() ? commpage::kCpuFamilyOfMac : commpage::kCpuFamily)}; }},
    {"hw.cpusubfamily", {0, 0}, []() -> Value { return Int{2}; }},
    {"hw.cachelinesize", {0, 0}, []() -> Value { return Quad{128}; }},
    {"hw.l1icachesize", {0, 0}, []() -> Value { return Quad{131072}; }},
    {"hw.l1dcachesize", {0, 0}, []() -> Value { return Quad{65536}; }},
    {"hw.l2cachesize", {0, 0}, []() -> Value { return Quad{4194304}; }},
    {"hw.tbfrequency", {0, 0}, []() -> Value { return Quad{commpage::kFrequency}; }},
    {"hw.optional.arm64", {0, 0}, one},
    {"hw.optional.neon", {0, 0}, one},
    {"hw.optional.floatingpoint", {0, 0}, one},
    {"hw.optional.armv8_crc32", {0, 0}, one},
    {"hw.optional.armv8_1_atomics", {0, 0}, one},
    {"hw.optional.arm.FEAT_LSE", {0, 0}, one},
    {"vm.memory_pressure", {0, 0}, []() -> Value { return Int{proc::memory_pressure().level < 25}; }},
    {"kern.memorystatus_vm_pressure_level", {0, 0}, []() -> Value {
       const int level = proc::memory_pressure().level;
       return Int{level >= 25 ? 1 : level >= 12 ? 2 : 4};
     }},
    {"vm.shared_region_pager_reclaimed", {0, 0}, zero},
    {"vm.malloc_ranges", {0, 0}, []() -> Value { return Text{"0x400000000:0x500000000 0x780000000:0xfc0000000"}; }},
    {"vm.ecc.enabled", {0, 0}, zero},
    {"vm.page_free_count", {0, 0}, []() -> Value { return Int{100000}; }},
    {"vm.vm_page_free_target", {0, 0}, []() -> Value { return Int{4000}; }},
    {"vm.swapusage", {2, 5}, []() -> Value { return Bytes32{}; }},
    {"machdep.wake_abstime", {0, 0}, zero_quad},
    {"machdep.wake_conttime", {0, 0}, zero_quad},
    {"kern.ipc.maxsockbuf", {0, 0}, []() -> Value { return Int{8 << 20}; }},
    {"kern.hostid", {1, 11}, zero},
    {"kern.maxprocperuid", {1, 30}, []() -> Value { return Int{1000}; }},
    {"kern.waketime", {0, 0}, []() -> Value { return Time{0, 0}; }},
    {"kern.num_tasks", {0, 0}, []() -> Value { return Int{4096}; }},
    {"kern.num_threads", {0, 0}, []() -> Value { return Int{20480}; }},
    {"kern.bootsessionuuid", {0, 0}, []() -> Value { return Text{g_kept->boot_session}; }},
    {"kern.monotonicclock", {0, 0}, one},
    {"kern.monotonicclock_rate_usecs", {0, 0}, one},
    {"kern.monotonicclock_usecs", {0, 0}, []() -> Value {
       return Quad{microseconds_now()};  // the clock on the board
     }},
    {"kern.tcsm_available", {0, 0}, zero},
    {"kern.exclaves_relaxed_requirements", {0, 0}, one},
    {"kern.bootobjectspath", {0, 0}, []() -> Value { return Text{""}; }},
    {"kern.memorystatus_level", {0, 0}, free_memory_percent},
    {"kern.prng.user_reseed_count", {0, 0}, zero_quad},
    {"hw.ephemeral_storage", {0, 0}, zero},
    {"hw.jetsam_properties_product_type", {0, 0}, []() -> Value { return Text{device::get().target_type}; }},
    {"hw.perflevel0.name", {0, 0}, []() -> Value { return Text{"Performance"}; }},
    {"hw.perflevel0.physicalcpu", {0, 0}, cpus},
    {"hw.perflevel0.physicalcpu_max", {0, 0}, cpus},
    {"hw.perflevel0.logicalcpu", {0, 0}, cpus},
    {"hw.perflevel0.logicalcpu_max", {0, 0}, cpus},
    {"hw.perflevel0.cpusperl2", {0, 0}, cpus},
    {"hw.perflevel0.l1icachesize", {0, 0}, []() -> Value { return Int{131072}; }},
    {"hw.perflevel0.l1dcachesize", {0, 0}, []() -> Value { return Int{65536}; }},
    {"hw.perflevel0.l2cachesize", {0, 0}, []() -> Value { return Int{4194304}; }},
    {"security.mac.lockdown_mode_state_public", {0, 0}, zero},
    {"security.mac.amfi.developer_mode_status", {0, 0}, one},
    {"security.mac.sandbox.sentinel", {0, 0}, []() -> Value { return Text{".sb-00000000"}; }},
    {"machdep.cpu.brand_string", {0, 0}, []() -> Value { return Text{device::mac() ? "Apple M1" : "Apple Silicon"}; }},
};
constexpr int kEntryCount = sizeof kEntries / sizeof *kEntries;
constexpr int kMadeUp = 0x1000;  // number of the first variable without a classic one

constexpr int kKept = 0x2000;  // of the first one in the store

// Gives `size` bytes to a caller that says at `old_size` how much room it has at `old`.
Result give(const void* from, uint64_t size, uint64_t old, uint64_t old_size, bool partly) {
  if (!old_size) return {};
  uint64_t room;
  if (!space::copy_in(&room, old_size, sizeof room)) return {kEfault};
  if (old && room < size) {
    if (!partly) return {kEnomem};
    return {space::copy_out(old, from, room) && space::copy_out(old_size, &room, sizeof room) ? kEnomem : kEfault};
  }
  if (old && !space::copy_out(old, from, size)) return {kEfault};
  return {space::copy_out(old_size, &size, sizeof size) ? 0 : kEfault};
}

// With the store's lock held.
Kept* find_kept(const std::string& name) {
  for (int i = 0; i < g_kept->count; ++i)
    if (name == g_kept->kept[i].name) return &g_kept->kept[i];
  return nullptr;
}
Kept* make_kept(const std::string& name) {
  if (Kept* k = find_kept(name)) return k;
  if (g_kept->count == kMostKept || name.size() >= sizeof Kept::name) return nullptr;
  Kept* const k = &g_kept->kept[g_kept->count++];
  memcpy(k->name, name.c_str(), name.size() + 1);
  return k;
}

Result write_value(const std::string& name, uint64_t from, uint64_t size) {
  Kept value{};
  if (proc::cred().euid) return {kEperm};
  if (size > sizeof value.value) return {kEinval};
  if (!space::copy_in(value.value, from, size)) return {kEfault};
  idroid::shm::Hold hold(g_kept->lock);
  Kept* const k = make_kept(name);
  if (!k) return {kEnomem};
  memcpy(k->value, value.value, sizeof k->value);
  k->size = static_cast<uint32_t>(size);
  k->set = true;
  return {};
}

const Entry* find(const std::string& name) {
  for (const Entry& e : kEntries)
    if (name == e.name) return &e;
  return nullptr;
}

Result read_value(const std::string& name, const Entry* entry, uint64_t old, uint64_t old_size) {
  Kept kept{};
  {
    idroid::shm::Hold hold(g_kept->lock);
    if (const Kept* k = find_kept(name)) kept = *k;
  }
  if (kept.set) return give(kept.value, kept.size, old, old_size, true);
  if (!entry) return {kEnoent};
  const Value value = entry->get();
  if (const auto* text = std::get_if<Text>(&value)) return give(text->value, strlen(text->value) + 1, old, old_size, true);
  uint64_t room = 0;
  if (const auto* quad = std::get_if<Quad>(&value);
      quad && old && old_size && space::copy_in(&room, old_size, sizeof room) && room == 4 &&
      quad->value == static_cast<int32_t>(quad->value)) {
    const auto narrow = static_cast<int32_t>(quad->value);  // a number that fits may be read into an int
    return give(&narrow, sizeof narrow, old, old_size, false);
  }
  return std::visit([&](const auto& v) { return give(&v, sizeof v, old, old_size, false); }, value);
}

Result access(const std::string& name, const Entry* entry, const uint64_t* a) {
  if (const Result r = a[2] || a[3] ? read_value(name, entry, a[2], a[3]) : Result{}; r.error && !a[4]) return r;
  return a[4] ? write_value(name, a[4], a[5]) : Result{};
}

bool read_name(uint64_t address, uint64_t size, std::string* out) {
  if (size > 256) return false;
  out->resize(size);
  if (!space::copy_in(out->data(), address, size)) return false;
  out->resize(strnlen(out->data(), size));
  return true;
}

// ---- processes ----

// struct kinfo_proc
constexpr size_t kProcessSize = 648;
void fill_process(const proc::Info& info, uint8_t (&b)[kProcessSize]) {
  const auto put = [&](size_t at, auto value) { memcpy(b + at, &value, sizeof value); };
  memset(b, 0, sizeof b);
  put(0, info.started / 1000000);
  put(8, static_cast<int32_t>(info.started % 1000000));
  constexpr uint32_t kLp64 = 4;
  constexpr uint8_t kRuns = 2, kZombie = 5;
  put(32, kLp64);
  put(36, info.ended ? kZombie : kRuns);
  put(40, info.pid);
  memcpy(b + 243, info.name, sizeof info.name);
  put(392, info.cred.ruid);
  put(396, info.cred.svuid);
  put(400, info.cred.rgid);
  put(404, info.cred.svgid);
  put(420, info.cred.euid);
  put(424, uint16_t{1});
  put(428, info.cred.egid);
  put(560, info.parent);
  put(564, info.group);
  uint32_t terminal = ~0u;  // NODEV
  int32_t front = 0;
  if (tty::controlling(info.session, &terminal, &front)) put(32, kLp64 | 2u);  // P_CONTROLT
  put(572, terminal);
  put(576, front);
}

// {1, 14, selection, argument}
Result processes(const int* id, uint64_t count, const uint64_t* a) {
  enum { kAll = 0, kPid = 1, kGroup = 2, kUser = 5, kRealUser = 6 };
  if (count < 3) return {kEinval};
  const int argument = count > 3 ? id[3] : 0;
  std::vector<uint8_t> out;
  for (const proc::Info& info : proc::all()) {
    const bool wanted = id[2] == kAll || (id[2] == kPid && info.pid == argument) ||
                        (id[2] == kGroup && info.group == argument) ||
                        (id[2] == kUser && info.cred.euid == static_cast<uint32_t>(argument)) ||
                        (id[2] == kRealUser && info.cred.ruid == static_cast<uint32_t>(argument));
    if (!wanted) continue;
    if (proc::cred().euid && info.pid != proc::self_pid() && id[2] != kPid) continue;  // an app sees itself alone
    uint8_t one[kProcessSize];
    fill_process(info, one);
    out.insert(out.end(), one, one + sizeof one);
  }
  if (!a[3]) return {a[2] ? kEfault : 0};
  if (!a[2] && id[2] != kPid) {  // with room for some that start meanwhile
    const uint64_t size = out.size() + 5 * kProcessSize;
    return {space::copy_out(a[3], &size, sizeof size) ? 0 : kEfault};
  }
  const Result r = give(out.data(), out.size(), a[2], a[3], false);
  if (r.error != kEnomem) return r;
  const uint64_t none = 0;
  return {space::copy_out(a[3], &none, sizeof none) ? kEnomem : kEfault};
}

// KERN_PROCARGS2: the number of arguments, the path padded to 8 bytes, the arguments.
Result arguments(int32_t pid, const uint64_t* a) {
  proc::Info info;
  std::string list;
  int32_t count = 0;
  if (a[4]) return {kEperm};
  if (!proc::info_of(pid, &info) || info.ended || !proc::arguments_of(pid, &count, &list)) return {kEinval};
  if (proc::cred().euid && proc::cred().euid != info.cred.euid) return {kEinval};
  std::string out(reinterpret_cast<const char*>(&count), sizeof count);
  std::string path = proc::path_of_pid(pid);
  path.resize((path.size() + 1 + 7) & ~size_t{7});
  out += path + list;
  out += '\0';
  uint64_t room = out.size();
  if (a[2] && a[3] && !space::copy_in(&room, a[3], sizeof room)) return {kEfault};
  return give(out.data(), std::min<uint64_t>(room, out.size()), a[2], a[3], false);
}

}  // namespace

void init() {
  if (!idroid::shm::root(g_kept)) return;
  uint32_t r[4];
  for (uint32_t& word : r) rand_s(&word);
  snprintf(g_kept->boot_session, sizeof g_kept->boot_session, "%08X-%04X-4%03X-%04X-%04X%08X", r[0], r[1] >> 16,
           r[1] & 0xFFF, (r[2] >> 16 & 0x3FFF) | 0x8000, r[2] & 0xFFFF, r[3]);
}

std::string boot_session() { return g_kept->boot_session; }

Result by_number(const uint64_t* a) {
  const uint64_t count = static_cast<uint32_t>(a[1]);
  int id[12];
  if (count < 1 || count > 12) return {kEinval};
  if (!space::copy_in(id, a[0], count * sizeof *id)) return {kEfault};
  if (count == 2 && id[0] == 0 && id[1] == 3) {
    // sysctl.name2oid: the name comes as the new value.
    std::string name;
    if (!read_name(a[4], a[5], &name)) return {kEfault};
    const Entry* e = find(name);
    if (e && e->id[0]) return give(e->id, sizeof e->id, a[2], a[3], false);
    int made_up = kMadeUp + static_cast<int>(e - kEntries);
    if (!e) {
      idroid::shm::Hold hold(g_kept->lock);
      const Kept* const k = make_kept(name);
      if (!k) return {kEnoent};
      if (!k->set) logf("ikernel: missing sysctl %s", name.c_str());
      made_up = kKept + static_cast<int>(k - g_kept->kept);
    }
    return give(&made_up, sizeof made_up, a[2], a[3], false);
  }
  if (count == 1 && id[0] >= kMadeUp && id[0] < kMadeUp + kEntryCount) {
    const Entry& e = kEntries[id[0] - kMadeUp];
    return access(e.name, &e, a);
  }
  if (count == 1 && id[0] >= kKept && id[0] < kKept + g_kept->count)
    return access(g_kept->kept[id[0] - kKept].name, nullptr, a);
  if (count == 2)
    for (const Entry& e : kEntries)
      if (e.id[0] == id[0] && e.id[1] == id[1]) return access(e.name, &e, a);
  constexpr int kKern = 1, kProc = 14, kArguments = 49;
  if (count == 3 && id[0] == kKern && id[1] == kArguments) return arguments(id[2], a);
  if (count >= 2 && id[0] == kKern && id[1] == kProc) return processes(id, count, a);
  constexpr int kNet = 4;
  if (std::vector<uint8_t> out; id[0] == kNet && interfaces::query(id, count, &out)) return give(out.data(), out.size(), a[2], a[3], false);
  logf("ikernel: missing sysctl %d.%d (%llu numbers)", id[0], count > 1 ? id[1] : 0,
       static_cast<unsigned long long>(count));
  return {kEnoent};
}

Result by_name(const uint64_t* a) {
  std::string name;
  if (a[1] > 256) return {kEnametoolong};
  if (!read_name(a[0], a[1], &name)) return {kEfault};
  const Entry* const e = find(name);
  const Result r = access(name, e, a);
  if (r.error == kEnoent) logf("ikernel: missing sysctl %s", name.c_str());
  return r;
}

}  // namespace idw::ikernel::sysctl
