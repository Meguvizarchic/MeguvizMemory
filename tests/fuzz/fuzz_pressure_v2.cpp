// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include "fuzz_driver.hpp"

#include <mgmem/mgmem.h>
#include <mgmem/pressure.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

using mgmem_fuzz::ByteStream;

namespace {

struct LifetimeCtx {
    std::atomic<int> refs{0};
    std::atomic<bool> throw_retain{false};
    std::atomic<bool> throw_release{false};

    static void cb_retain(void *v) {
        auto *c = static_cast<LifetimeCtx *>(v);
        if (c->throw_retain.exchange(false, std::memory_order_acq_rel))
            throw std::runtime_error("lifetime retain throw");
        c->refs.fetch_add(1, std::memory_order_relaxed);
    }
    static void cb_release(void *v) {
        auto *c = static_cast<LifetimeCtx *>(v);
        const int prev = c->refs.fetch_sub(1, std::memory_order_relaxed);
        MGMEM_FUZZ_ASSERT(prev >= 1, "lifetime release underflow");
        if (c->throw_release.exchange(false, std::memory_order_acq_rel))
            throw std::runtime_error("lifetime release throw");
    }
    mgmem_domain_lifetime_v1 table() noexcept {
        mgmem_domain_lifetime_v1 lt{};
        lt.struct_size = sizeof(lt);
        lt.version = 1;
        lt.context = this;
        lt.retain = cb_retain;
        lt.release = cb_release;
        return lt;
    }
};

struct Slot {
    mgmem_domain *dom = nullptr;
    mgmem_pressure_controller *ctrl = nullptr;
    LifetimeCtx *lt_ctx = nullptr;
    mgmem_pressure_options_v2 opt{};
    mgmem_handle_v1 pin_alloc{};
    bool has_pin = false;
    std::vector<uint64_t> recent_tickets;
};

constexpr size_t kNumSlots = 4;
Slot g_slots[kNumSlots];
mgmem_domain *g_v1_dom = nullptr;
mgmem_pressure_controller *g_v1_ctrl = nullptr;
LifetimeCtx *g_v1_lt = nullptr;
std::atomic<uint64_t> g_iters{0};

// Plain BSS POD anchors (no destructor) for at most 2 quarantined controllers.
void *g_quarantined_anchors[16]{};
size_t g_quarantined_count = 0;

mgmem_domain *make_domain(uint64_t budget, bool arena) {
    mgmem_domain_options_v1 opt{};
    opt.struct_size = sizeof(opt);
    opt.abi_major = MGMEM_ABI_MAJOR;
    opt.abi_minor = MGMEM_ABI_MINOR;
    opt.mode = arena ? MGMEM_ARENA : MGMEM_SYSTEM;
    opt.budget_bytes = budget;
    opt.arena_chunk_bytes = arena ? 128 : 0;
    mgmem_domain *d = nullptr;
    MGMEM_FUZZ_ASSERT(mgmem_domain_create_v1(&opt, &d) == MGMEM_OK && d, "make_domain");
    return d;
}

void destroy_domain(mgmem_domain *d) {
    if (!d) return;
    MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(d) == MGMEM_OK, "dom close");
    MGMEM_FUZZ_ASSERT(mgmem_domain_collect_v1(d) == MGMEM_OK, "dom collect");
    MGMEM_FUZZ_ASSERT(mgmem_domain_drain_v1(d, 0) == MGMEM_OK, "dom drain");
    MGMEM_FUZZ_ASSERT(mgmem_domain_destroy_v1(d) == MGMEM_OK, "dom destroy");
}

void check_v2_snapshot(Slot &s, bool must_be_closed) {
    if (!s.ctrl) return;
    mgmem_pressure_snapshot_v2 snap{};
    MGMEM_FUZZ_ASSERT(mgmem_pressure_snapshot_v2_get(s.ctrl, &snap, sizeof(snap)) == MGMEM_OK, "snap v2");
    MGMEM_FUZZ_ASSERT(snap.struct_size == sizeof(snap) && snap.version == 2, "snap header");
    MGMEM_FUZZ_ASSERT(snap.queue_depth <= s.opt.queue_capacity, "queue_depth > cap");
    if (!snap.counters_saturated) {
        MGMEM_FUZZ_ASSERT(snap.events_critical_busy <= snap.events_busy, "critical_busy > busy");
        const uint64_t accounted = snap.events_applied + snap.events_failed +
                                   snap.events_cancelled + snap.queue_depth;
        MGMEM_FUZZ_ASSERT(accounted == snap.events_accepted, "event accounting mismatch");
        MGMEM_FUZZ_ASSERT(snap.trim_successes + snap.trim_busy + snap.trim_failures <= snap.trim_attempts,
                          "trim counters exceed attempts");
    }
    uint64_t expected_eff = snap.manual_budget_bytes;
    if (snap.applied_pressure == MGMEM_PRESSURE_MODERATE)
        expected_eff = std::min(snap.manual_budget_bytes, s.opt.moderate_budget_bytes);
    else if (snap.applied_pressure == MGMEM_PRESSURE_CRITICAL)
        expected_eff = std::min(snap.manual_budget_bytes, s.opt.critical_budget_bytes);
    MGMEM_FUZZ_ASSERT(snap.effective_budget_bytes == expected_eff, "effective budget mismatch");
    if (must_be_closed)
        MGMEM_FUZZ_ASSERT(snap.state == MGMEM_CLOSED && snap.queue_depth == 0 && snap.trim_pending == 0,
                          "closed snap dirty");
}

void init_slot(Slot &s, ByteStream &bs) {
    static constexpr uint32_t kQueueCaps[] = {1, 2, 3, 4, 8, 16, 64, 256};
    static constexpr uint32_t kResCaps[] = {1, 2, 3, 4, 16, 64, 1024};
    static constexpr uint32_t kPolls[] = {1, 1, 2, 5, 10, 60000};
    static constexpr uint64_t kBudgets[] = {0, 1, 64, 128, 512, 4096, (std::numeric_limits<uint64_t>::max)()};

    s.dom = make_domain(128ull + static_cast<uint64_t>(bs.u8() & 0x1fu) * 64ull, bs.bit());
    if (bs.bit()) MGMEM_FUZZ_ASSERT(mgmem_domain_set_budget_v1(s.dom, 0) == MGMEM_OK, "set budget 0");

    s.lt_ctx = new LifetimeCtx();
    auto lt = s.lt_ctx->table();
    const uint64_t b1 = kBudgets[bs.pick(sizeof(kBudgets) / sizeof(kBudgets[0]))];
    const uint64_t b2 = kBudgets[bs.pick(sizeof(kBudgets) / sizeof(kBudgets[0]))];
    s.opt = {};
    s.opt.struct_size = sizeof(s.opt);
    s.opt.version = 2;
    s.opt.moderate_budget_bytes = std::max(b1, b2);
    s.opt.critical_budget_bytes = std::min(b1, b2);
    s.opt.deferred_poll_ms = kPolls[bs.pick(sizeof(kPolls) / sizeof(kPolls[0]))];
    s.opt.queue_capacity = kQueueCaps[bs.pick(sizeof(kQueueCaps) / sizeof(kQueueCaps[0]))];
    s.opt.result_capacity = kResCaps[bs.pick(sizeof(kResCaps) / sizeof(kResCaps[0]))];

    MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v2(s.dom, &lt, &s.opt, &s.ctrl) == MGMEM_OK && s.ctrl, "create_v2");
    MGMEM_FUZZ_ASSERT(s.lt_ctx->refs.load() == 1, "create_v2 ref!=1");
    s.has_pin = false;
    s.recent_tickets.clear();
}

void close_and_destroy_slot(Slot &s, bool concurrent_race, bool test_release_throw) {
    if (!s.ctrl) return;
    if (concurrent_race) {
        std::atomic<bool> go{false};
        std::thread submitter([&] {
            while (!go.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 48; ++i) {
                uint64_t t = 0;
                const mgmem_status st = mgmem_pressure_submit_v2(s.ctrl, static_cast<uint32_t>(i % 3), &t);
                if (st == MGMEM_OK) MGMEM_FUZZ_ASSERT(t != 0, "conc submit zero ticket");
                else MGMEM_FUZZ_ASSERT(t == 0, "conc submit nonzero err ticket");
            }
        });
        std::thread updater([&] {
            while (!go.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 12; ++i) {
                uint64_t aseq = 0;
                const mgmem_status st = mgmem_pressure_set_manual_budget_v2(s.ctrl, (i & 1) ? 0ull : 1024ull, &aseq);
                if (st == MGMEM_OK) MGMEM_FUZZ_ASSERT(aseq != 0, "conc set_manual zero aseq");
                else MGMEM_FUZZ_ASSERT(aseq == 0, "conc set_manual nonzero err aseq");
                mgmem_pressure_snapshot_v2 snap{};
                MGMEM_FUZZ_ASSERT(mgmem_pressure_snapshot_v2_get(s.ctrl, &snap, sizeof(snap)) == MGMEM_OK, "conc snap");
            }
        });
        std::thread closer([&] {
            while (!go.load(std::memory_order_acquire)) {}
            MGMEM_FUZZ_ASSERT(mgmem_pressure_begin_close_v2(s.ctrl) == MGMEM_OK, "conc begin_close");
            MGMEM_FUZZ_ASSERT(mgmem_pressure_drain_v2(s.ctrl, 5000) == MGMEM_OK, "conc drain");
        });
        go.store(true, std::memory_order_release);
        submitter.join();
        updater.join();
        closer.join();
    } else {
        MGMEM_FUZZ_ASSERT(mgmem_pressure_begin_close_v2(s.ctrl) == MGMEM_OK, "begin_close");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_drain_v2(s.ctrl, 5000) == MGMEM_OK, "drain");
    }

    check_v2_snapshot(s, true);
    for (uint64_t t : s.recent_tickets) {
        mgmem_pressure_event_result_v2 er{};
        MGMEM_FUZZ_ASSERT(mgmem_pressure_event_result_v2_get(s.ctrl, t, &er, sizeof(er)) == MGMEM_OK, "closed er");
        MGMEM_FUZZ_ASSERT(er.state != MGMEM_PRESSURE_EVENT_QUEUED, "ticket QUEUED after CLOSED");
    }

    if (test_release_throw) s.lt_ctx->throw_release.store(true, std::memory_order_release);
    const mgmem_status ds = mgmem_pressure_destroy_v2(s.ctrl);
    MGMEM_FUZZ_ASSERT(ds == (test_release_throw ? MGMEM_PROVIDER_ERROR : MGMEM_OK), "destroy_v2=%u", ds);
    s.ctrl = nullptr;
    MGMEM_FUZZ_ASSERT(s.lt_ctx->refs.load() == 0, "lifetime ref leak");
    delete s.lt_ctx;
    s.lt_ctx = nullptr;
    if (s.has_pin) {
        MGMEM_FUZZ_ASSERT(mgmem_release_v1(s.dom, s.pin_alloc) == MGMEM_OK, "unpin");
        s.has_pin = false;
    }
    destroy_domain(s.dom);
    s.dom = nullptr;
    s.recent_tickets.clear();
}

void cleanup_all_at_exit() {
    for (size_t i = 0; i < kNumSlots; ++i) close_and_destroy_slot(g_slots[i], false, false);
    if (g_v1_ctrl) {
        MGMEM_FUZZ_ASSERT(mgmem_pressure_begin_close_v1(g_v1_ctrl) == MGMEM_OK, "v1 close");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_drain_v1(g_v1_ctrl, 5000) == MGMEM_OK, "v1 drain");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_destroy_v1(g_v1_ctrl) == MGMEM_OK, "v1 destroy");
        g_v1_ctrl = nullptr;
        MGMEM_FUZZ_ASSERT(g_v1_lt->refs.load() == 0, "v1 lt leak");
        delete g_v1_lt;
        g_v1_lt = nullptr;
        destroy_domain(g_v1_dom);
        g_v1_dom = nullptr;
    }
    // Verify quarantined close path once before exit (anchored in plain BSS POD array).
    if (g_quarantined_count == 0) {
        auto *d = make_domain(512, false);
        auto *lt = new LifetimeCtx();
        auto tab = lt->table();
        mgmem_pressure_options_v2 opt{sizeof(opt), 2, 256, 64, 10, 4, 4, 0};
        mgmem_pressure_controller *c = nullptr;
        MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v2(d, &tab, &opt, &c) == MGMEM_OK && c, "q create");
        MGMEM_FUZZ_ASSERT(mgmem_domain_set_budget_v1(d, 999) == MGMEM_OK, "q mutate");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_begin_close_v2(c) == MGMEM_OK, "q close");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_drain_v2(c, 5000) == MGMEM_PROVIDER_ERROR, "q drain");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_destroy_v2(c) == MGMEM_PROVIDER_ERROR, "q destroy 1");
        MGMEM_FUZZ_ASSERT(mgmem_pressure_destroy_v2(c) == MGMEM_PROVIDER_ERROR, "q destroy 2");
        g_quarantined_anchors[g_quarantined_count++] = d;
        g_quarantined_anchors[g_quarantined_count++] = c;
        g_quarantined_anchors[g_quarantined_count++] = lt;
    }
}

void ensure_initialized() {
    static bool initialized = false;
    if (initialized) return;
    initialized = true;
    uint8_t init_bytes[32];
    for (size_t i = 0; i < sizeof(init_bytes); ++i) init_bytes[i] = static_cast<uint8_t>(i * 37 + 11);
    ByteStream bs(init_bytes, sizeof(init_bytes));
    for (size_t i = 0; i < kNumSlots; ++i) init_slot(g_slots[i], bs);

    g_v1_dom = make_domain(512, false);
    g_v1_lt = new LifetimeCtx();
    auto lt1 = g_v1_lt->table();
    mgmem_pressure_options_v1 o1{sizeof(o1), 1, 512, 256, 64, 10, 0};
    MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v1(g_v1_dom, &lt1, &o1, &g_v1_ctrl) == MGMEM_OK && g_v1_ctrl,
                      "v1 init");
    std::atexit(cleanup_all_at_exit);
}

void fuzz_config_boundaries(ByteStream &bs) {
    Slot &live = g_slots[bs.pick(kNumSlots)];
    LifetimeCtx lt_ctx;
    auto lt = lt_ctx.table();
    mgmem_pressure_options_v2 opt{sizeof(opt), 2, 256, 128, 10, 4, 8, 0};
    mgmem_pressure_controller *out = reinterpret_cast<mgmem_pressure_controller *>(1);

    const uint8_t kind = bs.u8() % 12;
    if (kind == 0) {
        MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v2(live.dom, &lt, &opt, &out) == MGMEM_BUSY && !out, "competing v2");
        return;
    }
    if (kind == 1) {
        auto *tmp = make_domain(256, false);
        lt_ctx.throw_retain.store(true);
        MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v2(tmp, &lt, &opt, &out) == MGMEM_PROVIDER_ERROR && !out, "ret thr");
        MGMEM_FUZZ_ASSERT(lt_ctx.refs.load() == 0, "ret thr leak");
        destroy_domain(tmp);
        return;
    }
    if (kind == 2) opt.struct_size = sizeof(opt) - 1;
    else if (kind == 3) opt.version = 1;
    else if (kind == 4) opt.required_flags = 1;
    else if (kind == 5) lt.version = 2;
    else if (kind == 6) lt.retain = nullptr;
    else if (kind == 7) { opt.moderate_budget_bytes = 64; opt.critical_budget_bytes = 65; }
    else if (kind == 8) opt.deferred_poll_ms = bs.bit() ? 0u : 60001u;
    else if (kind == 9) opt.queue_capacity = bs.bit() ? 0u : MGMEM_PRESSURE_V2_MAX_QUEUE + 1u;
    else if (kind == 10) opt.result_capacity = bs.bit() ? 0u : MGMEM_PRESSURE_V2_MAX_RESULTS + 1u;
    else lt.struct_size = sizeof(lt) - 1;
    MGMEM_FUZZ_ASSERT(mgmem_pressure_create_v2(live.dom, &lt, &opt, &out) != MGMEM_OK && !out, "invalid opt");
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ensure_initialized();
    const uint64_t iter = g_iters.fetch_add(1, std::memory_order_relaxed) + 1;
    ByteStream bs(data, size);

    if ((bs.u8() & 0x3fu) == 0x3fu) fuzz_config_boundaries(bs);

    for (size_t step = 0; step < 16 && !bs.empty(); ++step) {
        const uint8_t raw = bs.u8();
        Slot &s = g_slots[raw & 3u];
        const uint8_t op = (raw >> 2) & 0xfu;

        switch (op) {
        case 0:
        case 1:
        case 2:
        case 3: {
            const uint8_t count = 1 + (bs.u8() & 0x7u);
            for (uint8_t k = 0; k < count; ++k) {
                const uint8_t sel = bs.u8();
                const uint32_t lvl = (sel % 16 == 15) ? 3u : static_cast<uint32_t>(sel % 3);
                uint64_t ticket = 1;
                const mgmem_status st = mgmem_pressure_submit_v2(s.ctrl, lvl, &ticket);
                if (st == MGMEM_OK) {
                    MGMEM_FUZZ_ASSERT(lvl <= MGMEM_PRESSURE_CRITICAL && ticket != 0, "bad ok submit");
                    if (s.recent_tickets.size() < 64) s.recent_tickets.push_back(ticket);
                    else s.recent_tickets[static_cast<size_t>(ticket % 64)] = ticket;
                } else {
                    MGMEM_FUZZ_ASSERT(ticket == 0 && (st == MGMEM_BUSY || st == MGMEM_INVALID_ARGUMENT),
                                      "unexpected submit=%u", st);
                }
            }
            break;
        }
        case 4:
        case 5: {
            static constexpr uint64_t kManual[] = {0, 1, 64, 256, 1024, (std::numeric_limits<uint64_t>::max)()};
            uint64_t aseq = 0;
            const mgmem_status st = mgmem_pressure_set_manual_budget_v2(
                s.ctrl, kManual[bs.pick(sizeof(kManual) / sizeof(kManual[0]))], &aseq);
            MGMEM_FUZZ_ASSERT(st == MGMEM_OK && aseq != 0, "set_manual=%u", st);
            break;
        }
        case 6:
        case 7: {
            uint64_t qticket = 0;
            const uint8_t qk = bs.u8() % 5;
            if (qk <= 1 && !s.recent_tickets.empty()) qticket = s.recent_tickets[bs.pick(s.recent_tickets.size())];
            else if (qk == 2) qticket = 1;
            else if (qk == 3) qticket = 0;
            else qticket = (std::numeric_limits<uint64_t>::max)();
            mgmem_pressure_event_result_v2 er{};
            const mgmem_status st = mgmem_pressure_event_result_v2_get(s.ctrl, qticket, &er, sizeof(er));
            if (st == MGMEM_OK) {
                MGMEM_FUZZ_ASSERT(er.ticket == qticket && er.state <= MGMEM_PRESSURE_EVENT_EXPIRED, "bad er");
            } else {
                MGMEM_FUZZ_ASSERT(st == MGMEM_INVALID_ARGUMENT, "unexpected er=%u", st);
            }
            break;
        }
        case 8:
            check_v2_snapshot(s, false);
            break;
        case 9:
            if (!s.has_pin) {
                mgmem_handle_v1 h{};
                if (mgmem_allocate_v1(s.dom, 32, 8, &h) == MGMEM_OK) { s.pin_alloc = h; s.has_pin = true; }
            } else {
                MGMEM_FUZZ_ASSERT(mgmem_release_v1(s.dom, s.pin_alloc) == MGMEM_OK, "unpin");
                s.has_pin = false;
            }
            break;
        case 10: {
            uint64_t tmp = 7;
            MGMEM_FUZZ_ASSERT(mgmem_pressure_submit_v2(g_v1_ctrl, MGMEM_PRESSURE_NORMAL, &tmp) == MGMEM_UNSUPPORTED && tmp == 0,
                              "v2 on v1");
            MGMEM_FUZZ_ASSERT(mgmem_pressure_notify_v1(s.ctrl, MGMEM_PRESSURE_NORMAL) == MGMEM_UNSUPPORTED, "v1 on v2");
            MGMEM_FUZZ_ASSERT(mgmem_pressure_drain_v2(s.ctrl, (std::numeric_limits<uint64_t>::max)()) == MGMEM_OVERFLOW,
                              "drain ovf");
            MGMEM_FUZZ_ASSERT(mgmem_pressure_destroy_v2(s.ctrl) == MGMEM_BUSY, "destroy open");
            break;
        }
        case 11:
            if ((iter % 50) == (raw & 3u)) {
                close_and_destroy_slot(s, (bs.u8() & 1u) != 0, (bs.u8() & 0xfu) == 0);
                init_slot(s, bs);
            }
            break;
        default:
            (void)mgmem_pressure_notify_v1(g_v1_ctrl, static_cast<uint32_t>(raw % 3));
            break;
        }
    }
    return 0;
}

#if !defined(MGMEM_FUZZ_USE_LIBFUZZER)
int main(int argc, char **argv) {
    const std::vector<std::vector<uint8_t>> seeds = {
        {0x3f, 0x00, 0x07, 0x02, 0x10, 0x00, 0x18, 0x00, 0x20, 0x24, 0x28, 0x2c, 0x01},
        {0x00, 0x01, 0x07, 0x00, 0x01, 0x02, 0x11, 0x08, 0x19, 0x03, 0x21, 0x25, 0x2d},
        {0x3f, 0x01, 0x02, 0x07, 0x02, 0x02, 0x02, 0x12, 0x00, 0x1a, 0x04, 0x2a, 0x2e},
    };
    return mgmem_fuzz::run_standalone("fuzz_pressure_v2", argc, argv, seeds, 20000, 128);
}
#endif
