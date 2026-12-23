// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

// Test-only interception of the complete adapter cancellation call.
#define mgmem_android_borrow_cancel_v1 managed_test_borrow_cancel_v1
#define Java_io_github_jichuo1_meguviz_memory_android_ManagedMemoryDomain_nativeRelease managed_test_real_managedRelease
#define Java_io_github_jichuo1_meguviz_memory_android_ManagedMemoryDomain_nativeAllocate managed_test_real_managedAllocate
#define Java_io_github_jichuo1_meguviz_memory_android_ManagedMemoryDomain_nativeState managed_test_real_managedState
#include "../../adapters/android/native/workspace_jni.cpp"
