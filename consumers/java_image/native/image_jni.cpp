// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/android_borrow_jni.h>
#include <jni.h>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>

namespace {
bool utf8_to_utf16(const char *input, std::vector<jchar> &out) {
    out.clear();
    if (!input || !*input) return false;
    const auto limit = static_cast<std::size_t>((std::numeric_limits<jsize>::max)());
    for (const auto *p = reinterpret_cast<const unsigned char *>(input); *p;) {
        uint32_t code = 0;
        const unsigned char b0 = *p++;
        if (b0 < 0x80) {
            code = b0;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            const unsigned char b1 = *p++;
            if ((b1 & 0xC0) != 0x80) return false;
            code = (static_cast<uint32_t>(b0 & 0x1F) << 6) | static_cast<uint32_t>(b1 & 0x3F);
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            const unsigned char b1 = *p++;
            if ((b1 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            const unsigned char b2 = *p++;
            if ((b2 & 0xC0) != 0x80) return false;
            code = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
                   (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                   static_cast<uint32_t>(b2 & 0x3F);
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            const unsigned char b1 = *p++;
            if ((b1 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 >= 0x90) return false;
            const unsigned char b2 = *p++;
            if ((b2 & 0xC0) != 0x80) return false;
            const unsigned char b3 = *p++;
            if ((b3 & 0xC0) != 0x80) return false;
            code = (static_cast<uint32_t>(b0 & 0x07) << 18) |
                   (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                   (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                   static_cast<uint32_t>(b3 & 0x3F);
        } else {
            return false;
        }
        if (code <= 0xFFFFu) {
            if (out.size() >= limit) return false;
            out.push_back(static_cast<jchar>(code));
        } else {
            if (limit - out.size() < 2) return false;
            const uint32_t v = code - 0x10000u;
            out.push_back(static_cast<jchar>(0xD800u + (v >> 10)));
            out.push_back(static_cast<jchar>(0xDC00u + (v & 0x3FFu)));
        }
    }
    return !out.empty();
}
}
#endif

// Optional OS module identity probe only; no domain, owner or lease state.
#define JNI_NAME(method) Java_io_github_jichuo1_meguviz_memory_image_JavaImage_##method

extern "C" JNIEXPORT jobjectArray JNICALL JNI_NAME(nativeModulePaths)(JNIEnv *env, jclass) {
    try {
#if defined(_WIN32)
        auto path_for = [](uintptr_t address, std::wstring &out) {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(address), &module)) return false;
            std::vector<wchar_t> buffer(32768);
            const DWORD count = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (!count || count >= buffer.size()) return false;
            out.assign(buffer.data(), count); return true;
        };
        std::wstring core, jni;
        if (!path_for(reinterpret_cast<uintptr_t>(&mgmem_abi_version_v1), core) ||
            !path_for(reinterpret_cast<uintptr_t>(&mgmem_android_borrow_register_v1), jni)) return nullptr;
        jclass string_class = env->FindClass("java/lang/String");
        if (!string_class || env->ExceptionCheck()) {
            if (string_class) env->DeleteLocalRef(string_class);
            return nullptr;
        }
        jobjectArray result = env->NewObjectArray(2, string_class, nullptr);
        env->DeleteLocalRef(string_class);
        if (!result || env->ExceptionCheck()) {
            if (result) env->DeleteLocalRef(result);
            return nullptr;
        }
        const std::wstring *paths[] = {&core, &jni};
        for (jsize i = 0; i < 2; ++i) {
            if (paths[i]->size() > static_cast<std::size_t>((std::numeric_limits<jsize>::max)())) {
                env->DeleteLocalRef(result);
                return nullptr;
            }
            jstring value = env->NewString(reinterpret_cast<const jchar *>(paths[i]->data()), static_cast<jsize>(paths[i]->size()));
            if (!value || env->ExceptionCheck()) {
                if (value) env->DeleteLocalRef(value);
                env->DeleteLocalRef(result);
                return nullptr;
            }
            env->SetObjectArrayElement(result, i, value);
            env->DeleteLocalRef(value);
            if (env->ExceptionCheck()) {
                env->DeleteLocalRef(result);
                return nullptr;
            }
        }
#else
        Dl_info core{}, jni{};
        if (!dladdr(reinterpret_cast<const void *>(&mgmem_abi_version_v1), &core) || !core.dli_fname ||
            !dladdr(reinterpret_cast<const void *>(&mgmem_android_borrow_register_v1), &jni) || !jni.dli_fname) return nullptr;
        jclass string_class = env->FindClass("java/lang/String");
        if (!string_class || env->ExceptionCheck()) {
            if (string_class) env->DeleteLocalRef(string_class);
            return nullptr;
        }
        jobjectArray result = env->NewObjectArray(2, string_class, nullptr);
        env->DeleteLocalRef(string_class);
        if (!result || env->ExceptionCheck()) {
            if (result) env->DeleteLocalRef(result);
            return nullptr;
        }
        const char *paths[] = {core.dli_fname, jni.dli_fname};
        std::vector<jchar> utf16;
        for (jsize i = 0; i < 2; ++i) {
            if (!utf8_to_utf16(paths[i], utf16)) {
                env->DeleteLocalRef(result);
                return nullptr;
            }
            jstring value = env->NewString(utf16.data(), static_cast<jsize>(utf16.size()));
            if (!value || env->ExceptionCheck()) {
                if (value) env->DeleteLocalRef(value);
                env->DeleteLocalRef(result);
                return nullptr;
            }
            env->SetObjectArrayElement(result, i, value);
            env->DeleteLocalRef(value);
            if (env->ExceptionCheck()) {
                env->DeleteLocalRef(result);
                return nullptr;
            }
        }
#endif
        return result;
    } catch (...) { return nullptr; }
}
