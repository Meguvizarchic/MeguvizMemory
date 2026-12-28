// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_MEMORY_HPP
#define MGMEM_MEMORY_HPP

#include <mgmem/mgmem.h>

#include <atomic>
#include <cstddef>
#include <exception>
#include <new>
#include <type_traits>
#include <utility>

// MSVC can otherwise outline nested borrow paths even under /O2 /Ob2,
// adding a per-access frame to synchronous views. Other compilers keep ordinary
// inline semantics, including when a callback recursively acquires a READ view.
#if defined(_MSC_VER)
# define MGMEM_CPP_BORROW_INLINE __forceinline
# define MGMEM_CPP_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
# define MGMEM_CPP_BORROW_INLINE inline
# define MGMEM_CPP_NOINLINE __attribute__((noinline))
#else
# define MGMEM_CPP_BORROW_INLINE inline
# define MGMEM_CPP_NOINLINE
#endif

/* Optional, header-only C++17 ownership adapter. No global allocator replacement.
 * Wrappers are consumer-local C++ objects, not a cross-DSO C++ ABI. The selected
 * native runtime module must remain loaded until every wrapper has been released.
 *
 * Each wrapper is move-only. Distinct wrappers may be handed between threads;
 * mutating the same wrapper concurrently still requires caller synchronization.
 * An allocation and every borrow retain the domain independently. Destroying a
 * domain wrapper never invalidates its surviving allocations or borrows.
 *
 * Storage is uninitialized. A raw data pointer may only be used while its borrow
 * exists, and READ pointers may not be written through const_cast. Acquire the
 * borrow before queueing asynchronous work. No raw C owner handle is exported.
 *
 * Successful release consumes the wrapper. Empty release is an idempotent OK.
 * Checked-import owner/lease release returning PROVIDER_ERROR has uncertain
 * consumption: the wrapper is invalidated without retry and its shared domain
 * is quarantined. The domain must remain loaded, and its native state and any
 * uncertain claims are intentionally retained, never force-collected/destroyed.
 * domain::quarantined() reports this sticky state while a domain wrapper exists.
 * Use explicit release to observe the status; a destructor cannot return it.
 * Status returns are [[nodiscard]]; discard deliberately only with a (void)
 * cast. or_throw(status) is the only throwing adapter (available when C++
 * exceptions are enabled) and never retries an operation. domain::observe() is
 * a read-only sequential sample: it never resets, closes or quarantines the
 * domain it observes.
 * All fallible creation functions require an empty output and preserve it on
 * failure. Allocation failure while creating shared ownership returns
 * OUT_OF_MEMORY (including under -fno-exceptions).
 *
 * Final release/destruction may invoke synchronous provider cleanup, including
 * begin_close -> collect -> drain -> destroy for the last shared state. Arrange
 * for the last wrapper to be destroyed on a cleanup worker, not a UI/completion
 * thread that must remain responsive. begin_close itself remains nonblocking.
 *
 * Except for checked-import PROVIDER_ERROR quarantine, destructors are noexcept
 * and require all C cleanup calls to succeed. A provider
 * violating its no-throw/lifetime contract or an invalid ownership state causes
 * std::terminate; checked-import quarantine deliberately retains resources as
 * described above and never forcibly frees storage still borrowed. Explicit
 * release/collect return status for earlier diagnosis.
 */

namespace mgmem {
namespace detail {
inline void require_cleanup(mgmem_status status) noexcept {
    if (status != MGMEM_OK) std::terminate();
}

struct domain_state {
    static constexpr std::size_t kTailPadBytes =
        128 - sizeof(std::atomic<uint64_t>) - sizeof(mgmem_domain *) - sizeof(std::atomic<bool>);

    // Explicit 128-byte leading and trailing padding isolate the hot atomic
    // refcount across 128-byte L2 spatial-prefetcher pairs from both preceding
    // and following heap allocations without alignas(64) (avoiding MSVC /W4
    // C4324 and C++17 over-aligned operator new). Keep refs and
    // checked_quarantine in distinct words to avoid store-to-load forwarding
    // stalls across consecutive synchronous borrows.
    unsigned char lead_pad_[128]{};
    std::atomic<uint64_t> refs{1};
    mgmem_domain *native = nullptr;
    std::atomic<bool> checked_quarantine{false};
    unsigned char tail_pad_[kTailPadBytes]{};

    domain_state() noexcept = default;
    domain_state(const domain_state &) = delete;
    domain_state &operator=(const domain_state &) = delete;

    ~domain_state() noexcept {
        if (!native) return;
        // A checked failure may have consumed a handle or invoked its foreign
        // release already. Neither retry nor destruction is safe without an
        // unambiguous completion signal. Preserve the native domain/claims.
        if (checked_quarantine.load(std::memory_order_acquire)) return;
        // Every wrapped owner/lease holds this state. Its final destructor cannot
        // run while any such resource or admitted wrapper operation still exists.
        require_cleanup(mgmem_domain_begin_close_v1(native));
        require_cleanup(mgmem_domain_collect_v1(native));
        require_cleanup(mgmem_domain_drain_v1(native, 0));
        require_cleanup(mgmem_domain_destroy_v1(native));
    }

    bool quarantined() const noexcept {
        return checked_quarantine.load(std::memory_order_acquire);
    }
    void quarantine() noexcept {
        checked_quarantine.store(true, std::memory_order_release);
    }

    MGMEM_CPP_BORROW_INLINE void add_ref() noexcept {
        // Caller already holds a live reference; relaxed increment is sound.
        refs.fetch_add(1, std::memory_order_relaxed);
    }

    MGMEM_CPP_NOINLINE static void destroy_cold(domain_state *state) noexcept {
        delete state;
    }

    MGMEM_CPP_BORROW_INLINE void release_ref() noexcept {
        // acq_rel synchronizes every prior wrapper/quarantine update with the
        // final destructor and stays clean under ThreadSanitizer.
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            destroy_cold(this);
        }
    }

    // A retain callback can return PROVIDER_ERROR without poisoning the core;
    // unlike a failed final release this may remain a normal retryable domain.
    // An unavailable/malformed snapshot or any pending import is uncertain.
    // This may conservatively quarantine an unrelated in-flight import in
    // another thread, but never mistakes an abandoned reservation for clean failure.
    void observe_checked_import_error() noexcept {
        mgmem_import_snapshot_v1 observed{};
        if (mgmem_domain_import_snapshot_v1(native, &observed, sizeof(observed)) != MGMEM_OK ||
            observed.struct_size < sizeof(observed) ||
            observed.abi_major != MGMEM_ABI_MAJOR ||
            observed.poisoned != 0 || observed.pending_import_bytes != 0) quarantine();
    }
};

class domain_state_ptr {
public:
    constexpr domain_state_ptr() noexcept = default;
    constexpr domain_state_ptr(std::nullptr_t) noexcept : ptr_(nullptr) {}
    // Adopts an already-referenced pointer (refcount >= 1).
    explicit domain_state_ptr(domain_state *raw) noexcept : ptr_(raw) {}

    domain_state_ptr(const domain_state_ptr &other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->add_ref();
    }
    domain_state_ptr(domain_state_ptr &&other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    domain_state_ptr &operator=(const domain_state_ptr &other) noexcept {
        if (this != &other) {
            domain_state *const next = other.ptr_;
            if (next) next->add_ref();
            domain_state *const old = ptr_;
            ptr_ = next;
            if (old) old->release_ref();
        }
        return *this;
    }

    domain_state_ptr &operator=(domain_state_ptr &&other) noexcept {
        if (this != &other) {
            domain_state *const old = ptr_;
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
            if (old) old->release_ref();
        }
        return *this;
    }

    ~domain_state_ptr() noexcept {
        if (ptr_) ptr_->release_ref();
    }

    void reset() noexcept {
        domain_state *const old = ptr_;
        ptr_ = nullptr;
        if (old) old->release_ref();
    }

    domain_state *get() const noexcept { return ptr_; }
    domain_state *operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    domain_state *ptr_ = nullptr;
};

template<class Output>
MGMEM_CPP_BORROW_INLINE mgmem_status check_open_output(
    const domain_state_ptr &state, const Output &out) noexcept {
    if (!state || out) return MGMEM_INVALID_ARGUMENT;
    if (state->quarantined()) return MGMEM_PROVIDER_ERROR;
    return MGMEM_OK;
}

inline mgmem_domain_options_v1 make_domain_options(
    uint32_t mode, uint64_t budget, uint64_t chunk,
    const mgmem_provider_v1 *provider) noexcept {
    mgmem_domain_options_v1 options{};
    options.struct_size = sizeof(options);
    options.abi_major = MGMEM_ABI_MAJOR;
    options.abi_minor = MGMEM_ABI_MINOR;
    options.mode = mode;
    options.budget_bytes = budget;
    options.arena_chunk_bytes = chunk;
    options.provider = provider;
    return options;
}
} // namespace detail

struct status_error : std::exception {
    explicit status_error(mgmem_status s) noexcept : value_(s) {}
    mgmem_status status() const noexcept { return value_; }
    const char *what() const noexcept override {
        switch (value_) {
        case MGMEM_OK: return "MGMEM_OK";
        case MGMEM_INVALID_ARGUMENT: return "MGMEM_INVALID_ARGUMENT";
        case MGMEM_OVERFLOW: return "MGMEM_OVERFLOW";
        case MGMEM_OUT_OF_MEMORY: return "MGMEM_OUT_OF_MEMORY";
        case MGMEM_OUT_OF_BUDGET: return "MGMEM_OUT_OF_BUDGET";
        case MGMEM_STALE_HANDLE: return "MGMEM_STALE_HANDLE";
        case MGMEM_BUSY: return "MGMEM_BUSY";
        case MGMEM_IS_CLOSED: return "MGMEM_IS_CLOSED";
        case MGMEM_UNSUPPORTED: return "MGMEM_UNSUPPORTED";
        case MGMEM_PROVIDER_ERROR: return "MGMEM_PROVIDER_ERROR";
        case MGMEM_TIMEOUT: return "MGMEM_TIMEOUT";
        default: return "unknown mgmem status";
        }
    }
private:
    mgmem_status value_;
};

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
// Opt-in adapter for exception-style call sites. It only converts an
// already-returned status; it never calls, retries or closes anything, and
// must not be used where the throw would cross noexcept code.
inline void or_throw(mgmem_status status) {
    if (status != MGMEM_OK) throw status_error(status);
}
#endif

// One read-only observation of a domain. The three fields are sampled
// sequentially, not atomically; quarantined is sticky and sampled last.
struct domain_observation {
    mgmem_snapshot_v1 snapshot{};
    mgmem_import_snapshot_v1 imports{};
    mgmem_status status = MGMEM_INVALID_ARGUMENT;
    mgmem_status import_status = MGMEM_INVALID_ARGUMENT;
    bool quarantined = false;
    bool ok() const noexcept { return status == MGMEM_OK && import_status == MGMEM_OK; }
};

class domain;
class owned_allocation;

class borrow {
public:
    borrow() noexcept = default;
    borrow(const borrow &) = delete;
    borrow &operator=(const borrow &) = delete;

    borrow(borrow &&other) noexcept { take(other); }
    borrow &operator=(borrow &&other) noexcept {
        if (this != &other) {
            cleanup();
            take(other);
        }
        return *this;
    }

    ~borrow() noexcept { cleanup(); }

    explicit operator bool() const noexcept { return static_cast<bool>(state_); }
    const void *data() const noexcept { return view_.data; }
    void *write_data() const noexcept { return access_ == MGMEM_WRITE ? view_.data : nullptr; }
    uint64_t size_bytes() const noexcept { return view_.length; }
    uint32_t access() const noexcept { return access_; }

    // Non-checked PROVIDER_ERROR indicates a callback contract violation and
    // leaves the wrapper non-empty so subsequent destruction enforces fail-stop.
    [[nodiscard]] mgmem_status release() noexcept {
        if (!state_) return MGMEM_OK;
        const mgmem_status status = mgmem_borrow_release_v1(state_->native, view_.lease);
        if (status == MGMEM_OK || (checked_ && status == MGMEM_PROVIDER_ERROR)) {
            if (status != MGMEM_OK) state_->quarantine();
            view_ = {};
            access_ = MGMEM_READ;
            checked_ = false;
            state_.reset();
        }
        return status;
    }

private:
    friend class owned_allocation;
    detail::domain_state_ptr state_;
    mgmem_borrow_v1 view_{};
    uint32_t access_ = MGMEM_READ;
    bool checked_ = false;

    void cleanup() noexcept {
        const bool was_checked = checked_;
        const auto status = release();
        if (!(was_checked && status == MGMEM_PROVIDER_ERROR)) detail::require_cleanup(status);
    }

    void take(borrow &other) noexcept {
        state_ = std::move(other.state_);
        view_ = other.view_;
        access_ = other.access_;
        checked_ = other.checked_;
        other.view_ = {};
        other.access_ = MGMEM_READ;
        other.checked_ = false;
    }
};

class owned_allocation {
public:
    owned_allocation() noexcept = default;
    owned_allocation(const owned_allocation &) = delete;
    owned_allocation &operator=(const owned_allocation &) = delete;

    owned_allocation(owned_allocation &&other) noexcept { take(other); }
    owned_allocation &operator=(owned_allocation &&other) noexcept {
        if (this != &other) {
            cleanup();
            take(other);
        }
        return *this;
    }

    ~owned_allocation() noexcept { cleanup(); }

    explicit operator bool() const noexcept { return static_cast<bool>(state_); }
    uint64_t size_bytes() const noexcept { return bytes_; }

    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status acquire_borrow(uint64_t offset, uint64_t length, uint32_t access,
                                mgmem::borrow &out) const noexcept {
        const auto precheck = detail::check_open_output(state_, out);
        if (precheck != MGMEM_OK) return precheck;
        mgmem_borrow_v1 view{};
        const mgmem_status status = mgmem_borrow_acquire_v1(state_->native, handle_,
                                                           offset, length, access, &view);
        if (status != MGMEM_OK) return status;
        out.state_ = state_;
        out.view_ = view;
        out.access_ = access;
        out.checked_ = checked_;
        return MGMEM_OK;
    }

    // Borrow the whole allocation with the same checks as a range borrow.
    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status acquire_borrow(uint32_t access,
                                mgmem::borrow &out) const noexcept {
        return acquire_borrow(0, bytes_, access, out);
    }

    // Synchronous views; pointers must not escape the body. READ supplies const
    // bytes, WRITE remains exclusive. A final checked release error takes
    // precedence over the body status; body exceptions use ordinary RAII.
    template<class Function>
    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status with_read(Function &&body) const {
        return with_read(0, bytes_, std::forward<Function>(body));
    }

    template<class Function>
    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status with_read(uint64_t offset, uint64_t length, Function &&body) const {
        return with_borrow<MGMEM_READ>(offset, length, std::forward<Function>(body));
    }

    template<class Function>
    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status with_write(Function &&body) const {
        return with_write(0, bytes_, std::forward<Function>(body));
    }

    template<class Function>
    [[nodiscard]] MGMEM_CPP_BORROW_INLINE mgmem_status with_write(uint64_t offset, uint64_t length, Function &&body) const {
        return with_borrow<MGMEM_WRITE>(offset, length, std::forward<Function>(body));
    }

    // Non-checked PROVIDER_ERROR indicates a callback contract violation and
    // leaves the wrapper non-empty so subsequent destruction enforces fail-stop.
    [[nodiscard]] mgmem_status release() noexcept {
        if (!state_) return MGMEM_OK;
        const mgmem_status status = mgmem_release_v1(state_->native, handle_);
        if (status == MGMEM_OK || (checked_ && status == MGMEM_PROVIDER_ERROR)) {
            if (status != MGMEM_OK) state_->quarantine();
            handle_ = {};
            bytes_ = 0;
            checked_ = false;
            state_.reset();
        }
        return status;
    }

private:
    friend class domain;
    detail::domain_state_ptr state_;
    mgmem_handle_v1 handle_{};
    uint64_t bytes_ = 0;
    bool checked_ = false;

    template<uint32_t Access, class Function>
    MGMEM_CPP_BORROW_INLINE mgmem_status with_borrow(uint64_t offset, uint64_t length, Function &&body) const {
        static_assert(Access == MGMEM_READ || Access == MGMEM_WRITE,
                      "Borrow access must be MGMEM_READ or MGMEM_WRITE");
        using pointer = std::conditional_t<Access == MGMEM_READ, const void *, void *>;
        using result = std::invoke_result_t<Function, pointer, uint64_t>;
        static_assert(std::is_same<result, void>::value ||
                      std::is_same<result, mgmem_status>::value,
                      "Borrow body must return void or mgmem_status");
        detail::domain_state *const state = state_.get();
        if (!state) return MGMEM_INVALID_ARGUMENT;
        if (state->quarantined()) return MGMEM_PROVIDER_ERROR;
        mgmem_borrow_v1 view{};
        const mgmem_status acquired = mgmem_borrow_acquire_v1(state->native, handle_,
                                                              offset, length, Access, &view);
        if (acquired != MGMEM_OK) return acquired;
        // The body may move/release the owner and domain. Pin the shared domain
        // state and checked flag locally; the stack-local view avoids a second
        // 40-byte borrow copy and releases once on both normal and unwind paths
        // strictly before release_ref() can destroy the domain state.
        state->add_ref();
        struct scoped_lease {
            detail::domain_state *state;
            const mgmem_handle_v1 &lease;
            bool checked;
            bool active;
            ~scoped_lease() noexcept {
                if (active) {
                    const mgmem_status status = mgmem_borrow_release_v1(state->native, lease);
                    if (status != MGMEM_OK) {
                        if (checked && status == MGMEM_PROVIDER_ERROR) state->quarantine();
                        else detail::require_cleanup(status);
                    }
                }
                state->release_ref();
            }
        };
        scoped_lease guard{state, view.lease, checked_, true};
        mgmem_status body_status = MGMEM_OK;
        if constexpr (std::is_same<result, void>::value)
            std::forward<Function>(body)(static_cast<pointer>(view.data), uint64_t{view.length});
        else
            body_status = std::forward<Function>(body)(static_cast<pointer>(view.data), uint64_t{view.length});
        guard.active = false;
        const mgmem_status released = mgmem_borrow_release_v1(state->native, view.lease);
        if (released != MGMEM_OK) {
            if (guard.checked && released == MGMEM_PROVIDER_ERROR) {
                state->quarantine();
                return released;
            }
            detail::require_cleanup(released);
        }
        return body_status;
    }

    void cleanup() noexcept {
        const bool was_checked = checked_;
        const auto status = release();
        if (!(was_checked && status == MGMEM_PROVIDER_ERROR)) detail::require_cleanup(status);
    }

    void take(owned_allocation &other) noexcept {
        state_ = std::move(other.state_);
        handle_ = other.handle_;
        bytes_ = other.bytes_;
        checked_ = other.checked_;
        other.handle_ = {};
        other.bytes_ = 0;
        other.checked_ = false;
    }
};

class domain {
public:
    domain() noexcept = default;
    domain(const domain &) = delete;
    domain &operator=(const domain &) = delete;
    domain(domain &&) noexcept = default;
    domain &operator=(domain &&) noexcept = default;
    ~domain() noexcept = default;

    explicit operator bool() const noexcept { return static_cast<bool>(state_); }
    [[nodiscard]] bool quarantined() const noexcept { return state_ && state_->quarantined(); }

    [[nodiscard]] static mgmem_status create(const mgmem_domain_options_v1 &options, domain &out) noexcept {
        if (out) return MGMEM_INVALID_ARGUMENT;
        // Allocate C++ ownership before creating the C owner; OOM cannot orphan
        // a successfully created native domain, and nothrow works with -fno-exceptions.
        auto *const raw = new (std::nothrow) detail::domain_state();
        if (!raw) return MGMEM_OUT_OF_MEMORY;
        detail::domain_state_ptr state(raw);
        mgmem_domain *native = nullptr;
        const mgmem_status status = mgmem_domain_create_v1(&options, &native);
        if (status != MGMEM_OK) return status;
        if (!native) return MGMEM_PROVIDER_ERROR;
        state->native = native;
        out.state_ = std::move(state);
        return MGMEM_OK;
    }

    // Convenience creators target C ABI 1.1+ (MGMEM_ABI_MINOR).
    [[nodiscard]] static mgmem_status create_system(uint64_t budget, domain &out,
                                     const mgmem_provider_v1 *provider = nullptr) noexcept {
        return create(detail::make_domain_options(MGMEM_SYSTEM, budget, 0, provider), out);
    }

    [[nodiscard]] static mgmem_status create_arena(uint64_t budget, uint64_t chunk, domain &out,
                                    const mgmem_provider_v1 *provider = nullptr) noexcept {
        return create(detail::make_domain_options(MGMEM_ARENA, budget, chunk, provider), out);
    }

    [[nodiscard]] mgmem_status allocate(uint64_t bytes, uint64_t alignment, owned_allocation &out) const noexcept {
        const auto precheck = detail::check_open_output(state_, out);
        if (precheck != MGMEM_OK) return precheck;
        mgmem_handle_v1 handle{};
        const mgmem_status status = mgmem_allocate_v1(state_->native, bytes, alignment, &handle);
        if (status != MGMEM_OK) return status;
        out.state_ = state_;
        out.handle_ = handle;
        out.bytes_ = bytes;
        out.checked_ = false;
        return MGMEM_OK;
    }

    [[nodiscard]] mgmem_status allocate(uint64_t bytes, owned_allocation &out) const noexcept {
        return allocate(bytes, alignof(std::max_align_t), out);
    }

    // Synchronous uninitialized workspace, with one WRITE borrow for the body.
    // The body receives (void *, uint64_t), and returns void or mgmem_status.
    // It runs only after allocation and borrow succeed. Its status is returned;
    // its exceptions propagate after the ordinary RAII cleanup below. Cleanup
    // retains the same fail-stop contract as owned_allocation and borrow.
    // Pointers must not escape the body or be queued for later asynchronous use.
    // Arena storage remains retained until explicit reset/trim, as with allocate.
    template<class Function>
    [[nodiscard]] mgmem_status with_allocation(uint64_t bytes, uint64_t alignment, Function &&body) const {
        using result = std::invoke_result_t<Function, void *, uint64_t>;
        static_assert(std::is_same<result, void>::value ||
                      std::is_same<result, mgmem_status>::value,
                      "Borrow body must return void or mgmem_status");
        detail::domain_state *const state = state_.get();
        if (!state) return MGMEM_INVALID_ARGUMENT;
        if (state->quarantined()) return MGMEM_PROVIDER_ERROR;
        mgmem_handle_v1 handle{};
        const mgmem_status allocation_status = mgmem_allocate_v1(state->native, bytes, alignment, &handle);
        if (allocation_status != MGMEM_OK) return allocation_status;
        // One local refcount pin covers both owner and WRITE lease because
        // the workspace owner is never exposed to the callback body.
        state->add_ref();
        struct scoped_workspace {
            detail::domain_state *state;
            mgmem_handle_v1 owner;
            mgmem_borrow_v1 view{};
            bool has_lease = false;
            ~scoped_workspace() noexcept {
                if (has_lease) detail::require_cleanup(mgmem_borrow_release_v1(state->native, view.lease));
                detail::require_cleanup(mgmem_release_v1(state->native, owner));
                state->release_ref();
            }
        };
        scoped_workspace workspace{state, handle, {}, false};
        const mgmem_status borrow_status = mgmem_borrow_acquire_v1(
            state->native, handle, 0, bytes, MGMEM_WRITE, &workspace.view);
        if (borrow_status != MGMEM_OK) return borrow_status;
        workspace.has_lease = true;
        mgmem_status body_status = MGMEM_OK;
        if constexpr (std::is_same<result, void>::value)
            std::forward<Function>(body)(static_cast<void *>(workspace.view.data), uint64_t{workspace.view.length});
        else
            body_status = std::forward<Function>(body)(static_cast<void *>(workspace.view.data), uint64_t{workspace.view.length});
        return body_status;
    }

    template<class Function>
    [[nodiscard]] mgmem_status with_allocation(uint64_t bytes, Function &&body) const {
        return with_allocation(bytes, alignof(std::max_align_t), std::forward<Function>(body));
    }

    [[nodiscard]] mgmem_status import_external(const mgmem_external_buffer_v1 &buffer, owned_allocation &out) const noexcept {
        return import_with<0, false>(buffer, out, [](mgmem_domain *native, const mgmem_external_buffer_v1 *desc, mgmem_handle_v1 *handle) noexcept {
            return mgmem_import_external_v1(native, desc, handle);
        });
    }

    // This method links the optional checked-import symbol. Deploy a runtime
    // that actually exports it; ABI minor 1 alone does not guarantee support.
    [[nodiscard]] mgmem_status import_external_checked(const mgmem_external_buffer_checked_v1 &buffer,
                                         owned_allocation &out) const noexcept {
        return import_with<MGMEM_CAP_CHECKED_EXTERNAL_RELEASE, true>(buffer, out,
            [](mgmem_domain *native, const mgmem_external_buffer_checked_v1 *desc, mgmem_handle_v1 *handle) noexcept {
                return mgmem_import_external_checked_v1(native, desc, handle);
            });
    }

    // These methods link optional arena-import symbols. The selected runtime
    // must export them as well as advertise MGMEM_CAP_ARENA_EXTERNAL_IMPORT.
    [[nodiscard]] mgmem_status import_external_arena(const mgmem_external_buffer_v1 &buffer,
                                       owned_allocation &out) const noexcept {
        return import_with<MGMEM_CAP_ARENA_EXTERNAL_IMPORT, false>(buffer, out,
            [](mgmem_domain *native, const mgmem_external_buffer_v1 *desc, mgmem_handle_v1 *handle) noexcept {
                return mgmem_import_external_arena_v1(native, desc, handle);
            });
    }

    [[nodiscard]] mgmem_status import_external_arena_checked(const mgmem_external_buffer_checked_v1 &buffer,
                                               owned_allocation &out) const noexcept {
        return import_with<MGMEM_CAP_ARENA_EXTERNAL_IMPORT | MGMEM_CAP_CHECKED_EXTERNAL_RELEASE, true>(buffer, out,
            [](mgmem_domain *native, const mgmem_external_buffer_checked_v1 *desc, mgmem_handle_v1 *handle) noexcept {
                return mgmem_import_external_arena_checked_v1(native, desc, handle);
            });
    }

    [[nodiscard]] mgmem_status set_budget(uint64_t bytes) const noexcept {
        return invoke_unquarantined(&mgmem_domain_set_budget_v1, bytes);
    }

    [[nodiscard]] mgmem_status import_snapshot(mgmem_import_snapshot_v1 &out) const noexcept {
        return invoke_native(&mgmem_domain_import_snapshot_v1, &out, static_cast<uint32_t>(sizeof(out)));
    }

    [[nodiscard]] mgmem_status begin_close() const noexcept {
        return invoke_native(&mgmem_domain_begin_close_v1);
    }
    [[nodiscard]] mgmem_status collect() const noexcept {
        return invoke_unquarantined(&mgmem_domain_collect_v1);
    }
    [[nodiscard]] mgmem_status drain(uint64_t timeout_ms) const noexcept {
        return invoke_unquarantined(&mgmem_domain_drain_v1, timeout_ms);
    }
    [[nodiscard]] mgmem_status reset() const noexcept {
        return invoke_unquarantined(&mgmem_arena_reset_v1);
    }
    [[nodiscard]] mgmem_status trim() const noexcept {
        return invoke_unquarantined(&mgmem_domain_trim_v1);
    }
    [[nodiscard]] mgmem_status snapshot(mgmem_snapshot_v1 &out) const noexcept {
        return invoke_native(&mgmem_domain_snapshot_v1, &out, static_cast<uint32_t>(sizeof(out)));
    }

    // Read-only: snapshots first, sticky flag last. Deliberately not gated
    // by quarantine and never sets it, unlike the checked-import failure
    // path. On failure the matching struct stays zero-initialized.
    [[nodiscard]] domain_observation observe() const noexcept {
        domain_observation result{};
        if (!state_) return result;
        mgmem_snapshot_v1 snap{};
        result.status = snapshot(snap);
        if (result.status == MGMEM_OK) result.snapshot = snap;
        mgmem_import_snapshot_v1 imports{};
        result.import_status = import_snapshot(imports);
        if (result.import_status == MGMEM_OK) result.imports = imports;
        result.quarantined = quarantined();
        return result;
    }

private:
    template<uint64_t RequiredCaps, bool Checked, class Buffer, class Call>
    mgmem_status import_with(const Buffer &buffer, owned_allocation &out, Call &&call) const noexcept {
        const auto precheck = detail::check_open_output(state_, out);
        if (precheck != MGMEM_OK) return precheck;
        if constexpr (RequiredCaps != 0) {
            if ((mgmem_capabilities_v1() & RequiredCaps) != RequiredCaps) return MGMEM_UNSUPPORTED;
        }
        const uint64_t capacity = buffer.capacity_bytes;
        mgmem_handle_v1 handle{};
        const mgmem_status status = call(state_->native, &buffer, &handle);
        if (status != MGMEM_OK) {
            if constexpr (Checked) {
                if (status == MGMEM_PROVIDER_ERROR) state_->observe_checked_import_error();
            }
            return status;
        }
        out.state_ = state_;
        out.handle_ = handle;
        out.bytes_ = capacity;
        out.checked_ = Checked;
        return MGMEM_OK;
    }

    template<class Function, class... Args>
    mgmem_status invoke_native(Function function, Args... args) const noexcept {
        return state_ ? function(state_->native, args...) : MGMEM_INVALID_ARGUMENT;
    }

    template<class Function, class... Args>
    mgmem_status invoke_unquarantined(Function function, Args... args) const noexcept {
        return !state_ ? MGMEM_INVALID_ARGUMENT : state_->quarantined() ? MGMEM_PROVIDER_ERROR :
            function(state_->native, args...);
    }

    detail::domain_state_ptr state_;
};

} // namespace mgmem
#undef MGMEM_CPP_BORROW_INLINE
#undef MGMEM_CPP_NOINLINE
#endif
