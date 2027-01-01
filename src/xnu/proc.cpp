// SPDX-License-Identifier: GPL-3.0-or-later

#include "proc.h"

#include <windows.h>
#include <psapi.h>
#include <winternl.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ikernel/channels.h"
#include "ikernel/file_locks.h"
#include "kernel/iokit.h"
#include "kernel/iosurface.h"
#include "kernel/ipc.h"
#include "log.h"
#include "mig_host.h"
#include "shm.h"
#include "vm/guest_space.h"

namespace idroid::proc {
namespace {

constexpr int kMax = ipc::kMaxTasks;
constexpr int32_t kLastPid = 99999;
constexpr int32_t kOutOfSight = 40;  // JETSAM_PRIORITY_* of what runs in the background

struct Proc {
  int32_t pid;  // 0: free
  int32_t parent;
  uint32_t host_pid;
  int32_t group, session;
  int64_t started;
  uint64_t coalition[2];
  int task;
  Cred cred;
  int32_t asid;
  uint32_t persona;
  int32_t role;
  TaskSuppressionPolicy suppression;
  uint64_t dyld_address, dyld_size;
  bool ended;
  int32_t status;
  uint32_t execs, forks;
  uint32_t posts[32];
  SignalInfo senders[32];
  uint32_t ignored;
  bool no_zombies;
  uint32_t watches;  // of other processes, by this one
  bool sandboxed;
  char container[512], offered_container[512];
  char path[1024];
  struct Dirty {
    uint32_t flags;
    bool by_self, by_other;
    uint64_t clean_at;  // GetTickCount64()
  } dirty;
  int32_t memory_priority;  // -1: none given
  uint64_t memory_priority_at;
  uint64_t memory, memory_peak;  // its own; 0: not measured yet
  int32_t argument_count;
  uint32_t arguments_size;
  char arguments[2048];
};
struct Table {
  shm::Lock lock;
  int32_t next_pid;
  Proc procs[kMax];
  std::atomic<uint32_t> events[kMax];
  std::atomic<uint32_t> pending[kMax];
  std::atomic<uint32_t> suspended[kMax];
  // The last processes to go, for those who ask late.
  Ended gone[256];
  uint32_t gone_count;
  std::atomic<uint64_t> memory_used, translator_used;
};

int64_t now() {
  FILETIME t;
  GetSystemTimePreciseAsFileTime(&t);
  return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime) - 116444736000000000ull) / 10;
}

Table* g_table;
Proc* g_self;

std::atomic<uint32_t>& events_of(const Proc& p) { return g_table->events[&p - g_table->procs]; }
void tell(const Proc& p) {
  events_of(p).fetch_add(1);
  shm::futex_wake_all(&events_of(p));
}
std::atomic<uint32_t>& pending_of(const Proc& p) { return g_table->pending[&p - g_table->procs]; }
std::atomic<uint32_t>& suspension_of(const Proc& p) { return g_table->suspended[&p - g_table->procs]; }
// With the lock held.
void post(Proc& p, int signal, const SignalInfo& info) {
  if (p.ended) return;
  constexpr uint32_t kStops = 1u << 16 | 1u << 17 | 1u << 20 | 1u << 21, kContinue = 1u << 18;
  const uint32_t bit = 1u << (signal - 1);
  if (bit & kStops) pending_of(p).fetch_and(~kContinue);
  if (bit & kContinue) {
    pending_of(p).fetch_and(~kStops);
    if (suspension_of(p).fetch_and(~kStoppedBySignal) & kStoppedBySignal) shm::futex_wake_all(&suspension_of(p));
  }
  ++p.posts[signal];
  if (!(p.ignored & bit)) {
    p.senders[signal] = info;
    pending_of(p).fetch_or(bit);
  }
  tell(p);
}

// With the lock held: something happened to `about`.
void tell_watchers(const Proc& about) {
  for (const Proc& p : g_table->procs)
    if (p.pid && !p.ended && (p.watches || p.pid == about.parent)) tell(p);
}

Proc* find(int32_t pid) {
  if (pid <= 0) return nullptr;
  for (Proc& p : g_table->procs)
    if (p.pid == pid) return &p;
  return nullptr;
}

template <size_t N>
void copy_text(char (&to)[N], const std::string& text) {
  const size_t n = std::min(text.size(), N - 1);
  memcpy(to, text.data(), n);
  to[n] = 0;
}

// Runs `use` on the process under the lock. False when there is none.
template <typename F>
bool with(int32_t pid, F use) {
  shm::Hold hold(g_table->lock);
  Proc* p = find(pid);
  if (p) use(*p);
  return p != nullptr;
}

void free_entry(Proc& p) {
  g_table->gone[g_table->gone_count++ % std::size(g_table->gone)] = {p.pid, p.status};
  p.pid = 0;
}

// With the lock held.
void mark_ended(Proc& p, int32_t status) {
  constexpr int kSigchld = 20;
  p.ended = true;
  p.status = status;
  Proc* const init = find(1);
  for (Proc& child : g_table->procs) {
    if (!child.pid || child.parent != p.pid || &child == &p) continue;
    child.parent = init && !init->ended ? 1 : 0;
    if (child.ended && !child.parent) free_entry(child);
    else if (child.ended) tell(*init);
  }
  Proc* const parent = find(p.parent);
  constexpr int kExited = 1, kKilled = 2;  // CLD_*
  if (parent) post(*parent, kSigchld, {status & 0x7F ? kKilled : kExited, p.pid, p.cred.ruid, status});
  tell_watchers(p);
  if (!parent || parent->ended || parent->no_zombies) free_entry(p);
}

// Takes the ports of a process that has ended away.
void drop_task(int task, int32_t pid) {
  idw::ikernel::file_locks::process_gone(pid);
  if (task < 0) return;
  idw::ikernel::channels::task_gone(task);
  iokit::release_process(pid);
  ipc::task_destroy(task, pid);
}

}  // namespace

void init(int32_t pid) {
  const bool fresh = shm::root(g_table);
  ipc::init(pid);
  g_self = &g_table->procs[0];
  if (!fresh) return;
  g_self->pid = pid;
  g_self->group = g_self->session = pid == 1 ? 0 : pid;  // launchd starts out in the kernel's
  g_self->started = now();
  g_self->coalition[0] = 1;
  g_self->coalition[1] = 2;
  g_self->asid = 100000;
  g_self->persona = kNoPersona;
  g_self->role = 1;  // TASK_FOREGROUND_APPLICATION
  g_table->next_pid = std::max(pid + 1, 30);
  g_self->task = ipc::current_task();
}
void attach(int32_t pid) { fork_child(pid); }

int32_t self_pid() { return g_self->pid; }
int32_t parent_pid() { return g_self->parent; }
bool parent_of_pid(int32_t pid, int32_t* parent) {
  return with(pid, [&](Proc& p) { *parent = p.parent; });
}
std::vector<int32_t> pids() {
  std::vector<int32_t> out;
  shm::Hold hold(g_table->lock);
  for (const Proc& p : g_table->procs)
    if (p.pid) out.push_back(p.pid);
  return out;
}
int64_t start_time_of_pid(int32_t pid) {
  int64_t started = 0;
  with(pid, [&](Proc& p) { started = p.started; });
  return started;
}
int32_t group_of_pid(int32_t pid) {
  int32_t group = -1;
  with(pid, [&](Proc& p) { group = p.group; });
  return group;
}
int32_t session_of_pid(int32_t pid) {
  int32_t session = -1;
  with(pid, [&](Proc& p) { session = p.session; });
  return session;
}
int set_group(int32_t pid, int32_t group) {
  constexpr int kEperm = 1, kEsrch = 3;
  int error = 0;
  const bool found = with(pid, [&](Proc& p) {
    if (p.session == p.pid || p.session != g_self->session) error = kEperm;
    else p.group = group ? group : p.pid;
  });
  return found ? error : kEsrch;
}
int new_session() {
  constexpr int kEperm = 1;
  shm::Hold hold(g_table->lock);
  if (g_self->group == g_self->pid) return kEperm;
  g_self->group = g_self->session = g_self->pid;
  return 0;
}
void coalition_of_pid(int32_t pid, uint64_t out[2]) {
  with(pid, [&](Proc& p) { memcpy(out, p.coalition, sizeof p.coalition); });
}

int32_t host_pid_of(int32_t pid) {
  int32_t host = -1;
  with(pid, [&](Proc& p) { if (p.host_pid) host = static_cast<int32_t>(p.host_pid); });
  return host;
}
int task_of_pid(int32_t pid) {
  int task = -1;
  with(pid, [&](Proc& p) { task = p.task; });
  return task;
}

int32_t fork_begin(bool same_program) {
  shm::Hold hold(g_table->lock);
  Proc* child = std::find_if(std::begin(g_table->procs), std::end(g_table->procs), [](const Proc& p) { return !p.pid; });
  if (child == std::end(g_table->procs)) return 0;
  int32_t pid = g_table->next_pid;
  while (find(pid)) pid = pid >= kLastPid ? 100 : pid + 1;
  const int task = ipc::task_create_for_spawn(pid, ipc::current_task(), same_program);
  if (task < 0) return 0;
  g_table->next_pid = pid >= kLastPid ? 100 : pid + 1;
  *child = *g_self;
  child->parent = g_self->pid;
  child->host_pid = 0;
  child->started = now();
  child->watches = 0;
  child->dirty = {};
  child->memory_priority = -1;
  child->memory = child->memory_peak = 0;
  pending_of(*child).store(0);
  suspension_of(*child).store(0);
  child->execs = child->forks = 0;
  memset(child->posts, 0, sizeof child->posts);
  ++g_self->forks;
  tell_watchers(*g_self);
  child->task = task;
  child->pid = pid;
  return pid;
}
void fork_failed(int32_t child) {
  int task = -1;
  with(child, [&](Proc& p) {
    task = p.task;
    p.pid = 0;
  });
  drop_task(task, child);
}
void fork_started(int32_t child, uint32_t host_pid) {
  with(child, [&](Proc& p) { p.host_pid = host_pid; });
}
// So that the lines of the log tell who wrote them.
void name_log() {
  const char* const slash = strrchr(g_self->path, '/');
  char prefix[40];
  snprintf(prefix, sizeof prefix, "[%d %.24s] ", g_self->pid, slash ? slash + 1 : g_self->path);
  idw::set_log_prefix(prefix);
}

void fork_child(int32_t child) {
  shm::Hold hold(g_table->lock);
  g_self = find(child);
  g_self->host_pid = GetCurrentProcessId();
  ipc::become_task(g_self->task);
  name_log();
}

int change(int32_t pid, const SpawnChanges& changes) {
  constexpr int kEperm = 1, kEsrch = 3;
  shm::Hold hold(g_table->lock);
  Proc* const p = find(pid);
  if (!p) return kEsrch;
  if (changes.new_session) {
    p->group = p->session = pid;
  } else if (changes.group >= 0) {
    const auto in_session = [&](const Proc& q) { return q.pid && q.group == changes.group && q.session == p->session; };
    if (changes.group && changes.group != pid && std::none_of(std::begin(g_table->procs), std::end(g_table->procs), in_session))
      return kEperm;
    p->group = changes.group ? changes.group : pid;
  }
  if (changes.persona[0] != kNoPersona) {
    constexpr uint32_t kUser = 0x10000, kGroup = 0x20000;
    p->persona = changes.persona[0];
    if (changes.persona[1] & kUser) p->cred.ruid = p->cred.euid = p->cred.svuid = changes.persona[2];
    if (changes.persona[1] & kGroup) p->cred.rgid = p->cred.egid = p->cred.svgid = changes.persona[3];
  }
  for (int i = 0; i < 2; ++i)
    if (changes.coalition[i]) p->coalition[i] = changes.coalition[i];
  if (changes.asid) p->asid = changes.asid;
  // As XNU has it, a process that starts suspended is stopped: SIGCONT lets it go.
  if (changes.suspended) suspension_of(*p).fetch_or(kStoppedBySignal);
  p->sandboxed |= changes.sandboxed;
  if (!changes.container.empty()) copy_text(p->container, changes.container);
  if (!changes.path.empty()) {
    copy_text(p->path, changes.path);
    ipc::set_task_comm(p->task, p->path);
  }
  return 0;
}
void image_started() {
  shm::Hold hold(g_table->lock);
  ++g_self->execs;
  g_self->dirty = {};
  tell_watchers(*g_self);
}

std::atomic<uint32_t>& suspension() { return suspension_of(*g_self); }
int suspend(int32_t pid, bool on) {
  constexpr int kEsrch = 3, kEinval = 22;
  int error = 0;
  const bool found = with(pid, [&](Proc& p) {
    std::atomic<uint32_t>& word = suspension_of(p);
    if (on) word.fetch_add(1);
    else if (word.load() & ~kStoppedBySignal) word.fetch_sub(1);
    else if (word.load()) word.store(0);
    else error = kEinval;
    if (on) tell(p);  // its signal thread interrupts the others
    else shm::futex_wake_all(&word);
  });
  return found ? error : kEsrch;
}
void stop_by_signal(int signal) {
  constexpr int kSigchld = 20, kStopped = 5;  // CLD_STOPPED
  shm::Hold hold(g_table->lock);
  suspension_of(*g_self).fetch_or(kStoppedBySignal);
  tell(*g_self);
  if (Proc* const parent = find(g_self->parent))
    post(*parent, kSigchld, {kStopped, g_self->pid, g_self->cred.ruid, signal});
}

void exited(int32_t status) {
  iosurface::process_ends();
  drop_task(g_self->task, g_self->pid);
  shm::Hold hold(g_table->lock);
  mark_ended(*g_self, status);
}

bool reap(int32_t which, bool keep, Ended* out) {
  *out = {};
  bool any = false;
  shm::Hold hold(g_table->lock);
  for (Proc& p : g_table->procs) {
    if (!p.pid || p.parent != g_self->pid) continue;
    if (which > 0 ? p.pid != which : which == 0 ? p.group != g_self->group : which < -1 && p.group != -which) continue;
    any = true;
    if (!p.ended) continue;
    *out = {p.pid, p.status};
    if (!keep) free_entry(p);
    break;
  }
  return any;
}

bool check_children() {
  struct Child {
    int32_t pid;
    uint32_t host_pid;
    int task;
  };
  std::vector<Child> children;
  {
    shm::Hold hold(g_table->lock);
    for (const Proc& p : g_table->procs)
      if (p.pid && !p.ended && p.parent == g_self->pid && p.host_pid) children.push_back({p.pid, p.host_pid, p.task});
  }
  for (const Child& child : children) {
    constexpr int kSigkill = 9;
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, child.host_pid);
    const bool runs = process ? WaitForSingleObject(process, 0) == WAIT_TIMEOUT : GetLastError() != ERROR_INVALID_PARAMETER;
    if (process) CloseHandle(process);
    if (runs) continue;
    bool mine = false;
    with(child.pid, [&](Proc& p) { mine = !p.ended && p.host_pid == child.host_pid; });
    if (!mine) continue;
    drop_task(child.task, child.pid);
    with(child.pid, [&](Proc& p) {
      if (!p.ended) mark_ended(p, kSigkill);
    });
  }
  return !children.empty();
}

void host_process_ended(uint32_t host_pid) {
  constexpr int kSigkill = 9;
  int32_t pid = 0;
  int task = -1;
  {
    shm::Hold hold(g_table->lock);
    for (const Proc& p : g_table->procs)
      if (p.pid && !p.ended && p.host_pid == host_pid) {
        pid = p.pid;
        task = p.task;
      }
  }
  if (!pid) return;
  drop_task(task, pid);
  with(pid, [&](Proc& p) {
    if (!p.ended && p.host_pid == host_pid) mark_ended(p, kSigkill);
  });
}
bool ended(int32_t pid, int32_t* status) {
  shm::Hold hold(g_table->lock);
  if (const Proc* p = find(pid)) {
    *status = p->status;
    return p->ended;
  }
  for (const Ended& gone : g_table->gone)
    if (gone.pid == pid) *status = gone.status;
  return true;
}

namespace {
bool may_signal(const Proc& p) {
  const Cred& own = g_self->cred;
  return !own.euid || own.euid == p.cred.ruid || own.euid == p.cred.svuid || own.ruid == p.cred.ruid || own.ruid == p.cred.svuid;
}
}  // namespace

int kill(int32_t which, int signal) {
  constexpr int kEperm = 1, kEsrch = 3, kEinval = 22;
  if (signal < 0 || signal > 31) return kEinval;
  const SignalInfo info{0, g_self->pid, g_self->cred.ruid, 0};
  int error = kEsrch;
  shm::Hold hold(g_table->lock);
  for (Proc& p : g_table->procs) {
    if (!p.pid || p.ended) continue;
    if (which > 0 ? p.pid != which : which == 0 ? p.group != g_self->group
        : which == -1 ? p.pid == 1 || &p == g_self : p.group != -which)
      continue;
    if (!may_signal(p)) {
      if (error) error = kEperm;
      continue;
    }
    if (signal) post(p, signal, info);
    error = 0;
  }
  return error;
}
void send_signal(int32_t pid, int signal, const SignalInfo& info) {
  with(pid, [&](Proc& p) { post(p, signal, info); });
}
std::atomic<uint32_t>& pending_signals() { return pending_of(*g_self); }
bool take_signal(int signal, SignalInfo* out) {
  const uint32_t bit = 1u << (signal - 1);
  shm::Hold hold(g_table->lock);
  *out = g_self->senders[signal];
  return pending_of(*g_self).fetch_and(~bit) & bit;
}
void set_ignored(uint32_t signals, bool no_zombies) {
  shm::Hold hold(g_table->lock);
  g_self->ignored = signals;
  g_self->no_zombies = no_zombies;
  pending_of(*g_self).fetch_and(~signals);
}

std::atomic<uint32_t>* events_word() { return &events_of(*g_self); }

namespace {
bool fill(EventState& s) {
  if (const Proc* p = find(s.pid)) {
    s.found = true;
    s.exited = p->ended;
    s.execs = p->execs;
    s.forks = p->forks;
    if (p->ended) s.status = p->status;
    return true;
  }
  s.found = false;
  for (uint32_t i = 0; i < std::size(g_table->gone); ++i)
    if (g_table->gone[i].pid == s.pid) s.status = g_table->gone[i].status;
  return false;
}
}  // namespace

void event_states(EventState* states, int n) {
  shm::Hold hold(g_table->lock);
  for (int i = 0; i < n; ++i) fill(states[i]);
}
bool watch_proc(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status, ExitWatch** watch) {
  EventState s{};
  s.pid = pid;
  shm::Hold hold(g_table->lock);
  if (!fill(s)) return false;
  ++g_self->watches;
  *execs = s.execs;
  *forks = s.forks;
  *exited = s.exited;
  *status = s.status;
  *watch = nullptr;
  return true;
}
void unwatch_proc(int32_t) {
  shm::Hold hold(g_table->lock);
  if (g_self->watches) --g_self->watches;
}
uint32_t signal_posts(int32_t pid, int signal) {
  uint32_t n = 0;
  with(pid, [&](Proc& p) { n = p.posts[signal & 31]; });
  return n;
}
void signal_posts_all(int32_t pid, uint32_t (&out)[32]) {
  with(pid, [&](Proc& p) { memcpy(out, p.posts, sizeof p.posts); });
}
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t signal) {
  shm::Hold hold(g_table->lock);
  return g_self->posts[signal & 31];
}

Cred& cred() { return g_self->cred; }
bool cred_of_pid(int32_t pid, Cred* out) {
  return with(pid, [&](Proc& p) { *out = p.cred; });
}
int32_t asid() { return g_self->asid; }
int32_t asid_of_pid(int32_t pid) {
  int32_t session = 0;
  with(pid, [&](Proc& p) { session = p.asid; });
  return session;
}
void set_asid(int32_t session) { g_self->asid = session; }
uint32_t persona() { return g_self->persona; }
uint32_t persona_of_pid(int32_t pid) {
  uint32_t persona = kNoPersona;
  with(pid, [&](Proc& p) { persona = p.persona; });
  return persona;
}

namespace {
Info info(const Proc& p) {
  Info out{p.pid, p.parent, p.group, p.session, p.started, p.cred, p.ended, {}};
  const char* const slash = strrchr(p.path, '/');
  const char* const name = slash ? slash + 1 : p.path;
  memcpy(out.name, name, std::min(strlen(name), sizeof out.name - 1));
  return out;
}
}  // namespace
std::vector<Info> all() {
  std::vector<Info> out;
  shm::Hold hold(g_table->lock);
  for (const Proc& p : g_table->procs)
    if (p.pid) out.push_back(info(p));
  return out;
}
bool info_of(int32_t pid, Info* out) {
  return with(pid, [&](Proc& p) { *out = info(p); });
}
void set_arguments(const std::vector<std::string>& arguments) {
  shm::Hold hold(g_table->lock);
  uint32_t size = 0;
  int32_t count = 0;
  for (const std::string& argument : arguments) {
    if (size + argument.size() + 1 > sizeof g_self->arguments) break;
    memcpy(g_self->arguments + size, argument.c_str(), argument.size() + 1);
    size += static_cast<uint32_t>(argument.size() + 1);
    ++count;
  }
  g_self->arguments_size = size;
  g_self->argument_count = count;
}
bool arguments_of(int32_t pid, int32_t* count, std::string* list) {
  return with(pid, [&](Proc& p) {
    *count = p.argument_count;
    list->assign(p.arguments, p.arguments_size);
  });
}

void set_sandboxed(int32_t pid) {
  with(pid, [](Proc& p) { p.sandboxed = true; });
}
bool sandboxed(int32_t pid) {
  bool sandboxed = false;
  with(pid ? pid : g_self->pid, [&](Proc& p) {
    // LaunchServices must let locationd read its store, which it refuses the sandboxed.
    sandboxed = p.sandboxed && (strcmp(g_self->path, "/usr/libexec/lsd") || strcmp(p.path, "/usr/libexec/locationd"));
  });
  return sandboxed;
}
bool set_container(int32_t pid, const std::string& path) {
  return with(pid ? pid : g_self->pid, [&](Proc& p) { copy_text(p.container, path); });
}
std::string container_of_pid(int32_t pid) {
  std::string container;
  with(pid ? pid : g_self->pid, [&](Proc& p) { container = p.container; });
  return container;
}
void offer_container(int32_t pid, const std::string& path) {
  with(pid, [&](Proc& p) { copy_text(p.offered_container, path); });
}
bool accept_container(const std::string& path) {
  shm::Hold hold(g_table->lock);
  if (path == g_self->offered_container) {
    if (!g_self->container[0]) copy_text(g_self->container, path);
    g_self->offered_container[0] = 0;
  }
  return !g_self->container[0] || path == g_self->container;
}

void set_path(const std::string& path) {
  {
    shm::Hold hold(g_table->lock);
    copy_text(g_self->path, path);
  }
  ipc::set_task_comm(g_self->task, path.c_str());
  name_log();
}
std::string path_of_pid(int32_t pid) {
  std::string path;
  with(pid, [&](Proc& p) { path = p.path; });
  return path;
}

void set_dyld_info(uint64_t address, uint64_t size) {
  shm::Hold hold(g_table->lock);
  g_self->dyld_address = address;
  g_self->dyld_size = size;
}
bool dyld_info_of_pid(int32_t pid, uint64_t* address, uint64_t* size) {
  return with(pid, [&](Proc& p) {
    *address = p.dyld_address;
    *size = p.dyld_size;
  });
}

bool task_role_of_pid(int32_t pid, int32_t* role) {
  return with(pid, [&](Proc& p) { *role = p.role; });
}
bool set_task_role_of_pid(int32_t pid, int32_t role) {
  return with(pid, [&](Proc& p) { p.role = role; });
}
bool task_suppression_of_pid(int32_t pid, TaskSuppressionPolicy* out) {
  return with(pid, [&](Proc& p) { *out = p.suppression; });
}
bool set_task_suppression_of_pid(int32_t pid, const TaskSuppressionPolicy& policy) {
  return with(pid, [&](Proc& p) { p.suppression = policy; });
}
int task_suspend_resume(int task, bool on) {
  constexpr int kInvalidArgument = 4, kFailure = 5;
  int32_t pid = 0;
  {
    shm::Hold hold(g_table->lock);
    for (const Proc& p : g_table->procs)
      if (p.pid && !p.ended && p.task == task) pid = p.pid;
  }
  if (!pid) return kInvalidArgument;
  return suspend(pid, on) ? kFailure : 0;
}

namespace {
constexpr uint32_t kTracked = 1, kIdleExit = 2, kDefer = 4, kLaunching = 8, kDeferAlways = 0x10;
bool busy(const Proc& p) {
  constexpr uint64_t kIdleAfterMs = 10000;
  const Proc::Dirty& d = p.dirty;
  return (d.flags & kTracked) && (d.by_self || d.by_other || GetTickCount64() - d.clean_at < kIdleAfterMs);
}
}  // namespace

int dirty_control(int32_t pid, uint32_t flavor, uint32_t argument, uint32_t* answer) {
  constexpr int kEperm = 1, kEsrch = 3, kEinval = 22, kEalready = 37;
  enum : uint32_t { kTrack = 1, kSet = 2, kGet = 3, kClear = 4 };
  constexpr uint32_t kIsDirty = 4;
  *answer = 0;
  shm::Hold hold(g_table->lock);
  Proc* const p = find(pid ? pid : g_self->pid);
  if (!p || (p->ended && flavor != kGet)) return kEsrch;
  Proc::Dirty& d = p->dirty;
  const bool self = p == g_self;
  if (flavor != kGet && !self && p->parent != g_self->pid && g_self->cred.euid && g_self->cred.euid != p->cred.ruid) return kEperm;
  switch (flavor) {
    case kTrack:
      if (!(argument & kTracked) && (argument & (kIdleExit | kLaunching))) return kEinval;
      if ((argument & kDefer) && (argument & kDeferAlways)) return kEinval;
      if ((argument & (kDefer | kDeferAlways)) && !(argument & kIdleExit)) return kEinval;
      if ((argument & kTracked) && !(d.flags & kTracked)) d.clean_at = GetTickCount64();
      d.flags |= argument;
      return 0;
    case kSet: {
      if (!(d.flags & kTracked)) return kEinval;
      bool& mark = self ? d.by_self : d.by_other;
      if (mark == (argument != 0)) return kEalready;
      mark = argument != 0;
      if (!d.by_self && !d.by_other) d.clean_at = GetTickCount64();
      return 0;
    }
    case kGet:
      if (d.flags & kTracked)
        *answer = kTracked | (d.flags & (kIdleExit | kLaunching)) | (d.by_self ? kIsDirty : 0);
      return 0;
    case kClear:
      if (!(d.flags & kTracked) || !(argument & (kLaunching | kDefer | kDeferAlways))) return kEinval;
      if (argument & kLaunching) d.flags &= ~kLaunching;
      if (argument & (kDefer | kDeferAlways)) d.flags &= ~(kDefer | kDeferAlways);
      return 0;
    default: return 0;
  }
}

int terminate(int32_t pid, int* signal) {
  constexpr int kEperm = 1, kEsrch = 3, kEinval = 22, kSigkill = 9, kSigterm = 15;
  if (pid <= 0) return kEinval;
  shm::Hold hold(g_table->lock);
  Proc* const p = find(pid);
  if (!p || p->ended) return kEsrch;
  if (p == g_self || !may_signal(*p)) return kEperm;
  const bool clean = (p->dirty.flags & kTracked) && !p->dirty.by_self && !p->dirty.by_other;
  *signal = clean ? kSigkill : kSigterm;
  post(*p, *signal, {0, g_self->pid, g_self->cred.ruid, 0});
  return 0;
}

std::vector<Work> work() {
  std::vector<Work> out;
  shm::Hold hold(g_table->lock);
  for (const Proc& p : g_table->procs)
    if (p.pid > 1 && !p.ended && p.host_pid)
      out.push_back({p.pid, busy(p), p.memory_priority, p.memory_priority_at, p.path});
  return out;
}
int set_memory_priority(int32_t pid, int32_t priority) {
  constexpr int kEsrch = 3;
  const bool there = with(pid, [&](Proc& p) {
    if (p.memory_priority != priority) p.memory_priority_at = GetTickCount64();
    p.memory_priority = priority;
  });
  return there ? 0 : kEsrch;
}
bool end_for_memory(int32_t pid, bool even_busy) {
  constexpr int kSigkill = 9;
  shm::Hold hold(g_table->lock);
  Proc* const p = find(pid);
  if (!p || p->ended || (busy(*p) && !even_busy)) return false;
  post(*p, kSigkill, {});
  return true;
}

bool host_mem_available_bytes(uint64_t* out) {
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof status;
  if (!GlobalMemoryStatusEx(&status)) return false;
  *out = status.ullAvailPhys;
  return true;
}
MemoryPressure memory_pressure() {
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof status;
  if (!GlobalMemoryStatusEx(&status)) return {100, true, memory_budget::Bound::kIos};
  const auto [percent, bound] = memory_budget::left({mig::memsize(), g_table->memory_used.load(), status.ullTotalPhys, status.ullAvailPhys,
                                                     status.ullTotalPageFile, status.ullAvailPageFile});
  return {static_cast<int16_t>(percent), false, bound};
}
// Windows leaves all memory a process ever touched with it while the PC as a whole has some free.
// One that has done next to nothing for a while gives up what it does not use: its own pages are
// compressed, shared ones stay for the others, and what it needs again comes back page by page.
class Idle {
 public:
  void look(uint32_t host_pid, uint64_t cpu, uint64_t resident, uint64_t now) {
    Seen& s = seen_[host_pid];
    s.at = now;
    if (!s.since) s.since = now, s.cpu = cpu;
    if (now - s.since < kWindow) return;
    const bool quiet = cpu - s.cpu < kQuiet;
    s.since = now;
    s.cpu = cpu;
    if (!quiet || resident < kWorthwhile || budget_ <= 0) return;
    const HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host_pid);
    if (!process) return;
    if (SetProcessWorkingSetSize(process, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1))) --budget_;
    CloseHandle(process);
  }
  void next(uint64_t now) {
    budget_ = 6;
    std::erase_if(seen_, [now](const auto& e) { return e.second.at != now; });
  }

 private:
  static constexpr uint64_t kWindow = 20000, kQuiet = 50 * 10000, kWorthwhile = 24 << 20;  // ms, 100 ns, bytes
  struct Seen {
    uint64_t at, since, cpu;
  };
  std::unordered_map<uint32_t, Seen> seen_;
  int budget_ = 6;  // a second
};

// What the translator and the rest of ikernel use in each process. Looking takes a walk over its
// memory, so only a few have their turn each second, new ones first.
class Translator {
 public:
  uint64_t part_of(uint32_t host_pid, uint64_t bytes, uint64_t now) {
    Seen& s = seen_[host_pid];
    s.at = now;
    s.bytes = bytes;
    if (!s.looked) return static_cast<uint64_t>(bytes * usual_);
    // The program may have grown since, or both were compressed.
    return std::min(s.part, static_cast<uint64_t>(bytes * s.share));
  }
  void next(uint64_t now) {
    std::erase_if(seen_, [now](const auto& e) { return e.second.at != now; });
    std::vector<std::pair<uint64_t, uint32_t>> order;
    for (const auto& [host_pid, s] : seen_) order.emplace_back(s.looked, host_pid);
    const size_t turns = std::min<size_t>(order.size(), 6);
    std::partial_sort(order.begin(), order.begin() + static_cast<ptrdiff_t>(turns), order.end());
    for (size_t i = 0; i < turns; ++i) look(order[i].second, now);
    double all = 0, parts = 0;
    for (const auto& [host_pid, s] : seen_)
      if (s.looked) all += static_cast<double>(s.bytes), parts += static_cast<double>(s.bytes) * s.share;
    if (all > 0) usual_ = parts / all;
  }

 private:
  struct Seen {
    uint64_t at, looked, bytes, part;
    double share;
  };
  void look(uint32_t host_pid, uint64_t now) {
    Seen& s = seen_[host_pid];
    s.looked = now;
    const HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, host_pid);
    if (!process) return;
    constexpr uint64_t kHostPage = 0x1000;
    static PSAPI_WORKING_SET_EX_INFORMATION pages[2048];
    uint64_t part = 0;
    MEMORY_BASIC_INFORMATION region;
    for (uint64_t at = 0; VirtualQueryEx(process, reinterpret_cast<void*>(at), &region, sizeof region);) {
      const uint64_t end = reinterpret_cast<uint64_t>(region.BaseAddress) + region.RegionSize;
      // Files and what is shared are no process's own.
      if (region.State == MEM_COMMIT && region.Type != MEM_MAPPED)
        for (uint64_t page = reinterpret_cast<uint64_t>(region.BaseAddress); page < end;) {
          const auto n = static_cast<DWORD>(std::min<uint64_t>(std::size(pages), (end - page) / kHostPage));
          for (DWORD i = 0; i < n; ++i) pages[i].VirtualAddress = reinterpret_cast<void*>(page + i * kHostPage);
          if (!QueryWorkingSetEx(process, pages, n * sizeof *pages)) break;
          for (DWORD i = 0; i < n; ++i)
            if (pages[i].VirtualAttributes.Valid && !pages[i].VirtualAttributes.Shared) part += kHostPage;
          page += n * kHostPage;
        }
      at = end >= idw::guest_space::kLo && end < idw::guest_space::kHi ? idw::guest_space::kHi : end;
    }
    CloseHandle(process);
    s.part = part;
    s.share = s.bytes ? std::min(1.0, static_cast<double>(part) / static_cast<double>(s.bytes)) : 0;
  }
  std::unordered_map<uint32_t, Seen> seen_;
  double usual_ = 0;
};

// These answer every touch, or stand between the user and an application that starts.
bool always_ready(std::string_view path) {
  for (const std::string_view name : {"/SpringBoard", "/backboardd", "/launchd", "/runningboardd"})
    if (path.ends_with(name)) return true;
  return false;
}

void measure_memory() {
  static std::vector<uint8_t> buffer(1 << 20);
  ULONG size = 0;
  constexpr NTSTATUS kTooSmall = static_cast<NTSTATUS>(0xC0000004);
  NTSTATUS status;
  while ((status = NtQuerySystemInformation(SystemProcessInformation, buffer.data(), static_cast<ULONG>(buffer.size()), &size)) == kTooSmall)
    buffer.resize(size + (1 << 18));
  if (status) return;
  std::unordered_map<uint32_t, bool> ours;  // whether it may be asked to give memory up
  {
    shm::Hold hold(g_table->lock);
    for (const Proc& p : g_table->procs)
      if (p.pid && !p.ended && p.host_pid)
        ours[p.host_pid] = p.memory_priority <= kOutOfSight && !always_ready(p.path);
  }
  static Idle idle;
  static Translator translator;
  std::unordered_map<uint32_t, uint64_t> own;
  const uint64_t now = GetTickCount64();
  uint64_t used = 0, beside = 0;
  for (size_t at = 0;;) {
    const auto& p = *reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(buffer.data() + at);
    constexpr size_t kPrivateWorkingSet = 8;  // winternl.h does not name it
    uint64_t bytes;
    memcpy(&bytes, buffer.data() + at + kPrivateWorkingSet, sizeof bytes);
    const auto host_pid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p.UniqueProcessId));
    if (const auto it = ours.find(host_pid); it != ours.end()) {
      const uint64_t part = translator.part_of(host_pid, bytes, now);
      used += own[host_pid] = bytes - part;
      beside += part;
      constexpr size_t kUserTime = 0x28, kWorkingSet = 0x90;  // as above; the kernel's time follows the user's
      uint64_t times[2], resident;
      memcpy(&resident, buffer.data() + at + kWorkingSet, sizeof resident);
      memcpy(times, buffer.data() + at + kUserTime, sizeof times);
      if (it->second) idle.look(host_pid, times[0] + times[1], resident, now);
    }
    if (!p.NextEntryOffset) break;
    at += p.NextEntryOffset;
  }
  idle.next(now);
  translator.next(now);
  g_table->memory_used = used;
  g_table->translator_used = beside;
  shm::Hold hold(g_table->lock);
  for (Proc& p : g_table->procs)
    if (const auto it = p.pid ? own.find(p.host_pid) : own.end(); it != own.end()) {
      p.memory = std::max<uint64_t>(it->second, 1);
      p.memory_peak = std::max(p.memory_peak, p.memory);
    }
}
uint64_t translator_memory() { return g_table->translator_used.load(); }
bool own_memory(int32_t host_pid, uint64_t* bytes, uint64_t* peak) {
  if (host_pid <= 0) host_pid = static_cast<int32_t>(GetCurrentProcessId());
  shm::Hold hold(g_table->lock);
  for (const Proc& p : g_table->procs)
    if (p.pid && p.host_pid == static_cast<uint32_t>(host_pid) && p.memory) {
      *bytes = p.memory;
      *peak = p.memory_peak;
      return true;
    }
  return false;
}
uint64_t memory_left() {
  const uint64_t used = g_table->memory_used.load();
  // Of what the processes have to themselves, all together: as on a phone.
  const uint64_t limit = mig::memsize();
  return used < limit ? limit - used : 0;
}

}  // namespace idroid::proc
