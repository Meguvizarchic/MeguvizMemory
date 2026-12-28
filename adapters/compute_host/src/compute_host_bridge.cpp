// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/compute_host_bridge.h>
#include "../../common/compute_status.hpp"

#include <atomic>
#include <new>

namespace {
struct Context {
    std::atomic<unsigned> references{1};
    std::atomic<bool> retained{false};
    mgmem_domain *domain;
    mgmem_borrow_v1 view{};
    mgmem_compute_host_error_fn on_error;
    void *error_context;
};

void retain(void *opaque) noexcept {
    auto *context = static_cast<Context *>(opaque);
    context->references.fetch_add(1, std::memory_order_relaxed);
    context->retained.store(true, std::memory_order_release);
}

mgmem_status release_context(void *opaque) noexcept {
    auto *context = static_cast<Context *>(opaque);
    if (context->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return MGMEM_OK;
    const auto status = mgmem_borrow_release_v1(context->domain, context->view.lease);
    if (status != MGMEM_OK) {
        context->on_error(context->error_context, status);
        return status;
    }
    delete context;
    return MGMEM_OK;
}

void release(void *opaque) noexcept { (void)release_context(opaque); }
}

extern "C" mgmem_status mgmem_compute_create_host_resource_v1(
    mgmem_domain *domain, mgmem_handle_v1 allocation, uint64_t offset,
    MgcDomain *compute, const MgcResourceDesc *desc, uint32_t access,
    mgmem_compute_host_error_fn on_error, void *error_context,
    MgcResource **out, int32_t *out_compute_status) {
    if (out_compute_status) *out_compute_status = MGC_SUCCESS;
    if (out) *out = nullptr;
    if (!domain || !compute || !desc || !on_error || !out || !out_compute_status ||
        (access != MGC_ACCESS_READ && access != MGC_ACCESS_WRITE) ||
        !mgmem_detail::valid_compute_header(desc->header, sizeof(MgcResourceDesc)) ||
        !desc->capacity_bytes || desc->usage != 0)
        return MGMEM_INVALID_ARGUMENT;
    auto *context = new (std::nothrow) Context{{1}, {false}, domain, {}, on_error, error_context};
    if (!context) return MGMEM_OUT_OF_MEMORY;
    auto status = mgmem_borrow_acquire_v1(domain, allocation, offset, desc->capacity_bytes,
        access == MGC_ACCESS_READ ? MGMEM_READ : MGMEM_WRITE, &context->view);
    if (status != MGMEM_OK) {
        delete context;
        return status;
    }
    MgcHostMemoryDesc backing{};
    backing.header = MGC_HEADER_INIT(MgcHostMemoryDesc);
    backing.data = context->view.data;
    backing.capacity_bytes = context->view.length;
    backing.access = access;
    backing.context = context;
    backing.retain = retain;
    backing.release = release;
    const auto result = mgc_resource_import_host_v1(compute, desc, &backing, out);
    *out_compute_status = result;
    if (result != MGC_SUCCESS) *out = nullptr;
    const bool imported = result == MGC_SUCCESS && *out != nullptr &&
        context->retained.load(std::memory_order_acquire);
    if (result == MGC_SUCCESS && !imported) {
        if (*out) {
            context->references.fetch_add(1, std::memory_order_relaxed);
            mgc_resource_release(*out);
            *out = nullptr;
        }
        status = release_context(context);
        return status != MGMEM_OK ? status : MGMEM_PROVIDER_ERROR;
    }
    status = release_context(context);
    if (status != MGMEM_OK) return status;
    return mgmem_detail::translate_compute_status(result);
}
