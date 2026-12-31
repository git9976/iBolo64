// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/channels.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <iterator>
#include <map>
#include <utility>

#include "ikernel/commpage.h"
#include "ikernel/parcels.h"
#include "ikernel/tty.h"
#include "kernel/ipc.h"
#include "xnu/proc.h"
#include "xnu/shm.h"
#include "xnu/threads.h"

namespace idw::ikernel::channels {
namespace {

namespace ipc = idroid::ipc;
namespace net = internet;
namespace proc = idroid::proc;
namespace shm = idroid::shm;

constexpr int kEintr = 4, kEinval = 22, kEnfile = 23, kEagain = 35, kEmsgsize = 40, kEprototype = 41,
              kEprotonosupport = 43, kEopnotsupp = 102, kEafnosupport = 47, kEnetunreach = 51, kEconnreset = 54,
              kEnobufs = 55, kEinprogress = 36, kEalready = 37, kEaddrinuse = 48, kEaddrnotavail = 49, kEisconn = 56, kEnotconn = 57, kEconnrefused = 61, kEpipe = 32, kEdestaddrreq = 39;
constexpr uint32_t kMaxEnds = 16384;
constexpr uint32_t kDefaultSize = 128 * 1024, kPipeSize = 64 * 1024, kAtomic = 512;
constexpr size_t kMaxName = 128, kMaxParcels = 254;

struct Name {
  uint32_t size;
  char bytes[kMaxName];
  void set(const std::string& s) {
    size = static_cast<uint32_t>(std::min(s.size(), sizeof bytes));
    memcpy(bytes, s.data(), size);
  }
  std::string get() const { return {bytes, size}; }
};

struct Message {
  Message* next;
  uint32_t size, taken, room;
  bool end_of_file;  // of a terminal: the reader gets nothing, once
  uint32_t parcel_count;
  uint32_t parcels[kMaxParcels];
  Name from;
  uint8_t data[];
};

struct End {
  std::atomic<uint32_t> word;  // moves with every change
  uint32_t id, peer;
  uint64_t serial;
  int32_t domain, type, protocol;
  bool pipe, listening, connecting, connected, ended;  // ended: it was connected
  bool read_shut, write_shut;
  Message *first, *last;
  uint32_t bytes;
  uint64_t arrivals, departures;
  // Of a listening socket: ends that wait to be accepted, linked by next_waiting.
  uint32_t backlog, waiting, first_waiting, last_waiting, next_waiting;
  uint32_t blocked_on;  // the datagram socket a sender waits for
  int32_t error;
  Name name, peer_name;
  bool bound;
  Place place;
  net::Endpoint local, remote;  // of an Internet socket
  uint32_t line;                // its line, if it has one
  bool is_line, queued;         // a line, and among those that have changed
  Host host;                    // whose line
  uint32_t next_changed;
  Peer owner, peer_owner;
  Options options;
  uint32_t parcels;  // that carry it, and 1 while it waits to be accepted
  uint32_t shares;
  uint32_t terminal;  // the one it is an end of, or 0
  bool master, opened;  // which end; a slave's has had a holder
  uint16_t share[ipc::kMaxTasks];
  uint32_t watchers[ipc::kMaxTasks / 32];
};

struct Table {
  shm::Lock lock;
  uint32_t top;
  uint64_t serial;
  uint32_t next_port;
  struct Lines {
    bool online;
    uint32_t first_changed;
    std::atomic<uint32_t> bell;  // moves when another one has changed
  } lines[static_cast<int>(Host::kCount)];
  End* ends[kMaxEnds];
};
Table* g_table;
Table::Lines& lines_of(Host host) { return g_table->lines[static_cast<int>(host)]; }

// The shares of this process, which has its task to itself except during exec.
SRWLOCK g_lock = SRWLOCK_INIT;
std::map<uint32_t, uint32_t> g_own;

void own(uint32_t id, int change) {
  AcquireSRWLockExclusive(&g_lock);
  if (!(g_own[id] += static_cast<uint32_t>(change))) g_own.erase(id);
  ReleaseSRWLockExclusive(&g_lock);
}

// The table's lock. What must not happen under it happens at the end.
struct Hold {
  Hold() { g_table->lock.lock(); }
  ~Hold() {
    g_table->lock.unlock();
    for (const uint32_t parcel : dropped) parcels::drop(parcel);
    for (const uint32_t terminal : hung_up) tty::master_closed(terminal);
  }
  Hold(const Hold&) = delete;
  std::vector<uint32_t> dropped, hung_up;
};

// Everything below runs with the lock held, up to the end of this namespace.

End& at(uint32_t id) { return *g_table->ends[id]; }
End* peer_of(const End& e) { return e.peer ? g_table->ends[e.peer] : nullptr; }
bool by_message(const End& e) { return e.type == kDatagram || e.type == kRaw; }
bool of_internet(const End& e) { return e.domain == kInternet || e.domain == kInternet6; }

void changed(End& e) {
  e.word.fetch_add(1);
  shm::futex_wake_all(&e.word);
  for (uint32_t i = 0; i < std::size(e.watchers); ++i)
    for (uint32_t bits = e.watchers[i]; bits; bits &= bits - 1)
      idroid::fd_events::changed(static_cast<int>(i * 32 + static_cast<uint32_t>(__builtin_ctz(bits))));
  if (!e.is_line || e.queued) return;
  e.queued = true;
  Table::Lines& lines = lines_of(e.host);
  e.next_changed = std::exchange(lines.first_changed, e.id);
  lines.bell.fetch_add(1);
  shm::futex_wake_all(&lines.bell);
}

template <typename F>
void each(F f) {
  for (uint32_t id = 1; id < g_table->top; ++id)
    if (End* const e = g_table->ends[id]) f(*e);
}

End* add(int domain, int type, int protocol) {
  uint32_t id = 1;
  while (id < g_table->top && g_table->ends[id]) ++id;
  if (id >= kMaxEnds) return nullptr;
  End* const e = shm::make<End>();
  if (!e) return nullptr;
  g_table->top = std::max(g_table->top, id + 1);
  g_table->ends[id] = e;
  e->id = id;
  e->serial = ++g_table->serial;
  e->domain = domain;
  e->type = type;
  e->protocol = protocol;
  e->options.send_size = e->options.receive_size = kDefaultSize;
  e->options.send_low = 2048;
  e->options.receive_low = 1;
  const proc::Cred& cred = proc::cred();
  e->owner = {proc::self_pid(), cred.euid, cred.egid, cred.ruid, cred.rgid};
  return e;
}

void share(End& e, int task) {
  ++e.share[task];
  ++e.shares;
}

void join(End& a, End& b) {
  a.peer = b.id;
  b.peer = a.id;
  a.connected = b.connected = true;
  a.peer_owner = b.owner;
  b.peer_owner = a.owner;
  a.peer_name = b.name;
  b.peer_name = a.name;
}

void drop_messages(End& e, Hold& hold) {
  while (Message* const m = e.first) {
    e.first = m->next;
    hold.dropped.insert(hold.dropped.end(), m->parcels, m->parcels + m->parcel_count);
    shm::free(m);
  }
  e.last = nullptr;
  e.bytes = 0;
}

void part(End& e, int error) {
  e.peer = 0;
  e.connected = e.connecting = false;
  e.ended = true;
  if (error) e.error = error;
  changed(e);
}

void close_if_unused(End& e, Hold& hold) {
  if (e.shares || e.parcels) return;
  const uint32_t id = e.id;
  g_table->ends[id] = nullptr;
  if (e.queued) {
    uint32_t* link = &lines_of(e.host).first_changed;
    while (*link != id) link = &at(*link).next_changed;
    *link = e.next_changed;
  }
  for (uint32_t w = e.first_waiting; w;) {
    End& waiting = at(w);
    w = waiting.next_waiting;
    waiting.parcels = 0;
    close_if_unused(waiting, hold);
  }
  if (by_message(e)) {
    each([&](End& other) {
      if (other.peer == id) part(other, kEconnreset);
      else if (other.blocked_on == id) changed(other);
    });
  } else if (End* const peer = peer_of(e)) {
    // Data that was never read tells the sender so.
    part(*peer, e.first && !e.pipe && !e.terminal ? kEconnreset : 0);
  }
  if (e.terminal && e.master) hold.hung_up.push_back(e.terminal);
  drop_messages(e, hold);
  shm::free(&e);
}

// A terminal's slave that nothing has open any more: the master reads to the end.
void unheld(End& e) {
  if (!e.terminal || e.master || !e.opened || e.shares) return;
  e.write_shut = true;
  if (End* const peer = peer_of(e)) changed(*peer);
}

uint32_t room_of(const End& e) { return e.options.receive_size - std::min(e.bytes, e.options.receive_size); }
bool readable(const End& e) {
  return e.listening ? e.waiting != 0 : e.first || e.read_shut || (e.ended && !by_message(e)) || e.error;
}
uint32_t write_room(const End& e) {
  if (e.domain != kLocal && by_message(e)) return e.options.send_size;
  const End* const peer = peer_of(e);
  return peer ? room_of(*peer) : by_message(e) ? e.options.send_size : 0;
}

// Adds to what an end has to read. False when out of memory.
bool append(End& to, const uint8_t* data, uint32_t size, const Name& from, const std::vector<uint32_t>& parcels) {
  Message* const last = to.last;
  const bool whole = by_message(to);
  if (!whole && parcels.empty() && last && !last->parcel_count && last->room - last->size >= size) {
    memcpy(last->data + last->size, data, size);
    last->size += size;
  } else {
    constexpr uint32_t kLeast = 1024;
    const uint32_t capacity = whole ? size : std::max(size, kLeast);
    auto* const m = static_cast<Message*>(shm::alloc_raw(sizeof(Message) + capacity));
    if (!m) return false;
    m->next = nullptr;
    m->size = size;
    m->taken = 0;
    m->room = capacity;
    m->end_of_file = false;
    m->parcel_count = static_cast<uint32_t>(parcels.size());
    std::copy(parcels.begin(), parcels.end(), m->parcels);
    m->from = from;
    if (size) memcpy(m->data, data, size);
    (last ? last->next : to.first) = m;
    to.last = m;
  }
  to.bytes += size;
  ++to.arrivals;
  changed(to);
  return true;
}

End* bound_at(const Place& place) {
  End* found = nullptr;
  each([&](End& e) {
    if (e.bound && e.place.device == place.device && e.place.inode == place.inode) found = &e;
  });
  return found;
}

// A connection of `e` waits to be accepted from now on.
int queue_connection(End& e, End& to, End** made) {
  if (!to.listening || to.waiting >= to.backlog) return kEconnrefused;
  End* const server = add(to.domain, to.type, to.protocol);
  if (!server) return kEnfile;
  server->name = to.name;
  server->owner = to.owner;
  server->options = to.options;
  server->options.nonblocking = false;
  server->parcels = 1;
  join(e, *server);
  if (to.last_waiting) at(to.last_waiting).next_waiting = server->id;
  else to.first_waiting = server->id;
  to.last_waiting = server->id;
  ++to.waiting;
  ++to.arrivals;
  *made = server;
  return 0;
}

// ---- Internet sockets ----

Name name_of(int domain, const net::Endpoint& endpoint) {
  Name name;
  name.set(net::format(domain, endpoint));
  return name;
}
void set_local(End& e, const net::Endpoint& local) {
  e.local = local;
  e.name = name_of(e.domain, local);
}
bool can_reach(const End& e) {
  constexpr int kUdp = 17;
  return e.type == kStream || (e.type == kDatagram && (!e.protocol || e.protocol == kUdp));
}

uint16_t free_port(int type) {
  constexpr uint32_t kFirst = 49152, kCount = 16384;
  for (uint32_t i = 0; i < kCount; ++i) {
    const auto port = static_cast<uint16_t>(kFirst + g_table->next_port++ % kCount);
    bool used = false;
    each([&](const End& e) { used |= of_internet(e) && e.type == type && e.local.port == port; });
    if (!used) return port;
  }
  return 0;
}

bool is_taken(const End& e, const net::Endpoint& local) {
  constexpr uint32_t kReuseAddress = 4, kReusePort = 0x200;
  bool taken = false;
  each([&](const End& other) {
    if (&other == &e || !of_internet(other) || other.type != e.type || other.local.port != local.port) return;
    if (other.local.ip && local.ip && other.local.ip != local.ip) return;
    if (other.connected || other.connecting || other.ended) return;
    const uint32_t both = e.options.flags & other.options.flags;
    taken |= !(both & (e.type == kDatagram ? kReuseAddress | kReusePort : kReusePort));
  });
  return taken;
}

// Who on this machine gets what `from` sends to `to`.
End* internet_end(int type, const net::Endpoint& to, const net::Endpoint& from) {
  End* found = nullptr;
  int best = 0;
  each([&](End& e) {
    if (!of_internet(e) || e.is_line || e.type != type || e.local.port != to.port || (e.local.ip && e.local.ip != to.ip)) return;
    if (type == kStream && !e.listening) return;
    const bool theirs = e.connected && e.remote.ip == from.ip && e.remote.port == from.port;
    if (e.connected && !theirs) return;
    const int match = theirs ? 3 : e.local.ip ? 2 : 1;
    if (match > best) best = match, found = &e;
  });
  return found;
}

End* open_line(End& e, const net::Endpoint& to) {
  if (!lines_of(Host::kNetwork).online) return nullptr;
  constexpr uint32_t kRoom = 512 * 1024;
  End* const line = add(kInternet, e.type, 0);
  if (!line) return nullptr;
  line->is_line = true;
  line->parcels = 1;  // the host's
  line->options.receive_size = kRoom;
  line->remote = to;
  line->peer = e.id;
  e.line = line->id;
  if (e.type == kStream) e.peer = line->id;
  changed(*line);
  return line;
}

int send_datagram(End& e, const uint8_t* data, size_t size, const Destination* given) {
  constexpr size_t kMost = 65507;
  net::Endpoint to = e.remote;
  if (given) {
    if (e.connected) return kEisconn;
    if (!net::parse(given->address, &to)) return kEnetunreach;
  } else if (!e.connected) {
    return kEdestaddrreq;
  }
  if (!can_reach(e)) return kEnetunreach;
  if (!to.port) return kEaddrnotavail;
  if (size > std::min<size_t>(kMost, e.options.send_size)) return kEmsgsize;
  if (!e.name.size) set_local(e, {0, free_port(e.type)});
  if (net::is_group(to.ip)) return 0;  // nobody else is on this network
  const auto n = static_cast<uint32_t>(size);
  if (net::is_local(to.ip)) {
    if (!to.ip) to.ip = net::kLoopback;
    const net::Endpoint from{e.local.ip ? e.local.ip : to.ip, e.local.port};
    End* const receiver = internet_end(e.type, to, from);
    if (!receiver && e.connected) {
      e.error = kEconnrefused;
      changed(e);
    }
    if (!receiver || receiver->read_shut || room_of(*receiver) < n) return 0;  // lost
    return append(*receiver, data, n, name_of(receiver->domain, from), {}) ? 0 : kEnobufs;
  }
  End* const line = e.line ? &at(e.line) : open_line(e, to);
  if (!line) return kEnetunreach;
  if (room_of(*line) < n) return 0;
  return append(*line, data, n, name_of(kInternet, to), {}) ? 0 : kEnobufs;
}

// What is written to /dev/bpf. Only the router and the DNS server are on this network, and all they
// have to say at this level is where they are.
int answer_packet(End& e, const uint8_t* data, size_t size) {
  constexpr size_t kFrame = 42, kHeader = 18, kLargest = 1514;
  constexpr uint8_t kArpRequest[] = {8, 6, 0, 1, 8, 0, 6, 4, 0, 1};
  if (size > kLargest) return kEmsgsize;
  if (size < kFrame || memcmp(data + 12, kArpRequest, sizeof kArpRequest)) return 0;
  const uint8_t* const sender = data + 22;  // hardware address and IP address
  const uint8_t* const wanted = data + 38;
  const uint32_t ip = net::address(wanted[0], wanted[1], wanted[2], wanted[3]);
  if (ip != net::kRouter && ip != net::kResolver) return 0;
  const uint8_t theirs[6] = {0x52, 0x55, wanted[0], wanted[1], wanted[2], wanted[3]};
  // struct bpf_hdr: the time, the size that was kept, the real one, where the packet starts
  uint8_t out[kHeader + kFrame] = {};
  const uint32_t head[4] = {static_cast<uint32_t>(time(nullptr)), 0, kFrame, kFrame};
  memcpy(out, head, sizeof head);
  out[16] = kHeader;
  uint8_t* const frame = out + kHeader;
  memcpy(frame, sender, 6);
  memcpy(frame + 6, theirs, 6);
  memcpy(frame + 12, kArpRequest, sizeof kArpRequest);
  frame[21] = 2;  // a reply
  memcpy(frame + 22, theirs, 6);
  memcpy(frame + 28, wanted, 4);
  memcpy(frame + 32, sender, 10);
  if (room_of(e) < sizeof out) return 0;
  return append(e, out, sizeof out, {}, {}) ? 0 : kEnobufs;
}

// 0: connected, or on the way there.
int connect_internet(End& e, const std::string& address) {
  net::Endpoint to;
  if (e.listening) return kEopnotsupp;
  if (e.type == kStream && (e.connecting || e.connected || e.ended)) return e.connecting ? kEalready : e.connected ? kEisconn : kEinval;
  if (address[1] != kInternet && address[1] != kInternet6) return kEafnosupport;
  if (!net::parse(address, &to) || !can_reach(e)) return kEnetunreach;
  if (!to.port) return kEaddrnotavail;
  if (!to.ip) to.ip = net::kLoopback;
  const bool local = net::is_local(to.ip);
  set_local(e, {e.local.ip ? e.local.ip : local ? to.ip : net::kSelf, e.local.port ? e.local.port : free_port(e.type)});
  if (e.type == kStream && local) {
    End* const listener = internet_end(e.type, to, e.local);
    End* server;
    if (!listener) return kEconnrefused;
    if (const int error = queue_connection(e, *listener, &server)) return error;
    server->remote = e.local;
    server->peer_name = name_of(server->domain, e.local);
    set_local(*server, to);
    changed(*listener);
  } else if (e.type == kStream) {
    if (net::is_group(to.ip) || !open_line(e, to)) return kEnetunreach;
    e.connecting = true;
  } else {
    e.connected = true;
    e.error = 0;
  }
  e.remote = to;
  e.peer_name = name_of(e.domain, to);
  changed(e);
  return 0;
}

// Routes are the host's. Who asks for another one is told that it is done.
int answer_route(End& e, const uint8_t* data, size_t size) {
  constexpr size_t kHeader = 92;
  constexpr uint8_t kVersion = 5, kDone = 0x40;
  if (size < kHeader || size > UINT16_MAX || static_cast<size_t>(data[0] | data[1] << 8) != size || data[2] != kVersion) return kEinval;
  std::vector<uint8_t> answer(data, data + size);
  const int32_t pid = proc::self_pid();
  answer[8] |= kDone;
  memcpy(&answer[16], &pid, sizeof pid);
  memset(&answer[24], 0, 4);  // no error
  if (room_of(e) < size) return kEnobufs;
  return append(e, answer.data(), static_cast<uint32_t>(size), {}, {}) ? 0 : kEnobufs;
}

}  // namespace

namespace {

// Sleeps until the end has changed since `seen`. 0, or why the call is over.
int sleep(End& e, uint32_t seen, int64_t limit, uint64_t start) {
  int64_t left = -1;
  if (limit) {
    left = limit - static_cast<int64_t>((commpage::absolute_time() - start) * 125 / 3);
    if (left <= 0) return kEagain;
  }
  idroid::threads::BlockingGuard blocking;
  bool interrupted = false;
  const bool woken = shm::wait(&e.word, seen, left, &interrupted);
  if (interrupted && e.word.load() == seen) return kEintr;
  return woken || !limit || e.word.load() != seen ? 0 : kEagain;
}

}  // namespace

void init() { shm::root(g_table); }

int make(int domain, int type, int protocol, uint32_t* id) {
  switch (domain) {
    case kLocal: if (type != kStream && type != kDatagram) return kEprotonosupport; break;
    case kInternet: case kInternet6: if (type < kStream || type > kRaw) return kEprototype; break;
    case kRoute: case kSystem: break;
    default: return kEafnosupport;
  }
  Hold hold;
  End* const e = add(domain, type, protocol);
  if (!e) return kEnfile;
  share(*e, ipc::current_task());
  own(*id = e->id, 1);
  return 0;
}

int make_packets(uint32_t* id) {
  Hold hold;
  End* const e = add(kPackets, kRaw, 0);
  if (!e) return kEnfile;
  share(*e, ipc::current_task());
  own(*id = e->id, 1);
  return 0;
}

int make_camera(uint32_t* id) {
  constexpr int kEnxio = 6;
  constexpr uint32_t kRoom = 5 << 20;  // two pictures
  Hold hold;
  if (!lines_of(Host::kCamera).online) return kEnxio;
  End* const e = add(kLocal, kStream, 0);
  if (!e) return kEnfile;
  End* const line = add(kLocal, kStream, 0);
  if (!line) {
    close_if_unused(*e, hold);
    return kEnfile;
  }
  share(*e, ipc::current_task());
  e->options.receive_size = kRoom;
  line->is_line = true;
  line->host = Host::kCamera;
  line->parcels = 1;  // the host's
  join(*e, *line);
  changed(*line);
  own(*id = e->id, 1);
  return 0;
}

int make_pair(int domain, int type, bool pipe, uint32_t ids[2]) {
  if (domain != kLocal) return kEopnotsupp;
  if (type != kStream && type != kDatagram) return kEprotonosupport;
  Hold hold;
  End* const a = add(domain, type, 0);
  if (!a) return kEnfile;
  share(*a, ipc::current_task());
  End* const b = add(domain, type, 0);
  if (!b) {
    a->shares = 0;
    close_if_unused(*a, hold);
    return kEnfile;
  }
  share(*b, ipc::current_task());
  join(*a, *b);
  if (pipe) {
    a->pipe = b->pipe = true;
    a->write_shut = b->read_shut = true;
    a->options.receive_size = b->options.send_size = kPipeSize;
    b->options.send_low = kAtomic;
  }
  own(ids[0] = a->id, 1);
  own(ids[1] = b->id, 1);
  return 0;
}

void release(uint32_t id) {
  own(id, -1);
  release_for(ipc::current_task(), id);
}
void adopt(uint32_t id) { own(id, 1); }
void hold_for_this(uint32_t id) {
  hold_for(ipc::current_task(), id);
  own(id, 1);
}
void hold_for(int task, uint32_t id) {
  Hold hold;
  End& e = at(id);
  share(e, task);
  if (e.terminal && !e.master) {
    e.opened = true;
    e.write_shut = false;
  }
}
void release_for(int task, uint32_t id) {
  Hold hold;
  End& e = at(id);
  --e.share[task];
  --e.shares;
  unheld(e);
  close_if_unused(e, hold);
}
void hold_for_parcel(uint32_t id) {
  Hold hold;
  ++at(id).parcels;
}
void release_from_parcel(uint32_t id) {
  Hold hold;
  End& e = at(id);
  --e.parcels;
  close_if_unused(e, hold);
}

void set_terminal(uint32_t id, uint32_t terminal, bool master) {
  Hold hold;
  at(id).terminal = terminal;
  at(id).master = master;
}
// Set once, while the caller holds the end: no lock is needed.
uint32_t terminal_of(uint32_t id, bool* master) {
  const End& e = at(id);
  *master = e.master;
  return e.terminal;
}
uint32_t peer_of_end(uint32_t id) {
  Hold hold;
  return at(id).peer;
}
void send_end_of_file(uint32_t id) {
  Hold hold;
  End* const to = peer_of(at(id));
  if (!to) return;
  auto* const m = static_cast<Message*>(shm::alloc_raw(sizeof(Message)));
  if (!m) return;
  m->next = nullptr;
  m->size = m->taken = m->room = m->parcel_count = 0;
  m->end_of_file = true;
  m->from = {};
  (to->last ? to->last->next : to->first) = m;
  to->last = m;
  ++to->arrivals;
  changed(*to);
}
void task_gone(int task) {
  if (task < 0) return;
  Hold hold;
  each([&](End& e) {
    e.watchers[task / 32] &= ~(1u << task % 32);
    if (!e.share[task]) return;
    e.shares -= e.share[task];
    e.share[task] = 0;
    unheld(e);
    close_if_unused(e, hold);
  });
}
void after_fork_child(const std::vector<uint32_t>& ids) {
  g_own.clear();
  for (const uint32_t id : ids) ++g_own[id];
}
void before_exec() {
  const int task = ipc::current_task();
  for (const auto& [id, count] : g_own)
    for (uint32_t i = 0; i < count; ++i) release_for(task, id);
  g_own.clear();
}

int bind(uint32_t id, const std::string& address, const Place* place) {
  Hold hold;
  End& e = at(id);
  if (e.name.size) return kEinval;
  if (of_internet(e)) {
    net::Endpoint local;
    if (!net::parse(address, &local) || !(net::is_local(local.ip) || net::is_group(local.ip))) return kEaddrnotavail;
    if (!local.port) local.port = free_port(e.type);
    else if (is_taken(e, local)) return kEaddrinuse;
    set_local(e, local);
    return 0;
  }
  e.name.set(address);
  if (place) {
    e.bound = true;
    e.place = *place;
  }
  return 0;
}

int listen(uint32_t id, int backlog) {
  constexpr int kMost = 1024;
  Hold hold;
  End& e = at(id);
  if (e.type != kStream) return kEopnotsupp;
  if (e.connected || e.ended) return kEinval;
  if (e.domain == kLocal && !e.bound) return kEdestaddrreq;
  if (of_internet(e) && !e.name.size) set_local(e, {0, free_port(e.type)});
  e.listening = true;
  e.backlog = static_cast<uint32_t>(backlog <= 0 || backlog > kMost ? kMost : backlog);
  return 0;
}

int connect(uint32_t id, const Destination& destination) {
  {
    Hold hold;
    End& e = at(id);
    if (of_internet(e)) {
      const int error = connect_internet(e, destination.address);
      if (error || !e.connecting) return error;
      if (e.options.nonblocking) return kEinprogress;
    }
  }
  for (;;) {
    uint32_t seen;
    End* e;
    {
      Hold hold;
      e = &at(id);
      if (!of_internet(*e)) break;
      if (e->connected) return 0;
      if (!e->connecting) return e->error ? std::exchange(e->error, 0) : kEconnreset;
      seen = e->word.load();
    }
    if (const int error = sleep(*e, seen, 0, 0)) return error;
  }
  Hold hold;
  End& e = at(id);
  if (e.domain != kLocal) return kEnetunreach;
  if (e.listening) return kEopnotsupp;
  if (e.connected && e.type != kDatagram) return kEisconn;
  if (e.ended && e.type != kDatagram) return kEinval;
  End* const to = bound_at(destination.place);
  if (!to) return kEconnrefused;
  if (to->type != e.type) return kEprototype;
  if (e.type == kDatagram) {
    e.peer = to->id;
    e.connected = true;
    e.error = 0;
    e.peer_owner = to->owner;
    e.peer_name.set(destination.address);
    changed(e);
    return 0;
  }
  End* server;
  if (const int error = queue_connection(e, *to, &server)) return error;
  changed(*to);
  changed(e);
  return 0;
}

int disconnect(uint32_t id) {
  Hold hold;
  End& e = at(id);
  if (!e.connected && !e.connecting) return kEnotconn;
  if (e.type != kDatagram)
    if (End* const peer = peer_of(e)) part(*peer, 0);
  if (of_internet(e) && e.type == kDatagram) {
    e.remote = {};
    set_local(e, {0, e.local.port});
  }
  e.peer = 0;
  e.connected = e.connecting = false;
  e.ended = e.type != kDatagram;
  changed(e);
  return 0;
}

int accept(uint32_t id, uint32_t* accepted) {
  const uint64_t start = commpage::absolute_time();
  for (;;) {
    uint32_t seen;
    End* e;
    {
      Hold hold;
      e = &at(id);
      if (!e->listening) return kEinval;
      if (e->first_waiting) {
        End& got = at(e->first_waiting);
        e->first_waiting = got.next_waiting;
        if (!e->first_waiting) e->last_waiting = 0;
        got.next_waiting = 0;
        --e->waiting;
        got.parcels = 0;
        share(got, ipc::current_task());
        own(*accepted = got.id, 1);
        return 0;
      }
      if (e->options.nonblocking) return kEagain;
      seen = e->word.load();
    }
    if (const int error = sleep(*e, seen, e->options.receive_limit, start)) return error;
  }
}

int shut_down(uint32_t id, int how) {
  if (how < 0 || how > 2) return kEinval;
  Hold hold;
  End& e = at(id);
  if (!e.connected && e.type != kDatagram) return kEnotconn;
  if (how != 1) {
    e.read_shut = true;
    drop_messages(e, hold);
  }
  if (how != 0) e.write_shut = true;
  changed(e);
  if (End* const peer = peer_of(e); peer && e.type != kDatagram) changed(*peer);
  return 0;
}

int send(uint32_t id, const void* data, size_t size, const std::vector<uint32_t>& parcels, const Destination* given,
         uint32_t flags, uint64_t* sent) {
  const uint64_t start = commpage::absolute_time();
  const auto* from = static_cast<const uint8_t*>(data);
  *sent = 0;
  if (parcels.size() > kMaxParcels) return kEinval;
  bool parcels_sent = parcels.empty();
  for (;;) {
    uint32_t seen;
    End* e;
    {
      Hold hold;
      e = &at(id);
      e->blocked_on = 0;
      if (e->error) return std::exchange(e->error, 0);
      if (e->domain == kSystem) return kEopnotsupp;
      if (e->domain == kPackets || e->domain == kRoute || (of_internet(*e) && by_message(*e))) {
        if (e->write_shut) return kEpipe;
        const int error = e->domain == kPackets ? answer_packet(*e, from, size)
                          : e->domain == kRoute ? answer_route(*e, from, size)
                                                : send_datagram(*e, from, size, given);
        if (!error) *sent = size;
        return error;
      }
      const bool datagram = e->type == kDatagram;
      if (e->connecting) return kEnotconn;
      End* const to = given && e->domain == kLocal ? bound_at(given->place) : peer_of(*e);
      if (e->write_shut || (!datagram && (e->ended || (to && to->read_shut)))) return *sent ? 0 : kEpipe;
      if (!to) return given ? kEconnrefused : datagram ? kEdestaddrreq : kEnotconn;
      if (to->type != e->type) return kEprototype;
      if (datagram && size > to->options.receive_size) return kEmsgsize;
      const size_t left = size - *sent;
      const uint32_t room = room_of(*to);
      const size_t least = datagram || (e->pipe && size <= kAtomic) ? left : std::min<size_t>(left, 1);
      if (room >= least) {
        const auto n = static_cast<uint32_t>(std::min<size_t>(left, room));
        if (!n && !datagram) return 0;
        if (!append(*to, from + *sent, n, e->name, parcels_sent ? std::vector<uint32_t>{} : parcels)) return *sent ? 0 : kEnobufs;
        parcels_sent = true;
        *sent += n;
        if (*sent == size) return 0;
      }
      // Follows iDroid's kernel/bsd_net.cpp: the sender of a local datagram never waits.
      if (e->options.nonblocking || (flags & kDontWait) || (datagram && e->domain == kLocal)) return *sent ? 0 : datagram ? kEnobufs : kEagain;
      e->blocked_on = to->id;
      seen = e->word.load();
    }
    if (const int error = sleep(*e, seen, e->options.send_limit, start)) return *sent ? 0 : error;
  }
}

int receive(uint32_t id, size_t size, uint32_t flags, Received* out) {
  const uint64_t start = commpage::absolute_time();
  *out = {};
  for (;;) {
    uint32_t seen;
    End* e;
    {
      Hold hold;
      e = &at(id);
      const bool datagram = by_message(*e), peek = flags & kPeek;
      const End* const sender = peer_of(*e);
      bool over = false;  // the message at the front must not be joined with what was read
      for (Message *m = e->first, *next; m && !over; m = next) {
        next = m->next;
        if (m->end_of_file) {
          if (!out->data.empty()) {
            over = true;
            break;
          }
          if (!peek) {
            e->first = next;
            if (!next) e->last = nullptr;
            shm::free(m);
          }
          return 0;
        }
        if (!datagram && !out->data.empty() && m->parcel_count) {
          over = true;
          break;
        }
        const auto n = static_cast<uint32_t>(std::min<size_t>(m->size - m->taken, size - out->data.size()));
        out->data.insert(out->data.end(), m->data + m->taken, m->data + m->taken + n);
        if (datagram) out->from = m->from.get();
        over = datagram || m->parcel_count || out->data.size() == size;
        if (datagram && n < m->size) out->flags |= kTruncated;
        if (peek) continue;
        out->parcels.insert(out->parcels.end(), m->parcels, m->parcels + m->parcel_count);
        m->parcel_count = 0;
        m->taken += n;
        e->bytes -= datagram ? m->size : n;
        ++e->departures;
        if (datagram || m->taken == m->size) {
          e->first = next;
          if (!next) e->last = nullptr;
          shm::free(m);
        }
      }
      if (!peek && (over || !out->data.empty())) {
        if (datagram)
          each([&](End& other) { if (other.blocked_on == id || (other.peer == id && !other.is_line)) changed(other); });
        else if (End* const peer = peer_of(*e)) changed(*peer);
      }
      if (over || (!out->data.empty() && !(flags & kWaitAll))) return 0;
      if (!size && !datagram) return 0;
      if (e->read_shut || (!datagram && (e->ended || (sender && sender->write_shut)))) {
        if (e->error && out->data.empty()) return std::exchange(e->error, 0);
        return 0;
      }
      if (e->error) return std::exchange(e->error, 0);
      if (!datagram && !e->connected && !e->connecting && e->domain != kRoute && e->domain != kSystem) return kEnotconn;
      if (e->options.nonblocking || (flags & kDontWait)) return out->data.empty() ? kEagain : 0;
      seen = e->word.load();
      if (peek) out->data.clear();
    }
    if (const int error = sleep(*e, seen, e->options.receive_limit, start)) return out->data.empty() ? error : 0;
  }
}

bool exists(uint32_t id, uint64_t serial) {
  Hold hold;
  const End* const e = g_table->ends[id];
  return e && e->serial == serial;
}
Delivered deliver(uint32_t id, uint64_t serial, const void* data, size_t size) {
  Hold hold;
  End* const e = g_table->ends[id];
  if (!e || e->serial != serial) return Delivered::kGone;
  const auto n = static_cast<uint32_t>(size);
  return room_of(*e) >= n && append(*e, static_cast<const uint8_t*>(data), n, {}, {}) ? Delivered::kYes : Delivered::kNoRoom;
}

Info info(uint32_t id) {
  Hold hold;
  const End& e = at(id);
  return {e.domain, e.type, e.protocol, e.pipe, e.listening, e.connected, e.connecting, e.ended, e.serial, e.bytes,
          write_room(e), e.peer_owner, e.local, e.remote};
}
std::string name(uint32_t id) {
  Hold hold;
  return at(id).name.get();
}
int peer_name(uint32_t id, std::string* out) {
  Hold hold;
  const End& e = at(id);
  if (!e.connected) return kEnotconn;
  *out = e.peer_name.get();
  return 0;
}
int take_error(uint32_t id) {
  Hold hold;
  return std::exchange(at(id).error, 0);
}
Options options(uint32_t id) {
  Hold hold;
  return at(id).options;
}
void set_options(uint32_t id, const Options& options) {
  Hold hold;
  End& e = at(id);
  e.options = options;
  if (End* const peer = peer_of(e)) changed(*peer);  // there may be more room
}

void state(uint32_t id, idroid::fd_events::State* out) {
  namespace events = idroid::fd_events;
  Hold hold;
  const End& e = at(id);
  const End* const peer = peer_of(e);
  const bool datagram = by_message(e);
  out->readable = readable(e) && !(e.pipe && e.read_shut);
  out->read_bytes = e.listening ? e.waiting : datagram && e.first ? e.first->size : e.bytes;
  out->read_end = !datagram && (e.read_shut || e.ended || (peer && peer->write_shut));
  out->write_end = !datagram && (e.write_shut || e.ended || (peer && peer->read_shut));
  if (out->read_end && !e.pipe) out->readable = true;
  out->write_room = write_room(e);
  out->writable = !e.listening && !(e.pipe && e.write_shut) &&
                  (out->write_end || e.error ||
                   ((e.connected || datagram) && out->write_room >= std::min(e.options.send_low, e.options.send_size)));
  out->read_changes = e.arrivals + 1 + out->read_end;
  out->write_changes = (peer ? peer->departures : 0) + 1 + out->write_end + e.connected;
  if (out->read_end) out->socket |= events::kReadClosed;
  if (out->write_end) out->socket |= events::kWriteClosed;
  if (e.connected) out->socket |= events::kConnected;
  if (e.ended) out->socket |= events::kDisconnected;
}
void watch(uint32_t id) {
  const int task = ipc::current_task();
  Hold hold;
  at(id).watchers[task / 32] |= 1u << task % 32;
}

// ---- lines ----

void go_online(Host host) {
  Hold hold;
  lines_of(host).online = true;
}
std::vector<uint32_t> take_changed_lines(Host host) {
  std::vector<uint32_t> out;
  Hold hold;
  while (const uint32_t id = lines_of(host).first_changed) {
    End& line = at(id);
    lines_of(host).first_changed = std::exchange(line.next_changed, 0);
    line.queued = false;
    out.push_back(id);
  }
  return out;
}
void wait_changed_lines(Host host, uint32_t* seen) {
  std::atomic<uint32_t>& bell = lines_of(host).bell;
  while (bell.load() == *seen) shm::wait(&bell, *seen, -1);
  *seen = bell.load();
}

LineInfo line_info(uint32_t id) {
  Hold hold;
  const End* const line = g_table->ends[id];
  if (!line || !line->is_line) return {};
  const End* const guest = peer_of(*line);
  LineInfo out{true, line->type == kStream, !guest, false, 0, line->remote};
  if (guest) {
    out.said_end = guest->write_shut && !line->first;
    out.room = guest->read_shut || !out.stream ? kDefaultSize : room_of(*guest);
  }
  return out;
}
void line_connected(uint32_t id) {
  Hold hold;
  End* const guest = peer_of(at(id));
  if (!guest) return;
  guest->connecting = false;
  guest->connected = true;
  changed(*guest);
}
void line_failed(uint32_t id, int error) {
  Hold hold;
  End& line = at(id);
  End* const guest = peer_of(line);
  if (!guest) return;
  line.peer = guest->line = 0;
  if (line.type == kStream) part(*guest, error);
}
void line_ended(uint32_t id) {
  Hold hold;
  End& line = at(id);
  line.write_shut = true;
  if (End* const guest = peer_of(line)) changed(*guest);
}
void line_close(uint32_t id) {
  Hold hold;
  End& line = at(id);
  if (End* const guest = peer_of(line)) guest->line = 0;
  line.parcels = 0;
  close_if_unused(line, hold);
}
bool line_take(uint32_t id, size_t most, std::vector<uint8_t>* out, net::Endpoint* to) {
  Hold hold;
  End& line = at(id);
  const bool stream = line.type == kStream;
  out->clear();
  if (!line.first) return false;
  if (!stream) net::parse(line.first->from.get(), to);
  while (Message* const m = line.first) {
    const auto n = static_cast<uint32_t>(std::min<size_t>(m->size - m->taken, most - out->size()));
    if (stream && !n) break;
    out->insert(out->end(), m->data + m->taken, m->data + m->taken + n);
    m->taken += n;
    line.bytes -= n;
    ++line.departures;
    if (m->taken == m->size) {
      line.first = m->next;
      if (!line.first) line.last = nullptr;
      shm::free(m);
    }
    if (!stream) return true;
  }
  if (End* const guest = peer_of(line)) changed(*guest);
  return true;
}
void line_give(uint32_t id, const void* data, size_t size, const net::Endpoint& from) {
  Hold hold;
  End& line = at(id);
  End* const guest = peer_of(line);
  if (!guest || guest->read_shut) return;
  if (line.type != kStream) {
    if (guest->connected && (guest->remote.ip != from.ip || guest->remote.port != from.port)) return;
    if (room_of(*guest) < size) return;
  }
  const Name name = line.type == kStream ? Name{} : name_of(guest->domain, from);
  if (!append(*guest, static_cast<const uint8_t*>(data), static_cast<uint32_t>(size), name, {}) && line.type == kStream)
    part(*guest, kEnobufs);
}

}  // namespace idw::ikernel::channels
