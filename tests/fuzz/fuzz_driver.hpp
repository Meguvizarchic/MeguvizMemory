// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_TESTS_FUZZ_DRIVER_HPP
#define MGMEM_TESTS_FUZZ_DRIVER_HPP

#include <algorithm>
#include <cinttypes>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

namespace mgmem_fuzz {

struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) noexcept : state(seed ? seed : 0x9e3779b97f4a7c15ull) {}
    uint64_t next64() noexcept {
        uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    uint8_t next8() noexcept { return static_cast<uint8_t>(next64()); }
    size_t uniform(size_t bound) noexcept { return bound ? static_cast<size_t>(next64() % bound) : 0; }
};

struct ByteStream {
    const uint8_t *ptr;
    size_t len;
    size_t pos = 0;

    ByteStream(const uint8_t *p, size_t n) noexcept : ptr(p), len(n) {}
    bool empty() const noexcept { return pos >= len; }

    uint8_t u8() noexcept {
        if (pos >= len) return 0;
        return ptr[pos++];
    }
    uint16_t u16() noexcept {
        const uint16_t lo = u8();
        const uint16_t hi = u8();
        return static_cast<uint16_t>(lo | (hi << 8));
    }
    uint64_t u64() noexcept {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(u8()) << (i * 8);
        return v;
    }
    size_t pick(size_t n) noexcept { return n ? static_cast<size_t>(u8()) % n : 0; }
    bool bit() noexcept { return (u8() & 1u) != 0; }
};

struct CrashState {
    const char *target = "unknown";
    const char *crash_dir = nullptr;
    uint64_t seed = 0;
    uint64_t iter = 0;
    const uint8_t *data = nullptr;
    size_t size = 0;
};

inline CrashState &crash_state() noexcept {
    static CrashState s{};
    return s;
}

inline void maybe_dump_crash_input() noexcept {
    const auto &st = crash_state();
    // Never write to disk unless --crash-dir was explicitly provided.
    if (!st.crash_dir || !*st.crash_dir || !st.data) return;
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/crash_%s_seed%" PRIu64 "_iter%" PRIu64 ".bin",
                  st.crash_dir, st.target, st.seed, st.iter);
    std::FILE *f = nullptr;
#if defined(_MSC_VER)
    if (fopen_s(&f, path, "wb") != 0) f = nullptr;
#else
    f = std::fopen(path, "wb");
#endif
    if (f) {
        if (st.size) (void)std::fwrite(st.data, 1, st.size, f);
        std::fclose(f);
    }
    std::fprintf(stderr, "\n[FUZZ-CRASH] target=%s seed=%" PRIu64 " iter=%" PRIu64 " len=%zu saved=%s\n",
                 st.target, st.seed, st.iter, st.size, path);
    std::fflush(stderr);
}

#define MGMEM_FUZZ_ASSERT(cond, ...)                                                         \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::fprintf(stderr, "\n[FUZZ-ASSERT] %s:%d: %s :: ", __FILE__, __LINE__, #cond); \
            std::fprintf(stderr, __VA_ARGS__);                                               \
            std::fprintf(stderr, "\n");                                                      \
            mgmem_fuzz::maybe_dump_crash_input();                                            \
            std::abort();                                                                    \
        }                                                                                    \
    } while (0)

#if !defined(MGMEM_FUZZ_USE_LIBFUZZER)

inline void signal_handler(int sig) {
    maybe_dump_crash_input();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

inline void mutate_buffer(std::vector<uint8_t> &buf,
                          const std::vector<std::vector<uint8_t>> &corpus,
                          Rng &rng, size_t max_len) {
    static constexpr uint8_t kInteresting8[] = {0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 254, 255};
    if (buf.empty() || rng.uniform(10) == 0) {
        const size_t n = 1 + rng.uniform(std::min<size_t>(max_len, 128));
        buf.resize(n);
        for (size_t i = 0; i < n; ++i) buf[i] = rng.next8();
        return;
    }
    const size_t rounds = 1 + rng.uniform(6);
    for (size_t r = 0; r < rounds; ++r) {
        switch (rng.uniform(9)) {
        case 0: {
            const size_t idx = rng.uniform(buf.size());
            buf[idx] ^= static_cast<uint8_t>(1u << rng.uniform(8));
            break;
        }
        case 1:
            buf[rng.uniform(buf.size())] = rng.next8();
            break;
        case 2:
            buf[rng.uniform(buf.size())] = kInteresting8[rng.uniform(sizeof(kInteresting8))];
            break;
        case 3: {
            const size_t idx = rng.uniform(buf.size());
            int delta = static_cast<int>(1 + rng.uniform(35));
            if (rng.uniform(2)) delta = -delta;
            buf[idx] = static_cast<uint8_t>(static_cast<int>(buf[idx]) + delta);
            break;
        }
        case 4:
            if (buf.size() < max_len) {
                const size_t ins = 1 + rng.uniform(std::min<size_t>(16, max_len - buf.size()));
                const size_t pos = rng.uniform(buf.size() + 1);
                buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(pos), ins, 0);
                for (size_t i = 0; i < ins; ++i) buf[pos + i] = rng.next8();
            }
            break;
        case 5:
            if (buf.size() > 1) {
                const size_t del = 1 + rng.uniform(std::min<size_t>(16, buf.size() - 1));
                const size_t pos = rng.uniform(buf.size() - del + 1);
                buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(pos),
                          buf.begin() + static_cast<std::ptrdiff_t>(pos + del));
            }
            break;
        case 6:
            if (buf.size() >= 2 && buf.size() < max_len) {
                const size_t clen = 1 + rng.uniform(std::min<size_t>(16, buf.size()));
                const size_t src = rng.uniform(buf.size() - clen + 1);
                std::vector<uint8_t> chunk(buf.begin() + static_cast<std::ptrdiff_t>(src),
                                           buf.begin() + static_cast<std::ptrdiff_t>(src + clen));
                const size_t dst = rng.uniform(buf.size() + 1);
                const size_t avail = max_len - buf.size();
                if (chunk.size() > avail) chunk.resize(avail);
                buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(dst), chunk.begin(), chunk.end());
            }
            break;
        case 7:
            if (!corpus.empty()) {
                const auto &other = corpus[rng.uniform(corpus.size())];
                if (!other.empty()) {
                    const size_t cut1 = rng.uniform(buf.size() + 1);
                    const size_t cut2 = rng.uniform(other.size());
                    buf.resize(cut1);
                    const size_t tail = std::min(other.size() - cut2, max_len - buf.size());
                    buf.insert(buf.end(),
                               other.begin() + static_cast<std::ptrdiff_t>(cut2),
                               other.begin() + static_cast<std::ptrdiff_t>(cut2 + tail));
                }
            }
            break;
        default:
            if (buf.size() >= 8) {
                static constexpr uint64_t kB64[] = {
                    0ull, 1ull, 4ull, 8ull, 16ull, 64ull, 4096ull,
                    0x7fffffffULL, 0x80000000ULL, 0xffffffffULL,
                    0x7fffffffffffffffULL, 0x8000000000000000ULL, 0xffffffffffffffffULL
                };
                const uint64_t v = kB64[rng.uniform(sizeof(kB64) / sizeof(kB64[0]))];
                const size_t pos = rng.uniform(buf.size() - 7);
                std::memcpy(buf.data() + pos, &v, sizeof(v));
            }
            break;
        }
    }
    if (buf.empty()) buf.push_back(rng.next8());
}

inline bool parse_opt(const char *arg, const char *prefix, const char **value) noexcept {
    const size_t plen = std::strlen(prefix);
    if (std::strncmp(arg, prefix, plen) == 0 && arg[plen] == '=') {
        *value = arg + plen + 1;
        return true;
    }
    return false;
}

inline int run_standalone(const char *target_name, int argc, char **argv,
                          const std::vector<std::vector<uint8_t>> &initial_seeds,
                          uint64_t default_iters = 20000, size_t default_max_len = 256) {
    auto &cs = crash_state();
    cs.target = target_name;
    cs.crash_dir = nullptr;
    std::signal(SIGSEGV, signal_handler);
    std::signal(SIGABRT, signal_handler);
    std::signal(SIGFPE, signal_handler);
#if defined(SIGBUS)
    std::signal(SIGBUS, signal_handler);
#endif

    uint64_t seed = 0x20261228ULL;
    uint64_t iters = default_iters;
    size_t max_len = default_max_len;
    std::string replay_file;
    std::string corpus_dir;
    std::string crash_dir_storage;

    for (int i = 1; i < argc; ++i) {
        const char *val = nullptr;
        if (parse_opt(argv[i], "--seed", &val)) {
            seed = std::strtoull(val, nullptr, 0);
        } else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            seed = std::strtoull(argv[++i], nullptr, 0);
        } else if (parse_opt(argv[i], "--iters", &val)) {
            iters = std::strtoull(val, nullptr, 0);
        } else if (std::strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            iters = std::strtoull(argv[++i], nullptr, 0);
        } else if (parse_opt(argv[i], "--max-len", &val)) {
            max_len = static_cast<size_t>(std::strtoull(val, nullptr, 0));
        } else if (std::strcmp(argv[i], "--max-len") == 0 && i + 1 < argc) {
            max_len = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 0));
        } else if (parse_opt(argv[i], "--replay-file", &val)) {
            replay_file = val;
        } else if (std::strcmp(argv[i], "--replay-file") == 0 && i + 1 < argc) {
            replay_file = argv[++i];
        } else if (parse_opt(argv[i], "--corpus-dir", &val)) {
            corpus_dir = val;
        } else if (std::strcmp(argv[i], "--corpus-dir") == 0 && i + 1 < argc) {
            corpus_dir = argv[++i];
        } else if (parse_opt(argv[i], "--crash-dir", &val)) {
            crash_dir_storage = val;
        } else if (std::strcmp(argv[i], "--crash-dir") == 0 && i + 1 < argc) {
            crash_dir_storage = argv[++i];
        }
    }
    if (!crash_dir_storage.empty()) cs.crash_dir = crash_dir_storage.c_str();
    if (max_len == 0) max_len = 64;

    if (!replay_file.empty()) {
        std::ifstream in(replay_file, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "Failed to open replay file: %s\n", replay_file.c_str());
            return 2;
        }
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        cs.seed = seed; cs.iter = 0; cs.data = data.data(); cs.size = data.size();
        LLVMFuzzerTestOneInput(data.data(), data.size());
        std::printf("PASS %s replay len=%zu\n", target_name, data.size());
        std::fflush(stdout);
        return 0;
    }

    std::vector<std::vector<uint8_t>> corpus = initial_seeds;
    if (!corpus_dir.empty()) {
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(corpus_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            std::vector<uint8_t> item((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!item.empty() && item.size() <= max_len) corpus.push_back(std::move(item));
        }
    }
    if (corpus.empty()) corpus.push_back({0, 1, 2, 3, 4, 5, 6, 7});

    cs.seed = seed;
    Rng rng(seed);
    constexpr size_t kMaxCorpus = 256;
    std::vector<uint8_t> cur;
    for (uint64_t iter = 0; iter < iters; ++iter) {
        cs.iter = iter;
        if (iter < corpus.size() && iter < initial_seeds.size()) {
            cur = corpus[static_cast<size_t>(iter)];
        } else {
            cur = corpus[rng.uniform(corpus.size())];
            mutate_buffer(cur, corpus, rng, max_len);
        }
        cs.data = cur.data();
        cs.size = cur.size();
        LLVMFuzzerTestOneInput(cur.data(), cur.size());
        if (iter >= initial_seeds.size() && (iter % 257 == 0)) {
            if (corpus.size() < kMaxCorpus) corpus.push_back(cur);
            else corpus[initial_seeds.size() % kMaxCorpus + rng.uniform(kMaxCorpus - (initial_seeds.size() % kMaxCorpus))] = cur;
        }
    }
    std::printf("PASS %s standalone iters=%" PRIu64 " seed=0x%" PRIx64 "\n", target_name, iters, seed);
    std::fflush(stdout);
    return 0;
}

#endif // !defined(MGMEM_FUZZ_USE_LIBFUZZER)

} // namespace mgmem_fuzz

#endif
