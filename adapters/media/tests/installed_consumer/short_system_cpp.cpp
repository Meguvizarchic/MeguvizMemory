// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/media_read.h>

#include <cstdint>

namespace {
void on_error(void *context, int32_t status) {
    (void)context;
    (void)status;
}
} // namespace

int main() {
    const auto first = mgmem_compute_read(nullptr, nullptr, 1, on_error, nullptr);
    const auto second = mgmem_media_read(nullptr, nullptr, 2, on_error, nullptr);
    if (first.status != MGMEM_INVALID_ARGUMENT || first.owner.id != 0 || first.origin_status != 0) return 1;
    if (second.status != MGMEM_INVALID_ARGUMENT || second.owner.id != 0 || second.origin_status != 0) return 2;
    const auto third = mgmem::compute::read(nullptr, nullptr, 1, on_error, nullptr);
    const auto fourth = mgmem::media::read(nullptr, nullptr, 2, on_error, nullptr);
    if (third.status != MGMEM_INVALID_ARGUMENT || third.owner.id != 0 || third.origin_status != 0) return 3;
    if (fourth.status != MGMEM_INVALID_ARGUMENT || fourth.owner.id != 0 || fourth.origin_status != 0) return 4;
#if defined(MGMEM_TEST_INSTALLED_ARENA)
    const auto fifth = mgmem_compute_read_arena(nullptr, nullptr, 1, on_error, nullptr);
    const auto sixth = mgmem_media_read_arena(nullptr, nullptr, 2, on_error, nullptr);
    if (fifth.status != MGMEM_INVALID_ARGUMENT || fifth.owner.id != 0 || fifth.origin_status != 0) return 5;
    if (sixth.status != MGMEM_INVALID_ARGUMENT || sixth.owner.id != 0 || sixth.origin_status != 0) return 6;
    const auto seventh = mgmem::compute::read_arena(nullptr, nullptr, 1, on_error, nullptr);
    const auto eighth = mgmem::media::read_arena(nullptr, nullptr, 2, on_error, nullptr);
    if (seventh.status != MGMEM_INVALID_ARGUMENT || seventh.owner.id != 0 || seventh.origin_status != 0) return 7;
    if (eighth.status != MGMEM_INVALID_ARGUMENT || eighth.owner.id != 0 || eighth.origin_status != 0) return 8;
#endif
    return 0;
}
