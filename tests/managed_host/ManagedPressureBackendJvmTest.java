// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package io.github.jichuo1.meguviz.memory.android;

import android.content.Context;
import java.lang.reflect.Method;

/** The Android types here are host stubs, not an Android runtime test. */
public final class ManagedPressureBackendJvmTest {
    public static void main(String[] args) throws Exception {
        ManagedMemoryDomain d = ManagedMemoryDomain.system(8192);
        ManagedPressureBackend backend = new ManagedPressureBackend(d.attachPressure(4096, 1024));
        MemoryPressureAdapter adapter = new MemoryPressureAdapter(new Context(), backend);
        Method quarantine = ManagedMemoryDomain.class.getDeclaredMethod("quarantineAfterUnknown", int.class);
        quarantine.setAccessible(true);
        quarantine.invoke(d, 9);
        adapter.onTrimMemory(15);
        adapter.onLowMemory();
        if (backend.rejectedEvents() != 2 || backend.lastNotificationStatus() != 9 || adapter.forwardedEvents() != 0)
            throw new AssertionError("quarantined callback rejection was not observable");
        if (backend.awaitClosed(0)) throw new AssertionError("quarantine was reported as closed");
        try { adapter.close(); throw new AssertionError("quarantined close reported success"); }
        catch (ManagedMemoryDomain.ManagedException expected) {
            if (expected.status() != 9) throw expected;
        }
        // Happy-path backend forwarding, invalid pressure rejection, bounds, and clean shutdown.
        try { new ManagedPressureBackend(null); throw new AssertionError("null pressure accepted"); }
        catch (IllegalArgumentException expected) { }
        ManagedMemoryDomain healthy = ManagedMemoryDomain.system(8192);
        ManagedMemoryDomain.Pressure healthyPressure = healthy.attachPressure(4096, 1024);
        ManagedPressureBackend okBackend = new ManagedPressureBackend(healthyPressure);
        MemoryPressureAdapter okAdapter = new MemoryPressureAdapter(new Context(), okBackend);
        if (okBackend.notifyPressure(-1) != 1 || okBackend.notifyPressure(3) != 1 ||
                okBackend.rejectedEvents() != 2 || okBackend.lastNotificationStatus() != 1)
            throw new AssertionError("invalid pressure level handling");
        try { okBackend.awaitClosed(-1); throw new AssertionError("negative timeout accepted"); }
        catch (IllegalArgumentException expected) { }
        try { okBackend.awaitClosed(60_001); throw new AssertionError("oversized timeout accepted"); }
        catch (IllegalArgumentException expected) { }
        try { okAdapter.requestPressure(-1); throw new AssertionError("negative requestPressure accepted"); }
        catch (IllegalArgumentException expected) { }
        try { okAdapter.requestPressure(3); throw new AssertionError("out-of-range requestPressure accepted"); }
        catch (IllegalArgumentException expected) { }
        int[] levels = {4, 5, 14, 15, 19, 20, 39, 40, 79, 80};
        int[] expectedClass = {-1, MemoryPressureAdapter.MODERATE, MemoryPressureAdapter.MODERATE,
            MemoryPressureAdapter.CRITICAL, MemoryPressureAdapter.CRITICAL, -1, -1,
            MemoryPressureAdapter.MODERATE, MemoryPressureAdapter.MODERATE, MemoryPressureAdapter.CRITICAL};
        for (int i = 0; i < levels.length; ++i) {
            if (MemoryPressureAdapter.classify(levels[i]) != expectedClass[i])
                throw new AssertionError("classify mismatch at level " + levels[i]);
        }
        okAdapter.onTrimMemory(20); // UI_HIDDEN ignored
        if (okAdapter.ignoredLifecycleEvents() != 1 || okAdapter.forwardedEvents() != 0)
            throw new AssertionError("UI_HIDDEN should be ignored");
        if (okAdapter.requestPressure(MemoryPressureAdapter.CRITICAL) != 0 ||
                okAdapter.restoreBudget() != 0 || okAdapter.forwardedEvents() != 2 ||
                okBackend.lastNotificationStatus() != 0 || okAdapter.logicalSnapshot() == null)
            throw new AssertionError("healthy forwarding failed");
        okAdapter.close();
        if (!okAdapter.awaitClosed(5000)) throw new AssertionError("healthy pressure close timeout");
        if (okBackend.notifyPressure(MemoryPressureAdapter.NORMAL) != 7 || okBackend.rejectedEvents() != 3)
            throw new AssertionError("closed backend should reject notifications with IS_CLOSED");
        healthy.beginClose();
        long deadline = System.nanoTime() + 8_000_000_000L;
        while (healthy.state() != ManagedMemoryDomain.CLOSED && System.nanoTime() < deadline) Thread.sleep(2);
        if (healthy.state() != ManagedMemoryDomain.CLOSED) throw new AssertionError("healthy domain close timeout");
        healthy.forgetClosed();
        // Constructor failure when registerComponentCallbacks throws closes backend cleanly.
        try { new MemoryPressureAdapter(null, okBackend); throw new AssertionError("null context"); }
        catch (IllegalArgumentException expected) { }
        try { new MemoryPressureAdapter(new Context(), null); throw new AssertionError("null backend"); }
        catch (IllegalArgumentException expected) { }
        final boolean[] closeCalled = {false};
        MemoryPressureAdapter.Backend stubBackend = new MemoryPressureAdapter.Backend() {
            @Override public int notifyPressure(int pressure) { return 0; }
            @Override public void beginClose() { closeCalled[0] = true; }
            @Override public boolean awaitClosed(long timeoutMillis) { return closeCalled[0]; }
            @Override public long[] snapshot() { return null; }
        };
        Context failingContext = new Context() {
            @Override public void registerComponentCallbacks(android.content.ComponentCallbacks2 cb) {
                throw new RuntimeException("register failed");
            }
        };
        try { new MemoryPressureAdapter(failingContext, stubBackend); throw new AssertionError("register failure lost"); }
        catch (RuntimeException expected) { }
        if (!closeCalled[0]) throw new AssertionError("failed registration did not call beginClose");
        System.out.println("managed pressure callback rejection passed (host stubs)");
    }
}
