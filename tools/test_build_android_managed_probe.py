# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Offline checks for the isolated managed diagnostic builder; no ADB."""
import io
import json
from pathlib import Path
import tempfile
import unittest
import zipfile
from unittest.mock import patch

import build_android_managed_probe as subject


class ManagedProbeBuilderTests(unittest.TestCase):
    def test_copy_invocations_and_private_diagnostic_key(self):
        descriptor = 'L' + subject.INSTRUMENT.replace('.', '/') + ';'
        dump = "Class #0 -\nClass descriptor  : '" + descriptor + "'\n" + (
            'invoke-virtual {v1}, Lowner;.copyTo:(Lowner;JJI)V\n' * 3)
        subject.validate_copy_calls(dump)
        with self.assertRaisesRegex(ValueError, 'copy_to_instrumentation_calls_missing'):
            subject.validate_copy_calls(dump.replace('invoke-virtual', 'no-invocation'))
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); private = root / 'build'; private.mkdir()
            key = private / 'diagnostic.keystore'; key.write_bytes(b'private diagnostic fixture')
            self.assertEqual(subject.diagnostic_key_input(key, private), key.resolve())
            self.assertIsNone(subject.diagnostic_key_input(None, private))
            outside = root / 'outside.keystore'; outside.write_bytes(b'fixture')
            with self.assertRaisesRegex(ValueError, 'diagnostic_key_must_remain_private_build_file'):
                subject.diagnostic_key_input(outside, private)

    def test_javap_descriptors_are_required_and_unique(self):
        text = ('  private static native long nativeCreate(boolean, long);\n'
                '    descriptor: (ZJ)J\n'
                '  private static native int nativeClose(long);\n'
                '    descriptor: (J)I\n')
        self.assertEqual(subject.native_descriptors(text), {'nativeCreate': '(ZJ)J', 'nativeClose': '(J)I'})
        with self.assertRaisesRegex(ValueError, 'javap_native_declarations_invalid'):
            subject.native_descriptors(text + text)
        with self.assertRaisesRegex(ValueError, 'javap_native_declarations_invalid'):
            subject.native_descriptors('no native methods')

    def test_dex_checks_class_method_and_signature(self):
        owner = 'io.github.example.Probe'
        block = ("Class #0            -\n"
                 "  Class descriptor  : 'Lio/github/example/Probe;'\n"
                 "    #0              : (in Lio/github/example/Probe;)\n"
                 "      name          : 'nativeCall'\n"
                 "      type          : '(J)I'\n"
                 "      access        : 0x010a (PRIVATE STATIC NATIVE)\n")
        subject.validate_dex(block, {owner: {'nativeCall': '(J)I'}})
        with self.assertRaisesRegex(ValueError, 'dex_native_signature_missing'):
            subject.validate_dex(block, {owner: {'nativeCall': '(J)J'}})
        with self.assertRaisesRegex(ValueError, 'dex_native_class_missing'):
            subject.validate_dex(block, {'io.github.example.Other': {'nativeCall': '(J)I'}})
        with self.assertRaisesRegex(ValueError, 'shrink_witness_remains'):
            subject.validate_dex(block + "Class descriptor  : 'L" + subject.WITNESS.replace('.', '/') + ";'\n",
                                 {owner: {'nativeCall': '(J)I'}})

    def test_archive_member_rejects_missing_duplicate_and_oversize(self):
        output = io.BytesIO()
        with zipfile.ZipFile(output, 'w') as archive:
            archive.writestr('classes.jar', b'class')
            archive.writestr('lib/core.so', b'core')
        with zipfile.ZipFile(io.BytesIO(output.getvalue())) as archive:
            self.assertEqual(subject.read_unique(archive, 'classes.jar'), b'class')
            with self.assertRaisesRegex(ValueError, 'archive_member_missing_or_duplicate'):
                subject.read_unique(archive, 'missing')
            with patch.object(subject, 'MAX_MEMBER', 2):
                with self.assertRaisesRegex(ValueError, 'archive_member_invalid'):
                    subject.read_unique(archive, 'classes.jar')
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'duplicate.zip'
            with zipfile.ZipFile(path, 'w') as archive:
                archive.writestr('same', b'a')
                with self.assertWarns(UserWarning):
                    archive.writestr('same', b'b')
            with zipfile.ZipFile(path) as archive:
                with self.assertRaisesRegex(ValueError, 'archive_member_missing_or_duplicate'):
                    subject.read_unique(archive, 'same')

    def test_bounded_input_and_duplicate_evidence_are_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            candidate = root / 'candidate.zip'; candidate.write_bytes(b'1234')
            evidence = root / 'evidence.json'; evidence.write_text('{"state":"a","state":"b"}', encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'input_file_limit'):
                subject.bounded_file(candidate, 3)
            self.assertEqual(subject.bounded_file(candidate, 4), b'1234')
            with self.assertRaisesRegex(ValueError, 'duplicate_json_key'):
                subject.candidate_inputs(candidate, evidence, 'arm64-v8a')

    def test_candidate_source_identity_mismatch_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); candidate = root / 'candidate.zip'; evidence = root / 'evidence.json'
            aar, sdk = b'aar', b'sdk'
            with zipfile.ZipFile(candidate, 'w') as archive:
                archive.writestr('android/arm64-v8a/MeguvizMemory.aar', aar)
                archive.writestr('android/arm64-v8a/MeguvizMemory-sdk.zip', sdk)
                archive.writestr('SOURCE.json', json.dumps({'source_lock_sha256': 'a' * 64,
                    'local_source_set_sha256': 'b' * 64, 'local_source_count': 2}))
            record = {'state': 'PASS_SCOPED_ENGINEERING_CANDIDATES', 'source_commit': 'c' * 40,
                      'source_lock_sha256': 'd' * 64, 'source_set_sha256': 'b' * 64,
                      'source_record_count': 2,
                      'android': {'sha256': subject.digest(candidate.read_bytes()), 'profiles': {
                          'arm64-v8a': {'aar_sha256': subject.digest(aar), 'sdk_sha256': subject.digest(sdk)}}}}
            evidence.write_text(json.dumps(record), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'candidate_source_identity_mismatch'):
                subject.candidate_inputs(candidate, evidence, 'arm64-v8a')

    def test_aar_license_closure_positive_and_negative(self):
        import struct
        abi = 'arm64-v8a'
        elf = bytearray(512); elf[:4] = b'\x7fELF'; elf[4] = 2; elf[5] = 1
        struct.pack_into('<HH', elf, 16, 3, 183)
        struct.pack_into('<Q', elf, 32, 64); struct.pack_into('<Q', elf, 40, 128)
        struct.pack_into('<HH', elf, 54, 56, 1); struct.pack_into('<HHH', elf, 58, 64, 2, 1)
        struct.pack_into('<IIQQQQQQ', elf, 64, 1, 5, 0, 0, 0, 128, 128, 16384)
        names = b'\x00.shstrtab\x00'; elf[320:320 + len(names)] = names
        struct.pack_into('<IIQQQQIIQQ', elf, 192, 1, 3, 0, 0, 320, len(names), 0, 0, 1, 0)
        elf_bytes = bytes(elf)
        rules = (subject.ROOT / 'adapters/android/consumer-rules.pro').read_bytes()
        local_records = {}
        for klass in subject.NATIVE_CLASSES:
            rel = subject.common.JAVA_BASE + klass + '.java'
            local_records[rel] = subject.common.file_identity(subject.ROOT / rel)

        def make_zip(entries):
            buf = io.BytesIO()
            with zipfile.ZipFile(buf, 'w') as zf:
                for k, v in entries.items():
                    zf.writestr(k, v)
            return buf.getvalue()

        def build_inputs(root, aar_entries):
            aar = make_zip(aar_entries)
            sdk = make_zip({'lib/libmgmem.so': elf_bytes, 'lib/libmgmem_pressure_jni.so': elf_bytes})
            source = {'source_lock_sha256': 'a' * 64, 'local_source_set_sha256': 'b' * 64,
                      'local_source_count': len(local_records), 'local_source_records': local_records}
            cand = root / 'candidate.zip'
            cand.write_bytes(make_zip({f'android/{abi}/MeguvizMemory.aar': aar,
                                       f'android/{abi}/MeguvizMemory-sdk.zip': sdk,
                                       'SOURCE.json': json.dumps(source).encode('utf-8')}))
            record = {'state': 'PASS_SCOPED_ENGINEERING_CANDIDATES', 'source_commit': 'c' * 40,
                      'source_lock_sha256': 'a' * 64, 'source_set_sha256': 'b' * 64,
                      'source_record_count': len(local_records),
                      'android': {'sha256': subject.digest(cand.read_bytes()), 'profiles': {
                          abi: {'aar_sha256': subject.digest(aar), 'sdk_sha256': subject.digest(sdk)}}}}
            ev = root / 'evidence.json'; ev.write_text(json.dumps(record), encoding='utf-8')
            return cand, ev

        base_aar = {'AndroidManifest.xml': b'<manifest/>', 'R.txt': b'', 'classes.jar': b'jar',
                    'proguard.txt': rules, 'META-INF/NOTICE-LLVM.txt': b'llvm',
                    'META-INF/LICENSE': b'agpl', 'META-INF/LICENSE-APACHENC': b'apache',
                    'META-INF/NOTICE': b'notice', f'jni/{abi}/libmgmem.so': elf_bytes,
                    f'jni/{abi}/libmgmem_pressure_jni.so': elf_bytes}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            cand, ev = build_inputs(root, base_aar)
            parsed = subject.candidate_inputs(cand, ev, abi)
            self.assertEqual(parsed[5], b'jar')
            missing = {k: v for k, v in base_aar.items() if k != 'META-INF/LICENSE-APACHENC'}
            cand, ev = build_inputs(root, missing)
            with self.assertRaisesRegex(ValueError, 'aar_closure_invalid'):
                subject.candidate_inputs(cand, ev, abi)
            extra = {**base_aar, 'META-INF/EXTRA': b'x'}
            cand, ev = build_inputs(root, extra)
            with self.assertRaisesRegex(ValueError, 'aar_closure_invalid'):
                subject.candidate_inputs(cand, ev, abi)

    def test_direct_manifest_mode_and_armeabi_v7a_elf32(self):
        import struct
        abi = 'armeabi-v7a'
        elf = bytearray(512); elf[:4] = b'\x7fELF'; elf[4] = 1; elf[5] = 1
        struct.pack_into('<HH', elf, 16, 3, 40)
        struct.pack_into('<I', elf, 28, 52); struct.pack_into('<I', elf, 32, 128)
        struct.pack_into('<HH', elf, 42, 32, 1); struct.pack_into('<HHH', elf, 46, 40, 2, 1)
        struct.pack_into('<IIIIIIII', elf, 52, 1, 0, 0, 0, 128, 128, 5, 16384)
        names = b'\x00.shstrtab\x00'; elf[320:320 + len(names)] = names
        struct.pack_into('<IIIIIIIIII', elf, 168, 1, 3, 0, 0, 320, len(names), 0, 0, 1, 0)
        elf_bytes = bytes(elf)
        rules = (subject.ROOT / 'adapters/android/consumer-rules.pro').read_bytes()
        local_records = {}
        for klass in subject.NATIVE_CLASSES:
            rel = subject.common.JAVA_BASE + klass + '.java'
            local_records[rel] = subject.common.file_identity(subject.ROOT / rel)

        def make_zip(entries):
            buf = io.BytesIO()
            with zipfile.ZipFile(buf, 'w') as zf:
                for k, v in entries.items():
                    zf.writestr(k, v)
            return buf.getvalue()

        aar = make_zip({'AndroidManifest.xml': b'<manifest/>', 'R.txt': b'', 'classes.jar': b'jar32',
                        'proguard.txt': rules, 'META-INF/NOTICE-LLVM.txt': b'llvm',
                        'META-INF/LICENSE': b'agpl', 'META-INF/LICENSE-APACHENC': b'apache',
                        'META-INF/NOTICE': b'notice', f'jni/{abi}/libmgmem.so': elf_bytes,
                        f'jni/{abi}/libmgmem_pressure_jni.so': elf_bytes})
        sdk = make_zip({'lib/libmgmem.so': elf_bytes, 'lib/libmgmem_pressure_jni.so': elf_bytes})
        source = {'source_lock_sha256': 'a' * 64, 'local_source_set_sha256': 'b' * 64,
                  'local_source_count': len(local_records), 'local_source_records': local_records}
        manifest = {'schema_version': 1, 'state': 'SCOPED_ENGINEERING_CANDIDATE_STATIC_ONLY',
                    'source': source, 'profiles': {abi: {
                        'aar': {'bytes': len(aar), 'sha256': subject.digest(aar)},
                        'sdk': {'bytes': len(sdk), 'sha256': subject.digest(sdk)},
                        'jni_native_declaration_count': 39}}}
        with tempfile.TemporaryDirectory() as temp:
            cand = Path(temp) / 'candidate.zip'
            cand.write_bytes(make_zip({f'android/{abi}/MeguvizMemory.aar': aar,
                                       f'android/{abi}/MeguvizMemory-sdk.zip': sdk,
                                       'SOURCE.json': json.dumps(source).encode('utf-8'),
                                       'MANIFEST.json': json.dumps(manifest).encode('utf-8')}))
            cand_sha = subject.digest(cand.read_bytes())
            parsed = subject.candidate_inputs(cand, None, abi, expected_sha256=cand_sha)
            self.assertIsNone(parsed[2])
            self.assertEqual(parsed[5], b'jar32')
            self.assertEqual(parsed[0]['android']['profiles'][abi]['jni_native_declaration_count'], 39)
            with self.assertRaisesRegex(ValueError, 'candidate_identity_mismatch'):
                subject.candidate_inputs(cand, None, abi, expected_sha256='0' * 64)


if __name__ == '__main__':
    unittest.main()
