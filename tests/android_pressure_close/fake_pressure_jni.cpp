// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <jni.h>

#define BACKEND(method) Java_io_github_jichuo1_meguviz_memory_android_NativePressureBackend_##method

extern "C" JNIEXPORT jlong JNICALL BACKEND(nativeCreate)(JNIEnv *, jclass, jlong, jlong, jlong, jlong, jobject, jlongArray) {
    return 1;
}
extern "C" JNIEXPORT jint JNICALL BACKEND(nativeBeginClose)(JNIEnv *env, jclass, jlong) {
    jclass test = env->FindClass("NativeBackendConcurrencyTest");
    if (!test) return 9;
    jmethodID callback = env->GetStaticMethodID(test, "onNativeBeginClose", "()I");
    if (!callback) return 9;
    return env->CallStaticIntMethod(test, callback);
}
extern "C" JNIEXPORT void JNICALL BACKEND(nativePollCompletion)(JNIEnv *, jclass, jlong) {}
extern "C" JNIEXPORT jint JNICALL BACKEND(nativeNotify)(JNIEnv *, jclass, jlong, jint) { return 0; }
