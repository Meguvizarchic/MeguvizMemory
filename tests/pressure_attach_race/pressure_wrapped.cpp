// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

// Test-only wrapper: intercept just the controller's core snapshot calls.
// The linked core itself is unchanged and uses the real snapshot function.
#include <mgmem/pressure.h>
extern "C" mgmem_status pressure_attach_test_snapshot(
    mgmem_domain *, mgmem_snapshot_v1 *, uint32_t);
#define mgmem_domain_snapshot_v1 pressure_attach_test_snapshot
#include "../../adapters/android/native/pressure.cpp"
#undef mgmem_domain_snapshot_v1
