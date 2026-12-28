// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

import android.app.Instrumentation;
import io.github.jichuo1.meguviz.memory.android.NativeBorrowInstrumentation;

/** Runs the real instrumentation methods with host-only Android stubs. */
public class HostProbe {
    public static void main(String[] args) {
        new NativeBorrowInstrumentation().onStart();
        if(Instrumentation.result==null)throw new AssertionError("missing report");
        String report=Instrumentation.result.getString("report_json");
        if(report==null)throw new AssertionError("missing report JSON");
        if(Instrumentation.code==0 && !report.contains("\"checks\":74"))
            throw new AssertionError("unexpected borrow probe checks: "+report);
        System.out.println("INSTRUMENTATION_RESULT: report_json="+report);
        System.out.println("INSTRUMENTATION_CODE: "+Instrumentation.code);
    }
}
