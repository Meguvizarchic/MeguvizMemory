// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_COMPUTE_HOST_LEASE_HELPER_HPP
#define MGMEM_COMPUTE_HOST_LEASE_HELPER_HPP

#include <mgmem/compute_transfer.h>
#include "../../common/compute_status.hpp"

namespace mgmem_host_detail {
inline mgmem_status create_host_lease(
    const mgmem_transfer &args, uint32_t access,
    MgcLease **out_lease, int32_t *out_origin) noexcept {
    *out_lease = nullptr;
    MgcResourceDesc resource_desc{};
    resource_desc.header = MGC_HEADER_INIT(MgcResourceDesc);
    resource_desc.capacity_bytes = args.bytes;
    resource_desc.format = MGC_FORMAT_BYTES;
    MgcResource *resource = nullptr;
    const mgmem_status imported = mgmem_compute_create_host_resource_v1(
        args.memory, args.allocation, args.offset, args.compute, &resource_desc, access,
        args.on_error, args.error_context, &resource, out_origin);
    if (imported != MGMEM_OK) return imported;
    if (!resource) {
        *out_origin = MGC_SUCCESS;
        return MGMEM_PROVIDER_ERROR;
    }

    MgcLeaseDesc lease_desc{};
    lease_desc.header = MGC_HEADER_INIT(MgcLeaseDesc);
    lease_desc.content_id = 1;
    lease_desc.byte_length = args.bytes;
    lease_desc.access = access;
    MgcLease *host = nullptr;
    *out_origin = mgc_lease_create(resource, &lease_desc, &host);
    mgc_resource_release(resource);
    if (*out_origin != MGC_SUCCESS || !host) {
        if (*out_origin == MGC_SUCCESS) return MGMEM_PROVIDER_ERROR;
        return mgmem_detail::translate_compute_status(*out_origin);
    }
    *out_lease = host;
    return MGMEM_OK;
}

inline mgmem_status translate_submit_status(MgcStatus status) noexcept {
    if (status == MGC_ACCEPTED) return MGMEM_OK;
    if (status == MGC_SUCCESS) return MGMEM_PROVIDER_ERROR;
    return mgmem_detail::translate_compute_status(status);
}
} // namespace mgmem_host_detail

#endif
