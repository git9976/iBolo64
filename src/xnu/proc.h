// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's processes, in a table that all of them share. The names are those of iDroid's
// kernel/proc.h.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "memory_budget.h"

namespace idroid::proc {

inline constexpr uint32_t kNoPersona = 0xFFFFFFFFu;

// In every process, after shm::init(). The session's first one, which runs no guest itself, makes
// the table and an entry with the id `pid` for the first guest.
void init(int32_t pid);
// The calling process runs guest process `pid` from now on.
void attach(int32_t pid);

int32_t self_pid();
int32_t parent_pid();
bool parent_of_pid(int32_t pid, int32_t* parent);
std::vector<int32_t> pids();
int64_t start_time_of_pid(int32_t pid);  // microseconds since 1970, 0: no such process
// Process group and session.
int32_t group_of_pid(int32_t pid);  // -1: no such process
int32_t session_of_pid(int32_t pid);
int set_group(int32_t pid, int32_t group);  // 0 or a Darwin errno
int new_session();
int32_t host_pid_of(int32_t pid);  // -1: no such process
int task_of_pid(int32_t pid);      // its index in the IPC layer, -1: no such process

// fork(): the parent reserves the child's entry, a copy of its own. Returns the child's process
// id, 0 when the table is full. The parent then either cancels it or tells the child's Windows
// process id; the child takes it over. A child that starts another program gets no Mach memory state.
int32_t fork_begin(bool same_program = true);
void fork_failed(int32_t child);
void fork_started(int32_t child, uint32_t host_pid);
void fork_child(int32_t child);
// What posix_spawn() changes in a process before its program starts.
struct SpawnChanges {
  int32_t group = -1;  // -1: none, 0: one of its own
  bool new_session = false, suspended = false;
  uint32_t persona[4] = {kNoPersona};  // id, flags, uid, gid
  uint64_t coalition[2] = {};          // 0: as they are
  int32_t asid = 0;
  std::string path, container;
  bool sandboxed = false;
};
int change(int32_t pid, const SpawnChanges& changes);  // 0 or a Darwin errno
void image_started();  // a process has replaced its program

// Suspension of whole processes: the low bits count, the top bit is a stop signal's. Threads wait
// while the word is not 0.
inline constexpr uint32_t kStoppedBySignal = 1u << 31;
std::atomic<uint32_t>& suspension();
int suspend(int32_t pid, bool on);
void stop_by_signal(int signal);
// Ends of processes. An ended one keeps its entry until its parent has asked for its status, in
// the form of wait4(). exited() is for the process itself, with all its other threads stopped.
void exited(int32_t status);
struct Ended {
  int32_t pid;  // 0: none yet
  int32_t status;
};
// Takes a child of this process that has ended: `which` as wait4() has it. False: there is no such
// child at all.
bool reap(int32_t which, bool keep, Ended* out);
// Looks for children that were ended from outside. False when there are no children.
bool check_children();
// A Windows process has ended: marks the guest process that it ran as killed.
void host_process_ended(uint32_t host_pid);
bool ended(int32_t pid, int32_t* status);

// Signals sent to processes. A process takes its own pending ones; its events word moves when
// one comes in.
struct SignalInfo {
  int32_t code, pid;
  uint32_t uid;
  int32_t status;
};
int kill(int32_t which, int signal);           // as kill() has it: 0 or a Darwin errno
void send_signal(int32_t pid, int signal, const SignalInfo& info);
std::atomic<uint32_t>& pending_signals();      // bit 0 is signal 1
bool take_signal(int signal, SignalInfo* out);  // false: another thread was faster
// The signals this process ignores by its own choice, and whether its children leave no zombies.
void set_ignored(uint32_t signals, bool no_zombies);

// What EVFILT_PROC and EVFILT_SIGNAL follow. The word moves with events this process watches and
// with those of its children.
std::atomic<uint32_t>* events_word();
struct ExitWatch;  // not needed: ends are remembered for a while
inline void unwatch_exit(ExitWatch*) {}
struct EventState {
  int32_t pid;
  ExitWatch* watch;
  uint32_t execs, forks;
  int32_t status;
  bool found, exited;
};
void event_states(EventState* states, int n);
bool watch_proc(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status, ExitWatch** watch);
void unwatch_proc(int32_t pid);
uint32_t signal_posts(int32_t pid, int signal);
void signal_posts_all(int32_t pid, uint32_t (&out)[32]);
void set_signal_watched(bool on);
uint32_t watch_signal(int32_t signal);

struct Cred {
  uint32_t ruid, euid, svuid, rgid, egid, svgid;
  uint32_t ngroups;
  uint32_t groups[16];
  bool changed;  // issetugid()
};
Cred& cred();
bool cred_of_pid(int32_t pid, Cred* out);
int32_t asid();  // the audit session
int32_t asid_of_pid(int32_t pid);  // 0: no such process
void set_asid(int32_t session);

uint32_t persona();  // this process's, without a lock
uint32_t persona_of_pid(int32_t pid);

struct Info {
  int32_t pid, parent, group, session;
  int64_t started;  // microseconds since 1970
  Cred cred;
  bool ended;
  char name[17];
};
std::vector<Info> all();
bool info_of(int32_t pid, Info* out);
// The program's arguments, each with its zero byte; a long list is cut.
void set_arguments(const std::vector<std::string>& arguments);
bool arguments_of(int32_t pid, int32_t* count, std::string* list);

// Sandboxes. An app's data lies in its container: a guest path, empty when it has none. One that
// was offered to a process becomes its own when it accepts.
void set_sandboxed(int32_t pid);
bool sandboxed(int32_t pid);  // 0: the caller, here and below
bool set_container(int32_t pid, const std::string& path);
std::string container_of_pid(int32_t pid);
void offer_container(int32_t pid, const std::string& path);
bool accept_container(const std::string& path);  // false: it has another one

// The program's guest path.
void set_path(const std::string& path);
std::string path_of_pid(int32_t pid);  // empty: no such process

// The coalitions a process belongs to: resources and jetsam.
void coalition_of_pid(int32_t pid, uint64_t out[2]);

void set_dyld_info(uint64_t address, uint64_t size);
bool dyld_info_of_pid(int32_t pid, uint64_t* address, uint64_t* size);

bool task_role_of_pid(int32_t pid, int32_t* role);
bool set_task_role_of_pid(int32_t pid, int32_t role);
struct TaskSuppressionPolicy {
  int32_t active, lowpri_cpu, timer_throttle, disk_throttle, throughput_qos, suppressed_cpu, background_sockets;
};
bool task_suppression_of_pid(int32_t pid, TaskSuppressionPolicy* out);
bool set_task_suppression_of_pid(int32_t pid, const TaskSuppressionPolicy& policy);
int task_suspend_resume(int task, bool suspend);

// What a process says of its work, for proc_track_dirty() and the like: libxpc marks a daemon dirty
// while it has a request to answer. PROC_DIRTYCONTROL_*; 0 or a Darwin errno.
int dirty_control(int32_t pid, uint32_t flavor, uint32_t argument, uint32_t* answer);
// proc_terminate(), with which launchd ends a service: SIGKILL for a tracked process without work,
// else SIGTERM. Tells which; 0 or a Darwin errno.
int terminate(int32_t pid, int* signal);
struct Work {
  int32_t pid;
  bool busy;  // or was a moment ago
  int32_t priority;      // for memory, as runningboardd gave it: the lowest goes first; -1: none given
  uint64_t priority_at;  // GetTickCount64()
  std::string path;
};
int set_memory_priority(int32_t pid, int32_t priority);  // 0 or a Darwin errno
std::vector<Work> work();  // of all processes but the first
// Ends a process as by SIGKILL, unless it has got work meanwhile.
bool end_for_memory(int32_t pid, bool even_busy);

struct MemoryPressure {
  int16_t level;  // percent of memory available
  bool incomplete;
  memory_budget::Bound bound;
};
// Of what iOS may use: what is left of it, or what the computer can still give (see memory_budget.h).
MemoryPressure memory_pressure();
void measure_memory();   // what the processes use, for the two around this; now and then, by the host
uint64_t memory_left();  // of what iOS may use
uint64_t translator_memory();  // what the processes use beside, together
// What a process has to itself, without the translator. False before it was measured.
bool own_memory(int32_t host_pid, uint64_t* bytes, uint64_t* peak);  // 0: this process
bool host_mem_available_bytes(uint64_t* out);

}  // namespace idroid::proc
