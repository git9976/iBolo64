// SPDX-License-Identifier: GPL-3.0-or-later
//
// Numbers and layouts are XNU's (bsd/sys/socket.h, un.h, bsd/netinet/in.h, tcp.h); the answers of
// Internet sockets follow iDroid's kernel/bsd_net.cpp and bsd_if.cpp (GPL-3.0-or-later).

#include "ikernel/sockets.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "base/log.h"
#include "ikernel/channels.h"
#include "ikernel/interfaces.h"
#include "ikernel/parcels.h"
#include "ikernel/path.h"
#include "kernel/gen/trap_names.inc"
#include "kernel/ipc.h"
#include "vm/guest_space.h"
#include "xnu/iokit_host.h"
#include "xnu/proc.h"

namespace idw::ikernel::sockets {
namespace {

using namespace idroid::gen;
using files::File;
using files::FileRef;
using files::Kind;
using files::Result;
namespace net = internet;
namespace space = guest_space;
namespace proc = idroid::proc;

constexpr int kEnoent = 2, kEbadf = 9, kEfault = 14, kEexist = 17, kEinval = 22, kEnotty = 25, kEpipe = 32,
              kEnotsock = 38, kEdestaddrreq = 39, kEmsgsize = 40, kEnoprotoopt = 42, kEnotsup = 45, kEafnosupport = 47,
              kEaddrinuse = 48, kEnetunreach = 51, kEnotconn = 57;
constexpr uint32_t kNonBlock = 4, kCloseOnExec = 0x1000000, kCloseOnFork = 0x8000000;
constexpr size_t kLocalPath = 104, kMaxAddress = 128;
constexpr uint32_t kMostBytes = 16 << 20;  // of one call

FileRef socket_of(uint64_t fd, int* error) {
  FileRef file = files::file_of(fd);
  *error = !file ? kEbadf : file->kind != Kind::kChannel || channels::info(file->channel).pipe ? kEnotsock : 0;
  return *error ? nullptr : file;
}

FileRef file_for(uint32_t channel, uint32_t access) {
  auto file = std::make_shared<File>();
  file->kind = Kind::kChannel;
  file->channel = channel;
  file->flags = access;
  return file;
}

// ---- addresses ----

std::string nameless(int domain) {
  const size_t size = domain == channels::kInternet6 ? 28 : 16;
  std::string out(size, '\0');
  out[0] = static_cast<char>(size);
  out[1] = static_cast<char>(domain);
  return out;
}

int read_address(uint64_t from, uint32_t size, std::string* out) {
  if (size < 2 || size > kMaxAddress) return kEinval;
  out->resize(size);
  if (!space::copy_in(out->data(), from, size)) return kEfault;
  (*out)[0] = static_cast<char>(size);
  return 0;
}

// Gives as much of the address as there is room for, and its full size.
int give_address(std::string address, int domain, uint64_t to, uint64_t size_at) {
  if (!to || !size_at) return 0;
  uint32_t room;
  if (address.empty()) address = nameless(domain);
  if (!space::copy_in(&room, size_at, sizeof room)) return kEfault;
  const auto size = static_cast<uint32_t>(address.size());
  if (!space::copy_out(to, address.data(), std::min(room, size)) || !space::copy_out(size_at, &size, sizeof size)) return kEfault;
  return 0;
}

int local_path(const std::string& address, std::string* path) {
  if (static_cast<uint8_t>(address[1]) != channels::kLocal) return kEafnosupport;
  *path = address.substr(2, strnlen(address.data() + 2, std::min(address.size() - 2, kLocalPath)));
  return path->empty() ? kEnoent : 0;
}
int local_place(const std::string& address, channels::Place* place) {
  std::string path;
  if (const int error = local_path(address, &path)) return error;
  path::Resolved r;
  FileInfo info;
  if (const int error = path::resolve(path, true, &r)) return error;
  if (const int error = file_info(r, &info)) return error;
  if ((info.mode & kModeType) != kModeSocket) return kEnotsock;
  *place = {info.device, info.inode};
  return 0;
}

// ---- making and joining ----

Result make(const uint64_t* a) {
  uint32_t id;
  if (const int error = channels::make(static_cast<int>(a[0]), static_cast<int>(a[1]), static_cast<int>(a[2]), &id)) return {error};
  return files::install(file_for(id, 2), false);
}

Result make_two(bool pipe, int domain, int type, uint64_t fds_at, uint32_t flags = 0) {
  uint32_t ids[2];
  if (const int error = channels::make_pair(domain, type, pipe, ids)) return {error};
  FileRef a = file_for(ids[0], pipe ? 0 : 2), b = file_for(ids[1], pipe ? 1 : 2);
  if (flags & kNonBlock)
    for (const uint32_t id : ids) {
      channels::Options o = channels::options(id);
      o.nonblocking = true;
      channels::set_options(id, o);
    }
  const Result first = files::install(std::move(a), flags & kCloseOnExec);
  if (first.error) return first;
  const Result second = files::install(std::move(b), flags & kCloseOnExec);
  if (second.error) {
    files::close_file(first.value);
    return second;
  }
  if (pipe) return {0, first.value, second.value};
  const int32_t fds[2] = {static_cast<int32_t>(first.value), static_cast<int32_t>(second.value)};
  if (space::copy_out(fds_at, fds, sizeof fds)) return {};
  files::close_file(first.value);
  files::close_file(second.value);
  return {kEfault};
}

int bind(const File& file, uint64_t address_at, uint32_t size) {
  std::string address, path;
  if (const int error = read_address(address_at, size, &address)) return error;
  if (channels::info(file.channel).domain != channels::kLocal) return channels::bind(file.channel, address, nullptr);
  if (const int error = local_path(address, &path)) return error;
  if (!channels::name(file.channel).empty()) return kEinval;
  FileInfo info;
  if (const int error = files::make_node(path, kModeSocket, 0777, &info)) return error == kEexist ? kEaddrinuse : error;
  const channels::Place place{info.device, info.inode};
  return channels::bind(file.channel, address, &place);
}

int connect(const File& file, uint64_t address_at, uint32_t size) {
  channels::Destination to;
  if (const int error = read_address(address_at, size, &to.address)) return error;
  if (!to.address[1]) return channels::disconnect(file.channel);
  if (channels::info(file.channel).domain == channels::kLocal)
    if (const int error = local_place(to.address, &to.place)) return error;
  return channels::connect(file.channel, to);
}

// connectx(socket, ends, association, flags, pieces, count, size sent, connection). Data that
// comes along is not taken: the caller sends it when it is connected.
int connect_ends(const File& file, const uint64_t* a) {
  struct {
    uint32_t interface, pad;
    uint64_t source;
    uint32_t source_size, pad2;
    uint64_t destination;
    uint32_t destination_size, pad3;
  } ends;
  constexpr uint16_t kSecureWeb = 443;
  constexpr uint64_t kNothing = 0;
  constexpr uint32_t kConnection = 1;
  if (!space::copy_in(&ends, a[1], sizeof ends)) return kEfault;
  if (!ends.destination) return kEdestaddrreq;
  // Without QUIC everybody falls back to TCP, which goes through the host's sockets better.
  std::string address;
  net::Endpoint to;
  if (const int error = read_address(ends.destination, ends.destination_size, &address)) return error;
  if (channels::info(file.channel).type == channels::kDatagram && net::parse(address, &to) && to.port == kSecureWeb) return kEnetunreach;
  if ((a[6] && !space::copy_out(a[6], &kNothing, sizeof kNothing)) || (a[7] && !space::copy_out(a[7], &kConnection, sizeof kConnection)))
    return kEfault;
  return connect(file, ends.destination, ends.destination_size);
}

Result accept(const File& file, uint64_t address_at, uint64_t size_at) {
  uint32_t id;
  if (const int error = channels::accept(file.channel, &id)) return {error};
  const Result r = files::install(file_for(id, 2), false);
  std::string address;
  if (r.error || channels::peer_name(id, &address)) return r;
  const int error = give_address(address, channels::info(id).domain, address_at, size_at);
  return error ? Result{error} : r;
}

// ---- messages ----

struct MessageHeader {
  uint64_t name;
  uint32_t name_size, pad;
  uint64_t pieces;
  int32_t piece_count, pad2;
  uint64_t control;
  uint32_t control_size, flags;
};
static_assert(sizeof(MessageHeader) == 48);
struct Piece {
  uint64_t address, size;
};
struct ControlHeader {
  uint32_t size;
  int32_t level, type;
};
constexpr int32_t kSocketLevel = 0xFFFF, kRights = 1;

int read_pieces(uint64_t at, int32_t count, std::vector<Piece>* pieces, uint64_t* size) {
  if (count < 0 || count > 1024) return kEmsgsize;
  pieces->resize(static_cast<size_t>(count));
  if (count && !space::copy_in(pieces->data(), at, pieces->size() * sizeof(Piece))) return kEfault;
  *size = 0;
  for (const Piece& p : *pieces) {
    if (p.size > INT32_MAX - *size) return kEinval;
    *size += p.size;
  }
  return 0;
}

// Reports a broken pipe also by a signal, as the caller wants it.
int sent_result(const File& file, uint32_t flags, int error) {
  constexpr int kSigpipe = 13;
  if (error == kEpipe && !(flags & channels::kNoSignal) && !channels::options(file.channel).no_signal)
    proc::kill(proc::self_pid(), kSigpipe);
  return error;
}

void drop_all(const std::vector<uint32_t>& parcels) {
  for (const uint32_t parcel : parcels) parcels::drop(parcel);
}

int read_rights(uint64_t at, uint32_t size, std::vector<uint32_t>* parcels) {
  if (!at || !size) return 0;
  if (size > 65536) return kEinval;
  std::vector<uint8_t> control(size);
  if (!space::copy_in(control.data(), at, size)) return kEfault;
  for (size_t offset = 0; offset + sizeof(ControlHeader) <= size;) {
    ControlHeader head;
    memcpy(&head, &control[offset], sizeof head);
    if (head.size < sizeof head || head.size > size - offset) return kEinval;
    if (head.level == kSocketLevel && head.type == kRights) {
      for (size_t i = offset + sizeof head; i + 4 <= offset + head.size; i += 4) {
        int32_t fd;
        uint32_t parcel;
        memcpy(&fd, &control[i], sizeof fd);
        const FileRef file = files::file_of(static_cast<uint32_t>(fd));
        if (const int error = file ? parcels::make(*file, &parcel) : kEbadf) return error;
        parcels->push_back(parcel);
      }
    }
    offset += (head.size + 3) & ~3u;
  }
  return 0;
}

int send_to(const File& file, const std::vector<uint8_t>& data, const std::vector<uint32_t>& parcels, uint64_t address_at,
            uint32_t address_size, uint32_t flags, uint64_t* sent) {
  channels::Destination to;
  const bool named = address_at && address_size;
  int error = 0;
  if (named) {
    error = read_address(address_at, address_size, &to.address);
    if (!error && channels::info(file.channel).domain == channels::kLocal) error = local_place(to.address, &to.place);
  }
  if (!error) error = channels::send(file.channel, data.data(), data.size(), parcels, named ? &to : nullptr, flags, sent);
  if (error) drop_all(parcels);
  return sent_result(file, flags, error);
}

int send_message(const File& file, uint64_t header_at, uint32_t flags, uint64_t* sent) {
  MessageHeader h;
  std::vector<Piece> pieces;
  std::vector<uint32_t> parcels;
  uint64_t size;
  if (!space::copy_in(&h, header_at, sizeof h)) return kEfault;
  if (const int error = read_pieces(h.pieces, h.piece_count, &pieces, &size)) return error;
  if (size > kMostBytes) return kEmsgsize;
  std::vector<uint8_t> data(size);
  uint8_t* to = data.data();
  for (const Piece& p : pieces) {
    if (p.size && !space::copy_in(to, p.address, p.size)) return kEfault;
    to += p.size;
  }
  // Only local sockets take files. What else may come along orders packets in a queue.
  if (channels::info(file.channel).domain == channels::kLocal)
    if (const int error = read_rights(h.control, h.control_size, &parcels)) {
      drop_all(parcels);
      return error;
    }
  return send_to(file, data, parcels, h.name, h.name_size, flags, sent);
}

constexpr uint32_t kControlTruncated = 0x20;

// What the reader of a datagram can ask for, by an option of the socket.
constexpr int32_t kIpLevel = 0, kIp6Level = 41;
enum Arrival : uint32_t { kPacketInfo = 1, kAddressTo = 2, kInterface = 4, kHops = 8, kClass = 16 };
uint32_t arrival_option(int32_t level, uint32_t option) {
  if (level == kIpLevel) switch (option) {
      case 26: return kPacketInfo;
      case 7: return kAddressTo;
      case 20: return kInterface;
      case 24: return kHops;
      case 27: return kClass;
      default: return 0;
    }
  if (level == kIp6Level) switch (option) {
      case 61: case 19: return kPacketInfo;
      case 37: case 20: return kHops;
      case 35: return kClass;
      default: return 0;
    }
  return 0;
}

int give_arrival(const channels::Info& info, uint32_t wanted, const std::string& from, MessageHeader* h) {
  constexpr uint8_t kLinkFamily = 18, kEthernetType = 6, kLoopType = 24, kHopsLeft = 64;
  const uint32_t room = h->control ? h->control_size : 0;
  h->control_size = 0;
  if (!wanted) return 0;
  net::Endpoint source;
  net::parse(from, &source);
  const bool loop = net::is_local(source.ip);
  const uint32_t index = loop ? net::kLoopbackIndex : net::kEthernetIndex;
  const net::Endpoint to{info.local.ip ? info.local.ip : loop ? source.ip : net::kSelf, info.local.port};
  const bool v6 = info.domain == channels::kInternet6;
  const std::string address = net::format(info.domain, to);
  const char* const bytes = address.data() + (v6 ? 8 : 4);
  std::vector<uint8_t> out;
  const auto put = [&](int32_t type, const void* value, uint32_t size) {
    const ControlHeader head{static_cast<uint32_t>(sizeof head) + size, v6 ? kIp6Level : kIpLevel, type};
    const size_t at = out.size();
    out.resize(at + ((head.size + 3) & ~3u));
    memcpy(&out[at], &head, sizeof head);
    memcpy(&out[at + sizeof head], value, size);
  };
  if (v6) {
    const int32_t hops = kHopsLeft, plain = 0;
    uint8_t packet[20];
    memcpy(packet, bytes, 16);
    memcpy(packet + 16, &index, sizeof index);
    if (wanted & kPacketInfo) put(46, packet, sizeof packet);
    if (wanted & kHops) put(47, &hops, sizeof hops);
    if (wanted & kClass) put(36, &plain, sizeof plain);
  } else {
    uint8_t packet[12];
    memcpy(packet, &index, sizeof index);
    memcpy(packet + 4, bytes, 4);
    memcpy(packet + 8, bytes, 4);
    uint8_t link[20] = {sizeof link, kLinkFamily, static_cast<uint8_t>(index), 0, loop ? kLoopType : kEthernetType, 3};
    memcpy(link + 8, loop ? "lo0" : "en0", 3);
    const uint8_t plain = 0;
    if (wanted & kPacketInfo) put(26, packet, sizeof packet);
    if (wanted & kAddressTo) put(7, bytes, 4);
    if (wanted & kInterface) put(20, link, sizeof link);
    if (wanted & kHops) put(24, &kHopsLeft, sizeof kHopsLeft);
    if (wanted & kClass) put(27, &plain, sizeof plain);
  }
  if (out.size() > room) {
    h->flags |= kControlTruncated;
    return 0;
  }
  h->control_size = static_cast<uint32_t>(out.size());
  return space::copy_out(h->control, out.data(), out.size()) ? 0 : kEfault;
}

// Opens the files that came along, as far as there is room to tell of them.
int give_rights(const std::vector<uint32_t>& parcels, MessageHeader* h) {
  std::vector<int32_t> fds;
  const size_t room = h->control && h->control_size > sizeof(ControlHeader) ? (h->control_size - sizeof(ControlHeader)) / 4 : 0;
  h->control_size = 0;
  if (parcels.empty()) return 0;
  for (const uint32_t parcel : parcels) {
    FileRef file;
    if (fds.size() < room && !parcels::open(parcel, &file)) {
      const Result r = files::install(std::move(file), false);
      if (!r.error) fds.push_back(static_cast<int32_t>(r.value));
    }
  }
  drop_all(parcels);
  if (fds.size() < parcels.size()) h->flags |= kControlTruncated;
  if (fds.empty()) return 0;
  const ControlHeader head{static_cast<uint32_t>(sizeof head + fds.size() * 4), kSocketLevel, kRights};
  h->control_size = head.size;
  return space::copy_out(h->control, &head, sizeof head) && space::copy_out(h->control + sizeof head, fds.data(), fds.size() * 4)
             ? 0
             : kEfault;
}

int receive_message(const File& file, uint64_t header_at, uint32_t flags, uint64_t* size) {
  MessageHeader h;
  std::vector<Piece> pieces;
  uint64_t room;
  if (!space::copy_in(&h, header_at, sizeof h)) return kEfault;
  if (const int error = read_pieces(h.pieces, h.piece_count, &pieces, &room)) return error;
  channels::Received got;
  if (const int error = channels::receive(file.channel, room, flags, &got)) return error;
  h.flags = got.flags;
  const uint8_t* from = got.data.data();
  uint64_t left = got.data.size();
  bool ok = true;
  for (const Piece& p : pieces) {
    const uint64_t n = std::min(left, p.size);
    if (n) ok &= space::copy_out(p.address, from, n);
    from += n;
    left -= n;
  }
  *size = got.data.size();
  const auto info = channels::info(file.channel);
  const bool from_network = info.type == channels::kDatagram && (info.domain == channels::kInternet || info.domain == channels::kInternet6);
  int error = from_network ? give_arrival(info, channels::options(file.channel).arrival, got.from, &h) : give_rights(got.parcels, &h);
  if (h.name && info.type == channels::kDatagram) {
    if (got.from.empty()) got.from = nameless(info.domain);
    ok &= space::copy_out(h.name, got.from.data(), std::min<size_t>(got.from.size(), h.name_size));
    h.name_size = static_cast<uint32_t>(got.from.size());
  } else {
    h.name_size = 0;
  }
  if (!error && (!ok || !space::copy_out(header_at, &h, sizeof h))) error = kEfault;
  return error;
}

// recvmsg_x() and sendmsg_x(): headers with a length after each; how many were done.
Result many_messages(const File& file, const uint64_t* a, bool send) {
  constexpr uint64_t kStep = sizeof(MessageHeader) + 8;
  const auto count = std::min<uint32_t>(static_cast<uint32_t>(a[2]), 1024);
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t at = a[1] + i * kStep;
    uint64_t size = 0;
    const uint32_t flags = static_cast<uint32_t>(a[3]) | (i ? channels::kDontWait : 0);
    const int error = send ? send_message(file, at, flags, &size) : receive_message(file, at, flags, &size);
    if (error) return i ? Result{0, i} : Result{error};
    if (!send && !space::copy_out(at + sizeof(MessageHeader), &size, sizeof size)) return {kEfault};
  }
  return {0, count};
}

// ---- options ----

constexpr uint32_t kSendSize = 0x1001, kReceiveSize = 0x1002, kSendLow = 0x1003, kReceiveLow = 0x1004, kSendLimit = 0x1005,
                   kReceiveLimit = 0x1006, kError = 0x1007, kType = 0x1008, kReadable = 0x1020, kNoSignalOption = 0x1022,
                   kWritten = 0x1024, kAccepts = 2;

int give(uint64_t to, uint64_t size_at, const void* value, uint32_t size) {
  uint32_t room;
  if (!space::copy_in(&room, size_at, sizeof room)) return kEfault;
  room = std::min(room, size);
  return (!room || space::copy_out(to, value, room)) && space::copy_out(size_at, &room, sizeof room) ? 0 : kEfault;
}

// Who is at the other end of a local socket.
int get_local_option(const File& file, uint32_t option, uint64_t to, uint64_t size_at) {
  const channels::Info info = channels::info(file.channel);
  const channels::Peer& peer = info.peer;
  if (!info.connected) return option >= 1 && option <= 6 ? kEnotconn : kEnoprotoopt;
  switch (option) {
    case 1: {  // LOCAL_PEERCRED
      uint32_t credentials[19] = {0, peer.uid, 1, peer.gid};
      return give(to, size_at, credentials, sizeof credentials);
    }
    case 2: case 3: return give(to, size_at, &peer.pid, sizeof peer.pid);
    case 4: case 5: {
      uint8_t uuid[16] = {};
      memcpy(uuid, &peer.pid, sizeof peer.pid);
      return give(to, size_at, uuid, sizeof uuid);
    }
    case 6: {  // LOCAL_PEERTOKEN
      const uint32_t token[8] = {peer.ruid, peer.uid, peer.gid, peer.ruid, peer.rgid, static_cast<uint32_t>(peer.pid),
                                 static_cast<uint32_t>(proc::asid()), 1};
      return give(to, size_at, token, sizeof token);
    }
    default: return kEnoprotoopt;
  }
}

// TCP_CONNECTION_INFO and TCP_INFO, as far as something is known.
int get_connection(const channels::Info& info, bool full, uint64_t to, uint64_t size_at) {
  constexpr uint32_t kListens = 1, kSaidHello = 2, kEstablished = 4, kCloses = 5, kSegment = net::kEthernetMtu - 40, kWindow = 65535;
  uint32_t words[106] = {};
  words[0] = info.listening ? kListens : info.connecting ? kSaidHello : info.connected ? kEstablished : info.ended ? kCloses : 0;
  if (!full) {
    words[4] = kSegment;
    words[7] = words[9] = kWindow;
    return give(to, size_at, words, 112);
  }
  words[3] = words[4] = kSegment;
  words[11] = words[12] = kWindow;
  if (info.connected) words[15] = net::is_local(info.remote.ip) ? net::kLoopbackIndex : net::kEthernetIndex;
  return give(to, size_at, words, sizeof words);
}

int get_option(const File& file, const uint64_t* a) {
  const auto level = static_cast<int32_t>(a[1]);
  const auto option = static_cast<uint32_t>(a[2]);
  const channels::Info info = channels::info(file.channel);
  if (level == 0 && info.domain == channels::kLocal) return get_local_option(file, option, a[3], a[4]);
  uint32_t value = 0;
  constexpr int32_t kTcpLevel = 6;
  constexpr uint32_t kConnectionInfo = 0x106, kTcpInfo = 0x200, kOutInterface = 9696;
  if (level == kTcpLevel && (option == kConnectionInfo || option == kTcpInfo)) return get_connection(info, option == kTcpInfo, a[3], a[4]);
  if ((level == kIpLevel || level == kIp6Level) && option == kOutInterface)
    value = !info.connected ? 0 : net::is_local(info.remote.ip) ? net::kLoopbackIndex : net::kEthernetIndex;
  else if (const uint32_t bit = arrival_option(level, option))
    value = (channels::options(file.channel).arrival & bit) != 0;
  if (level == kSocketLevel) {
    const channels::Options o = channels::options(file.channel);
    switch (option) {
      case kAccepts: value = info.listening ? kAccepts : 0; break;
      case kSendSize: value = o.send_size; break;
      case kReceiveSize: value = o.receive_size; break;
      case kSendLow: value = o.send_low; break;
      case kReceiveLow: value = o.receive_low; break;
      case kSendLimit: case kReceiveLimit: {
        const int64_t limit = option == kSendLimit ? o.send_limit : o.receive_limit;
        const int64_t time[2] = {limit / 1000000000, limit / 1000 % 1000000};
        return give(a[3], a[4], time, sizeof time);
      }
      case kError: value = static_cast<uint32_t>(channels::take_error(file.channel)); break;
      case kType: value = static_cast<uint32_t>(info.type); break;
      case kReadable: {
        idroid::fd_events::State s;
        channels::state(file.channel, &s);
        value = static_cast<uint32_t>(s.read_bytes);
        break;
      }
      case kWritten: break;
      case kNoSignalOption: value = o.no_signal; break;
      case 0x1108: case 0x1111: case 0x1120: {  // whom it stands for, and its NECP client and listener
        const uint8_t none[16] = {};
        return give(a[3], a[4], none, sizeof none);
      }
      case 0x80: case 0x1080: return give(a[3], a[4], "\0\0\0\0\0\0\0", 8);  // SO_LINGER
      default: value = option < 0x1000 ? o.flags & option : 0; break;
    }
  }
  return give(a[3], a[4], &value, sizeof value);
}

int set_option(const File& file, const uint64_t* a) {
  const auto level = static_cast<int32_t>(a[1]);
  const auto option = static_cast<uint32_t>(a[2]), size = static_cast<uint32_t>(a[4]);
  channels::Options o = channels::options(file.channel);
  if (level != kSocketLevel) {
    uint32_t on = 0;
    const uint32_t bit = arrival_option(level, option);
    if (!bit) return 0;
    if (!space::copy_in(&on, a[3], std::min<uint32_t>(size, sizeof on))) return kEfault;
    o.arrival = on ? o.arrival | bit : o.arrival & ~bit;
    channels::set_options(file.channel, o);
    return 0;
  }
  if (option == kSendLimit || option == kReceiveLimit) {
    int64_t time[2];
    if (size < sizeof time) return kEinval;
    if (!space::copy_in(time, a[3], sizeof time)) return kEfault;
    const int64_t limit = std::clamp<int64_t>(time[0], 0, 1000000000) * 1000000000 + static_cast<int32_t>(time[1]) * 1000LL;
    (option == kSendLimit ? o.send_limit : o.receive_limit) = limit;
  } else {
    constexpr uint32_t kMostRoom = 8 << 20;
    uint32_t value;
    if (size < sizeof value) return option > 0x1024 ? 0 : kEinval;
    if (!space::copy_in(&value, a[3], sizeof value)) return kEfault;
    switch (option) {
      case kSendSize: case kReceiveSize:
        if (!value) return kEinval;
        (option == kSendSize ? o.send_size : o.receive_size) = std::min(value, kMostRoom);
        break;
      case kSendLow: o.send_low = value; break;
      case kReceiveLow: o.receive_low = value; break;
      case kNoSignalOption: o.no_signal = value; break;
      default:
        if (option >= 0x1000) return 0;
        o.flags = value ? o.flags | option : o.flags & ~option;
        break;
    }
  }
  channels::set_options(file.channel, o);
  return 0;
}

// SIOCGCONNINFO64
int connection_info(const channels::Info& info, uint64_t argument) {
  struct {
    uint32_t connection, flags, index;
    int32_t error;
    uint64_t source;
    uint32_t source_size, pad;
    uint64_t destination;
    uint32_t destination_size, extra_type;
    uint64_t extra;
    uint32_t extra_size, pad2;
  } request;
  static_assert(sizeof request == 64);
  constexpr uint32_t kConnected = 2, kPreferred = 0x80;
  if (!space::copy_in(&request, argument, sizeof request)) return kEfault;
  if (info.domain != channels::kInternet && info.domain != channels::kInternet6) return kEnotsup;
  if (!info.connected) return kEnotconn;
  request.flags = kConnected | kPreferred;
  request.index = net::is_local(info.remote.ip) ? net::kLoopbackIndex : net::kEthernetIndex;
  request.error = 0;
  request.extra_type = request.extra_size = 0;
  const auto give_end = [&](const net::Endpoint& end, uint64_t to, uint32_t* size) {
    const std::string address = net::format(info.domain, end);
    const uint32_t n = std::min(*size, static_cast<uint32_t>(address.size()));
    *size = static_cast<uint32_t>(address.size());
    return !to || !n || space::copy_out(to, address.data(), n);
  };
  return give_end(info.local, request.source, &request.source_size) &&
                 give_end(info.remote, request.destination, &request.destination_size) &&
                 space::copy_out(argument, &request, sizeof request)
             ? 0
             : kEfault;
}

// Of /dev/bpf (bsd/net/bpf.h). Whatever is set, only answers to the reader's own requests come.
int packet_control(uint32_t request, uint64_t argument) {
  constexpr uint32_t kReturns = 0x40000000, kBuffer = 4096, kEthernet = 1;
  const auto answer = [&](uint32_t v) { return space::copy_out(argument, &v, sizeof v) ? 0 : kEfault; };
  switch (request) {
    case 0x40044266: case 0xC0044266: return answer(kBuffer);  // BIOCGBLEN, BIOCSBLEN
    case 0x4004426A: return answer(kEthernet);                 // BIOCGDLT
    case 0x40044271: return answer(1 | 1 << 16);               // BIOCVERSION
    default: break;
  }
  if (!(request & kReturns)) return 0;
  logf("ikernel: missing ioctl %#x of /dev/bpf", request);
  return kEinval;
}

// ---- files in ports ----

Result port_of_file(uint64_t fd, uint64_t name_at) {
  const FileRef file = files::file_of(fd);
  uint32_t parcel;
  if (!file) return {kEbadf};
  if (const int error = parcels::make(*file, &parcel)) return {error};
  const uint32_t name = idroid::ipc::kobject_port(idroid::mig::Kobj::kFileport, parcel);
  return {space::copy_out(name_at, &name, sizeof name) ? 0 : kEfault};
}
Result file_of_port(uint64_t name) {
  uint64_t parcel;
  FileRef file;
  if (idroid::ipc::kobject_of(static_cast<uint32_t>(name), &parcel) != idroid::mig::Kobj::kFileport) return {kEinval};
  if (const int error = parcels::open(static_cast<uint32_t>(parcel), &file)) return {error};
  return files::install(std::move(file), true);
}

bool socket_call(int number, const uint64_t* a, Result* result) {
  switch (number) {
    case B_bind: case B_listen: case B_connect: case B_connect_nocancel: case B_accept: case B_accept_nocancel:
    case B_getsockname: case B_getpeername: case B_sendto: case B_sendto_nocancel: case B_recvfrom:
    case B_recvfrom_nocancel: case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
    case B_sendmsg_x: case B_recvmsg_x: case B_shutdown: case B_getsockopt: case B_setsockopt: case B_disconnectx:
    case B_connectx: break;
    default: return false;
  }
  int error;
  const FileRef ref = socket_of(a[0], &error);
  *result = {error};
  if (error) return true;
  File& file = *ref;
  const uint32_t w2 = static_cast<uint32_t>(a[2]), w3 = static_cast<uint32_t>(a[3]);
  const auto done = [&](Result r) {
    *result = r;
    return true;
  };
  uint64_t size = 0;
  switch (number) {
    case B_bind: return done({bind(file, a[1], w2)});
    case B_listen: return done({channels::listen(file.channel, static_cast<int>(a[1]))});
    case B_connect: case B_connect_nocancel: return done({connect(file, a[1], w2)});
    case B_connectx: return done({connect_ends(file, a)});
    case B_disconnectx: return done({channels::disconnect(file.channel)});
    case B_accept: case B_accept_nocancel: return done(accept(file, a[1], a[2]));
    case B_getsockname:
      return done({give_address(channels::name(file.channel), channels::info(file.channel).domain, a[1], a[2])});
    case B_getpeername: {
      std::string name;
      if (const int none = channels::peer_name(file.channel, &name)) return done({none});
      return done({give_address(name, channels::info(file.channel).domain, a[1], a[2])});
    }
    case B_sendto: case B_sendto_nocancel: {
      if (a[2] > kMostBytes) return done({kEmsgsize});
      std::vector<uint8_t> data(a[2]);
      if (a[2] && !space::copy_in(data.data(), a[1], a[2])) return done({kEfault});
      error = send_to(file, data, {}, a[4], static_cast<uint32_t>(a[5]), w3, &size);
      return done({error, size});
    }
    case B_recvfrom: case B_recvfrom_nocancel: {
      channels::Received got;
      if (a[2] > INT32_MAX) return done({kEinval});
      if (a[2] && !space::accessible(a[1], a[2], true)) return done({kEfault});
      if ((error = channels::receive(file.channel, a[2], w3, &got))) return done({error});
      drop_all(got.parcels);
      if (!got.data.empty() && !space::copy_out(a[1], got.data.data(), got.data.size())) return done({kEfault});
      error = give_address(got.from, channels::info(file.channel).domain, a[4], a[5]);
      return done({error, got.data.size()});
    }
    case B_sendmsg: case B_sendmsg_nocancel: error = send_message(file, a[1], w2, &size); return done({error, size});
    case B_recvmsg: case B_recvmsg_nocancel: error = receive_message(file, a[1], w2, &size); return done({error, size});
    case B_sendmsg_x: return done(many_messages(file, a, true));
    case B_recvmsg_x: return done(many_messages(file, a, false));
    case B_shutdown: return done({channels::shut_down(file.channel, static_cast<int>(a[1]))});
    case B_getsockopt: return done({get_option(file, a)});
    default: return done({set_option(file, a)});
  }
}

}  // namespace

bool call(int number, const uint64_t* a, Result* result) {
  switch (number) {
    case B_pipe: *result = make_two(true, channels::kLocal, channels::kStream, 0); return true;
    case B_pipe2: {
      const auto flags = static_cast<uint32_t>(a[1]);
      *result = flags & ~(kNonBlock | kCloseOnExec | kCloseOnFork) ? Result{kEinval}
                : make_two(true, channels::kLocal, channels::kStream, 0, flags);
      return true;
    }
    case B_socket: *result = make(a); return true;
    case B_socketpair: *result = make_two(false, static_cast<int>(a[0]), static_cast<int>(a[1]), a[3]); return true;
    case B_socket_delegate: *result = make(a); return true;
    case B_fileport_makeport: *result = port_of_file(a[0], a[1]); return true;
    case B_fileport_makefd: *result = file_of_port(a[0]); return true;
    default: return socket_call(number, a, result);
  }
}

int open_packets(uint32_t flags, FileRef* out) {
  constexpr int kEacces = 13;
  uint32_t id;
  if (proc::cred().euid) return kEacces;
  if (const int error = channels::make_packets(&id)) return error;
  *out = file_for(id, flags & 3);
  if (flags & kNonBlock) {
    channels::Options o = channels::options(id);
    o.nonblocking = true;
    channels::set_options(id, o);
  }
  return 0;
}

namespace {
int open_line(const char* program, channels::Host host, uint32_t room, uint32_t flags, FileRef* out) {
  constexpr int kEacces = 13;
  constexpr uint32_t kReadWrite = 2;
  uint32_t id;
  if (strcmp(idroid::g_exe_path, program) || (flags & 3) != kReadWrite) return kEacces;
  if (const int error = channels::make_line(host, room, &id)) return error;
  *out = file_for(id, kReadWrite);
  return 0;
}
}  // namespace

int open_camera(uint32_t flags, FileRef* out) {
  constexpr uint32_t kRoom = 5 << 20;  // two pictures
  return open_line("/usr/libexec/cameracaptured", channels::Host::kCamera, kRoom, flags, out);
}
int open_requests(uint32_t flags, FileRef* out) {
  constexpr uint32_t kRoom = 64 * 1024;
  return open_line("/usr/libexec/idroid-installd", channels::Host::kHelper, kRoom, flags, out);
}

int open_silent(FileRef* out) {
  uint32_t id;
  if (const int error = channels::make(channels::kLocal, channels::kDatagram, 0, &id)) return error;
  *out = file_for(id, 0);  // without a name, so nobody can send to it
  return 0;
}

Result transfer(File& file, void* memory, uint32_t size, bool write) {
  if (write) {
    uint64_t sent;
    const std::vector<uint8_t> data(static_cast<uint8_t*>(memory), static_cast<uint8_t*>(memory) + size);
    const int error = channels::send(file.channel, data.data(), size, {}, nullptr, 0, &sent);
    return {sent_result(file, 0, error), sent};
  }
  channels::Received got;
  if (const int error = channels::receive(file.channel, size, 0, &got)) return {error};
  drop_all(got.parcels);
  if (!got.data.empty()) memcpy(memory, got.data.data(), got.data.size());
  return {0, got.data.size()};
}

bool file_control(File& file, uint32_t command, uint64_t argument, Result* result) {
  channels::Options o = channels::options(file.channel);
  switch (command) {
    case 3: *result = {0, (file.flags & 3u) | (o.nonblocking ? kNonBlock : 0)}; return true;
    case 4: o.nonblocking = argument & kNonBlock; break;
    case 73: o.no_signal = argument; break;  // F_SETNOSIGPIPE
    case 74: *result = {0, o.no_signal}; return true;
    default: return false;
  }
  channels::set_options(file.channel, o);
  *result = {};
  return true;
}

Result device_control(File& file, uint32_t request, uint64_t argument) {
  const channels::Info info = channels::info(file.channel);
  switch (request) {
    case 0x8004667E: {  // FIONBIO
      int32_t on;
      if (!space::copy_in(&on, argument, sizeof on)) return {kEfault};
      channels::Options o = channels::options(file.channel);
      o.nonblocking = on;
      channels::set_options(file.channel, o);
      return {};
    }
    case 0x4004667F: {  // FIONREAD
      const auto ready = static_cast<int32_t>(info.readable);
      return {space::copy_out(argument, &ready, sizeof ready) ? 0 : kEfault};
    }
    case 0x8004667D: case 0x8004667C: return {};  // FIOASYNC, FIOSETOWN
    case 0x40047307: {                            // SIOCATMARK
      const int32_t mark = 0;
      return {space::copy_out(argument, &mark, sizeof mark) ? 0 : kEfault};
    }
    case 0xC0644E03: return {kEnoent};  // CTLIOCGINFO: no kernel control has this name
    case 0x800C6502: return {};         // SIOCSKEVFILT: no kernel event ever comes
    case 0x40046501: {                  // SIOCGKEVID
      const uint32_t last = 0;
      return {space::copy_out(argument, &last, sizeof last) ? 0 : kEfault};
    }
    default: break;
  }
  if (info.pipe) return {kEnotty};
  if (info.domain == channels::kPackets) return {packet_control(request, argument)};
  if (request == 0xC0407398) return {connection_info(info, argument)};
  if ((request & 0xFF00) == 'i' << 8) return {interfaces::control(request, argument)};
  logf("ikernel: missing ioctl %#x of a socket", request);
  return {kEnotty};
}

void describe(const File& file, FileInfo* out) {
  const channels::Info info = channels::info(file.channel);
  *out = {};
  out->mode = info.pipe ? kModeFifo | 0600 : kModeSocket | 0666;
  out->inode = info.serial;
  out->size = info.readable;
  out->uid = proc::cred().euid;
  out->gid = proc::cred().egid;
}

}  // namespace idw::ikernel::sockets
