# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Shared flat helpers for R8 Android diagnostic probe builders.

Supports both legacy --candidate-evidence JSON files and direct MANIFEST.json
verification inside an engineering candidate ZIP produced by
build_android_candidate.py.
"""
from __future__ import annotations

import hashlib
import io
import os
from pathlib import Path
import re
import sys
import zipfile

import _android_round_common as round_common
import build_android_candidate as common

ROOT = Path(__file__).resolve().parents[1]
JAVA_PACKAGE = 'io.github.jichuo1.meguviz.memory.android.'
NATIVE_CLASSES = ('NativeMemoryLease', 'NativePressureBackend', 'ManagedMemoryDomain')
WITNESS = 'io.github.jichuo1.meguviz.memory.android.ManagedShrinkWitness'
SUPPORTED_ABIS = ('arm64-v8a', 'armeabi-v7a', 'x86_64')
DEFAULT_BUILD_TOOLS = '37.0.0'
DEFAULT_PLATFORM = 'android-37.2'
EXPECTED_JNI_COUNT = 39
MAX_MEMBER = 64 * 1024 * 1024
MAX_CANDIDATE = 256 * 1024 * 1024
MAX_EVIDENCE = 1024 * 1024


def digest(data):
    return hashlib.sha256(data).hexdigest()


def bounded_file(path, maximum):
    with Path(path).open('rb') as stream:
        data = stream.read(maximum + 1)
        common.require(len(data) <= maximum and stream.read(1) == b'', 'input_file_limit')
        return data


def read_unique(archive, name, max_member=MAX_MEMBER):
    names = archive.namelist()
    common.require(len(names) == len(set(names)) and names.count(name) == 1, 'archive_member_missing_or_duplicate')
    info = archive.getinfo(name)
    common.require(info.file_size <= max_member and not info.is_dir(), 'archive_member_invalid')
    return archive.read(info)


def candidate_inputs(
    candidate, evidence, abi, *, expected_sha256=None, bounded_reader=None, unique_reader=None,
):
    reader = bounded_file if bounded_reader is None else bounded_reader
    read_member = read_unique if unique_reader is None else unique_reader
    common.require(abi in SUPPORTED_ABIS, 'unsupported_abi')
    candidate_bytes = reader(candidate, MAX_CANDIDATE)
    cand_sha = digest(candidate_bytes)
    if expected_sha256 is not None:
        common.require(re.fullmatch(r'[0-9a-f]{64}', expected_sha256) is not None and
                       cand_sha == expected_sha256, 'candidate_identity_mismatch')
    if evidence is not None:
        evidence_bytes = reader(evidence, MAX_EVIDENCE)
        record = round_common.unique_json(evidence_bytes.decode('utf-8-sig'))
        common.require(record.get('state') == 'PASS_SCOPED_ENGINEERING_CANDIDATES' and
                       record.get('android', {}).get('sha256') == cand_sha, 'candidate_identity_mismatch')
        profile = record['android']['profiles'][abi]
        with zipfile.ZipFile(io.BytesIO(candidate_bytes)) as outer:
            aar = read_member(outer, 'android/' + abi + '/MeguvizMemory.aar')
            sdk = read_member(outer, 'android/' + abi + '/MeguvizMemory-sdk.zip')
            source = round_common.unique_json(read_member(outer, 'SOURCE.json').decode('utf-8'))
        common.require(digest(aar) == profile['aar_sha256'] and digest(sdk) == profile['sdk_sha256'],
                       'candidate_member_mismatch')
        common.require(isinstance(record.get('source_commit'), str) and
                       re.fullmatch(r'[0-9a-f]{40}', record['source_commit']) is not None and
                       source.get('source_lock_sha256') == record.get('source_lock_sha256') and
                       source.get('local_source_set_sha256') == record.get('source_set_sha256') and
                       source.get('local_source_count') == record.get('source_record_count'),
                       'candidate_source_identity_mismatch')
    else:
        evidence_bytes = None
        with zipfile.ZipFile(io.BytesIO(candidate_bytes)) as outer:
            aar = read_member(outer, 'android/' + abi + '/MeguvizMemory.aar')
            sdk = read_member(outer, 'android/' + abi + '/MeguvizMemory-sdk.zip')
            source = round_common.unique_json(read_member(outer, 'SOURCE.json').decode('utf-8'))
            manifest = round_common.unique_json(read_member(outer, 'MANIFEST.json').decode('utf-8'))
        common.require(isinstance(manifest, dict) and manifest.get('schema_version') == 1 and
                       manifest.get('state') == 'SCOPED_ENGINEERING_CANDIDATE_STATIC_ONLY',
                       'candidate_manifest_invalid')
        common.require(manifest.get('source') == source, 'candidate_source_identity_mismatch')
        profiles = manifest.get('profiles')
        common.require(isinstance(profiles, dict) and abi in profiles, 'candidate_profile_missing')
        profile = profiles[abi]
        common.require(isinstance(profile, dict) and
                       profile.get('aar', {}).get('sha256') == digest(aar) and
                       profile.get('sdk', {}).get('sha256') == digest(sdk), 'candidate_member_mismatch')
        source_commit = manifest.get('source_commit')
        if source_commit is not None:
            common.require(isinstance(source_commit, str) and re.fullmatch(r'[0-9a-f]{40}', source_commit) is not None,
                           'candidate_source_identity_mismatch')
        record = {
            'state': manifest['state'],
            'source_commit': source_commit,
            'source_lock_sha256': source.get('source_lock_sha256'),
            'source_set_sha256': source.get('local_source_set_sha256'),
            'source_record_count': source.get('local_source_count'),
            'android': {
                'sha256': cand_sha,
                'profiles': {
                    abi: {
                        'aar_sha256': digest(aar),
                        'sdk_sha256': digest(sdk),
                        'jni_native_declaration_count': profile.get('jni_native_declaration_count'),
                    },
                },
            },
        }
    with zipfile.ZipFile(io.BytesIO(aar)) as archive:
        expected = {'AndroidManifest.xml', 'R.txt', 'classes.jar', 'proguard.txt', 'META-INF/NOTICE-LLVM.txt',
                    'META-INF/LICENSE', 'META-INF/LICENSE-APACHENC', 'META-INF/NOTICE',
                    'jni/' + abi + '/libmgmem.so', 'jni/' + abi + '/libmgmem_pressure_jni.so'}
        common.require(set(archive.namelist()) == expected and len(archive.namelist()) == len(expected), 'aar_closure_invalid')
        classes = read_member(archive, 'classes.jar')
        rules = read_member(archive, 'proguard.txt')
        core = read_member(archive, 'jni/' + abi + '/libmgmem.so')
        jni = read_member(archive, 'jni/' + abi + '/libmgmem_pressure_jni.so')
    with zipfile.ZipFile(io.BytesIO(sdk)) as archive:
        common.require(read_member(archive, 'lib/libmgmem.so') == core and
                       read_member(archive, 'lib/libmgmem_pressure_jni.so') == jni, 'sdk_aar_library_mismatch')
    common.elf_parts(core, abi)
    common.elf_parts(jni, abi)
    common.validate_keep_rules(rules)
    records = source.get('local_source_records')
    common.require(isinstance(records, dict), 'candidate_source_records_missing')
    # The AAR is from a prior frozen source snapshot. Only these current source
    # files are used to derive JNI signatures; require exact candidate bytes.
    for klass in NATIVE_CLASSES:
        name = common.JAVA_BASE + klass + '.java'
        path = common.safe_file(ROOT, name)
        common.require(records.get(name) == common.file_identity(path), 'candidate_java_source_drift')
    return record, candidate_bytes, evidence_bytes, aar, sdk, classes, rules, core, jni


def native_descriptors(javap_output, *, strict_all_native=False):
    pattern = (r'(?m)^\s*private\s+static\s+native\s+[^\n;]+?\s+(\w+)\([^\n]*\);\s*\r?\n'
               r'\s*descriptor:\s*(\S+)')
    pairs = re.findall(pattern, javap_output)
    common.require(pairs and len({name for name, _ in pairs}) == len(pairs), 'javap_native_declarations_invalid')
    found = dict(pairs)
    if strict_all_native:
        declarations = re.findall(r'(?m)^\s*[^\n]*\bnative\b[^\n]*\);\s*$', javap_output)
        common.require(len(declarations) == len(found), 'unrecognized_jni_declaration')
    return found


def validate_dex(dumped, expected, *, witness=WITNESS):
    blocks = re.split(r'(?m)^Class #\d+\s+-\s*$', dumped)
    for owner, methods in expected.items():
        descriptor = 'L' + owner.replace('.', '/') + ';'
        found = [block for block in blocks if "Class descriptor  : '" + descriptor + "'" in block]
        common.require(len(found) == 1, 'dex_native_class_missing')
        for name, signature in methods.items():
            method = (r"(?ms)^\s*#\d+\s+:\s+\(in\s+" + re.escape(descriptor) +
                      r"\)\s*\n\s*name\s*:\s*'" + re.escape(name) +
                      r"'\s*\n\s*type\s*:\s*'" + re.escape(signature) +
                      r"'\s*\n\s*access\s*:\s*[^\n]*\bNATIVE\b")
            common.require(re.search(method, found[0]) is not None, 'dex_native_signature_missing')
    witness_descriptor = 'L' + witness.replace('.', '/') + ';'
    common.require("Class descriptor  : '" + witness_descriptor + "'" not in dumped, 'shrink_witness_remains')


def verify_shrink_usage(data, *, witness=WITNESS):
    text = data.decode('utf-8').replace('\r\n', '\n') if isinstance(data, bytes) else data.replace('\r\n', '\n')
    common.require(re.search(r'(?m)^' + re.escape(witness) + r'(?::.*)?$', text) is not None, 'shrink_witness_not_removed')


def tool_paths(args):
    suffix = '.exe' if os.name == 'nt' else ''
    sdktools = args.android_sdk / 'build-tools' / args.build_tools
    jdk = args.java_home / 'bin'
    host = 'windows-x86_64' if suffix else ('darwin-x86_64' if sys.platform == 'darwin' else 'linux-x86_64')
    llvm = args.ndk / 'toolchains/llvm/prebuilt' / host / 'bin'
    return {'java': jdk / ('java' + suffix), 'javac': jdk / ('javac' + suffix),
            'javap': jdk / ('javap' + suffix), 'jar': jdk / ('jar' + suffix),
            'keytool': jdk / ('keytool' + suffix), 'aapt2': sdktools / ('aapt2' + suffix),
            'zipalign': sdktools / ('zipalign' + suffix), 'dexdump': sdktools / ('dexdump' + suffix),
            'r8': sdktools / 'lib/d8.jar', 'apksigner': sdktools / 'lib/apksigner.jar',
            'android_jar': args.android_sdk / 'platforms' / args.platform / 'android.jar',
            'readelf': llvm / ('llvm-readelf' + suffix)}


def add_common_probe_args(parser):
    for name in ('candidate-zip', 'android-sdk', 'java-home', 'ndk', 'out-dir'):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--candidate-evidence', type=Path, default=None,
                        help='Optional legacy PASS_SCOPED_ENGINEERING_CANDIDATES JSON; omit to verify candidate ZIP MANIFEST.json directly')
    parser.add_argument('--candidate-sha256', default=None,
                        help='Optional expected 64-hex SHA-256 of --candidate-zip')
    parser.add_argument('--abi', choices=SUPPORTED_ABIS, required=True)
    parser.add_argument('--build-tools', default=DEFAULT_BUILD_TOOLS)
    parser.add_argument('--platform', default=DEFAULT_PLATFORM)


def run_r8_probe_pipeline(
    *,
    args,
    out,
    tools,
    tool_ids,
    candidate,
    evidence,
    candidate_bytes,
    evidence_bytes,
    aar,
    sdk,
    classes,
    rules,
    core,
    jni,
    manifest_source,
    java_sources,
    keep_classes,
    key_alias,
    key_dname,
    apk_filename,
    native_parser,
    verify_apk_manifest,
    verify_sources_unchanged,
    existing_key=None,
    existing_key_id=None,
    expected_jni_count=None,
    jni_count_error='jni_count_invalid',
    post_javap=None,
    post_dex=None,
    check_apk_meta_inf=False,
    include_failure_reason=True,
    read_unique_fn=read_unique,
    bounded_file_fn=bounded_file,
    validate_dex_fn=validate_dex,
    verify_shrink_fn=verify_shrink_usage,
    witness=WITNESS,
):
    out.mkdir(parents=True, exist_ok=False)
    operations = []
    status = out / 'STATUS.json'
    status.write_bytes(common.json_bytes({'state': 'RUNNING', 'device_executed': False}))
    try:
        inputs = out / 'inputs'
        inputs.mkdir()
        for name, data in (('MeguvizMemory.aar', aar), ('MeguvizMemory-sdk.zip', sdk), ('classes.jar', classes),
                           ('proguard.txt', rules), ('libmgmem.so', core), ('libmgmem_pressure_jni.so', jni)):
            with (inputs / name).open('xb') as stream:
                stream.write(data)
        run = lambda command, label: common.run_tool(command, out, operations, label)
        native_expected = {}
        for klass in NATIVE_CLASSES:
            owner = JAVA_PACKAGE + klass
            output = run([tools['javap'], '-private', '-s', '-classpath', inputs / 'classes.jar', owner], 'javap-' + klass)
            native_expected[owner] = native_parser(output)
        if post_javap is not None:
            post_javap(native_expected)
        symbols = run([tools['readelf'], '--dyn-syms', '--wide', inputs / 'libmgmem_pressure_jni.so'], 'jni-symbols')
        expected_exports = {common.JAVA_PREFIX + klass + '_' + method
                            for klass in NATIVE_CLASSES for method in native_expected[JAVA_PACKAGE + klass]}
        if expected_jni_count is not None:
            common.require(len(expected_exports) == expected_jni_count, jni_count_error)
        common.validate_jni_symbols(symbols, expected_exports)
        compiled = out / 'classes'
        compiled.mkdir()
        run([tools['javac'], '--release', '8', '-classpath',
             str(tools['android_jar']) + os.pathsep + str(inputs / 'classes.jar'),
             '-d', compiled, *java_sources], 'javac-probe')
        probe_jar = out / 'probe.jar'
        run([tools['jar'], '--create', '--file', probe_jar, '-C', compiled, '.'], 'jar-probe')
        with zipfile.ZipFile(probe_jar) as archive:
            read_unique_fn(archive, witness.replace('.', '/') + '.class')
        dex = out / 'dex'
        dex.mkdir()
        config = out / 'probe-r8.pro'
        usage = out / 'r8-usage.txt'
        mapping = out / 'r8-mapping.txt'
        keep_lines = ''.join('-keep class ' + cls + ' { *; }\n' for cls in keep_classes)
        config.write_text(keep_lines + '-printusage ' + usage.resolve().as_posix() + '\n',
                          encoding='utf-8', newline='\n')
        run([tools['java'], '-cp', tools['r8'], 'com.android.tools.r8.R8', '--release', '--min-api', '27',
             '--lib', tools['android_jar'], '--pg-conf', inputs / 'proguard.txt', '--pg-conf', config,
             '--pg-map-output', mapping, '--output', dex, inputs / 'classes.jar', probe_jar], 'r8')
        dex_file = dex / 'classes.dex'
        common.require(sorted(p.name for p in dex.glob('*.dex')) == ['classes.dex'], 'dex_output_invalid')
        usage_bytes = bounded_file_fn(usage, MAX_MEMBER)
        mapping_bytes = bounded_file_fn(mapping, MAX_MEMBER)
        verify_shrink_fn(usage_bytes)
        dumped = run([tools['dexdump'], '-f', dex_file], 'dexdump')
        validate_dex_fn(dumped, native_expected)
        if post_dex is not None:
            post_dex(run, dex_file, dumped, mapping_bytes)
        unsigned = out / 'unsigned.apk'
        run([tools['aapt2'], 'link', '-I', tools['android_jar'], '--manifest', manifest_source,
             '--min-sdk-version', '27', '--target-sdk-version', '33', '-o', unsigned], 'aapt-link')
        with zipfile.ZipFile(unsigned, 'a', compression=zipfile.ZIP_STORED) as package:
            package.write(dex_file, 'classes.dex')
            package.writestr('lib/' + args.abi + '/libmgmem.so', core)
            package.writestr('lib/' + args.abi + '/libmgmem_pressure_jni.so', jni)
        aligned = out / 'aligned.apk'
        run([tools['zipalign'], '-P', '16', '-f', '4', unsigned, aligned], 'zipalign')
        key = existing_key if existing_key is not None else out / 'diagnostic.keystore'
        if existing_key is None:
            run([tools['keytool'], '-genkeypair', '-keystore', key, '-storepass', 'android', '-keypass', 'android',
                 '-alias', key_alias, '-keyalg', 'RSA', '-keysize', '2048', '-validity', '3650',
                 '-dname', key_dname, '-noprompt'], 'diagnostic-key')
        apk = out / apk_filename
        run([tools['java'], '-jar', tools['apksigner'], 'sign', '--ks', key, '--ks-pass', 'pass:android',
             '--key-pass', 'pass:android', '--ks-key-alias', key_alias, '--out', apk, aligned], 'sign')
        signature = run([tools['java'], '-jar', tools['apksigner'], 'verify', '--print-certs', apk], 'verify-signature')
        certs = re.findall(r'certificate SHA-256 digest:\s*([0-9a-fA-F]{64})', signature)
        common.require(len(certs) == 1, 'certificate_identity_invalid')
        run([tools['zipalign'], '-c', '-P', '16', '-v', '4', apk], 'verify-alignment')
        badging = run([tools['aapt2'], 'dump', 'badging', apk], 'verify-badging')
        tree = run([tools['aapt2'], 'dump', 'xmltree', apk, '--file', 'AndroidManifest.xml'], 'verify-manifest')
        verify_apk_manifest(tree, badging, args.abi)
        with zipfile.ZipFile(apk) as package:
            names = package.namelist()
            native_names = [name for name in names if name.startswith('lib/') and name.endswith('.so')]
            common.require(len(names) == len(set(names)) and set(native_names) == {
                'lib/' + args.abi + '/libmgmem.so', 'lib/' + args.abi + '/libmgmem_pressure_jni.so'},
                'apk_native_closure_invalid')
            if check_apk_meta_inf:
                regular = {'AndroidManifest.xml', 'resources.arsc', 'classes.dex'} | set(native_names)
                signatures = [name for name in names if name.startswith('META-INF/')]
                common.require(set(names) == regular | set(signatures) and len(signatures) == 3 and
                               'META-INF/MANIFEST.MF' in signatures and
                               len([name for name in signatures if re.fullmatch(r'META-INF/[A-Z0-9_-]+\.SF', name)]) == 1 and
                               len([name for name in signatures if re.fullmatch(r'META-INF/[A-Z0-9_-]+\.(?:RSA|DSA|EC)', name)]) == 1,
                               'apk_unexpected_package_members')
            common.require(read_unique_fn(package, 'lib/' + args.abi + '/libmgmem.so') == core and
                           read_unique_fn(package, 'lib/' + args.abi + '/libmgmem_pressure_jni.so') == jni and
                           read_unique_fn(package, 'classes.dex') == dex_file.read_bytes(), 'apk_member_mismatch')
        common.require(bounded_file_fn(candidate, MAX_CANDIDATE) == candidate_bytes and
                       (evidence is None or bounded_file_fn(evidence, MAX_EVIDENCE) == evidence_bytes) and
                       all(common.file_identity(path) == tool_ids[name] for name, path in tools.items()) and
                       verify_sources_unchanged(), 'build_inputs_changed')
        common.require(existing_key is None or common.file_identity(existing_key) == existing_key_id,
                       'diagnostic_key_changed')
        common.verify_tool_log_integrity(out, operations)
        return {
            'apk': apk,
            'certs': certs,
            'dex_file': dex_file,
            'mapping_bytes': mapping_bytes,
            'usage_bytes': usage_bytes,
            'expected_exports': expected_exports,
            'operations': operations,
            'status': status,
        }
    except BaseException as error:
        if include_failure_reason:
            reason = str(error)
            if not re.fullmatch(r'[A-Za-z0-9_-]{1,100}', reason):
                reason = type(error).__name__
            status.write_bytes(common.json_bytes({'state': 'FAILED', 'reason': reason, 'device_executed': False}))
        else:
            status.write_bytes(common.json_bytes({'state': 'FAILED', 'device_executed': False}))
        raise
