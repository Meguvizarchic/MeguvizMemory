#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Build an isolated R8 native-pressure diagnostic APK; never invokes ADB.

The APK and its fresh diagnostic key stay in build/. Its input libraries are
read from an identified Android engineering candidate, not rebuilt here.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re

import _android_probe_common as base
import _android_round_common as round_common
import build_android_candidate as common

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = 'io.github.jichuo1.meguviz.memory.nativepressureprobe'
INSTRUMENT = 'io.github.jichuo1.meguviz.memory.android.NativePressureCloseInstrumentation'
WITNESS = base.WITNESS
JAVA_PACKAGE = base.JAVA_PACKAGE
NATIVE_CLASSES = base.NATIVE_CLASSES
EXPECTED_JNI_COUNT = base.EXPECTED_JNI_COUNT
MAX_MEMBER = base.MAX_MEMBER
MAX_CANDIDATE = base.MAX_CANDIDATE
MAX_EVIDENCE = base.MAX_EVIDENCE

digest = base.digest
bounded_file = base.bounded_file
read_unique = base.read_unique
candidate_inputs = base.candidate_inputs
validate_dex = base.validate_dex


def native_descriptors(output):
    """Reject native declarations the known private-static parser cannot cover."""
    return base.native_descriptors(output, strict_all_native=True)


def verify_shrink_usage(data):
    """Require the diagnostic witness to have actually been removed by R8."""
    base.verify_shrink_usage(data, witness=WITNESS)


def verify_manifest_tree(tree):
    """Require only the dedicated package and its one instrumentation."""
    lines, nodes, attrs = round_common.parse_xmltree_elements(
        tree, dup_reason='apk_manifest_duplicate_attribute', require_fn=common.require)
    common.require([kind for _, kind in nodes] == ['manifest', 'uses-sdk', 'application', 'instrumentation'],
                   'apk_manifest_elements_mismatch')
    indent = lambda index: len(lines[index]) - len(lines[index].lstrip())
    common.require(indent(nodes[0][0]) < indent(nodes[1][0]) == indent(nodes[2][0]) == indent(nodes[3][0]) and
                   re.findall(r'(?m)^\s*A: package="([^\"]+)"', tree) == [PACKAGE],
                   'apk_manifest_hierarchy_or_package_mismatch')
    manifest, sdk, application, instrument = (attrs(nodes[i][0]) for i in range(4))
    text = lambda actual, expected: re.match(r'^"' + re.escape(expected) + r'"(?:\s|$)', actual or '') is not None
    common.require(set(manifest) <= {'compileSdkVersion', 'compileSdkVersionCodename'} and
                   sdk == {'minSdkVersion': '27', 'targetSdkVersion': '33'} and
                   set(application) == {'label', 'debuggable', 'allowBackup'} and
                   application['debuggable'] == 'true' and application['allowBackup'] == 'false' and
                   set(instrument) == {'name', 'targetPackage', 'functionalTest'} and
                   text(instrument['name'], INSTRUMENT) and text(instrument['targetPackage'], PACKAGE) and
                   instrument['functionalTest'] == 'true', 'apk_manifest_contract_mismatch')


def verify_callback(mapping, dumped):
    """Check the exact JNI GetMethodID callback in both R8 mapping and DEX."""
    owner = JAVA_PACKAGE + 'NativePressureBackend'
    header = owner + ' -> ' + owner + ':'
    lines = mapping.replace('\r\n', '\n').splitlines()
    matches = [i for i, line in enumerate(lines) if line == header]
    common.require(len(matches) == 1, 'callback_owner_mapping_missing')
    members = []
    for line in lines[matches[0] + 1:]:
        if line and not line[0].isspace() and not line.startswith('#'):
            break
        members.append(line)
    common.require(sum(re.search(r'\bvoid onNativeClosed\(int\)(?::[0-9]+)* -> onNativeClosed$', line) is not None
                       for line in members) == 1, 'callback_mapping_missing')
    descriptor = 'L' + owner.replace('.', '/') + ';'
    blocks = re.split(r'(?m)^Class #\d+\s+-\s*$', dumped)
    found = [block for block in blocks if "Class descriptor  : '" + descriptor + "'" in block]
    common.require(len(found) == 1, 'callback_dex_owner_missing')
    method = (r"(?ms)^\s*#\d+\s+:\s+\(in\s+" + re.escape(descriptor) +
              r"\)\s*\n\s*name\s*:\s*'onNativeClosed'\s*\n\s*type\s*:\s*'\(I\)V'"
              r"\s*\n\s*access\s*:\s*[^\n]*\bPRIVATE\b")
    common.require(len(re.findall(method, found[0])) == 1, 'callback_dex_signature_missing')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    base.add_common_probe_args(parser)
    args = parser.parse_args()
    common.require(re.fullmatch(r'\d+(?:\.\d+)*', args.build_tools) and
                   re.fullmatch(r'android-\d+(?:\.\d+)?', args.platform), 'sdk_version_invalid')
    build = common.workspace_directory('build')
    out = common.fresh_work_directory(args.out_dir, build)
    candidate = args.candidate_zip.resolve(strict=True)
    evidence = args.candidate_evidence.resolve(strict=True) if args.candidate_evidence is not None else None
    common.require(candidate.is_file() and candidate.is_relative_to(ROOT) and
                   (evidence is None or (evidence.is_file() and evidence.is_relative_to(ROOT))),
                   'candidate_inputs_outside_workspace')
    tools = base.tool_paths(args)
    common.require(all(p.is_file() for p in tools.values()), 'required_tool_missing')
    sources = [ROOT / 'tests/android_native_pressure_device/AndroidManifest.xml',
               ROOT / 'tests/android_native_pressure_device/NativePressureCloseInstrumentation.java',
               ROOT / 'tests/android_managed/ManagedShrinkWitness.java', Path(__file__).resolve(),
               ROOT / 'tools/_android_probe_common.py', ROOT / 'tools/_android_round_common.py',
               ROOT / 'tools/build_android_candidate.py',
               ROOT / 'tools/package_feature_preview.py', ROOT / 'tools/source_lock.py']
    common.require(all(p.is_file() and not p.is_symlink() for p in sources), 'probe_source_missing')
    common.require(len({path.name for path in sources}) == len(sources), 'duplicate_probe_source_name')
    tool_ids = {name: common.file_identity(path) for name, path in tools.items()}
    source_ids = {path.name: common.file_identity(path)['sha256'] for path in sources}
    record, candidate_bytes, evidence_bytes, aar, sdk, classes, rules, core, jni = candidate_inputs(
        candidate, evidence, args.abi, expected_sha256=args.candidate_sha256)

    def post_dex(_run, _dex_file, dumped, mapping_bytes):
        verify_callback(mapping_bytes.decode('utf-8'), dumped)
        common.require("Class descriptor  : 'L" + INSTRUMENT.replace('.', '/') + ";'" in dumped,
                       'instrumentation_not_retained')

    def verify_apk_manifest(tree, badging, abi):
        common.require(re.findall(r"(?m)^package: name='([^']+)'", badging) == [PACKAGE] and
                       re.findall(r"(?m)^native-code: '([^']+)'\s*$", badging) == [abi] and
                       re.findall(r"(?m)^minSdkVersion:'([^']+)'\s*$", badging) == ['27'] and
                       re.findall(r"(?m)^targetSdkVersion:'([^']+)'\s*$", badging) == ['33'],
                       'apk_package_or_abi_mismatch')
        verify_manifest_tree(tree)

    built = base.run_r8_probe_pipeline(
        args=args, out=out, tools=tools, tool_ids=tool_ids,
        candidate=candidate, evidence=evidence, candidate_bytes=candidate_bytes, evidence_bytes=evidence_bytes,
        aar=aar, sdk=sdk, classes=classes, rules=rules, core=core, jni=jni,
        manifest_source=sources[0], java_sources=(sources[1], sources[2]),
        keep_classes=(INSTRUMENT,), key_alias='nativepressureprobe',
        key_dname='CN=MeguvizMemory Native Pressure Probe,O=MeguvizMemory',
        apk_filename='Native-Pressure-Probe.apk', native_parser=native_descriptors,
        verify_apk_manifest=verify_apk_manifest,
        verify_sources_unchanged=lambda: all(common.file_identity(path)['sha256'] == source_ids[path.name] for path in sources),
        expected_jni_count=EXPECTED_JNI_COUNT, jni_count_error='jni_native_count_mismatch',
        post_dex=post_dex, check_apk_meta_inf=True, verify_shrink_fn=verify_shrink_usage,
    )
    apk = built['apk']
    receipt = {'schema_version': 1, 'state': 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION',
               'scope': 'ISOLATED_NATIVE_PRESSURE_DIAGNOSTIC_NOT_PRODUCTION_APK', 'device_executed': False,
               'package_name': PACKAGE, 'instrumentation': INSTRUMENT, 'abi': args.abi,
               'apk_sha256': digest(apk.read_bytes()), 'apk_bytes': apk.stat().st_size,
               'certificate_sha256': built['certs'][0].lower(), 'candidate_sha256': digest(candidate_bytes),
               'candidate_source_commit': record['source_commit'], 'signing': 'PRIVATE_DIAGNOSTIC_ONLY',
               'inputs': {'aar_sha256': digest(aar), 'shared_core_sha256': digest(core),
                          'shared_jni_sha256': digest(jni), 'classes_jar_sha256': digest(classes)},
               'source_sha256': source_ids, 'tools': tool_ids,
               'r8_evidence': {'dex_sha256': digest(built['dex_file'].read_bytes()),
                               'mapping_sha256': digest(built['mapping_bytes']),
                               'usage_sha256': digest(built['usage_bytes']),
                               'instrumentation_retained': True,
                               'managed_native_signatures_retained': True,
                               'native_method_count': len(built['expected_exports']),
                               'shrink_witness_removed': True, 'callback_retained': True,
                               'device_execution': 'NOT_RUN'},
               'apk_manifest_readback': 'PASS_PACKAGE_INSTRUMENTATION_TARGET_AND_SDK',
               'operations': built['operations'],
               'limits': ['Diagnostic R8 build does not prove ART, physical-device, real pressure or performance behavior.',
                          'Source and file hashes are not signed build provenance.',
                          'The diagnostic key and raw logs remain in the ignored build directory.']}
    with (out / 'receipt.json').open('xb') as stream:
        stream.write(common.json_bytes(receipt))
    built['status'].write_bytes(common.json_bytes({'state': receipt['state'], 'device_executed': False}))
    print(json.dumps({'state': receipt['state'], 'abi': args.abi, 'apk_sha256': receipt['apk_sha256']}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
