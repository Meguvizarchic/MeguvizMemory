// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#ifndef MGMEM_ANDROID_PRESSURE_JNI_H
#define MGMEM_ANDROID_PRESSURE_JNI_H
#include <mgmem/pressure.h>

#ifndef MGMEM_ANDROID_JNI_API
#if defined(_WIN32) && (defined(MGMEM_ANDROID_JNI_SHARED) || defined(MGMEM_PRESSURE_SHARED))
# if defined(MGMEM_ANDROID_JNI_BUILDING) || defined(MGMEM_PRESSURE_BUILDING)
#  define MGMEM_ANDROID_JNI_API __declspec(dllexport)
# else
#  define MGMEM_ANDROID_JNI_API __declspec(dllimport)
# endif
#elif !defined(_WIN32) && defined(__GNUC__)
# define MGMEM_ANDROID_JNI_API __attribute__((visibility("default")))
#else
# define MGMEM_ANDROID_JNI_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Implemented by the Android JNI composition, not core. It owns a controller
 * registration, not domain storage. The same final mgmem runtime must be used.
 * NULL out_registration returns INVALID_ARGUMENT; otherwise *out_registration
 * is zeroed on failure. Exceeding the 1024 active/quarantined registration
 * limit or registration ID exhaustion returns OUT_OF_MEMORY.
 * Java wraps the returned monotonic ID with fromNativeRegistration; it is not
 * an address and must not be cast or persisted across process/runtime lifetime. */
MGMEM_ANDROID_JNI_API mgmem_status mgmem_android_pressure_register_v1(mgmem_domain *domain,
    const mgmem_domain_lifetime_v1 *lifetime, const mgmem_pressure_options_v1 *options,
    uint64_t *out_registration);
/* Async detach/close. MGMEM_OK confirms cleanup admission, not completion;
 * MGMEM_BUSY means another admission is still in progress and may be retried.
 * MGMEM_OUT_OF_MEMORY means worker construction failed before admission.
 * Zero, unknown, or already-reaped registrations return MGMEM_IS_CLOSED.
 * For external registrations it never closes the foreign domain. Owned Java
 * factory registrations include their domain's quiet close. See the Android
 * pressure contract for lifecycle and exceptional thread-resource limits. */
MGMEM_ANDROID_JNI_API mgmem_status mgmem_android_pressure_unregister_v1(uint64_t registration);
#ifdef __cplusplus
}
#endif
#endif
