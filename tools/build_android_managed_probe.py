#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Build an isolated R8 managed-domain diagnostic APK; never invokes ADB.

The APK and its fresh diagnostic key stay in build/. Its input libraries are
read from an identified Android engineering candidate, not rebuilt here.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re

import _android_probe_common as probe_common
import android_managed_round as managed_round
import build_android_candidate as common

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = 'io.github.jichuo1.meguviz.memory.managedprobe'
INSTRUMENT = 'io.github.jichuo1.meguviz.memory.android.ManagedInstrumentation'
WITNESS = probe_common.WITNESS
JAVA_PACKAGE = probe_common.JAVA_PACKAGE
NATIVE_CLASSES = probe_common.NATIVE_CLASSES
MAX_MEMBER = probe_common.MAX_MEMBER
MAX_CANDIDATE = probe_common.MAX_CANDIDATE
MAX_EVIDENCE = probe_common.MAX_EVIDENCE

digest = probe_common.digest
bounded_file = probe_common.bounded_file
native_descriptors = probe_common.native_descriptors
validate_dex = probe_common.validate_dex


def read_unique(archive, name):
    return probe_common.read_unique(archive, name, max_member=MAX_MEMBER)


def candidate_inputs(candidate, evidence=None, abi='arm64-v8a', *, expected_sha256=None):
    return probe_common.candidate_inputs(
        candidate, evidence, abi, expected_sha256=expected_sha256,
        bounded_reader=bounded_file, unique_reader=read_unique,
    )


def diagnostic_key_input(path, build):
    if path is None:
        return None
    selected = path.resolve(strict=True)
    common.require(selected.is_relative_to(build.resolve()) and selected.is_file() and
                   not path.is_symlink(), 'diagnostic_key_must_remain_private_build_file')
    bounded_file(selected, MAX_EVIDENCE)
    return selected


def validate_copy_calls(dumped):
    descriptor = 'L' + INSTRUMENT.replace('.', '/') + ';'
    blocks = re.split(r'(?m)^Class #\d+\s+-\s*$', dumped)
    found = [block for block in blocks if "Class descriptor  : '" + descriptor + "'" in block]
    common.require(len(found) == 1 and len(re.findall(r'invoke-[^\n]*\.copyTo:', found[0])) >= 3,
                   'copy_to_instrumentation_calls_missing')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    probe_common.add_common_probe_args(parser)
    parser.add_argument('--diagnostic-keystore', type=Path,
                        help='Optional existing private build/ managedprobe key; no uninstall or data clearing')
    args = parser.parse_args()
    common.require(re.fullmatch(r'\d+(?:\.\d+)*', args.build_tools) and
                   re.fullmatch(r'android-\d+(?:\.\d+)?', args.platform), 'sdk_version_invalid')
    build = common.workspace_directory('build')
    out = common.fresh_work_directory(args.out_dir, build)
    existing_key = diagnostic_key_input(args.diagnostic_keystore, build)
    existing_key_id = common.file_identity(existing_key) if existing_key is not None else None
    candidate = args.candidate_zip.resolve(strict=True)
    evidence = args.candidate_evidence.resolve(strict=True) if args.candidate_evidence is not None else None
    common.require(candidate.is_file() and candidate.is_relative_to(ROOT) and
                   (evidence is None or (evidence.is_file() and evidence.is_relative_to(ROOT))),
                   'candidate_inputs_outside_workspace')
    tools = probe_common.tool_paths(args)
    common.require(all(p.is_file() for p in tools.values()), 'required_tool_missing')
    common.require(managed_round.PACKAGE == PACKAGE and managed_round.INSTRUMENT == INSTRUMENT,
                   'probe_protocol_identity_mismatch')
    sources = [ROOT / 'tests/android_managed/AndroidManifest.xml',
               ROOT / 'tests/android_managed/ManagedInstrumentation.java',
               ROOT / 'tests/android_managed/ManagedShrinkWitness.java', Path(__file__).resolve(),
               ROOT / 'tools/_android_probe_common.py', ROOT / 'tools/_android_round_common.py',
               ROOT / 'tools/android_managed_round.py', ROOT / 'tools/build_android_candidate.py',
               ROOT / 'tools/package_feature_preview.py', ROOT / 'tools/source_lock.py']
    common.require(all(p.is_file() and not p.is_symlink() for p in sources), 'probe_source_missing')
    tool_ids = {name: common.file_identity(path) for name, path in tools.items()}
    source_ids = {path.name: common.file_identity(path)['sha256'] for path in sources}
    record, candidate_bytes, evidence_bytes, aar, sdk, classes, rules, core, jni = candidate_inputs(
        candidate, evidence, args.abi, expected_sha256=args.candidate_sha256)

    def post_javap(native_expected):
        common.require(native_expected[JAVA_PACKAGE + 'NativeMemoryLease'].get('nativeTransfer') == '(JJJJI)I',
                       'copy_to_native_declaration_missing')

    def post_dex(run, dex_file, dumped, _mapping_bytes):
        code_dump = run([tools['dexdump'], '-d', dex_file], 'dexdump-copy-calls')
        validate_copy_calls(code_dump)
        common.require("Class descriptor  : 'L" + INSTRUMENT.replace('.', '/') + ";'" in dumped,
                       'instrumentation_not_retained')

    def verify_apk_manifest(tree, badging, abi):
        common.require(re.findall(r"(?m)^package: name='([^']+)'", badging) == [PACKAGE] and
                       re.findall(r"(?m)^native-code: '([^']+)'\s*$", badging) == [abi],
                       'apk_package_or_abi_mismatch')
        managed_round.verify_manifest_tree(tree)

    built = probe_common.run_r8_probe_pipeline(
        args=args, out=out, tools=tools, tool_ids=tool_ids,
        candidate=candidate, evidence=evidence, candidate_bytes=candidate_bytes, evidence_bytes=evidence_bytes,
        aar=aar, sdk=sdk, classes=classes, rules=rules, core=core, jni=jni,
        manifest_source=sources[0], java_sources=(sources[1], sources[2]),
        keep_classes=(INSTRUMENT,), key_alias='managedprobe',
        key_dname='CN=MeguvizMemory Managed Probe,O=MeguvizMemory',
        apk_filename='Managed-Probe.apk', native_parser=native_descriptors,
        verify_apk_manifest=verify_apk_manifest,
        verify_sources_unchanged=lambda: all(common.file_identity(path)['sha256'] == source_ids[path.name] for path in sources),
        existing_key=existing_key, existing_key_id=existing_key_id,
        post_javap=post_javap, post_dex=post_dex,
        read_unique_fn=read_unique, bounded_file_fn=bounded_file, validate_dex_fn=validate_dex,
    )
    apk = built['apk']
    receipt = {'schema_version': 1, 'state': 'PASS_R8_BUILD_ONLY_NOT_DEVICE_EXECUTION',
               'scope': 'ISOLATED_MANAGED_DIAGNOSTIC_NOT_PRODUCTION_APK', 'device_executed': False,
               'package_name': PACKAGE, 'instrumentation': INSTRUMENT, 'abi': args.abi,
               'probe_scopes': list(managed_round.PROBE_SCOPES), 'diagnostic_key_reused': existing_key is not None,
               'apk_sha256': digest(apk.read_bytes()), 'apk_bytes': apk.stat().st_size,
               'certificate_sha256': built['certs'][0].lower(), 'candidate_sha256': digest(candidate_bytes),
               'candidate_source_commit': record['source_commit'], 'signing': 'PRIVATE_DIAGNOSTIC_ONLY',
               'inputs': {'aar_sha256': digest(aar), 'shared_core_sha256': digest(core),
                          'shared_jni_sha256': digest(jni), 'classes_jar_sha256': digest(classes)},
               'source_sha256': source_ids, 'tools': tool_ids,
               'r8_evidence': {'dex_sha256': digest(built['dex_file'].read_bytes()), 'instrumentation_retained': True,
                               'managed_native_signatures_retained': True,
                               'native_method_count': len(built['expected_exports']),
                               'copy_to_native_signature': '(JJJJI)I', 'copy_to_calls_retained': True,
                               'shrink_witness_removed': True, 'device_execution': 'NOT_RUN'},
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
