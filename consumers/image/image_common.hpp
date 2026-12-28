// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_IMAGE_COMMON_HPP
#define MGMEM_IMAGE_COMMON_HPP

#include <cstddef>
#include <cstdint>
#include <istream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace mgmem_image_common {

inline void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

inline uint64_t multiply(uint64_t left, uint64_t right) {
    require(right == 0 || left <= UINT64_MAX / right, "size overflow");
    return left * right;
}

inline bool whitespace(unsigned char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline uint64_t number(const std::string &text) {
    require(!text.empty(), "empty number");
    uint64_t value = 0;
    for (char digit : text) {
        require(digit >= '0' && digit <= '9', "invalid number");
        const auto n = static_cast<unsigned>(digit - '0');
        require(value <= (UINT64_MAX - n) / 10, "number overflow");
        value = value * 10 + n;
    }
    return value;
}

inline std::string token(std::istream &input) {
    std::string result;
    char c = 0;
    while (input.get(c)) {
        if (c == '#') {
            std::string comment;
            std::getline(input, comment);
            continue;
        }
        if (!whitespace(static_cast<unsigned char>(c))) {
            result += c;
            break;
        }
    }
    while (input.get(c)) {
        if (whitespace(static_cast<unsigned char>(c))) {
            if (c == '\r' && input.peek() == '\n') input.get();
            break;
        }
        require(result.size() < 32, "oversized PPM token");
        result += c;
    }
    require(!result.empty(), "truncated PPM header");
    return result;
}

inline std::string token(const std::vector<uint8_t> &bytes, std::size_t &offset) {
    while (offset < bytes.size()) {
        if (bytes[offset] == '#') {
            while (offset < bytes.size() && bytes[offset] != '\n') ++offset;
        } else if (whitespace(bytes[offset])) {
            ++offset;
        } else {
            break;
        }
    }
    std::string result;
    while (offset < bytes.size() && !whitespace(bytes[offset])) {
        require(result.size() < 32, "oversized PPM token");
        result += static_cast<char>(bytes[offset++]);
    }
    require(!result.empty() && offset < bytes.size(), "truncated PPM header");
    const uint8_t delimiter = bytes[offset++];
    if (delimiter == '\r' && offset < bytes.size() && bytes[offset] == '\n') ++offset;
    return result;
}

// Distinct non-ADL name so <iomanip>/<filesystem> cannot hijack calls to std::quoted.
inline std::string json_quote(const std::string &text) {
    std::string result = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') {
            result += '\\';
            result += static_cast<char>(c);
        } else if (c >= 32 && c < 127) {
            result += static_cast<char>(c);
        } else {
            result += '?';
        }
    }
    return result + '"';
}

} // namespace mgmem_image_common
#endif
