#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""One-command host verification for every adapters/* CMake project.

Each bridge is an independent CMake project with its own find_package needs,
test options and install rules; this runner encodes that matrix once so a
single invocation answers "do the bridges still build and pass host tests".

It never builds the external Compute/Media SDKs: pass their installed
prefixes. The Memory prefix may be built on demand with --build-core.
Android-only targets are out of scope (host fakes only where a project
provides them) and are reported as SKIP, never as passes.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

VALID_STEPS = (
    "core",
    "compute",
    "compute_host",
    "compute_ahb",
    "compute_gpu_ahb",
    "gpu_ahb_gles",
    "media",
)

EXPECTED_TESTS = {
    "compute": 7,
    "compute_host": 6,
    "compute_ahb": 14,
    "compute_gpu_ahb": 4,
    "gpu_ahb_gles": 25,
    "media": 3,
}

STEPS_REQUIRING_MEMORY = frozenset({"compute", "compute_host", "compute_ahb", "compute_gpu_ahb", "media"})
STEPS_REQUIRING_COMPUTE = frozenset({"compute", "compute_host", "compute_ahb", "compute_gpu_ahb", "media"})


def find_cmake_tools():
    cmake = shutil.which("cmake")
    ctest = shutil.which("ctest")
    if cmake and ctest:
        return cmake, ctest, None
    # Windows fallback: the Visual Studio bundled CMake used by host-build.cmd.
    vs_root = os.environ.get("MGMEM_VS_ROOT", r"C:\Program Files\Microsoft Visual Studio\18\Community")
    bin_dir = Path(vs_root) / "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
    vcvars = Path(vs_root) / "VC/Auxiliary/Build/vcvars64.bat"
    if (bin_dir / "cmake.exe").exists() and vcvars.exists():
        return str(bin_dir / "cmake.exe"), str(bin_dir / "ctest.exe"), str(vcvars)
    raise SystemExit("cmake/ctest not found on PATH and no Visual Studio bundled CMake located")


def init_tools():
    cmake, ctest, vcvars = find_cmake_tools()
    base_env = dict(os.environ)
    if vcvars and sys.platform == "win32":
        if any(ch in vcvars for ch in '&|<>^%"\r\n'):
            raise SystemExit("unsafe characters in vcvars64.bat path")
        # Import the vcvars environment once; running CMake through `cmd /c`
        # string concatenation would split ;-separated prefix lists.
        out = subprocess.run(["cmd", "/c", 'call "%s" >nul 2>&1 && set' % vcvars],
                             capture_output=True, text=True, encoding="utf-8",
                             errors="replace", timeout=60, check=False)
        if out.returncode != 0:
            raise SystemExit("vcvars64.bat failed with exit code %d" % out.returncode)
        for line in out.stdout.splitlines():
            if "=" in line:
                key, value = line.split("=", 1)
                # Windows environment keys are case-insensitive; keep exactly one
                # spelling or the child process may see a PATH without our dirs.
                for existing in list(base_env):
                    if existing.lower() == key.lower():
                        del base_env[existing]
                base_env[key] = value
    return cmake, ctest, base_env


def run(argv, log_path, env=None, timeout=900):
    """Run one command, tee output to a log, return (exit_code, seconds)."""
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    with open(log_path, "w", encoding="utf-8", errors="replace", newline="\n") as log:
        log.write("+ %s\n" % " ".join(argv))
        log.flush()
        try:
            proc = subprocess.run(argv, stdout=log, stderr=subprocess.STDOUT,
                                  env=env, timeout=timeout, check=False)
            return proc.returncode, time.monotonic() - started
        except subprocess.TimeoutExpired:
            log.write("\n[TIMEOUT after %ds]\n" % timeout)
            return 124, time.monotonic() - started


def tail(path, lines=30):
    try:
        text = Path(path).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return ""
    return "\n".join(text[-lines:])


def count_tests(ctest, build_dir, env, config="Release"):
    try:
        proc = subprocess.run([ctest, "--test-dir", str(build_dir), "-C", config, "-N"],
                              capture_output=True, text=True, encoding="utf-8",
                              errors="replace", env=env, timeout=60, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return -1
    if proc.returncode != 0:
        return -1
    for line in proc.stdout.splitlines():
        if "Total Tests:" in line:
            return int(line.rsplit(":", 1)[1].strip())
    return -1


def _prepend_env_paths(env, key, dirs, case_insensitive=False):
    dirs = [d for d in dirs if d]
    if not dirs:
        return
    if case_insensitive:
        old = next((v for k, v in env.items() if k.lower() == key.lower()), "")
        for existing in list(env):
            if existing.lower() == key.lower():
                del env[existing]
    else:
        old = env.get(key, "")
    prefix = os.pathsep.join(dirs)
    env[key] = prefix + (os.pathsep + old if old else "")


def package_config_candidates(prefix, package):
    base = Path(prefix)
    filename = package + "Config.cmake"
    candidates = [
        base / "lib" / "cmake" / package / filename,
        base / "lib64" / "cmake" / package / filename,
    ]
    lib_dir = base / "lib"
    if lib_dir.is_dir():
        for multiarch in sorted(lib_dir.glob("*-linux-gnu*")):
            if multiarch.is_dir():
                candidates.append(multiarch / "cmake" / package / filename)
    return candidates


def precheck_package(prefix, package, origin):
    candidates = package_config_candidates(prefix, package)
    if not any(cfg.exists() for cfg in candidates):
        print("MISSING %s config at %s (expected from: %s)" % (package, candidates[0], origin))
        return False
    return True


def collect_lib_dirs(prefixes):
    dirs = []
    seen = set()
    for p in prefixes:
        base = Path(p).resolve()
        sub_candidates = [base / "lib", base / "lib64"]
        lib_dir = base / "lib"
        if lib_dir.is_dir():
            for multiarch in sorted(lib_dir.glob("*-linux-gnu*")):
                if multiarch.is_dir():
                    sub_candidates.append(multiarch)
        for sub in sub_candidates:
            sub_str = str(sub)
            if sub_str not in seen:
                seen.add(sub_str)
                dirs.append(sub_str)
    return dirs


def parse_only(raw):
    if raw is None:
        return None
    items = [item.strip() for item in raw.split(",") if item.strip()]
    if not items:
        return set()
    return set(items)


def write_receipt_atomic(receipt_path, summary):
    receipt_path = Path(receipt_path)
    receipt_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_name = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                         dir=receipt_path.parent, prefix=".tmp-", suffix=".json",
                                         delete=False) as handle:
            tmp_name = handle.name
            handle.write(json.dumps(summary, indent=1) + "\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_name, receipt_path)
        tmp_name = None
    finally:
        if tmp_name is not None:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass


def build_parser():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--memory-prefix", help="installed MeguvizMemory prefix")
    ap.add_argument("--build-core", action="store_true", help="build+install core first")
    ap.add_argument("--compute-prefix", help="installed MeguvizCompute prefix")
    ap.add_argument("--compute-bridge-prefix",
                    help="installed MeguvizMemoryComputeReadBridge prefix (needed for --only media)")
    ap.add_argument("--media-prefix", help="installed MeguvizMedia prefix (media SKIPs without it)")
    ap.add_argument("--build-root", default="build/verify-adapters")
    ap.add_argument("--msvc-runtime", help="forwarded unchanged to every configure, e.g. MultiThreaded")
    ap.add_argument("--cmake-arg", action="append", default=[],
                    help="extra CMake argument forwarded to every configure (repeatable)")
    ap.add_argument("--config", "--build-type", dest="config", default="Release",
                    help="CMake build type / multi-config configuration (default: Release)")
    ap.add_argument("--jobs", "--parallel", dest="jobs", type=int, default=2,
                    help="parallel build jobs passed to cmake --build (default: 2)")
    ap.add_argument("--only", help="comma-separated step names to run (%s)" % ",".join(VALID_STEPS))
    ap.add_argument("--keep-going", action="store_true")
    ap.add_argument("--strict", action="store_true", help="capability downgrade counts as failure")
    ap.add_argument("--receipt", help="write a JSON receipt to this path")
    return ap


def normalize_argv(argv):
    raw = list(sys.argv[1:] if argv is None else argv)
    normalized = []
    idx = 0
    while idx < len(raw):
        token = raw[idx]
        if token == "--cmake-arg" and idx + 1 < len(raw):
            normalized.append("--cmake-arg=" + raw[idx + 1])
            idx += 2
            continue
        normalized.append(token)
        idx += 1
    return normalized


def main(argv=None):
    ap = build_parser()
    args = ap.parse_args(normalize_argv(argv))

    if args.jobs < 1:
        print("verify_adapters: --jobs must be >= 1", file=sys.stderr)
        return 2

    only = parse_only(args.only)
    if only is not None:
        if not only:
            print("verify_adapters: --only requires at least one step name", file=sys.stderr)
            return 2
        unknown = sorted(only - set(VALID_STEPS))
        if unknown:
            print("verify_adapters: unknown --only step(s): %s (valid: %s)" % (
                ", ".join(unknown), ", ".join(VALID_STEPS)), file=sys.stderr)
            return 2
        if args.build_core and "core" not in only:
            print("verify_adapters: --build-core cannot be combined with --only without 'core'; "
                  "pass --memory-prefix instead", file=sys.stderr)
            return 2

    build_root = Path(args.build_root)
    if not build_root.is_absolute():
        build_root = (ROOT / build_root).resolve()
    else:
        build_root = build_root.resolve()
    install_root = build_root / "install"
    logs = build_root / "logs"

    active_steps = set(VALID_STEPS) if only is None else set(only)
    if not args.build_core:
        active_steps.discard("core")
    if not args.media_prefix:
        active_steps.discard("media")

    needs_memory = bool(active_steps & STEPS_REQUIRING_MEMORY)
    needs_compute = bool(active_steps & STEPS_REQUIRING_COMPUTE)
    runs_core = args.build_core and (only is None or "core" in only)
    runs_compute = only is None or "compute" in only
    runs_media = bool(args.media_prefix) and (only is None or "media" in only)

    memory_prefix = args.memory_prefix
    if runs_core:
        memory_prefix = str(install_root / "memory")
    if needs_memory and not memory_prefix:
        print("verify_adapters: pass --memory-prefix or --build-core", file=sys.stderr)
        return 2
    if needs_compute and not args.compute_prefix:
        print("verify_adapters: pass --compute-prefix for selected steps", file=sys.stderr)
        return 2

    compute_bridge_prefix = args.compute_bridge_prefix or str(install_root / "compute-bridge")

    if needs_compute and not precheck_package(args.compute_prefix, "MeguvizCompute", "external Compute SDK install"):
        return 2
    if runs_media and not precheck_package(args.media_prefix, "MeguvizMedia", "external Media SDK install"):
        return 2
    if needs_memory and not runs_core and not precheck_package(memory_prefix, "MeguvizMemory", "--memory-prefix"):
        return 2
    if runs_media and not runs_compute and not precheck_package(
            compute_bridge_prefix, "MeguvizMemoryComputeReadBridge", "--compute-bridge-prefix"):
        return 2

    cmake, ctest, base_env = init_tools()

    results = []

    def record(name, status, detail="", tests=None, seconds=0.0):
        results.append({"step": name, "status": status, "detail": detail,
                        "tests": tests, "seconds": round(seconds, 1)})
        print("[%-4s] %-16s %s" % (status, name, detail))

    env = dict(base_env)
    # Absolute only: test processes run with the build dir as cwd, so a
    # relative PATH/LD_LIBRARY_PATH entry would silently miss the shared libraries.
    runtime_prefixes = []
    for candidate in (memory_prefix, args.compute_prefix,
                      compute_bridge_prefix if (runs_compute or runs_media) else None,
                      args.media_prefix):
        if candidate:
            runtime_prefixes.append(candidate)
    if runtime_prefixes:
        bin_dirs = [str(Path(p).resolve() / "bin") for p in runtime_prefixes]
        _prepend_env_paths(env, "PATH", bin_dirs, case_insensitive=(sys.platform == "win32"))
        if sys.platform.startswith("linux"):
            _prepend_env_paths(env, "LD_LIBRARY_PATH", collect_lib_dirs(runtime_prefixes), case_insensitive=False)

    common = ["-DCMAKE_BUILD_TYPE=" + args.config]
    if args.msvc_runtime:
        common.append("-DCMAKE_MSVC_RUNTIME_LIBRARY=" + args.msvc_runtime)
    common.extend(args.cmake_arg)
    print("CRT: %s" % (args.msvc_runtime or "unset (toolchain default)"))

    def step(name, source, prefixes, extra, install_to, expect_tests, expect_alt=None):
        if only is not None and name not in only:
            return True
        build_dir = build_root / name
        argv_cfg = [cmake, "-S", str(ROOT / source), "-B", str(build_dir)] + common
        if prefixes:
            argv_cfg.append("-DCMAKE_PREFIX_PATH=" + ";".join(prefixes))
        if install_to:
            argv_cfg.append("-DCMAKE_INSTALL_PREFIX=" + str(install_root / install_to))
        argv_cfg += extra
        total = 0.0
        code, secs = run(argv_cfg, logs / (name + "-configure.log"), env)
        total += secs
        if code != 0:
            record(name, "FAIL", "configure failed\n" + tail(logs / (name + "-configure.log")), seconds=total)
            return False
        code, secs = run([cmake, "--build", str(build_dir), "--config", args.config, "--parallel", str(args.jobs)],
                         logs / (name + "-build.log"), env)
        total += secs
        if code != 0:
            record(name, "FAIL", "build failed\n" + tail(logs / (name + "-build.log")), seconds=total)
            return False
        found = count_tests(ctest, build_dir, env, config=args.config)
        downgraded = expect_alt is not None and found == expect_alt and found != expect_tests
        if expect_tests is not None and found != expect_tests and not downgraded:
            record(name, "FAIL", "test count %d, expected %d" % (found, expect_tests), tests=found, seconds=total)
            return False
        code, secs = run([ctest, "--test-dir", str(build_dir), "-C", args.config, "--output-on-failure"],
                         logs / (name + "-test.log"), env)
        total += secs
        if code != 0:
            record(name, "FAIL", "ctest failed\n" + tail(logs / (name + "-test.log")), tests=found, seconds=total)
            return False
        if install_to:
            code, secs = run([cmake, "--install", str(build_dir), "--config", args.config],
                             logs / (name + "-install.log"), env)
            total += secs
            if code != 0:
                record(name, "FAIL", "install failed\n" + tail(logs / (name + "-install.log")), tests=found, seconds=total)
                return False
        if downgraded:
            status = "FAIL" if args.strict else "WARN"
            record(name, status, "ARENA_DOWNGRADED: %d tests (probe missed; arena path untested)" % found,
                   tests=found, seconds=total)
            return not args.strict
        record(name, "PASS", "%d tests" % found, tests=found, seconds=total)
        return True

    ok = True
    if runs_core:
        ok = step("core", ".", [], [], "memory", None)
        if not ok and not args.keep_going:
            return finish(args, results, ok)
    mem = str(Path(memory_prefix).resolve()) if memory_prefix else None
    comp = str(Path(args.compute_prefix).resolve()) if args.compute_prefix else None
    steps = [
        ("compute", "adapters/compute", [mem, comp] if mem and comp else [],
         ["-DMGMEM_COMPUTE_BRIDGE_BUILD_TESTS=ON", "-DMGMEM_COMPUTE_BRIDGE_BUILD_ARENA=ON"],
         "compute-bridge", EXPECTED_TESTS["compute"], 4),
        ("compute_host", "adapters/compute_host", [mem, comp] if mem and comp else [],
         ["-DMGMEM_COMPUTE_HOST_BRIDGE_BUILD_TESTS=ON"], "compute-host-bridge", EXPECTED_TESTS["compute_host"], None),
        ("compute_ahb", "adapters/compute_ahb", [mem, comp] if mem and comp else [], [], None,
         EXPECTED_TESTS["compute_ahb"], None),
        ("compute_gpu_ahb", "adapters/compute_gpu_ahb", [mem, comp] if mem and comp else [], [], None,
         EXPECTED_TESTS["compute_gpu_ahb"], None),
        ("gpu_ahb_gles", "adapters/gpu_ahb_gles", [], [], None, EXPECTED_TESTS["gpu_ahb_gles"], None),
    ]
    for entry in steps:
        if not step(*entry):
            ok = False
            if not args.keep_going:
                return finish(args, results, ok)
    if only is None or "media" in only:
        if args.media_prefix:
            media = str(Path(args.media_prefix).resolve())
            cbridge = str(Path(compute_bridge_prefix).resolve())
            if not step("media", "adapters/media",
                        [mem, comp, media, cbridge],
                        ["-DMGMEM_MEDIA_BRIDGE_BUILD_TESTS=ON"], "media-bridge",
                        EXPECTED_TESTS["media"], None):
                ok = False
        else:
            record("media", "SKIP", "no --media-prefix given")
    if only is None:
        record("packed", "SKIP", "Java-only: see tools/verify_packed_reader.py")
        record("android", "SKIP", "host run: adapters/android requires the NDK toolchain")
    return finish(args, results, ok)


def finish(args, results, ok):
    failed = [r for r in results if r["status"] == "FAIL"]
    summary = {"state": "PASS" if ok and not failed else "FAIL", "steps": results}
    print(json.dumps({"state": summary["state"],
                      "passed": sum(r["status"] == "PASS" for r in results),
                      "warned": sum(r["status"] == "WARN" for r in results),
                      "skipped": sum(r["status"] == "SKIP" for r in results),
                      "failed": len(failed)}))
    if args.receipt:
        try:
            write_receipt_atomic(args.receipt, summary)
        except OSError as error:
            print("verify_adapters: failed to write receipt %s: %s" % (args.receipt, error), file=sys.stderr)
            return 1
    return 0 if summary["state"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
