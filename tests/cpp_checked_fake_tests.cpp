// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/memory.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #value); std::abort(); } } while (false)

// A controlled fake ABI exposes a failure before handle consumption.  The
// wrapper must not assume that PROVIDER_ERROR proves consumption or retry it.
struct mgmem_domain { bool closed = false; };
namespace {
mgmem_domain *allocated = nullptr;
uint64_t fake_capabilities = MGMEM_CAP_CHECKED_EXTERNAL_RELEASE;
bool create_null_native = false;
uint32_t import_snapshot_size = sizeof(mgmem_import_snapshot_v1);
uint32_t import_snapshot_major = MGMEM_ABI_MAJOR;
mgmem_status owner_result = MGMEM_OK, lease_result = MGMEM_OK;
mgmem_status import_result = MGMEM_OK, snapshot_result = MGMEM_OK;
mgmem_status domain_snapshot_result = MGMEM_OK;
mgmem_status allocate_result = MGMEM_OK, acquire_result = MGMEM_OK;
uint64_t pending_import_bytes = 0;
unsigned owner_calls = 0, lease_calls = 0, destroy_calls = 0, import_calls = 0;
bool owner_live = false, lease_live = false;
unsigned char data[8]{};
}

extern "C" {
uint64_t mgmem_capabilities_v1() { return fake_capabilities; }
mgmem_status mgmem_domain_create_v1(const mgmem_domain_options_v1 *, mgmem_domain **out) {
    if (create_null_native) { *out = nullptr; return MGMEM_OK; }
    allocated = new mgmem_domain{}; *out = allocated; return MGMEM_OK;
}
mgmem_status mgmem_allocate_v1(mgmem_domain *, uint64_t, uint64_t, mgmem_handle_v1 *out) {
    *out = {};
    if (allocate_result != MGMEM_OK) return allocate_result;
    owner_live = true; *out = {1, 1, 1}; return MGMEM_OK;
}
mgmem_status mgmem_import_external_checked_v1(mgmem_domain *, const mgmem_external_buffer_checked_v1 *, mgmem_handle_v1 *out) {
    ++import_calls;
    if (import_result != MGMEM_OK) { *out = {}; return import_result; }
    owner_live = true; *out = {1, 1, 1}; return MGMEM_OK;
}
mgmem_status mgmem_domain_import_snapshot_v1(mgmem_domain *, mgmem_import_snapshot_v1 *out, uint32_t) {
    if (snapshot_result != MGMEM_OK) return snapshot_result;
    *out = {};
    out->struct_size = import_snapshot_size;
    out->abi_major = import_snapshot_major;
    out->abi_minor = MGMEM_ABI_MINOR;
    out->pending_import_bytes = pending_import_bytes;
    return MGMEM_OK;
}
mgmem_status mgmem_domain_snapshot_v1(mgmem_domain *, mgmem_snapshot_v1 *out, uint32_t) {
    if (domain_snapshot_result != MGMEM_OK) return domain_snapshot_result;
    *out = {};
    out->struct_size = sizeof(*out);
    out->abi_major = MGMEM_ABI_MAJOR;
    out->abi_minor = MGMEM_ABI_MINOR;
    out->domain_id = 1;
    return MGMEM_OK;
}
mgmem_status mgmem_release_v1(mgmem_domain *, mgmem_handle_v1) {
    ++owner_calls;
    if (owner_result == MGMEM_OK) owner_live = false;
    return owner_result;
}
mgmem_status mgmem_borrow_acquire_v1(mgmem_domain *, mgmem_handle_v1, uint64_t offset, uint64_t length,
                                      uint32_t, mgmem_borrow_v1 *out) {
    *out = {};
    if (acquire_result != MGMEM_OK) return acquire_result;
    if (offset > sizeof(data) || length == 0 || length > sizeof(data) - offset) return MGMEM_INVALID_ARGUMENT;
    lease_live = true; *out = {{1, 2, 1}, data + offset, length}; return MGMEM_OK;
}
mgmem_status mgmem_borrow_release_v1(mgmem_domain *, mgmem_handle_v1) {
    ++lease_calls;
    if (lease_result == MGMEM_OK) lease_live = false;
    return lease_result;
}
mgmem_status mgmem_domain_begin_close_v1(mgmem_domain *domain) { domain->closed = true; return MGMEM_OK; }
mgmem_status mgmem_domain_collect_v1(mgmem_domain *) { return MGMEM_OK; }
mgmem_status mgmem_domain_drain_v1(mgmem_domain *, uint64_t) { return MGMEM_OK; }
mgmem_status mgmem_domain_destroy_v1(mgmem_domain *domain) {
    ++destroy_calls; delete domain; allocated = nullptr; return MGMEM_OK;
}
}

int main(int argc, char **argv) {
    mgmem_domain_options_v1 options{};
    mgmem_external_buffer_checked_v1 input{};
    input.capacity_bytes = sizeof(data);

    if (argc == 2 && !std::strcmp(argv[1], "--scoped-failstop")) {
        // An unexpected unconsumed cleanup error must terminate after one call,
        // without a destructor attempting the same native release again.
        std::set_terminate([] {
            const bool once = lease_calls == 1 && owner_calls == 0 && lease_live && owner_live;
            std::_Exit(once ? 0 : 91);
        });
        mgmem::domain domain;
        CHECK(mgmem::domain::create_system(64, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.allocate(sizeof(data), owner) == MGMEM_OK);
        lease_result = MGMEM_BUSY;
        (void)owner.with_read([](const void *, uint64_t) {});
        return 92;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--scoped-checked-busy")) {
        // Even on a checked import, a non-PROVIDER_ERROR cleanup failure must
        // fail-stop after one attempt rather than silently quarantining.
        std::set_terminate([] {
            const bool once = lease_calls == 1 && owner_calls == 0 && lease_live && owner_live;
            std::_Exit(once ? 0 : 93);
        });
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.import_external_checked(input, owner) == MGMEM_OK);
        lease_result = MGMEM_BUSY;
        (void)owner.with_read([](const void *, uint64_t) {});
        return 94;
    }
    if (argc != 1) return 2;

    {
        mgmem::domain domain;
        create_null_native = true;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_PROVIDER_ERROR && !domain);
        create_null_native = false;
    }
    CHECK(destroy_calls == 0 && allocated == nullptr);

    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        fake_capabilities = 0;
        const auto prior_imports = import_calls;
        CHECK(domain.import_external_checked(input, owner) == MGMEM_UNSUPPORTED && !owner);
        CHECK(import_calls == prior_imports && !domain.quarantined());
        fake_capabilities = MGMEM_CAP_CHECKED_EXTERNAL_RELEASE;
    }
    CHECK(destroy_calls == 1 && allocated == nullptr);

    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.import_external_checked(input, owner) == MGMEM_OK);
        owner_result = MGMEM_BUSY;
        CHECK(owner.release() == MGMEM_BUSY && owner && !domain.quarantined());
        owner_result = MGMEM_OK;
        CHECK(owner.release() == MGMEM_OK && !owner && owner_calls == 2);
    }
    CHECK(destroy_calls == 2 && allocated == nullptr);

    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.import_external_checked(input, owner) == MGMEM_OK);
        owner_result = MGMEM_PROVIDER_ERROR; // fake did not consume owner
        const auto prior = owner_calls;
        CHECK(owner.release() == MGMEM_PROVIDER_ERROR && !owner && domain.quarantined());
        CHECK(owner.release() == MGMEM_OK && owner_calls == prior + 1 && owner_live);
        CHECK(domain.collect() == MGMEM_PROVIDER_ERROR);
    }
    CHECK(destroy_calls == 2 && allocated != nullptr && owner_live);
    delete allocated; allocated = nullptr; owner_live = false; owner_result = MGMEM_OK;

    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.import_external_checked(input, owner) == MGMEM_OK);
        mgmem::borrow lease;
        CHECK(owner.acquire_borrow(0, sizeof(data), MGMEM_READ, lease) == MGMEM_OK);
        CHECK(owner.release() == MGMEM_OK);
        lease_result = MGMEM_PROVIDER_ERROR; // fake did not consume lease
        CHECK(lease.release() == MGMEM_PROVIDER_ERROR && !lease && domain.quarantined());
        CHECK(lease.release() == MGMEM_OK && lease_calls == 1 && lease_live);
    }
    CHECK(destroy_calls == 2 && allocated != nullptr && lease_live);
    // Fake handles have no actual callback or foreign state; clean the fake
    // heap only after asserting that the wrapper intentionally retained it.
    delete allocated; allocated = nullptr; lease_live = false;

    for (int scenario = 0; scenario < 4; ++scenario) {
        {
            mgmem::domain domain;
            CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
            mgmem::owned_allocation owner;
            import_result = MGMEM_PROVIDER_ERROR;
            snapshot_result = scenario == 1 ? MGMEM_PROVIDER_ERROR : MGMEM_OK;
            pending_import_bytes = scenario == 0 ? 8 : 0;
            import_snapshot_size = scenario == 2 ? 0 : sizeof(mgmem_import_snapshot_v1);
            import_snapshot_major = scenario == 3 ? MGMEM_ABI_MAJOR + 1 : MGMEM_ABI_MAJOR;
            CHECK(domain.import_external_checked(input, owner) == MGMEM_PROVIDER_ERROR);
            CHECK(!owner && domain.quarantined());
        }
        CHECK(destroy_calls == 2 && allocated != nullptr);
        delete allocated; allocated = nullptr;
    }
    import_snapshot_size = sizeof(mgmem_import_snapshot_v1);
    import_snapshot_major = MGMEM_ABI_MAJOR;
    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        unsigned body_calls = 0;
        auto body = [&](void *, uint64_t) { ++body_calls; };
        const auto prior_owners = owner_calls, prior_leases = lease_calls;
        allocate_result = MGMEM_OUT_OF_MEMORY;
        CHECK(domain.with_allocation(sizeof(data), body) == MGMEM_OUT_OF_MEMORY && body_calls == 0);
        CHECK(owner_calls == prior_owners && lease_calls == prior_leases && !owner_live && !lease_live);
        allocate_result = MGMEM_OK;
        acquire_result = MGMEM_OUT_OF_MEMORY;
        CHECK(domain.with_allocation(sizeof(data), body) == MGMEM_OUT_OF_MEMORY && body_calls == 0);
        CHECK(owner_calls == prior_owners + 1 && lease_calls == prior_leases && !owner_live && !lease_live);
        acquire_result = MGMEM_OK;
    }
    CHECK(destroy_calls == 3 && allocated == nullptr);
    import_result = MGMEM_OK;
    snapshot_result = MGMEM_OK;
    pending_import_bytes = 0;
    lease_result = MGMEM_OK;
    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create_system(64, domain) == MGMEM_OK);
        mgmem::owned_allocation owner;
        CHECK(domain.allocate(sizeof(data), owner) == MGMEM_OK);
        acquire_result = MGMEM_OUT_OF_MEMORY;
        const auto prior = lease_calls;
        unsigned calls = 0;
        CHECK(owner.with_read([&](const void *, uint64_t) { ++calls; }) == MGMEM_OUT_OF_MEMORY);
        CHECK(calls == 0 && lease_calls == prior && owner);
        acquire_result = MGMEM_OK;
    }
    CHECK(destroy_calls == 4 && allocated == nullptr);
    for (unsigned scenario = 0; scenario < 2; ++scenario) {
        const auto prior = lease_calls;
        {
            mgmem::domain domain;
            CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
            mgmem::owned_allocation owner;
            CHECK(domain.import_external_checked(input, owner) == MGMEM_OK);
            lease_result = MGMEM_PROVIDER_ERROR; // Fake intentionally did not consume lease.
            if (scenario == 0) {
                CHECK(owner.with_read([&](const void *, uint64_t) {
                    CHECK(owner.release() == MGMEM_OK);
                }) == MGMEM_PROVIDER_ERROR);
            } else {
                CHECK(owner.with_write([&](void *, uint64_t) -> mgmem_status {
                    CHECK(owner.release() == MGMEM_OK);
                    return MGMEM_TIMEOUT;
                }) == MGMEM_PROVIDER_ERROR);
            }
            CHECK(!owner && domain.quarantined() && lease_calls == prior + 1 && lease_live);
        }
        CHECK(destroy_calls == 4 && allocated != nullptr && lease_calls == prior + 1);
        // Fake-only metadata has no foreign callback. The wrapper never retries.
        delete allocated; allocated = nullptr; lease_live = false;
    }
    {
        mgmem::domain domain;
        CHECK(mgmem::domain::create(options, domain) == MGMEM_OK);
        snapshot_result = MGMEM_PROVIDER_ERROR; // import read fails only
        const auto seen = domain.observe();
        CHECK(!seen.ok() && seen.status == MGMEM_OK && seen.snapshot.domain_id == 1);
        CHECK(seen.import_status == MGMEM_PROVIDER_ERROR && seen.imports.pending_import_bytes == 0);
        CHECK(!seen.quarantined && !domain.quarantined()); // observation never quarantines
        snapshot_result = MGMEM_OK;
    }
    CHECK(destroy_calls == 5 && allocated == nullptr);
    std::puts("{\"suite\":\"cpp-checked-fake-unconsumed\",\"status\":\"PASS\"}");
    return 0;
}
