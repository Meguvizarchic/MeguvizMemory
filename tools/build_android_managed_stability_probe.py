#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Build a private R8 stability diagnostic APK; build-only, never invokes ADB."""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

import _android_probe_common as base
import _android_round_common as round_common
import build_android_candidate as common

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = 'io.github.jichuo1.meguviz.memory.stabilityprobe'
JAVA = base.JAVA_PACKAGE
INSTRUMENT = JAVA + 'ManagedStabilityInstrumentation'
ACTIVITY = JAVA + 'PressureR8ForegroundActivity'
WITNESS = base.WITNESS
EXPECTED_JNI_COUNT = base.EXPECTED_JNI_COUNT
SOURCES = (
    'tests/android_managed_stability/AndroidManifest.xml',
    'tests/android_managed_stability/ManagedStabilityInstrumentation.java',
    'tests/android_managed_stability/StabilityEngine.java',
    'tests/android_managed_stability/StabilityTiming.java',
    'adapters/android/sample/PressureR8ForegroundActivity.java',
    'tests/android_managed/ManagedShrinkWitness.java',
    'tools/build_android_managed_stability_probe.py',
    'tools/_android_probe_common.py', 'tools/_android_round_common.py',
    'tools/build_android_candidate.py', 'tools/package_feature_preview.py', 'tools/source_lock.py',
)

tool_paths = base.tool_paths


def native_declarations(output):
    return base.native_descriptors(output, strict_all_native=True)


def verify_shrink_usage(usage):
    base.verify_shrink_usage(usage, witness=WITNESS)


def verify_manifest(tree, badging, abi):
    common.require(re.findall(r"(?m)^package: name='([^']+)'", badging) == [PACKAGE] and
                   re.findall(r"(?m)^native-code: '([^']+)'\s*$", badging) == [abi] and
                   re.findall(r"(?m)^minSdkVersion:'([^']+)'\s*$", badging) == ['27'] and
                   re.findall(r"(?m)^targetSdkVersion:'([^']+)'\s*$", badging) == ['33'], 'apk_badging_mismatch')
    lines, nodes, attrs = round_common.parse_xmltree_elements(
        tree, dup_reason='apk_manifest_duplicate_attribute', require_fn=common.require)
    common.require([kind for _, kind in nodes] == ['manifest', 'uses-sdk', 'application', 'activity', 'instrumentation'],
                   'apk_manifest_elements_mismatch')
    indent = lambda index: len(lines[index]) - len(lines[index].lstrip())
    common.require(indent(nodes[0][0]) < indent(nodes[1][0]) == indent(nodes[2][0]) == indent(nodes[4][0]) and
                   indent(nodes[3][0]) > indent(nodes[2][0]) and
                   re.findall(r'(?m)^\s*A: package="([^\"]+)"', tree) == [PACKAGE], 'apk_manifest_hierarchy_mismatch')
    manifest, sdk, app, activity, instr = (attrs(nodes[i][0]) for i in (0, 1, 2, 3, 4))
    text = lambda actual, expected: re.match(r'^"' + re.escape(expected) + r'"(?:\s|$)', actual or '') is not None
    common.require(set(manifest) <= {'compileSdkVersion', 'compileSdkVersionCodename'} and
                   sdk == {'minSdkVersion': '27', 'targetSdkVersion': '33'} and
                   set(app) == {'label', 'debuggable', 'allowBackup'} and
                   app['debuggable'] == 'true' and app['allowBackup'] == 'false' and
                   set(activity) == {'name', 'exported', 'permission'} and
                   text(activity['name'], ACTIVITY) and activity['exported'] == 'true' and
                   text(activity['permission'], 'android.permission.DUMP') and
                   set(instr) == {'name', 'targetPackage', 'functionalTest'} and
                   text(instr['name'], INSTRUMENT) and text(instr['targetPackage'], PACKAGE) and
                   instr['functionalTest'] == 'true', 'apk_manifest_contract_mismatch')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    base.add_common_probe_args(parser)
    args = parser.parse_args()
    common.require(re.fullmatch(r'\d+(?:\.\d+)*', args.build_tools) and
                   re.fullmatch(r'android-\d+(?:\.\d+)?', args.platform), 'sdk_version_invalid')
    out = common.fresh_work_directory(args.out_dir, common.workspace_directory('build'))
    candidate = args.candidate_zip.resolve(strict=True)
    evidence = args.candidate_evidence.resolve(strict=True) if args.candidate_evidence is not None else None
    common.require(candidate.is_file() and candidate.is_relative_to(ROOT) and
                   (evidence is None or (evidence.is_file() and evidence.is_relative_to(ROOT))),
                   'candidate_inputs_outside_workspace')
    tools = tool_paths(args)
    common.require(all(path.is_file() for path in tools.values()), 'required_tool_missing')
    sources = {name: common.safe_file(ROOT, name) for name in SOURCES}
    source_ids = {name: common.file_identity(path) for name, path in sources.items()}
    tool_ids = {name: common.file_identity(path) for name, path in tools.items()}
    record, candidate_bytes, evidence_bytes, aar, sdk, classes, rules, core, jni = base.candidate_inputs(
        candidate, evidence, args.abi, expected_sha256=args.candidate_sha256)
    common.require(record['android']['profiles'][args.abi]['jni_native_declaration_count'] == EXPECTED_JNI_COUNT,
                   'candidate_jni_count_mismatch')

    def post_dex(_run, _dex_file, dumped, _mapping_bytes):
        for owner in (INSTRUMENT, ACTIVITY):
            common.require(dumped.count("Class descriptor  : 'L" + owner.replace('.', '/') + ";'") == 1,
                           'probe_class_missing')

    built = base.run_r8_probe_pipeline(
        args=args, out=out, tools=tools, tool_ids=tool_ids,
        candidate=candidate, evidence=evidence, candidate_bytes=candidate_bytes, evidence_bytes=evidence_bytes,
        aar=aar, sdk=sdk, classes=classes, rules=rules, core=core, jni=jni,
        manifest_source=sources[SOURCES[0]], java_sources=tuple(sources[name] for name in SOURCES[1:6]),
        keep_classes=(INSTRUMENT, ACTIVITY), key_alias='stabilityprobe',
        key_dname='CN=MeguvizMemory Stability Probe,O=MeguvizMemory',
        apk_filename='Managed-Stability-Probe.apk', native_parser=native_declarations,
        verify_apk_manifest=verify_manifest,
        verify_sources_unchanged=lambda: all(common.file_identity(path) == source_ids[name] for name, path in sources.items()),
        expected_jni_count=EXPECTED_JNI_COUNT, jni_count_error='jni_count_invalid',
        post_dex=post_dex, include_failure_reason=False,
        verify_shrink_fn=verify_shrink_usage,
    )
    apk = built['apk']
    receipt = {'schema_version': 1, 'state': 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION',
               'scope': 'ISOLATED_STABILITY_DIAGNOSTIC_NOT_PRODUCTION_APK', 'device_executed': False,
               'stability_qualified': False, 'performance_qualified': False, 'abi': args.abi,
               'package_name': PACKAGE, 'instrumentation': INSTRUMENT, 'activity': ACTIVITY,
               'apk_sha256': base.digest(apk.read_bytes()), 'apk_bytes': apk.stat().st_size,
               'certificate_sha256': built['certs'][0].lower(), 'candidate_sha256': base.digest(candidate_bytes),
               'candidate_source_commit': record['source_commit'], 'signing': 'PRIVATE_DIAGNOSTIC_ONLY',
               'inputs': {'aar_sha256': base.digest(aar), 'sdk_sha256': base.digest(sdk), 'shared_core_sha256': base.digest(core),
                          'shared_jni_sha256': base.digest(jni), 'classes_jar_sha256': base.digest(classes)},
               'source_identities': source_ids, 'tools': tool_ids,
               'r8_evidence': {'dex_sha256': base.digest(built['dex_file'].read_bytes()),
                               'native_method_count': len(built['expected_exports']),
                               'managed_native_signatures_retained': True, 'shrink_witness_removed': True},
               'apk_manifest_readback': 'PASS_PACKAGE_ACTIVITY_DUMP_INSTRUMENTATION_TARGET_AND_SDK',
               'operations': built['operations'],
               'limits': ['No device, ART, real system pressure, stability or performance qualification.',
                          'Hashes are not signed source provenance.', 'Private key and raw logs remain in ignored build directory.']}
    with (out / 'receipt.json').open('xb') as stream:
        stream.write(common.json_bytes(receipt))
    built['status'].write_bytes(common.json_bytes({'state': receipt['state'], 'device_executed': False}))
    print(common.json_bytes({'state': receipt['state'], 'abi': args.abi, 'apk_sha256': receipt['apk_sha256']}).decode('utf-8'), end='')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except Exception:
        sys.stderr.write('{"state":"FAILED","device_executed":false}\n')
        raise SystemExit(1)
