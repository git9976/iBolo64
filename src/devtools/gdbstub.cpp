// SPDX-License-Identifier: GPL-3.0-or-later

#include "devtools/gdbstub.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "base/log.h"
#include "vm/guest_space.h"
#include "wrappers/guest_cpu.h"
#include "xnu/proc.h"

namespace idw::devtools::gdbstub {
namespace {

struct SharedSlot {
  std::atomic<uint32_t> seq;
  std::atomic<int32_t> target_pid;
  std::atomic<uint16_t> requested_port;
  std::atomic<uint16_t> bound_port;
  std::atomic<uint32_t> ack_seq;
};

SharedSlot* g_slot = nullptr;
std::atomic<uint32_t> g_seen_seq{0};

SRWLOCK g_lock = SRWLOCK_INIT;
std::set<uint64_t> g_breakpoints;
std::atomic<bool> g_active{false};
std::atomic<bool> g_wait_on_entry{false};
std::atomic<bool> g_single_step{false};
std::atomic<uint16_t> g_listen_port{0};
SOCKET g_client = INVALID_SOCKET;
bool g_no_ack = false;
bool g_wsa_started = false;

constexpr uint64_t kAddrMask = 0x7FFFFFFFFFull;

bool ensure_wsa() {
  if (g_wsa_started) return true;
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
  g_wsa_started = true;
  return true;
}

uint8_t checksum(const std::string& s) {
  uint8_t sum = 0;
  for (unsigned char c : s) sum = static_cast<uint8_t>(sum + c);
  return sum;
}

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string to_hex(const void* data, size_t n) {
  static constexpr char kHex[] = "0123456789abcdef";
  const auto* p = static_cast<const uint8_t*>(data);
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    out.push_back(kHex[p[i] >> 4]);
    out.push_back(kHex[p[i] & 0xF]);
  }
  return out;
}

bool from_hex(const std::string& hex, std::vector<uint8_t>* out) {
  if (hex.size() & 1) return false;
  out->clear();
  out->reserve(hex.size() / 2);
  for (size_t i = 0; i < hex.size(); i += 2) {
    const int hi = hex_val(hex[i]);
    const int lo = hex_val(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out->push_back(static_cast<uint8_t>((hi << 4) | lo));
  }
  return true;
}

bool send_all(SOCKET s, const char* data, size_t n) {
  while (n > 0) {
    const int w = send(s, data, static_cast<int>(std::min<size_t>(n, 65536)), 0);
    if (w <= 0) return false;
    data += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool send_packet(SOCKET s, const std::string& payload) {
  char tail[4];
  snprintf(tail, sizeof tail, "#%02x", checksum(payload));
  std::string pkt;
  pkt.reserve(payload.size() + 4);
  pkt.push_back('$');
  pkt += payload;
  pkt.append(tail, 3);
  return send_all(s, pkt.data(), pkt.size());
}

bool recv_packet(SOCKET s, std::string* out) {
  out->clear();
  char c = 0;
  for (;;) {
    const int n = recv(s, &c, 1, 0);
    if (n <= 0) return false;
    if (c == 0x03) {
      *out = "\x03";
      return true;
    }
    if (c == '$') break;
  }
  for (;;) {
    const int n = recv(s, &c, 1, 0);
    if (n <= 0) return false;
    if (c == '#') break;
    if (c == '}') {
      if (recv(s, &c, 1, 0) <= 0) return false;
      c ^= 0x20;
    }
    out->push_back(c);
    if (out->size() > (16u << 20)) return false;
  }
  char csum[2];
  for (int i = 0; i < 2; ++i) {
    if (recv(s, &csum[i], 1, 0) <= 0) return false;
  }
  if (!g_no_ack) send_all(s, "+", 1);
  return true;
}

std::string stop_reply(int signal, const GuestCpu& cpu) {
  char buf[128];
  const int32_t pid = idroid::proc::self_pid();
  snprintf(buf, sizeof buf, "T%02xthread:%x;threads:%x;20:%s;",
           signal & 0xFF, static_cast<unsigned>(pid), static_cast<unsigned>(pid),
           [&] {
             const uint64_t pc = cpu.pc();
             return to_hex(&pc, sizeof pc);
           }().c_str());
  return buf;
}

std::string read_gpr(const GuestCpu& cpu) {
  std::string out;
  for (unsigned i = 0; i < 31; ++i) {
    const uint64_t v = cpu.x(i);
    out += to_hex(&v, sizeof v);
  }
  const uint64_t sp = cpu.sp();
  const uint64_t pc = cpu.pc();
  const uint32_t cpsr = cpu.pstate();
  out += to_hex(&sp, sizeof sp);
  out += to_hex(&pc, sizeof pc);
  out += to_hex(&cpsr, sizeof cpsr);
  return out;
}

bool write_gpr(GuestCpu& cpu, const std::vector<uint8_t>& bytes) {
  if (bytes.size() < 33 * 8 + 4) return false;
  uint64_t v = 0;
  for (unsigned i = 0; i < 31; ++i) {
    memcpy(&v, bytes.data() + i * 8, 8);
    cpu.set_x(i, v);
  }
  memcpy(&v, bytes.data() + 31 * 8, 8);
  cpu.set_sp(v);
  memcpy(&v, bytes.data() + 32 * 8, 8);
  cpu.set_pc(v);
  uint32_t cpsr = 0;
  memcpy(&cpsr, bytes.data() + 33 * 8, 4);
  cpu.set_pstate(cpsr);
  return true;
}

std::string register_info(unsigned idx) {
  char buf[192];
  if (idx < 31) {
    const char* role = (idx == 29) ? "alt-name:fp;generic:fp;" : (idx == 30) ? "alt-name:lr;generic:ra;" : "";
    snprintf(buf, sizeof buf, "name:x%u;bitsize:64;offset:%u;encoding:uint;format:hex;set:General Purpose Registers;%s",
             idx, idx * 8, role);
    return buf;
  }
  if (idx == 31) {
    return "name:sp;bitsize:64;offset:248;encoding:uint;format:hex;set:General Purpose Registers;generic:sp;";
  }
  if (idx == 32) {
    return "name:pc;bitsize:64;offset:256;encoding:uint;format:hex;set:General Purpose Registers;generic:pc;";
  }
  if (idx == 33) {
    return "name:cpsr;bitsize:32;offset:264;encoding:uint;format:hex;set:General Purpose Registers;generic:flags;";
  }
  return "E45";
}

void set_breakpoint(uint64_t addr, bool add) {
  addr &= kAddrMask;
  AcquireSRWLockExclusive(&g_lock);
  if (add) g_breakpoints.insert(addr);
  else g_breakpoints.erase(addr);
  ReleaseSRWLockExclusive(&g_lock);
  GuestCpu::invalidate_all(addr, 4);
}

void clear_all_breakpoints() {
  std::vector<uint64_t> old;
  AcquireSRWLockExclusive(&g_lock);
  old.assign(g_breakpoints.begin(), g_breakpoints.end());
  g_breakpoints.clear();
  ReleaseSRWLockExclusive(&g_lock);
  for (uint64_t addr : old) GuestCpu::invalidate_all(addr, 4);
}

void debug_loop(GuestCpu& cpu, int signal) {
  if (g_client == INVALID_SOCKET) return;
  send_packet(g_client, stop_reply(signal, cpu));
  std::string cmd;
  while (recv_packet(g_client, &cmd)) {
    if (cmd.empty()) continue;
    if (cmd == "\x03") {
      send_packet(g_client, stop_reply(2, cpu));
      continue;
    }
    if (cmd == "?") {
      send_packet(g_client, stop_reply(signal, cpu));
    } else if (cmd == "QStartNoAckMode") {
      g_no_ack = true;
      send_packet(g_client, "OK");
    } else if (cmd == "QListThreadsInStopReply") {
      send_packet(g_client, "OK");
    } else if (cmd.starts_with("qSupported")) {
      send_packet(g_client, "PacketSize=40000;QStartNoAckMode+;QListThreadsInStopReply+;vContSupported+");
    } else if (cmd == "qHostInfo") {
      send_packet(g_client, "cputype:16777228;cpusubtype:0;triple:arm64-apple-ios;ostype:ios;endian:little;ptrsize:8;");
    } else if (cmd == "qProcessInfo") {
      char buf[160];
      snprintf(buf, sizeof buf, "pid:%x;cputype:100000c;cpusubtype:0;triple:arm64-apple-ios;ostype:ios;endian:little;ptrsize:8;",
               static_cast<unsigned>(idroid::proc::self_pid()));
      send_packet(g_client, buf);
    } else if (cmd == "qC") {
      char buf[32];
      snprintf(buf, sizeof buf, "QC%x", static_cast<unsigned>(idroid::proc::self_pid()));
      send_packet(g_client, buf);
    } else if (cmd == "qfThreadInfo") {
      char buf[32];
      snprintf(buf, sizeof buf, "m%x", static_cast<unsigned>(idroid::proc::self_pid()));
      send_packet(g_client, buf);
    } else if (cmd == "qsThreadInfo") {
      send_packet(g_client, "l");
    } else if (cmd.starts_with("qRegisterInfo")) {
      const unsigned idx = static_cast<unsigned>(strtoul(cmd.c_str() + 13, nullptr, 16));
      send_packet(g_client, register_info(idx));
    } else if (cmd.starts_with("H")) {
      send_packet(g_client, "OK");
    } else if (cmd == "g") {
      send_packet(g_client, read_gpr(cpu));
    } else if (cmd.starts_with("G")) {
      std::vector<uint8_t> bytes;
      send_packet(g_client, from_hex(cmd.substr(1), &bytes) && write_gpr(cpu, bytes) ? "OK" : "E01");
    } else if (cmd.starts_with("p")) {
      const unsigned idx = static_cast<unsigned>(strtoul(cmd.c_str() + 1, nullptr, 16));
      if (idx < 31) {
        const uint64_t v = cpu.x(idx);
        send_packet(g_client, to_hex(&v, sizeof v));
      } else if (idx == 31) {
        const uint64_t v = cpu.sp();
        send_packet(g_client, to_hex(&v, sizeof v));
      } else if (idx == 32) {
        const uint64_t v = cpu.pc();
        send_packet(g_client, to_hex(&v, sizeof v));
      } else if (idx == 33) {
        const uint32_t v = cpu.pstate();
        send_packet(g_client, to_hex(&v, sizeof v));
      } else {
        send_packet(g_client, "E45");
      }
    } else if (cmd.starts_with("P")) {
      const size_t eq = cmd.find('=');
      if (eq == std::string::npos) {
        send_packet(g_client, "E01");
      } else {
        const unsigned idx = static_cast<unsigned>(strtoul(cmd.c_str() + 1, nullptr, 16));
        std::vector<uint8_t> bytes;
        if (!from_hex(cmd.substr(eq + 1), &bytes)) {
          send_packet(g_client, "E01");
        } else if (idx < 31 && bytes.size() == 8) {
          uint64_t v;
          memcpy(&v, bytes.data(), 8);
          cpu.set_x(idx, v);
          send_packet(g_client, "OK");
        } else if (idx == 31 && bytes.size() == 8) {
          uint64_t v;
          memcpy(&v, bytes.data(), 8);
          cpu.set_sp(v);
          send_packet(g_client, "OK");
        } else if (idx == 32 && bytes.size() == 8) {
          uint64_t v;
          memcpy(&v, bytes.data(), 8);
          cpu.set_pc(v);
          send_packet(g_client, "OK");
        } else if (idx == 33 && bytes.size() == 4) {
          uint32_t v;
          memcpy(&v, bytes.data(), 4);
          cpu.set_pstate(v);
          send_packet(g_client, "OK");
        } else {
          send_packet(g_client, "E01");
        }
      }
    } else if (cmd.starts_with("m")) {
      const size_t comma = cmd.find(',');
      if (comma == std::string::npos) {
        send_packet(g_client, "E01");
      } else {
        const uint64_t addr = strtoull(cmd.c_str() + 1, nullptr, 16) & kAddrMask;
        const size_t len = std::min<size_t>(strtoull(cmd.c_str() + comma + 1, nullptr, 16), 1u << 20);
        std::vector<uint8_t> buf(len);
        if (len == 0 || guest_space::copy_in(buf.data(), addr, len)) {
          send_packet(g_client, to_hex(buf.data(), len));
        } else {
          send_packet(g_client, "E08");
        }
      }
    } else if (cmd.starts_with("M")) {
      const size_t comma = cmd.find(',');
      const size_t colon = cmd.find(':');
      if (comma == std::string::npos || colon == std::string::npos) {
        send_packet(g_client, "E01");
      } else {
        const uint64_t addr = strtoull(cmd.c_str() + 1, nullptr, 16) & kAddrMask;
        std::vector<uint8_t> bytes;
        if (from_hex(cmd.substr(colon + 1), &bytes) &&
            (bytes.empty() || guest_space::copy_out(addr, bytes.data(), bytes.size()))) {
          GuestCpu::invalidate_all(addr, bytes.size());
          send_packet(g_client, "OK");
        } else {
          send_packet(g_client, "E08");
        }
      }
    } else if (cmd.starts_with("Z0,") || cmd.starts_with("Z1,")) {
      const uint64_t addr = strtoull(cmd.c_str() + 3, nullptr, 16);
      set_breakpoint(addr, true);
      send_packet(g_client, "OK");
    } else if (cmd.starts_with("z0,") || cmd.starts_with("z1,")) {
      const uint64_t addr = strtoull(cmd.c_str() + 3, nullptr, 16);
      set_breakpoint(addr, false);
      send_packet(g_client, "OK");
    } else if (cmd.starts_with("qMemoryRegionInfo:")) {
      const uint64_t addr = strtoull(cmd.c_str() + 18, nullptr, 16) & kAddrMask;
      const bool rw = guest_space::accessible(addr, 4, true);
      const bool r = rw || guest_space::accessible(addr, 4, false);
      const bool x = guest_space::executable(addr);
      if (!r && !x) {
        send_packet(g_client, "error:unmapped;");
      } else {
        char buf[128];
        std::string perms;
        if (r) perms += 'r';
        if (rw) perms += 'w';
        if (x) perms += 'x';
        snprintf(buf, sizeof buf, "start:%llx;size:1000;permissions:%s;",
                 static_cast<unsigned long long>(addr & ~0xFFFull), perms.c_str());
        send_packet(g_client, buf);
      }
    } else if (cmd == "vCont?") {
      send_packet(g_client, "vCont;c;C;s;S");
    } else if (cmd == "c" || cmd.starts_with("C") || cmd.starts_with("vCont;c") || cmd.starts_with("vCont;C")) {
      g_single_step.store(false, std::memory_order_release);
      return;
    } else if (cmd == "s" || cmd.starts_with("S") || cmd.starts_with("vCont;s") || cmd.starts_with("vCont;S")) {
      g_single_step.store(true, std::memory_order_release);
      return;
    } else if (cmd == "D") {
      clear_all_breakpoints();
      g_active.store(false, std::memory_order_release);
      g_single_step.store(false, std::memory_order_release);
      send_packet(g_client, "OK");
      closesocket(g_client);
      g_client = INVALID_SOCKET;
      return;
    } else if (cmd == "k") {
      send_packet(g_client, "OK");
      ExitProcess(0);
    } else {
      send_packet(g_client, "");
    }
  }
  clear_all_breakpoints();
  g_active.store(false, std::memory_order_release);
  if (g_client != INVALID_SOCKET) {
    closesocket(g_client);
    g_client = INVALID_SOCKET;
  }
}

uint16_t accept_loop(uint16_t port) {
  if (!ensure_wsa()) return 0;
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) return 0;
  int yes = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 || listen(listener, 1) != 0) {
    closesocket(listener);
    return 0;
  }
  int len = sizeof addr;
  if (getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    closesocket(listener);
    return 0;
  }
  const uint16_t bound = ntohs(addr.sin_port);
  g_listen_port.store(bound, std::memory_order_release);
  g_active.store(true, std::memory_order_release);
  g_no_ack = false;
  logf("density-gdbstub: listening on 127.0.0.1:%u (pid %d)", static_cast<unsigned>(bound), idroid::proc::self_pid());
  if (g_slot) {
    g_slot->bound_port.store(bound, std::memory_order_release);
    g_slot->ack_seq.store(g_slot->seq.load(std::memory_order_acquire), std::memory_order_release);
  }
  g_client = accept(listener, nullptr, nullptr);
  closesocket(listener);
  return g_client != INVALID_SOCKET ? bound : 0;
}

}  // namespace

void init_shared(void* slot) { g_slot = static_cast<SharedSlot*>(slot); }

uint16_t request_attach(int32_t pid, uint16_t port, uint32_t timeout_ms) {
  if (!g_slot || pid <= 0) return 0;
  const uint32_t seq = g_slot->seq.load(std::memory_order_relaxed) + 1;
  g_slot->bound_port.store(0, std::memory_order_relaxed);
  g_slot->requested_port.store(port, std::memory_order_relaxed);
  g_slot->target_pid.store(pid, std::memory_order_relaxed);
  g_slot->seq.store(seq, std::memory_order_release);
  const ULONGLONG start = GetTickCount64();
  while (GetTickCount64() - start < timeout_ms) {
    if (g_slot->ack_seq.load(std::memory_order_acquire) == seq) {
      return g_slot->bound_port.load(std::memory_order_acquire);
    }
    Sleep(20);
  }
  return 0;
}

uint16_t start_for_current(uint16_t port, bool wait_for_client) {
  if (g_active.load(std::memory_order_acquire)) return g_listen_port.load(std::memory_order_acquire);
  if (wait_for_client) {
    g_wait_on_entry.store(true, std::memory_order_release);
    g_active.store(true, std::memory_order_release);
    g_listen_port.store(port, std::memory_order_release);
    return port;
  }
  return accept_loop(port);
}

void poll_attach(GuestCpu& cpu) {
  if (g_wait_on_entry.load(std::memory_order_relaxed)) {
    g_wait_on_entry.store(false, std::memory_order_release);
    if (accept_loop(g_listen_port.load(std::memory_order_acquire))) {
      debug_loop(cpu, 5);
    }
    return;
  }
  if (g_single_step.load(std::memory_order_relaxed) && g_client != INVALID_SOCKET) {
    g_single_step.store(false, std::memory_order_release);
    debug_loop(cpu, 5);
    return;
  }
  if (!g_slot) return;
  const uint32_t seq = g_slot->seq.load(std::memory_order_relaxed);
  if (seq == g_seen_seq.load(std::memory_order_relaxed)) return;
  if (g_slot->target_pid.load(std::memory_order_acquire) != idroid::proc::self_pid()) return;
  g_seen_seq.store(seq, std::memory_order_relaxed);
  if (accept_loop(g_slot->requested_port.load(std::memory_order_acquire))) {
    debug_loop(cpu, 5);
  }
}

bool has_breakpoint(uint64_t pc) {
  if (!g_active.load(std::memory_order_relaxed)) return false;
  pc &= kAddrMask;
  AcquireSRWLockShared(&g_lock);
  const bool hit = g_breakpoints.find(pc) != g_breakpoints.end();
  ReleaseSRWLockShared(&g_lock);
  return hit;
}

bool active() { return g_active.load(std::memory_order_relaxed); }

bool handle_fault(GuestCpu& cpu, const GuestFault& fault) {
  if (!g_active.load(std::memory_order_acquire) || g_client == INVALID_SOCKET) return false;
  const int sig = (fault.kind == GuestFault::Kind::kBreakpoint) ? 5 : 11;
  debug_loop(cpu, sig);
  return g_active.load(std::memory_order_acquire);
}

}  // namespace idw::devtools::gdbstub
