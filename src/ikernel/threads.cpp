// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/threads.h"

#include <process.h>
#include <windows.h>

#include <memory>

#include "base/log.h"
#include "base/world.h"
#include "devtools/gdbstub.h"
#include "ikernel/crash_report.h"
#include "ikernel/futex.h"
#include "ikernel/process.h"
#include "kernel/ipc.h"
#include "vm/guest_space.h"
#include "xnu/signals.h"
#include "xnu/threads.h"

namespace idw::ikernel::threads {
namespace {

namespace space = guest_space;
using idroid::threads::g_reg;

constexpr int kEfault = 14, kEinval = 22, kEagain = 35;
constexpr uint32_t kStartCustom = 0x01000000, kStartTsdBaseSet = 0x10000000, kStartSuspended = 0x20000000;
constexpr unsigned kHostStack = 1024 * 1024;

Process* g_process;

struct HostStart {
  void (*prepare)(GuestCpu&, void*);
  void* argument;
};

unsigned __stdcall host_main(void* argument) {
  {
    const std::unique_ptr<HostStart> start(static_cast<HostStart*>(argument));
    GuestCpu cpu(trap, g_process);
    start->prepare(cpu, start->argument);
    run(cpu);
    idroid::threads::worker_exit();
    idroid::thread_retire();
  }
  futex::thread_exit();
  world::thread_exiting();
  return 0;
}

struct PthreadStart {
  idroid::ThreadHost* thread;
  uint64_t x[6];
  uint64_t sp, tsd;
};
void prepare_pthread(GuestCpu& cpu, void* argument) {
  const std::unique_ptr<PthreadStart> start(static_cast<PthreadStart*>(argument));
  idroid::thread_adopt(start->thread, cpu);
  for (unsigned i = 0; i < 6; ++i) cpu.set_x(i, start->x[i]);
  cpu.set_x(18, start->tsd);  // the prepared shared cache reads the thread pointer from x18
  cpu.set_thread_pointer(start->tsd);
  cpu.set_sp(start->sp);
  cpu.set_pc(g_reg.thread_start);
}
const char* fault_name(GuestFault::Kind kind) {
  using Kind = GuestFault::Kind;
  switch (kind) {
    case Kind::kMemory: return "bad memory access";
    case Kind::kNoExecute: return "jump to non-executable memory";
    case Kind::kUndefined: return "undefined instruction";
    case Kind::kBreakpoint: return "breakpoint";
    default: return "none";
  }
}

}  // namespace

void init(Process& process) { g_process = &process; }

bool start(void (*prepare)(GuestCpu&, void*), void* argument) {
  auto thread = std::make_unique<HostStart>(HostStart{prepare, argument});
  world::thread_starting();
  const uintptr_t handle =
      _beginthreadex(nullptr, kHostStack, host_main, thread.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (!handle) {
    world::thread_not_started();
    return false;
  }
  thread.release();
  CloseHandle(reinterpret_cast<HANDLE>(handle));
  return true;
}

// bsdthread_register(thread_start, wqthread, pthread_size, data, data_size, dispatchqueue_offset)
int register_process(const uint64_t* a, uint64_t* features) {
  g_reg.thread_start = a[0];
  g_reg.wqthread = a[1];
  g_reg.pthread_size = a[2];
  if (a[3] && a[4] >= 56) {
    uint32_t tsd_offset, self_offset;
    if (!space::copy_in(&tsd_offset, a[3] + 24, 4) || !space::copy_in(&self_offset, a[3] + 32, 4)) return kEfault;
    g_reg.tsd_offset = tsd_offset;
    g_reg.mach_thread_self_offset = self_offset;
    const uint64_t main_qos = 0x8FF, stack_hint = 0x16F000000;  // QOS_CLASS_DEFAULT
    const uint32_t mutex_policy = 0x100;                       // ulock based, first fit
    if (!space::copy_out(a[3] + 16, &main_qos, 8) || !space::copy_out(a[3] + 40, &stack_hint, 8) ||
        !space::copy_out(a[3] + 48, &mutex_policy, 4))
      return kEfault;
  }
  *features = 0x400000DF;
  return 0;
}

// bsdthread_create(func, arg, stack, pthread, flags)
int create(const uint64_t* a, uint64_t* pthread) {
  const uint32_t flags = static_cast<uint32_t>(a[4]);
  if (!(flags & kStartCustom)) return kEinval;
  const uint64_t tsd = a[3] + g_reg.tsd_offset;
  const uint32_t port = idroid::ipc::kobject_port(idroid::mig::Kobj::kThread, 0);
  if (!a[3] || !space::copy_out(tsd + g_reg.mach_thread_self_offset, &port, sizeof port)) return kEfault;
  idroid::ThreadHost* const host =
      idroid::thread_announce(port, idroid::self_thread()->signal_mask, flags & kStartSuspended);
  auto thread = std::make_unique<PthreadStart>(PthreadStart{host, {a[3], port, a[0], a[1], a[2], flags | kStartTsdBaseSet}, a[2], tsd});
  if (!start(prepare_pthread, thread.get())) {
    idroid::thread_forget(host);
    return kEagain;
  }
  thread.release();
  *pthread = a[3];
  return 0;
}
// bsdthread_terminate(stack, size, thread port, semaphore)
void terminate(GuestCpu& cpu, const uint64_t* a) {
  if (a[0] && a[1]) {
    space::unmap(a[0], a[1]);
    GuestCpu::invalidate_all(a[0], a[1]);
  }
  if (a[3]) idroid::ipc::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  cpu.stop();
}

void run(GuestCpu& cpu) {
  for (;;) {
    cpu.run();
    if (cpu.fault().kind == GuestFault::Kind::kNone) return;
    if (devtools::gdbstub::handle_fault(cpu, cpu.fault())) continue;
    if (!idroid::deliver_fault(idroid::self_thread(), cpu.fault())) break;
  }
  const GuestFault& f = cpu.fault();
  logf("ikernel: guest stopped: %s at pc %#llx, address %#llx, instruction %08x, lr %#llx", fault_name(f.kind),
       static_cast<unsigned long long>(f.pc), static_cast<unsigned long long>(f.address), f.insn,
       static_cast<unsigned long long>(cpu.x(30)));
  crash_report::write(cpu);
  int code;
  end_by_signal(idroid::fault_signal(f, &code));
}

}  // namespace idw::ikernel::threads
