// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

// Standalone dual-mode fuzz target for ahb_upload + platform_gl + sync_file_wait.
// Uses stateful C ABI mgmem_gpu_ahb_* stubs backed by real mgmem_borrow_* without
// referencing any external Compute SDK headers (strict R9 zero-pollution compliance).
#include "fuzz_driver.hpp"

#include <mgmem/ahb_upload.h>
#include <mgmem/gpu_ahb.h>
#include <mgmem/mgmem.h>
#include "platform.hpp"
#include "sync_file_wait.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

using mgmem_fuzz::ByteStream;

struct AHardwareBuffer { int tag = 0x414842; };

struct MgcLease {
    AHardwareBuffer buffer{};
    uint32_t width = 4;
    uint32_t height = 4;
    uint64_t row_stride = 16;
    bool reserved = false;
    int32_t ready_fd_override = -999;
    mgmem_status begin_status = MGMEM_OK;
    bool hard_begin = false;
    mgmem_status publish_status = MGMEM_OK;
    mgmem_status cancel_status = MGMEM_OK;
    int32_t cancel_compute_status = 0;
};

struct mgmem_gpu_ahb {
    mgmem_domain *domain = nullptr;
    mgmem_borrow_v1 borrow{};
    MgcLease *lease = nullptr;
    mgmem_gpu_ahb_error_fn on_error = nullptr;
    void *error_context = nullptr;
    int ready_fd = -1;
    enum { reserved, published, uncertain } state = reserved;
};

namespace {

// Plain BSS POD anchors (no C++ destructor) for up to 64 quarantined handles.
constexpr size_t kMaxQuarantined = 64;
void *g_quar_uploads[kMaxQuarantined]{};
size_t g_quar_upload_cnt = 0;
void *g_quar_domains[kMaxQuarantined]{};
size_t g_quar_domain_cnt = 0;
void *g_quar_leases[kMaxQuarantined]{};
size_t g_quar_lease_cnt = 0;

bool can_quarantine_more() noexcept {
    return g_quar_upload_cnt + 4 < kMaxQuarantined &&
           g_quar_domain_cnt + 4 < kMaxQuarantined &&
           g_quar_lease_cnt + 4 < kMaxQuarantined;
}

// O(1) fake FD table with double-close and leak detection.
struct FakeFd {
    int wait_behavior = 0;
    int probe_behavior = 0;
};
std::unordered_map<int, FakeFd> g_fds;
int g_next_fd = 100;
int g_default_ready_wait = 0;
int g_default_prod_wait = 0;
int g_default_prod_probe = 0;

int fake_fd_alloc(int wb, int pb) {
    int fd = g_next_fd++;
    if (g_next_fd > 1000000) g_next_fd = 100;
    while (g_fds.count(fd)) ++fd;
    g_fds[fd] = {wb, pb};
    return fd;
}

void fake_fd_close(int fd) {
    MGMEM_FUZZ_ASSERT(fd >= 0, "close on negative fd %d", fd);
    const auto it = g_fds.find(fd);
    MGMEM_FUZZ_ASSERT(it != g_fds.end(), "double-close or unknown fd %d", fd);
    g_fds.erase(it);
}

// Fake EGL/GLES3 state & fault injector for real platform_gl.cpp.
struct FakeGlState {
    EGLDisplay display = reinterpret_cast<EGLDisplay>(0x1001);
    EGLContext context = reinterpret_cast<EGLContext>(0x2002);
    EGLenum api = EGL_OPENGL_ES_API;
    EGLint egl_err = EGL_SUCCESS;
    GLint major_ver = 3;
    bool wrong_ctx = false;
    bool missing_egl_ext = false;
    bool missing_gl_ext = false;
    int missing_proc = -1;
    uint64_t thread_token = 1;

    GLint texture = 77;
    GLint unpack_buffer = 66;
    GLint alignment = 8;
    GLint row_length = 9;
    GLint skip_rows = 3;
    GLint skip_pixels = 2;

    std::vector<GLenum> gl_errs;
    bool endless_gl_errs = false;
    int fail_step = 0;
    bool switch_ctx_on_target = false;
    bool dup_fence_fail = false;
    bool dup_fence_bad_fd = false;
    bool dup_fence_egl_err = false;
    bool allow_nested_reenter = false;
    bool in_nested = false;

    uint32_t next_tex = 100;
    uint64_t next_img = 0x3000;
    uint64_t next_sync = 0x4000;
    std::unordered_map<GLuint, bool> live_textures;
    std::unordered_map<void *, bool> live_images;
    std::unordered_map<void *, bool> live_syncs;

    void reset_healthy() {
        display = reinterpret_cast<EGLDisplay>(0x1001);
        context = reinterpret_cast<EGLContext>(0x2002);
        api = EGL_OPENGL_ES_API;
        egl_err = EGL_SUCCESS;
        major_ver = 3;
        wrong_ctx = false;
        missing_egl_ext = false;
        missing_gl_ext = false;
        missing_proc = -1;
        thread_token = 1;
        gl_errs.clear();
        endless_gl_errs = false;
        fail_step = 0;
        switch_ctx_on_target = false;
        dup_fence_fail = false;
        dup_fence_bad_fd = false;
        dup_fence_egl_err = false;
    }

    size_t live_objects() const noexcept {
        return live_textures.size() + live_images.size() + live_syncs.size();
    }
} g_gl;

void trigger_nested_clean_upload();

struct ErrorReenterCtx {
    mgmem_ahb_upload **upload_slot = nullptr;
    uint8_t mode = 0;
    bool entered = false;
};

void on_error_cb(void *vctx, mgmem_status) {
    if (!vctx) return;
    auto *ctx = static_cast<ErrorReenterCtx *>(vctx);
    if (ctx->entered || !ctx->upload_slot || !*ctx->upload_slot) return;
    ctx->entered = true;
    int32_t cs = 0;
    if (ctx->mode == 1) (void)mgmem_ahb_upload_wait(ctx->upload_slot, 0);
    else if (ctx->mode == 2) (void)mgmem_ahb_upload_cancel(ctx->upload_slot, &cs);
    else if (ctx->mode == 3) (void)mgmem_ahb_upload_retry(*ctx->upload_slot, &cs);
    else if (ctx->mode == 4) (void)mgmem_ahb_upload_phase(*ctx->upload_slot);
    else if (ctx->mode == 5) trigger_nested_clean_upload();
}

} // namespace

// Platform FD hooks (declared in platform.hpp above so visibility matches W3A-2).
int mgmem_upload_platform_wait(int fd, int timeout_ms) noexcept {
    if (fd == -1) return 0;
    if (fd < -1 || timeout_ms < -1) return -1;
    const auto it = g_fds.find(fd);
    return it == g_fds.end() ? -1 : it->second.wait_behavior;
}
int mgmem_upload_platform_probe(int fd) noexcept {
    if (fd == -1) return 0;
    if (fd < -1) return -1;
    const auto it = g_fds.find(fd);
    return it == g_fds.end() ? -1 : it->second.probe_behavior;
}
void mgmem_upload_platform_close_fd(int fd) noexcept {
    if (fd >= 0) fake_fd_close(fd);
}

extern "C" uint64_t mgmem_ahb_test_thread_token() noexcept {
    return g_gl.thread_token;
}

// Stateful C ABI mgmem_gpu_ahb_* stubs backed by real mgmem_borrow_acquire/release_v1.
extern "C" {
mgmem_gpu_ahb_result mgmem_gpu_ahb_begin(mgmem_domain *domain, mgmem_handle_v1 allocation,
                                         uint64_t offset, uint64_t length, MgcLease *lease,
                                         mgmem_gpu_ahb_error_fn on_error, void *context) {
    mgmem_gpu_ahb_result r{};
    r.status = MGMEM_INVALID_ARGUMENT;
    r.view.ready_fd = -1;
    if (!domain || !lease || !length || !on_error) return r;
    if (lease->begin_status != MGMEM_OK) {
        r.status = lease->begin_status;
        if (lease->hard_begin) {
            auto *p = new mgmem_gpu_ahb{};
            p->domain = domain; p->lease = lease; p->on_error = on_error; p->error_context = context;
            p->state = mgmem_gpu_ahb::uncertain;
            r.pending = p;
        }
        return r;
    }
    if (lease->reserved) { r.status = MGMEM_BUSY; return r; }
    auto *p = new mgmem_gpu_ahb{};
    p->domain = domain; p->lease = lease; p->on_error = on_error; p->error_context = context;
    r.status = mgmem_borrow_acquire_v1(domain, allocation, offset, length, MGMEM_READ, &p->borrow);
    if (r.status != MGMEM_OK) { delete p; return r; }
    lease->reserved = true;
    p->ready_fd = (lease->ready_fd_override != -999)
                      ? lease->ready_fd_override
                      : fake_fd_alloc(g_default_ready_wait, g_default_ready_wait);
    r.status = MGMEM_OK;
    r.pending = p;
    r.view = {p->borrow.data, p->borrow.length, &lease->buffer, lease->row_stride,
              lease->width, lease->height, p->ready_fd};
    return r;
}

mgmem_status mgmem_gpu_ahb_publish(mgmem_gpu_ahb *p, int32_t fd, int32_t *out) {
    if (out) *out = 0;
    if (!p || !out || fd < -1) return MGMEM_INVALID_ARGUMENT;
    if (p->state == mgmem_gpu_ahb::uncertain) return MGMEM_PROVIDER_ERROR;
    if (p->state != mgmem_gpu_ahb::reserved) return MGMEM_BUSY;
    if (p->lease->publish_status != MGMEM_OK) { *out = -3; return p->lease->publish_status; }
    if (p->ready_fd >= 0) { fake_fd_close(p->ready_fd); p->ready_fd = -1; }
    p->lease->reserved = false;
    p->state = mgmem_gpu_ahb::published;
    return MGMEM_OK;
}

mgmem_status mgmem_gpu_ahb_retire(mgmem_gpu_ahb **pending, int32_t timeout_ms) {
    if (!pending || !*pending || timeout_ms < -1) return MGMEM_INVALID_ARGUMENT;
    auto *p = *pending;
    if (p->state == mgmem_gpu_ahb::uncertain) return MGMEM_PROVIDER_ERROR;
    if (p->state != mgmem_gpu_ahb::published) return MGMEM_BUSY;
    const mgmem_status st = mgmem_borrow_release_v1(p->domain, p->borrow.lease);
    if (st != MGMEM_OK) {
        p->state = mgmem_gpu_ahb::uncertain;
        p->on_error(p->error_context, st);
        return MGMEM_PROVIDER_ERROR;
    }
    delete p;
    *pending = nullptr;
    return MGMEM_OK;
}

mgmem_status mgmem_gpu_ahb_cancel(mgmem_gpu_ahb **pending, int32_t *out) {
    if (out) *out = 0;
    if (!pending || !*pending || !out) return MGMEM_INVALID_ARGUMENT;
    auto *p = *pending;
    if (p->state == mgmem_gpu_ahb::uncertain) return MGMEM_PROVIDER_ERROR;
    if (p->state != mgmem_gpu_ahb::reserved) return MGMEM_BUSY;
    if (p->lease->cancel_status != MGMEM_OK) {
        *out = p->lease->cancel_compute_status;
        return p->lease->cancel_status;
    }
    if (p->ready_fd >= 0) { fake_fd_close(p->ready_fd); p->ready_fd = -1; }
    p->lease->reserved = false;
    const mgmem_status st = mgmem_borrow_release_v1(p->domain, p->borrow.lease);
    if (st != MGMEM_OK) {
        p->state = mgmem_gpu_ahb::uncertain;
        p->on_error(p->error_context, st);
        return MGMEM_PROVIDER_ERROR;
    }
    delete p;
    *pending = nullptr;
    return MGMEM_OK;
}

// Fake EGL/GLES3 entry points linked directly by real platform_gl.cpp.
EGLDisplay eglGetCurrentDisplay() { return g_gl.display; }
EGLContext eglGetCurrentContext() { return g_gl.wrong_ctx ? EGL_NO_CONTEXT : g_gl.context; }
EGLenum eglQueryAPI() { return g_gl.api; }
EGLint eglGetError() { const auto e = g_gl.egl_err; g_gl.egl_err = EGL_SUCCESS; return e; }
const char *eglQueryString(EGLDisplay d, EGLint which) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && which == EGL_EXTENSIONS, "bad eglQueryString");
    if (g_gl.missing_egl_ext) return "EGL_KHR_image_base";
    return "EGL_KHR_image_base EGL_ANDROID_image_native_buffer EGL_ANDROID_get_native_client_buffer "
           "EGL_KHR_fence_sync EGL_ANDROID_native_fence_sync";
}
GLenum glGetError() {
    if (g_gl.endless_gl_errs) return GL_INVALID_OPERATION;
    if (g_gl.gl_errs.empty()) return GL_NO_ERROR;
    const auto e = g_gl.gl_errs.front();
    g_gl.gl_errs.erase(g_gl.gl_errs.begin());
    return e;
}
void glGetIntegerv(GLenum name, GLint *v) {
    switch (name) {
    case GL_MAJOR_VERSION: *v = g_gl.major_ver; break;
    case GL_TEXTURE_BINDING_2D: *v = g_gl.texture; break;
    case GL_PIXEL_UNPACK_BUFFER_BINDING: *v = g_gl.unpack_buffer; break;
    case GL_UNPACK_ALIGNMENT: *v = g_gl.alignment; break;
    case GL_UNPACK_ROW_LENGTH: *v = g_gl.row_length; break;
    case GL_UNPACK_SKIP_ROWS: *v = g_gl.skip_rows; break;
    case GL_UNPACK_SKIP_PIXELS: *v = g_gl.skip_pixels; break;
    default: MGMEM_FUZZ_ASSERT(false, "unexpected glGetIntegerv");
    }
    if (g_gl.fail_step == 1 && name == GL_UNPACK_ROW_LENGTH) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
}
const GLubyte *glGetString(GLenum name) {
    MGMEM_FUZZ_ASSERT(name == GL_EXTENSIONS, "bad glGetString");
    return reinterpret_cast<const GLubyte *>(g_gl.missing_gl_ext ? "" : "GL_OES_EGL_image");
}
void glGenTextures(GLsizei n, GLuint *out) {
    MGMEM_FUZZ_ASSERT(n == 1 && out, "bad glGenTextures");
    if (g_gl.fail_step == 4) { g_gl.fail_step = 0; *out = 0; return; }
    GLuint id = g_gl.next_tex++;
    if (g_gl.next_tex > 1000000) g_gl.next_tex = 100;
    while (g_gl.live_textures.count(id)) ++id;
    g_gl.live_textures[id] = true;
    *out = id;
}
void glBindTexture(GLenum type, GLuint value) {
    MGMEM_FUZZ_ASSERT(type == GL_TEXTURE_2D, "bad glBindTexture");
    g_gl.texture = static_cast<GLint>(value);
    if (g_gl.fail_step == 5) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
    if (g_gl.fail_step == 10 && static_cast<GLint>(value) == 77) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
}
void glBindBuffer(GLenum type, GLuint value) {
    MGMEM_FUZZ_ASSERT(type == GL_PIXEL_UNPACK_BUFFER, "bad glBindBuffer");
    g_gl.unpack_buffer = static_cast<GLint>(value);
    if (g_gl.fail_step == 6 && value == 0) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_OUT_OF_MEMORY); }
}
void glActiveTexture(GLenum) {}
void glPixelStorei(GLenum name, GLint value) {
    switch (name) {
    case GL_UNPACK_ALIGNMENT: g_gl.alignment = value; break;
    case GL_UNPACK_ROW_LENGTH: g_gl.row_length = value; break;
    case GL_UNPACK_SKIP_ROWS: g_gl.skip_rows = value; break;
    case GL_UNPACK_SKIP_PIXELS: g_gl.skip_pixels = value; break;
    default: MGMEM_FUZZ_ASSERT(false, "unexpected glPixelStorei");
    }
    if (g_gl.fail_step == 7) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
}
void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y,
                     GLsizei width, GLsizei height, GLenum format, GLenum type, const void *data) {
    MGMEM_FUZZ_ASSERT(target == GL_TEXTURE_2D && level == 0 && x == 0 && y == 0 && width > 0 && height > 0 &&
                      format == GL_RGBA && type == GL_UNSIGNED_BYTE && data != nullptr, "bad TexSubImage");
    MGMEM_FUZZ_ASSERT(g_gl.unpack_buffer == 0 && g_gl.skip_rows == 0 && g_gl.skip_pixels == 0, "dirty unpack");
    MGMEM_FUZZ_ASSERT((reinterpret_cast<uintptr_t>(data) & static_cast<uintptr_t>(g_gl.alignment - 1)) == 0,
                      "unaligned TexSubImage data");
    const uint64_t row_px = g_gl.row_length ? static_cast<uint64_t>(g_gl.row_length) : static_cast<uint64_t>(width);
    const uint64_t row_b = row_px * 4ull;
    const uint64_t step = (row_b + static_cast<uint64_t>(g_gl.alignment - 1)) /
                          static_cast<uint64_t>(g_gl.alignment) * static_cast<uint64_t>(g_gl.alignment);
    if (height <= 16 && width <= 64 && step <= 512) {
        const auto *bytes = static_cast<const unsigned char *>(data);
        volatile unsigned char a = bytes[0];
        volatile unsigned char b = bytes[static_cast<size_t>(height - 1) * static_cast<size_t>(step) +
                                         static_cast<size_t>(width) * 4u - 1u];
        (void)a; (void)b;
    }
    if (g_gl.fail_step == 9) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
    else if (g_gl.fail_step == 11) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_OUT_OF_MEMORY); }
    else if (g_gl.fail_step == 12) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_CONTEXT_LOST); }
}
void glFlush() {
    if (g_gl.fail_step == 14) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_OUT_OF_MEMORY); }
}
void glDeleteTextures(GLsizei n, const GLuint *v) {
    MGMEM_FUZZ_ASSERT(n == 1 && v && *v != 0, "bad glDeleteTextures");
    const auto it = g_gl.live_textures.find(*v);
    MGMEM_FUZZ_ASSERT(it != g_gl.live_textures.end(), "double-delete texture");
    g_gl.live_textures.erase(it);
    if (g_gl.fail_step == 15) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
}
static EGLClientBuffer fake_client(const AHardwareBuffer *buf) {
    if (g_gl.fail_step == 2 || !buf) { g_gl.fail_step = 0; return nullptr; }
    return reinterpret_cast<EGLClientBuffer>(const_cast<AHardwareBuffer *>(buf));
}
static EGLImageKHR fake_create_image(EGLDisplay d, EGLContext c, EGLenum target, EGLClientBuffer buf, const EGLint *) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && c == EGL_NO_CONTEXT && target == EGL_NATIVE_BUFFER_ANDROID && buf, "bad img");
    if (g_gl.fail_step == 3) { g_gl.fail_step = 0; return EGL_NO_IMAGE_KHR; }
    void *img = reinterpret_cast<void *>(static_cast<uintptr_t>(g_gl.next_img += 8));
    g_gl.live_images[img] = true;
    return img;
}
static EGLBoolean fake_destroy_image(EGLDisplay d, EGLImageKHR img) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && img != EGL_NO_IMAGE_KHR, "bad destroy_image");
    const auto it = g_gl.live_images.find(img);
    MGMEM_FUZZ_ASSERT(it != g_gl.live_images.end(), "double-destroy EGLImage");
    g_gl.live_images.erase(it);
    return EGL_TRUE;
}
static void fake_target_image(GLenum target, GLeglImageOES img) {
    MGMEM_FUZZ_ASSERT(target == GL_TEXTURE_2D && img != nullptr, "bad target_image");
    if (g_gl.fail_step == 8) { g_gl.fail_step = 0; g_gl.gl_errs.push_back(GL_INVALID_OPERATION); }
    if (g_gl.switch_ctx_on_target) { g_gl.switch_ctx_on_target = false; g_gl.wrong_ctx = true; }
    if (g_gl.allow_nested_reenter && !g_gl.in_nested) {
        g_gl.allow_nested_reenter = false;
        trigger_nested_clean_upload();
    }
}
static EGLSyncKHR fake_create_sync(EGLDisplay d, EGLenum kind, const EGLint *) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && kind == EGL_SYNC_NATIVE_FENCE_ANDROID, "bad create_sync");
    if (g_gl.fail_step == 13) { g_gl.fail_step = 0; return EGL_NO_SYNC_KHR; }
    void *s = reinterpret_cast<void *>(static_cast<uintptr_t>(g_gl.next_sync += 8));
    g_gl.live_syncs[s] = true;
    return s;
}
static EGLBoolean fake_destroy_sync(EGLDisplay d, EGLSyncKHR s) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && s != EGL_NO_SYNC_KHR, "bad destroy_sync");
    const auto it = g_gl.live_syncs.find(s);
    MGMEM_FUZZ_ASSERT(it != g_gl.live_syncs.end(), "double-destroy EGLSync");
    g_gl.live_syncs.erase(it);
    return EGL_TRUE;
}
static EGLint fake_dup_fence(EGLDisplay d, EGLSyncKHR s) {
    MGMEM_FUZZ_ASSERT(d == g_gl.display && s != EGL_NO_SYNC_KHR, "bad dup_fence");
    if (g_gl.dup_fence_fail) { g_gl.dup_fence_fail = false; return -1; }
    if (g_gl.dup_fence_bad_fd) { g_gl.dup_fence_bad_fd = false; return -2; }
    const int fd = fake_fd_alloc(g_default_prod_wait, g_default_prod_probe);
    if (g_gl.dup_fence_egl_err) { g_gl.dup_fence_egl_err = false; g_gl.egl_err = EGL_BAD_ALLOC; }
    return fd;
}
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    struct Entry { const char *n; __eglMustCastToProperFunctionPointerType fn; };
    const Entry table[] = {
        {"eglGetNativeClientBufferANDROID", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_client)},
        {"eglCreateImageKHR", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_create_image)},
        {"eglDestroyImageKHR", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_destroy_image)},
        {"glEGLImageTargetTexture2DOES", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_target_image)},
        {"eglCreateSyncKHR", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_create_sync)},
        {"eglDestroySyncKHR", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_destroy_sync)},
        {"eglDupNativeFenceFDANDROID", reinterpret_cast<__eglMustCastToProperFunctionPointerType>(fake_dup_fence)},
    };
    for (int i = 0; i < 7; ++i)
        if (std::strcmp(name, table[i].n) == 0)
            return (g_gl.missing_proc == i) ? nullptr : table[i].fn;
    return nullptr;
}
} // extern "C"

namespace {

void trigger_nested_clean_upload() {
    if (g_gl.in_nested) return;
    g_gl.in_nested = true;
    const auto saved_tex = g_gl.texture, saved_pbo = g_gl.unpack_buffer, saved_aln = g_gl.alignment,
               saved_row = g_gl.row_length, saved_sr = g_gl.skip_rows, saved_sp = g_gl.skip_pixels;
    const auto saved_wrong = g_gl.wrong_ctx;
    const auto saved_tok = g_gl.thread_token;
    const auto saved_r = g_default_ready_wait, saved_pw = g_default_prod_wait, saved_pp = g_default_prod_probe;
    g_gl.texture = 77; g_gl.unpack_buffer = 0; g_gl.alignment = 4; g_gl.row_length = 0; g_gl.skip_rows = 0; g_gl.skip_pixels = 0;
    g_gl.wrong_ctx = false; g_gl.thread_token = 1;
    g_default_ready_wait = 0; g_default_prod_wait = 0; g_default_prod_probe = 0;

    mgmem_domain_options_v1 dopt{sizeof(dopt), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, MGMEM_SYSTEM, 0, 256, 0, nullptr};
    mgmem_domain *d = nullptr;
    if (mgmem_domain_create_v1(&dopt, &d) == MGMEM_OK) {
        mgmem_handle_v1 h{};
        if (mgmem_allocate_v1(d, 64, 8, &h) == MGMEM_OK) {
            MgcLease lease{};
            mgmem_ahb_upload_desc udesc{};
            udesc.memory = d; udesc.allocation = h; udesc.length = 64; udesc.source_stride = 16;
            udesc.width = 4; udesc.height = 4; udesc.write_lease = &lease; udesc.on_error = on_error_cb;
            auto res = mgmem_ahb_upload_submit(&udesc);
            MGMEM_FUZZ_ASSERT(res.status == MGMEM_OK && res.pending, "nested submit");
            MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_wait(&res.pending, 0) == MGMEM_OK && !res.pending, "nested wait");
            MGMEM_FUZZ_ASSERT(mgmem_release_v1(d, h) == MGMEM_OK, "nested rel");
        }
        MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(d) == MGMEM_OK && mgmem_domain_collect_v1(d) == MGMEM_OK &&
                          mgmem_domain_destroy_v1(d) == MGMEM_OK, "nested destroy");
    }

    g_gl.texture = saved_tex; g_gl.unpack_buffer = saved_pbo; g_gl.alignment = saved_aln;
    g_gl.row_length = saved_row; g_gl.skip_rows = saved_sr; g_gl.skip_pixels = saved_sp;
    g_gl.wrong_ctx = saved_wrong; g_gl.thread_token = saved_tok;
    g_default_ready_wait = saved_r; g_default_prod_wait = saved_pw; g_default_prod_probe = saved_pp;
    g_gl.in_nested = false;
}

#if !defined(_WIN32)
void fuzz_sync_file_wait_and_probe(ByteStream &bs) {
    using clock = std::chrono::steady_clock;
    static constexpr int kFds[] = {INT_MIN, -2, -1, 0, 10};
    static constexpr int kTO[] = {INT_MIN, -2, -1, 0, 1, 10, INT_MAX};
    const int fd = kFds[bs.pick(sizeof(kFds) / sizeof(kFds[0]))];
    const int timeout_ms = kTO[bs.pick(sizeof(kTO) / sizeof(kTO[0]))];
    int64_t fake_us = 0;
    int polls = 0, ioctls = 0;
    bool confirmed_ok = false;

    auto now = [&] { return clock::time_point{} + std::chrono::microseconds(fake_us); };
    auto poll_once = [&](pollfd *p, int count, int rem) -> int {
        MGMEM_FUZZ_ASSERT(p && count == 1 && p->fd == fd, "bad poll");
        if (timeout_ms >= 0) MGMEM_FUZZ_ASSERT(rem >= 0, "neg rem");
        if (++polls > 10) return 0;
        const uint8_t b = bs.u8();
        fake_us += static_cast<int64_t>(b & 7u) * 600;
        const uint8_t act = (b >> 3) & 7u;
        if (act == 0) return 0;
        if (act == 1) { errno = EINTR; return -1; }
        if (act == 2) { errno = EAGAIN; return -1; }
        if (act == 3) { errno = EBADF; return -1; }
        short rev = 0;
        if (b & 1u) rev |= POLLIN;
        if (b & 2u) rev |= POLLERR;
        if (b & 4u) rev |= POLLHUP;
        if ((b >> 6) & 1u) rev |= POLLNVAL;
        p->revents = rev;
        return 1;
    };
    auto inspect = [&](int ifd, unsigned long req, void *data) -> int {
        MGMEM_FUZZ_ASSERT(ifd == fd && data != nullptr, "bad ioctl");
        if (++ioctls > 10) { errno = EPERM; return -1; }
        const uint8_t b = bs.u8();
        fake_us += static_cast<int64_t>(b & 7u) * 1000;
        const uint8_t act = (b >> 3) & 7u;
        if (req == SYNC_IOC_FILE_INFO) {
            if (act == 0) { errno = EINTR; return -1; }
            if (act == 1) { errno = ENOTTY; return -1; }
            if (act == 2) { errno = EPERM; return -1; }
            static constexpr int32_t kSt[] = {INT_MIN, -EIO, -1, 0, 1, 2, INT_MAX};
            auto *info = static_cast<sync_file_info *>(data);
            info->status = kSt[b % 7];
            if (info->status == 1) confirmed_ok = true;
            return 0;
        }
        if (act == 0) { errno = EINTR; return -1; }
        if (act == 1) { errno = ENOTTY; return -1; }
        static constexpr uint32_t kLens[] = {0, 1, 39, 40, 4096, 4097};
        static constexpr int32_t kSt[] = {INT_MIN, -EIO, -1, 0, 1, 2};
        auto *leg = static_cast<mgmem_detail::legacy_fence_buffer *>(data);
        leg->header.length = kLens[b % 6];
        leg->header.status = kSt[(b >> 4) % 6];
        if (leg->header.length >= 40 && leg->header.length <= 4096 && leg->header.status == 1) confirmed_ok = true;
        return 0;
    };

    const int wr = mgmem_detail::sync_file_wait_impl(fd, timeout_ms, now, poll_once, inspect);
    MGMEM_FUZZ_ASSERT(wr >= -2 && wr <= 2, "wait range");
    if (wr == 0 && fd >= 0) MGMEM_FUZZ_ASSERT(confirmed_ok, "wait 0 without status==1");
    confirmed_ok = false; ioctls = 0;
    const int pr = mgmem_detail::sync_file_probe_impl(fd, inspect);
    MGMEM_FUZZ_ASSERT(pr >= -2 && pr <= 2, "probe range");
    if (pr == 0 && fd >= 0) MGMEM_FUZZ_ASSERT(confirmed_ok, "probe 0 without status==1");
}
#endif

mgmem_status ext_retain_ok(void *) { return MGMEM_OK; }
mgmem_status ext_release_fail(void *) { return MGMEM_PROVIDER_ERROR; }
alignas(64) unsigned char g_ext_pool[64 * 256]{};
size_t g_ext_pool_next = 0;
uint64_t g_ext_id = 70000;

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ByteStream bs(data, size);
    const uint8_t top = bs.u8();

#if !defined(_WIN32)
    if ((top & 3u) == 0) fuzz_sync_file_wait_and_probe(bs);
#endif

    // Descriptor geometry & bad-arg fuzzing.
    if ((top & 3u) == 1) {
        static constexpr uint32_t kDims[] = {0, 1, 4, 1280, static_cast<uint32_t>(INT_MAX), UINT32_MAX};
        static constexpr uint64_t kStrides[] = {
            0, 1, 3, 4, 12, 16, static_cast<uint64_t>(INT_MAX) * 4ull + 4ull,
            (std::numeric_limits<uint64_t>::max)()
        };
        static constexpr int32_t kTO[] = {INT_MIN, -2, -1, 0, 10};
        mgmem_ahb_upload_desc bad{};
        bad.memory = bs.bit() ? reinterpret_cast<mgmem_domain *>(1) : nullptr;
        bad.write_lease = bs.bit() ? reinterpret_cast<MgcLease *>(1) : nullptr;
        bad.on_error = bs.bit() ? on_error_cb : nullptr;
        bad.width = kDims[bs.pick(sizeof(kDims) / sizeof(kDims[0]))];
        bad.height = kDims[bs.pick(sizeof(kDims) / sizeof(kDims[0]))];
        bad.source_stride = kStrides[bs.pick(sizeof(kStrides) / sizeof(kStrides[0]))];
        bad.length = bs.u64();
        bad.ready_timeout_ms = kTO[bs.pick(sizeof(kTO) / sizeof(kTO[0]))];
        bool ok = bad.memory && bad.write_lease && bad.on_error && bad.width && bad.height &&
                  bad.ready_timeout_ms >= -1 && bad.width <= static_cast<uint32_t>(INT_MAX) &&
                  bad.height <= static_cast<uint32_t>(INT_MAX) &&
                  (bad.source_stride % 4 == 0) && (bad.source_stride / 4 <= static_cast<uint64_t>(INT_MAX));
        if (ok) {
            const uint64_t row = uint64_t(bad.width) * 4ull;
            if (bad.source_stride < row ||
                uint64_t(bad.height - 1) > ((std::numeric_limits<uint64_t>::max)() - row) / bad.source_stride)
                ok = false;
            else if (uint64_t(bad.height - 1) * bad.source_stride + row > bad.length)
                ok = false;
        }
        if (!ok) {
            const auto r = mgmem_ahb_upload_submit(&bad);
            MGMEM_FUZZ_ASSERT(r.status == MGMEM_INVALID_ARGUMENT && !r.pending, "bad desc accepted");
        }
        MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_submit(nullptr).status == MGMEM_INVALID_ARGUMENT, "null submit");
        MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_phase(nullptr) == MGMEM_UPLOAD_NONE, "null phase");
    }

    const size_t fds_before = g_fds.size();
    const size_t gl_before = g_gl.live_objects();

    g_gl.reset_healthy();
    g_default_ready_wait = 0;
    g_default_prod_wait = 0;
    g_default_prod_probe = 0;

    static constexpr GLint kAligns[] = {1, 2, 4, 8, 4, 8, 0, 3};
    g_gl.texture = 77;
    g_gl.unpack_buffer = bs.bit() ? 66 : 0;
    g_gl.alignment = kAligns[bs.pick(sizeof(kAligns) / sizeof(kAligns[0]))];
    g_gl.row_length = bs.bit() ? 9 : 0;
    g_gl.skip_rows = bs.bit() ? 3 : 0;
    g_gl.skip_pixels = bs.bit() ? 2 : 0;
    const bool valid_align = (g_gl.alignment == 1 || g_gl.alignment == 2 || g_gl.alignment == 4 || g_gl.alignment == 8);
    if (!valid_align && !can_quarantine_more()) g_gl.alignment = 4;

    const GLint s_tex = g_gl.texture, s_pbo = g_gl.unpack_buffer, s_aln = g_gl.alignment,
                s_row = g_gl.row_length, s_sr = g_gl.skip_rows, s_sp = g_gl.skip_pixels;

    mgmem_domain_options_v1 dopt{sizeof(dopt), MGMEM_ABI_MAJOR, MGMEM_ABI_MINOR, 0, MGMEM_SYSTEM, 0, 4096, 0, nullptr};
    mgmem_domain *dom = nullptr;
    MGMEM_FUZZ_ASSERT(mgmem_domain_create_v1(&dopt, &dom) == MGMEM_OK && dom, "dom create");

    const uint32_t w = 1 + (bs.u8() % 4);
    const uint32_t h = 1 + (bs.u8() % 4);
    const uint64_t row_b = uint64_t(w) * 4ull;
    const uint64_t stride = row_b + (bs.u8() % 3) * 4ull;
    const uint64_t needed = uint64_t(h - 1) * stride + row_b;
    const uint64_t offset = bs.u8() % 4;
    const uint64_t alloc_sz = offset + needed + 16;

    const bool fail_chk = (bs.u8() % 31 == 0) && can_quarantine_more() && (g_ext_pool_next + 256 <= sizeof(g_ext_pool));
    mgmem_handle_v1 alloc{};
    bool alloc_live = true;
    if (fail_chk) {
        mgmem_external_buffer_checked_v1 eb{};
        eb.struct_size = sizeof(eb); eb.abi_major = MGMEM_ABI_MAJOR; eb.abi_minor = MGMEM_ABI_MINOR;
        eb.data = g_ext_pool + g_ext_pool_next; g_ext_pool_next += 256;
        eb.capacity_bytes = 256; eb.alignment = 8; eb.external_id = ++g_ext_id;
        eb.access = MGMEM_READ; eb.retain = ext_retain_ok; eb.release_checked = ext_release_fail;
        eb.managing_runtime_origin = mgmem_runtime_origin_v1();
        MGMEM_FUZZ_ASSERT(mgmem_import_external_checked_v1(dom, &eb, &alloc) == MGMEM_OK, "chk imp");
    } else {
        MGMEM_FUZZ_ASSERT(mgmem_allocate_v1(dom, alloc_sz, 8, &alloc) == MGMEM_OK, "alloc");
    }

    auto *lease = new MgcLease();
    lease->width = w; lease->height = h; lease->row_stride = row_b;
    mgmem_ahb_upload *tok = nullptr;
    ErrorReenterCtx err_ctx{&tok, static_cast<uint8_t>(bs.u8() % 6), false};

    const uint8_t sf = bs.u8() % 20;
    bool expect_restore = false;
    if (sf == 1) g_gl.missing_egl_ext = true;
    else if (sf == 2) g_gl.missing_gl_ext = true;
    else if (sf == 3) g_gl.missing_proc = bs.u8() % 7;
    else if (sf == 4) g_gl.thread_token = 0;
    else if (sf == 5) g_gl.major_ver = 2;
    else if (sf == 6) { g_default_ready_wait = 1; lease->cancel_status = bs.bit() ? MGMEM_BUSY : MGMEM_OK; lease->cancel_compute_status = lease->cancel_status == MGMEM_BUSY ? -3 : 0; }
    else if (sf == 7) {
        // Geometry mismatch: note W3A-2 validates geometry before waiting ready_fd;
        // accept both pre-wait and post-wait cancel/unsupported outcomes cleanly!
        lease->width = w + 1;
        lease->cancel_status = bs.bit() ? MGMEM_BUSY : MGMEM_OK;
        lease->cancel_compute_status = lease->cancel_status == MGMEM_BUSY ? -3 : 0;
    } else if (sf == 8) { lease->begin_status = MGMEM_BUSY; }
    else if (sf == 9 && can_quarantine_more()) { g_default_ready_wait = bs.bit() ? -2 : 2; }
    else if (sf == 10 && can_quarantine_more()) { lease->ready_fd_override = -2; }
    else if (sf == 11 && can_quarantine_more()) { lease->begin_status = MGMEM_PROVIDER_ERROR; lease->hard_begin = true; }
    else if (sf == 12 && can_quarantine_more()) { g_gl.fail_step = 1 + (bs.u8() % 14); }
    else if (sf == 13 && can_quarantine_more()) { g_gl.switch_ctx_on_target = true; }
    else if (sf == 14 && can_quarantine_more()) { g_gl.dup_fence_fail = true; }
    else if (sf == 15 && can_quarantine_more()) { g_gl.dup_fence_bad_fd = true; }
    else if (sf == 16 && can_quarantine_more()) { g_gl.dup_fence_egl_err = true; }
    else if (sf == 17) { g_gl.allow_nested_reenter = true; }
    else expect_restore = valid_align;

    mgmem_ahb_upload_desc desc{};
    desc.memory = dom; desc.allocation = alloc; desc.offset = offset; desc.length = needed;
    desc.source_stride = stride; desc.width = w; desc.height = h;
    desc.write_lease = lease; desc.ready_timeout_ms = bs.bit() ? 0 : -1;
    desc.on_error = on_error_cb; desc.error_context = &err_ctx;

    const auto res = mgmem_ahb_upload_submit(&desc);
    tok = res.pending;
    g_gl.allow_nested_reenter = false;
    bool quarantined = (tok && res.phase == MGMEM_UPLOAD_QUARANTINED);

    if (res.status == MGMEM_OK && expect_restore) {
        MGMEM_FUZZ_ASSERT(g_gl.texture == s_tex && g_gl.unpack_buffer == s_pbo &&
                          g_gl.alignment == s_aln && g_gl.row_length == s_row &&
                          g_gl.skip_rows == s_sr && g_gl.skip_pixels == s_sp,
                          "GL state not restored");
    }

    if (fail_chk && tok && alloc_live) {
        MGMEM_FUZZ_ASSERT(mgmem_release_v1(dom, alloc) == MGMEM_OK, "rel owner fail_chk");
        alloc_live = false;
    }

    for (int step = 0; step < 10 && tok && !bs.empty(); ++step) {
        const uint8_t op = bs.u8() % 5;
        int32_t cs = 99;
        if (op == 0 || op == 1) {
            const uint8_t wf = bs.u8() % 10;
            int32_t to = wf == 0 ? -2 : (wf == 1 ? -1 : 0);
            int pw = 0, pp = 0;
            if (wf == 2) { pw = 1; pp = 1; }
            else if (wf == 3) { pw = 2; pp = 2; }
            else if (wf == 4 && can_quarantine_more()) { pw = -1; pp = -1; }
            else if (wf == 5) { g_gl.thread_token = 2; }
            else if (wf == 6) { g_gl.wrong_ctx = true; }
            else if (wf == 7) { lease->publish_status = MGMEM_BUSY; }
            else if (wf == 8 && can_quarantine_more()) { g_gl.fail_step = 15; }
            for (auto &kv : g_fds) { kv.second.wait_behavior = pw; kv.second.probe_behavior = pp; }
            (void)mgmem_ahb_upload_wait(&tok, to);
            g_gl.thread_token = 1; g_gl.wrong_ctx = false; g_gl.fail_step = 0;
            lease->publish_status = MGMEM_OK;
        } else if (op == 2) {
            lease->publish_status = (bs.u8() % 3 == 0) ? MGMEM_BUSY : MGMEM_OK;
            (void)mgmem_ahb_upload_retry(tok, &cs);
            lease->publish_status = MGMEM_OK;
        } else if (op == 3) {
            lease->cancel_status = (bs.u8() % 3 == 0) ? MGMEM_BUSY : MGMEM_OK;
            lease->cancel_compute_status = lease->cancel_status == MGMEM_BUSY ? -3 : 0;
            (void)mgmem_ahb_upload_cancel(&tok, &cs);
            lease->cancel_status = MGMEM_OK; lease->cancel_compute_status = 0;
        } else {
            if (mgmem_ahb_upload_phase(tok) == MGMEM_UPLOAD_QUARANTINED) {
                quarantined = true;
                MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_wait(&tok, 0) == MGMEM_PROVIDER_ERROR, "quar wait");
                MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_cancel(&tok, &cs) == MGMEM_BUSY && cs == 0, "quar cancel");
                MGMEM_FUZZ_ASSERT(mgmem_ahb_upload_retry(tok, &cs) == MGMEM_INVALID_ARGUMENT && cs == 0, "quar retry");
            }
        }
        if (tok && mgmem_ahb_upload_phase(tok) == MGMEM_UPLOAD_QUARANTINED) quarantined = true;
    }

    if (tok && !quarantined) {
        g_gl.reset_healthy();
        lease->publish_status = MGMEM_OK; lease->cancel_status = MGMEM_OK; lease->cancel_compute_status = 0;
        for (auto &kv : g_fds) { kv.second.wait_behavior = 0; kv.second.probe_behavior = 0; }
        const uint32_t ph = mgmem_ahb_upload_phase(tok);
        int32_t cs = 0;
        if (ph == MGMEM_UPLOAD_CANCEL) {
            if (mgmem_ahb_upload_cancel(&tok, &cs) != MGMEM_OK) quarantined = true;
        } else if (ph == MGMEM_UPLOAD_PRODUCING || ph == MGMEM_UPLOAD_PUBLISH || ph == MGMEM_UPLOAD_RETIRE) {
            if (mgmem_ahb_upload_wait(&tok, 0) != MGMEM_OK) quarantined = true;
        } else {
            quarantined = true;
        }
    }

    if (fail_chk && !quarantined && alloc_live) {
        if (mgmem_release_v1(dom, alloc) == MGMEM_PROVIDER_ERROR) quarantined = true;
        alloc_live = false;
    }

    if (quarantined) {
        if (tok) g_quar_uploads[g_quar_upload_cnt++] = tok;
        g_quar_domains[g_quar_domain_cnt++] = dom;
        g_quar_leases[g_quar_lease_cnt++] = lease;
        return 0;
    }

    MGMEM_FUZZ_ASSERT(!tok && !lease->reserved, "clean upload leak");
    MGMEM_FUZZ_ASSERT(g_fds.size() == fds_before, "FD leak in clean episode");
    MGMEM_FUZZ_ASSERT(g_gl.live_objects() == gl_before, "GL/EGL leak in clean episode");
    delete lease;
    if (alloc_live) MGMEM_FUZZ_ASSERT(mgmem_release_v1(dom, alloc) == MGMEM_OK, "clean rel");
    MGMEM_FUZZ_ASSERT(mgmem_domain_begin_close_v1(dom) == MGMEM_OK && mgmem_domain_collect_v1(dom) == MGMEM_OK &&
                      mgmem_domain_destroy_v1(dom) == MGMEM_OK, "clean destroy");
    return 0;
}

#if !defined(MGMEM_FUZZ_USE_LIBFUZZER)
int main(int argc, char **argv) {
    const std::vector<std::vector<uint8_t>> seeds = {
        {0x00, 0x02, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x03, 0x04, 0x05},
        {0x01, 0x05, 0x07, 0x00, 0x03, 0x01, 0x02, 0x04, 0x01, 0x02, 0x03, 0x04, 0x05},
        {0x02, 0x01, 0x00, 0x00, 0x11, 0x00, 0x00, 0x05, 0x03, 0x01, 0x02, 0x04, 0x05},
    };
    return mgmem_fuzz::run_standalone("fuzz_gpu_ahb_gles_state", argc, argv, seeds, 20000, 128);
}
#endif
