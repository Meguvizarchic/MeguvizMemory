# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Offline unit tests for tools/_android_probe_common.py; never invokes ADB."""
from __future__ import annotations

import argparse
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile

import _android_probe_common as subject
import build_android_candidate as common


def make_16k_elf(abi):
    elf = bytearray(512)
    elf[:4] = b'\x7fELF'
    names = b'\x00.shstrtab\x00'
    elf[320:320 + len(names)] = names
    if abi == 'armeabi-v7a':
        elf[4] = 1
        elf[5] = 1
        struct.pack_into('<HH', elf, 16, 3, 40)
        struct.pack_into('<I', elf, 28, 52)
        struct.pack_into('<I', elf, 32, 128)
        struct.pack_into('<HH', elf, 42, 32, 1)
        struct.pack_into('<HHH', elf, 46, 40, 2, 1)
        struct.pack_into('<IIIIIIII', elf, 52, 1, 0, 0, 0, 128, 128, 5, 16384)
        struct.pack_into('<IIIIIIIIII', elf, 168, 1, 3, 0, 0, 320, len(names), 0, 0, 1, 0)
    else:
        machine = 183 if abi == 'arm64-v8a' else 62
        elf[4] = 2
        elf[5] = 1
        struct.pack_into('<HH', elf, 16, 3, machine)
        struct.pack_into('<Q', elf, 32, 64)
        struct.pack_into('<Q', elf, 40, 128)
        struct.pack_into('<HH', elf, 54, 56, 1)
        struct.pack_into('<HHH', elf, 58, 64, 2, 1)
        struct.pack_into('<IIQQQQQQ', elf, 64, 1, 5, 0, 0, 0, 128, 128, 16384)
        struct.pack_into('<IIQQQQIIQQ', elf, 192, 1, 3, 0, 0, 320, len(names), 0, 0, 1, 0)
    return bytes(elf)


def make_zip(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as zf:
        for key, value in entries.items():
            zf.writestr(key, value)
    return buf.getvalue()


class AndroidProbeCommonTests(unittest.TestCase):
    def test_default_platform_and_cli_defaults(self):
        self.assertEqual(subject.DEFAULT_PLATFORM, 'android-37.2')
        self.assertEqual(subject.SUPPORTED_ABIS, ('arm64-v8a', 'armeabi-v7a', 'x86_64'))
        parser = argparse.ArgumentParser()
        subject.add_common_probe_args(parser)
        args = parser.parse_args([
            '--candidate-zip', 'c.zip', '--android-sdk', 'sdk', '--java-home', 'jdk',
            '--ndk', 'ndk', '--out-dir', 'out', '--abi', 'armeabi-v7a',
        ])
        self.assertEqual(args.platform, 'android-37.2')
        self.assertEqual(args.abi, 'armeabi-v7a')
        self.assertIsNone(args.candidate_evidence)
        self.assertIsNone(args.candidate_sha256)

    def test_direct_manifest_positive_and_negative_for_all_abis(self):
        rules = (subject.ROOT / 'adapters/android/consumer-rules.pro').read_bytes()
        local_records = {
            common.JAVA_BASE + klass + '.java': common.file_identity(subject.ROOT / (common.JAVA_BASE + klass + '.java'))
            for klass in subject.NATIVE_CLASSES
        }
        source = {
            'source_lock_sha256': 'a' * 64,
            'local_source_set_sha256': 'b' * 64,
            'local_source_count': len(local_records),
            'local_source_records': local_records,
        }
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for abi in subject.SUPPORTED_ABIS:
                elf = make_16k_elf(abi)
                aar = make_zip({
                    'AndroidManifest.xml': b'<manifest/>', 'R.txt': b'', 'classes.jar': b'jar-' + abi.encode(),
                    'proguard.txt': rules, 'META-INF/NOTICE-LLVM.txt': b'llvm',
                    'META-INF/LICENSE': b'agpl', 'META-INF/LICENSE-APACHENC': b'apache',
                    'META-INF/NOTICE': b'notice', f'jni/{abi}/libmgmem.so': elf,
                    f'jni/{abi}/libmgmem_pressure_jni.so': elf,
                })
                sdk = make_zip({'lib/libmgmem.so': elf, 'lib/libmgmem_pressure_jni.so': elf})
                manifest = {
                    'schema_version': 1, 'state': 'SCOPED_ENGINEERING_CANDIDATE_STATIC_ONLY',
                    'source': source, 'profiles': {abi: {
                        'aar': {'bytes': len(aar), 'sha256': subject.digest(aar)},
                        'sdk': {'bytes': len(sdk), 'sha256': subject.digest(sdk)},
                        'jni_native_declaration_count': 39,
                    }},
                }
                cand = root / f'candidate-{abi}.zip'
                cand.write_bytes(make_zip({
                    f'android/{abi}/MeguvizMemory.aar': aar,
                    f'android/{abi}/MeguvizMemory-sdk.zip': sdk,
                    'SOURCE.json': json.dumps(source).encode('utf-8'),
                    'MANIFEST.json': json.dumps(manifest).encode('utf-8'),
                }))
                parsed = subject.candidate_inputs(cand, None, abi, expected_sha256=subject.digest(cand.read_bytes()))
                self.assertEqual(parsed[5], b'jar-' + abi.encode())
                self.assertIsNone(parsed[2])

                bad_manifest = dict(manifest, state='WRONG_STATE')
                bad_cand = root / f'bad-state-{abi}.zip'
                bad_cand.write_bytes(make_zip({
                    f'android/{abi}/MeguvizMemory.aar': aar,
                    f'android/{abi}/MeguvizMemory-sdk.zip': sdk,
                    'SOURCE.json': json.dumps(source).encode('utf-8'),
                    'MANIFEST.json': json.dumps(bad_manifest).encode('utf-8'),
                }))
                with self.assertRaisesRegex(ValueError, 'candidate_manifest_invalid'):
                    subject.candidate_inputs(bad_cand, None, abi)

                drifted_manifest = dict(manifest, source=dict(source, local_source_count=999))
                drift_cand = root / f'drift-{abi}.zip'
                drift_cand.write_bytes(make_zip({
                    f'android/{abi}/MeguvizMemory.aar': aar,
                    f'android/{abi}/MeguvizMemory-sdk.zip': sdk,
                    'SOURCE.json': json.dumps(source).encode('utf-8'),
                    'MANIFEST.json': json.dumps(drifted_manifest).encode('utf-8'),
                }))
                with self.assertRaisesRegex(ValueError, 'candidate_source_identity_mismatch'):
                    subject.candidate_inputs(drift_cand, None, abi)

    def test_native_descriptors_strict_and_shrink_usage(self):
        good = '  private static native int nativePing(long);\n    descriptor: (J)I\n'
        self.assertEqual(subject.native_descriptors(good, strict_all_native=True), {'nativePing': '(J)I'})
        with self.assertRaisesRegex(ValueError, 'unrecognized_jni_declaration'):
            subject.native_descriptors(good + '  public native void extra();\n    descriptor: ()V\n', strict_all_native=True)
        subject.verify_shrink_usage((subject.WITNESS + '\r\n').encode('utf-8'))
        with self.assertRaisesRegex(ValueError, 'shrink_witness_not_removed'):
            subject.verify_shrink_usage('other.Class\n')


if __name__ == '__main__':
    unittest.main()
