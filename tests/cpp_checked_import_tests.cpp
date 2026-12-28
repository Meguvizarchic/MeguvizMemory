// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/memory.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <thread>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #value); std::abort(); } } while (false)

namespace {
struct Origin {
    alignas(64) unsigned char bytes[64]{};
    std::atomic<int> retains{0}, releases{0};
    std::atomic<mgmem_status> retain_status{MGMEM_OK}, release_status{MGMEM_OK};
    std::mutex mutex;
    std::condition_variable changed;
    bool block = false, entered = false, proceed = false;

    static mgmem_status retain(void *opaque) {
        auto &self = *static_cast<Origin *>(opaque);
        ++self.retains;
        std::unique_lock<std::mutex> lock(self.mutex);
        if (self.block) {
            self.entered = true;
            self.changed.notify_all();
            self.changed.wait(lock, [&] { return self.proceed; });
        }
        return self.retain_status.load();
    }
    static mgmem_status release(void *opaque) {
        auto &self = *static_cast<Origin *>(opaque);
        ++self.releases;
        return self.release_status.load();
    }
    mgmem_external_buffer_checked_v1 descriptor(uint64_t id) {
        return {sizeof(mgmem_external_buffer_checked_v1), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0,
                bytes, sizeof(bytes), 64, id, MGMEM_READ, 0, this,
                retain, release, mgmem_runtime_origin_v1()};
    }
};

mgmem_domain_options_v1 options() {
    mgmem_domain_options_v1 value{};
    value.struct_size = sizeof(value);
    value.abi_major = MGMEM_ABI_MAJOR;
    value.abi_minor = MGMEM_ABI_MINOR;
    value.mode = MGMEM_SYSTEM;
    value.budget_bytes = 1024;
    return value;
}

void assert_quarantine(mgmem::domain &domain, uint64_t expected_bytes) {
    CHECK(domain.quarantined());
    mgmem_import_snapshot_v1 imports{};
    CHECK(domain.import_snapshot(imports) == MGMEM_OK);
    CHECK(imports.poisoned == 1 && imports.external_backing_bytes == expected_bytes);
    const auto observed = domain.observe();
    CHECK(observed.ok() && observed.quarantined && observed.imports.poisoned == 1);
    CHECK(observed.imports.external_backing_bytes == expected_bytes);
    mgmem::owned_allocation denied;
    CHECK(domain.allocate(1, 1, denied) == MGMEM_PROVIDER_ERROR && !denied);
    unsigned scoped_calls = 0;
    CHECK(domain.with_allocation(1, [&](void *, uint64_t) { ++scoped_calls; }) == MGMEM_PROVIDER_ERROR);
    CHECK(scoped_calls == 0);
    CHECK(domain.set_budget(1) == MGMEM_PROVIDER_ERROR);
    CHECK(domain.begin_close() == MGMEM_OK);
    CHECK(domain.collect() == MGMEM_PROVIDER_ERROR);
    CHECK(domain.drain(0) == MGMEM_PROVIDER_ERROR);
}

void normal_and_failed_retain() {
    Origin origin;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
    mgmem::owned_allocation allocation;
    auto input = origin.descriptor(1001);
    origin.retain_status = MGMEM_PROVIDER_ERROR;
    CHECK(domain.import_external_checked(input, allocation) == MGMEM_PROVIDER_ERROR);
    CHECK(!allocation && !domain.quarantined() && origin.releases == 0);
    origin.retain_status = MGMEM_OK;
    CHECK(domain.import_external_checked(input, allocation) == MGMEM_OK);
    CHECK(domain.import_external_checked(input, allocation) == MGMEM_INVALID_ARGUMENT && allocation);
    mgmem::borrow view;
    CHECK(allocation.acquire_borrow(0, 64, MGMEM_READ, view) == MGMEM_OK);
    CHECK(!view.write_data());
    CHECK(allocation.release() == MGMEM_OK);
    CHECK(domain.begin_close() == MGMEM_OK && domain.collect() == MGMEM_BUSY);
    CHECK(view.release() == MGMEM_OK && origin.releases == 1);
    CHECK(domain.collect() == MGMEM_OK && domain.drain(0) == MGMEM_OK);
    CHECK(!domain.quarantined());
}

void owner_failure() {
    static Origin origin;
    origin.release_status = MGMEM_BUSY;
    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
        mgmem::owned_allocation allocation;
        auto input = origin.descriptor(1002);
        CHECK(domain.import_external_checked(input, allocation) == MGMEM_OK);
        CHECK(allocation.release() == MGMEM_PROVIDER_ERROR && !allocation);
        CHECK(allocation.release() == MGMEM_OK && origin.releases == 1);
        assert_quarantine(domain, 64);
    }
    CHECK(origin.releases == 1); // domain destructor did not retry or terminate
}

void borrow_failure() {
    static Origin origin;
    origin.release_status = MGMEM_BUSY;
    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
        mgmem::owned_allocation allocation;
        auto input = origin.descriptor(1003);
        CHECK(domain.import_external_checked(input, allocation) == MGMEM_OK);
        mgmem::borrow view;
        CHECK(allocation.acquire_borrow(0, 64, MGMEM_READ, view) == MGMEM_OK);
        CHECK(allocation.release() == MGMEM_OK && origin.releases == 0);
        CHECK(view.release() == MGMEM_PROVIDER_ERROR && !view);
        CHECK(view.release() == MGMEM_OK && origin.releases == 1);
        assert_quarantine(domain, 64);
    }
    CHECK(origin.releases == 1);
}

void destructor_failure() {
    static Origin origin;
    origin.release_status = MGMEM_BUSY;
    {
        mgmem::owned_allocation escaped;
        {
            mgmem::domain domain;
            CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
            auto input = origin.descriptor(1004);
            CHECK(domain.import_external_checked(input, escaped) == MGMEM_OK);
        }
        // The last wrapper destructor must neither retry nor terminate.
    }
    CHECK(origin.releases == 1);
}

void borrow_destructor_failure() {
    static Origin origin;
    origin.release_status = MGMEM_BUSY;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
    mgmem::owned_allocation allocation;
    auto input = origin.descriptor(1008);
    CHECK(domain.import_external_checked(input, allocation) == MGMEM_OK);
    {
        mgmem::borrow view;
        CHECK(allocation.acquire_borrow(0, 64, MGMEM_READ, view) == MGMEM_OK);
        CHECK(allocation.release() == MGMEM_OK);
        // The automatic last-lease failure becomes visible through domain.
    }
    CHECK(origin.releases == 1);
    assert_quarantine(domain, 64);
}

void move_assignment_failure() {
    static Origin first, second, third, fourth;
    first.release_status = MGMEM_BUSY;
    third.release_status = MGMEM_BUSY;
    mgmem::domain a, b, c, d;
    CHECK(mgmem::domain::create(options(), a) == MGMEM_OK);
    CHECK(mgmem::domain::create(options(), b) == MGMEM_OK);
    CHECK(mgmem::domain::create(options(), c) == MGMEM_OK);
    CHECK(mgmem::domain::create(options(), d) == MGMEM_OK);
    mgmem::owned_allocation first_owner, second_owner, third_owner, fourth_owner;
    auto first_input = first.descriptor(1009), second_input = second.descriptor(1010);
    auto third_input = third.descriptor(1014), fourth_input = fourth.descriptor(1015);
    CHECK(a.import_external_checked(first_input, first_owner) == MGMEM_OK);
    CHECK(b.import_external_checked(second_input, second_owner) == MGMEM_OK);
    first_owner = std::move(second_owner);
    CHECK(first_owner && !second_owner && first.releases == 1 && a.quarantined());
    CHECK(first_owner.release() == MGMEM_OK && second.releases == 1 && !b.quarantined());
    assert_quarantine(a, 64);
    CHECK(b.begin_close() == MGMEM_OK && b.collect() == MGMEM_OK && b.drain(0) == MGMEM_OK);
    CHECK(c.import_external_checked(third_input, third_owner) == MGMEM_OK);
    CHECK(d.import_external_checked(fourth_input, fourth_owner) == MGMEM_OK);
    mgmem::borrow third_view, fourth_view;
    CHECK(third_owner.acquire_borrow(0, 64, MGMEM_READ, third_view) == MGMEM_OK);
    CHECK(fourth_owner.acquire_borrow(0, 64, MGMEM_READ, fourth_view) == MGMEM_OK);
    CHECK(third_owner.release() == MGMEM_OK && third.releases == 0);
    CHECK(fourth_owner.release() == MGMEM_OK && fourth.releases == 0);
    third_view = std::move(fourth_view);
    CHECK(third_view && !fourth_view && third.releases == 1 && c.quarantined());
    CHECK(third_view.release() == MGMEM_OK && fourth.releases == 1 && !d.quarantined());
    assert_quarantine(c, 64);
    CHECK(d.begin_close() == MGMEM_OK && d.collect() == MGMEM_OK && d.drain(0) == MGMEM_OK);
}

void rollback_failure() {
    static Origin origin;
    origin.block = true;
    origin.release_status = MGMEM_BUSY;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
    mgmem::owned_allocation allocation;
    auto input = origin.descriptor(1005);
    mgmem_status result = MGMEM_OK;
    std::thread worker([&] { result = domain.import_external_checked(input, allocation); });
    {
        std::unique_lock<std::mutex> lock(origin.mutex);
        origin.changed.wait(lock, [&] { return origin.entered; });
    }
    CHECK(domain.begin_close() == MGMEM_OK && domain.collect() == MGMEM_BUSY);
    {
        std::lock_guard<std::mutex> lock(origin.mutex);
        origin.proceed = true;
    }
    origin.changed.notify_all();
    worker.join();
    CHECK(result == MGMEM_PROVIDER_ERROR && !allocation && origin.releases == 1);
    assert_quarantine(domain, 64);
}

void concurrent_releases() {
    static Origin first, second;
    first.release_status = second.release_status = MGMEM_BUSY;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(options(), domain) == MGMEM_OK);
    mgmem::owned_allocation first_owner, second_owner;
    auto a = first.descriptor(1006), b = second.descriptor(1007);
    CHECK(domain.import_external_checked(a, first_owner) == MGMEM_OK);
    CHECK(domain.import_external_checked(b, second_owner) == MGMEM_OK);
    std::atomic<unsigned> failures{0};
    std::thread x([owner = std::move(first_owner), &failures]() mutable {
        if (owner.release() == MGMEM_PROVIDER_ERROR && !owner) ++failures;
    });
    std::thread y([owner = std::move(second_owner), &failures]() mutable {
        if (owner.release() == MGMEM_PROVIDER_ERROR && !owner) ++failures;
    });
    x.join(); y.join();
    CHECK(failures == 2 && first.releases == 1 && second.releases == 1);
    assert_quarantine(domain, 128);
}

void arena_normal() {
    Origin origin, plain;
    auto config = options(); config.mode = MGMEM_ARENA; config.arena_chunk_bytes = 128;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(config, domain) == MGMEM_OK);
    auto input = origin.descriptor(1011);
    mgmem::owned_allocation imported, workspace, plain_owner;
    CHECK(domain.import_external_arena_checked(input, imported) == MGMEM_OK);
    mgmem_external_buffer_v1 plain_input{sizeof(mgmem_external_buffer_v1), MGMEM_ABI_MAJOR,
        MGMEM_ABI_MINOR, 0, plain.bytes, sizeof(plain.bytes), 64, 1013, MGMEM_READ, 0,
        &plain, Origin::retain, [](void *p) { (void)Origin::release(p); }, mgmem_runtime_origin_v1()};
    CHECK(domain.import_external_arena(plain_input, plain_owner) == MGMEM_OK);
    CHECK(plain_owner.release() == MGMEM_OK && plain.releases == 1);
    CHECK(domain.allocate(64, 16, workspace) == MGMEM_OK);
    mgmem::borrow input_view, workspace_view, denied_write;
    CHECK(imported.acquire_borrow(0, 64, MGMEM_WRITE, denied_write) == MGMEM_UNSUPPORTED && !denied_write);
    CHECK(imported.acquire_borrow(0, 64, MGMEM_READ, input_view) == MGMEM_OK);
    CHECK(workspace.acquire_borrow(0, 64, MGMEM_WRITE, workspace_view) == MGMEM_OK);
    CHECK(input_view.data() == origin.bytes && workspace_view.write_data() != origin.bytes);
    CHECK(imported.release() == MGMEM_OK && workspace.release() == MGMEM_OK);
    CHECK(domain.begin_close() == MGMEM_OK && domain.collect() == MGMEM_BUSY);
    CHECK(input_view.release() == MGMEM_OK && origin.releases == 1);
    CHECK(workspace_view.release() == MGMEM_OK);
    CHECK(domain.collect() == MGMEM_OK && domain.drain(0) == MGMEM_OK);
    mgmem_snapshot_v1 snapshot{};
    CHECK(domain.snapshot(snapshot) == MGMEM_OK && snapshot.backing_bytes == 0);
}

void arena_failure() {
    static Origin origin;
    origin.release_status = MGMEM_BUSY;
    auto config = options(); config.mode = MGMEM_ARENA; config.arena_chunk_bytes = 128;
    mgmem::domain domain;
    CHECK(mgmem::domain::create(config, domain) == MGMEM_OK);
    mgmem::owned_allocation owner;
    auto input = origin.descriptor(1012);
    CHECK(domain.import_external_arena_checked(input, owner) == MGMEM_OK);
    mgmem::borrow view;
    CHECK(owner.acquire_borrow(0, 64, MGMEM_READ, view) == MGMEM_OK);
    CHECK(owner.release() == MGMEM_OK && origin.releases == 0);
    CHECK(view.release() == MGMEM_PROVIDER_ERROR && !view && origin.releases == 1);
    assert_quarantine(domain, 64);
}

void scoped_normal() {
    for (const auto mode : {MGMEM_SYSTEM, MGMEM_ARENA}) {
        Origin origin;
        auto config = options(); config.mode = mode; config.arena_chunk_bytes = 128;
        mgmem::domain domain;
        CHECK(mgmem::domain::create(config, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        auto input = origin.descriptor(1021 + mode);
        CHECK((mode == MGMEM_ARENA ? domain.import_external_arena_checked(input, owner) :
               domain.import_external_checked(input, owner)) == MGMEM_OK);
        unsigned calls = 0;
        CHECK(owner.with_write([&](void *, uint64_t) { ++calls; }) == MGMEM_UNSUPPORTED);
        CHECK(calls == 0);
        CHECK(owner.with_read(4, 16, [&](const void *data, uint64_t length) -> mgmem_status {
            ++calls;
            CHECK(data == origin.bytes + 4 && length == 16);
            return MGMEM_BUSY;
        }) == MGMEM_BUSY && calls == 1);
        struct CallbackError {} marker;
        bool caught = false;
        try {
            (void)owner.with_read([&](const void *, uint64_t) { throw &marker; });
        } catch (CallbackError *error) { caught = error == &marker; }
        CHECK(caught && origin.releases == 0);
        mgmem_snapshot_v1 state{};
        CHECK(domain.snapshot(state) == MGMEM_OK && state.active_leases == 0);
        CHECK(owner.with_read([&](const void *data, uint64_t length) {
            CHECK(owner.release() == MGMEM_OK && !owner);
            CHECK(data == origin.bytes && length == sizeof(origin.bytes) && origin.releases == 0);
        }) == MGMEM_OK);
        CHECK(origin.releases == 1 && !domain.quarantined());
        CHECK(domain.snapshot(state) == MGMEM_OK && state.active_leases == 0 && state.active_allocations == 0);
        CHECK(domain.begin_close() == MGMEM_OK && domain.collect() == MGMEM_OK && domain.drain(0) == MGMEM_OK);
    }
}

void scoped_failure() {
    // These origins outlive the deliberately quarantined native domains.
    static Origin origins[6];
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        auto &origin = origins[scenario];
        origin.release_status = MGMEM_BUSY;
        const auto mode = scenario < 3 ? MGMEM_SYSTEM : MGMEM_ARENA;
        auto config = options(); config.mode = mode; config.arena_chunk_bytes = 128;
        {
            mgmem::domain domain;
            CHECK(mgmem::domain::create(config, domain) == MGMEM_OK);
            mgmem::owned_allocation owner;
            auto input = origin.descriptor(1030 + scenario);
            if (scenario % 3 == 1) input.access = MGMEM_WRITE;
            CHECK((mode == MGMEM_ARENA ? domain.import_external_arena_checked(input, owner) :
                   domain.import_external_checked(input, owner)) == MGMEM_OK);
            if (scenario % 3 == 0) {
                CHECK(owner.with_read([&](const void *, uint64_t) -> mgmem_status {
                    CHECK(owner.release() == MGMEM_OK && origin.releases == 0);
                    return MGMEM_TIMEOUT;
                }) == MGMEM_PROVIDER_ERROR); // Final cleanup error wins over body status.
            } else if (scenario % 3 == 1) {
                CHECK(owner.with_write([&](void *data, uint64_t length) {
                    CHECK(owner.release() == MGMEM_OK && origin.releases == 0);
                    std::memset(data, 0x4d, static_cast<size_t>(length));
                }) == MGMEM_PROVIDER_ERROR);
            } else {
                struct CallbackError {} marker;
                bool caught = false;
                try {
                    (void)owner.with_read([&](const void *, uint64_t) {
                        CHECK(owner.release() == MGMEM_OK && origin.releases == 0);
                        throw &marker;
                    });
                } catch (CallbackError *error) { caught = error == &marker; }
                CHECK(caught); // Exception remains observable; cleanup quarantines.
            }
            CHECK(!owner && origin.releases == 1);
            CHECK(owner.release() == MGMEM_OK && origin.releases == 1);
            assert_quarantine(domain, 64);
        }
        CHECK(origin.releases == 1); // Neither the local borrow nor domain retries.
    }
}
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!std::strcmp(argv[1], "normal")) normal_and_failed_retain();
    else if (!std::strcmp(argv[1], "owner-failure")) owner_failure();
    else if (!std::strcmp(argv[1], "borrow-failure")) borrow_failure();
    else if (!std::strcmp(argv[1], "destructor-failure")) destructor_failure();
    else if (!std::strcmp(argv[1], "borrow-destructor")) borrow_destructor_failure();
    else if (!std::strcmp(argv[1], "move-assignment")) move_assignment_failure();
    else if (!std::strcmp(argv[1], "rollback-failure")) rollback_failure();
    else if (!std::strcmp(argv[1], "concurrent")) concurrent_releases();
    else if (!std::strcmp(argv[1], "arena-normal")) arena_normal();
    else if (!std::strcmp(argv[1], "arena-failure")) arena_failure();
    else if (!std::strcmp(argv[1], "scoped-normal")) scoped_normal();
    else if (!std::strcmp(argv[1], "scoped-failure")) scoped_failure();
    else return 2;
    std::printf("{\"suite\":\"cpp-checked-import\",\"case\":\"%s\",\"status\":\"PASS\"}\n", argv[1]);
    std::fflush(stdout);
    // Uncertain resources intentionally remain quarantined; an isolated
    // process exits without claiming successful release or leak freedom.
    if (std::strcmp(argv[1], "normal") && std::strcmp(argv[1], "arena-normal") &&
        std::strcmp(argv[1], "scoped-normal")) std::_Exit(0);
    return 0;
}
