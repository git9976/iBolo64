// SPDX-License-Identifier: GPL-3.0-or-later
//
// Layouts and rules follow iDroid's kernel/proc.cpp (GPL-3.0-or-later).

#include "ikernel/exec.h"
#include "ikernel/disk_images.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>

#include "base/log.h"
#include "base/world.h"
#include "ikernel/channels.h"
#include "ikernel/code_signature.h"
#include "ikernel/commpage.h"
#include "ikernel/file_info.h"
#include "ikernel/file_table.h"
#include "ikernel/futex.h"
#include "ikernel/loader.h"
#include "ikernel/parcels.h"
#include "ikernel/path.h"
#include "ikernel/process.h"
#include "ikernel/session.h"
#include "ikernel/shared_cache.h"
#include "ikernel/threads.h"
#include "kernel/gen/trap_names.inc"
#include "kernel/iosurface.h"
#include "kernel/ipc.h"
#include "kernel/macho.h"
#include "vm/guest_space.h"
#include "xnu/gpu.h"
#include "xnu/identity.h"
#include "xnu/iokit_host.h"
#include "xnu/proc.h"
#include "xnu/shm.h"
#include "xnu/signals.h"
#include "xnu/threads.h"

namespace idw::ikernel::exec {

enum State : uint32_t { kWaiting, kGo, kCancelled, kRunning, kFailed };
struct Start {
  std::atomic<uint32_t> state;
  std::atomic<uint32_t> users;  // the creator and the new process: the last one frees it
  int32_t pid;
  uint32_t creator;  // Windows process id
  bool first;        // the session's first program: takes the host's standard handles
  bool replaces;     // its process had another program before
  uint32_t creation_mask, signal_mask, ignored;
  char* text;  // see write() and read()
  uint64_t size;
};

namespace {

namespace proc = idroid::proc;
namespace shm = idroid::shm;
namespace space = guest_space;
using files::Result;
using path::Resolved;
using Strings = std::vector<std::string>;

constexpr int kEnoent = 2, kE2big = 7, kEnoexec = 8, kEbadf = 9, kEagain = 35, kEacces = 13, kEfault = 14, kEinval = 22,
              kEnotsup = 45, kEnametoolong = 63;
constexpr int kNoProgram = 127;  // exit code

struct Request {
  Resolved program;  // `host` is set only for a program outside the root
  std::string directory = "/";
  Strings arguments, environment;
  std::vector<files::Descriptor> files;
};

// ---- the form in shared memory ----

class Writer {
 public:
  template <typename T>
  void put(const T& value) { bytes_.append(reinterpret_cast<const char*>(&value), sizeof value); }
  void put(const std::string& s) {
    put(static_cast<uint32_t>(s.size()));
    bytes_ += s;
  }
  void put(const Strings& list) {
    put(static_cast<uint32_t>(list.size()));
    for (const std::string& s : list) put(s);
  }
  const std::string& bytes() const { return bytes_; }

 private:
  std::string bytes_;
};
class Reader {
 public:
  explicit Reader(const char* at) : at_(at) {}
  template <typename T>
  T get() {
    T value;
    memcpy(&value, at_, sizeof value);
    at_ += sizeof value;
    return value;
  }
  std::string text() {
    const uint32_t size = get<uint32_t>();
    at_ += size;
    return {at_ - size, size};
  }
  Strings list() {
    Strings out(get<uint32_t>());
    for (std::string& s : out) s = text();
    return out;
  }

 private:
  const char* at_;
};

struct FileRecord {
  uint32_t fd, same_as;  // same_as: an earlier descriptor of the same open file, or its own
  HANDLE handle;         // in the new process
  files::Kind kind;
  files::Device device;
  uint32_t flags, channel;
  uint64_t next_entry, lock_owner;
};

// `process` gets handles of its own to the files.
void write(const Request& request, HANDLE process, Start* start, std::vector<uint32_t>* channels_given = nullptr) {
  Writer out;
  out.put(std::string(reinterpret_cast<const char*>(request.program.host.data()), request.program.host.size() * sizeof(wchar_t)));
  out.put(request.program.guest);
  out.put(request.directory);
  out.put(request.arguments);
  out.put(request.environment);
  std::vector<uint32_t> open;
  for (uint32_t fd = 0; fd < request.files.size(); ++fd) {
    const files::Descriptor& d = request.files[fd];
    if (d.file && !d.close_on_exec && d.file->kind != files::Kind::kQueue && d.file->kind != files::Kind::kNetworkPaths)
      open.push_back(fd);
  }
  out.put(static_cast<uint32_t>(open.size()));
  for (const uint32_t fd : open) {
    const files::File& file = *request.files[fd].file;
    FileRecord record{fd, fd, INVALID_HANDLE_VALUE, file.kind, file.device, file.flags, file.channel, file.next_entry, file.lock_owner};
    record.same_as = *std::find_if(open.begin(), open.end(), [&](uint32_t other) { return request.files[other].file.get() == &file; });
    if (record.same_as == fd && file.handle != INVALID_HANDLE_VALUE &&
        !DuplicateHandle(GetCurrentProcess(), file.handle, process, &record.handle, 0, TRUE, DUPLICATE_SAME_ACCESS))
      logf("ikernel: descriptor %u is lost in a new program (error %lu)", fd, GetLastError());
    // The new process's share, which it must not take too late.
    if (record.same_as == fd && file.channel) {
      channels::hold_for(proc::task_of_pid(start->pid), file.channel);
      if (channels_given) channels_given->push_back(file.channel);
    }
    out.put(record);
    out.put(file.guest_path);
  }
  start->size = out.bytes().size();
  start->text = static_cast<char*>(shm::alloc_raw(start->size));
  memcpy(start->text, out.bytes().data(), start->size);
}

Request read(const Start& start) {
  Request out;
  Reader in(start.text);
  const std::string host = in.text();
  out.program.host.assign(reinterpret_cast<const wchar_t*>(host.data()), host.size() / sizeof(wchar_t));
  out.program.guest = in.text();
  out.directory = in.text();
  out.arguments = in.list();
  out.environment = in.list();
  for (uint32_t left = in.get<uint32_t>(); left; --left) {
    const auto record = in.get<FileRecord>();
    std::string guest_path = in.text();
    if (record.fd >= out.files.size()) out.files.resize(record.fd + 1);
    if (record.same_as != record.fd) {
      out.files[record.fd].file = out.files[record.same_as].file;
      continue;
    }
    auto file = std::make_shared<files::File>();
    file->handle = record.handle;
    file->kind = record.kind;
    file->device = record.device;
    file->flags = record.flags;
    file->guest_path = std::move(guest_path);
    file->next_entry = record.next_entry;
    file->lock_owner = record.lock_owner;
    if ((file->channel = record.channel)) channels::adopt(record.channel);
    out.files[record.fd].file = std::move(file);
  }
  return out;
}

void set_state(Start* start, State state) {
  start->state.store(state);
  shm::futex_wake_all(&start->state);
}
void leave(Start* start) {
  if (start->users.fetch_sub(1) != 1) return;
  shm::free(start->text);
  shm::free(start);
}
Start* make_start(int32_t pid) {
  Start* const start = shm::make<Start>();
  start->users = 2;
  start->pid = pid;
  start->creator = GetCurrentProcessId();
  return start;
}

// ---- the program ----

constexpr size_t kFirstLine = 512;

// Splits "#!interpreter arguments". False when the file does not start with such a line.
bool script_words(const char* text, size_t size, Strings* words) {
  if (size < 3 || text[0] != '#' || text[1] != '!') return false;
  const char* const end = std::find_if(text + 2, text + size, [](char c) { return c == '\n' || c == '#'; });
  if (end == text + size) return false;
  const auto blank = [](char c) { return c == ' ' || c == '\t'; };
  for (const char* p = text + 2; p < end;) {
    p = std::find_if_not(p, end, blank);
    const char* const word = p;
    p = std::find_if(p, end, blank);
    if (p != word) words->emplace_back(word, p);
  }
  return !words->empty();
}

// Finds a program that can be run. A script becomes its interpreter, with the arguments changed to
// match; that must not be a script itself.
int find_program(const std::string& name, const std::string& base, Request* request) {
  std::string at = name;
  for (bool script = false;; script = true) {
    if (const int error = path::resolve(at, true, &request->program, &base)) return error;
    // A Mac's boot checks its disks first. There are none: the check answers that all is well.
    if (idroid::identity::mac() && request->program.guest.ends_with("/fsck_apfs"))
      if (const int error = path::resolve("/usr/bin/true", true, &request->program)) return error;
    FileInfo info;
    if (const int error = file_info(request->program, &info)) return error;
    if ((info.mode & kModeType) != kModeRegular || !(info.mode & 0111)) return kEacces;
    const HANDLE file = CreateFileW(request->program.host.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return path::error_from_host(GetLastError());
    char text[kFirstLine];
    DWORD size = 0;
    const bool ok = ReadFile(file, text, sizeof text, &size, nullptr);
    CloseHandle(file);
    if (!ok) return kEacces;
    Strings words;
    if (!script_words(text, size, &words)) {
      constexpr uint32_t kUniversal = 0xBEBAFECA;
      uint32_t magic = 0;
      memcpy(&magic, text, std::min<size_t>(size, sizeof magic));
      if (magic != idroid::macho::kMagic64 && magic != kUniversal) return kEnoexec;
      request->program.host.clear();
      return 0;
    }
    if (script) return kEnoexec;
    at = words[0];
    words.push_back(name);
    if (!request->arguments.empty()) words.insert(words.end(), request->arguments.begin() + 1, request->arguments.end());
    request->arguments = std::move(words);
  }
}

int copy_path(uint64_t address, std::string* out) {
  char text[1024];
  for (size_t size = 0; size < sizeof text;) {
    const size_t n = std::min<uint64_t>(sizeof text - size, space::kPage - ((address + size) & (space::kPage - 1)));
    if (!space::copy_in(text + size, address + size, n)) return kEfault;
    if (memchr(text + size, 0, n)) {
      *out = text;
      return out->empty() ? kEnoent : 0;
    }
    size += n;
  }
  return kEnametoolong;
}

int copy_strings(uint64_t list, Strings* out) {
  constexpr size_t kMost = 1024 * 1024;  // kern.argmax
  size_t total = 0;
  for (; list; list += 8) {
    uint64_t at;
    if (!space::copy_in(&at, list, sizeof at)) return kEfault;
    if (!at) break;
    std::string s;
    for (bool ended = false; !ended;) {
      char part[256];
      const size_t n = std::min<uint64_t>(sizeof part, space::kPage - (at & (space::kPage - 1)));
      if (!space::copy_in(part, at, n)) return kEfault;
      const void* const end = memchr(part, 0, n);
      ended = end != nullptr;
      const size_t used = ended ? static_cast<const char*>(end) - part : n;
      s.append(part, used);
      at += used;
      if ((total += used + ended) > kMost) return kE2big;
    }
    out->push_back(std::move(s));
  }
  return 0;
}

// ---- starting ----

// Has the host make a process for the program and hands everything over. Null when that failed.
// The process waits for go() still.
struct Started {
  Start* start = nullptr;
  uint32_t host_pid = 0;
  HANDLE process = nullptr;
  std::vector<uint32_t> channels;  // whose shares the new process gets
};
Started prepare(const Request& request, int32_t pid, uint32_t signal_mask, uint32_t ignored, bool replaces) {
  Started out;
  Start* const start = make_start(pid);
  start->replaces = replaces;
  start->creation_mask = files::creation_mask();
  start->signal_mask = signal_mask;
  start->ignored = ignored;
  out.host_pid = session::start_process(start);
  if (out.host_pid)
    out.process = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, out.host_pid);
  if (!out.process) {
    set_state(start, kCancelled);
    leave(start);
    if (!out.host_pid) leave(start);
    return {};
  }
  write(request, out.process, start, &out.channels);
  out.start = start;
  return out;
}

// The calling process gives its place to the new one.
[[noreturn]] void replace(const Started& next) {
  world::stop_for_exit(GuestCpu::interrupt_all);
  idroid::threads_before_exec();
  channels::before_exec();
  idroid::iosurface::process_ends();
  proc::fork_started(proc::self_pid(), next.host_pid);
  futex::forget_process(GetCurrentProcessId());
  set_state(next.start, kGo);
  leave(next.start);
  TerminateProcess(GetCurrentProcess(), 0);
  __builtin_trap();
}

// Until the program is about to run. False when it could not be loaded.
bool wait_until_loaded(const Started& child) {
  constexpr int64_t kLook = 100000000;
  for (;;) {
    const uint32_t state = child.start->state.load();
    if (state == kRunning || state == kFailed) return state == kRunning;
    if (WaitForSingleObject(child.process, 0) == WAIT_OBJECT_0) return false;
    shm::wait(&child.start->state, state, kLook);
  }
}

int execve(const uint64_t* a) {
  std::string name;
  Request request;
  if (const int error = copy_path(a[0], &name)) return error;
  if (const int error = copy_strings(a[1], &request.arguments)) return error;
  if (const int error = copy_strings(a[2], &request.environment)) return error;
  request.directory = path::current_directory();
  if (const int error = find_program(name, request.directory, &request)) return error;
  request.files = files::descriptors();
  const Started next = prepare(request, proc::self_pid(), idroid::self_thread()->signal_mask, idroid::signals_ignored(), true);
  if (!next.start) return kEagain;
  replace(next);
}

// ---- posix_spawn ----

struct SpawnAttributes {  // the start of struct _posix_spawnattr
  uint16_t flags, padding;
  uint32_t default_signals, signal_mask;
  int32_t group;
};
static_assert(sizeof(SpawnAttributes) == 16);
enum : uint32_t {
  kSetGroup = 0x02, kDefaultSignals = 0x04, kSetMask = 0x08, kSetExec = 0x40, kStartSuspended = 0x80, kSetSession = 0x400,
  kCloseByDefault = 0x4000,
};
struct FileAction {
  int32_t type, fd;
  union {
    int32_t to;
    char directory[1032];
    struct {
      int32_t flags;
      uint16_t mode;
      char path[1026];
    } open;
  };
};
static_assert(sizeof(FileAction) == 1040);
struct PortAction {
  int32_t type;
  uint32_t mask, port;
  int32_t behavior, flavor, which;
};
static_assert(sizeof(PortAction) == 24);
// struct _posix_spawn_args_desc: sizes and addresses.
struct Description {
  uint64_t attributes_size, attributes, file_actions_size, file_actions, port_actions_size, port_actions, policies_size,
      policies, coalitions_size, coalitions, persona_size, persona;
};

template <typename T>
int copy_actions(uint64_t at, uint64_t size, std::vector<T>* out) {
  int32_t head[2];  // room, count
  if (!at || size < sizeof head) return 0;
  if (!space::copy_in(head, at, sizeof head)) return kEfault;
  if (head[1] < 0 || static_cast<uint64_t>(head[1]) > (size - sizeof head) / sizeof(T)) return kEinval;
  out->resize(static_cast<size_t>(head[1]));
  return out->empty() || space::copy_in(out->data(), at + sizeof head, out->size() * sizeof(T)) ? 0 : kEfault;
}

files::FileRef file_at(const Request& request, int32_t fd) {
  return fd >= 0 && static_cast<size_t>(fd) < request.files.size() ? request.files[static_cast<size_t>(fd)].file : nullptr;
}

int apply(const std::vector<FileAction>& actions, bool close_by_default, Request* request) {
  std::vector<bool> named(files::kMaxFiles);
  const auto put = [&](int32_t fd, files::FileRef file) {
    if (fd < 0 || fd >= files::kMaxFiles) return kEbadf;
    if (static_cast<size_t>(fd) >= request->files.size()) request->files.resize(static_cast<size_t>(fd) + 1);
    request->files[static_cast<size_t>(fd)] = {std::move(file)};
    named[static_cast<size_t>(fd)] = true;
    return 0;
  };
  for (const FileAction& action : actions) {
    int error = 0;
    switch (action.type) {
      case 0: {  // open
        files::FileRef file;
        const std::string name(action.open.path, strnlen(action.open.path, sizeof action.open.path));
        error = files::open_from(request->directory, name, static_cast<uint32_t>(action.open.flags), action.open.mode, &file);
        if (!error) error = put(action.fd, std::move(file));
        if (error) logf("ikernel: posix_spawn cannot open %s: errno %d", name.c_str(), error);
        break;
      }
      case 1:  // close
        if (file_at(*request, action.fd)) request->files[static_cast<size_t>(action.fd)] = {};
        else error = kEbadf;
        break;
      case 2: case 3: {  // dup2, inherit
        files::FileRef file = file_at(*request, action.fd);
        error = file ? put(action.type == 2 ? action.to : action.fd, std::move(file)) : kEbadf;
        break;
      }
      case 4: {  // a file from a port
        uint64_t parcel;
        files::FileRef file;
        error = idroid::ipc::kobject_of(static_cast<uint32_t>(action.fd), &parcel) == idroid::mig::Kobj::kFileport
                    ? parcels::open(static_cast<uint32_t>(parcel), &file) : kEinval;
        if (!error) error = put(action.to, std::move(file));
        break;
      }
      case 5: {  // chdir
        Resolved r;
        const std::string name(action.directory, strnlen(action.directory, sizeof action.directory));
        error = path::resolve(name, true, &r, &request->directory);
        if (!error) request->directory = r.guest;
        break;
      }
      case 6: {  // fchdir
        const files::FileRef file = file_at(*request, action.fd);
        if (file) request->directory = file->guest_path;
        else error = kEbadf;
        break;
      }
      default:
        logf("ikernel: missing posix_spawn file action %d", action.type);
        error = kEnotsup;
        break;
    }
    if (error) return error;
  }
  if (close_by_default)
    for (size_t fd = 0; fd < request->files.size(); ++fd)
      if (!named[fd]) request->files[fd] = {};
  return 0;
}

void apply(const std::vector<PortAction>& actions, int32_t pid, proc::SpawnChanges* changes) {
  namespace ipc = idroid::ipc;
  const int task = proc::task_of_pid(pid);
  for (const PortAction& action : actions) {
    uint64_t session = 0;
    switch (action.type) {
      case 0: ipc::special_port_set(task, action.which, action.port); break;
      case 2:  // audit session
        if (ipc::kobject_of(action.port, &session) == idroid::mig::Kobj::kAuditSession)
          changes->asid = static_cast<int32_t>(session);
        break;
      case 3: break;  // ports to watch for importance
      case 4: ipc::registered_set(task, action.which, action.port); break;
      default: logf("ikernel: missing posix_spawn port action %d (%d)", action.type, action.which); break;
    }
  }
}

// The sandbox of a new process, from its policies: {room, count, {name[128], data, size}...}. The
// container's length is at 12 in the data, its path at 80. Without that, a home directory in a
// container says as much.
int read_policies(const Description& description, const Strings& environment, proc::SpawnChanges* changes) {
  // macOS has its sandbox profiles in user space: secinitd gives an app its container after it has started.
  if (idroid::identity::mac()) return 0;
  struct Policy {
    char name[128];
    uint64_t data, size;
  };
  std::vector<Policy> policies;
  if (const int error = copy_actions(description.policies, description.policies_size, &policies)) return error;
  for (const Policy& policy : policies) {
    if (strncmp(policy.name, "Sandbox", sizeof policy.name)) continue;
    changes->sandboxed = true;
    constexpr uint64_t kLengthAt = 12, kPathAt = 80;
    char container[512] = {};
    uint32_t length = 0;
    if (!policy.data || policy.size <= kPathAt) continue;
    if (!space::copy_in(&length, policy.data + kLengthAt, sizeof length)) return kEfault;
    if (!length || length >= sizeof container || length > policy.size - kPathAt)
      length = static_cast<uint32_t>(std::min<uint64_t>(policy.size - kPathAt, sizeof container - 1));
    if (!space::copy_in(container, policy.data + kPathAt, length)) return kEfault;
    if (container[0] == '/') changes->container = container;
  }
  for (const char* name : {"HOME=", "CFFIXED_USER_HOME="})
    for (const std::string& s : environment) {
      if (!changes->container.empty() || !s.starts_with(name)) continue;
      const std::string home = s.substr(strlen(name));
      for (const char* place : {"/private/var/mobile/Containers/Data/", "/var/mobile/Containers/Data/", "/private/var/containers/Data/"})
        if (home.starts_with(place)) changes->container = home;
    }
  return 0;
}

// Whether the program's signature puts it into a sandbox. The "temporary-sandbox" restricts nothing.
bool has_profile(const std::string& program) {
  for (const char* key : {"com.apple.private.sandbox.profile:embedded", "com.apple.private.sandbox.profile", "seatbelt-profiles",
                          "com.apple.private.security.container-required"}) {
    const Strings values = code_signature::entitlement(program, key);
    if (!values.empty() && values[0] != "temporary-sandbox") return true;
  }
  return program.find("/containers/Bundle/Application/") != std::string::npos;
}

// posix_spawn(pid, path, description, argv, envp)
int posix_spawn(const uint64_t* a) {
  std::string name;
  if (const int error = copy_path(a[1], &name)) return error;
  Description description{};
  SpawnAttributes attributes{};
  if (a[2] && !space::copy_in(&description, a[2], sizeof description)) return kEfault;
  if (description.attributes_size) {
    if (description.attributes_size < sizeof attributes) return kEinval;
    if (!space::copy_in(&attributes, description.attributes, sizeof attributes)) return kEfault;
  }
  const uint32_t flags = attributes.flags;
  const bool replaces = flags & kSetExec;
  proc::SpawnChanges changes;
  if (flags & kSetSession) changes.new_session = true;
  else if (flags & kSetGroup) changes.group = attributes.group;
  if (changes.group < -1) return kEinval;
  changes.suspended = flags & kStartSuspended;
  if (description.coalitions_size >= 48) {  // two of 24 bytes, the id first
    uint64_t coalitions[6];
    if (!space::copy_in(coalitions, description.coalitions, sizeof coalitions)) return kEfault;
    changes.coalition[0] = coalitions[0];
    changes.coalition[1] = coalitions[3];
  }
  if (description.persona_size >= sizeof changes.persona &&
      !space::copy_in(changes.persona, description.persona, sizeof changes.persona))
    return kEfault;

  Request request;
  std::vector<FileAction> file_actions;
  std::vector<PortAction> port_actions;
  if (const int error = copy_actions(description.file_actions, description.file_actions_size, &file_actions)) return error;
  if (const int error = copy_actions(description.port_actions, description.port_actions_size, &port_actions)) return error;
  if (const int error = copy_strings(a[3], &request.arguments)) return error;
  if (const int error = copy_strings(a[4], &request.environment)) return error;
  if (const int error = read_policies(description, request.environment, &changes)) return error;
  request.directory = path::current_directory();
  request.files = files::descriptors();
  if (const int error = apply(file_actions, flags & kCloseByDefault, &request)) return error;
  if (const int error = find_program(name, request.directory, &request)) return error;
  changes.path = request.program.guest;

  const uint32_t mask = flags & kSetMask ? attributes.signal_mask : idroid::self_thread()->signal_mask;
  const uint32_t ignored = idroid::signals_ignored() & ~(flags & kDefaultSignals ? attributes.default_signals : 0);
  const int32_t pid = replaces ? proc::self_pid() : proc::fork_begin(false);
  if (!pid) return kEagain;
  const Started child = prepare(request, pid, mask, ignored, replaces);
  apply(port_actions, pid, &changes);
  const int error = child.start ? proc::change(pid, changes) : kEagain;
  if (error) {
    if (child.start) {
      if (replaces)
        for (const uint32_t channel : child.channels) channels::release_for(proc::task_of_pid(pid), channel);
      set_state(child.start, kCancelled);
      leave(child.start);
      CloseHandle(child.process);
    }
    if (!replaces) proc::fork_failed(pid);
    return error;
  }
  if (replaces) replace(child);

  if (a[0]) space::copy_out(a[0], &pid, sizeof pid);
  proc::fork_started(pid, child.host_pid);
  set_state(child.start, kGo);
  add_child(pid, child.host_pid, child.process);
  // Whoever starts it suspended wants to look at the program in memory.
  if (changes.suspended && !wait_until_loaded(child)) logf("ikernel: %s did not start", request.program.guest.c_str());
  leave(child.start);
  return 0;
}

// ---- in the new process ----

[[noreturn]] void fail(Start* start, const std::string& program, const char* what, int error) {
  logf("ikernel: %s: cannot %s (Darwin errno %d)", program.c_str(), what, error);
  set_state(start, kFailed);
  end_process(kNoProgram);
}

// Set-user-id programs.
void adopt_owner(const FileInfo& file) {
  constexpr uint16_t kSetUser = 04000, kSetGroup = 02000;
  proc::Cred& cred = proc::cred();
  cred.changed = false;
  if (file.mode & kSetUser) {
    cred.changed |= cred.euid != file.uid;
    cred.euid = file.uid;
  }
  if (file.mode & kSetGroup) {
    cred.changed |= cred.egid != file.gid;
    cred.egid = file.gid;
  }
  cred.svuid = cred.euid;
  cred.svgid = cred.egid;
}

}  // namespace

void run_instead(const std::string& program, const std::vector<std::string>& arguments) {
  Request request;
  request.arguments = arguments;
  request.environment = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin"};
  if (find_program(program, request.directory, &request)) return;
  request.files = files::descriptors();
  const Started next = prepare(request, proc::self_pid(), idroid::self_thread()->signal_mask, idroid::signals_ignored(), true);
  if (next.start) replace(next);
}

Start* first_program(int32_t pid, const Strings& arguments) {
  Start* const start = make_start(pid);
  start->first = true;
  start->creation_mask = 022;
  Request request;
  if (arguments[0][0] != '/') {
    const int size = MultiByteToWideChar(CP_UTF8, 0, arguments[0].data(), static_cast<int>(arguments[0].size()), nullptr, 0);
    request.program.host.resize(static_cast<size_t>(size));
    MultiByteToWideChar(CP_UTF8, 0, arguments[0].data(), static_cast<int>(arguments[0].size()), request.program.host.data(), size);
  }
  request.program.guest = arguments[0];
  request.arguments = arguments;
  request.environment = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin"};
  write(request, nullptr, start);
  return start;
}
void go(Start* start) {
  set_state(start, kGo);
  leave(start);
}

void enter(Process& process, Start* start) {
  constexpr int64_t kLook = 1000000000;
  const HANDLE creator = OpenProcess(SYNCHRONIZE, FALSE, start->creator);
  while (start->state.load() == kWaiting)
    if (!shm::wait(&start->state, kWaiting, kLook) && WaitForSingleObject(creator, 0) != WAIT_TIMEOUT &&
        start->state.load() == kWaiting)
      set_state(start, kCancelled);
  if (creator) CloseHandle(creator);
  if (start->state.load() != kGo) {
    leave(start);
    TerminateProcess(GetCurrentProcess(), 0);
  }
  Request request = read(*start);
  proc::attach(start->pid);
  files::set_creation_mask(start->creation_mask);
  if (start->first) files::init();
  else files::adopt(std::move(request.files));
  path::change_directory(request.directory);

  GuestCpu cpu(trap, &process);
  idroid::ThreadHost* const thread = idroid::thread_prepare(cpu);
  idroid::signals_adopt(start->ignored, start->signal_mask);
  const std::string name = request.program.guest;
  Resolved& program = request.program;
  int error = program.host.empty() ? path::resolve(name, true, &program) : 0;
  loader::Image image, dyld;
  if (!error) error = loader::map_image(program.host, loader::Kind::kExecutable, 0, &image);
  if (error) fail(start, name, "load the program", error);
  if (!commpage::install()) fail(start, name, "map the commpage", 0);
  const auto named_in = [&](const char* list) {
    return (std::string(",") + list + ",").find("," + name.substr(name.rfind('/') + 1) + ",") != std::string::npos;
  };
  process.log |= named_in(process.log_of);
  if (named_in(process.messages_of)) {
    // The logging library then writes every message to the standard error as well.
    request.environment.push_back("OS_ACTIVITY_DT_MODE=YES");
    files::print_messages();
  }
  for (const char* const setting : idroid::gpu::environment())
    if (std::ranges::find(request.environment, setting) == request.environment.end()) request.environment.push_back(setting);
  // Hides malloc's warning about deferred reclamation, which ikernel does not have
  // (MallocDebugReport=stderr shows it again).
  if (idroid::identity::mac() &&
      std::ranges::none_of(request.environment, [](const std::string& s) { return s.starts_with("MallocDebugReport="); }))
    request.environment.push_back("MallocDebugReport=none");
  // Core Animation's own beat.
  request.environment.push_back("CA_HEARTBEAT_RATE=" + std::to_string(process.refresh));
  FileInfo file;
  if (!file_info(program, &file)) adopt_owner(file);
  disk_images::program_is(program.guest);
  if (disk_images::announces(program.guest, request.arguments)) {  // as a setuid-root program
    proc::cred().euid = proc::cred().svuid = 0;
    proc::cred().changed = true;
    std::erase_if(request.environment, [](const std::string& s) { return s.starts_with("DYLD_"); });
  }
  Strings apple;
  uint64_t entry = image.entry;
  snprintf(idroid::g_exe_path, sizeof idroid::g_exe_path, "%s", program.guest.c_str());
  if (image.needs_dyld) {
    shared_cache::Info cache;
    if ((error = shared_cache::map(&cache))) fail(start, name, "map the shared cache", error);
    Resolved linker;
    error = path::resolve("/usr/lib/dyld", true, &linker);
    if (!error) error = loader::map_image(linker.host, loader::Kind::kDylinker, 0x104000000, &dyld);
    if (error) fail(start, name, "load dyld", error);
    entry = dyld.entry;
    apple = loader::apple_strings({file.device, file.inode}, {cache.device, cache.inode}, thread->thread_port);
    if (process.log)
      logf("ikernel: program %#llx, dyld %#llx, shared cache %#llx+%#llx", static_cast<unsigned long long>(image.header),
           static_cast<unsigned long long>(dyld.header), static_cast<unsigned long long>(cache.base),
           static_cast<unsigned long long>(cache.size));
  }
  proc::set_dyld_info(dyld.all_image_info, dyld.all_image_info_size);
  const uint64_t sp = loader::build_stack(image, program.guest, request.arguments, request.environment, apple);
  if (!sp) fail(start, name, "build the stack", 0);
  proc::set_path(program.guest);
  proc::set_arguments(request.arguments);
  if (image.needs_dyld && has_profile(program.guest)) proc::set_sandboxed(start->pid);
  cpu.set_sp(sp);
  cpu.set_pc(entry);
  idroid::start_signal_thread();
  if (start->replaces) proc::image_started();
  set_state(start, kRunning);
  leave(start);
  disk_images::run_tool(program.guest, request.arguments);  // does not return for hdiutil attach
  threads::run(cpu);
  idroid::threads::worker_exit();
  idroid::thread_retire();
  // The main guest thread has ended; the process lives on until exit().
  world::Blocking blocking;
  for (;;) Sleep(INFINITE);
}

bool call(int number, const uint64_t* a, Result* result) {
  switch (number) {
    case idroid::gen::B_execve: *result = {execve(a)}; return true;
    case idroid::gen::B_posix_spawn: *result = {posix_spawn(a)}; return true;
    default: return false;
  }
}

}  // namespace idw::ikernel::exec
