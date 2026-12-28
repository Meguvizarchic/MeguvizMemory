#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Merge the three identified single-ABI AARs without rebuilding any member."""
import argparse
import ctypes
import errno
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
ABIS = {'arm64-v8a': (2, 183), 'armeabi-v7a': (1, 40), 'x86_64': (2, 62)}
COMMON = {'AndroidManifest.xml', 'R.txt', 'classes.jar', 'proguard.txt',
          'META-INF/NOTICE-LLVM.txt', 'META-INF/LICENSE', 'META-INF/LICENSE-APACHENC', 'META-INF/NOTICE'}
LIBS = ('libmgmem.so', 'libmgmem_pressure_jni.so')
MAX_ARCHIVE, MAX_MEMBER = 256 * 1024 * 1024, 64 * 1024 * 1024


def require(value, reason):
    if not value: raise ValueError(reason)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(archive, name):
    names = archive.namelist()
    require(len(names) == len({item.casefold() for item in names}) and names.count(name) == 1,
            'archive_member_missing_or_duplicate')
    entry = archive.getinfo(name)
    require(not entry.is_dir() and 0 <= entry.file_size <= MAX_MEMBER, 'archive_member_limit')
    with archive.open(entry) as stream:
        data = stream.read(MAX_MEMBER + 1)
    require(len(data) <= MAX_MEMBER and len(data) == entry.file_size, 'archive_member_limit')
    return data


def validate_native_elf(data, elf_class, machine):
    require(len(data) >= 64 and data[:6] == b'\x7fELF' + bytes((elf_class, 1)), 'native_architecture_mismatch')
    require(struct.unpack_from('<H', data, 16)[0] == 3 and struct.unpack_from('<H', data, 18)[0] == machine,
            'native_architecture_mismatch')
    if elf_class == 2:
        phoff = struct.unpack_from('<Q', data, 32)[0]
        phentsize, phnum = struct.unpack_from('<HH', data, 54)
        phfmt = '<IIQQQQQQ'
    else:
        phoff = struct.unpack_from('<I', data, 28)[0]
        phentsize, phnum = struct.unpack_from('<HH', data, 42)
        phfmt = '<IIIIIIII'
    require(phentsize == struct.calcsize(phfmt) and 0 < phnum < 256 and phoff + phnum * phentsize <= len(data),
            'native_architecture_mismatch')
    loads = 0
    for index in range(phnum):
        fields = struct.unpack_from(phfmt, data, phoff + index * phentsize)
        if fields[0] != 1:
            continue
        if elf_class == 2:
            _, _flags, off, va, _pa, size, mem, align = fields
        else:
            _, off, va, _pa, size, mem, _flags, align = fields
        require(off + size <= len(data) and size <= mem, 'native_architecture_mismatch')
        require(align >= 16384 and (align & (align - 1)) == 0 and (va - off) % align == 0, 'elf_not_16k_load_aligned')
        loads += 1
    require(loads > 0, 'native_architecture_mismatch')


def members(candidate):
    result, common = {}, None
    with zipfile.ZipFile(io.BytesIO(candidate)) as outer:
        for abi, (elf_class, machine) in ABIS.items():
            aar_bytes = read(outer, 'android/' + abi + '/MeguvizMemory.aar')
            sdk_bytes = read(outer, 'android/' + abi + '/MeguvizMemory-sdk.zip')
            with zipfile.ZipFile(io.BytesIO(aar_bytes)) as aar, zipfile.ZipFile(io.BytesIO(sdk_bytes)) as sdk:
                expected = COMMON | {'jni/' + abi + '/' + name for name in LIBS}
                require(set(aar.namelist()) == expected, 'aar_member_closure_mismatch')
                selected = {name: read(aar, name) for name in COMMON}
                require(common is None or selected == common, 'non_jni_members_differ')
                if common is None: common = selected
                require({name for name in sdk.namelist() if name.endswith('.so')} ==
                        {'lib/' + name for name in LIBS}, 'sdk_native_closure_mismatch')
                for name in LIBS:
                    member = 'jni/' + abi + '/' + name
                    data = read(aar, member)
                    require(data == read(sdk, 'lib/' + name), 'sdk_aar_native_mismatch')
                    validate_native_elf(data, elf_class, machine)
                    result[member] = data
    return {**common, **result}


def publish_no_replace(pending, output):
    if os.name == 'nt':
        os.rename(pending, output)  # Windows rename atomically rejects an existing destination.
        return
    if sys.platform.startswith('linux'):
        libc = ctypes.CDLL(None, use_errno=True)
        rename = getattr(libc, 'renameat2', None)
        if rename is not None:
            rename.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
            rename.restype = ctypes.c_int
            if rename(-100, os.fsencode(pending), -100, os.fsencode(output), 1) == 0:
                return
            err = ctypes.get_errno()
            if err not in (errno.ENOSYS, errno.EINVAL, errno.EOPNOTSUPP):
                raise OSError(err, os.strerror(err))
    os.link(pending, output)  # Atomic no-replace publication on the same filesystem.
    pending.unlink()


def merge(candidate, expected_sha, output):
    require(re.fullmatch(r'[0-9a-f]{64}', expected_sha) is not None, 'invalid_candidate_sha256')
    candidate_path = Path(candidate)
    require(not candidate_path.is_symlink(), 'candidate_symlink_rejected')
    with candidate_path.open('rb') as stream: data = stream.read(MAX_ARCHIVE + 1)
    require(len(data) <= MAX_ARCHIVE and sha(data) == expected_sha, 'candidate_identity_mismatch')
    output = Path(output).absolute()
    parent = output.parent.resolve()
    require(output.suffix == '.aar' and
            (parent == (ROOT / 'dist').resolve() or parent.is_relative_to((ROOT / 'build').resolve())),
            'output_must_be_dist_or_build_aar')
    require(parent.is_relative_to(ROOT.resolve()), 'output_must_remain_in_workspace')
    require(not os.path.lexists(output), 'output_already_exists')
    selected = members(data)
    output.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix='universal-aar-', suffix='.pending', dir=output.parent)
    pending = Path(name)
    try:
        with os.fdopen(fd, 'w+b') as stream:
            with zipfile.ZipFile(stream, 'w', compression=zipfile.ZIP_DEFLATED) as archive:
                for member in sorted(selected):
                    info = zipfile.ZipInfo(member, (1980, 1, 1, 0, 0, 0))
                    info.create_system = 3
                    info.compress_type = zipfile.ZIP_DEFLATED
                    info.external_attr = 0o644 << 16
                    archive.writestr(info, selected[member])
            stream.flush(); os.fsync(stream.fileno())
        with zipfile.ZipFile(pending) as archive:
            require(set(archive.namelist()) == set(selected) and
                    all(read(archive, member) == value for member, value in selected.items()), 'merged_member_readback_failed')
        publish_no_replace(pending, output)
    except BaseException:
        pending.unlink(missing_ok=True)
        raise
    return {'state': 'PASS_MERGED_CANDIDATE_BYTES_ONLY', 'candidate_sha256': expected_sha,
            'aar_sha256': sha(output.read_bytes()), 'aar_bytes': output.stat().st_size,
            'abis': list(ABIS), 'members': {name: sha(value) for name, value in sorted(selected.items())},
            'inherited_candidate_member_bytes': True, 'rebuilt_native_libraries': False,
            'apk_built_from_universal_aar': 'NOT_RUN', 'device_execution': 'NOT_RUN_FOR_UNIVERSAL_AAR'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--candidate', required=True, type=Path)
    parser.add_argument('--candidate-sha256', required=True)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(merge(args.candidate, args.candidate_sha256, args.output), indent=2))


if __name__ == '__main__': main()
