// SPDX-License-Identifier: GPL-3.0-or-later

// Pipes and sockets, in the memory that all guest processes share. A channel's end is known by
// a number. It lives while a process has it open or a parcel (ikernel/parcels.h) carries it;
// each process's share is counted, so that the ends of one that dies are closed.
//
// Local sockets reach each other, and so do Internet sockets of this machine. What an Internet
// socket exchanges with others goes through its line: a second end, which the session's host
// connects to the real network (wrappers/network_host.h). The camera is a line, too, to
// wrappers/camera_host.h.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "ikernel/internet.h"
#include "xnu/fd_events.h"

namespace idw::ikernel::channels {

inline constexpr int kLocal = 1, kInternet = 2, kRoute = 17, kInternet6 = 30, kSystem = 32;  // AF_*
inline constexpr int kPackets = 0x1000;  // not a socket: /dev/bpf, the packets on en0
inline constexpr int kStream = 1, kDatagram = 2, kRaw = 3, kSequenced = 5;                   // SOCK_*
inline constexpr uint32_t kPeek = 2, kTruncated = 0x10, kWaitAll = 0x40, kDontWait = 0x80, kNoSignal = 0x80000;  // MSG_*

// The file that a local socket is bound to.
struct Place {
  int32_t device = 0;
  uint64_t inode = 0;
};
// Where a socket is to connect or send to; the place for local ones.
struct Destination {
  std::string address;
  Place place;
};
struct Peer {
  int32_t pid = 0;
  uint32_t uid = 0, gid = 0, ruid = 0, rgid = 0;
};
struct Info {
  int domain, type, protocol;
  bool pipe, listening, connected, connecting, ended;
  uint64_t serial;
  uint32_t readable, writable;  // bytes
  Peer peer;
  internet::Endpoint local, remote;
};
struct Options {
  uint32_t flags;  // the SO_ options below 0x1000
  uint32_t send_size, receive_size, send_low, receive_low;
  int64_t send_limit, receive_limit;  // time in ns, 0: none
  bool nonblocking, no_signal;
  uint32_t arrival;  // what the reader of a datagram wants to know of it (ikernel/sockets.cpp)
};
struct Received {
  std::vector<uint8_t> data;
  std::vector<uint32_t> parcels;  // the caller's now
  std::string from;               // an address, with its header
  uint32_t flags = 0;
};

// In every process, in the session's order.
void init();

// The new ends are held by the calling process. Errors are Darwin's.
int make(int domain, int type, int protocol, uint32_t* id);
int make_packets(uint32_t* id);
int make_camera(uint32_t* id);  // connected to the camera's host, if it is online
int make_pair(int domain, int type, bool pipe, uint32_t ids[2]);
void release(uint32_t id);  // a file of this process is closed

// Other holders.
void hold_for_this(uint32_t id);  // another file of this process
void adopt(uint32_t id);          // this process already has a share, made by hold_for()
void hold_for(int task, uint32_t id);
void release_for(int task, uint32_t id);
void hold_for_parcel(uint32_t id);
void release_from_parcel(uint32_t id);
void task_gone(int task);
void after_fork_child(const std::vector<uint32_t>& ids);  // what the process has open
void before_exec();  // the process goes, its task stays

int bind(uint32_t id, const std::string& address, const Place* place);
int listen(uint32_t id, int backlog);
int connect(uint32_t id, const Destination& to);
int disconnect(uint32_t id);
int accept(uint32_t id, uint32_t* accepted);
int shut_down(uint32_t id, int how);
// Without `to`: to the peer. The parcels are the channel's when it returns 0.
int send(uint32_t id, const void* data, size_t size, const std::vector<uint32_t>& parcels, const Destination* to,
         uint32_t flags, uint64_t* sent);
int receive(uint32_t id, size_t size, uint32_t flags, Received* out);

// Something to read for a datagram socket without a peer, from ikernel itself. Numbers are used
// again, serials are not.
enum class Delivered { kYes, kNoRoom, kGone };
bool exists(uint32_t id, uint64_t serial);
Delivered deliver(uint32_t id, uint64_t serial, const void* data, size_t size);

Info info(uint32_t id);
std::string name(uint32_t id);
int peer_name(uint32_t id, std::string* out);
int take_error(uint32_t id);
Options options(uint32_t id);
void set_options(uint32_t id, const Options& options);

void state(uint32_t id, idroid::fd_events::State* out);
void watch(uint32_t id);  // this process wants to hear of changes

// ---- terminals (ikernel/tty.h) ----

// A pair's ends become a terminal's. `terminal` is not 0.
void set_terminal(uint32_t id, uint32_t terminal, bool master);
uint32_t terminal_of(uint32_t id, bool* master);  // 0: of none
uint32_t peer_of_end(uint32_t id);               // 0: it has none
void send_end_of_file(uint32_t id);              // the peer reads nothing, once

// ---- lines, for the session's host ----

enum class Host { kNetwork, kCamera, kCount };
struct LineInfo {
  bool exists, stream;
  bool closed;    // the guest's socket is gone
  bool said_end;  // the guest sends nothing more, and all of it was taken
  uint32_t room;  // for data to the guest
  internet::Endpoint to;  // of a stream
};
void go_online(Host host);  // from now on there are lines to it
// The lines that have changed since the last time. The other waits until there may be some.
std::vector<uint32_t> take_changed_lines(Host host);
void wait_changed_lines(Host host, uint32_t* seen);
LineInfo line_info(uint32_t id);
void line_connected(uint32_t id);
void line_failed(uint32_t id, int error);
void line_ended(uint32_t id);  // the other side sends nothing more
void line_close(uint32_t id);
// One datagram and where it goes (`to` is for these only), or up to `most` bytes of a stream.
// False: there is nothing.
bool line_take(uint32_t id, size_t most, std::vector<uint8_t>* out, internet::Endpoint* to);
// A datagram may get lost; of a stream there must be no more than there is room for.
void line_give(uint32_t id, const void* data, size_t size, const internet::Endpoint& from);

}  // namespace idw::ikernel::channels
