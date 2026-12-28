#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Freeze or run one isolated Android managed-domain and synthetic-pressure functional probe.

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
BASE = ROOT / 'build/managed-device-receipts'
PACKAGE = 'io.github.jichuo1.meguviz.memory.managedprobe'
INSTRUMENT = 'io.github.jichuo1.meguviz.memory.android.ManagedInstrumentation'
COMPONENT = PACKAGE + '/' + INSTRUMENT
REPORT_SUITE = 'android-managed-pressure-v1'
COPY_REPORT_SUITE = 'android-managed-copy-arena-v1'
PROBE_SCOPES = ('pressure-v1', 'copy-arena-v1')
MIN_CHECKS = 302
MAX_CHECKS = 1000000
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


def scope_suite(scope):
    require(scope in PROBE_SCOPES, 'invalid_probe_scope')
    return COPY_REPORT_SUITE if scope == 'copy-arena-v1' else REPORT_SUITE


def verify_feature_scope(built, scope):
    scope_suite(scope)
    if scope == 'copy-arena-v1':
        evidence = built.get('r8_evidence', {})
        require(scope in built.get('probe_scopes', []) and
                evidence.get('copy_to_native_signature') == '(JJJJI)I' and
                evidence.get('copy_to_calls_retained') is True, 'copy_arena_build_evidence_missing')


def instrument_command(adb, serial, user_id, scope):
    scope_suite(scope)
    command = [str(adb), '-s', serial, 'shell', 'am', 'instrument', '-w', '-r', '--user', user_id]
    if scope == 'copy-arena-v1':
        command += ['-e', 'probe_scope', scope]
    return command + [COMPONENT]


def parse_report(stdout, transport_code, probe_scope='pressure-v1'):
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
    require(isinstance(report, dict) and report.get('suite') == scope_suite(probe_scope) and type(report.get('checks')) is int,
            'instrument_report_identity')
    if report.get('status') == 'FAIL':
        require(codes[0].group(1) == '1' and set(report) == {'suite', 'status', 'checks', 'stage'} and
                0 <= report['checks'] <= MAX_CHECKS and report['stage'] in {
                    'start', 'system_create', 'arena_create', 'system_budget', 'arena_budget',
                    'system_close', 'arena_close', 'callback_setup', 'callback_concurrent_close'} |
                    ({'system_copy_arena', 'arena_copy_arena'} if probe_scope == 'copy-arena-v1' else set()),
                'instrument_failure_report_invalid')
        return report
    expected_fields = {'suite', 'status', 'checks', 'case_count', 'final_backing_bytes', 'callback_origin',
                       'queued_implies_applied', 'performance_qualified'}
    extended = probe_scope == 'copy-arena-v1'
    if extended:
        expected_fields |= {'copy_to_cases', 'arena_same_shape_allocations'}
    require(codes[0].group(1) == '0' and set(report) == expected_fields and report.get('status') == 'PASS' and
        (1100 if extended else MIN_CHECKS) <= report['checks'] <= MAX_CHECKS and
        type(report['case_count']) is int and report['case_count'] == (5 if extended else 3) and
        type(report['final_backing_bytes']) is int and report['final_backing_bytes'] == 0 and
        report['callback_origin'] == 'synthetic' and report['queued_implies_applied'] is False and
        report['performance_qualified'] is False, 'instrument_report_scope_or_checks')
    if extended:
        require(type(report['copy_to_cases']) is int and report['copy_to_cases'] == 2 and
                type(report['arena_same_shape_allocations']) is int and report['arena_same_shape_allocations'] == 96,
                'instrument_feature_marker_mismatch')
    return report


def parse_gate(ps, activity):
    return common.parse_gate(ps, activity, BUSY)


def parse_package_inventory(text):
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    require(bool(lines) and all(re.fullmatch(r'package:[A-Za-z0-9_.]+', line) for line in lines),
            'package_inventory_unparseable')
    require(len(lines) == len(set(lines)), 'package_inventory_ambiguous')
    return ('package:' + PACKAGE) in lines


def parse_package_user_states(text, user_ids, installed):
    # ADB raw stdout uses CRLF on this device; preserve the raw log and normalize only parsing.
    text = text.replace('\r\n', '\n')
    # Queries also contains bare User lines. Only the single package record in
    # the Packages section describes per-user installation and data state.
    package_header = r'(?m)^  Package \[' + re.escape(PACKAGE) + r'\] \([^\n]*\):[ \t]*$'
    starts = list(re.finditer(package_header, text))
    require(len(starts) == 1 and 'Packages:' in text[:starts[0].start()], 'package_user_state_unparseable')
    body = text[starts[0].end():]
    end = re.search(r'(?m)^(?:\S|  Package \[)', body)
    if end:
        body = body[:end.start()]
    rows = re.findall(r'(?m)^    User (\d+):[ \t]+([^\n]+)$', body)
    require(len(rows) == len(user_ids) and {uid for uid, _ in rows} == set(user_ids),
            'package_user_state_unparseable')
    result = {}
    for uid, line in rows:
        fields = [part.split('=', 1) for part in line.split()]
        require(uid not in result and all(len(part) == 2 for part in fields) and
                len({part[0] for part in fields}) == len(fields), 'package_user_state_unparseable')
        fields = dict(fields)
        require(all(fields.get(name) in ('true', 'false') for name in ('installed', 'stopped', 'notLaunched')) and
                re.fullmatch(r'0|[1-9][0-9]*', fields.get('ceDataInode', '')) is not None,
                'package_user_state_unparseable')
        is_installed = fields['installed'] == 'true'
        require(is_installed == installed[uid], 'package_user_installation_disagrees')
        empty = (not is_installed and fields['ceDataInode'] == '0' and
                 fields['stopped'] == 'true' and fields['notLaunched'] == 'true')
        result[uid] = 'INSTALLED' if is_installed else 'UNINSTALLED_EMPTY' if empty else 'RETAINED_OR_UNKNOWN'
    return result


def verify_manifest_tree(tree):
    _, elements, direct_attrs = common.parse_xmltree_elements(tree)
    require([kind for _, kind in elements] == ['manifest', 'uses-sdk', 'application', 'instrumentation'],
            'local_apk_manifest_scope_mismatch')
    manifest = direct_attrs(elements[0][0])
    sdk = direct_attrs(elements[1][0])
    require(sdk == {'minSdkVersion': '27', 'targetSdkVersion': '33'}, 'local_apk_sdk_mismatch')
    application = direct_attrs(elements[2][0])
    instrument = direct_attrs(elements[3][0])
    require(set(manifest) <= {'compileSdkVersion', 'compileSdkVersionCodename'} and
            set(application) == {'label', 'debuggable', 'allowBackup'} and
            application['debuggable'] == 'true' and application['allowBackup'] == 'false' and
            set(instrument) == {'name', 'targetPackage', 'functionalTest'} and
            re.match(r'^"' + re.escape(INSTRUMENT) + r'"(?:\s|$)', instrument['name']) is not None and
            re.match(r'^"' + re.escape(PACKAGE) + r'"(?:\s|$)', instrument['targetPackage']) is not None and
            instrument['functionalTest'] == 'true', 'local_apk_instrumentation_target_mismatch')


def verify_local(apk, aar, sdk_core, build_receipt, abi, expected_certificate, aapt, java, signer, probe_scope='pressure-v1'):
    built = unique_json(build_receipt.read_text(encoding='utf-8-sig'))
    require(built.get('state') == 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION' and
            built.get('device_executed') is False and built.get('package_name') == PACKAGE and
            built.get('instrumentation') == INSTRUMENT and built.get('abi') == abi,
            'build_receipt_scope_mismatch')
    inputs = built.get('inputs', {})
    r8 = built.get('r8_evidence', {})
    verify_feature_scope(built, probe_scope)
    require(built.get('apk_sha256') == digest(apk) and built.get('apk_bytes') == apk.stat().st_size and
            built.get('certificate_sha256') == expected_certificate and inputs.get('aar_sha256') == digest(aar),
            'build_receipt_identity_mismatch')
    require(r8.get('instrumentation_retained') is True and r8.get('managed_native_signatures_retained') is True and
            r8.get('shrink_witness_removed') is True, 'r8_build_evidence_missing')
    common.verify_apk_zip_and_members(
        apk, aar, sdk_core, abi, ('libmgmem.so', 'libmgmem_pressure_jni.so'),
        inputs.get('shared_core_sha256'), inputs.get('shared_jni_sha256'),
        inputs.get('classes_jar_sha256'), r8.get('dex_sha256'),
    )
    _, tree = common.verify_apk_signature_and_badging(
        apk, PACKAGE, abi, expected_certificate, aapt, java, signer,
        require_sdk_versions=("minSdkVersion:'27'", "targetSdkVersion:'33'"),
    )
    verify_manifest_tree(tree)
    return built


def source_files():
    return {
        'AndroidManifest.xml': ROOT / 'tests/android_managed/AndroidManifest.xml',
        'ManagedInstrumentation.java': ROOT / 'tests/android_managed/ManagedInstrumentation.java',
        'ManagedShrinkWitness.java': ROOT / 'tests/android_managed/ManagedShrinkWitness.java',
        'build_android_managed_probe.py': ROOT / 'tools/build_android_managed_probe.py',
        '_android_probe_common.py': ROOT / 'tools/_android_probe_common.py',
        '_android_round_common.py': ROOT / 'tools/_android_round_common.py',
        'android_managed_round.py': Path(__file__).resolve(),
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
    probe_scope = getattr(args, 'probe_scope', 'pressure-v1')
    expected_suite = scope_suite(probe_scope)
    require(SERIAL.fullmatch(args.serial) is not None, 'invalid_explicit_serial')
    require(27 <= args.api <= 100 and args.page_bytes in (4096, 16384), 'invalid_device_profile')
    require(15 <= args.timeout_seconds <= 300, 'invalid_timeout')
    output, in_private = common.resolve_plan_output(args.output, 'managed-device-plans', BASE, secrets.token_hex(16))
    apk, aar, sdk_core, build = map(workspace_file, (args.apk, args.aar, args.sdk_core, args.build_receipt))
    tool_paths = {'adb': Path(args.adb).resolve(), 'aapt2': Path(args.aapt2).resolve(),
                  'java': Path(args.java).resolve(), 'apksigner': Path(args.apksigner).resolve()}
    require(all(p.is_file() for p in tool_paths.values()), 'local_tool_missing')
    preliminary = unique_json(build.read_text(encoding='utf-8-sig'))
    abi, cert = preliminary.get('abi'), preliminary.get('certificate_sha256')
    require(abi in common.SUPPORTED_ABIS and isinstance(cert, str) and SHA.fullmatch(cert), 'invalid_build_identity')
    built = verify_local(apk, aar, sdk_core, build, abi, cert, tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'], probe_scope)
    source_paths = verify_build_sources(built)
    files = [identity(path) for path in [apk, aar, sdk_core, build, ROOT / 'tools/test_android_managed_round.py', *source_paths.values()]]
    require(len({entry['path'] for entry in files}) == len(files), 'duplicate_frozen_input')
    value = {'schema_version': 1, 'state': 'FROZEN_BEFORE_DEVICE_EXECUTION',
             'scope': 'OWN_R8_MANAGED_SYNTHETIC_PRESSURE_NO_BIL_NO_PERFORMANCE', 'frozen_at_utc': utc(),
             'expected_report_suite': expected_suite,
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
    if probe_scope == 'copy-arena-v1':
        value['probe_scope'] = probe_scope
        value['scope'] = 'OWN_R8_MANAGED_COPY_ARENA_WITH_SYNTHETIC_PRESSURE_NO_BIL_NO_PERFORMANCE'
    common.write_new_plan(output, value, exist_ok_parent=not in_private)
    print(json.dumps({'state': value['state'], 'plan_sha256': digest(output), 'apk_sha256': value['apk_sha256'],
                      'plan_path': output.relative_to(ROOT).as_posix(), 'plan_visibility': 'PRIVATE_DO_NOT_PUBLISH'}))
    return output


def validate_plan(plan, args):
    probe_scope = getattr(args, 'probe_scope', 'pressure-v1')
    require(plan.get('probe_scope', 'pressure-v1') == probe_scope, 'plan_probe_scope_mismatch')
    expected_suite = scope_suite(probe_scope)
    paths, tool_paths = common.validate_standard_plan_envelope(
        plan, args, expected_suite, PACKAGE, COMPONENT, __file__,
        required_sources=(*source_files().values(), ROOT / 'tools/test_android_managed_round.py'),
    )
    built = verify_local(paths['apk'], paths['aar'], paths['sdk_core'], paths['build'], plan['device']['abi'],
                         plan['certificate_sha256'], tool_paths['aapt2'], tool_paths['java'], tool_paths['apksigner'], probe_scope)
    verify_build_sources(built)
    return paths, tool_paths


class Device(common.BaseDevice):
    PACKAGE = PACKAGE
    BUSY = BUSY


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
        presence, installed = {}, {}
        for candidate in user_ids:
            _, listed, _ = device.command('package-inventory-user', ['shell', 'pm', 'list', 'packages', '--user', candidate, '-u'])
            _, actual, _ = device.command('installed-package-inventory-user', ['shell', 'pm', 'list', 'packages', '--user', candidate])
            presence[candidate] = parse_package_inventory(listed)
            installed[candidate] = parse_package_inventory(actual)
            require(not installed[candidate] or presence[candidate], 'package_inventory_disagrees')
        states = {}
        if any(presence.values()):
            _, dumped, _ = device.command('package-user-state', ['shell', 'dumpsys', 'package', PACKAGE])
            states = parse_package_user_states(dumped, user_ids, installed)
        listed_own = installed[user_id]
        other_user_package = any(state != 'UNINSTALLED_EMPTY' for uid, state in states.items() if uid != user_id)
        receipt['android_user_count'] = len(user_ids)
        receipt['other_user_package_present'] = other_user_package
        receipt['known_package_user_count'] = sum(presence.values())
        receipt['installed_package_user_count'] = sum(installed.values())
        receipt['other_user_known_empty_count'] = sum(uid != user_id and state == 'UNINSTALLED_EMPTY'
                                                     for uid, state in states.items())
        values, uid = common.verify_existing_apk_and_install(
            device, private, plan, paths, tools, user_id, PACKAGE, listed_own, other_user_package, save,
        )
        device.gate('before-instrumentation')
        save()
        stdout_file = (private / 'instrumentation.stdout').open('wb')
        stderr_file = (private / 'instrumentation.stderr').open('wb')
        child = subprocess.Popen(instrument_command(args.adb, args.serial, user_id,
                                  plan.get('probe_scope', 'pressure-v1')), stdout=stdout_file, stderr=stderr_file)
        start = time.monotonic()
        device.deadline = start + plan['timeout_seconds']
        receipt['state'] = 'RUNNING'
        save()
        stop_reason, _, _ = common.poll_instrumentation(child, device, receipt, start, uid)
        device.deadline = None
        if stop_reason:
            receipt['state'] = ('ENVIRONMENT_FROZEN_INCOMPLETE' if stop_reason == 'OWN_CGROUP_FROZEN'
                                else 'TIMEOUT_OR_PROCESS_CHANGE_INCOMPLETE')
            receipt['stop_reason'] = stop_reason
            # A process/package check is not a cross-session lock. Never force-stop.
            receipt['own_stop'] = 'NOT_REQUESTED_SHARED_DEVICE_NO_LOCK'
            common.terminate_local_transport(child, receipt, 'UNKNOWN_LOCAL_TRANSPORT_ONLY')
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
            receipt['android_report'] = parse_report(stdout, child.returncode, plan.get('probe_scope', 'pressure-v1'))
            receipt['report_validated'] = True
            receipt['normal_domain_closed_proven'] = receipt['android_report']['status'] == 'PASS'
            receipt['state'] = 'REPORT_' + receipt['android_report']['status'] + '_POSTFLIGHT_PENDING'
        device.gate('after')
        common.verify_postflight(device, private, plan, receipt, PACKAGE, user_id, values)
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
    return common.run_standard_round_cli(__doc__, freeze, run, probe_scopes=PROBE_SCOPES)


if __name__ == '__main__':
    sys.exit(main())
