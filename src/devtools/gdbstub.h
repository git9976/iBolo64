// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin gdb-remote (RSP) stub inside ikernel for LLVM LLDB / lldb-dap.
// Design inspired by x86sim's gdbstub for iDroid/ikernel (GPL-3.0-or-later):
// - Listens only on 127.0.0.1 (loopback) and stays inactive unless explicitly requested.
// - Breakpoints are injected at JIT code-fetch time (`0xD4200000`, BRK #0) without modifying guest memory.
#pragma once
#include <cstdint>

namespace idw {
class GuestCpu;
struct GuestFault;
}

namespace idw::devtools::gdbstub {

inline constexpr uint32_t kBrkInsn = 0xD4200000u;  // BRK #0 (AArch64)

// Called once during session setup (host and guest) to initialize shared attach slot.
void init_shared(void* slot);

// Host-side: asks guest `pid` to open a gdb-remote listener on 127.0.0.1:`port` (0 = ephemeral).
// Returns the bound port on success, or 0 if the guest did not acknowledge before timeout.
uint16_t request_attach(int32_t pid, uint16_t port, uint32_t timeout_ms = 5000);

// Guest-side: starts the stub for the current process (called at launch if IBOLO64_DEBUG=wait|1).
// If `wait_for_client` is true, pauses on first guest instruction until LLDB connects.
uint16_t start_for_current(uint16_t port = 0, bool wait_for_client = false);

// Guest-side fast check called from GuestCpu hook: attaches if host requested this PID.
void poll_attach(GuestCpu& cpu);

// Guest-side fast check called from MemoryReadCode: true when `pc` has a JIT breakpoint.
bool has_breakpoint(uint64_t pc);

// Guest-side: true if this process is currently under debugger control.
bool active();

// Guest-side: handles a GuestFault (breakpoint/step/crash). Returns true if handled and execution should resume.
bool handle_fault(GuestCpu& cpu, const GuestFault& fault);

}  // namespace idw::devtools::gdbstub
