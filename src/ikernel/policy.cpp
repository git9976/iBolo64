// SPDX-License-Identifier: GPL-3.0-or-later
//
// The calls follow iDroid's kernel/bsd.cpp and sandbox.cpp (GPL-3.0-or-later). Sandboxes are
// kept account of; no access is refused because of them yet.

#define _CRT_RAND_S
#include "ikernel/policy.h"

#include <stdlib.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

#include "base/log.h"
#include "ikernel/code_signature.h"
#include "ikernel/file_info.h"
#include "ikernel/path.h"
#include "kernel/sandbox.h"
#include "vm/guest_space.h"
#include "xnu/identity.h"
#include "xnu/proc.h"
#include "xnu/shm.h"

namespace idw::ikernel::policy {
namespace {

namespace proc = idroid::proc;
namespace sandbox = idroid::sandbox;
namespace space = guest_space;
using files::Result;

constexpr int kEperm = 1, kEnoent = 2, kEsrch = 3, kEnomem = 12, kEfault = 14, kEinval = 22, kErange = 34, kEnotsup = 45,
              kEnametoolong = 63, kEnosys = 78, kEnoattr = 93;
constexpr char kContainerClass[] = "com.apple.sandbox.container";

uint32_t* g_key;  // of the tokens: sandbox::kKeyLen bytes
SRWLOCK g_lock = SRWLOCK_INIT;
sandbox::ExtensionTable g_extensions;  // that this process has consumed

struct Guard {
  Guard() { AcquireSRWLockExclusive(&g_lock); }
  ~Guard() { ReleaseSRWLockExclusive(&g_lock); }
};

const uint8_t* key() { return reinterpret_cast<const uint8_t*>(g_key); }

int text(uint64_t address, size_t limit, std::string* out) {
  out->clear();
  for (char c; out->size() < limit; out->push_back(c)) {
    if (!space::copy_in(&c, address + out->size(), 1)) return kEfault;
    if (!c) return 0;
  }
  return kEnametoolong;
}
template <typename T>
bool give(uint64_t to, const T& value) { return space::copy_out(to, &value, sizeof value); }

bool may_manage_containers() {
  const std::string program = proc::path_of_pid(proc::self_pid()), own = proc::container_of_pid(proc::self_pid());
  const bool entitled = !code_signature::entitlement(program, "com.apple.private.security.container-manager").empty() ||
                        !code_signature::entitlement(program, "com.apple.private.sandbox.container-manager").empty();
  return sandbox::may_manage_containers(proc::cred().euid, entitled, entitled, own.c_str(), program.c_str());
}

// {class, type, subject, flags, buffer, pid, pid version}
int issue_extension(const uint64_t* a) {
  std::string name = "com.apple.app-sandbox.read-write", subject;
  if (a[0])
    if (const int error = text(a[0], sandbox::kMaxClassLen - 1, &name)) return error;
  if (a[2])
    if (const int error = text(a[2], sandbox::kMaxSubjectLen - 1, &subject)) return error;
  if (name.empty() || name.find(';') != std::string::npos) return kEinval;
  const auto type = static_cast<uint32_t>(a[1]);
  sandbox::TokenFields f;
  f.target_pid = static_cast<int32_t>(a[5]);
  f.type = type;
  f.flags = a[3];
  if (name == kContainerClass) {
    if (!may_manage_containers()) return kEperm;
  } else if (sandbox::classify_extension(name.c_str(), type, subject.c_str()) != sandbox::Access::kNone) {
    path::Resolved r;
    if (!path::resolve(subject, true, &r)) subject = r.guest;
    if (subject.size() >= sizeof f.subject) return kEinval;
  }
  memcpy(f.ext_class, name.c_str(), name.size() + 1);
  memcpy(f.subject, subject.c_str(), subject.size() + 1);
  char token[sandbox::kMaxTokenLen];
  if (!sandbox::issue_token(key(), f, token, sizeof token)) return kEinval;
  if (!space::copy_out(a[4], token, strlen(token) + 1)) return kEfault;
  if (name == kContainerClass) proc::offer_container(f.target_pid, subject);
  return 0;
}

// {token, size, handle}
int consume_extension(const uint64_t* a) {
  char token[sandbox::kMaxTokenLen];
  if (!a[0] || !a[1] || a[1] > sizeof token) return kEinval;
  if (!space::copy_in(token, a[0], a[1])) return kEfault;
  sandbox::TokenFields f;
  if (!sandbox::verify_token(key(), token, a[1], proc::self_pid(), &f)) return kEinval;
  const bool container = !strcmp(f.ext_class, kContainerClass);
  const sandbox::Access access =
      container ? sandbox::Access::kNone : sandbox::classify_extension(f.ext_class, f.type, f.subject);
  int64_t handle;
  {
    Guard guard;
    handle = g_extensions.add(access, f.subject);
  }
  if (handle < 0) return kEnomem;
  if (a[2] && !give(a[2], handle)) {
    Guard guard;
    g_extensions.release(handle);
    return kEfault;
  }
  if (container && !proc::accept_container(f.subject)) {
    Guard guard;
    g_extensions.grant(handle, sandbox::Access::kReadWrite, f.subject);
  }
  return 0;
}

// LaunchServices keeps its store from the sandboxed that have a container. In lsd it asks for each
// client, in the clients once for themselves. A daemon's container is not to count: without the
// store pkd finds no extensions by name.
bool hides_container(int32_t pid, const std::string& container) {
  if (container.find("/Containers/Data/InternalDaemon/") == std::string::npos) return false;
  return !pid || pid == proc::self_pid() || proc::path_of_pid(proc::self_pid()) == "/usr/libexec/lsd";
}

// Whether SIP keeps a sandbox_check's caller from doing this: to write one of its files. macOS takes
// a file that nobody may write for one of Apple's (rootless_check_trusted), launchd the jobs of the
// system among them. `arguments`: {result, pid, operation, filter, path or descriptor}.
bool denied_by_sip(uint64_t arguments) {
  uint64_t a[5] = {};
  std::string operation, name;
  path::Resolved file;
  constexpr uint32_t kFilterPath = 1, kFilterDescriptor = 0xF0;
  if (idroid::identity::sip_off() || !space::copy_in(a, arguments, sizeof a) || text(a[2], 63, &operation) ||
      operation.compare(0, 10, "file-write"))
    return false;
  if ((a[3] & 0xFF) == kFilterDescriptor) {
    if (!files::path_of(a[4], &name)) return false;
  } else if ((a[3] & 0xFF) != kFilterPath || text(a[4], 1023, &name)) {
    return false;
  }
  return !path::resolve(name, true, &file) && restricted(file.guest);
}

int sandbox_call(uint32_t number, uint64_t arguments) {
  uint64_t a[7] = {};
  constexpr uint32_t kCounts[] = {0, 0, 3, 0, 4, 7, 3, 1};
  const uint32_t count = number < std::size(kCounts) ? kCounts[number] : number == 0x42 ? 3 : number == 0x105 ? 2 : 0;
  if (count && !space::copy_in(a, arguments, count * sizeof *a)) return kEfault;
  switch (number) {
    case 0: case 1: case 0x1E:  // the process enters a sandbox
      proc::set_sandboxed(proc::self_pid());
      return 0;
    case 2: {  // {result, pid, operation, ...}: 0 is allowed; without an operation: is it sandboxed?
      const uint64_t answer = a[2] ? denied_by_sip(arguments) : proc::sandboxed(static_cast<int32_t>(a[1]));
      return give(a[0], answer) ? 0 : kEfault;
    }
    case 4: {  // {pid, pid version, buffer, size}: the container's path
      const int32_t pid = static_cast<int32_t>(a[0]);
      const std::string container = proc::container_of_pid(pid);
      if (container.empty() || hides_container(pid, container)) return kEnotsup;
      if (a[3] <= container.size()) return kEnomem;
      return space::copy_out(a[2], container.c_str(), container.size() + 1) ? 0 : kEfault;
    }
    case 5: return issue_extension(a);
    case 6: return consume_extension(a);
    case 7: {
      Guard guard;
      return g_extensions.release(static_cast<int64_t>(a[0])) ? 0 : kEnoent;
    }
    case 0x42: {  // {pid, pid version, path}
      std::string container;
      if (!may_manage_containers()) return kEperm;
      if (!a[2]) return kEinval;
      if (const int error = text(a[2], 511, &container)) return error;
      return proc::set_container(static_cast<int32_t>(a[0]), container) ? 0 : kEsrch;
    }
    case 0x105: {  // {descriptor, storage class}: what a data vault is for
      std::string storage_class;
      if (!a[1]) return kEinval;
      if (const int error = text(a[1], 1023, &storage_class)) return error;
      return files::set_attribute(a[0], "com.apple.rootless", storage_class);
    }
    default: return 0;
  }
}

// Who answers for a process: itself.
int responsibility_call(uint32_t number, uint64_t arguments) {
  uint64_t a[10] = {};
  if (number == 87 || number == 181) return 0;
  if (number != 180 && number != 182) return kEnoattr;  // no quarantine attribute
  if (!space::copy_in(a, arguments, (number == 180 ? 3 : 10) * sizeof *a)) return kEfault;
  proc::Info info;
  if (!a[0] || a[0] > INT32_MAX || !proc::info_of(static_cast<int32_t>(a[0]), &info)) return kEsrch;
  if (number == 180) return (!a[1] || give(a[1], a[0])) && (!a[2] || give(a[2], a[0])) ? 0 : kEfault;
  if (a[2]) {
    const int32_t token[8] = {static_cast<int32_t>(info.cred.ruid), static_cast<int32_t>(info.cred.euid),
                              static_cast<int32_t>(info.cred.egid), static_cast<int32_t>(info.cred.ruid),
                              static_cast<int32_t>(info.cred.rgid), info.pid, proc::asid(), 1};
    if (!give(a[2], token)) return kEfault;
  }
  if (a[3] && a[4]) {
    const std::string program = proc::path_of_pid(info.pid);
    uint64_t room;
    const uint64_t size = program.size() + 1;
    if (!space::copy_in(&room, a[3], sizeof room)) return kEfault;
    if (room < size) return kErange;
    if (!space::copy_out(a[4], program.c_str(), size) || !give(a[3], size)) return kEfault;
  }
  const uint64_t none = 0;
  return (!a[6] || give(a[6], none)) && (!a[8] || give(a[8], none)) ? 0 : kEfault;
}

int file_integrity_call(uint32_t number, uint64_t arguments) {
  uint64_t a[7];
  if (number == 90) {  // amfi_check_dyld_policy_self: every environment variable and path is allowed
    const uint64_t allowed = 0x3FF;
    if (!space::copy_in(a, arguments, 2 * sizeof *a)) return kEfault;
    return !a[1] || give(a[1], allowed) ? 0 : kEfault;
  }
  if (number == 102) {  // whether a process satisfies launch constraints: it does
    const uint32_t match = 0;
    if (!space::copy_in(a, arguments, sizeof a)) return kEfault;
    return give(a[6], match) ? 0 : kEfault;
  }
  return kEnosys;
}

}  // namespace

void init() {
  if (!idroid::shm::root(g_key, sandbox::kKeyLen / 4)) return;
  for (size_t i = 0; i < sandbox::kKeyLen / 4; ++i) rand_s(&g_key[i]);
}

Result call(const uint64_t* a) {
  std::string policy;
  if (const int error = text(a[0], 32, &policy)) return {error};
  const auto number = static_cast<uint32_t>(a[1]);
  int error = kEnosys;
  if (policy == "Sandbox") error = sandbox_call(number, a[2]);
  else if (policy == "Quarantine") error = responsibility_call(number, a[2]);
  else if (policy == "AMFI") error = file_integrity_call(number, a[2]);
  else if (policy == "EndpointSecurity") return {kEnosys};  // no such clients
  static std::atomic<uint32_t> last;  // some are asked for every file
  if (error == kEnosys && last.exchange(number + 1) != number + 1) logf("ikernel: missing policy call %s %u", policy.c_str(), number);
  return {error};
}

}  // namespace idw::ikernel::policy
