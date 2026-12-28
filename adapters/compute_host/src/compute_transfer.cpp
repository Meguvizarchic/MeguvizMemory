// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/compute_transfer.h>
#include "host_lease_helper.hpp"

extern "C" mgmem_transfer_result mgmem_compute_transfer_v1(const mgmem_transfer *args, uint32_t upload) {
    mgmem_transfer_result result{MGMEM_INVALID_ARGUMENT, MGC_SUCCESS, nullptr};
    if (!args || !args->memory || !args->compute || !args->session || !args->device ||
        !args->bytes || !args->on_error || upload > 1 ||
        bool(args->retain_context) != bool(args->release_context)) return result;

    const uint32_t access = upload ? MGC_ACCESS_READ : MGC_ACCESS_WRITE;
    MgcLease *host = nullptr;
    result.status = mgmem_host_detail::create_host_lease(*args, access, &host, &result.origin_status);
    if (result.status != MGMEM_OK) return result;

    MgcSubmitDesc submit{};
    submit.header = MGC_HEADER_INIT(MgcSubmitDesc);
    submit.request_id = args->request_id;
    submit.operation = MGC_OPERATION_COPY;
    submit.input = upload ? host : args->device;
    submit.output = upload ? args->device : host;
    submit.byte_count = args->bytes;
    submit.completion = args->completion;
    submit.context = args->context;
    submit.retain_context = args->retain_context;
    submit.release_context = args->release_context;
    mgc_lease_retain(args->device);
    result.origin_status = mgc_submit(args->session, &submit, &result.ticket);
    if (result.origin_status != MGC_ACCEPTED) {
        result.ticket = nullptr;
        mgc_lease_release(args->device);
        mgc_lease_release(host);
        result.status = mgmem_host_detail::translate_submit_status(result.origin_status);
    } else if (!result.ticket) {
        result.status = MGMEM_PROVIDER_ERROR;
    } else {
        result.status = MGMEM_OK;
    }
    return result;
}
