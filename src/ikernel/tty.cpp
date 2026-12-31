// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/tty.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "base/log.h"
#include "ikernel/channels.h"
#include "ikernel/line_discipline.h"
#include "ikernel/path.h"
#include "ikernel/volumes.h"
#include "vm/guest_space.h"
#include "xnu/proc.h"
#include "xnu/shm.h"

namespace idw::ikernel::tty {
namespace {

namespace discipline = line_discipline;
namespace proc = idroid::proc;
namespace shm = idroid::shm;
namespace space = guest_space;
using files::File;
using files::Result;

constexpr int kEperm = 1, kEio = 5, kEnxio = 6, kEfault = 14, kEnotty = 25, kEagain = 35;
constexpr uint32_t kMost = 64;
constexpr uint32_t kMasterNumber = 15u << 24, kSlaveNumber = 16u << 24, kControllingNumber = 2u << 24;  // st_rdev
constexpr uint32_t kTtyGroup = 4;
constexpr uint32_t kAccessMode = 3, kNonBlock = 4, kAppend = 8;  // open()
constexpr int kSighup = 1, kSigcont = 19, kSigwinch = 28;

struct WindowSize {
  uint16_t rows, columns, width, height;
};

struct Terminal {
  bool used, unlocked;
  uint32_t generation;
  uint32_t slave;          // its end, kept while the master lives
  int32_t session, group;  // whose controlling terminal it is, and the group in front
  uint32_t uid;
  discipline::Termios termios;
  WindowSize window;
  shm::Lock lock;  // of the termios and the line
  discipline::Line line;
};
struct Table {
  shm::Lock lock;  // of which terminals are in use
  Terminal all[kMost];
};
Table* g_table;

// How a channel's end knows its terminal: the place, and which one at that place.
uint32_t id_of(uint32_t place) { return (g_table->all[place].generation << 8) | (place + 1); }
uint32_t place_of(uint32_t id) { return (id & 0xFF) - 1; }
Terminal* find(uint32_t id) {
  if (!id || place_of(id) >= kMost) return nullptr;
  Terminal& t = g_table->all[place_of(id)];
  return t.used && t.generation == id >> 8 ? &t : nullptr;
}

std::string slave_name(uint32_t place) {
  char name[32];
  snprintf(name, sizeof name, "/dev/ttys%03u", place);
  return name;
}
// The place a name stands for, kMost if it is no slave's name.
uint32_t named(const std::string& path) {
  if (path.size() != 12 || !path.starts_with("/dev/ttys")) return kMost;
  uint32_t n = 0;
  for (size_t i = 9; i < 12; ++i) {
    if (path[i] < '0' || path[i] > '9') return kMost;
    n = n * 10 + static_cast<uint32_t>(path[i] - '0');
  }
  return std::min(n, kMost);
}

// ttyname() reads /dev to find the name of a terminal: a slave is listed there while it exists.
void list(uint32_t place, bool there) {
  path::Resolved r;
  if (path::resolve(slave_name(place), false, &r)) return;
  if (!there) {
    DeleteFileW(r.host.c_str());
    return;
  }
  const HANDLE file = CreateFileW(r.host.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
}

files::FileRef file_on(uint32_t channel, uint32_t flags, const std::string& path) {
  auto file = std::make_shared<File>();
  file->kind = files::Kind::kChannel;
  file->channel = channel;
  file->flags = flags & (kAccessMode | kAppend | kNonBlock);
  file->guest_path = path;
  if (flags & kNonBlock) {
    channels::Options o = channels::options(channel);
    o.nonblocking = true;
    channels::set_options(channel, o);
  }
  return file;
}

int open_master(uint32_t flags, files::FileRef* out) {
  shm::Hold hold(g_table->lock);
  uint32_t place = 0;
  while (place < kMost && g_table->all[place].used) ++place;
  if (place == kMost) return kEnxio;
  uint32_t ids[2];
  if (const int error = channels::make_pair(channels::kLocal, channels::kStream, false, ids)) return error;
  Terminal& t = g_table->all[place];
  t.generation = (t.generation + 1) & 0xFFFFFF;
  t.used = true;
  t.unlocked = false;
  t.slave = ids[1];
  t.session = t.group = 0;
  t.uid = proc::cred().euid;
  t.termios = discipline::defaults();
  t.window = {};
  t.line.size = 0;
  channels::set_terminal(ids[0], id_of(place), true);
  channels::set_terminal(ids[1], id_of(place), false);
  channels::hold_for_parcel(ids[1]);  // there before anything opens it
  channels::release(ids[1]);
  list(place, true);
  *out = file_on(ids[0], flags, "/dev/ptmx");
  return 0;
}

// With the table's lock held.
int open_slave(uint32_t place, uint32_t flags, files::FileRef* out) {
  const Terminal& t = g_table->all[place];
  if (!t.used) return kEnxio;
  if (!t.unlocked) return kEagain;
  channels::hold_for_this(t.slave);
  *out = file_on(t.slave, flags, slave_name(place));
  return 0;
}

Result send(uint32_t end, const std::string& bytes, uint32_t flags) {
  uint64_t sent = 0;
  const int error = channels::send(end, bytes.data(), bytes.size(), {}, nullptr, flags | channels::kNoSignal, &sent);
  return {error, sent};
}

// What is typed, written to the master.
Result type_in(Terminal& t, const File& file, const char* data, uint32_t size) {
  constexpr uint32_t kAtOnce = 4096;
  uint32_t n = std::min(size, kAtOnce);
  if (channels::options(file.channel).nonblocking) {
    const uint32_t room = channels::info(file.channel).writable;
    if (n && !room) return {kEagain};
    n = std::min(n, room);
  }
  std::vector<discipline::Action> actions;
  int32_t group;
  uint32_t slave;
  {
    shm::Hold hold(t.lock);
    actions = discipline::type(t.termios, t.line, {data, n});
    group = t.group;
    slave = t.slave;
  }
  for (const discipline::Action& a : actions) {
    switch (a.kind) {
      case discipline::Action::kForProgram: send(file.channel, a.bytes, 0); break;
      case discipline::Action::kEndOfInput: channels::send_end_of_file(file.channel); break;
      case discipline::Action::kEcho: send(slave, a.bytes, channels::kDontWait); break;
      case discipline::Action::kSignal: proc::signal_group(group, a.signal); break;
    }
  }
  return {0, n};
}

// What a program writes to the slave.
Result write_out(Terminal& t, const File& file, const char* data, uint32_t size) {
  uint32_t n = size;
  if (channels::options(file.channel).nonblocking) {
    const uint32_t room = channels::info(file.channel).writable / 2;  // a newline becomes two bytes
    if (n && !room) return {kEagain};
    n = std::min(n, room);
  }
  std::string shown;
  {
    shm::Hold hold(t.lock);
    shown = discipline::output(t.termios, {data, n});
  }
  const Result r = send(file.channel, shown, 0);
  if (r.error == 32) return {kEio};  // EPIPE: the master is gone
  if (r.error && !r.value) return {r.error};
  return {0, r.value == shown.size() ? n : std::min<uint64_t>(n, r.value)};
}

Result read_line(Terminal& t, const File& file, void* memory, uint32_t size) {
  discipline::Termios termios;
  {
    shm::Hold hold(t.lock);
    termios = t.termios;
  }
  const uint32_t end = file.channel;
  channels::Received got;
  const auto give = [&] {
    if (!got.data.empty()) memcpy(memory, got.data.data(), got.data.size());
    return Result{0, got.data.size()};
  };
  if (!size) return {};
  if (termios.local & discipline::kCanonical) {
    // One line at most: look first how far the next one goes.
    if (const int error = channels::receive(end, size, channels::kPeek, &got)) return {error};
    size_t take = got.data.size();
    for (size_t i = 0; i < got.data.size(); ++i)
      if (got.data[i] == '\n') {
        take = i + 1;
        break;
      }
    // Nothing to see: the input has ended, and its mark is to be taken.
    if (const int error = channels::receive(end, take, channels::kDontWait, &got))
      return error == kEagain ? Result{} : Result{error};
    return give();
  }
  if (termios.cc[discipline::kMinimum]) {
    if (const int error = channels::receive(end, size, 0, &got)) return {error};
    return give();
  }
  // No least number of bytes: what there is within the time, in tenths of a second, which may be nothing.
  const ULONGLONG until = GetTickCount64() + termios.cc[discipline::kTime] * 100ull;
  for (;;) {
    const int error = channels::receive(end, size, channels::kDontWait, &got);
    if (!error) return give();
    if (error != kEagain) return {error};
    if (GetTickCount64() >= until) return {};
    Sleep(10);
  }
}

template <typename T>
Result give(uint64_t to, const T& value) {
  return {space::copy_out(to, &value, sizeof value) ? 0 : kEfault};
}

void forget_session(int32_t session) {
  for (Terminal& t : g_table->all)
    if (t.used && t.session == session) t.session = 0;
}

}  // namespace

void init() { shm::root(g_table); }

void boot(const std::wstring& root) {
  for (uint32_t place = 0; place < kMost; ++place) {
    const std::string name = slave_name(place);  // "/dev/ttysNNN"
    DeleteFileW((root + L"\\dev\\" + std::wstring(name.begin() + 5, name.end())).c_str());
  }
}

bool node(const std::string& path, Node* out) {
  if (path == "/dev/ptmx") *out = {kMasterNumber, 0, 0, 0666};
  else if (path == "/dev/tty") *out = {kControllingNumber, 0, 0, 0666};
  else {
    const uint32_t place = named(path);
    if (place == kMost || !g_table->all[place].used) return false;
    *out = {kSlaveNumber | place, g_table->all[place].uid, kTtyGroup, 0620};
  }
  return true;
}

int open(const std::string& path, uint32_t flags, files::FileRef* out) {
  if (path == "/dev/ptmx") return open_master(flags, out);
  shm::Hold hold(g_table->lock);
  if (path == "/dev/tty") {
    const int32_t session = proc::session_of_pid(proc::self_pid());
    for (uint32_t place = 0; place < kMost; ++place)
      if (g_table->all[place].used && g_table->all[place].session == session) return open_slave(place, flags, out);
    return kEnxio;
  }
  const uint32_t place = named(path);
  return place == kMost ? kEnxio : open_slave(place, flags, out);
}

bool transfer(File& file, void* memory, uint32_t size, bool write, Result* result) {
  bool master;
  const uint32_t id = channels::terminal_of(file.channel, &master);
  if (!id) return false;
  if (master && !write) return false;  // what the program printed, as it comes
  Terminal* const t = find(id);
  if (!t) {
    *result = write ? Result{kEio} : Result{};
    return true;
  }
  const char* const data = static_cast<const char*>(memory);
  *result = master ? type_in(*t, file, data, size) : write ? write_out(*t, file, data, size) : read_line(*t, file, memory, size);
  return true;
}

bool control(File& file, uint32_t request, uint64_t argument, Result* result) {
  bool master;
  const uint32_t id = channels::terminal_of(file.channel, &master);
  if (!id) return false;
  Terminal* const t = find(id);
  if (!t) {
    *result = {kEnotty};
    return true;
  }
  const uint32_t place = place_of(id);
  switch (request) {
    case 0x40487413: {  // TIOCGETA
      shm::Hold hold(t->lock);
      *result = give(argument, t->termios);
      return true;
    }
    case 0x80487414: case 0x80487415: case 0x80487416: {  // TIOCSETA, after the output, and without the input
      discipline::Termios next;
      if (!space::copy_in(&next, argument, sizeof next)) {
        *result = {kEfault};
        return true;
      }
      std::string typed;  // a line that was begun goes to the program when lines end to matter
      {
        shm::Hold hold(t->lock);
        if (request == 0x80487416) t->line.size = 0;
        if ((t->termios.local & discipline::kCanonical) && !(next.local & discipline::kCanonical) && t->line.size) {
          typed.assign(t->line.bytes, t->line.size);
          t->line.size = 0;
        }
        t->termios = next;
      }
      if (!typed.empty()) {
        // Through the master's end, the peer of the slave's.
        if (const uint32_t master_end = channels::peer_of_end(t->slave)) send(master_end, typed, channels::kDontWait);
      }
      *result = {};
      return true;
    }
    case 0x40087468: *result = give(argument, t->window); return true;  // TIOCGWINSZ
    case 0x80087467: {                                                  // TIOCSWINSZ
      WindowSize next;
      if (!space::copy_in(&next, argument, sizeof next)) {
        *result = {kEfault};
        return true;
      }
      const bool other = memcmp(&next, &t->window, sizeof next) != 0;
      t->window = next;
      if (other && t->group) proc::signal_group(t->group, kSigwinch);
      *result = {};
      return true;
    }
    case 0x20007461: {  // TIOCSCTTY
      const int32_t self = proc::self_pid(), session = proc::session_of_pid(self);
      if (session != self) {
        *result = {kEperm};
        return true;
      }
      shm::Hold hold(g_table->lock);
      forget_session(session);
      t->session = session;
      t->group = proc::group_of_pid(self);
      *result = {};
      return true;
    }
    case 0x20007471: {  // TIOCNOTTY
      if (t->session == proc::session_of_pid(proc::self_pid())) t->session = 0;
      *result = {};
      return true;
    }
    case 0x40047477: *result = give(argument, t->group); return true;    // TIOCGPGRP
    case 0x40047463: *result = give(argument, t->session); return true;  // TIOCGSID
    case 0x80047476: {                                                  // TIOCSPGRP
      int32_t group;
      if (!space::copy_in(&group, argument, sizeof group)) *result = {kEfault};
      else t->group = group, *result = {};
      return true;
    }
    case 0x40047473: *result = give(argument, int32_t{0}); return true;  // TIOCOUTQ: all is on its way
    case 0x4004667A: *result = give(argument, int32_t{3}); return true;  // FIODTYPE: D_TTY
    case 0x4004741A: *result = give(argument, int32_t{0}); return true;  // TIOCGETD: the ordinary discipline
    case 0x8004741B: *result = {}; return true;                          // TIOCSETD
    case 0x80047410: {                                                  // TIOCFLUSH
      shm::Hold hold(t->lock);
      t->line.size = 0;
      *result = {};
      return true;
    }
    case 0x2000745E: case 0x2000740D: case 0x2000740E: case 0x2000746E: case 0x2000746F:
    case 0x80047470:  // TIOCDRAIN, TIOCEXCL, TIOCNXCL, TIOCSTOP, TIOCSTART, TIOCPKT
      *result = {};
      return true;
    default: break;
  }
  if (master) {
    switch (request) {
      case 0x20007454:  // TIOCPTYGRANT
        t->uid = proc::cred().euid;
        *result = {};
        return true;
      case 0x20007452:  // TIOCPTYUNLK
        t->unlocked = true;
        *result = {};
        return true;
      case 0x40807453: {  // TIOCPTYGNAME
        char name[128] = {};
        snprintf(name, sizeof name, "%s", slave_name(place).c_str());
        *result = give(argument, name);
        return true;
      }
      default: break;
    }
  }
  if (((request >> 8) & 0xFF) != 't') return false;  // of any channel: FIONBIO, FIONREAD
  logf("ikernel: missing ioctl %#x of a terminal", request);
  *result = {kEnotty};
  return true;
}

bool describe(const File& file, FileInfo* out) {
  bool master;
  const uint32_t id = channels::terminal_of(file.channel, &master);
  if (!id) return false;
  const uint32_t place = place_of(id);
  const Terminal* const t = find(id);
  *out = {};
  out->mode = kModeCharacter | (master ? 0666 : 0620);
  out->special = static_cast<int32_t>((master ? kMasterNumber : kSlaveNumber) | place);
  out->device = volumes::of("/dev/tty").device;
  out->inode = 0x400 + place * 2 + master;
  out->uid = t ? t->uid : 0;
  out->gid = kTtyGroup;
  return true;
}

bool controlling(int32_t session, uint32_t* number, int32_t* group) {
  for (uint32_t place = 0; place < kMost; ++place) {
    const Terminal& t = g_table->all[place];
    if (!t.used || !session || t.session != session) continue;
    *number = kSlaveNumber | place;
    *group = t.group;
    return true;
  }
  return false;
}

void master_closed(uint32_t terminal) {
  uint32_t slave;
  int32_t session, group;
  {
    shm::Hold hold(g_table->lock);
    Terminal* const t = find(terminal);
    if (!t) return;
    slave = t->slave;
    session = t->session;
    group = t->group;
    t->used = false;
    list(place_of(terminal), false);
  }
  // The line is hung up.
  if (session && group > 0) {
    proc::signal_group(group, kSighup);
    proc::signal_group(group, kSigcont);
  }
  if (session && session != group) proc::send_signal(session, kSighup, {});
  channels::release_from_parcel(slave);
}

}  // namespace idw::ikernel::tty
