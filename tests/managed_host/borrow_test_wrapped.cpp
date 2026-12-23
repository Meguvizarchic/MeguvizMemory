// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

// Test-only build of the real borrowing adapter with one intercepted C call.
// Production builds compile the unmodified adapter directly.
#define mgmem_borrow_release_v1 managed_test_borrow_release_v1
#define Java_io_github_jichuo1_meguviz_memory_android_NativeMemoryLease_nativeClaim managed_test_real_nativeClaim
#define Java_io_github_jichuo1_meguviz_memory_android_NativeMemoryLease_nativeClose managed_test_real_nativeClose
#include "../../adapters/android/native/borrow_jni.cpp"
