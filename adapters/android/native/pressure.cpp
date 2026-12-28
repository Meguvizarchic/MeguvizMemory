// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/pressure.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <thread>
#include <vector>

namespace {
struct AttachmentRegistry {
    std::mutex mutex;
    std::set<mgmem_domain *> domains;
};
// Constructed on first controller creation so any static consumer controller
// is destroyed before this registry at process exit.
AttachmentRegistry &attachment_registry() {
    static AttachmentRegistry instance;
    return instance;
}
std::atomic<uint32_t> v2_workers{0};
#if defined(MGMEM_MANAGED_TESTING)
struct ManagedPressureTestGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool armed = false, entered = false, close_seen = false, released = false, timed_out = false;
};
ManagedPressureTestGate managed_pressure_test_gate;
void pause_managed_pressure_worker() {
    auto &gate = managed_pressure_test_gate;
    std::unique_lock<std::mutex> lock(gate.mutex);
    if (!gate.armed) return;
    gate.entered = true;
    gate.changed.notify_all();
    if (!gate.changed.wait_for(lock, std::chrono::seconds(10), [&] { return gate.released; })) gate.timed_out = true;
    gate.armed = false;
}
void observe_managed_pressure_close() {
    auto &gate = managed_pressure_test_gate;
    std::lock_guard<std::mutex> lock(gate.mutex);
    if (gate.armed && gate.entered) { gate.close_seen = true; gate.changed.notify_all(); }
}
#endif
bool compute_drain_deadline(uint64_t timeout_ms, std::chrono::steady_clock::time_point &deadline) noexcept {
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
    if (max_ms < 0 || timeout_ms > static_cast<uint64_t>(max_ms)) return false;
    deadline = now + milliseconds(timeout_ms);
    return true;
}
void saturating_increment(uint64_t &value) noexcept {
    if (value < std::numeric_limits<uint64_t>::max()) ++value;
}
bool reserve_v2_worker() noexcept {
    auto n = v2_workers.load(std::memory_order_relaxed);
    while (n < MGMEM_PRESSURE_V2_MAX_WORKERS) {
        if (v2_workers.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) return true;
    }
    return false;
}
void detach(mgmem_domain *domain) {
    auto &registry = attachment_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.domains.erase(domain);
}
// Roll back a failed create without invoking an owner callback under the
// attachment lock. If detachment itself fails, keep the owner pin rather than
// leave a registry entry pointing at a potentially destroyed domain.
mgmem_status rollback_create(mgmem_domain *domain, const mgmem_domain_lifetime_v1 *lifetime,
    bool attached, bool retained, mgmem_status result) noexcept {
    try {
        if (attached) detach(domain);
        if (retained) lifetime->release(lifetime->context);
        return result;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
}
struct mgmem_pressure_controller {
    std::mutex mutex;
    std::condition_variable changed;
    const uint32_t mode;
    uint32_t state = MGMEM_OPEN;
    uint32_t level = MGMEM_PRESSURE_NORMAL;
    mgmem_status last = MGMEM_OK;
    mgmem_status close_status = MGMEM_OK;
    std::atomic<uint32_t> state_hint{MGMEM_OPEN};
    bool pending = false, accessible = true, destroying = false, worker_joined = false;
    mgmem_domain *domain = nullptr;
    uint64_t sequence = 0, applied_sequence = 0;
    uint64_t manual = 0, effective = 0, domain_id = 0;
    uint64_t attempts = 0, successes = 0, deferred = 0;
    uint64_t applied_events = 0, failed_events = 0, cancelled_events = 0, trim_failures = 0, results_evicted = 0;
    struct Event { uint64_t ticket = 0; uint32_t level = 0; };
    std::vector<Event> queue;
    std::vector<mgmem_pressure_event_result_v2> results;
    size_t head = 0, count = 0, result_next = 0, result_count = 0;
    // v1 and v2 options are strictly mutually exclusive for a controller's lifetime.
    union {
        mgmem_pressure_options_v1 options;
        mgmem_pressure_options_v2 options2;
    };
    // Lock order for v2: budget_apply_mutex -> mutex (queue lock), and
    // budget_apply_mutex -> core domain mutex. submit_v2 only tries mutex.
    std::mutex budget_apply_mutex;
    std::atomic<uint64_t> busy_events{0}, critical_busy_events{0};
    std::atomic<bool> saturated{false};
    mgmem_domain_lifetime_v1 lifetime{};
    std::thread worker;
    mgmem_snapshot_v1 cached{};
    explicit mgmem_pressure_controller(uint32_t mode_value) noexcept : mode(mode_value) {
        if (mode_value == 2) options2 = {};
        else options = {};
    }
};
namespace {
void increment(uint64_t &value, mgmem_pressure_controller *control) noexcept {
    if (value == std::numeric_limits<uint64_t>::max()) control->saturated.store(true, std::memory_order_release);
    else ++value;
}
void increment_atomic(std::atomic<uint64_t> &counter, mgmem_pressure_controller *control) noexcept {
    auto n = counter.load(std::memory_order_relaxed);
    for (unsigned i = 0; i < 8; ++i) {
        if (n == std::numeric_limits<uint64_t>::max()) {
            control->saturated.store(true, std::memory_order_release);
            return;
        }
        if (counter.compare_exchange_weak(n, n + 1, std::memory_order_release, std::memory_order_relaxed)) return;
    }
    // Do not spin indefinitely on the submit path. Counters are explicitly
    // marked inexact if extreme contention prevents this bounded update.
    control->saturated.store(true, std::memory_order_release);
}
uint64_t effective_budget(const mgmem_pressure_controller *control, uint64_t manual, uint32_t level) noexcept {
    return level == MGMEM_PRESSURE_NORMAL ? manual : std::min(manual,
        level == MGMEM_PRESSURE_MODERATE ? control->options2.moderate_budget_bytes : control->options2.critical_budget_bytes);
}
void record_event(mgmem_pressure_controller *control, uint64_t ticket, uint32_t state,
    mgmem_status status, uint64_t apply_sequence) noexcept {
    const size_t cap = control->results.size();
    auto &result = control->results[control->result_next];
    if (result.ticket) increment(control->results_evicted, control);
    else ++control->result_count;
    result = {sizeof(result), 2, state, status, ticket, apply_sequence};
    if (++control->result_next == cap) control->result_next = 0;
}
void legacy_worker(mgmem_pressure_controller *control) noexcept {
    std::unique_lock<std::mutex> lock(control->mutex);
    while (control->state == MGMEM_OPEN) {
        control->changed.wait(lock, [&] {return control->pending || control->state != MGMEM_OPEN;});
        if (control->state != MGMEM_OPEN) break;
        const uint64_t observed = control->sequence;
        saturating_increment(control->attempts);
        lock.unlock();
        const auto status = mgmem_domain_trim_v1(control->domain);
        lock.lock();
        control->last = status;
        if (status == MGMEM_OK) saturating_increment(control->successes);
        if (status == MGMEM_BUSY) saturating_increment(control->deferred);
        if (status != MGMEM_BUSY && observed == control->sequence) control->pending = false;
        if (status == MGMEM_BUSY) {
            control->changed.wait_for(lock, std::chrono::milliseconds(control->options.deferred_poll_ms),
                [&] {return control->state != MGMEM_OPEN || observed != control->sequence;});
        }
    }
    // Stop dereferencing domain after this point; preserve an explicit cached
    // observation. Owner release happens only after join in destroy, never on
    // this worker where an owning wrapper could accidentally join itself.
    const auto snapshot_status = mgmem_domain_snapshot_v1(control->domain, &control->cached, sizeof(control->cached));
    if (snapshot_status != MGMEM_OK) control->last = snapshot_status;
    control->accessible = false;
    control->pending = false;
    control->state = MGMEM_CLOSED;
    control->state_hint.store(MGMEM_CLOSED, std::memory_order_release);
    control->changed.notify_all();
}
void v2_worker(mgmem_pressure_controller *control) noexcept {
    std::unique_lock<std::mutex> lock(control->mutex);
    while (control->state == MGMEM_OPEN) {
        control->changed.wait(lock, [&] { return control->count || control->pending || control->state != MGMEM_OPEN; });
        if (control->state != MGMEM_OPEN) break;
        if (control->count) {
#if defined(MGMEM_MANAGED_TESTING)
            lock.unlock();
            pause_managed_pressure_worker();
            lock.lock();
            if (control->state != MGMEM_OPEN) break;
            if (!control->count) continue;
#endif
            // Release queue lock before taking budget_apply_mutex (strict lock
            // order: budget_apply_mutex -> mutex). Peek queue[head] without
            // popping so event_result_v2_get reports QUEUED while set_budget
            // runs, then atomically pop and record_event once it completes.
            lock.unlock();
            {
                std::lock_guard<std::mutex> apply_lock(control->budget_apply_mutex);
                mgmem_pressure_controller::Event event{};
                uint64_t target = 0;
                bool overflow = false;
                bool have_event = false;
                {
                    std::lock_guard<std::mutex> q_lock(control->mutex);
                    if (control->state == MGMEM_OPEN && control->count) {
                        event = control->queue[control->head];
                        target = effective_budget(control, control->manual, event.level);
                        overflow = control->applied_sequence == std::numeric_limits<uint64_t>::max();
                        have_event = true;
                    }
                }
                if (have_event) {
                    const mgmem_status status = overflow
                        ? MGMEM_OVERFLOW
                        : mgmem_domain_set_budget_v1(control->domain, target);
                    std::lock_guard<std::mutex> q_lock(control->mutex);
                    if (++control->head == control->queue.size()) control->head = 0;
                    --control->count;
                    if (status == MGMEM_OK) {
                        ++control->applied_sequence;
                        control->level = event.level;
                        control->effective = target;
                        if (event.level != MGMEM_PRESSURE_NORMAL) control->pending = true;
                        increment(control->applied_events, control);
                        record_event(control, event.ticket, MGMEM_PRESSURE_EVENT_APPLIED, status, control->applied_sequence);
                    } else {
                        increment(control->failed_events, control);
                        record_event(control, event.ticket, MGMEM_PRESSURE_EVENT_FAILED, status, 0);
                    }
                }
            }
            lock.lock();
            continue;
        }
        const auto observed = control->applied_sequence;
        increment(control->attempts, control);
        lock.unlock();
        const auto status = mgmem_domain_trim_v1(control->domain);
        lock.lock();
        control->last = status;
        if (status == MGMEM_OK) increment(control->successes, control);
        else if (status == MGMEM_BUSY) increment(control->deferred, control);
        else increment(control->trim_failures, control);
        if (status != MGMEM_BUSY && observed == control->applied_sequence) control->pending = false;
        if (status == MGMEM_BUSY && observed == control->applied_sequence && !control->count) {
            control->changed.wait_for(lock, std::chrono::milliseconds(control->options2.deferred_poll_ms), [&] {
                return control->state != MGMEM_OPEN || control->count || observed != control->applied_sequence;
            });
        }
    }
    // Acquire budget_apply_mutex so any in-flight set_manual_budget_v2 finishes
    // before the final domain snapshot and before CLOSED permits destroy_v2.
    lock.unlock();
    {
        std::lock_guard<std::mutex> apply_lock(control->budget_apply_mutex);
        uint64_t expected_effective = 0;
        {
            std::lock_guard<std::mutex> q_lock(control->mutex);
            while (control->count) {
                const auto event = control->queue[control->head];
                if (++control->head == control->queue.size()) control->head = 0;
                --control->count;
                increment(control->cancelled_events, control);
                record_event(control, event.ticket, MGMEM_PRESSURE_EVENT_CANCELLED, MGMEM_IS_CLOSED, 0);
            }
            expected_effective = control->effective;
        }
        mgmem_snapshot_v1 snap{};
        auto close_status = mgmem_domain_snapshot_v1(control->domain, &snap, sizeof(snap));
        if (close_status == MGMEM_OK &&
            (snap.struct_size < sizeof(snap) || snap.abi_major != MGMEM_ABI_MAJOR ||
             snap.state != MGMEM_OPEN || snap.domain_id != control->domain_id ||
             snap.budget_bytes != expected_effective))
            close_status = MGMEM_PROVIDER_ERROR;
        std::lock_guard<std::mutex> q_lock(control->mutex);
        control->cached = snap;
        control->close_status = close_status;
        control->accessible = false;
        control->pending = false;
        control->state = MGMEM_CLOSED;
        control->state_hint.store(MGMEM_CLOSED, std::memory_order_release);
        control->changed.notify_all();
    }
}
void worker(mgmem_pressure_controller *control) noexcept {
    if (control->mode == 2) v2_worker(control);
    else legacy_worker(control);
}
}
extern "C" {
mgmem_status mgmem_pressure_create_v1(mgmem_domain *domain, const mgmem_domain_lifetime_v1 *lifetime,
    const mgmem_pressure_options_v1 *options, mgmem_pressure_controller **out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = nullptr;
    if (!domain || !lifetime || !options || lifetime->struct_size < sizeof(*lifetime) ||
        options->struct_size < sizeof(*options)) return MGMEM_INVALID_ARGUMENT;
    const auto saved_lifetime = *lifetime;
    const auto saved_options = *options;
    if (saved_lifetime.version != 1 || saved_options.version != 1 || saved_options.required_flags)
        return MGMEM_UNSUPPORTED;
    if (!saved_lifetime.retain || !saved_lifetime.release || saved_options.normal_budget_bytes == 0 ||
        saved_options.critical_budget_bytes > saved_options.moderate_budget_bytes ||
        saved_options.moderate_budget_bytes > saved_options.normal_budget_bytes ||
        saved_options.deferred_poll_ms == 0 || saved_options.deferred_poll_ms > 60000) return MGMEM_INVALID_ARGUMENT;
    bool retained = false, attached = false, retain_entered = false;
    try {
        auto &registry = attachment_registry();
        auto result = std::make_unique<mgmem_pressure_controller>(1);
        result->domain = domain; result->lifetime = saved_lifetime; result->options = saved_options;
        retain_entered = true;
        saved_lifetime.retain(saved_lifetime.context); retained = true;
        {
            std::lock_guard<std::mutex> lock(registry.mutex);
            attached = registry.domains.emplace(domain).second;
        }
        if (!attached) return rollback_create(domain, &saved_lifetime, false, retained, MGMEM_BUSY);
        const auto status = mgmem_domain_snapshot_v1(domain, &result->cached, sizeof(result->cached));
        if (status != MGMEM_OK || result->cached.state != MGMEM_OPEN ||
            result->cached.budget_bytes != saved_options.normal_budget_bytes) {
            const auto failure = status != MGMEM_OK ? status :
                result->cached.state != MGMEM_OPEN ? MGMEM_IS_CLOSED : MGMEM_INVALID_ARGUMENT;
            return rollback_create(domain, &saved_lifetime, attached, retained, failure);
        }
        result->worker = std::thread(worker, result.get());
        *out = result.release();
        return MGMEM_OK;
    } catch (const std::bad_alloc &) {
        return rollback_create(domain, &saved_lifetime, attached, retained,
            retain_entered && !retained ? MGMEM_PROVIDER_ERROR : MGMEM_OUT_OF_MEMORY);
    } catch (...) {
        return rollback_create(domain, &saved_lifetime, attached, retained, MGMEM_PROVIDER_ERROR);
    }
}
mgmem_status mgmem_pressure_notify_v1(mgmem_pressure_controller *control, uint32_t pressure) {
    if (!control || pressure > MGMEM_PRESSURE_CRITICAL) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 1) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> lock(control->mutex);
        if (control->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (control->sequence == std::numeric_limits<uint64_t>::max()) return MGMEM_OVERFLOW;
        const uint64_t budgets[] = {control->options.normal_budget_bytes,control->options.moderate_budget_bytes,
                                   control->options.critical_budget_bytes};
        const auto status = mgmem_domain_set_budget_v1(control->domain, budgets[pressure]);
        if (status != MGMEM_OK) {control->last = status;return status;}
        control->level = pressure;
        ++control->sequence;
        if (pressure != MGMEM_PRESSURE_NORMAL) control->pending = true;
        control->changed.notify_one();
        return MGMEM_OK;
    } catch (...) {return MGMEM_PROVIDER_ERROR;}
}
mgmem_status mgmem_pressure_snapshot_v1_get(mgmem_pressure_controller *control,
    mgmem_pressure_snapshot_v1 *out, uint32_t out_size) {
    if (!control || !out || out_size < sizeof(*out)) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 1) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> lock(control->mutex);
        mgmem_pressure_snapshot_v1 value{};
        value.struct_size = sizeof(value); value.version = 1; value.state = control->state;
        value.last_pressure = control->level; value.last_status = control->last;
        value.trim_pending = control->pending ? 1u : 0u;
        value.events_accepted = control->sequence; value.trim_attempts = control->attempts;
        value.trim_successes = control->successes; value.deferred_busy = control->deferred;
        value.domain_observation = control->accessible ? MGMEM_PRESSURE_OBSERVATION_LIVE : MGMEM_PRESSURE_OBSERVATION_LAST_BEFORE_RELEASE;
        if (control->accessible) {
            const auto status = mgmem_domain_snapshot_v1(control->domain, &value.domain, sizeof(value.domain));
            if (status != MGMEM_OK) return status;
        } else value.domain = control->cached;
        if (value.domain.backing_bytes > std::numeric_limits<uint64_t>::max()-value.domain.reserved_bytes) return MGMEM_OVERFLOW;
        const uint64_t charged = value.domain.backing_bytes+value.domain.reserved_bytes;
        value.over_budget_bytes = charged > value.domain.budget_bytes ? charged-value.domain.budget_bytes : 0;
        *out = value;
        return MGMEM_OK;
    } catch (...) {return MGMEM_PROVIDER_ERROR;}
}
mgmem_status mgmem_pressure_begin_close_v1(mgmem_pressure_controller *control) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 1) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> lock(control->mutex);
        if (control->state == MGMEM_OPEN) {
            control->state = MGMEM_CLOSING;
            control->state_hint.store(MGMEM_CLOSING, std::memory_order_release);
        }
        control->changed.notify_all();
        return MGMEM_OK;
    } catch (...) {return MGMEM_PROVIDER_ERROR;}
}
mgmem_status mgmem_pressure_drain_v1(mgmem_pressure_controller *control, uint64_t timeout_ms) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 1) return MGMEM_UNSUPPORTED;
    std::chrono::steady_clock::time_point deadline{};
    if (timeout_ms != 0 && !compute_drain_deadline(timeout_ms, deadline)) return MGMEM_OVERFLOW;
    try {
        std::unique_lock<std::mutex> lock(control->mutex);
        if (control->state == MGMEM_OPEN) return MGMEM_INVALID_ARGUMENT;
        if (control->state != MGMEM_CLOSED && (timeout_ms == 0 || !control->changed.wait_until(lock, deadline,
            [&] {return control->state == MGMEM_CLOSED;}))) return MGMEM_TIMEOUT;
        return control->last == MGMEM_PROVIDER_ERROR ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
    } catch (...) {return MGMEM_PROVIDER_ERROR;}
}
mgmem_status mgmem_pressure_destroy_v1(mgmem_pressure_controller *control) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 1) return MGMEM_UNSUPPORTED;
    try {
        {
            std::lock_guard<std::mutex> lock(control->mutex);
            if (control->state != MGMEM_CLOSED || control->destroying) return MGMEM_BUSY;
            control->destroying = true;
        }
        if (control->worker.joinable()) control->worker.join();
        const auto lifetime = control->lifetime;
        detach(control->domain);
        delete control;
        try { lifetime.release(lifetime.context); } catch (...) {return MGMEM_PROVIDER_ERROR;}
        return MGMEM_OK;
    } catch (...) {return MGMEM_PROVIDER_ERROR;}
}
mgmem_status mgmem_pressure_create_v2(mgmem_domain *domain, const mgmem_domain_lifetime_v1 *lifetime,
    const mgmem_pressure_options_v2 *options, mgmem_pressure_controller **out) {
    if (!out) return MGMEM_INVALID_ARGUMENT;
    *out = nullptr;
    if (!domain || !lifetime || !options || lifetime->struct_size < sizeof(*lifetime) ||
        options->struct_size < sizeof(*options)) return MGMEM_INVALID_ARGUMENT;
    const auto saved_lifetime = *lifetime;
    const auto saved_options = *options;
    if (saved_lifetime.version != 1 || saved_options.version != 2 || saved_options.required_flags)
        return MGMEM_UNSUPPORTED;
    if (!saved_lifetime.retain || !saved_lifetime.release ||
        saved_options.critical_budget_bytes > saved_options.moderate_budget_bytes ||
        saved_options.deferred_poll_ms == 0 || saved_options.deferred_poll_ms > 60000 ||
        saved_options.queue_capacity == 0 || saved_options.queue_capacity > MGMEM_PRESSURE_V2_MAX_QUEUE ||
        saved_options.result_capacity == 0 || saved_options.result_capacity > MGMEM_PRESSURE_V2_MAX_RESULTS)
        return MGMEM_INVALID_ARGUMENT;
    if (!reserve_v2_worker()) return MGMEM_BUSY;
    bool retained = false, attached = false, retain_entered = false;
    try {
        auto &registry = attachment_registry();
        auto result = std::make_unique<mgmem_pressure_controller>(2);
        result->domain = domain; result->lifetime = saved_lifetime; result->options2 = saved_options;
        result->queue.resize(saved_options.queue_capacity);
        result->results.resize(saved_options.result_capacity);
        retain_entered = true;
        saved_lifetime.retain(saved_lifetime.context); retained = true;
        {
            std::lock_guard<std::mutex> lock(registry.mutex);
            attached = registry.domains.emplace(domain).second;
        }
        if (!attached) {
            const auto failure = rollback_create(domain, &saved_lifetime, false, retained, MGMEM_BUSY);
            v2_workers.fetch_sub(1, std::memory_order_release);
            return failure;
        }
        auto status = mgmem_domain_snapshot_v1(domain, &result->cached, sizeof(result->cached));
        if (status == MGMEM_OK && (result->cached.struct_size < sizeof(result->cached) ||
            result->cached.abi_major != MGMEM_ABI_MAJOR || result->cached.domain_id == 0)) status = MGMEM_PROVIDER_ERROR;
        if (status != MGMEM_OK || result->cached.state != MGMEM_OPEN) {
            const auto failure = rollback_create(domain, &saved_lifetime, attached, retained,
                status != MGMEM_OK ? status : MGMEM_IS_CLOSED);
            v2_workers.fetch_sub(1, std::memory_order_release);
            return failure;
        }
        result->manual = result->effective = result->cached.budget_bytes;
        result->domain_id = result->cached.domain_id;
        result->worker = std::thread(worker, result.get());
        *out = result.release();
        return MGMEM_OK;
    } catch (const std::bad_alloc &) {
        const auto failure = rollback_create(domain, &saved_lifetime, attached, retained,
            retain_entered && !retained ? MGMEM_PROVIDER_ERROR : MGMEM_OUT_OF_MEMORY);
        v2_workers.fetch_sub(1, std::memory_order_release);
        return failure;
    } catch (...) {
        const auto failure = rollback_create(domain, &saved_lifetime, attached, retained, MGMEM_PROVIDER_ERROR);
        v2_workers.fetch_sub(1, std::memory_order_release);
        return failure;
    }
}
mgmem_status mgmem_pressure_submit_v2(mgmem_pressure_controller *control, uint32_t pressure, uint64_t *ticket) {
    if (!ticket) return MGMEM_INVALID_ARGUMENT;
    *ticket = 0;
    if (!control || pressure > MGMEM_PRESSURE_CRITICAL) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    if (control->state_hint.load(std::memory_order_acquire) != MGMEM_OPEN) return MGMEM_IS_CLOSED;
    try {
        std::unique_lock<std::mutex> lock(control->mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            if (control->state_hint.load(std::memory_order_acquire) != MGMEM_OPEN) return MGMEM_IS_CLOSED;
            increment_atomic(control->busy_events, control);
            if (pressure == MGMEM_PRESSURE_CRITICAL) increment_atomic(control->critical_busy_events, control);
            return MGMEM_BUSY;
        }
        if (control->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
        if (control->count == control->queue.size()) {
            increment_atomic(control->busy_events, control);
            if (pressure == MGMEM_PRESSURE_CRITICAL) increment_atomic(control->critical_busy_events, control);
            return MGMEM_BUSY;
        }
        if (control->sequence == std::numeric_limits<uint64_t>::max()) return MGMEM_OVERFLOW;
        const bool was_empty = control->count == 0;
        const auto id = ++control->sequence;
        size_t tail = control->head + control->count;
        if (tail >= control->queue.size()) tail -= control->queue.size();
        control->queue[tail] = {id, pressure};
        ++control->count;
        *ticket = id;
        lock.unlock();
        if (was_empty) control->changed.notify_one();
        return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_set_manual_budget_v2(mgmem_pressure_controller *control, uint64_t bytes,
    uint64_t *apply_sequence) {
    if (!apply_sequence) return MGMEM_INVALID_ARGUMENT;
    *apply_sequence = 0;
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> apply_lock(control->budget_apply_mutex);
        uint64_t target = 0;
        {
            std::lock_guard<std::mutex> lock(control->mutex);
            if (control->state != MGMEM_OPEN) return MGMEM_IS_CLOSED;
            if (control->applied_sequence == std::numeric_limits<uint64_t>::max()) return MGMEM_OVERFLOW;
            target = effective_budget(control, bytes, control->level);
        }
        const auto status = mgmem_domain_set_budget_v1(control->domain, target);
        if (status != MGMEM_OK) return status;
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(control->mutex);
            control->manual = bytes;
            control->effective = target;
            *apply_sequence = ++control->applied_sequence;
            if (control->level != MGMEM_PRESSURE_NORMAL) control->pending = true;
            wake = control->pending;
        }
        if (wake) control->changed.notify_one();
        return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_event_result_v2_get(mgmem_pressure_controller *control, uint64_t ticket,
    mgmem_pressure_event_result_v2 *out, uint32_t out_size) {
    if (!control || !out || out_size < sizeof(*out) || ticket == 0) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> lock(control->mutex);
        if (ticket > control->sequence) return MGMEM_INVALID_ARGUMENT;
        // Queue tickets are strictly consecutive in [queue[head].ticket .. sequence].
        if (control->count && ticket >= control->queue[control->head].ticket) {
            *out = {sizeof(*out), 2, MGMEM_PRESSURE_EVENT_QUEUED, MGMEM_OK, ticket, 0};
            return MGMEM_OK;
        }
        if (control->result_count) {
            const size_t cap = control->results.size();
            const size_t newest = control->result_next == 0 ? cap - 1 : control->result_next - 1;
            const uint64_t last_ticket = control->results[newest].ticket;
            if (ticket <= last_ticket) {
                const uint64_t delta = last_ticket - ticket;
                if (delta < control->result_count) {
                    const size_t back = static_cast<size_t>(delta);
                    const size_t idx = newest >= back ? newest - back : newest + cap - back;
                    if (control->results[idx].ticket == ticket) {
                        *out = control->results[idx];
                        return MGMEM_OK;
                    }
                }
                // Fallback O(log R) circular binary search for test-injected
                // forward sequence gaps (mgmem_pressure_test_set_sequences_v2).
                const size_t oldest = control->result_count == cap ? control->result_next : 0;
                if (ticket >= control->results[oldest].ticket) {
                    size_t lo = 0, hi = control->result_count;
                    while (lo < hi) {
                        const size_t mid = lo + (hi - lo) / 2;
                        size_t idx = oldest + mid;
                        if (idx >= cap) idx -= cap;
                        const uint64_t mid_ticket = control->results[idx].ticket;
                        if (mid_ticket == ticket) { *out = control->results[idx]; return MGMEM_OK; }
                        if (mid_ticket < ticket) lo = mid + 1;
                        else hi = mid;
                    }
                }
            }
        }
        *out = {sizeof(*out), 2, MGMEM_PRESSURE_EVENT_EXPIRED, MGMEM_OK, ticket, 0};
        return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_snapshot_v2_get(mgmem_pressure_controller *control,
    mgmem_pressure_snapshot_v2 *out, uint32_t out_size) {
    if (!control || !out || out_size < sizeof(*out)) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    try {
        mgmem_pressure_snapshot_v2 value{};
        {
            std::lock_guard<std::mutex> lock(control->mutex);
            value.struct_size = sizeof(value); value.version = 2; value.state = control->state;
            value.applied_pressure = control->level; value.trim_pending = control->pending ? 1u : 0u;
            value.last_trim_status = control->last; value.queue_depth = static_cast<uint32_t>(control->count);
            value.manual_budget_bytes = control->manual; value.effective_budget_bytes = control->effective;
            value.apply_sequence = control->applied_sequence; value.events_accepted = control->sequence;
            value.events_applied = control->applied_events; value.events_failed = control->failed_events;
            value.events_cancelled = control->cancelled_events;
            // Read critical_busy before busy with acquire so weak-memory CPUs
            // cannot observe critical_busy > busy when unsaturated.
            value.events_critical_busy = control->critical_busy_events.load(std::memory_order_acquire);
            value.events_busy = control->busy_events.load(std::memory_order_acquire);
            value.trim_attempts = control->attempts; value.trim_successes = control->successes;
            value.trim_busy = control->deferred; value.trim_failures = control->trim_failures;
            value.results_evicted = control->results_evicted;
            // Read saturated after the atomic counters with acquire so any
            // saturation/contention drop affecting them is observed consistently.
            value.counters_saturated = control->saturated.load(std::memory_order_acquire) ? 1u : 0u;
        }
        *out = value;
        return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_begin_close_v2(mgmem_pressure_controller *control) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    try {
        std::lock_guard<std::mutex> lock(control->mutex);
        if (control->state == MGMEM_OPEN) {
            control->state = MGMEM_CLOSING;
            control->state_hint.store(MGMEM_CLOSING, std::memory_order_release);
        }
#if defined(MGMEM_MANAGED_TESTING)
        observe_managed_pressure_close();
#endif
        control->changed.notify_all(); return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_drain_v2(mgmem_pressure_controller *control, uint64_t timeout_ms) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    std::chrono::steady_clock::time_point deadline{};
    if (timeout_ms != 0 && !compute_drain_deadline(timeout_ms, deadline)) return MGMEM_OVERFLOW;
    try {
        std::unique_lock<std::mutex> lock(control->mutex);
        if (control->state == MGMEM_OPEN) return MGMEM_INVALID_ARGUMENT;
        if (control->state != MGMEM_CLOSED && (timeout_ms == 0 || !control->changed.wait_until(lock, deadline,
            [&] { return control->state == MGMEM_CLOSED; }))) return MGMEM_TIMEOUT;
        return control->close_status;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
mgmem_status mgmem_pressure_destroy_v2(mgmem_pressure_controller *control) {
    if (!control) return MGMEM_INVALID_ARGUMENT;
    if (control->mode != 2) return MGMEM_UNSUPPORTED;
    try {
        mgmem_status quarantined_status = MGMEM_OK;
        bool join_quarantined = false;
        {
            std::lock_guard<std::mutex> lock(control->mutex);
            if (control->state != MGMEM_CLOSED || control->destroying) return MGMEM_BUSY;
            if (control->close_status != MGMEM_OK) {
                quarantined_status = control->close_status;
                if (!control->worker_joined) {
                    control->destroying = true;
                    join_quarantined = true;
                }
            } else {
                control->destroying = true;
            }
        }
        if (quarantined_status != MGMEM_OK) {
            // Reclaim only the exited worker's OS thread handle under guard;
            // keep the controller, attachment slot, worker slot, and owner pin
            // quarantined intact.
            if (join_quarantined) {
                try {
                    if (control->worker.joinable()) control->worker.join();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(control->mutex);
                    control->destroying = false;
                    return MGMEM_PROVIDER_ERROR;
                }
                std::lock_guard<std::mutex> lock(control->mutex);
                control->worker_joined = true;
                control->destroying = false;
            }
            return quarantined_status;
        }
        if (control->worker.joinable()) control->worker.join();
        const auto lifetime = control->lifetime;
        detach(control->domain);
        delete control;
        v2_workers.fetch_sub(1, std::memory_order_release);
        try { lifetime.release(lifetime.context); } catch (...) { return MGMEM_PROVIDER_ERROR; }
        return MGMEM_OK;
    } catch (...) { return MGMEM_PROVIDER_ERROR; }
}
#if defined(MGMEM_MANAGED_PRESSURE_TESTING)
mgmem_status mgmem_pressure_test_set_sequences_v2(mgmem_pressure_controller *control,
    uint64_t ticket_sequence, uint64_t apply_sequence) {
    if (!control || control->mode != 2) return MGMEM_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> apply_lock(control->budget_apply_mutex);
    std::lock_guard<std::mutex> lock(control->mutex);
    if (control->state != MGMEM_OPEN || control->count || control->pending) return MGMEM_BUSY;
    control->sequence = ticket_sequence;
    control->applied_sequence = apply_sequence;
    return MGMEM_OK;
}
#endif
#if defined(MGMEM_MANAGED_TESTING)
void mgmem_managed_test_pressure_gate_arm() {
    auto &gate = managed_pressure_test_gate;
    std::lock_guard<std::mutex> lock(gate.mutex);
    gate.armed = true; gate.entered = false; gate.close_seen = false; gate.released = false; gate.timed_out = false;
}
int mgmem_managed_test_pressure_gate_wait_entered() {
    auto &gate = managed_pressure_test_gate;
    std::unique_lock<std::mutex> lock(gate.mutex);
    return gate.changed.wait_for(lock, std::chrono::seconds(5), [&] { return gate.entered; }) ? 1 : 0;
}
int mgmem_managed_test_pressure_gate_wait_close() {
    auto &gate = managed_pressure_test_gate;
    std::unique_lock<std::mutex> lock(gate.mutex);
    return gate.changed.wait_for(lock, std::chrono::seconds(5), [&] { return gate.close_seen; }) ? 1 : 0;
}
int mgmem_managed_test_pressure_gate_release() {
    auto &gate = managed_pressure_test_gate;
    std::lock_guard<std::mutex> lock(gate.mutex);
    gate.released = true;
    gate.changed.notify_all();
    return gate.entered && !gate.timed_out ? 1 : 0;
}
#endif
}
