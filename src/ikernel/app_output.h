// SPDX-License-Identifier: GPL-3.0-or-later

// What an app writes to its standard output and error, for a command line that has opened it and
// listens ("ibolo64 launch ID --log"). Without one nothing is written anywhere.
#pragma once
#include <cstdint>
#include <string>

namespace idw::ikernel::app_output {

// In every process, in the session's order.
void init();
// The next start of this program, if it comes soon, writes to this pipe. Once. For the host.
void expect(const std::string& program, const std::string& pipe);
void forget();
// At the start of a program: whether it is that one. It writes from then on.
bool begin(const std::string& program);

bool listened();  // to this process
// What a guest writes to `fd`.
void write(uint64_t fd, uint64_t text, uint64_t size);

}  // namespace idw::ikernel::app_output
