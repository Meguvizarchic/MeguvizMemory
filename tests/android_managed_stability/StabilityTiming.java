// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package io.github.jichuo1.meguviz.memory.android;

/** Monotonic clocks only; preparation never contributes to workload duration. */
final class StabilityTiming {
    private StabilityTiming() {}
    static boolean expired(long began, long now, long limitNanos) { return now - began >= limitNanos; }
    static boolean qualified(long requestedMillis, long workloadStarted, long now, int rounds) {
        return requestedMillis >= 900_000 && workloadStarted != 0 && rounds > 0 &&
            now - workloadStarted >= requestedMillis * 1_000_000L;
    }
}
