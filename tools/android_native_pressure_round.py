#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Freeze or run one isolated Android NativePressure backend functional probe.

The freeze command never invokes ADB. The run command uses an explicitly
selected device and only the diagnostic package named below. Raw command output
and pulled APKs remain in a fresh ignored build/ directory. Observations are
not a shared-device lock, and freezer samples are not continuous observation.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import threading
import time
import zipfile

import _android_round_common as common
import build_android_native_pressure_probe as native_builder

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/native-pressure-device-receipts'
PACKAGE = 'io.github.jichuo1.meguviz.memory.nativepressureprobe'
INSTRUMENT = 'io.github.jichuo1.meguviz.memory.android.NativePressureCloseInstrumentation'
COMPONENT = PACKAGE + '/' + INSTRUMENT
REPORT_SUITE = 'android-native-pressure-close-v1'
MIN_CHECKS = 53
MAX_CHECKS = 1000000
MAX_INSTRUMENT_OUTPUT = 1024 * 1024
MAX_ADB_STDOUT = 16 * 1024 * 1024
MAX_ADB_STDERR = 256 * 1024
BUSY = common.busy_pattern(PACKAGE)
SHA = common.SHA
SERIAL = common.SERIAL
ANDROID_PATH = common.ANDROID_PATH
UUID = common.UUID

Blocked = common.Blocked
require = common.require
sha = common.sha
digest = common.digest
utc = common.utc
workspace_file = common.workspace_file
identity = common.identity
atomic_receipt = common.atomic_receipt
unique_json = common.unique_json
parse_package_paths = common.parse_package_paths
safe_reason = common.safe_reason


def bounded_instrument_output(path):
    with Path(path).open('rb') as stream:
        data = stream.read(MAX_INSTRUMENT_OUTPUT + 1)
    require(len(data) <= MAX_INSTRUMENT_OUTPUT, 'instrument_output_exceeds_limit')
    return data


def bounded_transport(command, timeout, stdout_limit=MAX_ADB_STDOUT, stderr_limit=MAX_ADB_STDERR):
    """Drain both local transport pipes concurrently and never buffer without a cap."""
    require(timeout > 0 and stdout_limit >= 0 and stderr_limit >= 0, 'transport_limits_invalid')
    failed = threading.Event()
    errors = []
    buffers = [bytearray(), bytearray()]
    done = [threading.Event(), threading.Event()]
    threads = []
    child = subprocess.Popen([str(x) for x in command], stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    streams = [child.stdout, child.stderr]
    limits = [stdout_limit, stderr_limit]

    def reader(index):
        try:
            while True:
                part = os.read(streams[index].fileno(), 65536)
                if not part:
                    return
                remaining = limits[index] - len(buffers[index])
                if len(part) > remaining:
                    buffers[index].extend(part[:remaining])
                    errors.append('output_limit')
                    failed.set()
                    return
                buffers[index].extend(part)
        except (OSError, ValueError):
            errors.append('pipe_error')
            failed.set()
        finally:
            done[index].set()

    try:
        for index in range(2):
            thread = threading.Thread(target=reader, args=(index,), daemon=True)
            thread.start()
            threads.append(thread)
        deadline = time.monotonic() + timeout
        while True:
            if failed.is_set():
                raise Blocked(errors[0] if errors else 'pipe_error')
            if child.poll() is not None and all(event.is_set() for event in done):
                break
            if time.monotonic() >= deadline:
                raise Blocked('timeout')
            failed.wait(min(.05, max(0, deadline - time.monotonic())))
        if failed.is_set():
            raise Blocked(errors[0] if errors else 'pipe_error')
        return child.returncode, bytes(buffers[0]), bytes(buffers[1])
    except BaseException:
        # Only the locally launched transport is targeted; a remote operation
        # or descendant holding a pipe remains an explicitly unknown outcome.
        if child.poll() is None:
            try:
                child.terminate()
                child.wait(timeout=2)
            except subprocess.TimeoutExpired:
                try:
                    child.kill()
                    child.wait(timeout=2)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            except OSError:
                pass
        raise
    finally:
        for thread in threads:
            thread.join(timeout=.25)
        for index, stream in enumerate(streams):
            if stream is not None and (index >= len(threads) or not threads[index].is_alive()):
                stream.close()


def parse_report(stdout, transport_code):
    require(transport_code == 0, 'instrument_transport_not_successful')
    text = stdout.decode('utf-8', 'strict') if isinstance(stdout, bytes) else stdout
    text = text.replace('\r\n', '\n')
    require(text.endswith('\n') and len([x for x in text.splitlines() if x.strip()]) == 2,
            'instrument_output_truncated_or_unexpected')
    results = list(re.finditer(r'(?m)^INSTRUMENTATION_RESULT: report_json=([^\n]*)$', text))
    codes = list(re.finditer(r'(?m)^INSTRUMENTATION_CODE: ([^\n]*)$', text))
    require(len(results) == len(codes) == 1 and results[0].end() < codes[0].start(), 'instrument_result_count_or_order')
    try:
        report = unique_json(results[0].group(1))
    except (ValueError, TypeError) as error:
        raise Blocked('instrument_report_invalid_json') from error
    require(isinstance(report, dict) and report.get('suite') == REPORT_SUITE and type(report.get('checks')) is int,
            'instrument_report_identity')
    if report.get('status') in ('FAIL', 'INCOMPLETE'):
        require(codes[0].group(1) == '1' and set(report) == {'suite', 'status', 'checks', 'stage'} and
                0 <= report['checks'] <= MAX_CHECKS and report['stage'] in {
                    'start', 'create', 'synthetic_pressure', 'concurrent_close', 'final_close'},
                'instrument_failure_report_invalid')
        return report
    require(codes[0].group(1) == '0' and set(report) == {
        'suite', 'status', 'checks', 'case_count', 'final_backing_bytes', 'callback_origin',
        'race_window_guaranteed', 'performance_qualified'} and report.get('status') == 'PASS' and
        report['checks'] == MIN_CHECKS and type(report['case_count']) is int and report['case_count'] == 4 and
        type(report['final_backing_bytes']) is int and report['final_backing_bytes'] == 0 and
        report['callback_origin'] == 'synthetic' and report['race_window_guaranteed'] is False and
        report['performance_qualified'] is False, 'instrument_report_scope_or_checks')
    return report


def parse_gate(ps, activity):
    return common.parse_gate(ps, activity, BUSY)


def verify_local(apk, aar, sdk_core, build_receipt, abi, expected_certificate, aapt, java, signer):
    built = unique_json(build_receipt.read_text(encoding='utf-8-sig'))
    require(built.get('state') == 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION' and
            built.get('device_executed') is False and built.get('package_name') == PACKAGE and
            built.get('instrumentation') == INSTRUMENT and built.get('abi') == abi,
            'build_receipt_scope_mismatch')
    inputs = built.get('inputs', {})
    r8 = built.get('r8_evidence', {})
    require(built.get('apk_sha256') == digest(apk) and built.get('apk_bytes') == apk.stat().st_size and
            built.get('certificate_sha256') == expected_certificate and inputs.get('aar_sha256') == digest(aar),
            'build_receipt_identity_mismatch')
    require(r8.get('instrumentation_retained') is True and r8.get('managed_native_signatures_retained') is True and
            r8.get('shrink_witness_removed') is True and r8.get('callback_retained') is True and
            r8.get('native_method_count') == native_builder.EXPECTED_JNI_COUNT and r8.get('device_execution') == 'NOT_RUN',
            'r8_build_evidence_missing')
    common.verify_apk_zip_and_members(
        apk, aar, sdk_core, abi, ('libmgmem.so', 'libmgmem_pressure_jni.so'),
        inputs.get('shared_core_sha256'), inputs.get('shared_jni_sha256'),
        inputs.get('classes_jar_sha256'), r8.get('dex_sha256'),
    )
    _, tree = common.verify_apk_signature_and_badging(
        apk, PACKAGE, abi, expected_certificate, aapt, java, signer,
        require_sdk_versions=("minSdkVersion:'27'", "targetSdkVersion:'33'"),
    )
    native_builder.verify_manifest_tree(tree)
    verify_build_logs(built, build_receipt.parent)
    return built


def verify_build_logs(built, work):
    """Check the private build logs bound by the receipt, not only its booleans."""
    operations = built.get('operations')
    require(isinstance(operations, list) and operations, 'build_log_missing')
    steps = {}
    for row in operations:
        require(isinstance(row, dict), 'build_log_invalid')
        label = row.get('step')
        require(isinstance(label, str) and re.fullmatch(r'[A-Za-z0-9_-]{1,160}', label) and
                label.casefold() not in steps and row.get('state') == 'EXITED' and
                type(row.get('exit_code')) is int and row['exit_code'] == 0, 'build_log_invalid')
        for kind in ('stdout', 'stderr'):
            path = work / 'logs' / (label + '.' + kind)
            require(path.is_file() and not path.is_symlink() and path.stat().st_size <= 64 * 1024 * 1024 and
                    digest(path) == row.get(kind + '_sha256'), 'build_log_drift')
        steps[label.casefold()] = work / 'logs' / (label + '.stdout')
    expected = {}
    for klass in native_builder.NATIVE_CLASSES:
        label = 'javap-' + klass.lower()
        require(label in steps, 'build_javap_missing')
        owner = native_builder.JAVA_PACKAGE + klass
        expected[owner] = native_builder.native_descriptors(steps[label].read_text(encoding='utf-8'))
    require(sum(map(len, expected.values())) == native_builder.EXPECTED_JNI_COUNT and 'dexdump' in steps, 'build_jni_count_mismatch')
    dumped = steps['dexdump'].read_text(encoding='utf-8')
    native_builder.validate_dex(dumped, expected)
    require(dumped.count("Class descriptor  : 'L" + INSTRUMENT.replace('.', '/') + ";'") == 1,
            'build_instrumentation_class_missing')
    mapping = work / 'r8-mapping.txt'
    usage = work / 'r8-usage.txt'
    r8 = built['r8_evidence']
    require(mapping.is_file() and not mapping.is_symlink() and mapping.stat().st_size <= 64 * 1024 * 1024 and
            usage.is_file() and not usage.is_symlink() and usage.stat().st_size <= 64 * 1024 * 1024 and
            digest(mapping) == r8.get('mapping_sha256') and digest(usage) == r8.get('usage_sha256'),
            'build_r8_log_drift')
    native_builder.verify_callback(mapping.read_text(encoding='utf-8'), dumped)
    native_builder.verify_shrink_usage(usage.read_bytes())


def source_files():
    return {
        'AndroidManifest.xml': ROOT / 'tests/android_native_pressure_device/AndroidManifest.xml',
        'NativePressureCloseInstrumentation.java': ROOT / 'tests/android_native_pressure_device/NativePressureCloseInstrumentation.java',
        'ManagedShrinkWitness.java': ROOT / 'tests/android_managed/ManagedShrinkWitness.java',
        'build_android_native_pressure_probe.py': ROOT / 'tools/build_android_native_pressure_probe.py',
        '_android_probe_common.py': ROOT / 'tools/_android_probe_common.py',
        '_android_round_common.py': ROOT / 'tools/_android_round_common.py',
        'build_android_candidate.py': ROOT / 'tools/build_android_candidate.py',
        'package_feature_preview.py': ROOT / 'tools/package_feature_preview.py',
        'source_lock.py': ROOT / 'tools/source_lock.py',
    }


def verify_build_sources(built):
    sources = source_files()
    require(isinstance(built.get('source_sha256'), dict) and set(sources).issubset(built['source_sha256']),
            'build_source_list_mismatch')
    require(all(digest(path) == built['source_sha256'][name] for name, path in sources.items()), 'build_source_drift')
    return sources


def freeze(args):
    require(SERIAL.fullmatch(args.serial) is not None, 'invalid_explicit_serial')
    require(27 <= args.api <= 100 and args.page_bytes in (4096, 16384), 'invalid_device_profile')
    require(15 <= args.timeout_seconds <= 300, 'invalid_timeout')
    output, in_private = common.resolve_plan_output(args.output, 'native-pressure-device-plans', BASE, secrets.token_hex(16))
    apk, aar, sdk_core, build = map(workspace_file, (args.apk, args.aar, args.sdk_core, args.build_receipt))
    tool_paths = {'adb': Path(args.adb).resolve(), 'aapt2': Path(args.aapt2).resolve(),
                  'java': Path(args.java).resolve(), 'apksigner': Path(args.apksigner).resolve()}
    require(all(p.is_file() for p in tool_paths.values()), 'local_tool_missing')
    preliminary = unique_json(build.read_text(encoding='utf-8-sig'))
    abi, cert = preliminary.get('abi'), preliminary.get('certificate_sha256')
    require(abi in common.SUPPORTED_ABIS and isinstance(cert, str) and SHA.fullmatch(cert), 'invalid_build_identity')
    built = verify_local(apk, aar, sdk_core, build, abi, cert, tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'])
    source_paths = verify_build_sources(built)
    files = [identity(path) for path in [apk, aar, sdk_core, build, Path(__file__).resolve(),
                                         ROOT / 'tools/test_android_native_pressure_round.py', *source_paths.values()]]
    require(len({entry['path'] for entry in files}) == len(files), 'duplicate_frozen_input')
    value = {'schema_version': 1, 'state': 'FROZEN_BEFORE_DEVICE_EXECUTION',
             'scope': 'OWN_R8_NATIVE_PRESSURE_SYNTHETIC_NO_BIL_NO_PERFORMANCE', 'frozen_at_utc': utc(),
             'expected_report_suite': REPORT_SUITE,
             'device_serial_sha256': sha(args.serial.encode()), 'device': {'api': args.api, 'abi': abi, 'page_bytes': args.page_bytes},
             'timeout_seconds': args.timeout_seconds, 'package': PACKAGE, 'component': COMPONENT,
             'certificate_sha256': cert, 'apk_sha256': digest(apk), 'aar_sha256': digest(aar),
             'core_sha256': built['inputs']['shared_core_sha256'], 'jni_sha256': built['inputs']['shared_jni_sha256'],
             'build_receipt_sha256': digest(build),
             'tools': {name: digest(path) for name, path in tool_paths.items()}, 'files': files,
             'plan_rules': ['One explicitly selected serial; before/after process observations do not provide a shared lock.',
                 'Observed own cgroup freeze or timeout is INCOMPLETE. No sample means NOT_OBSERVED, not proof of no freeze.',
                 'Instrumentation starts in the background without a foreground bootstrap or restart workaround.',
                 'No remote force-stop; transport termination does not prove remote process termination.',
                 'No uninstall, data clearing, global freezer/power policy change, or unrelated process termination.',
                 'Only exact diagnostic APK package may be installed; existing package must have the same signer.',
                 'Source and artifact hashes identify frozen inputs; they do not independently prove build provenance.']}
    common.write_new_plan(output, value, exist_ok_parent=not in_private)
    print(json.dumps({'state': value['state'], 'plan_sha256': digest(output), 'apk_sha256': value['apk_sha256'],
                      'plan_path': output.relative_to(ROOT).as_posix(), 'plan_visibility': 'PRIVATE_DO_NOT_PUBLISH'}))
    return output


def validate_plan(plan, args):
    paths, tool_paths = common.validate_standard_plan_envelope(
        plan, args, REPORT_SUITE, PACKAGE, COMPONENT, __file__,
        required_sources=(*source_files().values(), ROOT / 'tools/test_android_native_pressure_round.py'),
    )
    built = verify_local(paths['apk'], paths['aar'], paths['sdk_core'], paths['build'], plan['device']['abi'],
                         plan['certificate_sha256'], tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'])
    verify_build_sources(built)
    return paths, tool_paths


class Device(common.BaseDevice):
    PACKAGE = PACKAGE
    BUSY = BUSY

    def _run_transport(self, label, cmd, timeout):
        try:
            code, stdout, stderr = bounded_transport(cmd, timeout)
        except Blocked as error:
            reason = str(error)
            self.receipt['commands'].append({'name': label, 'exit_code': None,
                                             'timed_out': reason == 'timeout', 'outcome': reason})
            raise Blocked(label + '_' + reason) from error
        return stdout, stderr, code, False


def run(args):
    require(SERIAL.fullmatch(args.serial) is not None, 'invalid_explicit_serial')
    plan_path = workspace_file(args.plan)
    require(SHA.fullmatch(args.plan_sha256) is not None and digest(plan_path) == args.plan_sha256,
            'frozen_plan_sha256_mismatch')
    plan = unique_json(plan_path.read_text(encoding='utf-8-sig'))
    paths, tools = validate_plan(plan, args)  # No ADB before all frozen/local checks.
    out, private = Path(args.out_dir).resolve(), Path(args.private_dir).resolve()
    require(out.is_relative_to(BASE.resolve()) and not out.exists(), 'fresh_scoped_receipt_directory_required')
    require(private.is_relative_to((ROOT / 'build').resolve()) and not private.exists() and out != private and
            not out.is_relative_to(private) and not private.is_relative_to(out), 'fresh_private_directory_required')
    out.mkdir(parents=True)
    private.mkdir(parents=True)
    receipt = common.initial_round_receipt(plan, plan_path, args.serial)
    save = lambda: atomic_receipt(out / 'receipt.json', receipt)
    save()
    device = Device(args, out, private, receipt)
    child = None
    stdout_file = None
    stderr_file = None
    try:
        device.gate('initial')
        common.verify_device_profile(device, plan, receipt)
        user_id, user_ids, _ = common.query_boot_and_users(device, receipt)
        presence = common.query_simple_user_presence(device, user_ids, PACKAGE)
        listed_own = presence[user_id]
        other_user_package = any(found for candidate, found in presence.items() if candidate != user_id)
        receipt['android_user_count'] = len(user_ids)
        receipt['other_user_package_present'] = other_user_package
        values, uid = common.verify_existing_apk_and_install(
            device, private, plan, paths, tools, user_id, PACKAGE, listed_own, other_user_package, save,
        )
        device.gate('before-instrumentation')
        save()
        stdout_file = (private / 'instrumentation.stdout').open('wb')
        stderr_file = (private / 'instrumentation.stderr').open('wb')
        receipt['state'] = 'INSTRUMENTATION_IN_FLIGHT_OUTCOME_UNKNOWN'
        save()
        child = subprocess.Popen([str(args.adb), '-s', args.serial, 'shell', 'am', 'instrument', '-w', '-r',
                                  '--user', user_id, COMPONENT], stdout=stdout_file, stderr=stderr_file)
        start = time.monotonic()
        device.deadline = start + plan['timeout_seconds']
        receipt['state'] = 'RUNNING'
        save()
        stop_reason, _, _ = common.poll_instrumentation(
            child, device, receipt, start, uid,
            output_limit_paths=(private / 'instrumentation.stdout', private / 'instrumentation.stderr'),
            output_limit=MAX_INSTRUMENT_OUTPUT,
        )
        device.deadline = None
        if stop_reason:
            receipt['state'] = ('ENVIRONMENT_FROZEN_INCOMPLETE' if stop_reason == 'OWN_CGROUP_FROZEN' else
                                'OUTPUT_LIMIT_INCOMPLETE' if stop_reason == 'OUTPUT_LIMIT' else
                                'TIMEOUT_OR_PROCESS_CHANGE_INCOMPLETE')
            receipt['stop_reason'] = stop_reason
            # A process/package check is not a cross-session lock. Never force-stop.
            receipt['own_stop'] = 'NOT_REQUESTED_SHARED_DEVICE_NO_LOCK'
            common.terminate_local_transport(child, receipt, 'UNKNOWN_LOCAL_TRANSPORT_ONLY')
        if child.poll() is None:
            raise Blocked('instrument_transport_still_running')
        stdout_file.close()
        stderr_file.close()
        stdout_file = stderr_file = None
        require((private / 'instrumentation.stdout').stat().st_size <= MAX_INSTRUMENT_OUTPUT and
                (private / 'instrumentation.stderr').stat().st_size <= MAX_INSTRUMENT_OUTPUT,
                'instrument_output_exceeds_limit')
        stdout = bounded_instrument_output(private / 'instrumentation.stdout')
        stderr = bounded_instrument_output(private / 'instrumentation.stderr')
        receipt['transport'] = {'exit_code': child.returncode, 'stdout_sha256': sha(stdout), 'stderr_sha256': sha(stderr),
                                'elapsed_seconds': round(time.monotonic() - start, 3)}
        if receipt['cgroup_samples']:
            receipt['freezer_observation'] = ('FROZEN_OBSERVED' if any(s['mode'] == '1' or s['frozen'] == '1' for s in receipt['cgroup_samples'])
                                              else 'DISCRETE_SAMPLES_UNFROZEN_NOT_CONTINUOUS')
        if not stop_reason:
            require(not stderr.strip(), 'instrument_stderr_nonempty')
            receipt['android_report'] = parse_report(stdout, child.returncode)
            receipt['report_validated'] = True
            receipt['state'] = 'REPORT_' + receipt['android_report']['status'] + '_POSTFLIGHT_PENDING'
        device.gate('after')
        common.verify_postflight(device, private, plan, receipt, PACKAGE, user_id, values)
        receipt['remote_process_state'] = 'NO_MATCHING_TESTS_OBSERVED_NO_SHARED_LOCK'
        if not stop_reason and receipt['android_report']['status'] == 'FAIL':
            receipt['state'] = 'FAIL_FUNCTIONAL_REPORT_POSTFLIGHT_COMPLETE'
        elif not stop_reason and receipt['android_report']['status'] == 'INCOMPLETE':
            receipt['state'] = 'INCOMPLETE_REPORTED_POSTFLIGHT_COMPLETE'
        elif not stop_reason:
            receipt['normal_domain_closed_proven'] = True
            receipt['state'] = ('PASS_FUNCTIONAL_POSTFLIGHT_FREEZER_OBSERVED' if receipt['cgroup_samples']
                                else 'PASS_FUNCTIONAL_POSTFLIGHT_FREEZER_NOT_OBSERVED')
    except BaseException as error:
        # Preserve any already-validated report, but do not promote an incomplete
        # postflight to a completed run. Never expose exception text with paths.
        receipt['state'] = 'INCOMPLETE_OR_BLOCKED'
        receipt['reason'] = safe_reason(error)
        if receipt.get('installation') in ('REQUEST_IN_FLIGHT_OUTCOME_UNKNOWN', 'COMMAND_SUCCESS_INSTALLED_BYTES_NOT_YET_VERIFIED'):
            receipt['installation_outcome'] = 'UNKNOWN_REQUIRES_READ_ONLY_RECHECK'
        common.terminate_local_transport(child, receipt, 'UNKNOWN_NO_FORCE_STOP_ON_UNEXPECTED_ERROR')
    finally:
        if stdout_file and not stdout_file.closed:
            stdout_file.close()
        if stderr_file and not stderr_file.closed:
            stderr_file.close()
        publication_failed = common.finalize_receipt(out, receipt, save)
    if publication_failed:
        return 2
    print(json.dumps({'state': receipt['state'], 'freezer_observation': receipt['freezer_observation'],
                      'cgroup_samples': len(receipt['cgroup_samples']), 'reason': receipt.get('reason')}))
    return 0 if receipt['state'].startswith('PASS_FUNCTIONAL_POSTFLIGHT_') else 2


def main():
    return common.run_standard_round_cli(__doc__, freeze, run)


if __name__ == '__main__':
    sys.exit(main())
