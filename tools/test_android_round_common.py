# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Offline unit tests for tools/_android_round_common.py; never invokes ADB."""
from __future__ import annotations

import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock
import zipfile

import _android_round_common as subject


def make_elf(abi):
    elf_class, machine = subject.ELF_ABI_SPEC[abi]
    buf = bytearray(24)
    buf[:4] = b'\x7fELF'
    buf[4] = elf_class
    buf[5] = 1
    buf[18:20] = machine.to_bytes(2, 'little')
    return bytes(buf)


class AndroidRoundCommonTests(unittest.TestCase):
    def test_elf_header_all_three_abis_and_rejections(self):
        for abi in subject.SUPPORTED_ABIS:
            subject.verify_elf_header(make_elf(abi), abi)
        with self.assertRaisesRegex(subject.Blocked, 'native_architecture_mismatch'):
            subject.verify_elf_header(make_elf('arm64-v8a'), 'armeabi-v7a')
        with self.assertRaisesRegex(subject.Blocked, 'native_architecture_mismatch'):
            subject.verify_elf_header(make_elf('armeabi-v7a'), 'arm64-v8a')
        with self.assertRaisesRegex(subject.Blocked, 'native_architecture_mismatch'):
            subject.verify_elf_header(b'\x7fELF', 'x86_64')
        with self.assertRaisesRegex(subject.Blocked, 'native_architecture_mismatch'):
            subject.verify_elf_header(make_elf('arm64-v8a'), 'mips64')

    def test_unique_json_and_atomic_receipt(self):
        self.assertEqual(subject.unique_json('{"a":1,"b":2}'), {'a': 1, 'b': 2})
        with self.assertRaisesRegex(ValueError, 'duplicate_json_key'):
            subject.unique_json('{"a":1,"a":2}')
        with self.assertRaisesRegex(ValueError, 'nonfinite_json_value'):
            subject.unique_json('{"a":NaN}')
        with tempfile.TemporaryDirectory() as temp:
            target = Path(temp) / 'receipt.json'
            subject.atomic_receipt(target, {'state': 'OK'})
            self.assertEqual(json.loads(target.read_text(encoding='utf-8')), {'state': 'OK'})
            target.with_suffix('.pending').write_bytes(b'stuck')
            with self.assertRaisesRegex(subject.Blocked, 'receipt_pending_already_exists'):
                subject.atomic_receipt(target, {'state': 'NEXT'})

    def test_parse_xmltree_elements_and_duplicate_attribute_rejection(self):
        tree = (
            '  E: manifest (line=1)\n'
            '    E: uses-sdk (line=2)\n'
            '      A: http://schemas.android.com/apk/res/android:minSdkVersion(0x0101020c)=27\n'
            '      A: http://schemas.android.com/apk/res/android:targetSdkVersion(0x01010270)=33\n'
        )
        _, nodes, attrs = subject.parse_xmltree_elements(tree)
        self.assertEqual([tag for _, tag in nodes], ['manifest', 'uses-sdk'])
        self.assertEqual(attrs(nodes[1][0]), {'minSdkVersion': '27', 'targetSdkVersion': '33'})
        dup = tree + '      A: http://schemas.android.com/apk/res/android:minSdkVersion(0x0101020c)=27\n'
        _, dup_nodes, dup_attrs = subject.parse_xmltree_elements(dup)
        with self.assertRaisesRegex(subject.Blocked, 'local_apk_manifest_duplicate_attribute'):
            dup_attrs(dup_nodes[1][0])

    def test_verify_apk_zip_and_members_for_armeabi_v7a(self):
        abi = 'armeabi-v7a'
        core = make_elf(abi) + b'core32'
        jni = make_elf(abi) + b'jni32'
        classes = b'classes'
        dex = b'dex'
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            apk = root / 'probe.apk'
            aar = root / 'lib.aar'
            sdk_core = root / 'libmgmem.so'
            sdk_core.write_bytes(core)
            with zipfile.ZipFile(apk, 'w') as zf:
                for k, v in (
                    ('AndroidManifest.xml', b'm'), ('resources.arsc', b'r'), ('classes.dex', dex),
                    (f'lib/{abi}/libmgmem.so', core), (f'lib/{abi}/libmgmem_pressure_jni.so', jni),
                    ('META-INF/MANIFEST.MF', b'x'), ('META-INF/CERT.SF', b'x'), ('META-INF/CERT.RSA', b'x'),
                ):
                    zf.writestr(k, v)
            with zipfile.ZipFile(aar, 'w') as zf:
                zf.writestr('classes.jar', classes)
                zf.writestr(f'jni/{abi}/libmgmem.so', core)
                zf.writestr(f'jni/{abi}/libmgmem_pressure_jni.so', jni)
            subject.verify_apk_zip_and_members(
                apk, aar, sdk_core, abi, ('libmgmem.so', 'libmgmem_pressure_jni.so'),
                subject.sha(core), subject.sha(jni), subject.sha(classes), subject.sha(dex),
            )
            with self.assertRaisesRegex(subject.Blocked, 'apk_member_identity_mismatch'):
                subject.verify_apk_zip_and_members(
                    apk, aar, sdk_core, abi, ('libmgmem.so', 'libmgmem_pressure_jni.so'),
                    '0' * 64, subject.sha(jni), subject.sha(classes), subject.sha(dex),
                )

    def test_base_device_command_and_finalize_receipt_fallback(self):
        class DemoDevice(subject.BaseDevice):
            PACKAGE = 'io.github.example.demo'
            BUSY = subject.busy_pattern('io.github.example.demo')

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            out = root / 'out'
            out.mkdir()
            private = root / 'private'
            private.mkdir()
            receipt = {'commands': [], 'gates': [], 'plan_sha256': 'a' * 64, 'device_serial_sha256': 'b' * 64}
            device = DemoDevice(SimpleNamespace(adb='fake-adb', serial='dev1'), out, private, receipt)
            with mock.patch.object(subject.subprocess, 'run',
                                   return_value=SimpleNamespace(returncode=0, stdout=b'ok\n', stderr=b'')):
                code, stdout, stderr = device.command('ping', ['shell', 'echo', 'ok'])
            self.assertEqual((code, stdout, stderr), (0, 'ok\n', ''))
            self.assertEqual(len(receipt['commands']), 1)

            def failing_save():
                raise subject.Blocked('disk_full')

            failed = subject.finalize_receipt(out, receipt, failing_save, write_failure_marker=True)
            self.assertTrue(failed)
            marker = json.loads((out / 'receipt.failure.json').read_text(encoding='utf-8'))
            self.assertEqual(marker['state'], 'INCOMPLETE_RECEIPT_PUBLICATION')
            self.assertEqual(marker['reason'], 'disk_full')


if __name__ == '__main__':
    unittest.main()
