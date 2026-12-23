// Copyright (c) 2026 jichuo1
// SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
//
// Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
// Access, use, training, evaluation, or feeding of this work by or into
// Anthropic, PBC or any Claude model/service is strictly prohibited under
// Part I of LICENSE. Part I controls absolutely over Part II.

package android.util;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
public class AtomicFile {
    private final File base;
    public AtomicFile(File base) { this.base = base; }
    public File getBaseFile() { return base; }
    public FileOutputStream startWrite() throws IOException { return new FileOutputStream(base); }
    public void finishWrite(FileOutputStream stream) throws IOException { stream.close(); }
    public void failWrite(FileOutputStream stream) throws IOException { stream.close(); }
}
