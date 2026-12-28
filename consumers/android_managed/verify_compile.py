#!/usr/bin/env python3
# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Compile the sample against a selected Android AAR; no device or ART execution."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'consumers/android_managed/java/io/github/jichuo1/meguviz/memory/sample/ManagedPressureSample.java'
REQUIRED_CLASSES = (
    'ManagedMemoryDomain.class', 'ManagedMemoryDomain$Pressure.class',
    'ManagedMemoryDomain$Allocation.class', 'ManagedMemoryDomain$Lease.class',
    'ManagedPressureBackend.class', 'MemoryPressureAdapter.class', 'NativeMemoryLease.class',
)
PREFIX = 'io/github/jichuo1/meguviz/memory/android/'
MAX_CLASSES_BYTES = 64 * 1024 * 1024


def digest(data):
    return hashlib.sha256(data).hexdigest()


def digest_file(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def read_limited_file(path, limit):
    with Path(path).open('rb') as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError('classes.jar exceeds the sample verifier limit')
    return data


def _valid_abi(segment):
    return (bool(segment) and segment not in ('.', '..') and '\\' not in segment
            and all(ch.isascii() and (ch.isalnum() or ch in '-_') for ch in segment))


def extract_classpath(aar):
    with zipfile.ZipFile(aar) as archive:
        names = archive.namelist()
        if names.count('classes.jar') != 1:
            raise ValueError('AAR must have exactly one classes.jar')
        info = archive.getinfo('classes.jar')
        if info.is_dir() or info.file_size > MAX_CLASSES_BYTES:
            raise ValueError('classes.jar exceeds the sample verifier limit')
        core, jni, advertised = set(), set(), set()
        for name in names:
            if not name.startswith('jni/'):
                continue
            parts = name.split('/')
            if len(parts) == 3 and name.endswith('.so'):
                abi = parts[1]
                if not _valid_abi(abi):
                    raise ValueError('AAR contains invalid JNI ABI segment')
                advertised.add(abi)
                if parts[2] == 'libmgmem.so':
                    core.add(abi)
                elif parts[2] == 'libmgmem_pressure_jni.so':
                    jni.add(abi)
        if not core or core != jni or core != advertised:
            raise ValueError('AAR must contain both Memory core and JNI for every advertised ABI')
        native_names = ['jni/' + abi + '/' + library for abi in core
                        for library in ('libmgmem.so', 'libmgmem_pressure_jni.so')]
        for name in native_names:
            ninfo = archive.getinfo(name)
            if names.count(name) != 1 or ninfo.is_dir() or ninfo.file_size == 0:
                raise ValueError('AAR native libraries must be unique and nonempty')
        with archive.open(info, 'r') as stream:
            classes = stream.read(MAX_CLASSES_BYTES + 1)
        if len(classes) > MAX_CLASSES_BYTES:
            raise ValueError('classes.jar exceeds the sample verifier limit')
        return classes, sorted(core)


def verify_classes(classes):
    if len(classes) > MAX_CLASSES_BYTES:
        raise ValueError('classes.jar exceeds the sample verifier limit')
    with zipfile.ZipFile(io.BytesIO(classes)) as archive:
        names = archive.namelist()
        missing = [name for name in REQUIRED_CLASSES if names.count(PREFIX + name) != 1]
        if missing:
            raise ValueError('classes.jar lacks required managed pressure API classes: ' + ', '.join(missing))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--aar', type=Path, help='Selected AAR containing current managed pressure API')
    source.add_argument('--classes-jar', type=Path, help='Development-only source-built classes.jar')
    parser.add_argument('--android-jar', type=Path, required=True)
    parser.add_argument('--out-dir', type=Path, required=True, help='New isolated output directory')
    parser.add_argument('--javac', type=Path)
    args = parser.parse_args()
    javac = str(args.javac) if args.javac else shutil.which('javac')
    if not javac:
        parser.error('javac is required')
    if not args.android_jar.is_file():
        parser.error('an existing Android platform android.jar is required')
    selected = args.aar if args.aar else args.classes_jar
    if not selected.is_file():
        parser.error('selected AAR/classes.jar does not exist')
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=False)
    receipt = {'scope': 'ANDROID_JAVA_COMPILE_ONLY_NO_RUNTIME', 'status': 'FAIL',
               'input_kind': 'AAR' if args.aar else 'DEVELOPMENT_CLASSES_JAR',
               'android_runtime': 'NOT_RUN', 'device': 'NOT_RUN', 'performance': 'NOT_MEASURED'}
    try:
        receipt['input_sha256'] = digest_file(selected)
        receipt['android_jar_sha256'] = digest_file(args.android_jar)
        receipt['sample_source_sha256'] = digest_file(SOURCE)
        receipt['verifier_sha256'] = digest_file(Path(__file__))
        if args.aar:
            classes, abis = extract_classpath(args.aar)
            receipt['aar_abis_with_core_and_jni'] = abis
        else:
            classes = read_limited_file(args.classes_jar, MAX_CLASSES_BYTES)
        verify_classes(classes)
        receipt['classes_jar_sha256'] = digest(classes)
        jar = out / 'classes.jar'
        jar.write_bytes(classes)
        compiled = out / 'compiled'
        compiled.mkdir()
        command = [javac, '--release', '8', '-classpath', str(args.android_jar.resolve()) + os.pathsep + str(jar),
                   '-d', str(compiled), str(SOURCE)]
        result = subprocess.run(command, capture_output=True, timeout=60, check=False)
        (out / 'javac.stderr').write_bytes(result.stderr)
        receipt['javac_exit_code'] = result.returncode
        if result.returncode:
            receipt['reason'] = 'JAVAC_FAILED_SEE_LOCAL_STDERR'
        else:
            output = compiled / 'io/github/jichuo1/meguviz/memory/sample/ManagedPressureSample.class'
            if not output.is_file():
                raise ValueError('expected compiled sample class missing')
            receipt['sample_class_sha256'] = digest_file(output)
            receipt['status'] = 'PASS'
    except (OSError, ValueError, zipfile.BadZipFile, subprocess.TimeoutExpired) as error:
        # Keep diagnostic text local: it may contain paths from compiler errors.
        (out / 'diagnostic.txt').write_text(str(error), encoding='utf-8', newline='\n')
        receipt['reason'] = 'INPUT_OR_COMPILE_ERROR_SEE_LOCAL_DIAGNOSTIC'
    (out / 'receipt.json').write_text(json.dumps(receipt, ensure_ascii=False, indent=2) + '\n',
                                      encoding='utf-8', newline='\n')
    print(json.dumps({'status': receipt['status'], 'scope': receipt['scope'], 'input_kind': receipt['input_kind']}))
    return 0 if receipt['status'] == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
