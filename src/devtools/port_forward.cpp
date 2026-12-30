// SPDX-License-Identifier: GPL-3.0-or-later

#include "devtools/port_forward.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <thread>
#include <vector>

namespace idw::devtools::port_forward {
namespace {

void pump(SOCKET from, SOCKET to) {
  char buf[16384];
  for (;;) {
    const int n = recv(from, buf, sizeof buf, 0);
    if (n <= 0) break;
    int off = 0;
    while (off < n) {
      const int w = send(to, buf + off, n - off, 0);
      if (w <= 0) return;
      off += w;
    }
  }
  shutdown(to, SD_SEND);
}

void handle_client(SOCKET client, std::string remote_host, uint16_t remote_port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  const std::string port_str = std::to_string(remote_port);
  if (getaddrinfo(remote_host.c_str(), port_str.c_str(), &hints, &res) != 0) {
    closesocket(client);
    return;
  }
  SOCKET remote = INVALID_SOCKET;
  for (addrinfo* p = res; p; p = p->ai_next) {
    remote = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (remote == INVALID_SOCKET) continue;
    if (connect(remote, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) break;
    closesocket(remote);
    remote = INVALID_SOCKET;
  }
  freeaddrinfo(res);
  if (remote == INVALID_SOCKET) {
    closesocket(client);
    return;
  }
  std::thread t1(pump, client, remote);
  pump(remote, client);
  t1.join();
  closesocket(remote);
  closesocket(client);
}

}  // namespace

int run(uint16_t local_port, const std::string& remote_host, uint16_t remote_port,
        std::atomic<bool>* stop, std::string* error) {
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    if (error) *error = "WSAStartup failed";
    return 1;
  }
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    if (error) *error = "cannot create socket";
    return 1;
  }
  int yes = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(local_port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 || listen(listener, 16) != 0) {
    if (error) *error = "cannot bind 127.0.0.1:" + std::to_string(local_port);
    closesocket(listener);
    return 1;
  }
  u_long nonblock = 1;
  ioctlsocket(listener, FIONBIO, &nonblock);
  while (!stop || !stop->load()) {
    SOCKET client = accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      Sleep(25);
      continue;
    }
    std::thread(handle_client, client, remote_host, remote_port).detach();
  }
  closesocket(listener);
  return 0;
}

}  // namespace idw::devtools::port_forward
