// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace mgmem_dex_trace {
void observed(std::span<const uint8_t> input, uint64_t offset, uint32_t site) noexcept;
inline uint8_t load(std::span<const uint8_t> input, uint64_t offset, uint32_t site) noexcept {
    if (offset > (std::numeric_limits<std::size_t>::max)() ||
        static_cast<std::size_t>(offset) >= input.size()) {
        observed(input, offset, site);
        return 0;
    }
    const uint8_t value = input[static_cast<std::size_t>(offset)];
    observed(input, offset, site);
    return value;
}
}
