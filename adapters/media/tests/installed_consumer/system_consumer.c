// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include <mgmem/media_read_bridge.h>

int main(void) {
    mgmem_handle_v1 output = {0};
    int32_t status = -1;
    return mgmem_media_import_read_v1(0, 0, 1, 0, 0, &output, &status) == MGMEM_INVALID_ARGUMENT &&
           output.id == 0 && status == 0 ? 0 : 1;
}
