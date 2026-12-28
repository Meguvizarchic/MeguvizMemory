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
#include <string>
#include <vector>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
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
        for (jsize i = 0; i < 2; ++i) {
            jstring value = env->NewStringUTF(paths[i]);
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
