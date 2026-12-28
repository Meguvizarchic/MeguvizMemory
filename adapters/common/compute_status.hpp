// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_INTERNAL_COMPUTE_STATUS_HPP
#define MGMEM_INTERNAL_COMPUTE_STATUS_HPP

#include <mgmem/mgmem.h>
#include <meguviz/compute.h>

#include <cstddef>

namespace mgmem_detail {
/* Internal helper shared by in-tree adapters at build time only; never
 * installed as a public header. MGC_ACCEPTED is intentionally excluded so
 * synchronous APIs cannot misreport MGC_ACCEPTED as MGMEM_OK. */
inline mgmem_status translate_compute_status(MgcStatus status) noexcept {
    switch (status) {
    case MGC_SUCCESS: return MGMEM_OK;
    case MGC_INVALID_ARGUMENT:
    case MGC_INCOMPATIBLE_DOMAIN: return MGMEM_INVALID_ARGUMENT;
    case MGC_BUSY:
    case MGC_BACKPRESSURE: return MGMEM_BUSY;
    case MGC_OUT_OF_MEMORY: return MGMEM_OUT_OF_MEMORY;
    case MGC_TIMEOUT: return MGMEM_TIMEOUT;
    case MGC_UNSUPPORTED_ABI:
    case MGC_UNSUPPORTED_CAPABILITY: return MGMEM_UNSUPPORTED;
    default: return MGMEM_PROVIDER_ERROR;
    }
}

template<class Header>
inline bool valid_compute_header(const Header &header, std::size_t min_size) noexcept {
    return header.struct_size >= min_size && header.abi_major == MGC_ABI_MAJOR;
}
} // namespace mgmem_detail

#endif
