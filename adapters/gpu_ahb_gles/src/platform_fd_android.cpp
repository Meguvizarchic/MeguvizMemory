// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

#include "platform.hpp"
#include "../../common/sync_file_wait.hpp"
#include <unistd.h>

int mgmem_upload_platform_wait(int fd, int timeout_ms) noexcept {
    return mgmem_detail::sync_file_wait(fd, timeout_ms);
}
int mgmem_upload_platform_probe(int fd) noexcept {
    return mgmem_detail::sync_file_probe(fd);
}
void mgmem_upload_platform_close_fd(int fd) noexcept { if (fd >= 0) (void)close(fd); }
