// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/futex.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <utility>

#include "base/shared_arena.h"
#include "base/world.h"
#include "vm/guest_space.h"

namespace idw::ikernel::futex {
namespace {

constexpr uint32_t kSlots = 16384;  // guest threads of all processes together
constexpr uint32_t kBuckets = 1024;
constexpr uint32_t kNone = 0;  // slot 0 is not used

struct Key {
  uint64_t space;  // a shared object's id, or the process id with the top bit set
  uint64_t offset;
  bool operator==(const Key&) const = default;
};

// A thread's waiting place. `next` and `queued` belong to the bucket's lock.
struct Slot {
  std::atomic<uint32_t> pid;  // 0: free
  uint32_t next;
  uint32_t queued;
  uint32_t bucket;
  Key key;
};
struct alignas(64) Bucket {
  shared_arena::Lock lock;
  uint32_t head;  // newest waiter first
};
struct Table {
  Bucket buckets[kBuckets];
  Slot slots[kSlots];
  // Auto-reset events, inherited by every process under the same handle values.
  HANDLE events[kSlots];
};
static_assert(sizeof(Table) <= shared_arena::kSize);

Table* g_table;
thread_local uint32_t t_slot = kNone;
bool (*g_interrupt_check)();

Key key_of(uint64_t address, bool shared) {
  Key key;
  if (shared && guest_space::shared_identity(address, &key.space, &key.offset)) return key;
  return {uint64_t{1} << 63 | GetCurrentProcessId(), address};
}

uint32_t bucket_of(const Key& key) {
  const uint64_t h = (key.offset >> 2 ^ key.space * 0x9E3779B97F4A7C15ull) * 0xD6E8FEB86659FD93ull;
  return static_cast<uint32_t>(h >> 54);
}
static_assert(kBuckets == 1u << (64 - 54));

uint32_t own_slot() {
  if (t_slot) return t_slot;
  const uint32_t pid = GetCurrentProcessId();
  const uint32_t start = GetCurrentThreadId() / 4;
  for (uint32_t i = 0; i < kSlots - 1; ++i) {
    const uint32_t slot = 1 + (start + i) % (kSlots - 1);
    uint32_t free = 0;
    if (g_table->slots[slot].pid.compare_exchange_strong(free, pid)) return t_slot = slot;
  }
  return kNone;
}

// With the bucket's lock held. The slot leaves by one store, for shared_arena::Lock's sake.
void unlink(Bucket& bucket, uint32_t slot) {
  Slot* const slots = g_table->slots;
  if (bucket.head == slot) {
    bucket.head = slots[slot].next;
  } else {
    for (uint32_t at = bucket.head; at; at = slots[at].next)
      if (slots[at].next == slot) {
        slots[at].next = slots[slot].next;
        break;
      }
  }
  slots[slot].queued = 0;
}

DWORD milliseconds(int64_t ns) {
  if (ns < 0) return INFINITE;
  return static_cast<DWORD>(std::min<int64_t>((ns + 999999) / 1000000, INFINITE - 1));
}

// Windows ends its ordinary waits at a tick of its clock, up to 16 ms late. That is a display's
// frame, or a sound's buffer: a wait of at most kPrecise has a timer that keeps its time.
constexpr int64_t kPrecise = 1000000000;
thread_local HANDLE t_timer;

bool set_timer(int64_t ns) {
  if (!t_timer) t_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -(ns + 99) / 100;
  return t_timer && SetWaitableTimer(t_timer, &due, 0, nullptr, nullptr, FALSE);
}

DWORD wait_event(HANDLE event, int64_t ns) {
  if (ns <= 0 || ns > kPrecise || !set_timer(ns)) return WaitForSingleObject(event, milliseconds(ns));
  const HANDLE either[] = {event, t_timer};
  const DWORD r = WaitForMultipleObjects(2, either, FALSE, INFINITE);
  return r == WAIT_OBJECT_0 + 1 ? WAIT_TIMEOUT : r;
}

// Memory shared at one address lies above the guest's range.
Key key_of_word(const std::atomic<uint32_t>* word) {
  const auto address = reinterpret_cast<uint64_t>(word);
  if (address >= guest_space::g_hi && address < uint64_t{1} << 40) return {uint64_t{1} << 62, address};
  return {uint64_t{1} << 63 | GetCurrentProcessId(), address};
}

// `changed` looks at the memory: kWoken when the wait may begin.
template <typename F>
Result wait_on(const Key& key, F changed, int64_t timeout_ns, uint32_t* remaining, bool interruptible) {
  const uint32_t slot = own_slot();
  if (!slot) return Result::kNoSlot;
  Slot& self = g_table->slots[slot];
  const uint32_t index = bucket_of(key);
  Bucket& bucket = g_table->buckets[index];
  auto count = [&] {
    if (!remaining) return;
    *remaining = 0;
    for (uint32_t at = bucket.head; at; at = g_table->slots[at].next) *remaining += g_table->slots[at].key == key;
  };
  {
    shared_arena::Hold hold(bucket.lock);
    // Under the lock a waker needs, so a change after this look comes with a wake.
    if (const Result now = changed(); now != Result::kWoken) {
      count();
      return now;
    }
    ResetEvent(g_table->events[slot]);
    self.key = key;
    self.bucket = index;
    self.next = bucket.head;
    self.queued = 1;
    bucket.head = slot;
  }
  // After ResetEvent: an interruption from now on sets the event.
  const auto interrupted = [&] { return interruptible && g_interrupt_check && g_interrupt_check(); };
  DWORD r = WAIT_TIMEOUT;
  if (!interrupted()) {
    world::Blocking blocking;
    r = wait_event(g_table->events[slot], timeout_ns);
  }
  shared_arena::Hold hold(bucket.lock);
  // A wake that came with the timeout counts as a wake: the waker has spent it on us.
  const bool taken = !self.queued;
  if (self.queued) unlink(bucket, slot);
  count();
  if (taken) return Result::kWoken;
  if (interrupted()) return Result::kInterrupted;
  return r == WAIT_OBJECT_0 ? Result::kWoken : Result::kTimeout;
}

uint32_t wake_key(const Key& key, uint32_t count) {
  Bucket& bucket = g_table->buckets[bucket_of(key)];
  Slot* const slots = g_table->slots;
  uint32_t woken = 0;
  shared_arena::Hold hold(bucket.lock);
  while (woken < count) {
    uint32_t oldest = kNone;
    for (uint32_t at = bucket.head; at; at = slots[at].next)
      if (slots[at].key == key) oldest = at;
    if (!oldest) break;
    // The event first: a waiter that wakes still queued takes itself out.
    SetEvent(g_table->events[oldest]);
    unlink(bucket, oldest);
    ++woken;
  }
  return woken;
}

}  // namespace

bool init(bool first) {
  g_table = static_cast<Table*>(shared_arena::memory());
  if (!first) return true;
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  for (uint32_t i = 1; i < kSlots; ++i)
    if (!(g_table->events[i] = CreateEventW(&inherit, FALSE, FALSE, nullptr))) return false;
  return true;
}

Result wait(uint64_t address, unsigned size, uint64_t expected, bool shared, int64_t timeout_ns,
            uint32_t* remaining) {
  return wait_on(key_of(address, shared), [&] {
    uint64_t value = 0;
    if (!guest_space::copy_in(&value, address, size)) return Result::kFault;
    return value == expected ? Result::kWoken : Result::kChanged;
  }, timeout_ns, remaining, true);
}
uint32_t wake(uint64_t address, bool shared, uint32_t count) { return wake_key(key_of(address, shared), count); }

Result wait_word(const std::atomic<uint32_t>* word, uint32_t expected, int64_t timeout_ns, bool interruptible) {
  return wait_on(key_of_word(word), [&] { return word->load() == expected ? Result::kWoken : Result::kChanged; },
                 timeout_ns, nullptr, interruptible);
}
void set_interrupt_check(bool (*check)()) { g_interrupt_check = check; }
uint32_t place() { return own_slot(); }
void interrupt(uint32_t place) {
  if (place) SetEvent(g_table->events[place]);
}
uint32_t wake_word(const std::atomic<uint32_t>* word, uint32_t count) { return wake_key(key_of_word(word), count); }
void sleep(int64_t ns) {
  if (ns <= 0) return;
  world::Blocking blocking;
  if (ns > kPrecise || !set_timer(ns)) Sleep(milliseconds(ns));
  else WaitForSingleObject(t_timer, INFINITE);
}
void thread_exit() {
  if (t_timer) CloseHandle(std::exchange(t_timer, nullptr));
  if (!t_slot) return;
  g_table->slots[t_slot].pid.store(0);
  t_slot = kNone;
}

void after_fork_child() {
  t_slot = kNone;
  t_timer = nullptr;  // the parent's
}

void forget_process(uint32_t pid) {
  if (!g_table) return;
  for (uint32_t i = 1; i < kSlots; ++i) {
    Slot& slot = g_table->slots[i];
    if (slot.pid.load() != pid) continue;
    if (slot.queued) {
      Bucket& bucket = g_table->buckets[slot.bucket];
      shared_arena::Hold hold(bucket.lock);
      if (slot.queued) unlink(bucket, i);
    }
    slot.pid.store(0);
  }
}

}  // namespace idw::ikernel::futex
