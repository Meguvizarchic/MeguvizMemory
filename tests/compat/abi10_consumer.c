// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/mgmem.h>
#if MGMEM_ABI_MAJOR != 1u || MGMEM_ABI_MINOR != 0u
#error This consumer must compile against the frozen ABI 1.0 header
#endif
/* The unchanged original C consumer is compiled with the original declarations
 * and linked to the new runtime. Rebuilding against current headers would not
 * exercise backward-compatible descriptor sizes and minor-version admission. */
#include "../c_consumer.c"
