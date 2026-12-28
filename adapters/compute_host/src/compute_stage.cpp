// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/compute_stage.h>
#include "host_lease_helper.hpp"

#include <atomic>
#include <cstdint>
#include <new>

struct mgmem_stage {
    std::atomic<uint32_t> in_flight{0};
    MgcLease *host = nullptr;
    uint64_t bytes = 0;
    bool upload = false;
    bool mapped = false;
    MgcCompletionFn completion = nullptr;
    void *context = nullptr;
    MgcContextFn retain_context = nullptr;
    MgcContextFn release_context = nullptr;
};

namespace {
void retain_context(void *opaque) noexcept {
    auto *stage = static_cast<mgmem_stage *>(opaque);
    stage->in_flight.fetch_add(1, std::memory_order_relaxed);
    if (stage->retain_context) stage->retain_context(stage->context);
}
void complete(void *opaque, const MgcCompletion *completion) noexcept {
    auto *stage = static_cast<mgmem_stage *>(opaque);
    if (stage->completion) stage->completion(stage->context, completion);
}
void release_context(void *opaque) noexcept {
    auto *stage = static_cast<mgmem_stage *>(opaque);
    if (stage->release_context) stage->release_context(stage->context);
    stage->in_flight.fetch_sub(1, std::memory_order_release);
}
}

extern "C" mgmem_stage_result mgmem_stage_prepare_v1(const mgmem_transfer *args, uint32_t upload) {
    mgmem_stage_result result{MGMEM_INVALID_ARGUMENT, MGC_SUCCESS, nullptr};
    if (!args || !args->memory || !args->compute || !args->bytes || !args->on_error || upload > 1)
        return result;
    auto *stage = new (std::nothrow) mgmem_stage;
    if (!stage) { result.status = MGMEM_OUT_OF_MEMORY; return result; }
    const uint32_t access = upload ? MGC_ACCESS_READ : MGC_ACCESS_WRITE;
    result.status = mgmem_host_detail::create_host_lease(*args, access, &stage->host, &result.origin_status);
    if (result.status != MGMEM_OK) { delete stage; return result; }
    stage->bytes = args->bytes;
    stage->upload = upload != 0;
    result.stage = stage;
    return result;
}

extern "C" mgmem_transfer_result mgmem_stage_send(mgmem_stage *stage, const mgmem_transfer *args) {
    mgmem_transfer_result result{MGMEM_INVALID_ARGUMENT, MGC_SUCCESS, nullptr};
    if (!stage || !args || !args->session || !args->device ||
        bool(args->retain_context) != bool(args->release_context)) return result;
    uint32_t expected = 0;
    if (stage->mapped || !stage->in_flight.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        result.status = MGMEM_BUSY;
        return result;
    }
    stage->completion = args->completion;
    stage->context = args->context;
    stage->retain_context = args->retain_context;
    stage->release_context = args->release_context;
    MgcSubmitDesc submit{};
    submit.header = MGC_HEADER_INIT(MgcSubmitDesc);
    submit.request_id = args->request_id;
    submit.operation = MGC_OPERATION_COPY;
    submit.input = stage->upload ? stage->host : args->device;
    submit.output = stage->upload ? args->device : stage->host;
    submit.byte_count = stage->bytes;
    submit.completion = complete;
    submit.context = stage;
    submit.retain_context = retain_context;
    submit.release_context = release_context;
    mgc_lease_retain(stage->host);
    mgc_lease_retain(args->device);
    result.origin_status = mgc_submit(args->session, &submit, &result.ticket);
    if (result.origin_status != MGC_ACCEPTED) {
        result.ticket = nullptr;
        mgc_lease_release(args->device);
        mgc_lease_release(stage->host);
        result.status = mgmem_host_detail::translate_submit_status(result.origin_status);
    } else if (!result.ticket) {
        result.status = MGMEM_PROVIDER_ERROR;
    } else {
        result.status = MGMEM_OK;
    }
    stage->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    return result;
}

extern "C" MgcStatus mgmem_stage_map(mgmem_stage *stage, void **data, uint64_t *bytes) {
    if (data) *data = nullptr;
    if (bytes) *bytes = 0;
    if (!stage || !data || !bytes) return MGC_INVALID_ARGUMENT;
    if (stage->upload) return MGC_UNSUPPORTED_CAPABILITY;
    if (stage->mapped || stage->in_flight.load(std::memory_order_acquire) != 0) return MGC_BUSY;
    const auto status = mgc_lease_map(stage->host, data, bytes);
    if (status == MGC_SUCCESS) {
        if (!*data || *bytes != stage->bytes) {
            *data = nullptr;
            *bytes = 0;
            if (mgc_lease_unmap(stage->host) != MGC_SUCCESS) {
                /* Unconfirmed rollback: keep mapped set so send/close stay blocked. */
                stage->mapped = true;
            }
            return MGC_INTERNAL_ERROR;
        }
        stage->mapped = true;
    } else {
        *data = nullptr;
        *bytes = 0;
    }
    return status;
}
extern "C" MgcStatus mgmem_stage_unmap(mgmem_stage *stage) {
    if (!stage || !stage->mapped) return MGC_INVALID_ARGUMENT;
    const auto status = mgc_lease_unmap(stage->host);
    if (status == MGC_SUCCESS) stage->mapped = false;
    return status;
}
extern "C" mgmem_status mgmem_stage_close(mgmem_stage **input) {
    if (!input || !*input) return MGMEM_INVALID_ARGUMENT;
    auto *stage = *input;
    if (stage->mapped || stage->in_flight.load(std::memory_order_acquire) != 0) return MGMEM_BUSY;
    mgc_lease_release(stage->host);
    delete stage;
    *input = nullptr;
    return MGMEM_OK;
}
