// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/media_read_bridge.h>

using ImportRead = mgmem_status (*)(mgmem_domain *, MgcLease *, uint64_t,
    mgmem_compute_unmap_error_v1, void *, mgmem_handle_v1 *, int32_t *);

#if defined(__GNUC__) && !defined(_WIN32)
#define MGMEM_MEDIA_BRIDGE_INTERNAL __attribute__((visibility("hidden")))
#else
#define MGMEM_MEDIA_BRIDGE_INTERNAL
#endif

MGMEM_MEDIA_BRIDGE_INTERNAL mgmem_status mgmem_media_import_read_impl(
    mgmem_domain *, MgmFrame *, uint64_t, mgmem_compute_unmap_error_v1,
    void *, mgmem_handle_v1 *, int32_t *, ImportRead);

extern "C" mgmem_status mgmem_media_import_arena_read_v1(
    mgmem_domain *domain, MgmFrame *frame, uint64_t external_id,
    mgmem_compute_unmap_error_v1 on_unmap_error, void *error_context,
    mgmem_handle_v1 *out, int32_t *out_media_status) {
    return mgmem_media_import_read_impl(domain, frame, external_id, on_unmap_error,
                                        error_context, out, out_media_status, mgmem_compute_import_arena_read_v1);
}
