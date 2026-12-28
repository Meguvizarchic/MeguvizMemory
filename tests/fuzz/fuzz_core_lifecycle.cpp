// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include "fuzz_driver.hpp"

#include <mgmem/memory.hpp>
#include <mgmem/mgmem.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <malloc.h>
#endif

using mgmem_fuzz::ByteStream;

namespace {

constexpr uint64_t fib_inv64() noexcept {
    constexpr uint64_t c = 0x9E3779B97F4A7C15ull;
    uint64_t inv = 1;
    for (int i = 0; i < 6; ++i) inv *= 2ull - c * inv;
    return inv;
}
constexpr uint64_t kFibInv = fib_inv64();

void *alloc_aligned_raw(uint64_t bytes, uint64_t alignment) noexcept {
    const size_t a = static_cast<size_t>(std::max<uint64_t>(alignment, sizeof(void *)));
    const size_t sz = static_cast<size_t>(bytes);
#if defined(_WIN32)
    return _aligned_malloc(sz, a);
#else
    void *p = nullptr;
    if (posix_memalign(&p, a, sz) != 0) return nullptr;
    return p;
#endif
}

void free_aligned_raw(void *p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

// Plain static BSS POD arrays (no C++ destructor) anchor up to 64 contract-poisoned
// domains so LSan catches all real leaks in normal/rollback paths without suppressions.
std::mutex g_quarantine_mu;
constexpr size_t kMaxPoisonedDomains = 64;
constexpr size_t kMaxPoisonedRaw = 1024;
constexpr size_t kMaxPoisonedCtx = 1024;
mgmem_domain *g_poisoned_domains[kMaxPoisonedDomains]{};
size_t g_poisoned_domain_count = 0;
void *g_poisoned_raw_mem[kMaxPoisonedRaw]{};
size_t g_poisoned_raw_count = 0;
void *g_poisoned_contexts[kMaxPoisonedCtx]{};
size_t g_poisoned_ctx_count = 0;

bool can_poison_more() noexcept {
    std::lock_guard<std::mutex> lk(g_quarantine_mu);
    return g_poisoned_domain_count + 4 < kMaxPoisonedDomains &&
           g_poisoned_raw_count + 16 < kMaxPoisonedRaw &&
           g_poisoned_ctx_count + 32 < kMaxPoisonedCtx;
}

void anchor_poisoned_domain(mgmem_domain *d) {
    if (!d) return;
    std::lock_guard<std::mutex> lk(g_quarantine_mu);
    MGMEM_FUZZ_ASSERT(g_poisoned_domain_count < kMaxPoisonedDomains, "poison domain anchor full");
    g_poisoned_domains[g_poisoned_domain_count++] = d;
}

void anchor_poisoned_raw(void *p) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_quarantine_mu);
    MGMEM_FUZZ_ASSERT(g_poisoned_raw_count < kMaxPoisonedRaw, "poison raw anchor full");
    g_poisoned_raw_mem[g_poisoned_raw_count++] = p;
}

void anchor_poisoned_ctx(void *p) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_quarantine_mu);
    MGMEM_FUZZ_ASSERT(g_poisoned_ctx_count < kMaxPoisonedCtx, "poison ctx anchor full");
    g_poisoned_contexts[g_poisoned_ctx_count++] = p;
}

enum class ProvFault : uint8_t {
    None = 0,
    AllocFailClean,
    AllocInvalidStatus,
    AllocThrowClean,
    AllocOkNull,
    AllocMisaligned,
    AllocUncertainErr,
    AllocUncertainThrow,
    AllocOverlapLive,
    AllocOverflowAddr,
    DeallocThrow,
    ReenterBeginClose,
    ReenterSetBudget
};

struct CustomProviderCtx {
    std::atomic<int> refs{0};
    std::atomic<int> live_blocks{0};
    std::atomic<uint8_t> fault{0};
    std::atomic<bool> retain_throw{false};
    std::atomic<bool> release_throw{false};
    std::atomic<void *> overlap_target{nullptr};
    std::atomic<mgmem_domain *> domain_for_reenter{nullptr};

    static mgmem_status cb_allocate(void *vctx, uint64_t bytes, uint64_t alignment, void **out) {
        auto *ctx = static_cast<CustomProviderCtx *>(vctx);
        const auto f = static_cast<ProvFault>(ctx->fault.exchange(0, std::memory_order_acq_rel));
        switch (f) {
        case ProvFault::AllocFailClean:
            *out = nullptr;
            return MGMEM_OUT_OF_MEMORY;
        case ProvFault::AllocInvalidStatus:
            *out = nullptr;
            return 777u;
        case ProvFault::AllocThrowClean:
            *out = nullptr;
            throw std::runtime_error("clean alloc throw");
        case ProvFault::AllocOkNull:
            *out = nullptr;
            return MGMEM_OK;
        case ProvFault::AllocMisaligned: {
            void *raw = alloc_aligned_raw(bytes + 64, std::max<uint64_t>(alignment, 64));
            if (!raw) return MGMEM_OUT_OF_MEMORY;
            ctx->live_blocks.fetch_add(1, std::memory_order_relaxed);
            *out = static_cast<unsigned char *>(raw) + 1;
            return MGMEM_OK;
        }
        case ProvFault::AllocUncertainErr: {
            void *raw = alloc_aligned_raw(bytes, alignment);
            if (!raw) return MGMEM_OUT_OF_MEMORY;
            anchor_poisoned_raw(raw);
            *out = raw;
            return MGMEM_OUT_OF_MEMORY;
        }
        case ProvFault::AllocUncertainThrow: {
            void *raw = alloc_aligned_raw(bytes, alignment);
            if (!raw) return MGMEM_OUT_OF_MEMORY;
            anchor_poisoned_raw(raw);
            *out = raw;
            throw std::runtime_error("uncertain alloc throw");
        }
        case ProvFault::AllocOverlapLive: {
            void *t = ctx->overlap_target.load(std::memory_order_acquire);
            if (t && (reinterpret_cast<uintptr_t>(t) & (alignment - 1)) == 0) {
                *out = t;
                return MGMEM_OK;
            }
            break;
        }
        case ProvFault::AllocOverflowAddr: {
            const uintptr_t top = (std::numeric_limits<uintptr_t>::max() - static_cast<uintptr_t>(bytes) + 16u) &
                                  ~static_cast<uintptr_t>(alignment - 1);
            if (top != 0 && bytes > std::numeric_limits<uintptr_t>::max() - top) {
                *out = reinterpret_cast<void *>(top);
                return MGMEM_OK;
            }
            break;
        }
        case ProvFault::ReenterBeginClose:
            if (auto *dom = ctx->domain_for_reenter.load(std::memory_order_acquire))
                (void)mgmem_domain_begin_close_v1(dom);
            break;
        case ProvFault::ReenterSetBudget:
            if (auto *dom = ctx->domain_for_reenter.load(std::memory_order_acquire))
                (void)mgmem_domain_set_budget_v1(dom, 0);
            break;
        default:
            break;
        }
        void *p = alloc_aligned_raw(bytes, alignment);
        if (!p) return MGMEM_OUT_OF_MEMORY;
        ctx->live_blocks.fetch_add(1, std::memory_order_relaxed);
        *out = p;
        return MGMEM_OK;
    }

    static void cb_deallocate(void *vctx, void *address, uint64_t, uint64_t) {
        auto *ctx = static_cast<CustomProviderCtx *>(vctx);
        const auto f = static_cast<ProvFault>(ctx->fault.load(std::memory_order_acquire));
        void *base = (reinterpret_cast<uintptr_t>(address) & 1u)
                         ? static_cast<unsigned char *>(address) - 1
                         : address;
        if (f == ProvFault::DeallocThrow) {
            ctx->fault.store(0, std::memory_order_release);
            anchor_poisoned_raw(base);
            throw std::runtime_error("deallocate threw");
        }
        ctx->live_blocks.fetch_sub(1, std::memory_order_relaxed);
        free_aligned_raw(base);
    }

    static void cb_retain(void *vctx) {
        auto *ctx = static_cast<CustomProviderCtx *>(vctx);
        if (ctx->retain_throw.exchange(false, std::memory_order_acq_rel))
            throw std::runtime_error("retain threw");
        ctx->refs.fetch_add(1, std::memory_order_relaxed);
    }

    static void cb_release(void *vctx) {
        auto *ctx = static_cast<CustomProviderCtx *>(vctx);
        ctx->refs.fetch_sub(1, std::memory_order_relaxed);
        if (ctx->release_throw.exchange(false, std::memory_order_acq_rel))
            throw std::runtime_error("release threw");
    }

    mgmem_provider_v1 table() noexcept {
        mgmem_provider_v1 p{};
        p.struct_size = sizeof(p);
        p.abi_major = MGMEM_ABI_MAJOR;
        p.abi_minor = MGMEM_ABI_MINOR;
        p.context = this;
        p.allocate = cb_allocate;
        p.deallocate = cb_deallocate;
        p.retain = cb_retain;
        p.release = cb_release;
        return p;
    }
};

enum class ExtFault : uint8_t {
    None = 0,
    RetainBusy,
    RetainInvalidStatus,
    RetainThrow,
    RetainReenterClose,
    ReleaseThrow,
    ReleaseCheckedBusy,
    ReleaseCheckedThrow
};

struct ExternalCtx {
    std::atomic<int> retained{0};
    std::atomic<uint8_t> retain_fault{0};
    std::atomic<uint8_t> release_fault{0};
    std::atomic<mgmem_domain *> domain_for_reenter{nullptr};
    bool poisoned = false;

    static mgmem_status cb_retain(void *v) {
        auto *c = static_cast<ExternalCtx *>(v);
        const auto f = static_cast<ExtFault>(c->retain_fault.exchange(0, std::memory_order_acq_rel));
        if (f == ExtFault::RetainBusy) return MGMEM_BUSY;
        if (f == ExtFault::RetainInvalidStatus) return 999u;
        if (f == ExtFault::RetainThrow) {
            c->poisoned = true;
            throw std::runtime_error("ext retain throw");
        }
        c->retained.fetch_add(1, std::memory_order_relaxed);
        if (f == ExtFault::RetainReenterClose) {
            if (auto *d = c->domain_for_reenter.load(std::memory_order_acquire))
                (void)mgmem_domain_begin_close_v1(d);
        }
        return MGMEM_OK;
    }

    static void cb_release(void *v) {
        auto *c = static_cast<ExternalCtx *>(v);
        const auto f = static_cast<ExtFault>(c->release_fault.exchange(0, std::memory_order_acq_rel));
        if (f == ExtFault::ReleaseThrow) {
            c->poisoned = true;
            throw std::runtime_error("ext release throw");
        }
        const int prev = c->retained.fetch_sub(1, std::memory_order_relaxed);
        MGMEM_FUZZ_ASSERT(prev >= 1, "external release underflow");
    }

    static mgmem_status cb_release_checked(void *v) {
        auto *c = static_cast<ExternalCtx *>(v);
        const auto f = static_cast<ExtFault>(c->release_fault.exchange(0, std::memory_order_acq_rel));
        if (f == ExtFault::ReleaseCheckedBusy) {
            c->poisoned = true;
            return MGMEM_BUSY;
        }
        if (f == ExtFault::ReleaseCheckedThrow) {
            c->poisoned = true;
            throw std::runtime_error("ext release_checked throw");
        }
        const int prev = c->retained.fetch_sub(1, std::memory_order_relaxed);
        MGMEM_FUZZ_ASSERT(prev >= 1, "external checked release underflow");
        return MGMEM_OK;
    }
};

struct TrackedAlloc {
    mgmem_handle_v1 handle{};
    uint64_t bytes = 0;
    bool owner_live = false;
    bool external = false;
    bool read_only = false;
    uint64_t external_id = 0;
    void *last_known_ptr = nullptr;
    uint32_t readers = 0;
    bool writer = false;
};

struct TrackedLease {
    mgmem_borrow_v1 borrow{};
    size_t alloc_idx = 0;
    bool writer = false;
    bool live = false;
};

struct DomainSlot {
    mgmem_domain *dom = nullptr;
    uint32_t mode = MGMEM_SYSTEM;
    bool custom = false;
    bool poisoned = false;
    CustomProviderCtx *prov_ctx = nullptr;
    std::vector<TrackedAlloc> allocs;
    std::vector<TrackedLease> leases;
    std::vector<ExternalCtx *> ext_ctxs;
};

std::atomic<uint64_t> g_next_ext_id{100};
std::atomic<uint64_t> g_fib_seq{1};
std::atomic<uint64_t> g_episodes{0};

void check_snapshot_invariants(DomainSlot &ds) {
    if (!ds.dom) return;
    mgmem_snapshot_v1 snap{};
    MGMEM_FUZZ_ASSERT(mgmem_domain_snapshot_v1(ds.dom, &snap, sizeof(snap)) == MGMEM_OK, "snapshot failed");
    MGMEM_FUZZ_ASSERT(snap.live_bytes <= snap.backing_bytes, "live > backing");
    MGMEM_FUZZ_ASSERT(snap.retiring_bytes <= snap.backing_bytes - snap.live_bytes, "live+retiring > backing");
    MGMEM_FUZZ_ASSERT(snap.retained_bytes == snap.backing_bytes - snap.live_bytes - snap.retiring_bytes,
                      "retained mismatch");
    MGMEM_FUZZ_ASSERT(snap.peak_backing_bytes >= snap.backing_bytes + snap.reserved_bytes, "peak < total");

    mgmem_import_snapshot_v1 imp{};
    MGMEM_FUZZ_ASSERT(mgmem_domain_import_snapshot_v1(ds.dom, &imp, sizeof(imp)) == MGMEM_OK, "imp snap failed");
    MGMEM_FUZZ_ASSERT(imp.external_backing_bytes <= snap.backing_bytes, "ext > backing");
    MGMEM_FUZZ_ASSERT(imp.pending_import_bytes <= snap.reserved_bytes, "pending_import > reserved");
    if (imp.poisoned) ds.poisoned = true;
    if (ds.poisoned) MGMEM_FUZZ_ASSERT(imp.poisoned == 1u, "poison flag lost");

    size_t expected_allocs = 0, expected_leases = 0;
    uint64_t expected_live = 0, expected_retiring = 0;
    for (const auto &a : ds.allocs) {
        if (a.owner_live || a.readers > 0 || a.writer) ++expected_allocs;
        if (a.owner_live) expected_live += a.bytes;
        else if (a.readers > 0 || a.writer) expected_retiring += a.bytes;
    }
    for (const auto &l : ds.leases) {
        if (l.live) ++expected_leases;
    }
    MGMEM_FUZZ_ASSERT(snap.active_allocations == expected_allocs, "active_allocations mismatch");
    MGMEM_FUZZ_ASSERT(snap.active_leases == expected_leases, "active_leases mismatch");
    MGMEM_FUZZ_ASSERT(snap.live_bytes == expected_live, "live_bytes mismatch");
    MGMEM_FUZZ_ASSERT(snap.retiring_bytes == expected_retiring, "retiring_bytes mismatch");
}

void cleanup_domain_slot(DomainSlot &ds) {
    if (!ds.dom) {
        delete ds.prov_ctx;
        ds.prov_ctx = nullptr;
        return;
    }
    if (ds.prov_ctx) {
        ds.prov_ctx->fault.store(0, std::memory_order_release);
        ds.prov_ctx->release_throw.store(false, std::memory_order_release);
        ds.prov_ctx->domain_for_reenter.store(nullptr, std::memory_order_release);
    }
    for (auto *ec : ds.ext_ctxs) {
        ec->retain_fault.store(0, std::memory_order_release);
        ec->release_fault.store(0, std::memory_order_release);
        ec->domain_for_reenter.store(nullptr, std::memory_order_release);
    }
    for (auto &l : ds.leases) {
        if (!l.live) continue;
        const mgmem_status st = mgmem_borrow_release_v1(ds.dom, l.borrow.lease);
        l.live = false;
        auto &a = ds.allocs[l.alloc_idx];
        if (l.writer) a.writer = false;
        else --a.readers;
        if (st == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
        else MGMEM_FUZZ_ASSERT(st == MGMEM_OK, "cleanup borrow_release=%u", st);
    }
    for (auto &a : ds.allocs) {
        if (!a.owner_live) continue;
        const mgmem_status st = mgmem_release_v1(ds.dom, a.handle);
        a.owner_live = false;
        if (st == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
        else MGMEM_FUZZ_ASSERT(st == MGMEM_OK, "cleanup release=%u", st);
    }
    check_snapshot_invariants(ds);

    if (ds.poisoned) {
        MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(ds.dom) == MGMEM_OK, "poison close");
        MGMEM_FUZZ_ASSERT(mgmem_domain_collect_v1(ds.dom) == MGMEM_PROVIDER_ERROR, "poison collect");
        MGMEM_FUZZ_ASSERT(mgmem_domain_destroy_v1(ds.dom) == MGMEM_BUSY, "poison destroy");
        anchor_poisoned_domain(ds.dom);
        if (ds.prov_ctx) anchor_poisoned_ctx(ds.prov_ctx);
        for (auto *ec : ds.ext_ctxs) anchor_poisoned_ctx(ec);
        ds.dom = nullptr;
        ds.prov_ctx = nullptr;
        ds.ext_ctxs.clear();
        return;
    }

    MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(ds.dom) == MGMEM_OK, "close");
    MGMEM_FUZZ_ASSERT(mgmem_domain_collect_v1(ds.dom) == MGMEM_OK, "collect");
    MGMEM_FUZZ_ASSERT(mgmem_domain_drain_v1(ds.dom, 0) == MGMEM_OK, "drain");
    mgmem_snapshot_v1 snap{};
    MGMEM_FUZZ_ASSERT(mgmem_domain_snapshot_v1(ds.dom, &snap, sizeof(snap)) == MGMEM_OK, "final snap");
    MGMEM_FUZZ_ASSERT(snap.state == MGMEM_CLOSED && snap.backing_bytes == 0 && snap.reserved_bytes == 0,
                      "dirty closed snap");
    MGMEM_FUZZ_ASSERT(mgmem_domain_destroy_v1(ds.dom) == MGMEM_OK, "destroy");
    ds.dom = nullptr;
    if (ds.prov_ctx) {
        MGMEM_FUZZ_ASSERT(ds.prov_ctx->refs.load() == 0 && ds.prov_ctx->live_blocks.load() == 0,
                          "custom provider leak");
        delete ds.prov_ctx;
        ds.prov_ctx = nullptr;
    }
    for (auto *ec : ds.ext_ctxs) {
        MGMEM_FUZZ_ASSERT(ec->retained.load() == 0, "external ctx ref leak");
        delete ec;
    }
    ds.ext_ctxs.clear();
}

void fuzz_checked_math(ByteStream &bs) {
    static constexpr uint64_t kVals[] = {
        0ull, 1ull, 2ull, 3ull, 4ull, 8ull, 64ull, 4096ull,
        0xffffffffULL, 0x7fffffffffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL
    };
    const uint64_t a = bs.bit() ? kVals[bs.pick(sizeof(kVals) / sizeof(kVals[0]))] : bs.u64();
    const uint64_t b = bs.bit() ? kVals[bs.pick(sizeof(kVals) / sizeof(kVals[0]))] : bs.u64();
    uint64_t out = 1;
    const mgmem_status ms = mgmem_checked_mul_v1(a, b, &out);
    if (b != 0 && a > (std::numeric_limits<uint64_t>::max)() / b)
        MGMEM_FUZZ_ASSERT(ms == MGMEM_OVERFLOW && out == 0, "checked_mul ovf");
    else
        MGMEM_FUZZ_ASSERT(ms == MGMEM_OK && out == a * b, "checked_mul ok");
    const mgmem_status rs = mgmem_checked_round_up_v1(a, b, &out);
    const bool p2 = (b != 0) && ((b & (b - 1)) == 0);
    if (!p2) MGMEM_FUZZ_ASSERT(rs == MGMEM_INVALID_ARGUMENT && out == 0, "round_up non-p2");
    else if (a > (std::numeric_limits<uint64_t>::max)() - (b - 1))
        MGMEM_FUZZ_ASSERT(rs == MGMEM_OVERFLOW && out == 0, "round_up ovf");
    else MGMEM_FUZZ_ASSERT(rs == MGMEM_OK && out >= a && (out & (b - 1)) == 0 && out - a < b, "round_up ok");
}

void fuzz_cpp_wrapper(ByteStream &bs) {
    const bool arena = bs.bit();
    mgmem::domain dom;
    const mgmem_status st = arena ? mgmem::domain::create_arena(1024, 128, dom)
                                  : mgmem::domain::create_system(1024, dom);
    MGMEM_FUZZ_ASSERT(st == MGMEM_OK && dom, "cpp create");
    mgmem::owned_allocation alloc;
    MGMEM_FUZZ_ASSERT(dom.allocate(64, 16, alloc) == MGMEM_OK && alloc, "cpp alloc");
    mgmem::borrow b1, b2, bw;
    MGMEM_FUZZ_ASSERT(alloc.acquire_borrow(MGMEM_READ, b1) == MGMEM_OK, "cpp r1");
    MGMEM_FUZZ_ASSERT(alloc.acquire_borrow(MGMEM_READ, b2) == MGMEM_OK, "cpp r2");
    MGMEM_FUZZ_ASSERT(alloc.acquire_borrow(MGMEM_WRITE, bw) == MGMEM_BUSY && !bw, "cpp rw conflict");
    MGMEM_FUZZ_ASSERT(alloc.release() == MGMEM_OK && !alloc, "cpp rel");
    MGMEM_FUZZ_ASSERT(b1.release() == MGMEM_OK && b2.release() == MGMEM_OK, "cpp brel");
    MGMEM_FUZZ_ASSERT(dom.set_budget(0) == MGMEM_OK, "cpp budget 0");
    MGMEM_FUZZ_ASSERT(dom.allocate(16, alloc) == MGMEM_OUT_OF_BUDGET, "cpp oobudget");
    if (arena) MGMEM_FUZZ_ASSERT(dom.reset() == MGMEM_OK, "cpp reset");
    MGMEM_FUZZ_ASSERT(dom.trim() == MGMEM_OK, "cpp trim");
}

void fuzz_releasing_overlap_cycle() {
    struct RecycleCtx {
        mgmem_domain *dom_b = nullptr;
        void *recycled_addr = nullptr;
        static mgmem_status b_alloc(void *v, uint64_t, uint64_t, void **out) {
            *out = static_cast<RecycleCtx *>(v)->recycled_addr;
            return *out ? MGMEM_OK : MGMEM_OUT_OF_MEMORY;
        }
        static void b_dealloc(void *, void *, uint64_t, uint64_t) {}
        static void noop(void *) {}
        static mgmem_status ext_ret(void *) { return MGMEM_OK; }
        static void ext_rel(void *) {}
        static mgmem_status a_alloc(void *v, uint64_t bytes, uint64_t align, void **out) {
            void *p = alloc_aligned_raw(bytes, align);
            if (!p) return MGMEM_OUT_OF_MEMORY;
            static_cast<RecycleCtx *>(v)->recycled_addr = p;
            *out = p;
            return MGMEM_OK;
        }
        static void a_dealloc(void *v, void *addr, uint64_t bytes, uint64_t) {
            auto *ctx = static_cast<RecycleCtx *>(v);
            mgmem_external_buffer_v1 eb{};
            eb.struct_size = sizeof(eb); eb.abi_major = MGMEM_ABI_MAJOR; eb.abi_minor = MGMEM_ABI_MINOR;
            eb.data = addr; eb.capacity_bytes = bytes; eb.alignment = 8;
            eb.external_id = g_next_ext_id.fetch_add(1, std::memory_order_relaxed);
            eb.access = MGMEM_READ; eb.retain = ext_ret; eb.release = ext_rel;
            eb.managing_runtime_origin = mgmem_runtime_origin_v1();
            mgmem_handle_v1 eh{};
            MGMEM_FUZZ_ASSERT(mgmem_import_external_v1(ctx->dom_b, &eb, &eh) == MGMEM_BUSY, "releasing import");
            mgmem_handle_v1 bh{};
            MGMEM_FUZZ_ASSERT(mgmem_allocate_v1(ctx->dom_b, bytes, 8, &bh) == MGMEM_OK, "releasing recycle");
            MGMEM_FUZZ_ASSERT(mgmem_release_v1(ctx->dom_b, bh) == MGMEM_OK, "releasing recycle rel");
            free_aligned_raw(addr);
        }
    } ctx{};

    mgmem_provider_v1 pa{sizeof(pa), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, &ctx,
                         RecycleCtx::a_alloc, RecycleCtx::a_dealloc, RecycleCtx::noop, RecycleCtx::noop};
    mgmem_provider_v1 pb{sizeof(pb), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, &ctx,
                         RecycleCtx::b_alloc, RecycleCtx::b_dealloc, RecycleCtx::noop, RecycleCtx::noop};
    mgmem_domain_options_v1 oa{sizeof(oa), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, MGMEM_SYSTEM, 0, 256, 0, &pa};
    mgmem_domain_options_v1 ob{sizeof(ob), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, MGMEM_SYSTEM, 0, 256, 0, &pb};
    mgmem_domain *da = nullptr;
    MGMEM_FUZZ_ASSERT(mgmem_domain_create_v1(&oa, &da) == MGMEM_OK, "rec da");
    MGMEM_FUZZ_ASSERT(mgmem_domain_create_v1(&ob, &ctx.dom_b) == MGMEM_OK, "rec db");
    mgmem_handle_v1 ah{};
    MGMEM_FUZZ_ASSERT(mgmem_allocate_v1(da, 64, 8, &ah) == MGMEM_OK, "rec alloc");
    MGMEM_FUZZ_ASSERT(mgmem_release_v1(da, ah) == MGMEM_OK, "rec rel");
    MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(da) == MGMEM_OK && mgmem_domain_collect_v1(da) == MGMEM_OK &&
                      mgmem_domain_destroy_v1(da) == MGMEM_OK, "rec destroy da");
    MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(ctx.dom_b) == MGMEM_OK &&
                      mgmem_domain_collect_v1(ctx.dom_b) == MGMEM_OK &&
                      mgmem_domain_destroy_v1(ctx.dom_b) == MGMEM_OK, "rec destroy db");
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    const uint64_t ep = g_episodes.fetch_add(1, std::memory_order_relaxed) + 1;
    ByteStream bs(data, size);

    const uint8_t mode_byte = bs.u8();
    if ((mode_byte & 0x3fu) == 0x3fu) fuzz_checked_math(bs);
    if ((mode_byte & 0x7fu) == 0x7eu) fuzz_cpp_wrapper(bs);
    if ((ep % 400) == 0) fuzz_releasing_overlap_cycle();

    DomainSlot domains[2];
    alignas(64) unsigned char ext_slab[2048]{};
    const uint64_t runtime_orig = mgmem_runtime_origin_v1();

    for (int di = 0; di < 2; ++di) {
        const uint8_t cfg = bs.u8();
        const bool is_arena = (cfg & 1u) != 0;
        const bool is_custom = (cfg & 2u) != 0;
        mgmem_domain_options_v1 opt{};
        opt.struct_size = sizeof(opt);
        opt.abi_major = MGMEM_ABI_MAJOR;
        opt.abi_minor = MGMEM_ABI_MINOR;
        opt.mode = is_arena ? MGMEM_ARENA : MGMEM_SYSTEM;
        opt.budget_bytes = 64ull + static_cast<uint64_t>(cfg >> 2) * 32ull;
        opt.arena_chunk_bytes = is_arena ? (32ull + static_cast<uint64_t>(bs.u8() & 0x7u) * 32ull) : 0ull;

        mgmem_provider_v1 ptab{};
        if (is_custom) {
            domains[di].prov_ctx = new CustomProviderCtx();
            ptab = domains[di].prov_ctx->table();
            opt.provider = &ptab;
        }
        MGMEM_FUZZ_ASSERT(mgmem_domain_create_v1(&opt, &domains[di].dom) == MGMEM_OK && domains[di].dom,
                          "domain create");
        domains[di].mode = opt.mode;
        domains[di].custom = is_custom;
        if (domains[di].prov_ctx) domains[di].prov_ctx->domain_for_reenter.store(domains[di].dom);
    }

    for (size_t step = 0; step < 32 && !bs.empty(); ++step) {
        const uint8_t raw_op = bs.u8();
        const int di = (raw_op >> 7) & 1;
        auto &ds = domains[di];
        auto &other = domains[1 - di];
        if (!ds.dom) continue;
        const uint8_t op = raw_op & 0x1fu;

        switch (op) {
        case 0:
        case 1:
        case 2: {
            static constexpr uint64_t kAligns[] = {0, 1, 2, 3, 4, 8, 16, 32, 64, 128};
            static constexpr uint64_t kSizes[] = {
                0, 1, 7, 8, 16, 32, 64, 128, 256, 512,
                static_cast<uint64_t>((std::numeric_limits<std::ptrdiff_t>::max)()) + 1ull,
                (std::numeric_limits<uint64_t>::max)()
            };
            const uint8_t sel = bs.u8();
            uint64_t sz = (sel & 0x10u) ? kSizes[static_cast<size_t>(sel & 0xfu) % (sizeof(kSizes) / sizeof(kSizes[0]))]
                                        : (1ull + static_cast<uint64_t>(sel & 0x7fu) * 4ull);
            uint64_t al = kAligns[bs.pick(sizeof(kAligns) / sizeof(kAligns[0]))];
            if (ds.custom && ds.prov_ctx && !ds.poisoned && (bs.u8() & 0xfu) == 0) {
                const uint8_t fk = bs.u8() % 11;
                ProvFault pf = ProvFault::None;
                if (fk == 0) pf = ProvFault::AllocFailClean;
                else if (fk == 1) pf = ProvFault::AllocInvalidStatus;
                else if (fk == 2) pf = ProvFault::AllocThrowClean;
                else if (fk == 3) pf = ProvFault::AllocOkNull;
                else if (fk == 4) pf = ProvFault::AllocMisaligned;
                else if (fk == 5) pf = ProvFault::ReenterBeginClose;
                else if (fk == 6) pf = ProvFault::ReenterSetBudget;
                else if (can_poison_more()) {
                    if (fk == 7) pf = ProvFault::AllocUncertainErr;
                    else if (fk == 8) pf = ProvFault::AllocUncertainThrow;
                    else if (fk == 9) {
                        void *live = nullptr;
                        for (auto &a : other.allocs) if ((a.owner_live || a.readers || a.writer) && a.last_known_ptr) { live = a.last_known_ptr; break; }
                        if (live) { al = 8; sz = 16; ds.prov_ctx->overlap_target.store(live, std::memory_order_release); pf = ProvFault::AllocOverlapLive; }
                    } else { al = 8; sz = 64; pf = ProvFault::AllocOverflowAddr; }
                }
                ds.prov_ctx->fault.store(static_cast<uint8_t>(pf), std::memory_order_release);
            }
            mgmem_handle_v1 h{};
            const mgmem_status st = mgmem_allocate_v1(ds.dom, sz, al, &h);
            if (ds.prov_ctx) ds.prov_ctx->fault.store(0, std::memory_order_release);
            if (st == MGMEM_OK) {
                if (ds.allocs.size() < 20) ds.allocs.push_back({h, sz, true, false, false, 0, nullptr, 0, false});
                else if (mgmem_release_v1(ds.dom, h) == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
            } else {
                MGMEM_FUZZ_ASSERT(h.id == 0 && h.domain_id == 0 && h.runtime_origin == 0, "nonzero failed handle");
            }
            break;
        }
        case 3:
        case 4:
        case 5:
        case 6: {
            const uint8_t flavor = bs.u8();
            const bool use_checked = (flavor & 1u) != 0;
            const bool use_arena_api = (flavor & 2u) != 0;
            const uint8_t scen = (flavor >> 2) & 0xfu;
            auto *ectx = new ExternalCtx();
            ectx->domain_for_reenter.store(ds.dom);

            const size_t slot = bs.pick(28);
            const void *ptr = ext_slab + slot * 64;
            uint64_t cap = 64, align = 8;
            uint64_t ext_id = g_next_ext_id.fetch_add(1, std::memory_order_relaxed);
            uint32_t access = bs.bit() ? MGMEM_WRITE : MGMEM_READ;
            uint64_t origin = runtime_orig;

            if (scen == 1) { ptr = ext_slab + slot * 64 + (bs.u8() % 3) * 16; cap = 32 + (bs.u8() % 3) * 32; }
            else if (scen == 2) {
                for (auto &a : other.allocs) if (a.owner_live && a.last_known_ptr) { ptr = a.last_known_ptr; cap = 8; align = 1; break; }
            } else if (scen == 3) {
                for (auto &a : other.allocs) if (a.external && (a.owner_live || a.readers || a.writer)) { ext_id = a.external_id; break; }
            } else if (scen == 4) {
                const uint64_t th = (0x55ULL << 56) | (g_fib_seq.fetch_add(1, std::memory_order_relaxed) & 0x00ffffffffffffffULL);
                ext_id = th * kFibInv;
                if (ext_id == 0) ext_id = 1;
            } else if (scen == 5) {
                ptr = reinterpret_cast<const void *>((std::numeric_limits<uintptr_t>::max)() - 15u);
                cap = 32; align = 1;
            } else if (scen == 6) {
                cap = static_cast<uint64_t>((std::numeric_limits<std::ptrdiff_t>::max)()) + 1ull;
            } else if (scen == 7) {
                const uint8_t rf = bs.u8() % 4;
                if (rf == 0) ectx->retain_fault.store(static_cast<uint8_t>(ExtFault::RetainBusy));
                else if (rf == 1) ectx->retain_fault.store(static_cast<uint8_t>(ExtFault::RetainInvalidStatus));
                else if (rf == 2) ectx->retain_fault.store(static_cast<uint8_t>(ExtFault::RetainReenterClose));
                else if (can_poison_more()) ectx->retain_fault.store(static_cast<uint8_t>(ExtFault::RetainThrow));
            } else if (scen == 8 && can_poison_more()) {
                ectx->release_fault.store(static_cast<uint8_t>(
                    use_checked ? (bs.bit() ? ExtFault::ReleaseCheckedBusy : ExtFault::ReleaseCheckedThrow)
                                : ExtFault::ReleaseThrow));
            } else if (scen == 9) {
                origin ^= 1ull;
            }

            mgmem_handle_v1 h{};
            mgmem_status st = MGMEM_INVALID_ARGUMENT;
            if (use_checked) {
                mgmem_external_buffer_checked_v1 desc{};
                desc.struct_size = sizeof(desc); desc.abi_major = MGMEM_ABI_MAJOR; desc.abi_minor = MGMEM_ABI_MINOR;
                desc.data = ptr; desc.capacity_bytes = cap; desc.alignment = align; desc.external_id = ext_id;
                desc.access = access; desc.context = ectx; desc.retain = ExternalCtx::cb_retain;
                desc.release_checked = ExternalCtx::cb_release_checked; desc.managing_runtime_origin = origin;
                st = use_arena_api ? mgmem_import_external_arena_checked_v1(ds.dom, &desc, &h)
                                   : mgmem_import_external_checked_v1(ds.dom, &desc, &h);
            } else {
                mgmem_external_buffer_v1 desc{};
                desc.struct_size = sizeof(desc); desc.abi_major = MGMEM_ABI_MAJOR; desc.abi_minor = MGMEM_ABI_MINOR;
                desc.data = ptr; desc.capacity_bytes = cap; desc.alignment = align; desc.external_id = ext_id;
                desc.access = access; desc.context = ectx; desc.retain = ExternalCtx::cb_retain;
                desc.release = ExternalCtx::cb_release; desc.managing_runtime_origin = origin;
                st = use_arena_api ? mgmem_import_external_arena_v1(ds.dom, &desc, &h)
                                   : mgmem_import_external_v1(ds.dom, &desc, &h);
            }
            if (st == MGMEM_OK) {
                MGMEM_FUZZ_ASSERT(ectx->retained.load() == 1, "import ok ref!=1");
                ds.ext_ctxs.push_back(ectx);
                if (ds.allocs.size() < 20) {
                    ds.allocs.push_back({h, cap, true, true, access == MGMEM_READ, ext_id,
                                         const_cast<void *>(ptr), 0, false});
                } else if (mgmem_release_v1(ds.dom, h) == MGMEM_PROVIDER_ERROR) {
                    ds.poisoned = true;
                }
            } else if (ectx->poisoned) {
                ds.poisoned = true;
                ds.ext_ctxs.push_back(ectx);
            } else {
                MGMEM_FUZZ_ASSERT(ectx->retained.load() == 0, "failed import leaked retain");
                delete ectx;
            }
            break;
        }
        case 7:
        case 8: {
            static constexpr uint64_t kBudgets[] = {0, 1, 16, 64, 256, 1024, (std::numeric_limits<uint64_t>::max)()};
            (void)mgmem_domain_set_budget_v1(ds.dom, kBudgets[bs.pick(sizeof(kBudgets) / sizeof(kBudgets[0]))]);
            break;
        }
        case 9:
        case 10:
        case 11: {
            if (ds.allocs.empty()) break;
            const size_t idx = bs.pick(ds.allocs.size());
            auto &a = ds.allocs[idx];
            const uint8_t bcfg = bs.u8();
            const uint32_t access = (bcfg & 3u) == 0 ? MGMEM_WRITE : MGMEM_READ;
            uint64_t off = 0, len = a.bytes;
            const uint8_t rk = (bcfg >> 2) & 7u;
            if (rk == 1 && a.bytes > 1) { off = 1; len = a.bytes - 1; }
            else if (rk == 2) { off = a.bytes; len = 1; }
            else if (rk == 3) { off = (std::numeric_limits<uint64_t>::max)() - 4; len = 16; }
            mgmem_borrow_v1 bv{};
            const mgmem_status st = mgmem_borrow_acquire_v1(ds.dom, a.handle, off, len, access, &bv);
            if (st == MGMEM_OK) {
                MGMEM_FUZZ_ASSERT(a.owner_live && bv.data != nullptr && bv.length == len, "bad borrow");
                if (access == MGMEM_WRITE) {
                    MGMEM_FUZZ_ASSERT(!a.writer && a.readers == 0 && !a.read_only, "write conflict");
                    a.writer = true;
                    std::memset(bv.data, 0x3c, static_cast<size_t>(std::min<uint64_t>(len, 64)));
                } else {
                    MGMEM_FUZZ_ASSERT(!a.writer, "read while writer active");
                    ++a.readers;
                }
                if (off == 0) a.last_known_ptr = bv.data;
                if (ds.leases.size() < 24) ds.leases.push_back({bv, idx, access == MGMEM_WRITE, true});
                else {
                    const mgmem_status r = mgmem_borrow_release_v1(ds.dom, bv.lease);
                    if (access == MGMEM_WRITE) a.writer = false;
                    else --a.readers;
                    if (r == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
                }
            }
            break;
        }
        case 12:
        case 13: {
            if (ds.leases.empty()) break;
            auto &l = ds.leases[bs.pick(ds.leases.size())];
            const bool was_live = l.live;
            const mgmem_status st = mgmem_borrow_release_v1(ds.dom, l.borrow.lease);
            if (!was_live) MGMEM_FUZZ_ASSERT(st == MGMEM_STALE_HANDLE, "double borrow rel");
            else {
                l.live = false;
                auto &a = ds.allocs[l.alloc_idx];
                if (l.writer) a.writer = false;
                else --a.readers;
                if (st == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
                else MGMEM_FUZZ_ASSERT(st == MGMEM_OK, "live borrow rel=%u", st);
            }
            break;
        }
        case 14:
        case 15: {
            if (ds.allocs.empty()) break;
            auto &a = ds.allocs[bs.pick(ds.allocs.size())];
            const bool was_live = a.owner_live;
            if (ds.custom && ds.prov_ctx && !ds.poisoned && can_poison_more() && (bs.u8() & 0x3fu) == 0)
                ds.prov_ctx->fault.store(static_cast<uint8_t>(ProvFault::DeallocThrow), std::memory_order_release);
            const mgmem_status st = mgmem_release_v1(ds.dom, a.handle);
            if (ds.prov_ctx) ds.prov_ctx->fault.store(0, std::memory_order_release);
            if (!was_live) MGMEM_FUZZ_ASSERT(st == MGMEM_STALE_HANDLE, "double owner rel");
            else {
                a.owner_live = false;
                if (st == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
                else MGMEM_FUZZ_ASSERT(st == MGMEM_OK, "live owner rel=%u", st);
            }
            break;
        }
        case 16:
            (void)mgmem_arena_reset_v1(ds.dom);
            break;
        case 17:
            if (mgmem_domain_trim_v1(ds.dom) == MGMEM_PROVIDER_ERROR) ds.poisoned = true;
            break;
        case 18: {
            const uint8_t sub = bs.u8() % 4;
            if (sub == 0) (void)mgmem_domain_begin_close_v1(ds.dom);
            else if (sub == 1) { if (mgmem_domain_collect_v1(ds.dom) == MGMEM_PROVIDER_ERROR) ds.poisoned = true; }
            else if (sub == 2) (void)mgmem_domain_drain_v1(ds.dom, bs.bit() ? 0ull : (std::numeric_limits<uint64_t>::max)());
            else {
                if (mgmem_domain_destroy_v1(ds.dom) == MGMEM_OK) {
                    ds.dom = nullptr;
                    delete ds.prov_ctx; ds.prov_ctx = nullptr;
                    for (auto *ec : ds.ext_ctxs) delete ec;
                    ds.ext_ctxs.clear(); ds.allocs.clear(); ds.leases.clear();
                }
            }
            break;
        }
        default:
            check_snapshot_invariants(ds);
            break;
        }
    }

    for (int di = 0; di < 2; ++di) cleanup_domain_slot(domains[di]);
    return 0;
}

#if !defined(MGMEM_FUZZ_USE_LIBFUZZER)
int main(int argc, char **argv) {
    const std::vector<std::vector<uint8_t>> seeds = {
        {0x00, 0x00, 0x03, 0x00, 0x01, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x0e, 0x00, 0x0c, 0x00, 0x12, 0x00},
        {0x3f, 0x01, 0x03, 0x03, 0x00, 0x04, 0x10, 0x07, 0x00, 0x00, 0x05, 0x08, 0x10, 0x11, 0x12, 0x01, 0x12, 0x03},
        {0x7e, 0x02, 0x03, 0x03, 0x10, 0x04, 0x14, 0x05, 0x09, 0x02, 0x0e, 0x00, 0x0c, 0x00, 0x12, 0x02},
    };
    return mgmem_fuzz::run_standalone("fuzz_core_lifecycle", argc, argv, seeds, 20000, 256);
}
#endif
