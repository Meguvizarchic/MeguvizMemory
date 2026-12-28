// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/mgmem.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#define CHECK(call) do { if ((call) != MGMEM_OK) { fprintf(stderr,"C ABI failure at %d\n",__LINE__); return 1; } } while (0)
int main(void) {
    uint64_t math_out = 99;
    if ((mgmem_abi_version_v1() >> 16) != MGMEM_ABI_MAJOR) return 4;
    if (!(mgmem_capabilities_v1() & MGMEM_CAP_SYSTEM) || mgmem_runtime_origin_v1() == 0) return 4;
    if (mgmem_checked_mul_v1(64, 4, NULL) != MGMEM_INVALID_ARGUMENT) return 4;
    CHECK(mgmem_checked_mul_v1(64, 4, &math_out));
    if (math_out != 256) return 4;
    if (mgmem_checked_mul_v1(UINT64_MAX, 2, &math_out) != MGMEM_OVERFLOW || math_out != 0) return 4;
    if (mgmem_checked_round_up_v1(1, 8, NULL) != MGMEM_INVALID_ARGUMENT) return 4;
    if (mgmem_checked_round_up_v1(1, 0, &math_out) != MGMEM_INVALID_ARGUMENT || math_out != 0) return 4;
    if (mgmem_checked_round_up_v1(1, 3, &math_out) != MGMEM_INVALID_ARGUMENT || math_out != 0) return 4;
    CHECK(mgmem_checked_round_up_v1(0, 16, &math_out));
    if (math_out != 0) return 4;
    CHECK(mgmem_checked_round_up_v1(17, 16, &math_out));
    if (math_out != 32) return 4;
    if (mgmem_checked_round_up_v1(UINT64_MAX, 2, &math_out) != MGMEM_OVERFLOW || math_out != 0) return 4;
    mgmem_domain_options_v1 options = { sizeof(options), 1, 0, 0, MGMEM_SYSTEM, 0, 4096, 0, NULL };
    mgmem_domain *domain = NULL;
    mgmem_handle_v1 allocation = {0, 0, 0};
    mgmem_borrow_v1 borrow = {{0, 0, 0}, NULL, 0};
    mgmem_snapshot_v1 snapshot = {0};
    CHECK(mgmem_domain_create_v1(&options, &domain));
    CHECK(mgmem_allocate_v1(domain, 128, 64, &allocation));
    CHECK(mgmem_borrow_acquire_v1(domain, allocation, 0, 128, MGMEM_WRITE, &borrow));
    if (!borrow.data || borrow.length != 128) return 2;
    memset(borrow.data, 0x5a, (size_t)borrow.length);
    CHECK(mgmem_release_v1(domain, allocation));
#if MGMEM_ABI_MINOR >= 1u
    if (!(mgmem_capabilities_v1() & MGMEM_CAP_SOFT_BUDGET)) return 4;
    CHECK(mgmem_domain_set_budget_v1(domain, 0));
    {
        mgmem_import_snapshot_v1 imports = {0};
        CHECK(mgmem_domain_import_snapshot_v1(domain, &imports, sizeof(imports)));
        if (imports.poisoned || imports.external_backing_bytes || imports.external_backing_count) return 3;
    }
#endif
    CHECK(mgmem_domain_begin_close_v1(domain));
    if (((unsigned char*)borrow.data)[127] != 0x5a || mgmem_domain_drain_v1(domain,0) != MGMEM_TIMEOUT) return 2;
    CHECK(mgmem_borrow_release_v1(domain,borrow.lease));
    CHECK(mgmem_domain_collect_v1(domain));
    CHECK(mgmem_domain_drain_v1(domain,0));
    CHECK(mgmem_domain_snapshot_v1(domain,&snapshot,sizeof(snapshot)));
    if (snapshot.backing_bytes || snapshot.active_leases || snapshot.active_allocations ||
        snapshot.live_bytes || snapshot.retiring_bytes || snapshot.retained_bytes ||
        snapshot.state != MGMEM_CLOSED) return 3;
    CHECK(mgmem_domain_destroy_v1(domain));
    puts("{\"consumer\":\"pure_c_abi\",\"success\":true,\"backing_after_close\":0}");
    return 0;
}
