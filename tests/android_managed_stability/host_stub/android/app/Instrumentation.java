// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package android.app;
import android.content.Context;
import android.os.Bundle;
public class Instrumentation {
    public static int code = -1;
    public static Bundle result;
    public void onCreate(Bundle args) {}
    public void start() {}
    public void onStart() {}
    public Context getTargetContext() { return new Context(); }
    public void finish(int c, Bundle r) { code = c; result = r; }
}
