// SPDX-License-Identifier: GPL-3.0-or-later

// Loopback-only TCP port forwarder (`127.0.0.1:<local_port> -> <remote_host>:<remote_port>`).
// Used by `ibolo64 dev forward` for Metro (React Native / Expo), Flutter VM Service, and tooling.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace idw::devtools::port_forward {

// Runs a blocking TCP relay on 127.0.0.1:local_port until `stop` becomes true or bind fails.
int run(uint16_t local_port, const std::string& remote_host, uint16_t remote_port,
        std::atomic<bool>* stop, std::string* error);

}  // namespace idw::devtools::port_forward
