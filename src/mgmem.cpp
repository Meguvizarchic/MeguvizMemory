// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/mgmem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#define MGMEM_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define MGMEM_NOINLINE __attribute__((noinline))
#else
#define MGMEM_NOINLINE
#endif
#if defined(_WIN32)
#include <malloc.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {
using u64 = uint64_t;
constexpr u64 max_u64 = std::numeric_limits<u64>::max();
// Bound object capacities to PTRDIFF_MAX on both 32-bit and 64-bit targets
// so pointer arithmetic (ptr + offset) never hits UB and default malloc never
// receives > PTRDIFF_MAX requests. Alignment remains bounded by SIZE_MAX.
constexpr u64 max_object_bytes =
    static_cast<u64>((std::numeric_limits<std::ptrdiff_t>::max)());
std::atomic<u64> next_domain_id{1};
unsigned char runtime_anchor;
u64 runtime_origin() noexcept { return static_cast<u64>(reinterpret_cast<uintptr_t>(&runtime_anchor)); }

mgmem_status normalize_callback_status(mgmem_status status) noexcept {
    return status <= MGMEM_TIMEOUT ? status : MGMEM_PROVIDER_ERROR;
}

bool compute_drain_deadline(u64 timeout_ms, std::chrono::steady_clock::time_point &deadline) noexcept {
    using milliseconds = std::chrono::milliseconds;
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    const auto max_tp = (clock::time_point::max)();
    auto max_ms = std::chrono::duration_cast<milliseconds>((clock::duration::max)() / 4).count();
    if (now > clock::time_point{}) {
        const auto remaining_ms = std::chrono::duration_cast<milliseconds>(max_tp - now).count();
        if (remaining_ms < max_ms) max_ms = remaining_ms;
    }
    if constexpr (sizeof(std::time_t) <= 4) {
        // Bound against 32-bit timespec::tv_sec (INT32_MAX s) on 32-bit
        // Android/Linux, including CLOCK_REALTIME fallback when minSdk < 30
        // lacks pthread_cond_clockwait.
        auto clamp_sec_ms = [](int64_t now_sec) noexcept -> int64_t {
            constexpr int64_t limit_sec = static_cast<int64_t>((std::numeric_limits<int32_t>::max)()) - 1;
            const int64_t clamped_now = now_sec < 0 ? 0 : now_sec;
            const int64_t safe_sec = clamped_now >= limit_sec ? 0 : limit_sec - clamped_now;
            return safe_sec * 1000;
        };
        const int64_t steady_sec = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
        const int64_t sys_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const int64_t safe_ms = (std::min)(clamp_sec_ms(steady_sec), clamp_sec_ms(sys_sec));
        if (safe_ms < max_ms) max_ms = safe_ms;
    }
    if (max_ms < 0 || timeout_ms > static_cast<u64>(max_ms)) return false;
    deadline = now + milliseconds(timeout_ms);
    return true;
}

bool add(u64 a, u64 b, u64 &out) noexcept {
    if (a > max_u64 - b) return false;
    out = a + b;
    return true;
}

bool power_of_two(u64 n) noexcept { return n != 0 && (n & (n - 1)) == 0; }

bool round_up(u64 n, u64 alignment, u64 &out) noexcept {
    u64 sum = 0;
    if (!power_of_two(alignment) || !add(n, alignment - 1, sum)) return false;
    out = sum & ~(alignment - 1);
    return true;
}

bool take_domain_id(u64 &id) noexcept {
    u64 candidate = next_domain_id.load(std::memory_order_relaxed);
    while (candidate != max_u64) {
        if (next_domain_id.compare_exchange_weak(candidate, candidate + 1,
                std::memory_order_relaxed)) {
            id = candidate;
            return true;
        }
    }
    return false;
}

u64 page_size() noexcept {
    static const u64 cached = []() noexcept -> u64 {
#if defined(_WIN32)
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return info.dwPageSize;
#else
        const long size = sysconf(_SC_PAGESIZE);
        return size > 0 ? static_cast<u64>(size) : 0;
#endif
    }();
    return cached;
}

template<class Function>
mgmem_status guarded(Function &&function) noexcept {
    try {
        return function();
    } catch (const std::bad_alloc &) {
        return MGMEM_OUT_OF_MEMORY;
    } catch (...) {
        return MGMEM_PROVIDER_ERROR;
    }
}

} // namespace

namespace mgmem_detail {
using u64 = uint64_t;

struct RangeClaim;
using ForeignMap = std::map<uintptr_t, RangeClaim *>;

struct RangeClaim {
    uintptr_t begin = 0;
    uintptr_t end = 0;
    u64 external_id = 0;
    std::atomic<bool> releasing{false};
    ForeignMap::iterator map_it{};
    // External imports and custom-provider backings may return arbitrary
    // addresses, so their claims must be checked against every live range.
    // Default-allocator blocks cannot overlap one another.
    bool foreign = false;
    bool indexed = false;
    bool in_overlap = false;
    bool has_reserved_map_node = false;
    bool published = false;
    uint8_t shard = 0;
};

// Registry references belong to one explicit cleanup path. Destruction never
// drops an uncertain claim retained by a poisoned domain.
// Hot Arena/System fields stay in the first 64-byte cache line; cold external
// import metadata stays at the tail. The leading five fields preserve positional
// aggregate initialization used by internal callers and white-box tests.
struct Backing {
    void *address = nullptr;
    u64 bytes = 0;
    u64 alignment = 0;
    u64 used = 0;
    bool pending = false;
    bool claim_active = false;
    bool external = false;
    bool external_checked = false;
    uint32_t access = MGMEM_WRITE;
    // Private metadata links only. Rollback copies never consume these links;
    // destruction never unlinks or drops an uncertain registry claim.
    Backing *next = nullptr;
    Backing *previous = nullptr;
    u64 used_generation = 0;
    std::list<RangeClaim>::iterator claim_node{};
    void *external_context = nullptr;
    union ExternalRelease {
        void (*unchecked)(void *);
        mgmem_status (*checked)(void *);
        constexpr ExternalRelease() noexcept : unchecked(nullptr) {}
        constexpr explicit ExternalRelease(void (*fn)(void *)) noexcept : unchecked(fn) {}
        constexpr explicit ExternalRelease(mgmem_status (*fn)(void *)) noexcept : checked(fn) {}
    } external_release{};
};

// The runtime needs stable backing addresses and allocation-free detachment,
// but no general list interface. Empty and temporary lists own no heap storage.
class BackingList {
    Backing *head_ = nullptr;
    Backing *tail_ = nullptr;

    void append(Backing *node) noexcept {
        node->previous = tail_;
        node->next = nullptr;
        if (tail_) tail_->next = node;
        else head_ = node;
        tail_ = node;
    }

    void unlink(Backing *node) noexcept {
        if (node->previous) node->previous->next = node->next;
        else head_ = node->next;
        if (node->next) node->next->previous = node->previous;
        else tail_ = node->previous;
        node->previous = nullptr;
        node->next = nullptr;
    }

public:
    struct iterator {
        Backing *node = nullptr;
        Backing &operator*() const noexcept { return *node; }
        Backing *operator->() const noexcept { return node; }
        iterator &operator++() noexcept { node = node->next; return *this; }
        bool operator==(iterator other) const noexcept { return node == other.node; }
        bool operator!=(iterator other) const noexcept { return node != other.node; }
    };

    BackingList() = default;
    BackingList(const BackingList &) = delete;
    BackingList &operator=(const BackingList &) = delete;
    ~BackingList() noexcept { clear(); }

    void clear() noexcept {
        while (head_) {
            Backing *node = head_;
            head_ = node->next;
            delete node;
        }
        tail_ = nullptr;
    }

    bool empty() const noexcept { return head_ == nullptr; }
    iterator begin() noexcept { return {head_}; }
    iterator end() noexcept { return {}; }
    iterator last() noexcept { return {tail_}; }
    Backing &front() noexcept { return *head_; }

    Backing *emplace_back(const Backing &value) {
        // No existing links change until allocation and construction succeed.
        Backing *node = new Backing(value);
        append(node);
        return node;
    }

    void erase(iterator position) noexcept {
        Backing *node = position.node;
        unlink(node);
        delete node;
    }

    // Only members of source are passed here, under the owning domain lock.
    void splice_one(BackingList &source, Backing *node) noexcept {
        source.unlink(node);
        append(node);
    }

    void splice_all(BackingList &source) noexcept {
        if (&source == this || source.empty()) return;
        if (tail_) {
            tail_->next = source.head_;
            source.head_->previous = tail_;
        } else head_ = source.head_;
        tail_ = source.tail_;
        source.head_ = nullptr;
        source.tail_ = nullptr;
    }
};

struct Allocation {
    Backing *backing = nullptr;
    u64 offset = 0;
    u64 bytes = 0;
    u64 readers = 0;
    bool writer = false;
    bool owner = false;
    bool pending = false;
};

struct Lease {
    u64 allocation = 0;
    bool writer = false;
};

// Handles remain monotonic IDs. Only these private records move during probing.
// One active record needs no table allocation; larger live sets use one array.
template<class Record>
class HandleTable {
    static_assert(std::is_trivially_copyable<Record>::value,
                  "Private handle records must move without throwing");
    static_assert(std::is_nothrow_copy_constructible<Record>::value,
                  "Private handle records must construct without throwing");
    struct Slot {
        u64 id;
        // Empty slots have no payload. Explicit construction starts its lifetime
        // in C++17 as well; never inspect value while id is 0.
        union { Record value; };
        Slot() noexcept : id(0) {}
        Slot(u64 key, Record record) noexcept : id(key), value(record) {}
        void store(u64 key, const Record &record) noexcept {
            ::new (static_cast<void *>(&value)) Record(record);
            id = key;
        }
    };
    Slot single_{};
    std::unique_ptr<Slot[]> slots_;
    // With no array, this is only a bounded prediction for the next batch.
    // The first record still uses single_; quiet reclamation forgets the hint.
    size_t capacity_ = 0;
    size_t size_ = 0;
    unsigned shift_ = 64u;

    static unsigned compute_shift(size_t capacity) noexcept {
        const size_t mask = capacity - 1;
#if defined(_MSC_VER)
        unsigned long highest = 0;
# if defined(_WIN64)
        _BitScanReverse64(&highest, static_cast<unsigned __int64>(mask));
# else
        _BitScanReverse(&highest, static_cast<unsigned long>(mask));
# endif
        return 63u - static_cast<unsigned>(highest);
#else
        return static_cast<unsigned>(__builtin_clzll(static_cast<unsigned long long>(mask)));
#endif
    }

    static size_t index(u64 id, unsigned shift) noexcept {
        // IDs are a monotonic counter, so single-multiply Fibonacci hashing
        // (Knuth multiplicative hash, high bits) distributes them well with
        // one multiply on the dependency chain. shift is precomputed on grow().
        return static_cast<size_t>((id * 0x9E3779B97F4A7C15ull) >> shift);
    }

    static Slot *place(Slot *slots, size_t mask, unsigned shift, u64 id, const Record &record) noexcept {
        size_t position = index(id, shift);
        while (slots[position].id) position = (position + 1) & mask;
        slots[position].store(id, record);
        return &slots[position];
    }

    MGMEM_NOINLINE void grow() {
        const size_t maximum = std::numeric_limits<size_t>::max() / sizeof(Slot);
        if (slots_ && capacity_ > maximum / 2) throw std::bad_alloc();
        const size_t next = slots_ ? capacity_ * 2 : std::max(capacity_, size_t{4});
        if (next > maximum) throw std::bad_alloc();
        auto fresh = std::make_unique<Slot[]>(next);
        const size_t next_mask = next - 1;
        const unsigned next_shift = compute_shift(next);
        if (!slots_) place(fresh.get(), next_mask, next_shift, single_.id, single_.value);
        else for (size_t i = 0; i < capacity_; ++i)
            if (slots_[i].id) place(fresh.get(), next_mask, next_shift, slots_[i].id, slots_[i].value);
        slots_.swap(fresh);
        capacity_ = next;
        shift_ = next_shift;
        single_.id = 0;
    }

public:
    HandleTable() = default;
    HandleTable(const HandleTable &) = delete;
    HandleTable &operator=(const HandleTable &) = delete;
    bool empty() const noexcept { return size_ == 0; }
    size_t size() const noexcept { return size_; }

    // The caller takes a fresh nonzero ID under the domain lock before insertion.
    Record &insert_fresh(u64 id, const Record &value) {
        if (!slots_ && !size_) {
            single_.store(id, value);
            size_ = 1;
            return single_.value;
        }
        if (!slots_ || size_ >= capacity_ - capacity_ / 4) grow();
        auto *slot = place(slots_.get(), capacity_ - 1, shift_, id, value);
        ++size_;
        return slot->value;
    }

    Slot *find(u64 id) noexcept {
        if (!slots_) return single_.id == id && id ? &single_ : nullptr;
        const size_t mask = capacity_ - 1;
        size_t position = index(id, shift_);
        while (const u64 slot_id = slots_[position].id) {
            if (slot_id == id) return &slots_[position];
            position = (position + 1) & mask;
        }
        return nullptr;
    }

    // A location returned under the same lock remains valid until this erase.
    void erase_found(Slot *slot) noexcept {
        if (!slots_) {
            single_.id = 0;
            size_ = 0;
            return;
        }
        const size_t mask = capacity_ - 1;
        const unsigned shift = shift_;
        size_t hole = static_cast<size_t>(slot - slots_.get());
        if (--size_ == 0) {
            slots_.reset();
            // Learn short phases without retaining heap storage or reserving
            // an unbounded historical peak for a later two-record workload.
            capacity_ = std::min(capacity_, size_t{128});
            shift_ = 64u;
            single_.id = 0;
            return;
        }
        for (size_t current = (hole + 1) & mask; slots_[current].id;
                current = (current + 1) & mask) {
            const size_t home = index(slots_[current].id, shift);
            // Move only when the hole lies on this entry's probe path. Keep
            // scanning past at-home entries: later entries may still cross it.
            if (((hole - home) & mask) < ((current - home) & mask)) {
                slots_[hole].store(slots_[current].id, slots_[current].value);
                hole = current;
            }
        }
        slots_[hole].id = 0;
    }

    void erase(u64 id) noexcept {
        if (auto *slot = find(id)) erase_found(slot);
    }

    // Used only when there are no active leases. Empty batches retain no array.
    void release_storage() noexcept {
        slots_.reset();
        capacity_ = 0;
        size_ = 0;
        shift_ = 64u;
        single_.id = 0;
    }
};

using AllocationTable = HandleTable<Allocation>;
using LeaseTable = HandleTable<Lease>;
} // namespace mgmem_detail

namespace {
using namespace mgmem_detail;

// This registry is scoped to one loaded runtime. It stores no domain pointers.
// Lock order is strictly:
//   domain->mutex -> foreign_mutex -> default_shards[0] -> ... -> default_shards[7]
// Never acquire in reverse. Callbacks run with no lock held.
// Owned allocations may be legitimately recycled by malloc before an old
// deallocation callback has returned, so their claims may overlap transiently
// only while the old callback has no owner/lease. Imports reject overlap with
// every claim, even those callbacks' still-charged ranges. A checked external
// release may report failure or leave ownership uncertain; its claim never
// becomes reusable until the callback has succeeded. The legacy void callback
// retains its historical provider-reuse behavior.
constexpr size_t max_claim_spares = 256;
constexpr size_t default_claim_shards = 8;
constexpr size_t max_shard_spares = max_claim_spares / default_claim_shards;
constexpr size_t max_domain_claim_spares = 32;

struct DefaultClaimShard {
    std::mutex mutex;
    std::atomic<size_t> claim_count{0};
    std::list<RangeClaim> claims;
    std::list<RangeClaim> spares;
    // Explicit padding separates adjacent shard mutexes onto distinct cache lines
    // without alignas(64) (avoids MSVC /W4 C4324 and over-aligned new).
    unsigned char cache_pad_[64]{};
};

struct RangeRegistry {
    std::mutex foreign_mutex;
    std::atomic<size_t> foreign_count{0};
    std::list<RangeClaim> foreign_claims;
    // Rare foreign claims that overlap a releasing/poisoned interval or had an
    // invalid address range stay out of foreign_map so foreign_map preserves
    // strict pairwise disjointness.
    std::list<RangeClaim> overlap_claims;
    std::list<RangeClaim> foreign_spares;
    using ForeignMap = std::map<uintptr_t, RangeClaim *>;
    ForeignMap foreign_map;
    std::vector<ForeignMap::node_type> foreign_map_spares;
    size_t reserved_foreign_map_nodes = 0;
    HandleTable<uint8_t> external_ids;
    unsigned char foreign_pad_[64]{};
    std::array<DefaultClaimShard, default_claim_shards> default_shards;

    size_t default_claim_count() noexcept {
        size_t total = 0;
        for (auto &shard : default_shards) {
            std::lock_guard<std::mutex> lock(shard.mutex);
            total += shard.claims.size();
        }
        return total;
    }

    size_t foreign_claim_count() noexcept {
        std::lock_guard<std::mutex> lock(foreign_mutex);
        return foreign_claims.size() + overlap_claims.size();
    }

    size_t foreign_index_count() noexcept {
        std::lock_guard<std::mutex> lock(foreign_mutex);
        return foreign_map.size();
    }

    size_t external_id_count() noexcept {
        std::lock_guard<std::mutex> lock(foreign_mutex);
        return external_ids.size();
    }

    size_t overlap_claim_count() noexcept {
        std::lock_guard<std::mutex> lock(foreign_mutex);
        return overlap_claims.size();
    }

    size_t foreign_count_value() const noexcept {
        return foreign_count.load(std::memory_order_acquire);
    }

    size_t spare_claim_count() noexcept {
        size_t total = 0;
        {
            std::lock_guard<std::mutex> lock(foreign_mutex);
            total += foreign_spares.size();
        }
        for (auto &shard : default_shards) {
            std::lock_guard<std::mutex> lock(shard.mutex);
            total += shard.spares.size();
        }
        return total;
    }
};

// Constructed on first domain creation or claim so any consumer static domain
// finishes constructing after it and is destroyed before it at process exit.
RangeRegistry &range_registry() {
    static RangeRegistry instance;
    return instance;
}

// Reuses a spare node when one is available; the returned node still carries
// stale field values and must be fully overwritten by the caller.
std::list<RangeClaim>::iterator claim_node_acquire(std::list<RangeClaim> &claims,
                                                   std::list<RangeClaim> &spares) {
    if (spares.empty()) {
        claims.emplace_back();
        return std::prev(claims.end());
    }
    auto node = spares.begin();
    claims.splice(claims.end(), spares, node);
    return node;
}

bool ranges_overlap(uintptr_t begin, uintptr_t end, const RangeClaim &claim) noexcept {
    return begin < claim.end && claim.begin < end;
}

// Caller holds registry.foreign_mutex. Allocates a detached std::map node into
// foreign_map_spares without touching foreign_map (cannot collide with keys).
void ensure_foreign_map_spare(RangeRegistry &registry, size_t needed) {
    const size_t target_cap = std::max(needed, max_claim_spares);
    if (registry.foreign_map_spares.capacity() < target_cap) {
        registry.foreign_map_spares.reserve(target_cap);
    }
    while (registry.foreign_map_spares.size() < needed) {
        RangeRegistry::ForeignMap scratch;
        scratch.emplace(0, nullptr);
        auto handle = scratch.extract(scratch.begin());
        registry.foreign_map_spares.push_back(std::move(handle));
    }
}

void trim_foreign_map_spares(RangeRegistry &registry) noexcept {
    const size_t limit = max_claim_spares + registry.reserved_foreign_map_nodes;
    while (registry.foreign_map_spares.size() > limit) {
        registry.foreign_map_spares.pop_back();
    }
}

// Caller holds registry.foreign_mutex. foreign_map holds strictly pairwise
// disjoint intervals, so checking predecessor and lower_bound is necessary and
// sufficient for any-overlap queries (including releasing intervals).
bool foreign_map_overlaps_any(const RangeRegistry::ForeignMap &index,
                              uintptr_t begin, uintptr_t end) noexcept {
    if (index.empty()) return false;
    auto it = index.lower_bound(begin);
    if (it != index.begin()) {
        const auto prev = std::prev(it);
        if (ranges_overlap(begin, end, *prev->second)) return true;
    }
    if (it != index.end() && ranges_overlap(begin, end, *it->second)) return true;
    return false;
}

// Caller holds registry.foreign_mutex. Checks for overlap with any live
// (!releasing) interval in foreign_map, continuing past releasing blocks to
// catch coalesced multi-block overlaps. Also reports overlaps_any so callers
// know whether inserting [begin, end) into foreign_map would break disjointness.
bool foreign_map_overlaps_live(const RangeRegistry::ForeignMap &index,
                               uintptr_t begin, uintptr_t end,
                               const RangeClaim *self,
                               bool &overlaps_any) noexcept {
    overlaps_any = false;
    if (index.empty()) return false;
    auto it = index.lower_bound(begin);
    if (it != index.begin()) {
        const auto prev = std::prev(it);
        if (prev->second != self && ranges_overlap(begin, end, *prev->second)) {
            overlaps_any = true;
            if (!prev->second->releasing.load(std::memory_order_acquire)) return true;
        }
    }
    for (; it != index.end() && it->first < end; ++it) {
        if (it->second != self && ranges_overlap(begin, end, *it->second)) {
            overlaps_any = true;
            if (!it->second->releasing.load(std::memory_order_acquire)) return true;
        }
    }
    return false;
}

// Caller holds registry.foreign_mutex and has verified foreign_map_spares is
// non-empty and [begin, end) does not overlap any existing foreign_map entry.
void foreign_map_insert_noexcept(RangeRegistry &registry, RangeClaim &claim) noexcept {
    auto handle = std::move(registry.foreign_map_spares.back());
    registry.foreign_map_spares.pop_back();
    handle.key() = claim.begin;
    handle.mapped() = &claim;
    auto res = registry.foreign_map.insert(std::move(handle));
    if (res.inserted) {
        claim.map_it = res.position;
        claim.indexed = true;
    }
}

// Caller holds registry.foreign_mutex (single writer of foreign_count).
// Publishes 0 -> 1 with seq_cst before scanning default shards; paired with
// seq_cst shard.claim_count store before seq_cst foreign_count load on default
// fast paths to eliminate locking empty shards without a Dekker store-load race.
struct ForeignZeroToOneGate {
    std::atomic<size_t> &count;
    bool active = false;
    bool committed = false;
    ForeignZeroToOneGate(std::atomic<size_t> &c, bool need_gate) noexcept : count(c), active(need_gate) {
        if (active) count.store(1, std::memory_order_seq_cst);
    }
    ~ForeignZeroToOneGate() noexcept {
        if (active && !committed) count.store(0, std::memory_order_release);
    }
    ForeignZeroToOneGate(const ForeignZeroToOneGate &) = delete;
    ForeignZeroToOneGate &operator=(const ForeignZeroToOneGate &) = delete;
};

mgmem_status claim_range(const void *data, u64 bytes, u64 external_id, Backing &backing) noexcept {
    backing.claim_active = false;
    backing.claim_node = {};
    const auto begin = reinterpret_cast<uintptr_t>(data);
    if (!data || bytes == 0 || bytes > std::numeric_limits<uintptr_t>::max() - begin)
        return MGMEM_OVERFLOW;
    const auto end = begin + static_cast<uintptr_t>(bytes);
    try {
        auto &registry = range_registry();
        std::lock_guard<std::mutex> foreign_lock(registry.foreign_mutex);
        const size_t cur_foreign = registry.foreign_count.load(std::memory_order_relaxed);
        const bool already_foreign = cur_foreign != 0;
        if (already_foreign) {
            if (registry.external_ids.find(external_id) != nullptr) return MGMEM_BUSY;
            if (foreign_map_overlaps_any(registry.foreign_map, begin, end)) return MGMEM_BUSY;
            for (const auto &claim : registry.overlap_claims) {
                if (ranges_overlap(begin, end, claim)) return MGMEM_BUSY;
            }
        }
        ForeignZeroToOneGate gate(registry.foreign_count, !already_foreign);
        const auto shard_load_order = already_foreign ? std::memory_order_acquire : std::memory_order_seq_cst;
        for (auto &shard : registry.default_shards) {
            if (shard.claim_count.load(shard_load_order) == 0) continue;
            std::lock_guard<std::mutex> shard_lock(shard.mutex);
            for (const auto &claim : shard.claims) {
                if (ranges_overlap(begin, end, claim)) return MGMEM_BUSY;
            }
        }
        ensure_foreign_map_spare(registry, registry.reserved_foreign_map_nodes + 1);
        auto node = claim_node_acquire(registry.foreign_claims, registry.foreign_spares);
        try {
            registry.external_ids.insert_fresh(external_id, uint8_t{1});
        } catch (...) {
            if (registry.foreign_spares.size() >= max_claim_spares) registry.foreign_claims.erase(node);
            else registry.foreign_spares.splice(registry.foreign_spares.end(), registry.foreign_claims, node);
            trim_foreign_map_spares(registry);
            throw;
        }
        auto &claim = *node;
        claim.begin = begin;
        claim.end = end;
        claim.external_id = external_id;
        claim.releasing.store(false, std::memory_order_relaxed);
        claim.map_it = {};
        claim.foreign = true;
        claim.indexed = false;
        claim.in_overlap = false;
        claim.has_reserved_map_node = false;
        claim.published = true;
        claim.shard = 0;
        foreign_map_insert_noexcept(registry, claim);
        if (already_foreign) {
            registry.foreign_count.store(cur_foreign + 1, std::memory_order_release);
        } else {
            gate.committed = true;
        }
        backing.claim_node = node;
        backing.claim_active = true;
        return MGMEM_OK;
    } catch (const std::bad_alloc &) { return MGMEM_OUT_OF_MEMORY; }
    catch (...) { return MGMEM_PROVIDER_ERROR; }
}

mgmem_status reserve_owned_claim(Backing &backing, bool foreign, uint8_t shard_index = 0) noexcept {
    backing.claim_active = false;
    backing.claim_node = {};
    try {
        auto &registry = range_registry();
        if (foreign) {
            std::lock_guard<std::mutex> lock(registry.foreign_mutex);
            ensure_foreign_map_spare(registry, registry.reserved_foreign_map_nodes + 1);
            auto node = claim_node_acquire(registry.foreign_claims, registry.foreign_spares);
            auto &claim = *node;
            claim.begin = 0;
            claim.end = 0;
            claim.external_id = 0;
            claim.releasing.store(false, std::memory_order_relaxed);
            claim.map_it = {};
            claim.foreign = true;
            claim.indexed = false;
            claim.in_overlap = false;
            claim.has_reserved_map_node = true;
            claim.published = false;
            claim.shard = 0;
            ++registry.reserved_foreign_map_nodes;
            backing.claim_node = node;
            backing.claim_active = true;
            return MGMEM_OK;
        }
        const uint8_t s = static_cast<uint8_t>(shard_index & (default_claim_shards - 1));
        auto &shard = registry.default_shards[s];
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto node = claim_node_acquire(shard.claims, shard.spares);
        auto &claim = *node;
        claim.begin = 0;
        claim.end = 0;
        claim.external_id = 0;
        claim.releasing.store(false, std::memory_order_relaxed);
        claim.map_it = {};
        claim.foreign = false;
        claim.indexed = false;
        claim.in_overlap = false;
        claim.has_reserved_map_node = false;
        claim.published = false;
        claim.shard = s;
        const size_t cur_count = shard.claim_count.load(std::memory_order_relaxed);
        shard.claim_count.store(cur_count + 1, std::memory_order_seq_cst);
        backing.claim_node = node;
        backing.claim_active = true;
        return MGMEM_OK;
    } catch (const std::bad_alloc &) { return MGMEM_OUT_OF_MEMORY; }
    catch (...) { return MGMEM_PROVIDER_ERROR; }
}

// Caller holds registry.foreign_mutex. Checks foreign_map and overlap_claims for
// any live (!releasing) conflict with [begin, end).
bool foreign_overlaps_live(const RangeRegistry &registry, uintptr_t begin, uintptr_t end,
                           const RangeClaim *self, bool &map_overlaps_any) noexcept {
    if (foreign_map_overlaps_live(registry.foreign_map, begin, end, self, map_overlaps_any))
        return true;
    for (const auto &claim : registry.overlap_claims) {
        if (&claim != self && !claim.releasing.load(std::memory_order_acquire) &&
            ranges_overlap(begin, end, claim))
            return true;
    }
    return false;
}

mgmem_status publish_owned_claim(const Backing &backing, void *data, u64 bytes, bool &unsafe_address) noexcept {
    unsafe_address = false;
    if (!data) return MGMEM_OK;
    const auto begin = reinterpret_cast<uintptr_t>(data);
    const bool range_valid = bytes <= std::numeric_limits<uintptr_t>::max() - begin;
    const auto end = range_valid ? begin + static_cast<uintptr_t>(bytes) : std::numeric_limits<uintptr_t>::max();
    if (!backing.claim_active) {
        unsafe_address = true;
        return MGMEM_PROVIDER_ERROR;
    }
    auto &registry = range_registry();
    auto node = backing.claim_node;
    auto &own = *node;
    if (!own.foreign) {
        auto &shard = registry.default_shards[own.shard];
        std::unique_lock<std::mutex> shard_lock(shard.mutex);
        if (registry.foreign_count.load(std::memory_order_seq_cst) == 0) {
            unsafe_address = !range_valid;
            own.begin = begin;
            own.end = end;
            own.published = true;
            return unsafe_address ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
        }
        // Slow path: preserve strict lock order (foreign_mutex -> shard.mutex).
        shard_lock.unlock();
        std::lock_guard<std::mutex> foreign_lock(registry.foreign_mutex);
        shard_lock.lock();
        bool ignored_any = false;
        unsafe_address = !range_valid ||
            foreign_overlaps_live(registry, begin, end, &own, ignored_any);
        own.begin = begin;
        own.end = end;
        own.published = true;
        return unsafe_address ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
    }
    std::lock_guard<std::mutex> foreign_lock(registry.foreign_mutex);
    const size_t cur_foreign = registry.foreign_count.load(std::memory_order_relaxed);
    const bool already_foreign = cur_foreign != 0;
    const bool need_gate = !already_foreign && !own.published;
    ForeignZeroToOneGate gate(registry.foreign_count, need_gate);
    bool map_overlaps_any = false;
    bool conflicts = already_foreign && foreign_overlaps_live(registry, begin, end, &own, map_overlaps_any);
    const auto shard_load_order = already_foreign ? std::memory_order_acquire : std::memory_order_seq_cst;
    if (!conflicts) {
        for (auto &shard : registry.default_shards) {
            if (shard.claim_count.load(shard_load_order) == 0) continue;
            std::lock_guard<std::mutex> shard_lock(shard.mutex);
            for (const auto &claim : shard.claims) {
                if (!claim.releasing.load(std::memory_order_acquire) &&
                    ranges_overlap(begin, end, claim)) {
                    conflicts = true;
                    break;
                }
            }
            if (conflicts) break;
        }
    }
    unsafe_address = !range_valid || conflicts;
    own.begin = begin;
    own.end = end;
    if (own.has_reserved_map_node) {
        --registry.reserved_foreign_map_nodes;
        own.has_reserved_map_node = false;
    }
    if (!unsafe_address && !map_overlaps_any) {
        foreign_map_insert_noexcept(registry, own);
    } else {
        registry.overlap_claims.splice(registry.overlap_claims.end(), registry.foreign_claims, node);
        own.in_overlap = true;
        trim_foreign_map_spares(registry);
    }
    // Always commit the foreign publication (even when unsafe_address places own
    // into overlap_claims) so foreign_count stays >= 1 and default fast paths
    // never bypass overlap_claims.
    if (!own.published) {
        own.published = true;
        if (need_gate) gate.committed = true;
        else registry.foreign_count.store(cur_foreign + 1, std::memory_order_release);
    }
    return unsafe_address ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
}

// Fast-path default claim publish from a domain-local pre-allocated claim list
// (zero lock acquisition during reserve; single shard lock when no foreign claims exist).
mgmem_status publish_default_claim_local(std::list<RangeClaim> &local_claim, Backing &backing,
                                         void *data, u64 bytes, bool &unsafe_address) noexcept {
    unsafe_address = false;
    if (!data) {
        backing.claim_active = false;
        backing.claim_node = {};
        return MGMEM_OK;
    }
    const auto begin = reinterpret_cast<uintptr_t>(data);
    const bool range_valid = bytes <= std::numeric_limits<uintptr_t>::max() - begin;
    const auto end = range_valid ? begin + static_cast<uintptr_t>(bytes) : std::numeric_limits<uintptr_t>::max();
    if (!backing.claim_active || local_claim.empty()) {
        unsafe_address = true;
        return MGMEM_PROVIDER_ERROR;
    }
    auto &registry = range_registry();
    auto node = local_claim.begin();
    auto &own = *node;
    auto &shard = registry.default_shards[own.shard];
    std::unique_lock<std::mutex> shard_lock(shard.mutex);
    const size_t prev_count = shard.claim_count.load(std::memory_order_relaxed);
    shard.claim_count.store(prev_count + 1, std::memory_order_seq_cst);
    if (registry.foreign_count.load(std::memory_order_seq_cst) == 0) {
        unsafe_address = !range_valid;
        own.begin = begin;
        own.end = end;
        own.published = true;
        shard.claims.splice(shard.claims.end(), local_claim, node);
        return unsafe_address ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
    }
    shard.claim_count.store(prev_count, std::memory_order_release);
    shard_lock.unlock();
    std::lock_guard<std::mutex> foreign_lock(registry.foreign_mutex);
    shard_lock.lock();
    bool ignored_any = false;
    unsafe_address = !range_valid ||
        foreign_overlaps_live(registry, begin, end, &own, ignored_any);
    own.begin = begin;
    own.end = end;
    own.published = true;
    shard.claims.splice(shard.claims.end(), local_claim, node);
    const size_t cur_count = shard.claim_count.load(std::memory_order_relaxed);
    shard.claim_count.store(cur_count + 1, std::memory_order_release);
    return unsafe_address ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
}

void releasing_claim(const Backing &backing, bool releasing) noexcept {
    if (!backing.claim_active) return;
    backing.claim_node->releasing.store(releasing, std::memory_order_release);
}

void drop_claim(Backing &backing, std::list<RangeClaim> *return_default_spare = nullptr) noexcept {
    if (!backing.claim_active) return;
    auto &registry = range_registry();
    auto node = backing.claim_node;
    // Any excess node spliced here is destroyed after releasing registry locks.
    std::list<RangeClaim> to_free;
    if (node->foreign) {
        std::lock_guard<std::mutex> lock(registry.foreign_mutex);
        if (node->indexed) {
            auto handle = registry.foreign_map.extract(node->map_it);
            node->map_it = {};
            node->indexed = false;
            const size_t spare_limit = std::min(registry.foreign_map_spares.capacity(),
                max_claim_spares + registry.reserved_foreign_map_nodes);
            if (registry.foreign_map_spares.size() < spare_limit) {
                registry.foreign_map_spares.push_back(std::move(handle));
            }
        }
        if (node->has_reserved_map_node) {
            --registry.reserved_foreign_map_nodes;
            node->has_reserved_map_node = false;
            trim_foreign_map_spares(registry);
        }
        if (node->external_id != 0) {
            registry.external_ids.erase(node->external_id);
        }
        auto &claims = node->in_overlap ? registry.overlap_claims : registry.foreign_claims;
        const bool was_published = node->published;
        node->in_overlap = false;
        node->published = false;
        node->map_it = {};
        if (registry.foreign_spares.size() >= max_claim_spares) to_free.splice(to_free.end(), claims, node);
        else registry.foreign_spares.splice(registry.foreign_spares.end(), claims, node);
        if (was_published) {
            const size_t cur_foreign = registry.foreign_count.load(std::memory_order_relaxed);
            registry.foreign_count.store(cur_foreign - 1, std::memory_order_release);
        }
    } else {
        auto &shard = registry.default_shards[node->shard];
        std::lock_guard<std::mutex> lock(shard.mutex);
        node->published = false;
        node->map_it = {};
        if (return_default_spare) {
            return_default_spare->splice(return_default_spare->end(), shard.claims, node);
        } else if (shard.spares.size() >= max_shard_spares) {
            to_free.splice(to_free.end(), shard.claims, node);
        } else {
            shard.spares.splice(shard.spares.end(), shard.claims, node);
        }
        const size_t cur_count = shard.claim_count.load(std::memory_order_relaxed);
        shard.claim_count.store(cur_count - 1, std::memory_order_release);
    }
    backing.claim_active = false;
    backing.claim_node = {};
}
} // namespace

// Opaque core state grouped by hotness to keep lock, entry guards, counters,
// handle tables, and Arena cursors on minimal cache lines. Placing the 144 B
// cold zone before mutex isolates mutex from preceding heap allocations across
// 128 B L2 spatial-prefetcher pairs without alignas(64) (avoids MSVC /W4 C4324).
struct mgmem_domain {
    // Leading 144 B cold zone: snapshot/import stats, provider table, condvar.
    u64 page = 0;
    u64 external_bytes = 0;
    u64 external_count = 0;
    u64 pending_import_bytes = 0;
    u64 import_count = 0;
    mgmem_provider_v1 provider{};
    std::condition_variable changed;

    // Hot zone 1: lock, entry guards, active drain waiter count, and identity.
    std::mutex mutex;
    uint32_t state = MGMEM_OPEN;
    uint32_t mode = MGMEM_SYSTEM;
    bool maintenance = false;
    bool provider_poisoned = false;
    bool custom_provider = false;
    bool arena_search_valid = false;
    uint32_t drain_waiters = 0;
    u64 id = 0;

    // Hot zone 2: monotonic ID and hot accounting counters.
    u64 next_id = 1;
    u64 budget = 0;
    u64 backing_bytes = 0;
    u64 reserved_bytes = 0;
    u64 live_bytes = 0;
    u64 retiring_bytes = 0;
    u64 allocation_count = 0;
    u64 cumulative_requested = 0;

    // Hot zone 3: owner and lease tables.
    mgmem_detail::AllocationTable allocations;
    mgmem_detail::LeaseTable leases;

    // Hot zone 4: Arena backing chain and first-fit cursors.
    mgmem_detail::BackingList backing;
    // Earliest non-known-full Arena block (always stops at pending blocks).
    mgmem_detail::BackingList::iterator arena_first_open;
    // A first-fit lower bound for requests with no smaller size or alignment.
    // Earlier blocks cannot regain space until reset or a pending publication.
    mgmem_detail::BackingList::iterator arena_search;
    u64 arena_search_bytes = 0;
    u64 arena_search_alignment = 0;
    u64 generation = 1;
    u64 chunk_bytes = 0;

    // Warm maintenance counters, per-domain spares, and trailing cache guard.
    u64 pending = 0;
    u64 peak_bytes = 0;
    u64 provider_allocation_count = 0;
    std::list<mgmem_detail::RangeClaim> claim_spares;
    mgmem_detail::BackingList external_backing;
    unsigned char tail_cache_pad_[64]{};
};

namespace {
// drain waits for CLOSED or provider failure. Only publish those outcomes
// while holding the domain mutex so ordinary retirement never wakes waiters.
void mark_provider_poisoned(mgmem_domain &domain) noexcept {
    domain.provider_poisoned = true;
    if (domain.state == MGMEM_CLOSING && domain.drain_waiters != 0) domain.changed.notify_all();
}

void invalidate_arena_search(mgmem_domain &domain) noexcept {
    domain.arena_search_valid = false;
}

mgmem_status reserve_default_claim_local(mgmem_domain &domain, u64 alloc_id,
                                         std::list<RangeClaim> &local_claim,
                                         Backing &backing) noexcept {
    backing.claim_active = false;
    backing.claim_node = {};
    try {
        if (domain.claim_spares.empty()) {
            local_claim.emplace_back();
        } else {
            local_claim.splice(local_claim.end(), domain.claim_spares, domain.claim_spares.begin());
        }
        auto node = local_claim.begin();
        auto &claim = *node;
        claim.begin = 0;
        claim.end = 0;
        claim.external_id = 0;
        claim.releasing.store(false, std::memory_order_relaxed);
        claim.map_it = {};
        claim.foreign = false;
        claim.indexed = false;
        claim.in_overlap = false;
        claim.has_reserved_map_node = false;
        claim.published = false;
        claim.shard = static_cast<uint8_t>((domain.id ^ alloc_id) & (default_claim_shards - 1));
        backing.claim_node = node;
        backing.claim_active = true;
        return MGMEM_OK;
    } catch (const std::bad_alloc &) { return MGMEM_OUT_OF_MEMORY; }
    catch (...) { return MGMEM_PROVIDER_ERROR; }
}

mgmem_status allocate_backing(mgmem_domain &domain, u64 bytes, u64 alignment,
                              void **out) noexcept {
    *out = nullptr;
    if (domain.custom_provider) {
        try {
            return normalize_callback_status(
                domain.provider.allocate(domain.provider.context, bytes, alignment, out));
        } catch (const std::bad_alloc &) {
            return MGMEM_OUT_OF_MEMORY;
        } catch (...) {
            return MGMEM_PROVIDER_ERROR;
        }
    }
#if defined(_WIN32)
    *out = _aligned_malloc(static_cast<size_t>(bytes), static_cast<size_t>(alignment));
#else
    if (alignment <= alignof(std::max_align_t) && bytes >= alignof(std::max_align_t)) {
        *out = std::malloc(static_cast<size_t>(bytes));
    } else if (posix_memalign(out, static_cast<size_t>(alignment), static_cast<size_t>(bytes)) != 0) {
        *out = nullptr;
    }
#endif
    return *out ? MGMEM_OK : MGMEM_OUT_OF_MEMORY;
}

bool deallocate_backing(mgmem_domain &domain, Backing &backing,
                        std::list<RangeClaim> *return_default_spare = nullptr) noexcept {
    if (!backing.address) { drop_claim(backing, return_default_spare); return true; }
    if (!backing.external || !backing.external_checked)
        releasing_claim(backing, true);
    if (backing.external) {
        try {
            if (backing.external_checked) {
                if (backing.external_release.checked(backing.external_context) != MGMEM_OK) return false;
            } else {
                backing.external_release.unchecked(backing.external_context);
            }
        }
        catch (...) { releasing_claim(backing, false); return false; }
    } else if (domain.custom_provider) {
        try {
            domain.provider.deallocate(domain.provider.context, backing.address,
                                       backing.bytes, backing.alignment);
        } catch (...) {
            // A callback violating noexcept might already have freed the address.
            // Do not retry it and risk a double free; this domain becomes poisoned.
            releasing_claim(backing, false);
            return false;
        }
    } else {
#if defined(_WIN32)
        _aligned_free(backing.address);
#else
        std::free(backing.address);
#endif
    }
    drop_claim(backing, return_default_spare);
    return true;
}

bool take_id(mgmem_domain &domain, u64 &id) noexcept {
    if (domain.next_id == max_u64) return false;
    id = domain.next_id++;
    return true;
}

bool valid_handle(const mgmem_domain &domain, mgmem_handle_v1 handle) noexcept {
    return handle.runtime_origin == runtime_origin() && handle.domain_id == domain.id && handle.id != 0;
}

bool quiet(const mgmem_domain &domain) noexcept {
    return domain.allocations.empty() && domain.leases.empty() && domain.pending == 0 &&
           !domain.maintenance;
}

bool counters_fit(const mgmem_domain &domain, u64 bytes, bool new_backing) noexcept {
    u64 ignored = 0;
    return domain.allocation_count != max_u64 &&
           (!new_backing || domain.provider_allocation_count != max_u64) &&
           add(domain.cumulative_requested, bytes, ignored) &&
           add(domain.live_bytes, bytes, ignored);
}

void commit_allocation(mgmem_domain &domain, Allocation &allocation, u64 bytes) noexcept {
    allocation.owner = true;
    allocation.pending = false;
    domain.live_bytes += bytes;
    ++domain.allocation_count;
    domain.cumulative_requested += bytes;
}

// The allocation metadata has already been consumed. A SYSTEM allocation or an
// external backing in either mode is independently returned to its origin. Keep
// it charged until the callback finishes so another request cannot evade budget.
MGMEM_NOINLINE mgmem_status reclaim_standalone(mgmem_domain &domain, Backing *backing,
                                               std::unique_lock<std::mutex> &lock) noexcept {
    BackingList detached;
    const bool is_external = backing->external;
    const u64 freed_bytes = backing->bytes;
    if (is_external) {
        detached.splice_one(domain.external_backing, backing);
    } else {
        invalidate_arena_search(domain);
        if (domain.arena_first_open.node == backing)
            domain.arena_first_open = BackingList::iterator{backing->next};
        detached.splice_one(domain.backing, backing);
    }
    const bool want_spare = !is_external && !domain.custom_provider &&
        domain.claim_spares.size() < max_domain_claim_spares;
    ++domain.pending;
    lock.unlock();
    std::list<RangeClaim> returned_claim;
    const bool success = deallocate_backing(domain, detached.front(),
        want_spare ? &returned_claim : nullptr);
    // Destroy detached Backing node outside domain.mutex.
    detached.clear();
    lock.lock();
    if (!returned_claim.empty() && domain.claim_spares.size() < max_domain_claim_spares) {
        domain.claim_spares.splice(domain.claim_spares.end(), returned_claim);
    }
    if (success) {
        domain.backing_bytes -= freed_bytes;
        if (is_external) {
            domain.external_bytes -= freed_bytes;
            --domain.external_count;
        }
    }
    else mark_provider_poisoned(domain);
    --domain.pending;
    if (!returned_claim.empty()) {
        lock.unlock();
        returned_claim.clear();
    }
    return success ? MGMEM_OK : MGMEM_PROVIDER_ERROR;
}

// No allocations or leases exist when entering. Splicing is allocation-free.
// While callbacks run, maintenance blocks new allocation/reset/trim/drain.
mgmem_status reclaim_all(mgmem_domain &domain, std::unique_lock<std::mutex> &lock,
                         bool closing) {
    if (domain.provider_poisoned) return MGMEM_PROVIDER_ERROR;
    domain.allocations.release_storage();
    domain.leases.release_storage();
    invalidate_arena_search(domain);
    domain.arena_first_open = domain.backing.end();
    if (domain.backing.empty() && domain.external_backing.empty() && domain.claim_spares.empty()) {
        if (closing) {
            domain.state = MGMEM_CLOSED;
            if (domain.drain_waiters != 0) domain.changed.notify_all();
        }
        return MGMEM_OK;
    }
    BackingList detached;
    detached.splice_all(domain.backing);
    detached.splice_all(domain.external_backing);
    std::list<RangeClaim> spares_to_free;
    if (!domain.claim_spares.empty()) {
        spares_to_free.splice(spares_to_free.end(), domain.claim_spares);
    }
    domain.maintenance = true;
    ++domain.pending;
    lock.unlock();
    if (!spares_to_free.empty()) spares_to_free.clear();
    u64 released = 0;
    u64 external_released = 0, external_count_released = 0;
    bool success = true;
    for (auto &backing : detached) {
        if (deallocate_backing(domain, backing, nullptr)) {
            released += backing.bytes;
            if (backing.external) { external_released += backing.bytes; ++external_count_released; }
        }
        else success = false;
    }
    // Destroy detached Backing nodes outside domain.mutex.
    detached.clear();
    lock.lock();
    domain.backing_bytes -= released;
    domain.external_bytes -= external_released;
    domain.external_count -= external_count_released;
    --domain.pending;
    domain.maintenance = false;
    if (!success) {
        mark_provider_poisoned(domain);
    } else if (closing) {
        domain.state = MGMEM_CLOSED;
        if (domain.drain_waiters != 0) domain.changed.notify_all();
    }
    return success ? MGMEM_OK : MGMEM_PROVIDER_ERROR;
}

MGMEM_NOINLINE mgmem_status allocate_new_backing(
    mgmem_domain &domain, u64 bytes, u64 alignment, u64 admitted_charge,
    std::unique_lock<std::mutex> &lock, mgmem_handle_v1 *out) {
    if (domain.provider_allocation_count == max_u64) return MGMEM_OVERFLOW;
    const u64 capacity = domain.mode == MGMEM_ARENA ? std::max(bytes, domain.chunk_bytes) : bytes;
    if (capacity > max_object_bytes) return MGMEM_OVERFLOW;
    u64 total = 0;
    if (!add(admitted_charge, capacity, total)) return MGMEM_OVERFLOW;
    if (total > domain.budget) return MGMEM_OUT_OF_BUDGET;
    if (domain.pending == max_u64) return MGMEM_OVERFLOW;
    u64 id = 0;
    if (!take_id(domain, id)) return MGMEM_OVERFLOW;

    // Allocate metadata before accepting the provider operation. A throwing
    // table insertion removes the placeholder and never reserves any budget.
    Backing *backing_ptr = domain.backing.emplace_back(Backing{nullptr, capacity, alignment, 0, true});
    const auto backing_it = BackingList::iterator{backing_ptr};
    if (domain.mode == MGMEM_ARENA && domain.arena_first_open == domain.backing.end()) {
        domain.arena_first_open = backing_it;
    }
    auto rollback_before_unlock = [&]() noexcept {
        invalidate_arena_search(domain);
        if (domain.arena_first_open == backing_it)
            domain.arena_first_open = BackingList::iterator{backing_it->next};
        domain.backing.erase(backing_it);
    };
    try {
        domain.allocations.insert_fresh(id,
            Allocation{backing_ptr, 0, bytes, 0, false, false, true});
    } catch (...) {
        rollback_before_unlock();
        throw;
    }
    std::list<RangeClaim> local_default_claim;
    const mgmem_status claim_status = domain.custom_provider
        ? reserve_owned_claim(*backing_ptr, true)
        : reserve_default_claim_local(domain, id, local_default_claim, *backing_ptr);
    if (claim_status != MGMEM_OK) {
        domain.allocations.erase(id);
        rollback_before_unlock();
        return claim_status;
    }
    domain.reserved_bytes += capacity;
    domain.peak_bytes = std::max(domain.peak_bytes, total);
    ++domain.pending;
    lock.unlock();
    void *address = nullptr;
    const mgmem_status alloc_status = allocate_backing(domain, capacity, alignment, &address);
    const bool uncertain_alloc = alloc_status != MGMEM_OK && address != nullptr;
    mgmem_status status = alloc_status;
    const bool aligned = address && (reinterpret_cast<uintptr_t>(address) & (alignment - 1)) == 0;
    if (status == MGMEM_OK && !aligned) status = MGMEM_PROVIDER_ERROR;
    // Publish range claim outside domain.mutex (eliminating nested domain -> registry lock).
    // backing_ptr->pending == true and domain.pending >= 1 keep *backing_ptr exclusively owned.
    bool unsafe_address = false;
    const mgmem_status claim_status_after_callback = domain.custom_provider
        ? publish_owned_claim(*backing_ptr, address, capacity, unsafe_address)
        : publish_default_claim_local(local_default_claim, *backing_ptr, address, capacity, unsafe_address);
    lock.lock();
    // Counter headroom can have changed while a different callback was in
    // flight. Recheck before publication; rollback leaves old allocations live.
    if (status == MGMEM_OK && !counters_fit(domain, bytes, true)) status = MGMEM_OVERFLOW;
    if (status == MGMEM_OK && domain.state != MGMEM_OPEN) status = MGMEM_IS_CLOSED;
    if (status == MGMEM_OK && domain.provider_poisoned) status = MGMEM_PROVIDER_ERROR;
    if (claim_status_after_callback != MGMEM_OK) status = claim_status_after_callback;
    backing_ptr->address = address;
    if (status == MGMEM_OK) {
        // A previously skipped pending block can precede the cached start.
        invalidate_arena_search(domain);
        backing_ptr->pending = false;
        backing_ptr->used = bytes;
        backing_ptr->used_generation = domain.generation;
        domain.reserved_bytes -= capacity;
        domain.backing_bytes += capacity;
        ++domain.provider_allocation_count;
        --domain.pending;
        auto &allocation = domain.allocations.find(id)->value;
        commit_allocation(domain, allocation, bytes);
        *out = {domain.id, id, runtime_origin()};
        return MGMEM_OK;
    }
    // Failure or close raced with admission. Reservation stays charged and
    // pending keeps the domain/provider alive through rollback deallocation.
    BackingList failed_node;
    domain.allocations.erase(id);
    invalidate_arena_search(domain);
    if (domain.arena_first_open == backing_it)
        domain.arena_first_open = BackingList::iterator{backing_it->next};
    failed_node.splice_one(domain.backing, backing_ptr);
    if (!local_default_claim.empty() && domain.claim_spares.size() < max_domain_claim_spares) {
        domain.claim_spares.splice(domain.claim_spares.end(), local_default_claim);
    }
    const bool want_spare = !domain.custom_provider &&
        domain.claim_spares.size() < max_domain_claim_spares;
    lock.unlock();
    local_default_claim.clear();
    // Never deallocate a provider result that aliases a live region or came
    // from a failed/throwing allocate violating failure-atomicity: ownership
    // is uncertain, so keep its claim charged and poison the domain.
    std::list<RangeClaim> returned_claim;
    const bool reclaimed = !unsafe_address && !uncertain_alloc &&
        deallocate_backing(domain, failed_node.front(), want_spare ? &returned_claim : nullptr);
    failed_node.clear();
    lock.lock();
    if (!returned_claim.empty() && domain.claim_spares.size() < max_domain_claim_spares) {
        domain.claim_spares.splice(domain.claim_spares.end(), returned_claim);
    }
    domain.reserved_bytes -= capacity;
    --domain.pending;
    if (!reclaimed) {
        mark_provider_poisoned(domain);
        domain.backing_bytes += capacity;
        status = MGMEM_PROVIDER_ERROR;
    }
    if (!returned_claim.empty()) {
        lock.unlock();
        returned_claim.clear();
    }
    return status;
}
} // namespace

extern "C" {
uint32_t mgmem_abi_version_v1(void) { return (MGMEM_ABI_MAJOR << 16) | MGMEM_ABI_MINOR; }
uint64_t mgmem_capabilities_v1(void) {
    return MGMEM_CAP_SYSTEM | MGMEM_CAP_ARENA | MGMEM_CAP_CUSTOM_PROVIDER |
           MGMEM_CAP_RW_LEASE | MGMEM_CAP_EXPLICIT_COLLECTION |
           MGMEM_CAP_EXTERNAL_IMPORT | MGMEM_CAP_SOFT_BUDGET |
           MGMEM_CAP_CHECKED_EXTERNAL_RELEASE | MGMEM_CAP_ARENA_EXTERNAL_IMPORT;
}
uint64_t mgmem_runtime_origin_v1(void) { return runtime_origin(); }

mgmem_status mgmem_checked_mul_v1(u64 a, u64 b, u64 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = 0;
    if (b != 0 && a > max_u64 / b) return MGMEM_OVERFLOW;
    *out = a * b;
    return MGMEM_OK;
}

mgmem_status mgmem_checked_round_up_v1(u64 bytes, u64 alignment, u64 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = 0;
    if (!power_of_two(alignment)) return MGMEM_INVALID_ARGUMENT;
    return round_up(bytes, alignment, *out) ? MGMEM_OK : MGMEM_OVERFLOW;
}

mgmem_status mgmem_domain_create_v1(const mgmem_domain_options_v1 *options,
                                    mgmem_domain **out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = nullptr;
    return guarded([&]() -> mgmem_status {
        if (!options || options->struct_size < sizeof(*options)) return MGMEM_INVALID_ARGUMENT;
        const auto input = *options;
        if (input.abi_major != MGMEM_ABI_MAJOR || input.abi_minor > MGMEM_ABI_MINOR ||
            input.required_flags != 0) return MGMEM_UNSUPPORTED;
        if (input.reserved != 0 || input.mode > MGMEM_ARENA || input.budget_bytes == 0)
            return MGMEM_INVALID_ARGUMENT;
        if (input.mode == MGMEM_ARENA && input.arena_chunk_bytes == 0)
            return MGMEM_INVALID_ARGUMENT;
        if (input.arena_chunk_bytes > max_object_bytes) return MGMEM_OVERFLOW;
        bool has_provider = false;
        mgmem_provider_v1 provider{};
        if (input.provider) {
            if (input.provider->struct_size < sizeof(provider)) return MGMEM_INVALID_ARGUMENT;
            provider = *input.provider;
            has_provider = true;
            if (provider.abi_major != MGMEM_ABI_MAJOR || provider.abi_minor > MGMEM_ABI_MINOR ||
                provider.required_flags != 0) return MGMEM_UNSUPPORTED;
            if (!provider.allocate || !provider.deallocate || !provider.retain || !provider.release)
                return MGMEM_INVALID_ARGUMENT;
        }
        (void)range_registry();
        auto domain = std::make_unique<mgmem_domain>();
        if (!take_domain_id(domain->id)) return MGMEM_OVERFLOW;
        domain->mode = input.mode;
        domain->budget = input.budget_bytes;
        domain->chunk_bytes = input.arena_chunk_bytes;
        domain->page = page_size();
        if (has_provider) {
            domain->provider = provider;
            domain->custom_provider = true;
            try {
                domain->provider.retain(domain->provider.context);
            } catch (...) {
                return MGMEM_PROVIDER_ERROR;
            }
        }
        *out = domain.release();
        return MGMEM_OK;
    });
}

mgmem_status mgmem_allocate_v1(mgmem_domain *domain, u64 bytes, u64 alignment,
                               mgmem_handle_v1 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    if (!domain || bytes == 0 || !power_of_two(alignment)) {
        *out = {};
        return MGMEM_INVALID_ARGUMENT;
    }
    if (bytes > max_object_bytes ||
        alignment > std::numeric_limits<size_t>::max()) {
        *out = {};
        return MGMEM_OVERFLOW;
    }
    alignment = std::max(alignment, static_cast<u64>(sizeof(void *)));
    const mgmem_status status = guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        if (domain->maintenance) return MGMEM_BUSY;
        u64 admitted_charge = 0;
        if (!add(domain->backing_bytes, domain->reserved_bytes, admitted_charge)) return MGMEM_OVERFLOW;
        if (admitted_charge > domain->budget) return MGMEM_OUT_OF_BUDGET;
        if (!counters_fit(*domain, bytes, false)) return MGMEM_OVERFLOW;
        if (domain->next_id == max_u64) return MGMEM_OVERFLOW;
        if (domain->mode == MGMEM_ARENA) {
            const u64 align_mask = alignment - 1;
            const u64 current_gen = domain->generation;
            // Power-of-two alignments are nested: a skipped block that cannot
            // fit the cached request cannot fit this larger, stricter request.
            const bool can_resume_search = domain->arena_search_valid &&
                bytes >= domain->arena_search_bytes && alignment >= domain->arena_search_alignment;
            auto candidate = can_resume_search ? domain->arena_search : domain->arena_first_open;
            if (!can_resume_search) {
                // Advance arena_first_open monotonically past completely full blocks
                // (unable to satisfy even a 1-byte, sizeof(void*)-aligned request).
                // Always stop at pending blocks whose capacity is not yet published.
                constexpr u64 min_align_mask = static_cast<u64>(sizeof(void *)) - 1;
                while (candidate != domain->backing.end()) {
                    const auto &block = *candidate;
                    if (block.pending) break;
                    const u64 used = block.used_generation == current_gen ? block.used : 0;
                    const u64 avail = block.bytes - used;
                    const u64 min_pad = (0u - used) & min_align_mask;
                    if (avail > min_pad) break;
                    ++candidate;
                }
                domain->arena_first_open = candidate;
            }
            for (; candidate != domain->backing.end(); ++candidate) {
                auto &backing = *candidate;
                if (backing.pending || backing.alignment < alignment) continue;
                const u64 used = backing.used_generation == current_gen ? backing.used : 0;
                const u64 avail = backing.bytes - used;
                const u64 pad = (0u - used) & align_mask;
                if (avail < bytes || avail - bytes < pad) continue;
                const u64 offset = used + pad;
                u64 id = 0;
                if (!take_id(*domain, id)) return MGMEM_OVERFLOW;
                auto &insertion = domain->allocations.insert_fresh(id,
                    Allocation{&backing, offset, bytes, 0, false, false, false});
                commit_allocation(*domain, insertion, bytes);
                backing.used = offset + bytes;
                backing.used_generation = current_gen;
                // Keep stronger (smaller) shape hint on same-chunk hits; update
                // when starting fresh or advancing to a later chunk.
                if (!can_resume_search || candidate != domain->arena_search) {
                    domain->arena_search_valid = true;
                    domain->arena_search_bytes = bytes;
                    domain->arena_search_alignment = alignment;
                    domain->arena_search = candidate;
                }
                *out = {domain->id, id, runtime_origin()};
                return MGMEM_OK;
            }
            domain->arena_search_valid = true;
            domain->arena_search_bytes = bytes;
            domain->arena_search_alignment = alignment;
            domain->arena_search = domain->backing.end();
        }
        return allocate_new_backing(*domain, bytes, alignment, admitted_charge, lock, out);
    });
    if (status != MGMEM_OK) *out = {};
    return status;
}

static mgmem_status import_external_core(mgmem_domain *domain,
    const mgmem_external_buffer_v1 &input,
    mgmem_status (*release_checked)(void *), bool arena_only, mgmem_handle_v1 *out) {
    if (input.abi_major != MGMEM_ABI_MAJOR || input.abi_minor > MGMEM_ABI_MINOR ||
        input.required_flags != 0) return MGMEM_UNSUPPORTED;
    if (input.managing_runtime_origin != runtime_origin()) return MGMEM_STALE_HANDLE;
    if (!input.data || !input.capacity_bytes || !input.external_id || !input.retain ||
        (!input.release && !release_checked) || (input.release && release_checked) ||
        input.reserved || input.access > MGMEM_WRITE || !power_of_two(input.alignment))
        return MGMEM_INVALID_ARGUMENT;
    const auto base = reinterpret_cast<uintptr_t>(input.data);
    if (input.capacity_bytes > max_object_bytes ||
        input.alignment > std::numeric_limits<size_t>::max() ||
        input.capacity_bytes > std::numeric_limits<uintptr_t>::max() - base) return MGMEM_OVERFLOW;
    if ((base & (input.alignment - 1)) != 0) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (domain->mode != (arena_only ? MGMEM_ARENA : MGMEM_SYSTEM)) return MGMEM_UNSUPPORTED;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        if (domain->maintenance) return MGMEM_BUSY;
        if (!counters_fit(*domain, input.capacity_bytes, false) || domain->pending == max_u64 ||
            domain->external_count == max_u64 || domain->import_count == max_u64 ||
            domain->pending >= max_u64 - domain->external_count) return MGMEM_OVERFLOW;
        u64 total = 0, charged = 0;
        if (!add(domain->backing_bytes, domain->reserved_bytes, charged) ||
            !add(charged, input.capacity_bytes, total)) return MGMEM_OVERFLOW;
        if (total > domain->budget) return MGMEM_OUT_OF_BUDGET;
        u64 id = 0;
        if (!take_id(*domain, id)) return MGMEM_OVERFLOW;
        Backing imported{};
        imported.address = const_cast<void *>(input.data);
        imported.bytes = input.capacity_bytes;
        imported.alignment = input.alignment;
        imported.used = input.capacity_bytes;
        imported.pending = true;
        imported.external = true;
        imported.external_checked = release_checked != nullptr;
        imported.access = input.access;
        imported.external_context = input.context;
        if (release_checked) imported.external_release = Backing::ExternalRelease(release_checked);
        else imported.external_release = Backing::ExternalRelease(input.release);
        Backing *backing_ptr = domain->external_backing.emplace_back(imported);
        const auto backing_it = BackingList::iterator{backing_ptr};
        try {
            domain->allocations.insert_fresh(id,
                Allocation{backing_ptr, 0, input.capacity_bytes, 0, false, false, true});
        } catch (...) {
            domain->external_backing.erase(backing_it);
            throw;
        }
        const auto claimed = claim_range(input.data, input.capacity_bytes, input.external_id, *backing_ptr);
        if (claimed != MGMEM_OK) {
            domain->allocations.erase(id);
            domain->external_backing.erase(backing_it);
            return claimed;
        }
        domain->reserved_bytes += input.capacity_bytes;
        domain->pending_import_bytes += input.capacity_bytes;
        domain->peak_bytes = std::max(domain->peak_bytes, total);
        ++domain->pending;
        lock.unlock();
        mgmem_status status = MGMEM_PROVIDER_ERROR;
        bool retained = false, uncertain_retain = false;
        try { status = normalize_callback_status(input.retain(input.context)); retained = status == MGMEM_OK; }
        catch (...) { uncertain_retain = true; }
        lock.lock();
        if (status == MGMEM_OK && domain->state != MGMEM_OPEN) status = MGMEM_IS_CLOSED;
        if (status == MGMEM_OK && domain->provider_poisoned) status = MGMEM_PROVIDER_ERROR;
        if (status == MGMEM_OK && (!counters_fit(*domain, input.capacity_bytes, false) ||
                                  domain->import_count == max_u64 || domain->external_count == max_u64))
            status = MGMEM_OVERFLOW;
        // No budget recheck: this operation owns its reservation. A concurrent
        // soft reduction changes subsequent admission, not accepted work.
        if (status == MGMEM_OK) {
            backing_ptr->pending = false;
            domain->reserved_bytes -= input.capacity_bytes;
            domain->pending_import_bytes -= input.capacity_bytes;
            domain->backing_bytes += input.capacity_bytes;
            domain->external_bytes += input.capacity_bytes;
            ++domain->external_count;
            ++domain->import_count;
            --domain->pending;
            commit_allocation(*domain, domain->allocations.find(id)->value, input.capacity_bytes);
            *out = {domain->id, id, runtime_origin()};
            return MGMEM_OK;
        }
        BackingList failed_node;
        domain->allocations.erase(id);
        failed_node.splice_one(domain->external_backing, backing_ptr);
        lock.unlock();
        // Retain failure is contractually failure-atomic. If it threw, ownership
        // is unknowable; do not call release and risk freeing the caller's owner.
        bool reclaimed = !uncertain_retain;
        if (retained) reclaimed = deallocate_backing(*domain, failed_node.front(), nullptr);
        else if (reclaimed) drop_claim(failed_node.front());
        failed_node.clear();
        lock.lock();
        domain->reserved_bytes -= input.capacity_bytes;
        domain->pending_import_bytes -= input.capacity_bytes;
        --domain->pending;
        if (!reclaimed) {
            mark_provider_poisoned(*domain);
            domain->backing_bytes += input.capacity_bytes;
            domain->external_bytes += input.capacity_bytes;
            ++domain->external_count;
            status = MGMEM_PROVIDER_ERROR;
        }
        return status;
    });
}

static mgmem_status import_external_impl(mgmem_domain *domain,
    const mgmem_external_buffer_v1 *buffer,
    bool arena_only, mgmem_handle_v1 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = {};
    if (!domain || !buffer || buffer->struct_size < sizeof(*buffer)) return MGMEM_INVALID_ARGUMENT;
    const auto input = *buffer;
    return import_external_core(domain, input, nullptr, arena_only, out);
}

mgmem_status mgmem_import_external_v1(mgmem_domain *domain,
    const mgmem_external_buffer_v1 *buffer, mgmem_handle_v1 *out) {
    return import_external_impl(domain, buffer, false, out);
}

static mgmem_status import_external_checked_impl(mgmem_domain *domain,
    const mgmem_external_buffer_checked_v1 *buffer, bool arena_only, mgmem_handle_v1 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = {};
    if (!domain || !buffer || buffer->struct_size < sizeof(*buffer)) return MGMEM_INVALID_ARGUMENT;
    const auto input = *buffer;
    if (!input.release_checked) return MGMEM_INVALID_ARGUMENT;
    const mgmem_external_buffer_v1 adapted{
        sizeof(mgmem_external_buffer_v1), input.abi_major, input.abi_minor, input.required_flags,
        input.data, input.capacity_bytes, input.alignment, input.external_id, input.access,
        input.reserved, input.context, input.retain, nullptr, input.managing_runtime_origin};
    return import_external_core(domain, adapted, input.release_checked, arena_only, out);
}

mgmem_status mgmem_import_external_checked_v1(mgmem_domain *domain,
    const mgmem_external_buffer_checked_v1 *buffer, mgmem_handle_v1 *out) {
    return import_external_checked_impl(domain, buffer, false, out);
}

mgmem_status mgmem_import_external_arena_v1(mgmem_domain *domain,
    const mgmem_external_buffer_v1 *buffer, mgmem_handle_v1 *out) {
    return import_external_impl(domain, buffer, true, out);
}

mgmem_status mgmem_import_external_arena_checked_v1(mgmem_domain *domain,
    const mgmem_external_buffer_checked_v1 *buffer, mgmem_handle_v1 *out) {
    return import_external_checked_impl(domain, buffer, true, out);
}

mgmem_status mgmem_domain_set_budget_v1(mgmem_domain *domain, u64 bytes) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        domain->budget = bytes;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_release_v1(mgmem_domain *domain, mgmem_handle_v1 handle) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (!valid_handle(*domain, handle)) return MGMEM_STALE_HANDLE;
        auto found = domain->allocations.find(handle.id);
        if (!found || !found->value.owner || found->value.pending)
            return MGMEM_STALE_HANDLE;
        auto &allocation = found->value;
        allocation.owner = false;
        domain->live_bytes -= allocation.bytes;
        if (allocation.readers != 0 || allocation.writer) {
            domain->retiring_bytes += allocation.bytes;
            return MGMEM_OK;
        }
        Backing *backing = allocation.backing;
        domain->allocations.erase_found(found);
        return domain->mode == MGMEM_SYSTEM || backing->external
            ? reclaim_standalone(*domain, backing, lock) : MGMEM_OK;
    });
}

mgmem_status mgmem_borrow_acquire_v1(mgmem_domain *domain, mgmem_handle_v1 handle,
    u64 offset, u64 length, uint32_t access, mgmem_borrow_v1 *out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    if (!domain || length == 0 || access > MGMEM_WRITE) {
        *out = {};
        return MGMEM_INVALID_ARGUMENT;
    }
    const mgmem_status status = guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (!valid_handle(*domain, handle)) return MGMEM_STALE_HANDLE;
        auto found = domain->allocations.find(handle.id);
        if (!found || !found->value.owner || found->value.pending)
            return MGMEM_STALE_HANDLE;
        auto &allocation = found->value;
        if (access == MGMEM_WRITE && allocation.backing->external && allocation.backing->access != MGMEM_WRITE)
            return MGMEM_UNSUPPORTED;
        if (offset > allocation.bytes || length > allocation.bytes - offset)
            return MGMEM_INVALID_ARGUMENT;
        if (allocation.writer || (access == MGMEM_WRITE && allocation.readers != 0)) return MGMEM_BUSY;
        if (allocation.readers == max_u64) return MGMEM_OVERFLOW;
        u64 id = 0;
        if (!take_id(*domain, id)) return MGMEM_OVERFLOW;
        domain->leases.insert_fresh(id, Lease{handle.id, access == MGMEM_WRITE});
        if (access == MGMEM_WRITE) allocation.writer = true;
        else ++allocation.readers;
        out->lease = {domain->id, id, runtime_origin()};
        out->data = static_cast<unsigned char *>(allocation.backing->address) + allocation.offset + offset;
        out->length = length;
        return MGMEM_OK;
    });
    if (status != MGMEM_OK) *out = {};
    return status;
}

mgmem_status mgmem_borrow_release_v1(mgmem_domain *domain, mgmem_handle_v1 handle) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (!valid_handle(*domain, handle)) return MGMEM_STALE_HANDLE;
        const auto record = domain->leases.find(handle.id);
        if (!record) return MGMEM_STALE_HANDLE;
        const auto found = domain->allocations.find(record->value.allocation);
        if (!found) return MGMEM_PROVIDER_ERROR;
        auto &allocation = found->value;
        if (record->value.writer) allocation.writer = false;
        else --allocation.readers;
        domain->leases.erase_found(record);
        if (!allocation.owner && allocation.readers == 0 && !allocation.writer) {
            Backing *backing = allocation.backing;
            domain->retiring_bytes -= allocation.bytes;
            domain->allocations.erase_found(found);
            return domain->mode == MGMEM_SYSTEM || backing->external
                ? reclaim_standalone(*domain, backing, lock) : MGMEM_OK;
        }
        return MGMEM_OK;
    });
}

mgmem_status mgmem_arena_reset_v1(mgmem_domain *domain) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (domain->mode != MGMEM_ARENA) return MGMEM_UNSUPPORTED;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        if (!quiet(*domain)) return MGMEM_BUSY;
        if (domain->generation == max_u64) return MGMEM_OVERFLOW;
        invalidate_arena_search(*domain);
        domain->arena_first_open = domain->backing.begin();
        ++domain->generation;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_domain_trim_v1(mgmem_domain *domain) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (domain->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (!quiet(*domain)) return MGMEM_BUSY;
        return reclaim_all(*domain, lock, false);
    });
}

mgmem_status mgmem_domain_begin_close_v1(mgmem_domain *domain) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        if (domain->state == MGMEM_OPEN) domain->state = MGMEM_CLOSING;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_domain_drain_v1(mgmem_domain *domain, u64 timeout_ms) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    std::chrono::steady_clock::time_point deadline{};
    if (timeout_ms != 0 && !compute_drain_deadline(timeout_ms, deadline)) return MGMEM_OVERFLOW;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (domain->state == MGMEM_OPEN) return MGMEM_INVALID_ARGUMENT;
        if (domain->state == MGMEM_CLOSED) return MGMEM_OK;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        if (timeout_ms == 0) return MGMEM_TIMEOUT;
        if (domain->drain_waiters == (std::numeric_limits<uint32_t>::max)()) return MGMEM_OVERFLOW;
        // Declared after lock so --drain_waiters always executes while holding domain->mutex.
        struct DrainWaiterGuard {
            uint32_t &waiters;
            explicit DrainWaiterGuard(uint32_t &w) noexcept : waiters(w) { ++waiters; }
            ~DrainWaiterGuard() noexcept { --waiters; }
            DrainWaiterGuard(const DrainWaiterGuard &) = delete;
            DrainWaiterGuard &operator=(const DrainWaiterGuard &) = delete;
        } waiter(domain->drain_waiters);
        if (!domain->changed.wait_until(lock, deadline, [&] {
                return domain->state == MGMEM_CLOSED || domain->provider_poisoned;
            })) return MGMEM_TIMEOUT;
        if (domain->provider_poisoned) return MGMEM_PROVIDER_ERROR;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_domain_collect_v1(mgmem_domain *domain) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::unique_lock<std::mutex> lock(domain->mutex);
        if (domain->state == MGMEM_OPEN) return MGMEM_INVALID_ARGUMENT;
        if (domain->state == MGMEM_CLOSED) return MGMEM_OK;
        if (!quiet(*domain)) return MGMEM_BUSY;
        return reclaim_all(*domain, lock, true);
    });
}

mgmem_status mgmem_domain_destroy_v1(mgmem_domain *domain) {
    if (!domain) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        bool has_provider = false;
        mgmem_provider_v1 provider{};
        {
            std::lock_guard<std::mutex> lock(domain->mutex);
            if (domain->state != MGMEM_CLOSED || !quiet(*domain) ||
                domain->backing_bytes != 0 || domain->provider_poisoned ||
                domain->drain_waiters != 0)
                return MGMEM_BUSY;
            domain->maintenance = true;
            has_provider = domain->custom_provider;
            if (has_provider) {
                provider = domain->provider;
                domain->custom_provider = false;
            }
        }
        // Caller serializes destruction with all other APIs; callbacks stay outside
        // the lock and the provider context survives every backing release.
        if (has_provider) {
            try {
                provider.release(provider.context);
            } catch (...) {
                delete domain;
                return MGMEM_PROVIDER_ERROR;
            }
        }
        delete domain;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_domain_snapshot_v1(mgmem_domain *domain, mgmem_snapshot_v1 *out,
                                      uint32_t out_size) {
    static_assert(sizeof(mgmem_snapshot_v1) == 4 * sizeof(uint32_t) + 15 * sizeof(uint64_t),
                  "mgmem_snapshot_v1 must have no uninitialized padding");
    if (!domain || !out || out_size < sizeof(*out)) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        out->struct_size = sizeof(*out);
        out->abi_major = MGMEM_ABI_MAJOR;
        out->abi_minor = MGMEM_ABI_MINOR;
        out->state = domain->state;
        out->domain_id = domain->id;
        out->generation = domain->generation;
        out->budget_bytes = domain->budget;
        out->backing_bytes = domain->backing_bytes;
        out->reserved_bytes = domain->reserved_bytes;
        out->peak_backing_bytes = domain->peak_bytes;
        out->live_bytes = domain->live_bytes;
        out->retiring_bytes = domain->retiring_bytes;
        out->retained_bytes = domain->backing_bytes - domain->live_bytes - domain->retiring_bytes;
        out->allocation_count = domain->allocation_count;
        out->provider_allocation_count = domain->provider_allocation_count;
        out->cumulative_requested_bytes = domain->cumulative_requested;
        out->active_allocations = domain->allocations.size();
        out->active_leases = domain->leases.size();
        out->page_size = domain->page;
        return MGMEM_OK;
    });
}

mgmem_status mgmem_domain_import_snapshot_v1(mgmem_domain *domain, mgmem_import_snapshot_v1 *out,
                                             uint32_t out_size) {
    static_assert(sizeof(mgmem_import_snapshot_v1) == 4 * sizeof(uint32_t) + 4 * sizeof(uint64_t),
                  "mgmem_import_snapshot_v1 must have no uninitialized padding");
    if (!domain || !out || out_size < sizeof(*out)) return MGMEM_INVALID_ARGUMENT;
    return guarded([&]() -> mgmem_status {
        std::lock_guard<std::mutex> lock(domain->mutex);
        out->struct_size = sizeof(*out);
        out->abi_major = MGMEM_ABI_MAJOR;
        out->abi_minor = MGMEM_ABI_MINOR;
        out->poisoned = domain->provider_poisoned ? 1u : 0u;
        out->external_backing_bytes = domain->external_bytes;
        out->external_backing_count = domain->external_count;
        out->pending_import_bytes = domain->pending_import_bytes;
        out->import_count = domain->import_count;
        return MGMEM_OK;
    });
}
} // extern "C"
