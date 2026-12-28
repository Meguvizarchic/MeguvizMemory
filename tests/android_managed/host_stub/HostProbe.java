// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

import android.app.Instrumentation;
import io.github.jichuo1.meguviz.memory.android.ManagedInstrumentation;
public final class HostProbe {
    public static void main(String[] args) {
        ManagedInstrumentation probe = new ManagedInstrumentation();
        if (args.length != 0) probe.onCreate(new android.os.Bundle() {
            @Override public String getString(String key) { return "probe_scope".equals(key) ? args[0] : null; }
        });
        probe.onStart();
        if (Instrumentation.result == null) { System.out.println("{\"host_status\":\"NO_REPORT\"}"); System.exit(1); }
        String report = Instrumentation.result.getString("report_json");
        System.out.println(report == null ? "{\"host_status\":\"NO_REPORT\"}" : report);
        if (Instrumentation.code != 0 || report == null || !report.contains("\"status\":\"PASS\"")) System.exit(1);
    }
}
