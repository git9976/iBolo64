// SPDX-License-Identifier: GPL-3.0-or-later

#include "wrappers/guest_cpu.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/A64/shared_code.h>

#include "base/shared_arena.h"
#include "base/world.h"
#include "cpu/isa_fallback.h"
#include "devtools/gdbstub.h"
#include "vm/guest_space.h"
#include "wrappers/block_recorder.h"

namespace idw {
namespace {

namespace A64 = Dynarmic::A64;

constexpr uint32_t kCounterHz = 24000000;  // every iPhone's counter rate
constexpr auto kStop = Dynarmic::HaltReason::UserDefined1;
constexpr auto kInterrupt = Dynarmic::HaltReason::UserDefined2;
constexpr auto kAbort = Dynarmic::HaltReason::MemoryAbort;

// The live CPUs, in use or idle.
SRWLOCK g_cpus_lock = SRWLOCK_INIT;
std::vector<A64::Jit*> g_cpus;

// CPUs of threads that ended, for the next ones: their translations stay valid.
constexpr size_t kMaxIdle = 8;

void (*g_hook)(GuestCpu&);

}  // namespace

struct GuestCpu::Impl final : IsaState {
  Impl() {
    A64::UserConfig config{};
    config.callbacks = callbacks();
    config.cntfrq_el0 = kCounterHz;
    // Guest and host share one address space.
    config.fastmem_pointer = uintptr_t{0};
    config.fastmem_address_space_bits = guest_space::kAddressBits;  // the tag above is ignored
    config.fastmem_exclusive_access = true;
    config.recompile_on_fastmem_failure = false;
    config.recompile_on_exclusive_fastmem_failure = false;
    config.check_halt_on_memory_access = true;
    config.enable_cycle_counting = false;
    config.wall_clock_cntpct = true;
    config.code_cache_size = 256 * 1024 * 1024;  // address space, for all CPUs together
    jit.emplace(config);
    AcquireSRWLockExclusive(&g_cpus_lock);
    g_cpus.push_back(&*jit);
    ReleaseSRWLockExclusive(&g_cpus_lock);
  }
  ~Impl() {
    AcquireSRWLockExclusive(&g_cpus_lock);
    std::erase(g_cpus, &*jit);
    ReleaseSRWLockExclusive(&g_cpus_lock);
  }

  // The translated code calls these for the CPU that runs it.
  struct Callbacks;
  static A64::UserCallbacks* callbacks();
  static inline thread_local Impl* running;
  static std::unique_ptr<Impl> take(GuestCpu& owner, SvcHandler handler, void* context) {
    Impl* impl = nullptr;
    AcquireSRWLockExclusive(&g_cpus_lock);
    if (idle_count) impl = idle[--idle_count];
    ReleaseSRWLockExclusive(&g_cpus_lock);
    if (!impl) impl = new Impl;
    impl->owner = &owner;
    impl->handler = handler;
    impl->context = context;
    return std::unique_ptr<Impl>(impl);
  }
  static void put_back(std::unique_ptr<Impl> impl) {
    impl->jit->Reset();
    impl->fault = {};
    AcquireSRWLockExclusive(&g_cpus_lock);
    if (idle_count < kMaxIdle) idle[idle_count++] = impl.release();
    ReleaseSRWLockExclusive(&g_cpus_lock);
  }

  void abort(GuestFault::Kind kind, uint64_t address, bool write) {
    if (fault.kind == GuestFault::Kind::kNone) fault = {kind, jit->GetPC(), address, write, 0};
    jit->HaltExecution(kAbort);
  }

  // These run only after a fast access faulted, or for a forced slow path.
  template <typename T>
  T load(uint64_t address) {
    address = guest_space::untagged(address);
    T value{};
    if (!guest_space::copy_in(&value, address, sizeof value))
      abort(GuestFault::Kind::kMemory, address, false);
    return value;
  }
  template <typename T>
  void store(uint64_t address, const T& value) {
    address = guest_space::untagged(address);
    if (!guest_space::copy_out(address, &value, sizeof value))
      abort(GuestFault::Kind::kMemory, address, true);
  }
  template <typename T>
  bool exchange(uint64_t address, T value, T expected) {
    address = guest_space::untagged(address);
    if (!guest_space::accessible(address, sizeof(T), true)) {
      abort(GuestFault::Kind::kMemory, address, true);
      return false;
    }
    return __atomic_compare_exchange_n(reinterpret_cast<T*>(address), &expected, value, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  }

  void fail(GuestFault::Kind kind, uint64_t pc) {
    uint32_t insn = 0;
    guest_space::copy_in(&insn, pc, sizeof insn);
    fault = {kind, pc, pc, false, insn};
    jit->SetPC(pc);
    jit->HaltExecution(kAbort);
  }

  // Instructions dynarmic does not translate.
  void undefined(uint64_t pc) {
    uint32_t insn = 0;
    if (!guest_space::copy_in(&insn, pc, sizeof insn)) return fail(GuestFault::Kind::kNoExecute, pc);
    jit->SetPC(pc + 4);
    uint64_t address = 0;
    bool write = false;
    switch (execute_fallback(*this, insn, &address, &write)) {
      case IsaResult::kDone:
        break;
      case IsaResult::kFault:
        fault = {GuestFault::Kind::kMemory, pc, address, write, insn};
        jit->SetPC(pc);
        jit->HaltExecution(kAbort);
        break;
      case IsaResult::kUnknown:
        fail(GuestFault::Kind::kUndefined, pc);
        break;
    }
  }

  // IsaState
  uint64_t get_x(unsigned i) const override { return i == 31 ? 0 : jit->GetRegister(i); }
  void put_x(unsigned i, uint64_t v) override {
    if (i != 31) jit->SetRegister(i, v);
  }
  uint64_t get_sp() const override { return jit->GetSP(); }
  uint32_t get_pstate() const override { return jit->GetPstate(); }
  void put_pstate(uint32_t v) override { jit->SetPstate(v); }
  uint64_t get_d(unsigned i) const override { return jit->GetVector(i)[0]; }
  void put_d(unsigned i, uint64_t v) override { jit->SetVector(i, {v, 0}); }
  void get_v(unsigned i, uint64_t v[2]) const override {
    const auto value = jit->GetVector(i);
    v[0] = value[0];
    v[1] = value[1];
  }
  void put_v(unsigned i, const uint64_t v[2]) override { jit->SetVector(i, {v[0], v[1]}); }
  uint32_t get_fpcr() const override { return jit->GetFpcr(); }
  void put_saturated() override { jit->SetFpsr(jit->GetFpsr() | 1u << 27); }

  static inline Impl* idle[kMaxIdle];
  static inline size_t idle_count;

  GuestCpu* owner = nullptr;
  SvcHandler handler = nullptr;
  void* context = nullptr;
  GuestFault fault;
  std::optional<A64::Jit> jit;
};

struct GuestCpu::Impl::Callbacks final : A64::UserCallbacks {
  std::optional<uint32_t> MemoryReadCode(uint64_t address) override {
    if (devtools::gdbstub::has_breakpoint(address)) return devtools::gdbstub::kBrkInsn;
    uint32_t insn;
    if (!guest_space::executable(address) || !guest_space::copy_in(&insn, address, sizeof insn))
      return std::nullopt;
    return insn;
  }
  uint8_t MemoryRead8(uint64_t a) override { return running->load<uint8_t>(a); }
  uint16_t MemoryRead16(uint64_t a) override { return running->load<uint16_t>(a); }
  uint32_t MemoryRead32(uint64_t a) override { return running->load<uint32_t>(a); }
  uint64_t MemoryRead64(uint64_t a) override { return running->load<uint64_t>(a); }
  A64::Vector MemoryRead128(uint64_t a) override { return running->load<A64::Vector>(a); }
  void MemoryWrite8(uint64_t a, uint8_t v) override { running->store(a, v); }
  void MemoryWrite16(uint64_t a, uint16_t v) override { running->store(a, v); }
  void MemoryWrite32(uint64_t a, uint32_t v) override { running->store(a, v); }
  void MemoryWrite64(uint64_t a, uint64_t v) override { running->store(a, v); }
  void MemoryWrite128(uint64_t a, A64::Vector v) override { running->store(a, v); }
  bool MemoryWriteExclusive8(uint64_t a, uint8_t v, uint8_t e) override { return running->exchange(a, v, e); }
  bool MemoryWriteExclusive16(uint64_t a, uint16_t v, uint16_t e) override { return running->exchange(a, v, e); }
  bool MemoryWriteExclusive32(uint64_t a, uint32_t v, uint32_t e) override { return running->exchange(a, v, e); }
  bool MemoryWriteExclusive64(uint64_t a, uint64_t v, uint64_t e) override { return running->exchange(a, v, e); }
  bool MemoryWriteExclusive128(uint64_t a, A64::Vector v, A64::Vector e) override {
    unsigned __int128 value, expected;
    memcpy(&value, v.data(), sizeof value);
    memcpy(&expected, e.data(), sizeof expected);
    return running->exchange(a, value, expected);
  }

  void InterpreterFallback(uint64_t pc, size_t) override { running->undefined(pc); }

  void CallSVC(uint32_t imm) override { block_recorder::look(); running->handler(*running->owner, imm, running->context); }

  void ExceptionRaised(uint64_t pc, A64::Exception exception) override {
    switch (exception) {
      case A64::Exception::UnallocatedEncoding:
      case A64::Exception::ReservedValue:
      case A64::Exception::UnpredictableInstruction:
        running->undefined(pc);
        break;
      case A64::Exception::NoExecuteFault:
        running->fail(GuestFault::Kind::kNoExecute, pc);
        break;
      case A64::Exception::Breakpoint:
        running->fail(GuestFault::Kind::kBreakpoint, pc);
        break;
      default:
        break;  // hints
    }
  }

  void InstructionCacheOperationRaised(A64::InstructionCacheOperation op, uint64_t address) override {
    if (op == A64::InstructionCacheOperation::InvalidateByVAToPoU)
      GuestCpu::invalidate_all(guest_space::untagged(address) & ~uint64_t{63}, 64);
    else
      GuestCpu::invalidate_all(guest_space::kLo, guest_space::kHi - guest_space::kLo);
  }

  void AddTicks(uint64_t) override {}
  uint64_t GetTicksRemaining() override { return ~uint64_t{0} >> 1; }
  uint64_t GetCNTPCT() override {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<uint64_t>(static_cast<unsigned __int128>(now.QuadPart) * kCounterHz /
                                 frequency.QuadPart);
  }
};

A64::UserCallbacks* GuestCpu::Impl::callbacks() {
  static Callbacks instance;
  return &instance;
}

GuestCpu::GuestCpu(SvcHandler handler, void* context)
    : impl_(Impl::take(*this, handler, context)) {}
GuestCpu::~GuestCpu() { Impl::put_back(std::move(impl_)); }

void GuestCpu::run() {
  impl_->fault = {};
  for (;;) {
    world::safepoint();
    devtools::gdbstub::poll_attach(*this);
    if (g_hook) g_hook(*this);
    Impl::running = &*impl_;
    const Dynarmic::HaltReason reason = impl_->jit->Run();
    if (Dynarmic::Has(reason, kStop) || Dynarmic::Has(reason, kAbort)) return;
  }
}
void GuestCpu::stop() { impl_->jit->HaltExecution(kStop); }
void GuestCpu::interrupt() { impl_->jit->HaltExecution(kInterrupt); }
void GuestCpu::set_hook(void (*hook)(GuestCpu& cpu)) { g_hook = hook; }
uint32_t GuestCpu::fpsr() const { return impl_->jit->GetFpsr(); }
uint32_t GuestCpu::fpcr() const { return impl_->jit->GetFpcr(); }
void GuestCpu::set_fp_state(uint32_t fpsr, uint32_t fpcr) {
  impl_->jit->SetFpsr(fpsr);
  impl_->jit->SetFpcr(fpcr);
}

uint64_t GuestCpu::x(unsigned i) const { return impl_->jit->GetRegister(i); }
void GuestCpu::set_x(unsigned i, uint64_t v) { impl_->jit->SetRegister(i, v); }
uint64_t GuestCpu::sp() const { return impl_->jit->GetSP(); }
void GuestCpu::set_sp(uint64_t v) { impl_->jit->SetSP(v); }
uint64_t GuestCpu::pc() const { return impl_->jit->GetPC(); }
void GuestCpu::set_pc(uint64_t v) { impl_->jit->SetPC(v); }
uint32_t GuestCpu::pstate() const { return impl_->jit->GetPstate(); }
void GuestCpu::set_pstate(uint32_t v) { impl_->jit->SetPstate(v); }
std::array<uint64_t, 2> GuestCpu::q(unsigned i) const { return impl_->jit->GetVector(i); }
void GuestCpu::set_q(unsigned i, std::array<uint64_t, 2> v) { impl_->jit->SetVector(i, v); }
void GuestCpu::set_thread_pointer(uint64_t v) { impl_->jit->SetTPIDRRO(v); }
uint64_t GuestCpu::thread_pointer() const { return impl_->jit->GetTPIDRRO(); }
void GuestCpu::invalidate_all(uint64_t a, uint64_t n) {
  if (!A64::Jit::InvalidateSharedCode(a, n)) return;
  AcquireSRWLockShared(&g_cpus_lock);
  for (A64::Jit* jit : g_cpus) jit->ForgetCode();
  ReleaseSRWLockShared(&g_cpus_lock);
}
bool GuestCpu::init_shared_code(void** section, shared_arena::Lock* locks, void* file, uint64_t key, uint64_t guest,
                                const std::vector<uint64_t>& first) {
  static_assert(kSharedCodeLocks == A64::CodeSharing::lock_count);
  static shared_arena::Lock* all;
  all = locks;
  return A64::CodeSharing::Init(section, {[](size_t i) { all[i].lock(); }, [](size_t i) { all[i].unlock(); }}, file, key, guest,
                                first.data(), first.size());
}
size_t GuestCpu::blocks_to_translate() { return A64::CodeSharing::WantedCount(); }
bool GuestCpu::translate_again() { return impl_->jit->TranslateWanted(); }
void GuestCpu::close_shared_code() { A64::CodeSharing::Close(); }
void GuestCpu::share_code(uint64_t address, uint64_t size) { A64::CodeSharing::AddRange(address, size); }
uint64_t GuestCpu::place_of_program(const uint64_t (&identity)[2], uint64_t size, uint64_t low, uint64_t high,
                                    const std::wstring& file, uint32_t kind) {
  static_assert(sizeof(wchar_t) == sizeof(char16_t));
  return A64::CodeSharing::PlaceOf(identity, size, low, high, reinterpret_cast<const char16_t*>(file.c_str()), kind);
}
bool GuestCpu::program_at(size_t index, std::wstring* file, uint32_t* kind) {
  const char16_t* name;
  if (!A64::CodeSharing::ImageAt(index, &name, kind)) return false;
  *file = reinterpret_cast<const wchar_t*>(name);
  return true;
}
void GuestCpu::share_program_code(uint64_t address, uint64_t size) { A64::CodeSharing::AddRange(address, size, 1); }
void GuestCpu::interrupt_all() {
  AcquireSRWLockShared(&g_cpus_lock);
  for (A64::Jit* jit : g_cpus) jit->HaltExecution(kInterrupt);
  ReleaseSRWLockShared(&g_cpus_lock);
}
void GuestCpu::after_fork_child() {
  A64::Jit::AfterFork();
  std::erase_if(g_cpus, [this](const A64::Jit* jit) {
    const auto end = Impl::idle + Impl::idle_count;
    return jit != &*impl_->jit && std::none_of(Impl::idle, end, [jit](const Impl* p) { return &*p->jit == jit; });
  });
}
const GuestFault& GuestCpu::fault() const { return impl_->fault; }

}  // namespace idw
