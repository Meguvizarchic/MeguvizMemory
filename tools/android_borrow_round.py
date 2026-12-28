#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Freeze or run one isolated Android NativeMemoryLease functional probe.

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
import time
import zipfile

import _android_round_common as common

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/borrow-device-receipts'
PACKAGE = 'io.github.jichuo1.meguviz.memory.borrowprobe'
INSTRUMENT = 'io.github.jichuo1.meguviz.memory.android.NativeBorrowInstrumentation'
COMPONENT = PACKAGE + '/' + INSTRUMENT
REPORT_SUITE = 'android-native-borrow-v2'
REPORT_CHECKS = 74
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


def parse_report(stdout, transport_code):
    require(transport_code == 0, 'instrument_transport_not_successful')
    text = stdout.decode('utf-8', 'strict') if isinstance(stdout, bytes) else stdout
    text = text.replace('\r\n', '\n')
    require(text.endswith('\n'), 'instrument_output_truncated')
    require(len([line for line in text.splitlines() if line.strip()]) == 2, 'instrument_unexpected_output')
    results = list(re.finditer(r'(?m)^INSTRUMENTATION_RESULT: ([^\n]*)$', text))
    codes = list(re.finditer(r'(?m)^INSTRUMENTATION_CODE: ([^\n]*)$', text))
    require(len(results) == 1 and len(codes) == 1 and results[0].end() < codes[0].start(), 'instrument_result_count_or_order')
    require(not re.search(r'(?im)^(?:INSTRUMENTATION_FAILED|INSTRUMENTATION_ABORTED|'
                          r'Error:|Exception|FATAL EXCEPTION|java\.lang\.)', text), 'instrument_failure_marker')
    prefix = 'report_json='
    require(results[0].group(1).startswith(prefix), 'instrument_report_missing')
    try:
        report = unique_json(results[0].group(1)[len(prefix):])
    except (ValueError, TypeError) as error:
        raise Blocked('instrument_report_invalid_json') from error
    require(isinstance(report, dict), 'instrument_report_fields')
    if report.get('status') == 'FAIL':
        require(codes[0].group(1) == '1' and set(report) == {'suite', 'status', 'checks', 'error_type'} and
                report['suite'] == REPORT_SUITE and type(report['checks']) is int and
                0 <= report['checks'] <= REPORT_CHECKS and isinstance(report['error_type'], str) and
                re.fullmatch(r'[A-Za-z_$][A-Za-z0-9_$]{0,100}', report['error_type']), 'instrument_failure_report_invalid')
        return report
    require(codes[0].group(1) == '0', 'instrument_result_code_not_zero')
    expected = {'suite', 'status', 'checks', 'read_only_and_write_cases',
                'initialization_assertion_and_bytes', 'owner_release_and_domain_closing_lease_access',
                'duplicate_claim_and_idempotent_close', 'close_state_open_releasing_released',
                'close_state_pending_java_exception', 'close_state_checked_failure',
                'pending_java_exception_native_status', 'checked_failure_native_status',
                'normal_domains_final_backing_bytes', 'quarantined_failure_backing_bytes',
                'quarantined_failure_owner_pins', 'quarantined_failure_reclaimed',
                'performance_qualified', 'scope'}
    require(set(report) == expected, 'instrument_report_fields')
    require(report['suite'] == REPORT_SUITE and report['status'] == 'PASS' and
            type(report['checks']) is int and report['checks'] == REPORT_CHECKS and
            type(report['read_only_and_write_cases']) is int and report['read_only_and_write_cases'] == 2 and
            type(report['normal_domains_final_backing_bytes']) is int and report['normal_domains_final_backing_bytes'] == 0 and
            type(report['quarantined_failure_backing_bytes']) is int and report['quarantined_failure_backing_bytes'] == 32 and
            type(report['quarantined_failure_owner_pins']) is int and report['quarantined_failure_owner_pins'] == 2 and
            report['quarantined_failure_reclaimed'] is False and
            type(report['pending_java_exception_native_status']) is int and report['pending_java_exception_native_status'] == -1 and
            type(report['checked_failure_native_status']) is int and report['checked_failure_native_status'] == 9 and
            report['performance_qualified'] is False and
            report['scope'] == 'isolated_normal_and_quarantined_domains_no_BIL_no_actual_low_memory', 'instrument_report_scope_or_checks')
    for key in ('initialization_assertion_and_bytes', 'owner_release_and_domain_closing_lease_access',
                'duplicate_claim_and_idempotent_close', 'close_state_open_releasing_released',
                'close_state_pending_java_exception', 'close_state_checked_failure'):
        require(report[key] == 'PASS', 'instrument_report_lifecycle_failure')
    return report


def parse_gate(ps, activity):
    require(re.search(r'(?m)^\s*PID\s+NAME\s+ARGS\s*$', ps) is not None, 'process_inventory_header_missing')
    rows = [line.split(None, 2) for line in ps.splitlines() if line.strip()]
    rows = [row for row in rows if len(row) >= 2 and row[0].isdigit()]
    require(len(rows) >= 5 and any(row[1] == 'system_server' for row in rows) and
            any(row[1] == 'init' for row in rows), 'process_inventory_unparseable')
    busy = [row for row in rows if BUSY.search(' '.join(row[1:]))]
    active = [line for line in activity.splitlines() if 'ActiveInstrumentation{' in line or
              (re.search(r'\bmActiveInstrumentation\s*[:=]', line) and
               not re.search(r'[:=]\s*(?:null|None|\[\]|\{\}|0)\s*$', line))]
    require('ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)' in activity and
            'ACTIVITY MANAGER RUNNING PROCESSES (dumpsys activity processes)' in activity and
            not re.search(r'(?i)permission\s+denial|permission\s+denied|can.t find service|error dumping service', activity),
            'activity_inventory_unparseable')
    return {'parsed_processes': len(rows), 'matching_test_processes': len(busy),
            'active_instrumentation': len(active),
            'result': 'PASS_OBSERVATIONAL_ONLY' if not busy and not active else 'BLOCKED'}


def verify_manifest_tree(tree):
    _, elements, direct_attrs = common.parse_xmltree_elements(tree)
    require([kind for _, kind in elements] == ['manifest', 'uses-sdk', 'application', 'instrumentation'],
            'local_apk_manifest_scope_mismatch')
    manifest = direct_attrs(elements[0][0])
    application = direct_attrs(elements[2][0])
    instrument = direct_attrs(elements[3][0])
    require(set(manifest) <= {'compileSdkVersion', 'compileSdkVersionCodename'} and
            set(application) == {'label', 'debuggable', 'allowBackup'} and
            application['debuggable'] == 'true' and application['allowBackup'] == 'false' and
            set(instrument) == {'name', 'targetPackage', 'functionalTest'} and
            re.match(r'^"' + re.escape(INSTRUMENT) + r'"(?:\s|$)', instrument['name']) is not None and
            re.match(r'^"' + re.escape(PACKAGE) + r'"(?:\s|$)', instrument['targetPackage']) is not None and
            instrument['functionalTest'] == 'true', 'local_apk_instrumentation_target_mismatch')


def verify_local(apk, aar, sdk_core, build_receipt, abi, expected_certificate, aapt, java, signer):
    built = unique_json(build_receipt.read_text(encoding='utf-8-sig'))
    require(built.get('state') == 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION' and
            built.get('device_executed') is False and built.get('package_name') == PACKAGE and
            built.get('instrumentation') == INSTRUMENT and built.get('abi') == abi,
            'build_receipt_scope_mismatch')
    require(built.get('apk_sha256') == digest(apk) and built.get('apk_bytes') == apk.stat().st_size and
            built.get('certificate_sha256') == expected_certificate and
            built.get('inputs', {}).get('aar_sha256') == digest(aar), 'build_receipt_identity_mismatch')
    require(built.get('r8_evidence', {}).get('lease_class_name_and_native_signatures_retained_in_dex') is True and
            built.get('r8_evidence', {}).get('lease_close_observation_methods_retained_in_dex') is True and
            built.get('r8_evidence', {}).get('instrumentation_class_name_and_native_signatures_retained_in_dex') is True,
            'r8_build_evidence_missing')
    common.verify_apk_zip_and_members(
        apk, aar, sdk_core, abi, ('libmgmem.so', 'libmgmem_pressure_jni.so', 'libmgmem_borrow_fixture.so'),
        built['inputs']['shared_core_sha256'], built['inputs']['shared_jni_sha256'],
        built['inputs']['classes_jar_sha256'], built['r8_evidence']['dex_sha256'],
        fixture_sha=built['fixture_sha256'], elf_error='apk_native_architecture_mismatch',
        closure_error='apk_native_closure_mismatch', aar_closure_error='aar_native_closure_mismatch',
    )
    _, tree = common.verify_apk_signature_and_badging(apk, PACKAGE, abi, expected_certificate, aapt, java, signer)
    verify_manifest_tree(tree)
    return built


def freeze(args):
    require(SERIAL.fullmatch(args.serial) is not None, 'invalid_explicit_serial')
    require(27 <= args.api <= 100 and args.page_bytes in (4096, 16384), 'invalid_device_profile')
    require(15 <= args.timeout_seconds <= 300, 'invalid_timeout')
    output, in_private = common.resolve_plan_output(args.output, 'borrow-device-plans', BASE, secrets.token_hex(16))
    apk, aar, sdk_core, build = map(workspace_file, (args.apk, args.aar, args.sdk_core, args.build_receipt))
    tool_paths = {'adb': Path(args.adb).resolve(), 'aapt2': Path(args.aapt2).resolve(),
                  'java': Path(args.java).resolve(), 'apksigner': Path(args.apksigner).resolve()}
    require(all(p.is_file() for p in tool_paths.values()), 'local_tool_missing')
    preliminary = unique_json(build.read_text(encoding='utf-8-sig'))
    abi, cert = preliminary.get('abi'), preliminary.get('certificate_sha256')
    require(abi in common.SUPPORTED_ABIS and isinstance(cert, str) and SHA.fullmatch(cert), 'invalid_build_identity')
    built = verify_local(apk, aar, sdk_core, build, abi, cert, tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'])
    source_paths = {
        'AndroidManifest.xml': ROOT / 'tests/android_borrow/AndroidManifest.xml',
        'NativeBorrowInstrumentation.java': ROOT / 'tests/android_borrow/NativeBorrowInstrumentation.java',
        'borrow_fixture.cpp': ROOT / 'tests/android_borrow/borrow_fixture.cpp',
        'CMakeLists.txt': ROOT / 'tests/android_borrow/CMakeLists.txt',
        'build_android_borrow_probe.py': ROOT / 'tools/build_android_borrow_probe.py',
        'android_borrow_jni.h': ROOT / 'include/mgmem/android_borrow_jni.h',
        'BorrowShrinkWitness.java': ROOT / 'tests/android_borrow/BorrowShrinkWitness.java',
    }
    require(set(source_paths) == set(built['source_sha256']), 'build_source_list_mismatch')
    require(all(digest(path) == built['source_sha256'][name] for name, path in source_paths.items()), 'build_source_drift')
    files = [identity(path) for path in [apk, aar, sdk_core, build, Path(__file__),
                                         ROOT / 'tools/_android_round_common.py', *source_paths.values()]]
    require(len({entry['path'] for entry in files}) == len(files), 'duplicate_frozen_input')
    value = {'schema_version': 1, 'state': 'FROZEN_BEFORE_DEVICE_EXECUTION',
             'scope': 'OWN_R8_BORROW_FUNCTIONAL_NO_BIL_NO_PERFORMANCE', 'frozen_at_utc': utc(),
             'expected_report_suite': REPORT_SUITE,
             'device_serial_sha256': sha(args.serial.encode()), 'device': {'api': args.api, 'abi': abi, 'page_bytes': args.page_bytes},
             'timeout_seconds': args.timeout_seconds, 'package': PACKAGE, 'component': COMPONENT,
             'certificate_sha256': cert, 'apk_sha256': digest(apk), 'aar_sha256': digest(aar),
             'core_sha256': built['inputs']['shared_core_sha256'], 'jni_sha256': built['inputs']['shared_jni_sha256'],
             'fixture_sha256': built['fixture_sha256'], 'build_receipt_sha256': digest(build),
             'tools': {name: digest(path) for name, path in tool_paths.items()}, 'files': files,
             'plan_rules': ['One explicitly selected serial; before/after process observations do not provide a shared lock.',
                 'Observed own cgroup freeze or timeout is INCOMPLETE. No sample means NOT_OBSERVED, not proof of no freeze.',
                 'Instrumentation starts in the background without a foreground bootstrap or restart workaround.',
                 'No uninstall, data clearing, global freezer/power policy change, or unrelated process termination.',
                 'Only exact diagnostic APK package may be installed; existing package must have the same signer.',
                 'Source and artifact hashes identify frozen inputs; they do not independently prove build provenance.']}
    common.write_new_plan(output, value, exist_ok_parent=not in_private)
    print(json.dumps({'state': value['state'], 'plan_sha256': digest(output), 'apk_sha256': value['apk_sha256']}))
    return output


def validate_plan(plan, args):
    paths, tool_paths = common.validate_standard_plan_envelope(
        plan, args, REPORT_SUITE, PACKAGE, COMPONENT, __file__,
        extra_locked=(ROOT / 'tools/_android_round_common.py',),
    )
    verify_local(paths['apk'], paths['aar'], paths['sdk_core'], paths['build'], plan['device']['abi'],
                 plan['certificate_sha256'], tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'])
    return paths, tool_paths


class Device(common.BaseDevice):
    PACKAGE = PACKAGE
    BUSY = BUSY

    def _parse_gate(self, ps, activities):
        return parse_gate(ps, activities)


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
        child = subprocess.Popen([str(args.adb), '-s', args.serial, 'shell', 'am', 'instrument', '-w', '-r',
                                  '--user', user_id, COMPONENT], stdout=stdout_file, stderr=stderr_file)
        start = time.monotonic()
        device.deadline = start + plan['timeout_seconds']
        receipt['state'] = 'RUNNING'
        save()
        stop_reason, target_pid, target_identity = common.poll_instrumentation(child, device, receipt, start, uid)
        device.deadline = None
        if stop_reason:
            receipt['state'] = ('ENVIRONMENT_FROZEN_INCOMPLETE' if stop_reason == 'OWN_CGROUP_FROZEN'
                                else 'TIMEOUT_OR_PROCESS_CHANGE_INCOMPLETE')
            receipt['stop_reason'] = stop_reason
            # Signal only our explicitly named diagnostic, and only when the
            # PID observed during this run still uniquely belongs to it. If
            # another test starts meanwhile, leave remote state unknown.
            if child.poll() is None:
                try:
                    same_pid = (target_pid and target_identity and device.pid() == target_pid and
                                device.process_identity(target_pid, uid) == target_identity)
                    _, current_ps, _ = device.command('cleanup-processes', ['shell', 'ps', '-A', '-o', 'PID,NAME,ARGS'])
                    _, current_activity, _ = device.command('cleanup-activity', ['shell', 'dumpsys', 'activity'])
                    parse_gate(current_ps, current_activity)  # Validate both inventories even while our app is present.
                    rows = [row for row in [line.split(None, 2) for line in current_ps.splitlines()]
                            if len(row) >= 2 and row[0].isdigit()]
                    nonown = [row for row in rows if row[0] != target_pid and BUSY.search(' '.join(row[1:]))]
                    active = [line for line in current_activity.splitlines() if 'ActiveInstrumentation{' in line or
                              (re.search(r'\bmActiveInstrumentation\s*[:=]', line) and
                               not re.search(r'[:=]\s*(?:null|None|\[\]|\{\}|0)\s*$', line))]
                    if same_pid and not nonown and len(active) <= 1 and all(PACKAGE in line for line in active):
                        device.command('stop-only-own-diagnostic', ['shell', 'am', 'force-stop', '--user', user_id, PACKAGE], timeout=15)
                        receipt['own_stop'] = 'REQUESTED_SAME_OBSERVED_PID_NO_SHARED_LOCK'
                    else:
                        receipt['own_stop'] = 'SKIPPED_IDENTITY_OR_OTHER_ACTIVITY_UNCERTAIN'
                except Exception:
                    receipt['own_stop'] = 'UNKNOWN_OR_SKIPPED'
                try:
                    child.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    common.terminate_local_transport(child, receipt, 'UNKNOWN')
            else:
                receipt['own_stop'] = 'NOT_NEEDED_TRANSPORT_ALREADY_EXITED'
        if child.poll() is None:
            raise Blocked('instrument_transport_still_running')
        stdout_file.close()
        stderr_file.close()
        stdout_file = stderr_file = None
        stdout = (private / 'instrumentation.stdout').read_bytes()
        stderr = (private / 'instrumentation.stderr').read_bytes()
        receipt['transport'] = {'exit_code': child.returncode, 'stdout_sha256': sha(stdout), 'stderr_sha256': sha(stderr),
                                'elapsed_seconds': round(time.monotonic() - start, 3)}
        if receipt['cgroup_samples']:
            receipt['freezer_observation'] = ('FROZEN_OBSERVED' if any(s['mode'] == '1' or s['frozen'] == '1' for s in receipt['cgroup_samples'])
                                              else 'DISCRETE_SAMPLES_UNFROZEN_NOT_CONTINUOUS')
        if not stop_reason:
            require(not stderr.strip(), 'instrument_stderr_nonempty')
            receipt['android_report'] = parse_report(stdout, child.returncode)
            receipt['report_validated'] = True
            receipt['normal_domain_closed_proven'] = receipt['android_report']['status'] == 'PASS'
            if receipt['android_report']['status'] == 'PASS':
                receipt['checked_failure_domain'] = 'INTENTIONALLY_QUARANTINED_32_BYTES_2_OWNER_PINS_NOT_NORMAL_RECLAIM'
            receipt['state'] = 'REPORT_' + receipt['android_report']['status'] + '_POSTFLIGHT_PENDING'
        device.gate('after')
        common.verify_postflight(device, private, plan, receipt, PACKAGE, user_id, values, check_user=False)
        receipt['remote_process_state'] = 'NO_MATCHING_TESTS_OBSERVED_NO_SHARED_LOCK'
        if not stop_reason and receipt['android_report']['status'] == 'FAIL':
            receipt['state'] = 'FAIL_FUNCTIONAL_REPORT_POSTFLIGHT_COMPLETE'
        elif not stop_reason:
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
