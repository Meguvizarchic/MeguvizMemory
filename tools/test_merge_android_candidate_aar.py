# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Synthetic archive contracts only; no Android runtime or device execution."""
import hashlib
import io
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import zipfile

import merge_android_candidate_aar as subject


def archive(entries):
    output = io.BytesIO()
    with zipfile.ZipFile(output, 'w') as result:
        for name, data in entries.items(): result.writestr(name, data)
    return output.getvalue()


def synthetic_elf(kind, machine, elf_type=3, align=16384):
    raw = bytearray(160)
    raw[:6] = b'\x7fELF' + bytes((kind, 1))
    struct.pack_into('<HH', raw, 16, elf_type, machine)
    if kind == 2:
        struct.pack_into('<Q', raw, 32, 64)
        struct.pack_into('<HH', raw, 54, 56, 1)
        struct.pack_into('<IIQQQQQQ', raw, 64, 1, 5, 0, 0, 0, 128, 128, align)
    else:
        struct.pack_into('<I', raw, 28, 52)
        struct.pack_into('<HH', raw, 42, 32, 1)
        struct.pack_into('<IIIIIIII', raw, 52, 1, 0, 0, 0, 96, 96, 5, align)
    return bytes(raw)


def candidate(change=None):
    outer = {}
    for abi, (kind, machine) in subject.ABIS.items():
        core = synthetic_elf(kind, machine)
        sdk = {'lib/' + name: core + name.encode() for name in subject.LIBS}
        aar = {name: name.encode() for name in subject.COMMON}
        aar.update({'jni/' + abi + '/' + name: data for name, data in zip(subject.LIBS, sdk.values())})
        if change: change(abi, aar, sdk)
        outer['android/' + abi + '/MeguvizMemory.aar'] = archive(aar)
        outer['android/' + abi + '/MeguvizMemory-sdk.zip'] = archive(sdk)
    return archive(outer)


class MergeTests(unittest.TestCase):
    def run_fixture(self, data, expected=None, existing=False):
        build_dir = subject.ROOT / 'build'
        build_dir.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='universal-aar-offline-', dir=build_dir) as tmp:
            root = Path(tmp); (root / 'dist').mkdir(); source = root / 'candidate.zip'; source.write_bytes(data)
            output = root / 'dist/merged.aar'
            if existing: output.write_bytes(b'preserve-existing')
            with patch.object(subject, 'ROOT', root):
                if existing:
                    with self.assertRaisesRegex(ValueError, 'output_already_exists'):
                        subject.merge(source, hashlib.sha256(data).hexdigest(), output)
                    self.assertEqual(output.read_bytes(), b'preserve-existing')
                    return
                result = subject.merge(source, expected or hashlib.sha256(data).hexdigest(), output)
                with zipfile.ZipFile(output) as package:
                    self.assertEqual(len(package.namelist()), len(subject.COMMON) + len(subject.ABIS) * len(subject.LIBS))
                    self.assertEqual({n: package.read(n) for n in package.namelist()}, subject.members(data))
                    for info in package.infolist():
                        self.assertEqual(info.create_system, 3)
                        self.assertEqual(info.external_attr, 0o644 << 16)
                self.assertFalse(list(output.parent.glob('*.pending')))
                self.assertEqual(result['apk_built_from_universal_aar'], 'NOT_RUN')

    def test_actual_member_inheritance(self): self.run_fixture(candidate())
    def test_no_overwrite(self): self.run_fixture(candidate(), existing=True)
    def test_candidate_identity(self):
        with self.assertRaisesRegex(ValueError, 'candidate_identity_mismatch'):
            self.run_fixture(candidate(), expected='0' * 64)
    def test_common_member_mismatch(self):
        def change(abi, aar, sdk):
            if abi == 'x86_64': aar['classes.jar'] = b'different fixture'
        with self.assertRaisesRegex(ValueError, 'non_jni_members_differ'): self.run_fixture(candidate(change))
    def test_sdk_member_mismatch(self):
        def change(abi, aar, sdk):
            if abi == 'arm64-v8a': sdk['lib/libmgmem.so'] += b'drift'
        with self.assertRaisesRegex(ValueError, 'sdk_aar_native_mismatch'): self.run_fixture(candidate(change))
    def test_extra_native_member(self):
        def change(abi, aar, sdk): aar['jni/' + abi + '/extra.so'] = b'extra'
        with self.assertRaisesRegex(ValueError, 'aar_member_closure_mismatch'): self.run_fixture(candidate(change))
    def test_non_shared_elf_and_non_16k_load_are_rejected(self):
        def non_dyn(abi, aar, sdk):
            if abi == 'arm64-v8a':
                bad = synthetic_elf(2, 183, elf_type=2)
                aar['jni/arm64-v8a/libmgmem.so'] = bad; sdk['lib/libmgmem.so'] = bad
        with self.assertRaisesRegex(ValueError, 'native_architecture_mismatch'): self.run_fixture(candidate(non_dyn))
        def bad_align(abi, aar, sdk):
            if abi == 'armeabi-v7a':
                bad = synthetic_elf(1, 40, align=4096)
                aar['jni/armeabi-v7a/libmgmem.so'] = bad; sdk['lib/libmgmem.so'] = bad
        with self.assertRaisesRegex(ValueError, 'elf_not_16k_load_aligned'): self.run_fixture(candidate(bad_align))

    def test_dangling_output_and_pending_cleanup_on_failure(self):
        build_dir = subject.ROOT / 'build'
        build_dir.mkdir(exist_ok=True)
        data = candidate()
        digest = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory(prefix='universal-aar-offline-', dir=build_dir) as tmp:
            root = Path(tmp); (root / 'dist').mkdir(); source = root / 'candidate.zip'; source.write_bytes(data)
            with patch.object(subject, 'ROOT', root):
                if os.name != 'nt':
                    dangling = root / 'dist/dangling.aar'
                    dangling.symlink_to(root / 'dist/missing-target.aar')
                    with self.assertRaisesRegex(ValueError, 'output_already_exists'):
                        subject.merge(source, digest, dangling)
                failing = root / 'dist/fail.aar'
                with patch.object(subject, 'publish_no_replace', side_effect=OSError('simulated publish failure')):
                    with self.assertRaises(OSError):
                        subject.merge(source, digest, failing)
                self.assertFalse(list((root / 'dist').glob('*.pending')))

    def test_output_under_build_subdirectory_is_allowed(self):
        build_dir = subject.ROOT / 'build'
        build_dir.mkdir(exist_ok=True)
        data = candidate()
        digest = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory(prefix='universal-aar-offline-', dir=build_dir) as tmp:
            root = Path(tmp); source = root / 'candidate.zip'; source.write_bytes(data)
            output = root / 'build/android-universal/merged.aar'
            with patch.object(subject, 'ROOT', root):
                result = subject.merge(source, digest, output)
                self.assertEqual(result['state'], 'PASS_MERGED_CANDIDATE_BYTES_ONLY')
                self.assertTrue(output.is_file())
                self.assertFalse(list(output.parent.glob('*.pending')))

    def test_output_outside_dist_or_build_is_rejected(self):
        build_dir = subject.ROOT / 'build'
        build_dir.mkdir(exist_ok=True)
        data = candidate()
        digest = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory(prefix='universal-aar-offline-', dir=build_dir) as tmp:
            root = Path(tmp); source = root / 'candidate.zip'; source.write_bytes(data)
            with patch.object(subject, 'ROOT', root):
                for bad in (root / 'other/merged.aar', root / 'build/../other/merged.aar'):
                    with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, 'output_must_be_dist_or_build_aar'):
                        subject.merge(source, digest, bad)

    def test_candidate_symlink_is_rejected(self):
        if os.name == 'nt':
            self.skipTest('POSIX symlink fixture')
        build_dir = subject.ROOT / 'build'
        build_dir.mkdir(exist_ok=True)
        data = candidate()
        digest = hashlib.sha256(data).hexdigest()
        with tempfile.TemporaryDirectory(prefix='universal-aar-offline-', dir=build_dir) as tmp:
            root = Path(tmp); (root / 'dist').mkdir()
            real_candidate = root / 'real-candidate.zip'; real_candidate.write_bytes(data)
            link_candidate = root / 'link-candidate.zip'; link_candidate.symlink_to(real_candidate)
            output = root / 'dist/merged.aar'
            with patch.object(subject, 'ROOT', root):
                with self.assertRaisesRegex(ValueError, 'candidate_symlink_rejected'):
                    subject.merge(link_candidate, digest, output)
                self.assertFalse(output.exists())


if __name__ == '__main__': unittest.main()
