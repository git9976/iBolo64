/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/shared_code.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

#include "dynarmic/backend/x64/commit.h"

#include <algorithm>
#include <array>
#include <iterator>

#include <mcl/assert.hpp>

#include <emmintrin.h>

namespace Dynarmic::Backend::X64 {

namespace {

constexpr u64 base_address = 0x3000000000;
constexpr size_t slot_bits = 21;
constexpr size_t slot_count = size_t{1} << slot_bits;
constexpr size_t max_blocks = slot_count / 8 * 7;
constexpr size_t max_images = 4096;
constexpr size_t max_wanted = size_t{14} << 20;
constexpr u64 layout_version = 1;  // of what a file keeps for a session with another key
constexpr size_t max_links = size_t{1} << 21;
constexpr size_t max_accesses = size_t{3} << 20;
constexpr size_t constant_bits = 18;
constexpr size_t constant_count = size_t{1} << constant_bits;
constexpr size_t block_room = 1024 * 1024;  // more than any block has
constexpr size_t cold_room = 64 * 1024;
constexpr size_t commit_step = 512 * 1024;

// A block that is here, or that links wait for.
struct Slot {
    std::atomic<u64> location;  // 0: free
    std::atomic<u32> offset;    // 0: not emitted yet
    u32 first_link;
};
struct WaitingLink {
    u32 displacement;
    u32 next;  // one more than its index
};
struct alignas(16) Constant {
    u64 lower, upper;
};
enum ConstantState : u8 {
    Free,
    Claimed,
    Ready,
};

struct alignas(64) Shard {
    u32 used;  // of its code
    u32 slots;
    u32 links;
    std::atomic<u32> accesses;
    u32 cold;  // of its code, from the end
    // In bytes. What is committed is so for every process.
    size_t code_committed, cold_committed, links_committed, accesses_committed;
};
static_assert(sizeof(Shard) == 64);

// Of a section that is a file.
struct Store {
    u64 key;
    u64 layout, guest;
    u32 boot;      // of the system, that last used it
    u32 complete;  // 0 while it is in use
    bool in_file;
};

// Of an image that is always at one address.
struct Place {
    u64 identity[2];
    u64 start, size;
    u32 kind;
    char16_t name[A64::CodeSharing::name_size];
};

template<size_t slots_of_shard, size_t links_of_shard>
struct SectionOf {
    u8 code[SharedCode::shard_count][SharedCode::shard_size];
    // From here on committed at once, but for the links and accesses.
    std::atomic<u64> prelude;
    Store store;
    Shard shards[SharedCode::shard_count];
    std::atomic<u32> image_count;
    Place images[max_images];
    std::atomic<u8> constant_states[constant_count];
    Constant constants[constant_count];
    Slot slots[SharedCode::shard_count][slots_of_shard];
    WaitingLink links[SharedCode::shard_count][links_of_shard];
    SharedCode::Access accesses[SharedCode::shard_count][max_accesses];
    // Blocks that a session with another key had, in order. Of a file only. Last, so that a file made
    // when there was room for fewer is only shorter.
    std::atomic<u32> wanted_next;
    u32 wanted_count;
    u64 wanted[max_wanted];
};
using Section = SectionOf<slot_count, max_links>;
// Of a file from before the tables grew: its lists still hold.
using SmallerSection = SectionOf<slot_count / 2, max_links / 2>;

Section* const section = reinterpret_cast<Section*>(base_address + SharedCode::prelude_size);
SharedCode instance;
A64::CodeSharing::Locks locks;
bool available = false;

// Blocks this process looked for: location and offset. Emitted code stays where it is, so they stay true.
constexpr size_t recent_bits = 15;
__m128i recent[size_t{1} << recent_bits];

struct Range {
    u64 start, end;
    unsigned group;
};
std::array<Range, 2048> ranges;
std::atomic<size_t> range_count = 0;
std::atomic<u32> left = 0;  // groups, as bits

const Range* RangeOf(u64 first, u64 last) {
    const auto end = ranges.begin() + range_count.load(std::memory_order_acquire);
    const auto it = std::find_if(ranges.begin(), end, [=](const Range& range) { return last >= range.start && first < range.end; });
    return it == end ? nullptr : &*it;
}

u64 Mix(u64 value) {
    value *= 0x9E3779B97F4A7C15;
    return value ^ value >> 32;
}

// Windows promises the page tables of a view at once, for all of its size, to each process that has
// one. So a process maps the section in pieces, each when it is first touched.
namespace pieces {

constexpr u64 piece_size = 4 * 1024 * 1024;

HANDLE handle;  // null: the section is mapped as a whole
// Not declared by every toolchain.
PVOID(WINAPI* alloc2)(HANDLE process, PVOID address, SIZE_T size, ULONG type, ULONG protection, void* parameters, ULONG count);
PVOID(WINAPI* map3)(HANDLE section, HANDLE process, PVOID address, ULONG64 offset, SIZE_T size, ULONG type, ULONG protection, void* parameters, ULONG count);

u64 Start() {
    return reinterpret_cast<u64>(section);
}
u64 End() {
    return (Start() + sizeof(Section) + 0xFFF) & ~u64{0xFFF};
}

// Takes no lock: several threads may do this at once, and whoever touches the section may hold any.
bool Bring(u64 address) {
    const u64 from = Start() + (address - Start()) / piece_size * piece_size;
    const u64 size = std::min(from + piece_size, End()) - from;
    const u64 in_section = std::min<u64>(size, Start() + sizeof(Section) - from);
    for (ULONGLONG began = 0;;) {
        MEMORY_BASIC_INFORMATION now;
        if (!VirtualQuery(reinterpret_cast<void*>(from), &now, sizeof now)) {
            return false;
        }
        if (now.Type == MEM_MAPPED) {
            return true;
        }
        // Fails when it is cut out already: another thread is about to map it.
        VirtualFree(reinterpret_cast<void*>(from), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (map3(handle, nullptr, reinterpret_cast<void*>(from), from - Start(), in_section, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READWRITE, nullptr, 0)) {
            return true;
        }
        // Nothing promised for the moment, or that other thread has not got there yet.
        if (began == 0) {
            began = GetTickCount64();
        } else if (GetTickCount64() - began >= 10000) {
            return false;
        }
        Sleep(1);
    }
}

LONG CALLBACK OnFault(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& e = *info->ExceptionRecord;
    if (e.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e.NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const u64 address = e.ExceptionInformation[1];
    if (address < Start() || address >= End()) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD error = GetLastError();
    const bool there = Bring(address);
    // In a piece that is there, memory may still be missing: that is an error.
    MEMORY_BASIC_INFORMATION now;
    const bool usable = there && VirtualQuery(reinterpret_cast<void*>(address), &now, sizeof now) && now.State == MEM_COMMIT;
    SetLastError(error);
    return usable ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

bool Init(HANDLE from) {
    const HMODULE module = GetModuleHandleW(L"kernelbase.dll");
    alloc2 = reinterpret_cast<decltype(alloc2)>(reinterpret_cast<void*>(GetProcAddress(module, "VirtualAlloc2")));
    map3 = reinterpret_cast<decltype(map3)>(reinterpret_cast<void*>(GetProcAddress(module, "MapViewOfFile3")));
    if (!alloc2 || !map3 || !AddVectoredExceptionHandler(1, OnFault)) {
        return false;
    }
    if (alloc2(nullptr, section, End() - Start(), MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) != section) {
        return false;
    }
    // The caller closes its own; a forked process has use for this one.
    const HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, from, self, &handle, 0, TRUE, DUPLICATE_SAME_ACCESS) != 0;
}

}  // namespace pieces

bool Commit(void* start, size_t& committed, size_t needed, size_t limit) {
    if (needed <= committed || section->store.in_file) {
        return true;
    }
    const size_t to = std::min((needed + commit_step - 1) & ~(commit_step - 1), limit);
    if (pieces::handle) {
        // One piece at a time: each is a view of its own.
        for (u64 at = reinterpret_cast<u64>(start) + committed, end = reinterpret_cast<u64>(start) + to; at < end;) {
            pieces::Bring(at);
            const u64 next = std::min(end, pieces::Start() + ((at - pieces::Start()) / pieces::piece_size + 1) * pieces::piece_size);
            if (!Backend::X64::CommitMemory(reinterpret_cast<void*>(at), next - at, PAGE_EXECUTE_READWRITE)) {
                return false;
            }
            at = next;
        }
        committed = to;
        return true;
    }
    if (!Backend::X64::CommitMemory(start, to, PAGE_EXECUTE_READWRITE)) {
        return false;
    }
    committed = to;
    return true;
}

// The same from the end of a shard's code.
bool CommitCold(size_t index, size_t needed) {
    Shard& shard = section->shards[index];
    if (needed <= shard.cold_committed || section->store.in_file) {
        return true;
    }
    const size_t to = (needed + commit_step - 1) & ~(commit_step - 1);
    // Shards end where pieces do, and a step is part of one.
    static_assert(SharedCode::shard_size % pieces::piece_size == 0 && pieces::piece_size % commit_step == 0);
    if (pieces::handle) {
        for (size_t at = shard.cold_committed + commit_step; at <= to; at += commit_step) {
            u8* const step = section->code[index] + SharedCode::shard_size - at;
            pieces::Bring(reinterpret_cast<u64>(step));
            if (!Backend::X64::CommitMemory(step, commit_step, PAGE_EXECUTE_READWRITE)) {
                return false;
            }
        }
        shard.cold_committed = to;
        return true;
    }
    if (!Backend::X64::CommitMemory(section->code[index] + SharedCode::shard_size - to, to, PAGE_EXECUTE_READWRITE)) {
        return false;
    }
    shard.cold_committed = to;
    return true;
}

// The slot of a block, or the free one where it belongs.
Slot& Probe(size_t shard, u64 location) {
    for (size_t at = Mix(location) >> (64 - slot_bits);; at = (at + 1) % slot_count) {
        Slot& slot = section->slots[shard][at];
        const u64 there = slot.location.load(std::memory_order_acquire);
        if (there == location || there == 0) {
            return slot;
        }
    }
}

// With the lock held.
Slot& Take(size_t shard, u64 location) {
    Slot& slot = Probe(shard, location);
    if (slot.location.load() == 0) {
        section->shards[shard].slots++;
        slot.location.store(location, std::memory_order_release);
    }
    return slot;
}

u32 CodeStart(size_t shard) {
    return static_cast<u32>(SharedCode::prelude_size + shard * SharedCode::shard_size);
}

u32 CurrentBoot() {
    constexpr uintptr_t shared_user_data = 0x7FFE0000, boot_id = 0x2C4;
    return *reinterpret_cast<const volatile u32*>(shared_user_data + boot_id);
}

bool Map(HANDLE handle, size_t size = sizeof(Section)) {
    return MapViewOfFileEx(handle, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, size, section) == section;
}

HANDLE MakeSection(HANDLE file, u64 size = sizeof(Section)) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    return CreateFileMappingW(file, &inherit, PAGE_EXECUTE_READWRITE | (file == INVALID_HANDLE_VALUE ? SEC_RESERVE : 0),
                              static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr);
}

// What is translated for the first time has no place any more: better to start again.
bool NearlyFull() {
    return std::any_of(std::begin(section->shards), std::end(section->shards), [](const Shard& shard) {
        return shard.used + shard.cold > SharedCode::shard_size / 16 * 15 || shard.slots > max_blocks / 16 * 15 || shard.accesses.load() > max_accesses / 16 * 15;
    });
}

// What the file of an earlier session has that still holds with another key.
struct Kept {
    std::vector<Place> images;
    std::vector<u64> wanted;
};

template<typename Earlier>
Kept KeepLists(const Earlier* section) {
    Kept kept;
    const u32 images = std::min<u32>(section->image_count.load(), max_images);
    kept.images.assign(section->images, section->images + images);
    const u32 count = std::min<u32>(section->wanted_count, max_wanted);
    const u32 next = std::min(section->wanted_next.load(), count);
    kept.wanted.assign(section->wanted + next, section->wanted + count);
    for (const auto& shard : section->slots) {
        for (const Slot& slot : shard) {
            if (slot.offset.load() != 0) {
                kept.wanted.push_back(slot.location.load());
            }
        }
    }
    // By guest address: neighbours are read from the same pages.
    constexpr u64 pc_bits = (u64{1} << 56) - 1;
    std::sort(kept.wanted.begin(), kept.wanted.end(), [](u64 a, u64 b) { return std::pair{a & pc_bits, a} < std::pair{b & pc_bits, b}; });
    kept.wanted.erase(std::unique(kept.wanted.begin(), kept.wanted.end()), kept.wanted.end());
    kept.wanted.resize(std::min(kept.wanted.size(), max_wanted));
    return kept;
}

// Moves these blocks to the front, in this order. Those that were not wanted are now.
void PutFirst(std::vector<u64>& wanted, const u64* first, size_t count) {
    if (count == 0) {
        return;
    }
    std::vector<u64> known(first, first + count);
    std::sort(known.begin(), known.end());
    std::vector<u64> all(first, first + count);
    std::copy_if(wanted.begin(), wanted.end(), std::back_inserter(all), [&](u64 location) { return !std::binary_search(known.begin(), known.end(), location); });
    all.resize(std::min(all.size(), max_wanted));
    wanted = std::move(all);
}

// Whether a file of this size, up to where its last list may end, has the tables of this kind.
template<typename Kind>
bool HasSizeOf(s64 size) {
    return size > static_cast<s64>(offsetof(Kind, wanted)) && size <= static_cast<s64>(sizeof(Kind));
}

// Maps the file as it is, or an empty one of the right size.
HANDLE MapFile(HANDLE file, u64 key, u64 guest, const u64* first, size_t first_count) {
    Kept kept;
    LARGE_INTEGER size;
    const bool sized = GetFileSizeEx(file, &size);
    if (sized && HasSizeOf<SmallerSection>(size.QuadPart)) {
        const HANDLE handle = MakeSection(file, sizeof(SmallerSection));
        if (handle && Map(handle, sizeof(SmallerSection))) {
            const Store& store = section->store;  // at the same place in both
            if (store.in_file && store.layout == layout_version && store.guest == guest && (store.complete || store.boot == CurrentBoot())) {
                kept = KeepLists(reinterpret_cast<const SmallerSection*>(section));
            }
            UnmapViewOfFile(section);
        }
        if (handle) {
            CloseHandle(handle);
        }
    } else if (sized && HasSizeOf<Section>(size.QuadPart)) {
        const HANDLE handle = MakeSection(file);
        if (handle && Map(handle)) {
            const Store& store = section->store;
            if (store.in_file && store.key == key && (store.complete || store.boot == CurrentBoot()) && !NearlyFull()) {
                return handle;
            }
            if (store.in_file && store.key != key && store.layout == layout_version && store.guest == guest
                && (store.complete || store.boot == CurrentBoot()) && !NearlyFull()) {
                kept = KeepLists(section);
            }
            UnmapViewOfFile(section);
        }
        if (handle) {
            CloseHandle(handle);
        }
    }
    PutFirst(kept.wanted, first, first_count);
    const LARGE_INTEGER start{};
    DWORD done;
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN) || !SetEndOfFile(file)
        || !DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &done, nullptr)) {
        return nullptr;
    }
    const HANDLE handle = MakeSection(file);
    if (handle && Map(handle)) {
        std::copy(kept.images.begin(), kept.images.end(), section->images);
        section->image_count.store(static_cast<u32>(kept.images.size()));
        std::copy(kept.wanted.begin(), kept.wanted.end(), section->wanted);
        section->wanted_count = static_cast<u32>(kept.wanted.size());
        return handle;
    }
    if (handle) {
        CloseHandle(handle);
    }
    return nullptr;
}

HANDLE store_file;

}  // namespace

SharedCode* SharedCode::Get() {
    return available ? &instance : nullptr;
}

size_t SharedCode::TakeWanted(u64* locations, size_t room) {
    if (!section->store.in_file || section->wanted_next.load() >= section->wanted_count) {
        return 0;
    }
    const u32 from = section->wanted_next.fetch_add(static_cast<u32>(room));
    const size_t count = from < section->wanted_count ? std::min<size_t>(room, section->wanted_count - from) : 0;
    std::copy_n(section->wanted + from, count, locations);
    return count;
}

bool SharedCode::Covers(u64 pc) {
    const Range* const range = RangeOf(pc, pc);
    return range && !(left.load(std::memory_order_relaxed) >> range->group & 1);
}

bool SharedCode::Leave(u64 first, u64 last) {
    u32 groups = 0;
    const size_t count = range_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; i++) {
        if (last >= ranges[i].start && first < ranges[i].end) {
            groups |= u32{1} << ranges[i].group;
        }
    }
    return (groups & ~left.fetch_or(groups)) != 0;
}

u8* SharedCode::Base() const {
    return reinterpret_cast<u8*>(base_address);
}

bool SharedCode::CheckPrelude(u64 check) {
    u64 others = 0;
    return section->prelude.compare_exchange_strong(others, check) || others == check;
}

size_t SharedCode::ShardOf(u64 location) {
    return Mix(location >> 12) % shard_count;
}

void SharedCode::Lock(size_t shard) {
    locks.lock(shard);
}

void SharedCode::Unlock(size_t shard) {
    locks.unlock(shard);
}

u32 SharedCode::Find(u64 location) const {
    // The slots are spread over so much memory that each look there misses the caches.
    __m128i* const near_by = &recent[Mix(location) >> (64 - recent_bits)];
    const __m128i entry = _mm_load_si128(near_by);  // at once, as on every CPU with AVX
    if (static_cast<u64>(_mm_cvtsi128_si64(entry)) == location) {
        return static_cast<u32>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(entry, entry)));
    }
    const Slot& slot = Probe(ShardOf(location), location);
    const u32 offset = slot.location.load() == location ? slot.offset.load(std::memory_order_acquire) : 0;
    if (offset != 0) {
        _mm_store_si128(near_by, _mm_set_epi64x(offset, static_cast<s64>(location)));
    }
    return offset;
}

u32 SharedCode::Begin(size_t index, u32& cold) {
    Shard& shard = section->shards[index];
    if (shard.used + block_room + shard.cold + cold_room > shard_size || !CommitCold(index, shard.cold + cold_room) || shard.slots >= max_blocks || shard.accesses.load() + block_room / 4 > max_accesses
        || !Commit(section->code[index], shard.code_committed, shard.used + block_room, shard_size)) {
        return 0;
    }
    const u32 start = CodeStart(index) + shard.used;
    // Of a block that was never finished.
    u32 accesses = shard.accesses.load();
    while (accesses != 0 && section->accesses[index][accesses - 1].rip >= start) {
        accesses--;
    }
    shard.accesses.store(accesses);
    cold = CodeStart(index) + static_cast<u32>(shard_size) - shard.cold;
    return start;
}

u32 SharedCode::Finish(u64 location, u32 entrypoint, u32 end, u32 cold, std::vector<Access>& accesses) {
    const size_t index = ShardOf(location);
    Shard& shard = section->shards[index];
    const u32 count = shard.accesses.load();
    const bool room = Commit(section->accesses[index], shard.accesses_committed, (count + accesses.size()) * sizeof(Access), sizeof section->accesses[index]);
    ASSERT_MSG(room, "out of memory");
    std::sort(accesses.begin(), accesses.end(), [](const Access& a, const Access& b) { return a.rip < b.rip; });
    std::copy(accesses.begin(), accesses.end(), section->accesses[index] + count);
    shard.accesses.store(count + static_cast<u32>(accesses.size()), std::memory_order_release);
    shard.used = end - CodeStart(index);
    shard.cold = CodeStart(index) + static_cast<u32>(shard_size) - cold;
    Slot& slot = Take(index, location);
    slot.offset.store(entrypoint, std::memory_order_release);
    return slot.first_link;
}

u32 SharedCode::NextLink(size_t shard, u32& at) const {
    const WaitingLink& link = section->links[shard][at - 1];
    at = link.next;
    return link.displacement;
}

bool SharedCode::AddLink(const Link& link) {
    const size_t index = ShardOf(link.target);
    Shard& shard = section->shards[index];
    if (shard.slots >= max_blocks || shard.links == max_links
        || !Commit(section->links[index], shard.links_committed, (shard.links + size_t{1}) * sizeof(WaitingLink), sizeof section->links[index])) {
        return false;
    }
    Slot& slot = Take(index, link.target);
    if (slot.offset.load() != 0) {
        return false;
    }
    section->links[index][shard.links] = {link.displacement, slot.first_link};
    shard.links++;
    slot.first_link = shard.links;
    return true;
}

const SharedCode::Access* SharedCode::FindAccess(u32 rip) const {
    const size_t index = (rip - prelude_size) / shard_size;
    if (rip < prelude_size || index >= shard_count) {
        return nullptr;
    }
    const Access* const first = section->accesses[index];
    const Access* const last = first + section->shards[index].accesses.load(std::memory_order_acquire);
    const Access* const found = std::lower_bound(first, last, rip, [](const Access& access, u32 value) { return access.rip < value; });
    return found != last && found->rip == rip ? found : nullptr;
}

void* SharedCode::Constant(u64 lower, u64 upper) {
    size_t at = Mix(lower ^ Mix(upper)) >> (64 - constant_bits);
    for (size_t tries = 0; tries < constant_count; tries++, at = (at + 1) % constant_count) {
        auto& constant = section->constants[at];
        u8 state = section->constant_states[at].load(std::memory_order_acquire);
        if (state == Free && section->constant_states[at].compare_exchange_strong(state, Claimed)) {
            constant = {lower, upper};
            section->constant_states[at].store(Ready, std::memory_order_release);
            return &constant;
        }
        // One that is only claimed is somebody else's: this constant may get a second place.
        if (state == Ready && constant.lower == lower && constant.upper == upper) {
            return &constant;
        }
    }
    ASSERT_FALSE("too many constants");
}

}  // namespace Dynarmic::Backend::X64

namespace Dynarmic::A64::CodeSharing {

using namespace Backend::X64;

void (*own_block)(std::uint64_t location) = nullptr;

bool InRange(std::uint64_t pc) {
    return RangeOf(pc, pc) != nullptr;
}

bool Init(void** handle, Locks locks_, void* file, u64 key, u64 guest, const u64* first, size_t first_count) {
    void* const prelude = reinterpret_cast<void*>(base_address);
    if (VirtualAlloc(prelude, SharedCode::prelude_size, MEM_RESERVE, PAGE_READWRITE) != prelude) {
        return false;
    }
    if (!*handle && file && (*handle = MapFile(file, key, guest, first, first_count))) {
        // On the disk before anything else of this session is.
        section->store = {key, layout_version, guest, CurrentBoot(), 0, true};
        FlushViewOfFile(&section->store, sizeof(Store));
        FlushFileBuffers(file);
        store_file = file;
        locks = locks_;
        available = true;
        return true;
    }
    const bool fresh = !*handle;
    if (fresh) {
        *handle = MakeSection(INVALID_HANDLE_VALUE);
        if (!*handle) {
            return false;
        }
    }
    // The session's first process goes through all of it and writes it to the disk.
    if (fresh ? !Map(*handle) : !pieces::Init(*handle)) {
        return false;
    }
    if (fresh && !VirtualAlloc(&section->prelude, offsetof(Section, links) - offsetof(Section, prelude), MEM_COMMIT, PAGE_READWRITE)) {
        return false;
    }
    locks = locks_;
    available = true;
    return true;
}

void Close() {
    if (!store_file || !FlushViewOfFile(section, 0) || !FlushFileBuffers(store_file)) {
        return;
    }
    section->store.complete = 1;
    FlushViewOfFile(&section->store, sizeof(Store));
    FlushFileBuffers(store_file);
}

std::uint64_t PlaceOf(const std::uint64_t (&identity)[2], std::uint64_t size, std::uint64_t low, std::uint64_t high, const char16_t* name, std::uint32_t kind) {
    if (!available) {
        return 0;
    }
    constexpr u64 page = 16384;
    u64 place = 0;
    locks.lock(0);
    const u32 count = section->image_count.load();
    u64 next = low;
    for (u32 i = 0; i < count && place == 0; i++) {
        const Place& there = section->images[i];
        if (there.identity[0] == identity[0] && there.identity[1] == identity[1] && there.size == size) {
            place = there.start;
        }
        if (there.start >= low && there.start < high) {
            next = std::max(next, (there.start + there.size + 2 * page - 1) & ~(page - 1));
        }
    }
    if (place == 0 && count < max_images && next < high && size <= high - next) {
        Place& made = section->images[count];
        made = {{identity[0], identity[1]}, next, size, kind, {}};
        const size_t length = std::char_traits<char16_t>::length(name);
        if (length < name_size) {
            std::copy_n(name, length, made.name);
        }
        section->image_count.store(count + 1);
        place = next;
    }
    locks.unlock(0);
    return place >= low && place < high && size <= high - place ? place : 0;
}

std::size_t WantedCount() {
    if (!available || !section->store.in_file) {
        return 0;
    }
    const u32 next = section->wanted_next.load();
    return next < section->wanted_count ? section->wanted_count - next : 0;
}

bool ImageAt(std::size_t index, const char16_t** name, std::uint32_t* kind) {
    if (!available || index >= section->image_count.load()) {
        return false;
    }
    *name = section->images[index].name;
    *kind = section->images[index].kind;
    return true;
}

void AddRange(std::uint64_t start, std::uint64_t size, unsigned group) {
    const size_t count = range_count.load();
    if (count < ranges.size()) {
        ranges[count] = {start, start + size, group};
        range_count.store(count + 1, std::memory_order_release);
    }
}

}  // namespace Dynarmic::A64::CodeSharing