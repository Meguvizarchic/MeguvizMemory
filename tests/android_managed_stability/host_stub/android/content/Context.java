// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package android.content;
import java.io.File;
public class Context {
    public File getCacheDir() {
        try { Thread.sleep(Long.getLong("test.stability.preparation.delay", 0)); }
        catch (InterruptedException error) { Thread.currentThread().interrupt(); }
        return new File(System.getProperty("test.stability.cache", "."));
    }
}
