// SPDX-License-Identifier: GPL-3.0-or-later
//
// Calls, flavors and layouts follow iDroid's kernel/bsd_proc.cpp (GPL-3.0-or-later).

#include "ikernel/process_info.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "base/log.h"
#include "ikernel/commpage.h"
#include "ikernel/file_info.h"
#include "ikernel/channels.h"
#include "ikernel/file_table.h"
#include "ikernel/path.h"
#include "vm/guest_space.h"
#include "xnu/proc.h"

namespace idw::ikernel {
namespace {

namespace space = guest_space;
namespace proc = idroid::proc;
using files::Result;

constexpr int kEperm = 1, kEsrch = 3, kEbadf = 9, kEnomem = 12, kEfault = 14, kEinval = 22, kEnotsup = 45;
constexpr size_t kBsdInfo = 136, kTaskInfo = 96, kVnodeInfo = 152, kVnodePath = kVnodeInfo + 1024, kFileInfo = 24;

template <typename T>
void put(uint8_t* to, const T& value) { memcpy(to, &value, sizeof value); }

// The answer whole, or ENOMEM.
Result give(uint64_t buffer, uint64_t size, const void* from, size_t length) {
  if (static_cast<int32_t>(size) < static_cast<int32_t>(length)) return {kEnomem};
  return space::copy_out(buffer, from, length) ? Result{0, length} : Result{kEfault};
}
// As many whole items as fit; the size of all without a buffer.
Result give_list(uint64_t buffer, uint64_t size, const void* from, size_t length, size_t item) {
  if (!buffer) return {0, length};
  const size_t n = std::min<size_t>(length, static_cast<uint32_t>(size) / item * item);
  return !n || space::copy_out(buffer, from, n) ? Result{0, n} : Result{kEfault};
}

struct Target {
  int32_t pid, parent;
  std::string path, name;
  proc::Cred cred;
};
bool find(int32_t pid, Target* out) {
  out->pid = pid ? pid : proc::self_pid();
  if (!proc::parent_of_pid(out->pid, &out->parent) || !proc::cred_of_pid(out->pid, &out->cred)) return false;
  out->path = proc::path_of_pid(out->pid);
  out->name = out->path.substr(out->path.rfind('/') + 1);
  return true;
}

// What LC_UUID of a program says; zero when there is none. iOS tells by it which program a message is of.
std::array<uint8_t, 16> uuid_of(const std::string& program) {
  constexpr uint32_t kMagic = 0xFEEDFACF, kUuid = 0x1B;
  constexpr size_t kHeader = 32, kCountAt = 16;
  std::array<uint8_t, 16> uuid{};
  path::Resolved file;
  if (path::resolve(program, true, &file)) return uuid;
  const HANDLE handle = CreateFileW(file.host.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return uuid;
  std::vector<uint8_t> head(32 * 1024);
  DWORD size = 0;
  ReadFile(handle, head.data(), static_cast<DWORD>(head.size()), &size, nullptr);
  CloseHandle(handle);
  const auto word = [&](size_t at) {
    uint32_t value;
    memcpy(&value, &head[at], sizeof value);
    return value;
  };
  if (word(0) != kMagic) return uuid;
  size_t at = kHeader;
  for (uint32_t left = word(kCountAt); left && at + 8 + uuid.size() <= size; --left) {
    if (word(at) == kUuid) {
      memcpy(uuid.data(), &head[at + 8], uuid.size());
      break;
    }
    at += word(at + 4);
  }
  return uuid;
}

void copy_name(uint8_t* to, const std::string& name, size_t room) { memcpy(to, name.data(), std::min(name.size(), room - 1)); }

void bsd_info(const Target& t, uint8_t* b) {
  const uint32_t words[11] = {0x10 /* 64 bits */, 2 /* running */, 0, static_cast<uint32_t>(t.pid),
                              static_cast<uint32_t>(t.parent), t.cred.euid, t.cred.egid, t.cred.ruid, t.cred.rgid,
                              t.cred.svuid, t.cred.svgid};
  memcpy(b, words, sizeof words);
  copy_name(b + 48, t.name, 16);
  copy_name(b + 64, t.name, 32);
  put(b + 100, proc::group_of_pid(t.pid));
  const int64_t started = proc::start_time_of_pid(t.pid);
  put(b + 120, started / 1000000);
  put(b + 128, started % 1000000);
}

void task_info(const Target& t, uint8_t* b) {
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, proc::host_pid_of(t.pid));
  if (!process) return;
  PROCESS_MEMORY_COUNTERS memory{};
  memory.cb = sizeof memory;
  GetProcessMemoryInfo(process, &memory, sizeof memory);
  FILETIME created, ended, kernel{}, user{};
  GetProcessTimes(process, &created, &ended, &kernel, &user);
  CloseHandle(process);
  auto ticks = [](const FILETIME& f) {
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32 | f.dwLowDateTime) * commpage::kFrequency / 10000000;
  };
  put(b, uint64_t{1} << 32);
  uint64_t own = memory.WorkingSetSize, peak;
  proc::own_memory(proc::host_pid_of(t.pid), &own, &peak);
  put(b + 8, own);
  put(b + 16, ticks(user));
  put(b + 24, ticks(kernel));
  put(b + 52, static_cast<int32_t>(memory.PageFaultCount));
}

// struct vinfo_stat, the vnode's type and its file system.
void vnode_info(const FileInfo& i, uint8_t* b) {
  put(b, static_cast<uint32_t>(i.device));
  put(b + 4, i.mode);
  put(b + 6, static_cast<uint16_t>(i.links));
  put(b + 8, i.inode);
  put(b + 16, i.uid);
  put(b + 20, i.gid);
  put(b + 24, i.accessed);
  put(b + 40, i.modified);
  put(b + 56, i.changed);
  put(b + 72, i.born);
  put(b + 88, i.size);
  put(b + 96, (i.allocated + 511) / 512);
  put(b + 104, int32_t{4096});
  put(b + 136, vnode_type(i.mode));
  put(b + 144, i.device);
}
void vnode_path(const std::string& guest, uint8_t* b) {
  path::Resolved r;
  FileInfo info;
  if (!path::resolve(guest, true, &r) && !file_info(r, &info)) vnode_info(info, b);
  copy_name(b + kVnodeInfo, guest, 1024);
}

uint32_t descriptor_type(const files::File& file) {
  constexpr uint32_t kVnode = 1, kSocket = 2, kQueue = 5, kPipe = 6, kNetworkPaths = 9;
  switch (file.kind) {
    case files::Kind::kPipe: return kPipe;
    case files::Kind::kQueue: return kQueue;
    case files::Kind::kNetworkPaths: return kNetworkPaths;
    case files::Kind::kChannel: return channels::info(file.channel).pipe ? kPipe : kSocket;
    default: return kVnode;
  }
}

Result one_process(int32_t pid, uint32_t flavor, uint64_t argument, uint64_t buffer, uint64_t size) {
  Target t;
  if (!find(pid, &t)) return {kEsrch};
  const bool self = t.pid == proc::self_pid();
  uint8_t b[2 * kVnodePath] = {};
  switch (flavor) {
    case 1: {  // PROC_PIDLISTFDS
      if (!self) return {kEperm};  // another process's descriptors are its own memory
      struct Entry {
        int32_t fd;
        uint32_t type;
      };
      std::vector<Entry> entries;
      for (const auto& open : files::open_files()) entries.push_back({open.fd, descriptor_type(*open.file)});
      return give_list(buffer, size, entries.data(), entries.size() * sizeof(Entry), sizeof(Entry));
    }
    case 2:  // PROC_PIDTASKALLINFO
      bsd_info(t, b);
      task_info(t, b + kBsdInfo);
      return give(buffer, size, b, kBsdInfo + kTaskInfo);
    case 3:  // PROC_PIDTBSDINFO
      bsd_info(t, b);
      return give(buffer, size, b, kBsdInfo);
    case 4:  // PROC_PIDTASKINFO
      task_info(t, b);
      return give(buffer, size, b, kTaskInfo);
    case 8: case 22: case 23: case 31: {  // the region at an address, and its file
      space::Extent e;
      // Which file a page came from is not kept, and all but the first ask for one.
      if (!self || flavor != 8 || !space::extent(argument, &e)) return {kEinval};
      const uint32_t words[4] = {e.prot, 7, 1, e.shared};
      memcpy(b, words, sizeof words);
      put(b + 16, e.offset);
      put(b + 60, e.shared ? 4u : 2u);
      put(b + 80, e.start);
      put(b + 88, e.end - e.start);
      return give(buffer, size, b, 96 + kVnodePath);
    }
    case 9:  // PROC_PIDVNODEPATHINFO: current and root directory
      if (!self) return {kEperm};
      vnode_path(path::current_directory(), b);
      vnode_path("/", b + kVnodePath);
      return give(buffer, size, b, 2 * kVnodePath);
    case 11: {  // PROC_PIDPATHINFO: 0, not a length
      const Result r = give(buffer, size, t.path.c_str(), t.path.size() + 1);
      return {r.error};
    }
    case 13: {  // PROC_PIDT_SHORTBSDINFO
      const uint32_t head[4] = {static_cast<uint32_t>(t.pid), static_cast<uint32_t>(t.parent),
                                static_cast<uint32_t>(proc::group_of_pid(t.pid)), 2};
      const uint32_t tail[7] = {0x10, t.cred.euid, t.cred.egid, t.cred.ruid, t.cred.rgid, t.cred.svuid, t.cred.svgid};
      memcpy(b, head, sizeof head);
      copy_name(b + 16, t.name, 16);
      memcpy(b + 32, tail, sizeof tail);
      return give(buffer, size, b, 64);
    }
    case 17: case 18: {  // unique ids, alone or after the BSD information
      uint8_t* const at = flavor == 18 ? b + kBsdInfo : b;
      if (flavor == 18) bsd_info(t, b);
      put(at, uuid_of(t.path));
      put(at + 16, static_cast<uint64_t>(t.pid));
      put(at + 24, static_cast<uint64_t>(t.parent));
      put(at + 32, int32_t{1});
      return give(buffer, size, b, flavor == 18 ? kBsdInfo + 56 : 56);
    }
    case 20: {  // PROC_PIDCOALITIONINFO
      uint64_t ids[5] = {};
      proc::coalition_of_pid(t.pid, ids);
      return give(buffer, size, ids, sizeof ids);
    }
    case 24: case 25: return {kEsrch};  // no exit reason
    case 30: {
      const uint32_t platform = 2;  // iOS
      return give(buffer, size, &platform, sizeof platform);
    }
    default:
      logf("ikernel: missing proc_info of a process, flavor %u", flavor);
      return {kEnotsup};
  }
}

Result one_descriptor(int32_t pid, uint32_t flavor, uint64_t fd, uint64_t buffer, uint64_t size) {
  if (pid && pid != proc::self_pid()) return {proc::host_pid_of(pid) < 0 ? kEsrch : kEperm};
  const files::FileRef file = files::file_of(fd);
  if (!file) return {kEbadf};
  if ((flavor != 1 && flavor != 2) || descriptor_type(*file) != 1) {
    logf("ikernel: missing proc_info of a descriptor, flavor %u", flavor);
    return {kEbadf};
  }
  uint8_t b[kFileInfo + kVnodePath] = {};
  put(b, file->flags.load());
  put(b + 16, 1u);
  std::string guest = file->guest_path;
  if (file->kind != files::Kind::kDevice && file->device != files::Device::kDisk) path::path_of_handle(file->handle, &guest);
  vnode_path(guest, b + kFileInfo);
  return give(buffer, size, b, kFileInfo + (flavor == 1 ? kVnodeInfo : kVnodePath));
}

}  // namespace

// proc_info(call, pid, flavor, argument, buffer, size)
Result process_info(const uint64_t* a) {
  const int32_t pid = static_cast<int32_t>(a[1]);
  const uint32_t flavor = static_cast<uint32_t>(a[2]);
  switch (a[0]) {
    case 1: {  // the processes: all, or those of a group, a session or a user
      std::vector<int32_t> pids;
      for (const int32_t p : proc::pids()) {
        proc::Cred cred;
        const auto value = static_cast<int32_t>(flavor);
        if ((pid == 2 && proc::group_of_pid(p) != value) || (pid == 4 && !(proc::cred_of_pid(p, &cred) && cred.euid == flavor)) ||
            (pid == 5 && !(proc::cred_of_pid(p, &cred) && cred.ruid == flavor)))
          continue;
        int32_t parent;
        if (pid == 6 && (!proc::parent_of_pid(p, &parent) || parent != value)) continue;
        pids.push_back(p);
      }
      if (!a[4]) return {0, (pids.size() + 20) * 4};
      return give_list(a[4], a[5], pids.data(), pids.size() * 4, 4);
    }
    case 2: return one_process(pid, flavor, a[3], a[4], a[5]);
    case 3: return one_descriptor(pid, flavor, a[3], a[4], a[5]);
    case 5: case 0xE: return {};  // names and user data are not kept
    case 7: {                     // PROC_INFO_CALL_TERMINATE
      int signal = 0;
      const int error = proc::terminate(pid, &signal);
      return {error, static_cast<uint64_t>(signal)};
    }
    case 8: {                     // PROC_INFO_CALL_DIRTYCONTROL
      uint32_t answer;
      const int error = proc::dirty_control(pid, flavor, static_cast<uint32_t>(a[3]), &answer);
      return {error, answer};
    }
    case 9: {                             // PROC_INFO_CALL_PIDRUSAGE
      constexpr size_t kSizes[] = {96, 144, 160, 232, 296, 304, 464};
      Target t;
      if (flavor >= sizeof kSizes / sizeof *kSizes) return {kEinval};
      if (!find(pid, &t)) return {kEsrch};
      uint8_t usage[464] = {}, task[kTaskInfo] = {};
      task_info(t, task);
      memcpy(usage + 16, task + 16, 16);  // user and system time
      memcpy(usage + 64, task + 8, 8);    // resident
      memcpy(usage + 72, task + 8, 8);    // footprint
      return space::copy_out(a[4], usage, kSizes[flavor]) ? Result{} : Result{kEfault};
    }
    case 0xF:  // PROC_INFO_CALL_SET_DYLD_IMAGES
      if (pid != proc::self_pid()) return {kEinval};
      proc::set_dyld_info(a[4], static_cast<uint32_t>(a[5]));
      return {};
    default:
      logf("ikernel: missing proc_info call %llu, flavor %u", static_cast<unsigned long long>(a[0]), flavor);
      return {kEnotsup};
  }
}

}  // namespace idw::ikernel
