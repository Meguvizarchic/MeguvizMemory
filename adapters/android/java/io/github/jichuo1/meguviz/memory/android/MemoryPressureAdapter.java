// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package io.github.jichuo1.meguviz.memory.android;

import android.content.ComponentCallbacks2;
import android.content.Context;
import android.content.res.Configuration;
import android.os.Looper;
import java.util.concurrent.atomic.AtomicLong;

/** Framework callback registration. Notifications must not perform cleanup or
 * wait for it; short admission locks may still contend and have no hard timing
 * bound. Observation and awaitClosed belong on a caller-selected worker. No UI
 * buffer, Bitmap, HWUI or another library's resource is reclaimed by this adapter. */
public final class MemoryPressureAdapter implements ComponentCallbacks2, AutoCloseable {
    public static final int NORMAL = 0, MODERATE = 1, CRITICAL = 2;
    public interface Backend {
        int notifyPressure(int pressure);
        void beginClose();
        boolean awaitClosed(long timeoutMillis);
        long[] snapshot();
    }
    private final Context context;
    private final Backend backend;
    private final Object state = new Object();
    private boolean closed, unregistered, cleanupAccepted, closeInProgress;
    private Thread closeThread;
    private final AtomicLong forwarded = new AtomicLong(), ignored = new AtomicLong();

    public MemoryPressureAdapter(Context context, Backend backend) {
        if (context == null || backend == null) throw new IllegalArgumentException("context/backend required");
        Context application = context.getApplicationContext();
        this.context = application == null ? context : application;
        this.backend = backend;
        try { this.context.registerComponentCallbacks(this); }
        catch (RuntimeException | Error error) {
            closed = true;
            try { backend.beginClose(); }
            catch (Throwable cleanup) {
                try { error.addSuppressed(cleanup); } catch (Throwable ignored) {}
            }
            throw error;
        }
    }
    /** UI_HIDDEN is lifecycle information, not proof of memory pressure.
     * Restore is explicit; newer intermediate pressure levels use ranges. */
    public static int classify(int level) {
        if (level >= 80) return CRITICAL;
        if (level >= 40) return MODERATE;
        if (level >= 20) return -1;
        if (level >= 15) return CRITICAL;
        if (level >= 5) return MODERATE;
        return -1;
    }
    public int requestPressure(int pressure) {
        if (pressure < NORMAL || pressure > CRITICAL) throw new IllegalArgumentException("unknown pressure");
        synchronized (state) {
            if (closed) return 7; // MGMEM_IS_CLOSED
        }
        // No caller-controlled backend operation runs under state. A native
        // backend pins its registration for the complete call; racing close
        // either follows an accepted event or returns IS_CLOSED.
        int status = backend.notifyPressure(pressure);
        if (status == 0) forwarded.incrementAndGet();
        return status;
    }
    public int restoreBudget() { return requestPressure(NORMAL); }
    @Override public void onTrimMemory(int level) {
        int pressure = classify(level);
        if (pressure < 0) { ignored.incrementAndGet(); return; }
        requestPressure(pressure);
    }
    @Override public void onLowMemory() { requestPressure(CRITICAL); }
    @Override public void onConfigurationChanged(Configuration configuration) {}
    public long forwardedEvents() { return forwarded.get(); }
    public long ignoredLifecycleEvents() { return ignored.get(); }
    /** Event admission is closed; this does not prove unregister or cleanup admission completed. */
    public boolean isClosed() { synchronized (state) { return closed; } }
    public long[] logicalSnapshot() { return backend.snapshot(); }
    public boolean awaitClosed(long timeoutMillis) {
        if (timeoutMillis < 0 || timeoutMillis > 60_000) throw new IllegalArgumentException("bounded timeout required");
        Looper mainLooper = Looper.getMainLooper();
        if (timeoutMillis>0 && mainLooper!=null && Looper.myLooper()==mainLooper)
            throw new IllegalStateException("positive close waits require a worker thread");
        return backend.awaitClosed(timeoutMillis);
    }
    /** Stops event admission and attempts unregister and cleanup admission.
     * Same-thread reentry returns to the outer call; another thread racing an
     * unfinished close gets a retryable IllegalStateException. Normal return
     * from the outer call confirms admission, not completion of cleanup. */
    @Override public void close() {
        final boolean unregister, cleanup;
        synchronized (state) {
            closed = true;
            if (closeInProgress) {
                if (closeThread == Thread.currentThread()) return;
                throw new IllegalStateException("close in progress; retry");
            }
            if (unregistered && cleanupAccepted) return;
            closeInProgress = true;
            closeThread = Thread.currentThread();
            unregister = !unregistered; cleanup = !cleanupAccepted;
        }
        // Unregister outside state: framework callback completion/close may
        // reenter. Failed setup/cleanup admission remains explicitly retryable;
        // callbacks stay rejected and successful steps never run twice.
        Throwable primary = null;
        try {
            try {
                if (unregister) {
                    context.unregisterComponentCallbacks(this);
                    synchronized (state) { unregistered = true; }
                }
            } catch (Throwable error) {
                primary = error;
                throw error;
            } finally {
                if (cleanup) {
                    try {
                        backend.beginClose();
                        synchronized (state) { cleanupAccepted = true; }
                    } catch (Throwable error) {
                        if (primary != null) {
                            try { primary.addSuppressed(error); } catch (Throwable ignored) {}
                        } else {
                            throw error;
                        }
                    }
                }
            }
        } finally { synchronized (state) { closeInProgress = false; closeThread = null; } }
    }
}
