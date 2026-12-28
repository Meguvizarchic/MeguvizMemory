#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Zero-pollution Mock-SDK contract verifier for all 6 C++ adapters.

All temporary Mock-SDK headers, sources, builds, installs, and consumer probes
are materialized strictly inside a TemporaryDirectory and cleaned up on exit;
the repository source tree is never modified. Output receipts explicitly mark
scope="CI_MOCK_SDK_CONTRACT_ONLY" and real_external_sdk_qualified=false.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

COMPUTE_H = r"""#ifndef MEGUVIZ_COMPUTE_H
#define MEGUVIZ_COMPUTE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGC_ABI_MAJOR 1u
#define MGC_ABI_MINOR 0u

typedef int32_t MgcStatus;

enum {
    MGC_SUCCESS = 0,
    MGC_ACCEPTED = 1,
    MGC_INVALID_ARGUMENT = -1,
    MGC_INCOMPATIBLE_DOMAIN = -2,
    MGC_BUSY = -3,
    MGC_BACKPRESSURE = -4,
    MGC_OUT_OF_MEMORY = -5,
    MGC_TIMEOUT = -6,
    MGC_UNSUPPORTED_ABI = -7,
    MGC_UNSUPPORTED_CAPABILITY = -8,
    MGC_INTERNAL_ERROR = -9
};

enum { MGC_PROVIDER_CPU_REFERENCE = 1u };
enum { MGC_FORMAT_BYTES = 1u, MGC_FORMAT_RGBA8 = 2u };
enum { MGC_ACCESS_READ = 1u, MGC_ACCESS_WRITE = 2u };
enum { MGC_DEPENDENCY_READY = 0u };
enum { MGC_CAP_EXTERNAL_HOST_MEMORY = 1u };
enum { MGC_OPERATION_COPY = 1u };
enum { MGC_TERMINAL_SUCCESS = 1u, MGC_TERMINAL_CANCELLED = 2u, MGC_TERMINAL_FAILED = 3u };

typedef struct MgcHeader {
    uint32_t struct_size;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t reserved;
} MgcHeader;

#ifdef __cplusplus
#define MGC_HEADER_INIT(T) MgcHeader{static_cast<uint32_t>(sizeof(T)), MGC_ABI_MAJOR, MGC_ABI_MINOR, 0u}
#else
#define MGC_HEADER_INIT(T) { (uint32_t)sizeof(T), MGC_ABI_MAJOR, MGC_ABI_MINOR, 0u }
#endif

typedef struct MgcRuntime MgcRuntime;
typedef struct MgcDomain MgcDomain;
typedef struct MgcResource MgcResource;
typedef struct MgcLease MgcLease;
typedef struct MgcSession MgcSession;
typedef struct MgcTicket MgcTicket;

typedef void (*MgcContextFn)(void *context);

typedef struct MgcCompletion {
    MgcHeader header;
    uint64_t request_id;
    uint32_t terminal;
    uint32_t execution_retired;
    uint32_t host_finalized;
    MgcStatus status;
} MgcCompletion;

typedef void (*MgcCompletionFn)(void *context, const MgcCompletion *completion);

typedef struct MgcRuntimeDesc {
    MgcHeader header;
    uint32_t provider;
    uint64_t memory_budget_bytes;
} MgcRuntimeDesc;

typedef struct MgcDomainDesc {
    MgcHeader header;
    uint32_t flags;
} MgcDomainDesc;

typedef struct MgcCapability {
    MgcHeader header;
    uint32_t feature;
    uint32_t advertised;
    uint32_t enabled;
    MgcStatus probe_result;
} MgcCapability;

typedef struct MgcResourceDesc {
    MgcHeader header;
    uint64_t allocation_id;
    uint64_t allocation_generation;
    uint64_t capacity_bytes;
    uint32_t format;
    uint32_t usage;
    uint32_t width;
    uint32_t height;
    uint64_t row_stride_bytes;
} MgcResourceDesc;

typedef struct MgcHostMemoryDesc {
    MgcHeader header;
    void *data;
    uint64_t capacity_bytes;
    uint32_t access;
    void *context;
    MgcContextFn retain;
    MgcContextFn release;
} MgcHostMemoryDesc;

typedef struct MgcLeaseDesc {
    MgcHeader header;
    uint64_t content_id;
    uint64_t byte_offset;
    uint64_t byte_length;
    uint32_t access;
    void *content_context;
    MgcContextFn retain_content;
    MgcContextFn release_content;
} MgcLeaseDesc;

typedef struct MgcLeaseInfo {
    MgcHeader header;
    uint64_t domain_id;
    uint64_t domain_generation;
    uint64_t capacity_bytes;
    uint64_t byte_offset;
    uint64_t byte_length;
    uint64_t row_stride_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t access;
    uint32_t format;
    uint32_t dependency_kind;
} MgcLeaseInfo;

typedef struct MgcSessionDesc {
    MgcHeader header;
    uint32_t max_in_flight;
} MgcSessionDesc;

typedef struct MgcSubmitDesc {
    MgcHeader header;
    uint64_t request_id;
    uint32_t operation;
    MgcLease *input;
    MgcLease *output;
    uint64_t byte_count;
    MgcCompletionFn completion;
    void *context;
    MgcContextFn retain_context;
    MgcContextFn release_context;
} MgcSubmitDesc;

MgcStatus mgc_runtime_create(const MgcRuntimeDesc *desc, MgcRuntime **out);
MgcStatus mgc_runtime_close(MgcRuntime *runtime);
void mgc_runtime_release(MgcRuntime *runtime);

MgcStatus mgc_domain_acquire(MgcRuntime *runtime, const MgcDomainDesc *desc, MgcDomain **out);
void mgc_domain_release(MgcDomain *domain);
MgcStatus mgc_domain_identity(MgcDomain *domain, uint64_t *id, uint64_t *generation);
MgcStatus mgc_domain_capability(MgcDomain *domain, uint32_t feature, MgcCapability *out);

MgcStatus mgc_resource_create(MgcDomain *domain, const MgcResourceDesc *desc, MgcResource **out);
MgcStatus mgc_resource_import_host_v1(MgcDomain *domain, const MgcResourceDesc *desc,
                                      const MgcHostMemoryDesc *backing, MgcResource **out);
void mgc_resource_release(MgcResource *resource);

MgcStatus mgc_lease_create(MgcResource *resource, const MgcLeaseDesc *desc, MgcLease **out);
void mgc_lease_retain(MgcLease *lease);
void mgc_lease_release(MgcLease *lease);
MgcStatus mgc_lease_info(MgcLease *lease, MgcLeaseInfo *out);
MgcStatus mgc_lease_map(MgcLease *lease, void **data, uint64_t *bytes);
MgcStatus mgc_lease_unmap(MgcLease *lease);
MgcStatus mgc_lease_publish_read(MgcLease *write_lease, MgcLease **out_read_lease);

MgcStatus mgc_session_create(MgcDomain *domain, const MgcSessionDesc *desc, MgcSession **out);
MgcStatus mgc_session_close(MgcSession *session);
MgcStatus mgc_session_drain(MgcSession *session, uint64_t timeout_ns);

MgcStatus mgc_submit(MgcSession *session, const MgcSubmitDesc *desc, MgcTicket **out);
MgcStatus mgc_ticket_query(MgcTicket *ticket, MgcCompletion *out);
MgcStatus mgc_ticket_cancel(MgcTicket *ticket);
void mgc_ticket_release(MgcTicket *ticket);

#ifdef __cplusplus
}
#endif
#endif
"""

COMPUTE_ANDROID_H = r"""#ifndef MEGUVIZ_COMPUTE_ANDROID_H
#define MEGUVIZ_COMPUTE_ANDROID_H

#include <meguviz/compute.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AHardwareBuffer AHardwareBuffer;

enum { MGC_CAP_GUARDED_PRODUCER_FENCE = 19u };
enum { MGC_PRODUCER_FAILED = -15 };

MgcStatus mgc_android_get_buffer(MgcLease *lease, AHardwareBuffer **out);
MgcStatus mgc_android_release_to_external(MgcLease *lease, int32_t *out_ready_fd);
MgcStatus mgc_android_set_acquire_fence(MgcLease *lease, int32_t fd);
MgcStatus mgc_android_set_guarded_producer_fence(MgcLease *lease, int32_t fd, uint64_t *out_generation);
MgcStatus mgc_android_finish_guarded_producer(MgcLease *lease, uint64_t generation, MgcStatus result);

#ifdef __cplusplus
}
#endif
#endif
"""

MEDIA_H = r"""#ifndef MEGUVIZ_MEDIA_H
#define MEGUVIZ_MEDIA_H

#include <meguviz/compute.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MgmFrame MgmFrame;

typedef struct MgmTimebase {
    uint32_t num;
    uint32_t den;
} MgmTimebase;

enum { MGM_FRAME_ORIGINAL = 1u, MGM_TRANSFER_SDR = 1u, MGM_RANGE_FULL = 1u };

typedef struct MgmColor {
    MgcHeader header;
    uint32_t bit_depth;
    uint32_t transfer;
    uint32_t range;
} MgmColor;

typedef struct MgmFrameDesc {
    MgcHeader header;
    MgcLease *content;
    MgmTimebase timebase;
    uint32_t frame_kind;
    MgmColor color;
} MgmFrameDesc;

MgcStatus mgm_frame_create(const MgmFrameDesc *desc, MgmFrame **out);
void mgm_frame_retain(MgmFrame *frame);
void mgm_frame_release(MgmFrame *frame);
MgcStatus mgm_frame_describe(MgmFrame *frame, MgmFrameDesc *out);

#ifdef __cplusplus
}
#endif
#endif
"""

COMPUTE_CPP = r"""#include <meguviz/compute_android.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace {
bool valid_header(const MgcHeader &h, size_t sz) noexcept {
    return h.struct_size >= sz && h.abi_major == MGC_ABI_MAJOR;
}
} // namespace

struct MgcRuntime {
    std::atomic<uint32_t> refs{1};
    std::atomic<uint32_t> live_children{0};
    std::atomic<bool> closed{false};
    std::atomic<uint64_t> next_domain_id{1};
};

struct MgcDomain {
    MgcRuntime *runtime{nullptr};
    uint64_t id{0};
    uint64_t generation{1};
    std::atomic<uint32_t> refs{1};
};

struct MgcResource {
    MgcDomain *domain{nullptr};
    std::atomic<uint32_t> refs{1};
    uint64_t capacity_bytes{0};
    uint32_t format{MGC_FORMAT_BYTES};
    uint32_t width{0};
    uint32_t height{0};
    uint64_t row_stride_bytes{0};
    bool is_host{false};
    uint32_t host_access{0};
    void *host_data{nullptr};
    void *host_context{nullptr};
    MgcContextFn host_release{nullptr};
    std::vector<unsigned char> owned_storage;
};

struct MgcLease {
    MgcResource *resource{nullptr};
    std::atomic<uint32_t> refs{1};
    uint64_t byte_offset{0};
    uint64_t byte_length{0};
    uint32_t access{0};
    void *content_context{nullptr};
    MgcContextFn release_content{nullptr};
    std::mutex mutex;
    bool mapped{false};
};

struct MgcTicket {
    std::atomic<uint32_t> refs{1};
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    std::atomic<bool> cancelled{false};
    MgcCompletion completion{};
};

struct Job {
    MgcSubmitDesc desc{};
    MgcTicket *ticket{nullptr};
};

struct MgcSession {
    MgcDomain *domain{nullptr};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> queue;
    bool stopping{false};
    uint32_t active{0};
    std::thread worker;
};

static void runtime_add_child(MgcRuntime *r) noexcept { r->live_children.fetch_add(1, std::memory_order_relaxed); }
static void runtime_del_child(MgcRuntime *r) noexcept { r->live_children.fetch_sub(1, std::memory_order_acq_rel); }

static void runtime_dec(MgcRuntime *r) noexcept {
    if (r && r->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete r;
}
static void domain_dec(MgcDomain *d) noexcept {
    if (d && d->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        MgcRuntime *r = d->runtime;
        delete d;
        runtime_del_child(r);
        runtime_dec(r);
    }
}
static void resource_dec(MgcResource *res) noexcept {
    if (res && res->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        MgcDomain *d = res->domain;
        MgcContextFn rel = res->host_release;
        void *ctx = res->host_context;
        delete res;
        if (rel) rel(ctx);
        runtime_del_child(d->runtime);
        domain_dec(d);
    }
}
static void lease_dec(MgcLease *l) noexcept {
    if (l && l->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        MgcResource *res = l->resource;
        MgcContextFn rel = l->release_content;
        void *ctx = l->content_context;
        MgcRuntime *r = res->domain->runtime;
        delete l;
        if (rel) rel(ctx);
        runtime_del_child(r);
        resource_dec(res);
    }
}
static void ticket_dec(MgcTicket *t) noexcept {
    if (t && t->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete t;
}

static unsigned char *resource_ptr(MgcResource *res) noexcept {
    return res->is_host ? static_cast<unsigned char *>(res->host_data) : res->owned_storage.data();
}

static void session_loop(MgcSession *s) {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(s->mutex);
            s->cv.wait(lock, [&] { return s->stopping || !s->queue.empty(); });
            if (s->queue.empty() && s->stopping) return;
            job = s->queue.front();
            s->queue.pop_front();
            ++s->active;
        }
        MgcCompletion comp{};
        comp.header = MGC_HEADER_INIT(MgcCompletion);
        comp.request_id = job.desc.request_id;
        comp.execution_retired = 1;
        comp.host_finalized = 1;
        if (job.ticket->cancelled.load(std::memory_order_acquire)) {
            comp.terminal = MGC_TERMINAL_CANCELLED;
            comp.status = MGC_SUCCESS;
        } else {
            auto *src = resource_ptr(job.desc.input->resource) + job.desc.input->byte_offset;
            auto *dst = resource_ptr(job.desc.output->resource) + job.desc.output->byte_offset;
            if (job.desc.byte_count) std::memcpy(dst, src, static_cast<size_t>(job.desc.byte_count));
            comp.terminal = MGC_TERMINAL_SUCCESS;
            comp.status = MGC_SUCCESS;
        }
        {
            std::lock_guard<std::mutex> tlock(job.ticket->mutex);
            job.ticket->completion = comp;
            job.ticket->done = true;
            job.ticket->cv.notify_all();
        }
        if (job.desc.completion) job.desc.completion(job.desc.context, &comp);
        if (job.desc.release_context) job.desc.release_context(job.desc.context);
        lease_dec(job.desc.input);
        lease_dec(job.desc.output);
        ticket_dec(job.ticket);
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            --s->active;
            s->cv.notify_all();
        }
    }
}

extern "C" {

MgcStatus mgc_runtime_create(const MgcRuntimeDesc *desc, MgcRuntime **out) {
    if (out) *out = nullptr;
    if (!desc || !out || !valid_header(desc->header, sizeof(*desc))) return MGC_INVALID_ARGUMENT;
    auto *r = new (std::nothrow) MgcRuntime{};
    if (!r) return MGC_OUT_OF_MEMORY;
    *out = r;
    return MGC_SUCCESS;
}

MgcStatus mgc_runtime_close(MgcRuntime *runtime) {
    if (!runtime) return MGC_INVALID_ARGUMENT;
    if (runtime->live_children.load(std::memory_order_acquire) != 0) return MGC_BUSY;
    runtime->closed.store(true, std::memory_order_release);
    return MGC_SUCCESS;
}

void mgc_runtime_release(MgcRuntime *runtime) { runtime_dec(runtime); }

MgcStatus mgc_domain_acquire(MgcRuntime *runtime, const MgcDomainDesc *desc, MgcDomain **out) {
    if (out) *out = nullptr;
    if (!runtime || !desc || !out || !valid_header(desc->header, sizeof(*desc))) return MGC_INVALID_ARGUMENT;
    if (runtime->closed.load(std::memory_order_acquire)) return MGC_BUSY;
    auto *d = new (std::nothrow) MgcDomain{};
    if (!d) return MGC_OUT_OF_MEMORY;
    runtime->refs.fetch_add(1, std::memory_order_relaxed);
    runtime_add_child(runtime);
    d->runtime = runtime;
    d->id = runtime->next_domain_id.fetch_add(1, std::memory_order_relaxed);
    d->generation = 1;
    *out = d;
    return MGC_SUCCESS;
}

void mgc_domain_release(MgcDomain *domain) { domain_dec(domain); }

MgcStatus mgc_domain_identity(MgcDomain *domain, uint64_t *id, uint64_t *generation) {
    if (!domain || !id || !generation) return MGC_INVALID_ARGUMENT;
    *id = domain->id;
    *generation = domain->generation;
    return MGC_SUCCESS;
}

MgcStatus mgc_domain_capability(MgcDomain *domain, uint32_t feature, MgcCapability *out) {
    if (!domain || !out || !valid_header(out->header, sizeof(*out))) return MGC_INVALID_ARGUMENT;
    out->feature = feature;
    out->probe_result = MGC_SUCCESS;
    if (feature == MGC_CAP_EXTERNAL_HOST_MEMORY || feature == MGC_CAP_GUARDED_PRODUCER_FENCE) {
        out->advertised = 1;
        out->enabled = 1;
        return MGC_SUCCESS;
    }
    out->advertised = 0;
    out->enabled = 0;
    return MGC_UNSUPPORTED_CAPABILITY;
}

MgcStatus mgc_resource_create(MgcDomain *domain, const MgcResourceDesc *desc, MgcResource **out) {
    if (out) *out = nullptr;
    if (!domain || !desc || !out || !valid_header(desc->header, sizeof(*desc)) || !desc->capacity_bytes)
        return MGC_INVALID_ARGUMENT;
    auto *res = new (std::nothrow) MgcResource{};
    if (!res) return MGC_OUT_OF_MEMORY;
    try {
        res->owned_storage.assign(static_cast<size_t>(desc->capacity_bytes), 0);
    } catch (...) {
        delete res;
        return MGC_OUT_OF_MEMORY;
    }
    domain->refs.fetch_add(1, std::memory_order_relaxed);
    runtime_add_child(domain->runtime);
    res->domain = domain;
    res->capacity_bytes = desc->capacity_bytes;
    res->format = desc->format;
    res->width = desc->width;
    res->height = desc->height;
    res->row_stride_bytes = desc->row_stride_bytes;
    *out = res;
    return MGC_SUCCESS;
}

MgcStatus mgc_resource_import_host_v1(MgcDomain *domain, const MgcResourceDesc *desc,
                                      const MgcHostMemoryDesc *backing, MgcResource **out) {
    if (out) *out = nullptr;
    if (!domain || !desc || !backing || !out ||
        !valid_header(desc->header, sizeof(*desc)) || !valid_header(backing->header, sizeof(*backing)) ||
        !backing->data || !backing->capacity_bytes || desc->capacity_bytes > backing->capacity_bytes ||
        (backing->access != MGC_ACCESS_READ && backing->access != MGC_ACCESS_WRITE))
        return MGC_INVALID_ARGUMENT;
    auto *res = new (std::nothrow) MgcResource{};
    if (!res) return MGC_OUT_OF_MEMORY;
    if (backing->retain) backing->retain(backing->context);
    domain->refs.fetch_add(1, std::memory_order_relaxed);
    runtime_add_child(domain->runtime);
    res->domain = domain;
    res->capacity_bytes = desc->capacity_bytes;
    res->format = desc->format;
    res->is_host = true;
    res->host_access = backing->access;
    res->host_data = backing->data;
    res->host_context = backing->context;
    res->host_release = backing->release;
    *out = res;
    return MGC_SUCCESS;
}

void mgc_resource_release(MgcResource *resource) { resource_dec(resource); }

MgcStatus mgc_lease_create(MgcResource *resource, const MgcLeaseDesc *desc, MgcLease **out) {
    if (out) *out = nullptr;
    if (!resource || !desc || !out || !valid_header(desc->header, sizeof(*desc)) ||
        !desc->byte_length || desc->byte_offset > resource->capacity_bytes ||
        desc->byte_length > resource->capacity_bytes - desc->byte_offset ||
        (desc->access != MGC_ACCESS_READ && desc->access != MGC_ACCESS_WRITE))
        return MGC_INVALID_ARGUMENT;
    if (resource->is_host && resource->host_access == MGC_ACCESS_READ && desc->access == MGC_ACCESS_WRITE)
        return MGC_UNSUPPORTED_CAPABILITY;
    auto *l = new (std::nothrow) MgcLease{};
    if (!l) return MGC_OUT_OF_MEMORY;
    if (desc->retain_content) desc->retain_content(desc->content_context);
    resource->refs.fetch_add(1, std::memory_order_relaxed);
    runtime_add_child(resource->domain->runtime);
    l->resource = resource;
    l->byte_offset = desc->byte_offset;
    l->byte_length = desc->byte_length;
    l->access = desc->access;
    l->content_context = desc->content_context;
    l->release_content = desc->release_content;
    *out = l;
    return MGC_SUCCESS;
}

void mgc_lease_retain(MgcLease *lease) {
    if (lease) lease->refs.fetch_add(1, std::memory_order_relaxed);
}

void mgc_lease_release(MgcLease *lease) { lease_dec(lease); }

MgcStatus mgc_lease_info(MgcLease *lease, MgcLeaseInfo *out) {
    if (!lease || !out || !valid_header(out->header, sizeof(*out))) return MGC_INVALID_ARGUMENT;
    out->header = MGC_HEADER_INIT(MgcLeaseInfo);
    out->domain_id = lease->resource->domain->id;
    out->domain_generation = lease->resource->domain->generation;
    out->capacity_bytes = lease->resource->capacity_bytes;
    out->byte_offset = lease->byte_offset;
    out->byte_length = lease->byte_length;
    out->row_stride_bytes = lease->resource->row_stride_bytes;
    out->width = lease->resource->width;
    out->height = lease->resource->height;
    out->access = lease->access;
    out->format = lease->resource->format;
    out->dependency_kind = MGC_DEPENDENCY_READY;
    return MGC_SUCCESS;
}

MgcStatus mgc_lease_map(MgcLease *lease, void **data, uint64_t *bytes) {
    if (data) *data = nullptr;
    if (bytes) *bytes = 0;
    if (!lease || !data || !bytes) return MGC_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(lease->mutex);
    if (lease->mapped) return MGC_BUSY;
    lease->mapped = true;
    lease->refs.fetch_add(1, std::memory_order_relaxed);
    *data = resource_ptr(lease->resource) + lease->byte_offset;
    *bytes = lease->byte_length;
    return MGC_SUCCESS;
}

MgcStatus mgc_lease_unmap(MgcLease *lease) {
    if (!lease) return MGC_INVALID_ARGUMENT;
    {
        std::lock_guard<std::mutex> lock(lease->mutex);
        if (!lease->mapped) return MGC_INVALID_ARGUMENT;
        lease->mapped = false;
    }
    lease_dec(lease);
    return MGC_SUCCESS;
}

MgcStatus mgc_lease_publish_read(MgcLease *write_lease, MgcLease **out_read_lease) {
    if (out_read_lease) *out_read_lease = nullptr;
    if (!write_lease || !out_read_lease || write_lease->access != MGC_ACCESS_WRITE) return MGC_INVALID_ARGUMENT;
    MgcLeaseDesc d{};
    d.header = MGC_HEADER_INIT(MgcLeaseDesc);
    d.byte_offset = write_lease->byte_offset;
    d.byte_length = write_lease->byte_length;
    d.access = MGC_ACCESS_READ;
    return mgc_lease_create(write_lease->resource, &d, out_read_lease);
}

MgcStatus mgc_session_create(MgcDomain *domain, const MgcSessionDesc *desc, MgcSession **out) {
    if (out) *out = nullptr;
    if (!domain || !desc || !out || !valid_header(desc->header, sizeof(*desc))) return MGC_INVALID_ARGUMENT;
    auto *s = new (std::nothrow) MgcSession{};
    if (!s) return MGC_OUT_OF_MEMORY;
    domain->refs.fetch_add(1, std::memory_order_relaxed);
    runtime_add_child(domain->runtime);
    s->domain = domain;
    s->worker = std::thread(session_loop, s);
    *out = s;
    return MGC_SUCCESS;
}

MgcStatus mgc_session_drain(MgcSession *session, uint64_t timeout_ns) {
    if (!session) return MGC_INVALID_ARGUMENT;
    std::unique_lock<std::mutex> lock(session->mutex);
    const auto pred = [&] { return session->queue.empty() && session->active == 0; };
    if (!session->cv.wait_for(lock, std::chrono::nanoseconds(timeout_ns), pred)) return MGC_TIMEOUT;
    return MGC_SUCCESS;
}

MgcStatus mgc_session_close(MgcSession *session) {
    if (!session) return MGC_INVALID_ARGUMENT;
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        session->stopping = true;
        session->cv.notify_all();
    }
    if (session->worker.joinable()) session->worker.join();
    MgcDomain *d = session->domain;
    delete session;
    runtime_del_child(d->runtime);
    domain_dec(d);
    return MGC_SUCCESS;
}

MgcStatus mgc_submit(MgcSession *session, const MgcSubmitDesc *desc, MgcTicket **out) {
    if (out) *out = nullptr;
    if (!session || !desc || !out || !valid_header(desc->header, sizeof(*desc)) ||
        desc->operation != MGC_OPERATION_COPY || !desc->input || !desc->output ||
        desc->input->access != MGC_ACCESS_READ || desc->output->access != MGC_ACCESS_WRITE ||
        desc->byte_count > desc->input->byte_length || desc->byte_count > desc->output->byte_length)
        return MGC_INVALID_ARGUMENT;
    auto *t = new (std::nothrow) MgcTicket{};
    if (!t) return MGC_OUT_OF_MEMORY;
    t->refs.fetch_add(1, std::memory_order_relaxed);
    if (desc->retain_context) desc->retain_context(desc->context);
    {
        std::lock_guard<std::mutex> lock(session->mutex);
        if (session->stopping) {
            if (desc->release_context) desc->release_context(desc->context);
            delete t;
            return MGC_BUSY;
        }
        session->queue.push_back(Job{*desc, t});
        session->cv.notify_all();
    }
    *out = t;
    return MGC_ACCEPTED;
}

MgcStatus mgc_ticket_query(MgcTicket *ticket, MgcCompletion *out) {
    if (!ticket || !out || !valid_header(out->header, sizeof(*out))) return MGC_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(ticket->mutex);
    if (!ticket->done) return MGC_BUSY;
    *out = ticket->completion;
    return MGC_SUCCESS;
}

MgcStatus mgc_ticket_cancel(MgcTicket *ticket) {
    if (!ticket) return MGC_INVALID_ARGUMENT;
    ticket->cancelled.store(true, std::memory_order_release);
    return MGC_SUCCESS;
}

void mgc_ticket_release(MgcTicket *ticket) { ticket_dec(ticket); }

MgcStatus mgc_android_get_buffer(MgcLease *, AHardwareBuffer **out) {
    if (out) *out = nullptr;
    return MGC_UNSUPPORTED_CAPABILITY;
}
MgcStatus mgc_android_release_to_external(MgcLease *, int32_t *out_ready_fd) {
    if (out_ready_fd) *out_ready_fd = -1;
    return MGC_UNSUPPORTED_CAPABILITY;
}
MgcStatus mgc_android_set_acquire_fence(MgcLease *, int32_t) { return MGC_UNSUPPORTED_CAPABILITY; }
#if !defined(MOCK_OMIT_GUARDED_SYMBOLS)
MgcStatus mgc_android_set_guarded_producer_fence(MgcLease *, int32_t, uint64_t *gen) {
    if (gen) *gen = 0;
    return MGC_UNSUPPORTED_CAPABILITY;
}
MgcStatus mgc_android_finish_guarded_producer(MgcLease *, uint64_t, MgcStatus) {
    return MGC_UNSUPPORTED_CAPABILITY;
}
#endif

} // extern "C"
"""

MEDIA_CPP = r"""#include <meguviz/media.h>

#include <atomic>
#include <new>

struct MgmFrame {
    std::atomic<uint32_t> refs{1};
    MgmFrameDesc desc{};
};

extern "C" {

MgcStatus mgm_frame_create(const MgmFrameDesc *desc, MgmFrame **out) {
    if (out) *out = nullptr;
    if (!desc || !out || desc->header.struct_size < sizeof(*desc) ||
        desc->header.abi_major != MGC_ABI_MAJOR || !desc->content)
        return MGC_INVALID_ARGUMENT;
    auto *f = new (std::nothrow) MgmFrame{};
    if (!f) return MGC_OUT_OF_MEMORY;
    f->desc = *desc;
    f->desc.header = MGC_HEADER_INIT(MgmFrameDesc);
    mgc_lease_retain(desc->content);
    *out = f;
    return MGC_SUCCESS;
}

void mgm_frame_retain(MgmFrame *frame) {
    if (frame) frame->refs.fetch_add(1, std::memory_order_relaxed);
}

void mgm_frame_release(MgmFrame *frame) {
    if (frame && frame->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        MgcLease *content = frame->desc.content;
        delete frame;
        mgc_lease_release(content);
    }
}

MgcStatus mgm_frame_describe(MgmFrame *frame, MgmFrameDesc *out) {
    if (!frame || !out || out->header.struct_size < sizeof(*out) ||
        out->header.abi_major != MGC_ABI_MAJOR)
        return MGC_INVALID_ARGUMENT;
    *out = frame->desc;
    return MGC_SUCCESS;
}

} // extern "C"
"""

COMPUTE_CMAKE = r"""cmake_minimum_required(VERSION 3.25)
project(MeguvizCompute VERSION 1.0.0 LANGUAGES CXX)
include(GNUInstallDirs)
find_package(Threads REQUIRED)
option(MOCK_OMIT_GUARDED_SYMBOLS "Omit guarded producer symbols for negative Config tests" OFF)
add_library(mgc_core STATIC compute_mock.cpp)
target_compile_features(mgc_core PUBLIC cxx_std_17)
if(MOCK_OMIT_GUARDED_SYMBOLS)
  target_compile_definitions(mgc_core PRIVATE MOCK_OMIT_GUARDED_SYMBOLS)
endif()
target_include_directories(mgc_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mgc_core PUBLIC Threads::Threads)
set_target_properties(mgc_core PROPERTIES EXPORT_NAME core POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)
install(TARGETS mgc_core EXPORT MeguvizComputeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT MeguvizComputeTargets NAMESPACE MeguvizCompute:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizCompute)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/MeguvizComputeConfig.cmake"
  "include(CMakeFindDependencyMacro)\nfind_dependency(Threads)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/MeguvizComputeTargets.cmake\")\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/MeguvizComputeConfig.cmake"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizCompute)
"""

MEDIA_CMAKE = r"""cmake_minimum_required(VERSION 3.25)
project(MeguvizMedia VERSION 1.0.0 LANGUAGES CXX)
include(GNUInstallDirs)
find_package(MeguvizCompute CONFIG REQUIRED)
add_library(mgm_core STATIC media_mock.cpp)
target_compile_features(mgm_core PUBLIC cxx_std_17)
target_include_directories(mgm_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(mgm_core PUBLIC MeguvizCompute::core)
set_target_properties(mgm_core PROPERTIES EXPORT_NAME core POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)
install(TARGETS mgm_core EXPORT MeguvizMediaTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT MeguvizMediaTargets NAMESPACE MeguvizMedia:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMedia)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/MeguvizMediaConfig.cmake"
  "include(CMakeFindDependencyMacro)\nfind_dependency(MeguvizCompute CONFIG)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/MeguvizMediaTargets.cmake\")\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/MeguvizMediaConfig.cmake"
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMedia)
"""


def require(cond: bool, message: str) -> None:
    if not cond:
        raise RuntimeError(message)


def run_cmd(cmd, env=None, allow_fail=False, timeout=900):
    proc = subprocess.run([str(x) for x in cmd], env=env, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout, check=False)
    if not allow_fail and proc.returncode != 0:
        sys.stderr.write("+ " + " ".join(str(x) for x in cmd) + "\n")
        sys.stderr.write(proc.stdout[-3000:] + "\n" + proc.stderr[-3000:] + "\n")
        raise RuntimeError("command_failed:" + Path(str(cmd[0])).name)
    return proc


def git_porcelain() -> str | None:
    if not (ROOT / ".git").exists():
        return None
    proc = subprocess.run(["git", "-C", str(ROOT), "status", "--porcelain"],
                          capture_output=True, text=True, encoding="utf-8", errors="replace", check=False)
    return proc.stdout if proc.returncode == 0 else None


def write_receipt_atomic(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp_name = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                         dir=path.parent, prefix=".tmp-", suffix=".json",
                                         delete=False) as handle:
            tmp_name = handle.name
            handle.write(json.dumps(payload, indent=2) + "\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_name, path)
        tmp_name = None
    finally:
        if tmp_name is not None:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass


def materialize_mock_sdks(work: Path) -> tuple[Path, Path]:
    c_src = work / "mock_compute_src"
    (c_src / "include/meguviz").mkdir(parents=True, exist_ok=True)
    (c_src / "include/meguviz/compute.h").write_text(COMPUTE_H, encoding="utf-8", newline="\n")
    (c_src / "include/meguviz/compute_android.h").write_text(COMPUTE_ANDROID_H, encoding="utf-8", newline="\n")
    (c_src / "compute_mock.cpp").write_text(COMPUTE_CPP, encoding="utf-8", newline="\n")
    (c_src / "CMakeLists.txt").write_text(COMPUTE_CMAKE, encoding="utf-8", newline="\n")

    m_src = work / "mock_media_src"
    (m_src / "include/meguviz").mkdir(parents=True, exist_ok=True)
    (m_src / "include/meguviz/media.h").write_text(MEDIA_H, encoding="utf-8", newline="\n")
    (m_src / "media_mock.cpp").write_text(MEDIA_CPP, encoding="utf-8", newline="\n")
    (m_src / "CMakeLists.txt").write_text(MEDIA_CMAKE, encoding="utf-8", newline="\n")
    return c_src, m_src


def make_runtime_env(base_env: dict, prefixes: list[Path], extra: dict | None = None) -> dict:
    env = dict(base_env)
    if extra:
        env.update(extra)
    lib_dirs = []
    bin_dirs = []
    for p in prefixes:
        r = p.resolve()
        bin_dirs.append(str(r / "bin"))
        for sub in ("lib", "lib64"):
            lib_dirs.append(str(r / sub))
        lib_dir = r / "lib"
        if lib_dir.is_dir():
            for ma in sorted(lib_dir.glob("*-linux-gnu*")):
                if ma.is_dir():
                    lib_dirs.append(str(ma))
    if sys.platform == "win32":
        env["PATH"] = os.pathsep.join(bin_dirs) + os.pathsep + env.get("PATH", "")
    elif sys.platform.startswith("linux"):
        old = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = os.pathsep.join(lib_dirs) + (os.pathsep + old if old else "")
    return env


def parse_ctest_count(ctest_stdout: str) -> int:
    for line in ctest_stdout.splitlines():
        if "Total Tests:" in line:
            return int(line.rsplit(":", 1)[1].strip())
    raise RuntimeError("ctest_count_missing")


def check_installed_licenses(prefix: Path, package_name: str) -> None:
    lic_dir = prefix / "share" / package_name / "licenses"
    for fname in ("LICENSE", "LICENSE-APACHENC", "NOTICE"):
        require((lic_dir / fname).is_file(), f"missing_installed_license:{package_name}/{fname}")


def build_and_install_stack(work: Path, c_src: Path, m_src: Path, jobs: int,
                            build_type: str = "Release", extra_cmake: list[str] | None = None,
                            core_extra: list[str] | None = None, env=None):
    extra_cmake = list(extra_cmake or [])
    core_extra = list(core_extra or [])
    mem_prefix = work / "install-memory"
    comp_prefix = work / "install-compute"
    media_prefix = work / "install-media"

    run_cmd(["cmake", "-S", ROOT, "-B", work / "b-core",
             f"-DCMAKE_BUILD_TYPE={build_type}", "-DMGMEM_BUILD_TESTS=OFF",
             f"-DCMAKE_INSTALL_PREFIX={mem_prefix}", *extra_cmake, *core_extra], env=env)
    run_cmd(["cmake", "--build", work / "b-core", "--config", build_type, "--parallel", str(jobs)], env=env)
    run_cmd(["cmake", "--install", work / "b-core", "--config", build_type], env=env)

    run_cmd(["cmake", "-S", c_src, "-B", work / "b-comp",
             f"-DCMAKE_BUILD_TYPE={build_type}",
             f"-DCMAKE_INSTALL_PREFIX={comp_prefix}", *extra_cmake], env=env)
    run_cmd(["cmake", "--build", work / "b-comp", "--config", build_type, "--parallel", str(jobs)], env=env)
    run_cmd(["cmake", "--install", work / "b-comp", "--config", build_type], env=env)

    run_cmd(["cmake", "-S", m_src, "-B", work / "b-media",
             f"-DCMAKE_BUILD_TYPE={build_type}",
             f"-DCMAKE_PREFIX_PATH={comp_prefix}",
             f"-DCMAKE_INSTALL_PREFIX={media_prefix}", *extra_cmake], env=env)
    run_cmd(["cmake", "--build", work / "b-media", "--config", build_type, "--parallel", str(jobs)], env=env)
    run_cmd(["cmake", "--install", work / "b-media", "--config", build_type], env=env)
    return mem_prefix, comp_prefix, media_prefix


def run_extra_gpu_subprojects(work: Path, mem_prefix: Path, comp_prefix: Path,
                              jobs: int, build_type: str, extra_cmake: list[str], env) -> dict:
    subprojects = [
        ("guarded", "adapters/gpu_ahb_gles/tests/guarded", 5),
        ("integration", "adapters/gpu_ahb_gles/tests/integration", 4),
        ("alloc_count", "adapters/gpu_ahb_gles/tests/alloc_count", 1),
    ]
    counts = {}
    for name, rel, expected in subprojects:
        bdir = work / f"b-extra-{name}"
        run_cmd(["cmake", "-S", ROOT / rel, "-B", bdir,
                 f"-DCMAKE_BUILD_TYPE={build_type}",
                 f"-DCMAKE_PREFIX_PATH={mem_prefix};{comp_prefix}",
                 *extra_cmake], env=env)
        run_cmd(["cmake", "--build", bdir, "--config", build_type, "--parallel", str(jobs)], env=env)
        cnt = parse_ctest_count(run_cmd(["ctest", "--test-dir", bdir, "-C", build_type, "-N"], env=env).stdout)
        require(cnt == expected, f"extra_subproject_count_mismatch:{name}:{cnt}!={expected}")
        run_cmd(["ctest", "--test-dir", bdir, "-C", build_type, "--output-on-failure"], env=env)
        counts[name] = cnt
    return counts


def run_installed_consumers(work: Path, mem_prefix: Path, comp_prefix: Path, media_prefix: Path,
                            bridge_install_root: Path, jobs: int, build_type: str, extra_cmake: list[str], env) -> dict:
    c_bridge = bridge_install_root / "compute-bridge"
    m_bridge = bridge_install_root / "media-bridge"
    ch_bridge = bridge_install_root / "compute-host-bridge"

    check_installed_licenses(c_bridge, "MeguvizMemoryComputeReadBridge")
    check_installed_licenses(ch_bridge, "MeguvizMemoryComputeHostBridge")
    check_installed_licenses(m_bridge, "MeguvizMemoryMediaReadBridge")

    ic_comp = work / "b-ic-compute"
    run_cmd(["cmake", "-S", ROOT / "adapters/compute/tests/installed_consumer", "-B", ic_comp,
             f"-DCMAKE_BUILD_TYPE={build_type}",
             f"-DCMAKE_PREFIX_PATH={mem_prefix};{comp_prefix};{c_bridge}",
             *extra_cmake], env=env)
    run_cmd(["cmake", "--build", ic_comp, "--config", build_type, "--parallel", str(jobs)], env=env)
    exe_comp = ic_comp / build_type / "installed_bridge_consumer"
    if not exe_comp.exists():
        exe_comp = ic_comp / "installed_bridge_consumer"
    run_cmd([exe_comp], env=env)

    media_results = {}
    for req_arena in ("OFF", "ON"):
        bdir = work / f"b-ic-media-{req_arena}"
        run_cmd(["cmake", "-S", ROOT / "adapters/media/tests/installed_consumer", "-B", bdir,
                 f"-DCMAKE_BUILD_TYPE={build_type}", f"-DREQUIRE_ARENA={req_arena}",
                 f"-DCMAKE_PREFIX_PATH={mem_prefix};{comp_prefix};{media_prefix};{c_bridge};{m_bridge}",
                 *extra_cmake], env=env)
        run_cmd(["cmake", "--build", bdir, "--config", build_type, "--parallel", str(jobs)], env=env)
        for exe_name in ("media_bridge_system_consumer", "media_short_system_c", "media_short_system_cpp"):
            exe = bdir / build_type / exe_name
            if not exe.exists():
                exe = bdir / exe_name
            run_cmd([exe], env=env)
        media_results[f"REQUIRE_ARENA={req_arena}"] = "PASS"

    return {
        "compute_installed_consumer": "PASS",
        "media_installed_consumer": media_results,
        "installed_licenses_checked": [
            "MeguvizMemoryComputeReadBridge",
            "MeguvizMemoryComputeHostBridge",
            "MeguvizMemoryMediaReadBridge",
        ],
    }


def run_config_matrix(work: Path, c_src: Path, m_src: Path, mem_prefix: Path, comp_prefix: Path,
                      media_prefix: Path, bridge_install_root: Path, jobs: int, env) -> dict:
    c_bridge = bridge_install_root / "compute-bridge"
    ch_bridge = bridge_install_root / "compute-host-bridge"
    m_bridge = bridge_install_root / "media-bridge"
    mroot = work / "config-matrix"
    mroot.mkdir(parents=True, exist_ok=True)
    report = {}

    def probe_case(name: str, cmake_text: str, prefixes: list[Path],
                   expect_ok: bool, extra_args: list[str] | None = None,
                   must_contain: str | None = None, must_not_contain: str | None = None) -> None:
        sdir = mroot / f"s-{name}"
        bdir = mroot / f"b-{name}"
        sdir.mkdir(parents=True, exist_ok=True)
        (sdir / "CMakeLists.txt").write_text(cmake_text, encoding="utf-8", newline="\n")
        cmd = ["cmake", "-S", sdir, "-B", bdir, "-DCMAKE_BUILD_TYPE=Release",
               "-DCMAKE_PREFIX_PATH=" + ";".join(str(p) for p in prefixes)]
        if extra_args:
            cmd.extend(extra_args)
        proc = run_cmd(cmd, env=env, allow_fail=True)
        combined = proc.stdout + "\n" + proc.stderr
        if expect_ok:
            require(proc.returncode == 0, f"config_case_failed:{name}:{combined[-1000:]}")
        else:
            require(proc.returncode != 0, f"config_case_unexpectedly_passed:{name}")
        if must_contain is not None:
            collapsed = " ".join(combined.split())
            require(must_contain in collapsed,
                    f"config_case_missing_text:{name}:{must_contain}\n{combined[-1200:]}")
        if must_not_contain is not None:
            require(must_not_contain not in combined,
                    f"config_case_forbidden_text:{name}:{must_not_contain}\n{combined[-1200:]}")
        report[name] = "PASS"

    # 1. COMPONENTS positive + negative on compute_host
    probe_case(
        "compute_host_component_ok",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED COMPONENTS host_bridge)\n",
        [mem_prefix, comp_prefix, ch_bridge], True,
    )
    probe_case(
        "compute_host_component_bogus_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED COMPONENTS bogus_comp)\n",
        [mem_prefix, comp_prefix, ch_bridge], False,
    )

    # 2. QUIET suppresses Performing Test output & -Wold-style-cast -Werror passes
    old_style_flags = ["-DCMAKE_CXX_FLAGS=-Wold-style-cast -Werror"] if os.name != "nt" else []
    probe_case(
        "compute_quiet_and_old_style_cast",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeReadBridge CONFIG REQUIRED QUIET COMPONENTS read_bridge arena_read_bridge)\n",
        [mem_prefix, comp_prefix, c_bridge], True,
        extra_args=old_style_flags, must_not_contain="Performing Test",
    )
    probe_case(
        "compute_host_quiet_and_old_style_cast",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED QUIET COMPONENTS host_bridge)\n",
        [mem_prefix, comp_prefix, ch_bridge], True,
        extra_args=old_style_flags, must_not_contain="Performing Test",
    )

    # 3. Pure-C consumer friendly rejection (compute, compute_host, media)
    probe_case(
        "compute_pure_c_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES C)\n"
        "find_package(MeguvizMemoryComputeReadBridge CONFIG REQUIRED)\n",
        [mem_prefix, comp_prefix, c_bridge], False,
        must_contain="requires a C++ compiler",
    )
    probe_case(
        "compute_host_pure_c_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES C)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED)\n",
        [mem_prefix, comp_prefix, ch_bridge], False,
        must_contain="requires a C++ compiler",
    )
    probe_case(
        "media_pure_c_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES C)\n"
        "find_package(MeguvizMemoryMediaReadBridge CONFIG REQUIRED)\n",
        [mem_prefix, comp_prefix, media_prefix, c_bridge, m_bridge], False,
        must_contain="MeguvizMemoryMediaReadBridge requires a C++ compiler",
    )

    # 4. Old Memory SDK lacking checked external release rejected by ComputeReadBridgeConfig
    old_mem_src = mroot / "old-mem-src"
    old_mem_prefix = mroot / "old-mem-install"
    (old_mem_src / "include/mgmem").mkdir(parents=True, exist_ok=True)
    (old_mem_src / "include/mgmem/mgmem.h").write_text("#define MGMEM_ABI_MAJOR 1u\n", encoding="utf-8")
    (old_mem_src / "stub.c").write_text("int old_mem_stub(void) { return 0; }\n", encoding="utf-8")
    (old_mem_src / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\nproject(MeguvizMemory LANGUAGES C)\ninclude(GNUInstallDirs)\n"
        "add_library(mgmem STATIC stub.c)\n"
        "target_include_directories(mgmem PUBLIC $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)\n"
        "install(TARGETS mgmem EXPORT MeguvizMemoryTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})\n"
        "install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})\n"
        "install(EXPORT MeguvizMemoryTargets NAMESPACE MeguvizMemory:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemory)\n"
        "file(WRITE \"${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryConfig.cmake\" "
        "\"include(\\\"\\${CMAKE_CURRENT_LIST_DIR}/MeguvizMemoryTargets.cmake\\\")\\n\")\n"
        "install(FILES \"${CMAKE_CURRENT_BINARY_DIR}/MeguvizMemoryConfig.cmake\" "
        "DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizMemory)\n",
        encoding="utf-8",
    )
    run_cmd(["cmake", "-S", old_mem_src, "-B", mroot / "b-old-mem", "-DCMAKE_BUILD_TYPE=Release",
             f"-DCMAKE_INSTALL_PREFIX={old_mem_prefix}"], env=env)
    run_cmd(["cmake", "--build", mroot / "b-old-mem", "--parallel", str(jobs)], env=env)
    run_cmd(["cmake", "--install", mroot / "b-old-mem"], env=env)
    probe_case(
        "compute_old_memory_sdk_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeReadBridge CONFIG REQUIRED)\n",
        [old_mem_prefix, comp_prefix, c_bridge], False,
        must_contain="checked external release",
    )

    # 5. Old Compute SDK lacking mgc_resource_import_host_v1 rejected by ComputeHostBridgeConfig
    old_comp_src = mroot / "old-comp-src"
    old_comp_prefix = mroot / "old-comp-install"
    (old_comp_src / "include/meguviz").mkdir(parents=True, exist_ok=True)
    (old_comp_src / "include/meguviz/compute.h").write_text("#define MGC_ABI_MAJOR 1u\n", encoding="utf-8")
    (old_comp_src / "stub.cpp").write_text("extern \"C\" int old_comp_stub() { return 0; }\n", encoding="utf-8")
    (old_comp_src / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\nproject(MeguvizCompute LANGUAGES CXX)\ninclude(GNUInstallDirs)\n"
        "add_library(mgc_core STATIC stub.cpp)\n"
        "target_include_directories(mgc_core PUBLIC $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)\n"
        "set_target_properties(mgc_core PROPERTIES EXPORT_NAME core)\n"
        "install(TARGETS mgc_core EXPORT MeguvizComputeTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})\n"
        "install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})\n"
        "install(EXPORT MeguvizComputeTargets NAMESPACE MeguvizCompute:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizCompute)\n"
        "file(WRITE \"${CMAKE_CURRENT_BINARY_DIR}/MeguvizComputeConfig.cmake\" "
        "\"include(\\\"\\${CMAKE_CURRENT_LIST_DIR}/MeguvizComputeTargets.cmake\\\")\\n\")\n"
        "install(FILES \"${CMAKE_CURRENT_BINARY_DIR}/MeguvizComputeConfig.cmake\" "
        "DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/MeguvizCompute)\n",
        encoding="utf-8",
    )
    run_cmd(["cmake", "-S", old_comp_src, "-B", mroot / "b-old-comp", "-DCMAKE_BUILD_TYPE=Release",
             f"-DCMAKE_INSTALL_PREFIX={old_comp_prefix}"], env=env)
    run_cmd(["cmake", "--build", mroot / "b-old-comp", "--parallel", str(jobs)], env=env)
    run_cmd(["cmake", "--install", mroot / "b-old-comp"], env=env)
    probe_case(
        "compute_host_old_compute_sdk_reject",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED)\n",
        [mem_prefix, old_comp_prefix, ch_bridge], False,
        must_contain="mgc_resource_import_host_v1",
    )

    # 6. Static Core (BUILD_SHARED_LIBS=OFF) compatibility with Compute + Host + Media configs
    st_mem, st_comp, st_media = build_and_install_stack(
        mroot / "static-stack", c_src, m_src, jobs,
        build_type="Release", core_extra=["-DBUILD_SHARED_LIBS=OFF"], env=env,
    )
    probe_case(
        "static_core_config_ok",
        "cmake_minimum_required(VERSION 3.25)\nproject(T LANGUAGES CXX)\n"
        "find_package(MeguvizMemoryComputeReadBridge CONFIG REQUIRED COMPONENTS read_bridge arena_read_bridge)\n"
        "find_package(MeguvizMemoryComputeHostBridge CONFIG REQUIRED COMPONENTS host_bridge)\n"
        "find_package(MeguvizMemoryMediaReadBridge CONFIG REQUIRED COMPONENTS read_bridge arena_read_bridge)\n",
        [st_mem, st_comp, st_media, c_bridge, ch_bridge, m_bridge], True,
    )

    return report


def run_sanitizer_suite(work: Path, c_src: Path, m_src: Path, san: str, jobs: int, werror: bool) -> dict:
    if san == "asan":
        flags = "-fsanitize=address,undefined -fno-omit-frame-pointer"
        extra_env = {
            "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
            "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
        }
    elif san == "tsan":
        flags = "-fsanitize=thread -fno-omit-frame-pointer"
        extra_env = {"TSAN_OPTIONS": "halt_on_error=1:second_deadlock_stack=1"}
    else:
        raise ValueError(f"unsupported sanitizer: {san}")

    sdir = work / f"san-{san}"
    s_cmake = [
        f"-DCMAKE_C_FLAGS={flags}",
        f"-DCMAKE_CXX_FLAGS={flags}",
        f"-DCMAKE_EXE_LINKER_FLAGS={flags}",
        f"-DCMAKE_SHARED_LINKER_FLAGS={flags}",
    ]
    if werror:
        s_cmake.append("-DCMAKE_COMPILE_WARNING_AS_ERROR=ON")
    base_env = make_runtime_env(os.environ, [], extra=extra_env)
    s_mem, s_comp, s_media = build_and_install_stack(
        sdir, c_src, m_src, jobs, build_type="RelWithDebInfo", extra_cmake=s_cmake, env=base_env,
    )
    s_env = make_runtime_env(os.environ, [s_mem, s_comp, s_media], extra=extra_env)

    va_receipt = sdir / "va-receipt.json"
    va_cmd = [
        sys.executable, str(ROOT / "tools/verify_adapters.py"),
        "--strict",
        "--memory-prefix", str(s_mem),
        "--compute-prefix", str(s_comp),
        "--media-prefix", str(s_media),
        "--build-root", str(sdir / "va"),
        "--config", "RelWithDebInfo",
        "--jobs", str(jobs),
        "--cmake-arg", "-DMGMEM_COMPUTE_BRIDGE_REQUIRE_CONTENT_LIFETIME_TEST=ON",
        "--receipt", str(va_receipt),
    ]
    for arg in s_cmake:
        va_cmd.extend(["--cmake-arg", arg])
    run_cmd(va_cmd, env=s_env)
    va_data = json.loads(va_receipt.read_text(encoding="utf-8"))
    require(va_data["state"] == "PASS", f"sanitizer_verify_adapters_failed:{san}")
    main_tests = sum(s["tests"] or 0 for s in va_data["steps"] if s["status"] == "PASS")
    require(main_tests == 59, f"sanitizer_main_count:{san}:{main_tests}")

    extra_counts = run_extra_gpu_subprojects(sdir, s_mem, s_comp, jobs, "RelWithDebInfo", s_cmake, s_env)
    return {
        "state": "PASS",
        "main_bridge_ctests": main_tests,
        "extra_subprojects": extra_counts,
        "total_ctests": main_tests + sum(extra_counts.values()),
    }


def run_android_ndk_suite(work: Path, c_src: Path, ndk_path: Path, abis: list[str],
                          jobs: int, werror: bool) -> dict:
    tc = ndk_path / "build/cmake/android.toolchain.cmake"
    require(tc.is_file(), f"ndk_toolchain_missing:{tc}")
    results = {}
    werror_args = ["-DCMAKE_COMPILE_WARNING_AS_ERROR=ON"] if werror else []

    for abi in abis:
        ndir = work / f"ndk-{abi}"
        n_mem = ndir / "install-mem"
        n_comp = ndir / "install-comp"
        n_comp_old = ndir / "install-comp-noguard"
        n_ahb = ndir / "install-ahb"
        n_gpu = ndir / "install-gpu"
        n_gles = ndir / "install-gles"
        common_ndk = [
            f"-DCMAKE_TOOLCHAIN_FILE={tc}",
            f"-DANDROID_ABI={abi}",
            "-DANDROID_PLATFORM=android-26",
            "-DANDROID_STL=c++_static",
            "-DCMAKE_BUILD_TYPE=Release",
            "-GNinja",
        ]

        run_cmd(["cmake", "-S", ROOT, "-B", ndir / "b-mem", *common_ndk,
                 "-DMGMEM_BUILD_TESTS=OFF", f"-DCMAKE_INSTALL_PREFIX={n_mem}"])
        run_cmd(["cmake", "--build", ndir / "b-mem", "--parallel", str(jobs)])
        run_cmd(["cmake", "--install", ndir / "b-mem"])

        run_cmd(["cmake", "-S", c_src, "-B", ndir / "b-comp", *common_ndk,
                 f"-DCMAKE_INSTALL_PREFIX={n_comp}"])
        run_cmd(["cmake", "--build", ndir / "b-comp", "--parallel", str(jobs)])
        run_cmd(["cmake", "--install", ndir / "b-comp"])

        abi_info = {"api24_rejected": False, "api24_native_level_rejected": False}
        if abi == abis[0]:
            # Negative check 1: ANDROID_PLATFORM=android-24
            neg = run_cmd([
                "cmake", "-S", ROOT / "adapters/compute_ahb", "-B", ndir / "b-neg-24",
                f"-DCMAKE_TOOLCHAIN_FILE={tc}", f"-DANDROID_ABI={abi}",
                "-DANDROID_PLATFORM=android-24", "-DANDROID_STL=c++_static", "-GNinja",
                f"-DCMAKE_FIND_ROOT_PATH={n_mem};{n_comp}",
                f"-DCMAKE_PREFIX_PATH={n_mem};{n_comp}",
            ], allow_fail=True)
            require(neg.returncode != 0 and "API 26" in (neg.stdout + neg.stderr),
                    f"expected_api24_reject:{neg.stderr[-500:]}")
            abi_info["api24_rejected"] = True

            # Negative check 2: ANDROID_NATIVE_API_LEVEL=24 fallback in compute_gpu_ahb
            neg2 = run_cmd([
                "cmake", "-S", ROOT / "adapters/compute_gpu_ahb", "-B", ndir / "b-neg-24-native",
                f"-DCMAKE_TOOLCHAIN_FILE={tc}", f"-DANDROID_ABI={abi}",
                "-DANDROID_NATIVE_API_LEVEL=24", "-DANDROID_STL=c++_static", "-GNinja",
                f"-DCMAKE_FIND_ROOT_PATH={n_mem};{n_comp}",
                f"-DCMAKE_PREFIX_PATH={n_mem};{n_comp}",
            ], allow_fail=True)
            require(neg2.returncode != 0 and "API 26" in (neg2.stdout + neg2.stderr),
                    f"expected_api24_native_reject:{neg2.stderr[-500:]}")
            abi_info["api24_native_level_rejected"] = True

        # Build & install compute_ahb, compute_gpu_ahb, gpu_ahb_gles(GUARDED=ON)
        run_cmd(["cmake", "-S", ROOT / "adapters/compute_ahb", "-B", ndir / "b-ahb", *common_ndk,
                 *werror_args,
                 f"-DCMAKE_FIND_ROOT_PATH={n_mem};{n_comp}",
                 f"-DCMAKE_PREFIX_PATH={n_mem};{n_comp}",
                 f"-DCMAKE_INSTALL_PREFIX={n_ahb}"])
        run_cmd(["cmake", "--build", ndir / "b-ahb", "--parallel", str(jobs)])
        run_cmd(["cmake", "--install", ndir / "b-ahb"])
        check_installed_licenses(n_ahb, "MeguvizMemoryAhbReadBridge")

        run_cmd(["cmake", "-S", ROOT / "adapters/compute_gpu_ahb", "-B", ndir / "b-gpu", *common_ndk,
                 *werror_args,
                 f"-DCMAKE_FIND_ROOT_PATH={n_mem};{n_comp}",
                 f"-DCMAKE_PREFIX_PATH={n_mem};{n_comp}",
                 f"-DCMAKE_INSTALL_PREFIX={n_gpu}"])
        run_cmd(["cmake", "--build", ndir / "b-gpu", "--parallel", str(jobs)])
        run_cmd(["cmake", "--install", ndir / "b-gpu"])
        check_installed_licenses(n_gpu, "MeguvizMemoryGpuAhbBridge")

        run_cmd(["cmake", "-S", ROOT / "adapters/gpu_ahb_gles", "-B", ndir / "b-gles", *common_ndk,
                 *werror_args, "-DMGMEM_AHB_GLES_GUARDED=ON",
                 f"-DCMAKE_FIND_ROOT_PATH={n_mem};{n_comp};{n_gpu}",
                 f"-DCMAKE_PREFIX_PATH={n_mem};{n_comp};{n_gpu}",
                 f"-DCMAKE_INSTALL_PREFIX={n_gles}"])
        run_cmd(["cmake", "--build", ndir / "b-gles", "--parallel", str(jobs)])
        run_cmd(["cmake", "--install", ndir / "b-gles"])
        check_installed_licenses(n_gles, "MeguvizMemoryAhbGlesUpload")

        if abi == abis[0]:
            # Positive NDK Config COMPONENTS + QUIET + -Wold-style-cast -Werror
            pos_src = ndir / "s-ndk-cfg-ok"
            pos_src.mkdir(parents=True, exist_ok=True)
            (pos_src / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.25)\nproject(NdkCfgOk LANGUAGES CXX)\n"
                "find_package(MeguvizMemoryAhbReadBridge CONFIG REQUIRED QUIET COMPONENTS read_bridge)\n"
                "find_package(MeguvizMemoryGpuAhbBridge CONFIG REQUIRED QUIET COMPONENTS gpu_ahb)\n"
                "find_package(MeguvizMemoryAhbGlesUpload CONFIG REQUIRED QUIET COMPONENTS upload guarded)\n",
                encoding="utf-8",
            )
            pos_prefixes = f"{n_mem};{n_comp};{n_ahb};{n_gpu};{n_gles}"
            pos_proc = run_cmd([
                "cmake", "-S", pos_src, "-B", ndir / "b-ndk-cfg-ok", *common_ndk,
                "-DCMAKE_CXX_FLAGS=-Wold-style-cast -Wsign-conversion -Werror",
                f"-DCMAKE_FIND_ROOT_PATH={pos_prefixes}",
                f"-DCMAKE_PREFIX_PATH={pos_prefixes}",
            ])
            require("Performing Test" not in (pos_proc.stdout + pos_proc.stderr),
                    "ndk_quiet_leaked_performing_test")

            # Negative: pure-C consumer rejected on compute_gpu_ahb and gpu_ahb_gles
            for pkg, pfx in (
                ("MeguvizMemoryGpuAhbBridge", f"{n_mem};{n_comp};{n_gpu}"),
                ("MeguvizMemoryAhbGlesUpload", f"{n_mem};{n_comp};{n_gpu};{n_gles}"),
            ):
                cs = ndir / f"s-c-{pkg}"
                cs.mkdir(parents=True, exist_ok=True)
                (cs / "CMakeLists.txt").write_text(
                    f"cmake_minimum_required(VERSION 3.25)\nproject(NdkC LANGUAGES C)\n"
                    f"find_package({pkg} CONFIG REQUIRED)\n",
                    encoding="utf-8",
                )
                cproc = run_cmd([
                    "cmake", "-S", cs, "-B", ndir / f"b-c-{pkg}", *common_ndk,
                    f"-DCMAKE_FIND_ROOT_PATH={pfx}", f"-DCMAKE_PREFIX_PATH={pfx}",
                ], allow_fail=True)
                require(cproc.returncode != 0 and "requires a C++ compiler" in (cproc.stdout + cproc.stderr),
                        f"ndk_pure_c_reject_failed:{pkg}")

            # Negative: Compute SDK without guarded symbols must fail COMPONENTS guarded re-probe
            run_cmd(["cmake", "-S", c_src, "-B", ndir / "b-comp-noguard", *common_ndk,
                     "-DMOCK_OMIT_GUARDED_SYMBOLS=ON", f"-DCMAKE_INSTALL_PREFIX={n_comp_old}"])
            run_cmd(["cmake", "--build", ndir / "b-comp-noguard", "--parallel", str(jobs)])
            run_cmd(["cmake", "--install", ndir / "b-comp-noguard"])
            gs = ndir / "s-guarded-old"
            gs.mkdir(parents=True, exist_ok=True)
            (gs / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.25)\nproject(NdkGuardOld LANGUAGES CXX)\n"
                "find_package(MeguvizMemoryAhbGlesUpload CONFIG REQUIRED COMPONENTS guarded)\n",
                encoding="utf-8",
            )
            g_prefixes = f"{n_mem};{n_comp_old};{n_gpu};{n_gles}"
            gproc = run_cmd([
                "cmake", "-S", gs, "-B", ndir / "b-guarded-old", *common_ndk,
                f"-DCMAKE_FIND_ROOT_PATH={g_prefixes}", f"-DCMAKE_PREFIX_PATH={g_prefixes}",
            ], allow_fail=True)
            require(gproc.returncode != 0, "expected_guarded_reprobe_reject")
            abi_info["config_checks"] = "PASS"

        abi_info["state"] = "PASS"
        results[abi] = abi_info
    return results


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sanitize", choices=("none", "asan", "tsan", "both"), default="none")
    ap.add_argument("--android-ndk", type=Path, help="optional Android NDK root for cross-compile verification")
    ap.add_argument("--android-abis", default="arm64-v8a,armeabi-v7a",
                    help="comma-separated Android ABIs when --android-ndk is provided")
    ap.add_argument("--werror", dest="werror", action="store_true", default=True)
    ap.add_argument("--no-werror", dest="werror", action="store_false")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--keep-temp", action="store_true")
    ap.add_argument("--receipt", type=Path)
    args = ap.parse_args(argv)

    if args.jobs < 1:
        print("verify_adapters_mock_ci: --jobs must be >= 1", file=sys.stderr)
        return 2

    status_before = git_porcelain()
    temp_dir = Path(tempfile.mkdtemp(prefix="mgmem-mock-ci-"))
    receipt_payload = {
        "schema_version": 1,
        "scope": "CI_MOCK_SDK_CONTRACT_ONLY",
        "real_external_sdk_qualified": False,
        "state": "FAIL",
        "host_ctests": 0,
        "installed_consumers": {},
        "config_negative_matrix": {},
        "sanitizers": {},
        "android_ndk": {},
        "repo_pollution_clean": False,
    }

    failed = False
    try:
        c_src, m_src = materialize_mock_sdks(temp_dir)
        werror_args = ["-DCMAKE_COMPILE_WARNING_AS_ERROR=ON"] if args.werror else []

        mem_prefix, comp_prefix, media_prefix = build_and_install_stack(
            temp_dir / "host", c_src, m_src, args.jobs, build_type="Release",
        )
        host_env = make_runtime_env(os.environ, [mem_prefix, comp_prefix, media_prefix])

        # Stage 2: Drive upgraded tools/verify_adapters.py --strict
        va_build = temp_dir / "host/va"
        va_receipt = temp_dir / "host/va-receipt.json"
        va_cmd = [
            sys.executable, str(ROOT / "tools/verify_adapters.py"),
            "--strict",
            "--memory-prefix", str(mem_prefix),
            "--compute-prefix", str(comp_prefix),
            "--media-prefix", str(media_prefix),
            "--build-root", str(va_build),
            "--config", "Release",
            "--jobs", str(args.jobs),
            "--cmake-arg", "-DMGMEM_COMPUTE_BRIDGE_REQUIRE_CONTENT_LIFETIME_TEST=ON",
            "--receipt", str(va_receipt),
        ]
        for wa in werror_args:
            va_cmd.extend(["--cmake-arg", wa])
        run_cmd(va_cmd, env=host_env)
        va_data = json.loads(va_receipt.read_text(encoding="utf-8"))
        require(va_data["state"] == "PASS", "verify_adapters_host_failed")
        main_tests = sum(s["tests"] or 0 for s in va_data["steps"] if s["status"] == "PASS")
        require(main_tests == 59, f"host_main_tests_mismatch:{main_tests}")

        # Stage 3: 5 extra subprojects (guarded + integration + alloc_count + 2 installed_consumers)
        extra_counts = run_extra_gpu_subprojects(
            temp_dir / "host", mem_prefix, comp_prefix, args.jobs, "Release", werror_args, host_env,
        )
        receipt_payload["host_ctests"] = main_tests + sum(extra_counts.values())
        require(receipt_payload["host_ctests"] == 69,
                f"host_total_ctests_mismatch:{receipt_payload['host_ctests']}")

        receipt_payload["installed_consumers"] = run_installed_consumers(
            temp_dir / "host", mem_prefix, comp_prefix, media_prefix,
            va_build / "install", args.jobs, "Release", werror_args, host_env,
        )

        # Stage 4: CMake Config positive/negative matrix
        receipt_payload["config_negative_matrix"] = run_config_matrix(
            temp_dir / "host", c_src, m_src, mem_prefix, comp_prefix, media_prefix,
            va_build / "install", args.jobs, host_env,
        )

        # Stage 5: Optional sanitizers
        if args.sanitize != "none":
            san_list = ("asan", "tsan") if args.sanitize == "both" else (args.sanitize,)
            for san in san_list:
                receipt_payload["sanitizers"][san] = run_sanitizer_suite(
                    temp_dir, c_src, m_src, san, args.jobs, args.werror,
                )

        # Stage 6: Optional Android NDK cross-compile
        if args.android_ndk:
            abis = [a.strip() for a in args.android_abis.split(",") if a.strip()]
            require(bool(abis), "android_abis_empty")
            receipt_payload["android_ndk"] = run_android_ndk_suite(
                temp_dir, c_src, args.android_ndk.resolve(), abis, args.jobs, args.werror,
            )

        receipt_payload["state"] = "PASS"
    except Exception as exc:
        failed = True
        receipt_payload["error"] = str(exc)
        print(f"FAIL verify_adapters_mock_ci: {exc}", file=sys.stderr)
    finally:
        if not args.keep_temp:
            shutil.rmtree(temp_dir, ignore_errors=True)
        else:
            print(f"kept temp dir: {temp_dir}", file=sys.stderr)

    status_after = git_porcelain()
    clean = (status_before == status_after)
    receipt_payload["repo_pollution_clean"] = clean
    if not clean:
        receipt_payload["state"] = "FAIL"
        failed = True
        print("FAIL verify_adapters_mock_ci: repository tree modified during run", file=sys.stderr)

    if args.receipt:
        write_receipt_atomic(args.receipt, receipt_payload)

    print(json.dumps({
        "scope": receipt_payload["scope"],
        "real_external_sdk_qualified": receipt_payload["real_external_sdk_qualified"],
        "state": receipt_payload["state"],
        "host_ctests": receipt_payload["host_ctests"],
        "config_checks": len(receipt_payload["config_negative_matrix"]),
        "sanitizers": list(receipt_payload["sanitizers"].keys()),
        "android_abis": list(receipt_payload["android_ndk"].keys()),
        "repo_pollution_clean": receipt_payload["repo_pollution_clean"],
    }))
    return 0 if not failed else 1


if __name__ == "__main__":
    raise SystemExit(main())
