#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Build the dependency-free packed adapter and compare the real Kotlin oracle.

No external checkout is modified or built. Hash-pinned public oracle sources are
copied to build/ and compiled with an existing local Kotlin compiler. Receipts
contain relative paths/hashes and test summaries, never local command paths.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile
import re

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = "Bilibili_Innocent_Lab/app/src/main/java/com/Bilibili_Innocent_Lab/xposedmodule/hook/feature/danmakuwire"
ORACLE_FILES = {
    "DanmakuWire.kt": "ce221d29a11b1d8b435df751bcd00ba9b173a3b66f949edebcf87ae79c377ae8",
    "DanmakuWireFields.kt": "00b263ea3e347add784c3eaa8e14e76dc8aa7da5a7c12af53a44da62fe8745a8",
}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def command(argv, cwd):
    result = subprocess.run([str(a) for a in argv], cwd=cwd, capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=120, check=False)
    if result.returncode:
        # Errors are local diagnostics, never copied verbatim into public JSON.
        sys.stderr.write(result.stdout + result.stderr)
        raise RuntimeError("compiler_or_test_failed:" + Path(str(argv[0])).name)
    return result.stdout, result.stderr


def last_json(text):
    return json.loads(next(line for line in reversed(text.splitlines()) if line.startswith("{")))


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def external_head(path):
    try:
        result = subprocess.run(["git", "-c", "safe.directory=" + path.resolve().as_posix(),
                                 "-C", str(path), "rev-parse", "HEAD"], capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=10, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout.strip() if result.returncode == 0 else None


def write_text_atomic(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp_name = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                         dir=path.parent, prefix=".tmp-", suffix=".json",
                                         delete=False) as handle:
            tmp_name = handle.name
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_name, path)
        tmp_name = None
    finally:
        if tmp_name is not None:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bil-source", type=Path, default=ROOT.parent / "Bilibili_Innocent_Lab")
    parser.add_argument("--jdk", type=Path)
    parser.add_argument("--kotlin-lib", type=Path)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build/packed-reader")
    parser.add_argument("--receipt", type=Path, default=ROOT / "build/packed-reader/receipt.json")
    parser.add_argument("--java-only", action="store_true", help="Public CI can validate standalone Java contracts without the external oracle")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    if not build.is_relative_to(ROOT):
        parser.error("build output must stay inside this workspace")
    build.mkdir(parents=True, exist_ok=True)
    classes = build / "classes"
    classes.mkdir(exist_ok=True)
    suffix = ".exe" if os.name == "nt" else ""
    javac = args.jdk / ("bin/javac" + suffix) if args.jdk else Path(shutil.which("javac") or "")
    java = args.jdk / ("bin/java" + suffix) if args.jdk else Path(shutil.which("java") or "")
    javap = args.jdk / ("bin/javap" + suffix) if args.jdk else Path(shutil.which("javap") or "")
    if not javac.is_file() or not java.is_file() or not javap.is_file():
        parser.error("provide an existing JDK")
    production = ROOT / "adapters/packed/src/main/java/io/github/jichuo1/meguviz/memory/packed/PackedDanmakuReader.java"
    java_tests = ROOT / "tests/packed/PackedReaderTests.java"
    command([javac, "--release", "11", "-encoding", "UTF-8", "-Xlint:all", "-Werror", "-d", classes,
             production, java_tests], ROOT)
    output, _ = command([java, "-ea", "-cp", classes, "PackedReaderTests"], ROOT)
    java_summary = last_json(output)
    require(java_summary.get("status") == "PASS", "java_contracts_not_pass")
    bytecode, _ = command([javap, "-classpath", classes, "-c", "-p",
                            "io.github.jichuo1.meguviz.memory.packed.PackedDanmakuReader"], ROOT)
    require(not re.search(r"ElemSignal|ArrayList|Integer\.valueOf|java/lang/Integer", bytecode),
            "forbidden_bytecode_allocation_reference")
    new_classes = sorted(set(re.findall(r"\bnew\s+#[0-9]+\s+// class ([^\s]+)", bytecode)))
    oracle_summary, oracle_inputs = None, []
    head_before = external_head(args.bil_source) if not args.java_only else None
    if not args.java_only:
        if not args.kotlin_lib or not args.kotlin_lib.is_dir():
            parser.error("provide an existing Kotlin compiler library directory; no download is performed")
        oracle_dir = build / "locked-oracle"
        oracle_dir.mkdir(exist_ok=True)
        sources = []
        for name, expected in ORACLE_FILES.items():
            path = args.bil_source / PACKAGE / name
            require(path.is_file() and sha(path) == expected, "real oracle source drift:" + name)
            destination = oracle_dir / name
            destination.write_bytes(path.read_bytes())
            sources.append(destination)
            oracle_inputs.append({"repository": "Bilibili_Innocent_Lab", "path": PACKAGE + "/" + name,
                                  "bytes": path.stat().st_size, "sha256": expected})
        stdlibs = sorted(args.kotlin_lib.glob("kotlin-stdlib-*.jar"))
        require(len(stdlibs) == 1, "unique existing kotlin stdlib required")
        compile_cp = str(classes) + os.pathsep + str(stdlibs[0])
        command([java, "-cp", str(args.kotlin_lib / "*"), "org.jetbrains.kotlin.cli.jvm.K2JVMCompiler",
                 "-no-stdlib", "-no-reflect", "-jvm-target", "11", "-classpath", compile_cp,
                 "-d", classes, *sources, ROOT / "tests/packed/PackedOracleTests.kt"], ROOT)
        output, _ = command([java, "-ea", "-cp", compile_cp,
                             "com.Bilibili_Innocent_Lab.xposedmodule.hook.feature.danmakuwire.PackedOracleTestsKt"], ROOT)
        oracle_summary = last_json(output)
        require(oracle_summary.get("status") == "PASS", "kotlin_oracle_not_pass")
        for name, expected in ORACLE_FILES.items():
            require(sha(args.bil_source / PACKAGE / name) == expected, "external oracle changed during validation")
    head_after = external_head(args.bil_source) if not args.java_only else None
    jar = build / "meguviz-memory-packed-reader-1.2.2.jar"
    package_classes = classes / "io/github/jichuo1/meguviz/memory/packed"
    expected_classes = {"PackedDanmakuReader.class", "PackedDanmakuReader$BudgetExceededException.class",
                        "PackedDanmakuReader$Decision.class", "PackedDanmakuReader$ScanProvider.class"}
    require({p.name for p in package_classes.glob("*.class")} == expected_classes,
            "unexpected stale production class; choose a fresh build directory")
    with zipfile.ZipFile(jar, "w", zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(package_classes.glob("*.class")):
            entry = zipfile.ZipInfo(path.relative_to(classes).as_posix(), (1980, 1, 1, 0, 0, 0))
            entry.compress_type = zipfile.ZIP_DEFLATED
            entry.external_attr = 0o644 << 16
            archive.writestr(entry, path.read_bytes())
    with zipfile.ZipFile(jar) as archive:
        require(archive.testzip() is None, "jar_crc_verification_failed")
        require(all(name.startswith("io/github/jichuo1/meguviz/memory/packed/") for name in archive.namelist()),
                "unexpected_jar_member_path")
    receipt = {
        "schema_version": 1, "scope": "STANDALONE_JVM_PACKED_READER_FUNCTIONAL_ONLY",
        "status": "PASS", "production_dependencies_added": [], "BIL_modified": False,
        "java_contracts": java_summary, "real_kotlin_oracle": oracle_summary,
        "oracle_inputs": oracle_inputs,
        "oracle_scope": "REAL_HASH_LOCKED_SOURCE_COMPILED_IN_ISOLATION" if oracle_summary else "NOT_RUN_JAVA_ONLY_CI",
        "oracle_baseline_commit": "00572940c354fbec7b6f311d4ecd6f02e66ea7c5" if oracle_summary else None,
        "external_checkout_heads": {"before": head_before, "after": head_after},
        "bytecode_structure": {"reader_sha256": hashlib.sha256(bytecode.encode()).hexdigest(),
                               "new_reference_classes": new_classes,
                               "ElemSignal_ArrayList_Integer_boxing_references": False,
                               "scope": "Static bytecode structure; not an allocation profile"},
        "sources": [{"path": p.relative_to(ROOT).as_posix(), "sha256": sha(p)}
                    for p in (production, java_tests, ROOT / "tests/packed/PackedOracleTests.kt", Path(__file__).resolve())],
        "jar": {"path": jar.relative_to(ROOT).as_posix(), "bytes": jar.stat().st_size, "sha256": sha(jar),
                "contents": "Production Java class/nested classes only; oracle/tests/Kotlin runtime excluded"},
        "attribution": "ORDINARY_CONSUMER_OBJECT_MATERIALIZATION_AVOIDANCE_NOT_MEMORY_GAIN",
        "limits": ["No native/JNI producer or host parseFrom execution; selected-provider refusal tested by contract fixtures.",
                   "Constructor count is a structural N+N_prime model, not a heap allocation profile or elapsed/RSS/energy claim.",
                   "Copied snapshots and borrowed immutable arrays have separate ownership; neither is a native Memory lease.",
                   "Semantic judging and text normalization remain supplied by the caller; no BIL integration performed."]}
    write_text_atomic(args.receipt, json.dumps(receipt, ensure_ascii=False, indent=2) + "\n")
    print(json.dumps({"status": "PASS", "java_cases": java_summary["cases"],
                      "oracle_policy_comparisons": oracle_summary["policy_comparisons"] if oracle_summary else None,
                      "jar_sha256": sha(jar), "BIL_modified": False}))


if __name__ == "__main__":
    main()
