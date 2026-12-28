// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_ANDROID_JNI_HANDLE_MAP_HPP
#define MGMEM_ANDROID_JNI_HANDLE_MAP_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace mgmem_jni_detail {

enum class InsertStatus : uint8_t {
    Ok = 0,
    AtCapacity = 1,
    IdOverflow = 2,
    DuplicateKey = 3,
    OutOfMemory = 4,
    InvalidValue = 5
};

// Sharded open-addressing handle registry for Android JNI adapters.
// Design invariants:
// 1. Global atomic capacity cap (CAS) checked strictly before ID overflow.
// 2. Global monotonic 64-bit ID counter (CAS), never reused or wrapped.
// 3. Single-multiply Fibonacci bit-split hash: high k bits route shard,
//    next log2(capacity) bits index slot (zero shard/slot bit correlation).
// 4. Backward-shift deletion; load factor <= 3/4 guarantees empty sentinel.
// 5. Leaf lock discipline: removed Values and retired Slot arrays are
//    destroyed strictly after releasing the shard mutex.
// 6. Locking public methods are intentionally NOT noexcept so mutex lock
//    errors propagate to JNI catch/quarantine boundaries rather than calling
//    std::terminate(); RAII CountGuard rolls back count_ on any exit path.
// 7. Idle zero-heap + single-element inline slot per shard (0->1->0 performs
//    zero heap allocations; draining to 0 frees the slot array outside lock).
// 8. Explicit unsigned char cache_pad_[64]{} avoids alignas(64) (MSVC C4324).
// 9. Internal allocation uses new (std::nothrow), compiling cleanly under
//    -fno-exceptions -fno-rtti as well as standard C++17 builds.
template<class Value, size_t Shards>
class ShardedHandleMap {
    static_assert(Shards >= 1 && Shards <= 1024 && (Shards & (Shards - 1)) == 0,
                  "Shards must be a power of two in [1, 1024]");
    static_assert(std::is_nothrow_default_constructible<Value>::value,
                  "Value must be nothrow default-constructible");
    static_assert(std::is_nothrow_move_constructible<Value>::value &&
                  std::is_nothrow_move_assignable<Value>::value,
                  "Value must be nothrow movable");
    static_assert(std::is_constructible<bool, const Value &>::value,
                  "Value must be contextually convertible to bool to reject null entries");

public:
    using u64 = uint64_t;
    static constexpr size_t shard_count = Shards;

private:
    static constexpr u64 fib_multiplier = 0x9E3779B97F4A7C15ull;
    static constexpr size_t max_retained_capacity_hint = 64;

    static constexpr unsigned log2_pow2(size_t n) noexcept {
        unsigned bits = 0;
        while ((n >> bits) > 1u) ++bits;
        return bits;
    }

    static constexpr unsigned shard_bits = log2_pow2(Shards);

    static size_t shard_index(u64 id) noexcept {
        if constexpr (Shards == 1) {
            (void)id;
            return 0;
        } else {
            return static_cast<size_t>((id * fib_multiplier) >> (64u - shard_bits));
        }
    }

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

    static size_t slot_index(u64 id, unsigned shift) noexcept {
        const u64 hashed = (id * fib_multiplier) << shard_bits;
        return static_cast<size_t>(hashed >> shift);
    }

    struct CountGuard {
        std::atomic<size_t> &counter;
        bool active = true;
        ~CountGuard() noexcept {
            if (active) counter.fetch_sub(1, std::memory_order_release);
        }
        void commit() noexcept { active = false; }
    };

    struct Slot {
        u64 id = 0;
        Value value{};
    };

    struct Shard {
        mutable std::mutex mutex;
        Slot single_{};
        std::unique_ptr<Slot[]> slots_;
        size_t capacity_ = 0;
        size_t size_ = 0;
        unsigned shift_ = 64u;
        // Explicit padding separates adjacent shard mutexes onto distinct
        // cache lines without alignas(64) (avoids MSVC /W4 C4324).
        unsigned char cache_pad_[64]{};

        static void place_fresh(Slot *slots, size_t mask, unsigned shift,
                                u64 id, Value &&val) noexcept {
            size_t pos = slot_index(id, shift);
            while (slots[pos].id != 0) pos = (pos + 1) & mask;
            slots[pos].id = id;
            slots[pos].value = std::move(val);
        }

        template<class U>
        static void place_fresh_fwd(Slot *slots, size_t mask, unsigned shift,
                                    u64 id, U &&val) noexcept {
            size_t pos = slot_index(id, shift);
            while (slots[pos].id != 0) pos = (pos + 1) & mask;
            slots[pos].id = id;
            slots[pos].value = std::forward<U>(val);
        }

        bool grow_locked(std::unique_ptr<Slot[]> &retired_slots) noexcept {
            constexpr size_t maximum = (std::numeric_limits<size_t>::max)() / sizeof(Slot);
            if (slots_ && capacity_ > maximum / 2) return false;
            size_t next = slots_
                ? (capacity_ * 2)
                : (capacity_ >= 4 ? capacity_ : size_t{4});
            if (next > maximum) return false;
            std::unique_ptr<Slot[]> fresh(new (std::nothrow) Slot[next]);
            if (!fresh && !slots_ && next > size_t{4}) {
                // Fall back from cached capacity hint to minimal table under memory pressure.
                next = size_t{4};
                fresh.reset(new (std::nothrow) Slot[next]);
            }
            if (!fresh) return false;
            const size_t next_mask = next - 1;
            const unsigned next_shift = compute_shift(next);
            if (!slots_) {
                if (single_.id != 0) {
                    place_fresh(fresh.get(), next_mask, next_shift,
                                single_.id, std::move(single_.value));
                    single_.id = 0;
                }
            } else {
                for (size_t i = 0; i < capacity_; ++i) {
                    if (slots_[i].id != 0) {
                        place_fresh(fresh.get(), next_mask, next_shift,
                                    slots_[i].id, std::move(slots_[i].value));
                        slots_[i].id = 0;
                    }
                }
            }
            retired_slots = std::move(slots_);
            slots_ = std::move(fresh);
            capacity_ = next;
            shift_ = next_shift;
            return true;
        }

        template<class U>
        bool insert_fresh_locked(u64 id, U &&val,
                                 std::unique_ptr<Slot[]> &retired_slots) noexcept {
            if (!slots_ && size_ == 0) {
                single_.id = id;
                single_.value = std::forward<U>(val);
                size_ = 1;
                return true;
            }
            if (!slots_ || size_ >= capacity_ - capacity_ / 4) {
                if (!grow_locked(retired_slots)) return false;
            }
            place_fresh_fwd(slots_.get(), capacity_ - 1, shift_, id, std::forward<U>(val));
            ++size_;
            return true;
        }

        Slot *find_slot(u64 id) noexcept {
            if (!slots_) return (single_.id == id && id != 0) ? &single_ : nullptr;
            const size_t mask = capacity_ - 1;
            size_t pos = slot_index(id, shift_);
            while (const u64 slot_id = slots_[pos].id) {
                if (slot_id == id) return &slots_[pos];
                pos = (pos + 1) & mask;
            }
            return nullptr;
        }

        const Slot *find_slot(u64 id) const noexcept {
            if (!slots_) return (single_.id == id && id != 0) ? &single_ : nullptr;
            const size_t mask = capacity_ - 1;
            size_t pos = slot_index(id, shift_);
            while (const u64 slot_id = slots_[pos].id) {
                if (slot_id == id) return &slots_[pos];
                pos = (pos + 1) & mask;
            }
            return nullptr;
        }

        // Caller has already moved slot->value out before calling erase_slot_locked.
        void erase_slot_locked(Slot *slot,
                               std::unique_ptr<Slot[]> &retired_slots) noexcept {
            if (!slots_) {
                single_.id = 0;
                size_ = 0;
                return;
            }
            const size_t mask = capacity_ - 1;
            const unsigned shift = shift_;
            size_t hole = static_cast<size_t>(slot - slots_.get());
            slots_[hole].id = 0;
            if (--size_ == 0) {
                retired_slots = std::move(slots_);
                capacity_ = capacity_ > max_retained_capacity_hint
                    ? max_retained_capacity_hint
                    : capacity_;
                shift_ = 64u;
                single_.id = 0;
                return;
            }
            for (size_t current = (hole + 1) & mask; slots_[current].id != 0;
                 current = (current + 1) & mask) {
                const size_t home = slot_index(slots_[current].id, shift);
                if (((hole - home) & mask) < ((current - home) & mask)) {
                    slots_[hole].id = slots_[current].id;
                    slots_[hole].value = std::move(slots_[current].value);
                    slots_[current].id = 0;
                    hole = current;
                }
            }
        }
    };

    static_assert(sizeof(Shard) >= 64, "Shard must span at least one cache line");

    bool try_reserve_capacity() noexcept {
        size_t current = count_.load(std::memory_order_relaxed);
        while (current < max_capacity_) {
            if (count_.compare_exchange_weak(current, current + 1,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    bool take_id(u64 &out_id) noexcept {
        u64 candidate = next_id_.load(std::memory_order_relaxed);
        while (candidate != 0 && candidate <= max_id_) {
            const u64 next = candidate == (std::numeric_limits<u64>::max)() ? 0 : candidate + 1;
            if (next_id_.compare_exchange_weak(candidate, next,
                    std::memory_order_relaxed, std::memory_order_relaxed)) {
                out_id = candidate;
                return true;
            }
        }
        return false;
    }

    const size_t max_capacity_;
    const u64 max_id_;
    unsigned char meta_pad_[64]{};
    std::atomic<size_t> count_{0};
    unsigned char count_pad_[64]{};
    std::atomic<u64> next_id_{1};
    unsigned char id_pad_[64]{};
    std::array<Shard, Shards> shards_{};

public:
    explicit ShardedHandleMap(
        size_t capacity_limit,
        u64 id_limit = static_cast<u64>((std::numeric_limits<int64_t>::max)()),
        u64 start_id = 1) noexcept
        : max_capacity_(capacity_limit), max_id_(id_limit), next_id_(start_id) {}

    ShardedHandleMap(const ShardedHandleMap &) = delete;
    ShardedHandleMap &operator=(const ShardedHandleMap &) = delete;

    size_t count() const noexcept {
        return count_.load(std::memory_order_acquire);
    }

    size_t max_capacity() const noexcept { return max_capacity_; }

    // Allocates the next monotonic ID and inserts a non-null value.
    // Preserves exact error priority: AtCapacity before IdOverflow before OutOfMemory.
    // Intentionally not noexcept so std::mutex::lock() errors reach caller catch blocks.
    template<class U>
    InsertStatus insert_next(U &&value, u64 &out_id) {
        out_id = 0;
        if (!static_cast<bool>(value)) return InsertStatus::InvalidValue;
        if (!try_reserve_capacity()) return InsertStatus::AtCapacity;
        CountGuard count_guard{count_};
        u64 id = 0;
        if (!take_id(id)) return InsertStatus::IdOverflow;
        std::unique_ptr<Slot[]> retired_slots;
        bool inserted = false;
        {
            auto &shard = shards_[shard_index(id)];
            std::lock_guard<std::mutex> lock(shard.mutex);
            inserted = shard.insert_fresh_locked(id, std::forward<U>(value), retired_slots);
        }
        if (!inserted) return InsertStatus::OutOfMemory;
        count_guard.commit();
        out_id = id;
        return InsertStatus::Ok;
    }

    // Inserts an explicit caller-supplied nonzero ID (never mix with insert_next()
    // using IDs >= next_id_). Intentionally not noexcept.
    template<class U>
    InsertStatus insert_exact(u64 id, U &&value) {
        if (!static_cast<bool>(value)) return InsertStatus::InvalidValue;
        if (id == 0 || id > max_id_) return InsertStatus::IdOverflow;
        if (!try_reserve_capacity()) return InsertStatus::AtCapacity;
        CountGuard count_guard{count_};
        std::unique_ptr<Slot[]> retired_slots;
        InsertStatus status = InsertStatus::Ok;
        {
            auto &shard = shards_[shard_index(id)];
            std::lock_guard<std::mutex> lock(shard.mutex);
            if (shard.find_slot(id) != nullptr) {
                status = InsertStatus::DuplicateKey;
            } else if (!shard.insert_fresh_locked(id, std::forward<U>(value), retired_slots)) {
                status = InsertStatus::OutOfMemory;
            }
        }
        if (status == InsertStatus::Ok) count_guard.commit();
        return status;
    }

    Value find(u64 id) const {
        if (id == 0) return Value{};
        const auto &shard = shards_[shard_index(id)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const Slot *slot = shard.find_slot(id);
        return slot ? slot->value : Value{};
    }

    template<class Pred>
    bool erase_if(u64 id, Pred &&pred) {
        if (id == 0) return false;
        Value removed{};
        std::unique_ptr<Slot[]> retired_slots;
        bool erased = false;
        {
            auto &shard = shards_[shard_index(id)];
            std::lock_guard<std::mutex> lock(shard.mutex);
            Slot *slot = shard.find_slot(id);
            if (slot && pred(std::as_const(slot->value))) {
                removed = std::move(slot->value);
                shard.erase_slot_locked(slot, retired_slots);
                count_.fetch_sub(1, std::memory_order_release);
                erased = true;
            }
        }
        return erased;
    }

    bool erase_matching(u64 id, const Value &expected) {
        return erase_if(id, [&](const Value &current) noexcept { return current == expected; });
    }

    bool erase(u64 id) {
        return erase_if(id, [](const Value &) noexcept { return true; });
    }

    // Samples entries one shard at a time (leaf lock only, never locks two shards).
    // Passes const Value & so callbacks cannot mutate or destroy payloads under lock.
    template<class Fn>
    void for_each_locked(Fn &&fn) const {
        for (size_t s = 0; s < Shards; ++s) {
            const auto &shard = shards_[s];
            std::lock_guard<std::mutex> lock(shard.mutex);
            if (shard.size_ == 0) continue;
            if (!shard.slots_) {
                if (shard.single_.id != 0) fn(shard.single_.id, std::as_const(shard.single_.value));
            } else {
                for (size_t i = 0; i < shard.capacity_; ++i) {
                    if (shard.slots_[i].id != 0) fn(shard.slots_[i].id, std::as_const(shard.slots_[i].value));
                }
            }
        }
    }

    size_t heap_slot_bytes() const {
        size_t total = 0;
        for (size_t s = 0; s < Shards; ++s) {
            const auto &shard = shards_[s];
            std::lock_guard<std::mutex> lock(shard.mutex);
            if (shard.slots_) total += shard.capacity_ * sizeof(Slot);
        }
        return total;
    }
};

} // namespace mgmem_jni_detail

#endif // MGMEM_ANDROID_JNI_HANDLE_MAP_HPP
