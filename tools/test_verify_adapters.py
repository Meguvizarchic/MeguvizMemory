#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Offline unit tests for tools/verify_adapters.py."""
from __future__ import annotations

import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import verify_adapters  # noqa: E402


def _count_cmake_tests(cmake_path: Path) -> int:
    """Count host-path add_test invocations (expanding simple foreach loops)."""
    text = cmake_path.read_text(encoding="utf-8")
    lines = text.splitlines()
    # For Android/host split projects (compute_ahb, compute_gpu_ahb, gpu_ahb_gles),
    # host tests live in the else() branch of if(ANDROID).
    in_android_if = False
    android_depth = 0
    host_lines = []
    for line in lines:
        stripped = line.strip()
        if not in_android_if and stripped == "if(ANDROID)":
            in_android_if = True
            android_depth = 1
            continue
        if in_android_if:
            if stripped.startswith("if("):
                android_depth += 1
            elif stripped == "else()" and android_depth == 1:
                in_android_if = False
                android_depth = 0
            elif stripped == "endif()":
                android_depth -= 1
                if android_depth == 0:
                    in_android_if = False
            continue
        host_lines.append(line)

    host_text = "\n".join(host_lines)
    total = 0
    idx = 0
    host_split = host_text.splitlines()
    while idx < len(host_split):
        stripped = host_split[idx].strip()
        m_foreach = re.match(r"foreach\(\s*\w+\s+IN\s+ITEMS\s+(.+)\)", stripped)
        if m_foreach:
            items = m_foreach.group(1).split()
            body_tests = 0
            idx += 1
            while idx < len(host_split) and host_split[idx].strip() != "endforeach()":
                if re.match(r"add_test\(", host_split[idx].strip()):
                    body_tests += 1
                idx += 1
            total += len(items) * body_tests
        elif re.match(r"add_test\(", stripped):
            total += 1
        idx += 1
    return total


def _make_fake_pkg(prefix: Path, package: str, libdir: str = "lib") -> None:
    cfg = prefix / libdir / "cmake" / package / f"{package}Config.cmake"
    cfg.parent.mkdir(parents=True, exist_ok=True)
    cfg.write_text("# mock config\n", encoding="utf-8")


class VerifyAdaptersTests(unittest.TestCase):
    def test_expected_counts_match_adapter_cmakelists(self):
        mapping = {
            "compute": ROOT / "adapters/compute/CMakeLists.txt",
            "compute_host": ROOT / "adapters/compute_host/CMakeLists.txt",
            "compute_ahb": ROOT / "adapters/compute_ahb/CMakeLists.txt",
            "compute_gpu_ahb": ROOT / "adapters/compute_gpu_ahb/CMakeLists.txt",
            "gpu_ahb_gles": ROOT / "adapters/gpu_ahb_gles/CMakeLists.txt",
            "media": ROOT / "adapters/media/CMakeLists.txt",
        }
        for name, path in mapping.items():
            parsed = _count_cmake_tests(path)
            self.assertEqual(
                verify_adapters.EXPECTED_TESTS[name],
                parsed,
                f"EXPECTED_TESTS[{name!r}]={verify_adapters.EXPECTED_TESTS[name]} != parsed {parsed}",
            )
        self.assertEqual(sum(verify_adapters.EXPECTED_TESTS.values()), 59)

    def test_only_unknown_or_empty_step_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(verify_adapters.main(["--only", "bogus_step", "--build-root", td]), 2)
            self.assertEqual(verify_adapters.main(["--only", " , ", "--build-root", td]), 2)

    def test_build_core_with_only_without_core_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            rc = verify_adapters.main([
                "--build-core",
                "--only", "compute",
                "--compute-prefix", td,
                "--build-root", td,
            ])
            self.assertEqual(rc, 2)

    def test_only_gpu_ahb_gles_requires_no_prefixes_and_forwards_flags(self):
        with tempfile.TemporaryDirectory() as td:
            root_dir = Path(td)
            receipt_path = root_dir / "receipt.json"
            calls = []

            def fake_run(argv, log_path, env=None, timeout=900):
                calls.append(list(argv))
                log_path.parent.mkdir(parents=True, exist_ok=True)
                log_path.write_text("ok\n", encoding="utf-8")
                return 0, 0.1

            with mock.patch.object(verify_adapters, "init_tools", return_value=("cmake", "ctest", {})), \
                 mock.patch.object(verify_adapters, "run", side_effect=fake_run), \
                 mock.patch.object(verify_adapters, "count_tests", return_value=25):
                rc = verify_adapters.main([
                    "--only", "gpu_ahb_gles",
                    "--build-root", str(root_dir / "b"),
                    "--config", "RelWithDebInfo",
                    "--jobs", "4",
                    "--cmake-arg", "-DCMAKE_COMPILE_WARNING_AS_ERROR=ON",
                    "--cmake-arg=-DMGMEM_EXTRA=1",
                    "--receipt", str(receipt_path),
                ])
            self.assertEqual(rc, 0)
            self.assertEqual(len(calls), 3)
            cfg_cmd, bld_cmd, tst_cmd = calls
            self.assertIn("-DCMAKE_BUILD_TYPE=RelWithDebInfo", cfg_cmd)
            self.assertIn("-DCMAKE_COMPILE_WARNING_AS_ERROR=ON", cfg_cmd)
            self.assertIn("-DMGMEM_EXTRA=1", cfg_cmd)
            self.assertIn("--config", bld_cmd)
            self.assertIn("RelWithDebInfo", bld_cmd)
            self.assertIn("--parallel", bld_cmd)
            self.assertIn("4", bld_cmd)
            self.assertIn("-C", tst_cmd)
            self.assertIn("RelWithDebInfo", tst_cmd)

            receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
            self.assertEqual(receipt["state"], "PASS")
            self.assertEqual([s["step"] for s in receipt["steps"]], ["gpu_ahb_gles"])
            self.assertEqual(receipt["steps"][0]["tests"], 25)

    def test_only_media_requires_and_uses_compute_bridge_prefix(self):
        with tempfile.TemporaryDirectory() as td:
            root_dir = Path(td)
            mem = root_dir / "mem"
            comp = root_dir / "comp"
            media = root_dir / "media"
            cbridge = root_dir / "cbridge"
            _make_fake_pkg(mem, "MeguvizMemory", "lib")
            _make_fake_pkg(comp, "MeguvizCompute", "lib64")
            _make_fake_pkg(media, "MeguvizMedia", "lib/x86_64-linux-gnu")
            _make_fake_pkg(cbridge, "MeguvizMemoryComputeReadBridge", "lib/x86_64-linux-gnu")

            # Missing --compute-bridge-prefix must fail precheck (exit 2)
            rc_missing = verify_adapters.main([
                "--only", "media",
                "--memory-prefix", str(mem),
                "--compute-prefix", str(comp),
                "--media-prefix", str(media),
                "--build-root", str(root_dir / "b1"),
            ])
            self.assertEqual(rc_missing, 2)

            calls = []

            def fake_run(argv, log_path, env=None, timeout=900):
                calls.append(list(argv))
                return 0, 0.1

            with mock.patch.object(verify_adapters, "init_tools", return_value=("cmake", "ctest", {})), \
                 mock.patch.object(verify_adapters, "run", side_effect=fake_run), \
                 mock.patch.object(verify_adapters, "count_tests", return_value=3):
                rc_ok = verify_adapters.main([
                    "--only", "media",
                    "--memory-prefix", str(mem),
                    "--compute-prefix", str(comp),
                    "--media-prefix", str(media),
                    "--compute-bridge-prefix", str(cbridge),
                    "--build-root", str(root_dir / "b2"),
                ])
            self.assertEqual(rc_ok, 0)
            prefix_arg = next(a for a in calls[0] if a.startswith("-DCMAKE_PREFIX_PATH="))
            self.assertIn(str(cbridge.resolve()), prefix_arg)

    def test_precheck_multiarch_and_lib_dirs(self):
        with tempfile.TemporaryDirectory() as td:
            root_dir = Path(td)
            p1 = root_dir / "p1"
            p2 = root_dir / "p2"
            p3 = root_dir / "p3"
            _make_fake_pkg(p1, "PkgA", "lib")
            _make_fake_pkg(p2, "PkgB", "lib64")
            _make_fake_pkg(p3, "PkgC", "lib/aarch64-linux-gnu")
            self.assertTrue(verify_adapters.precheck_package(p1, "PkgA", "test"))
            self.assertTrue(verify_adapters.precheck_package(p2, "PkgB", "test"))
            self.assertTrue(verify_adapters.precheck_package(p3, "PkgC", "test"))
            self.assertFalse(verify_adapters.precheck_package(p1, "MissingPkg", "test"))
            lib_dirs = verify_adapters.collect_lib_dirs([p3])
            self.assertIn(str((p3 / "lib/aarch64-linux-gnu").resolve()), lib_dirs)

    def test_write_receipt_atomic_replaces_cleanly(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "sub" / "receipt.json"
            verify_adapters.write_receipt_atomic(path, {"state": "OLD", "steps": []})
            verify_adapters.write_receipt_atomic(path, {"state": "PASS", "steps": [{"step": "x"}]})
            data = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(data["state"], "PASS")
            siblings = [p.name for p in path.parent.iterdir()]
            self.assertEqual(siblings, ["receipt.json"])

    def test_full_run_records_packed_and_android_skip(self):
        with tempfile.TemporaryDirectory() as td:
            root_dir = Path(td)
            mem = root_dir / "mem"
            comp = root_dir / "comp"
            _make_fake_pkg(mem, "MeguvizMemory")
            _make_fake_pkg(comp, "MeguvizCompute")
            receipt_path = root_dir / "receipt.json"

            expected_seq = iter([7, 6, 14, 4, 25])

            def fake_run(argv, log_path, env=None, timeout=900):
                return 0, 0.1

            with mock.patch.object(verify_adapters, "init_tools", return_value=("cmake", "ctest", {})), \
                 mock.patch.object(verify_adapters, "run", side_effect=fake_run), \
                 mock.patch.object(verify_adapters, "count_tests", side_effect=lambda *a, **kw: next(expected_seq)):
                rc = verify_adapters.main([
                    "--memory-prefix", str(mem),
                    "--compute-prefix", str(comp),
                    "--build-root", str(root_dir / "b"),
                    "--receipt", str(receipt_path),
                ])
            self.assertEqual(rc, 0)
            receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
            by_step = {s["step"]: s for s in receipt["steps"]}
            self.assertEqual(by_step["media"]["status"], "SKIP")
            self.assertEqual(by_step["packed"]["status"], "SKIP")
            self.assertIn("verify_packed_reader.py", by_step["packed"]["detail"])
            self.assertEqual(by_step["android"]["status"], "SKIP")


if __name__ == "__main__":
    unittest.main()
