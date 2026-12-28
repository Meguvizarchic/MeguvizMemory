# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Shared offline primitives for Android diagnostic device-round scripts.

All stdlib calls use module attributes (os.replace, time.monotonic, time.sleep,
subprocess.run) so existing offline unit tests can patch them cleanly without
changing behavior or CLI contracts.
"""
from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
SUPPORTED_ABIS = ('arm64-v8a', 'armeabi-v7a', 'x86_64')
ELF_ABI_SPEC = {
    'arm64-v8a': (2, 183),
    'armeabi-v7a': (1, 40),
    'x86_64': (2, 62),
}
SHA = re.compile(r'^[0-9a-f]{64}$')
SERIAL = re.compile(r'^[A-Za-z0-9._:-]{1,160}$')
ANDROID_PATH = re.compile(r'^/data/app/[A-Za-z0-9_./=+~-]+\.apk$')
UUID = re.compile(r'^[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}$')


class Blocked(RuntimeError):
    pass


def require(condition, reason):
    if not condition:
        raise Blocked(reason)


def busy_pattern(package):
    return re.compile(
        r'gpudiagnostic|androidx\.test|uiautomator|am instrument|'
        r'dexmeguviz|dexdash|meguviz|mgmem|'
        r'(?:^|[ /._-])(?:ncnn|rife|mgv|mgc)[^ ]*(?:bench|test)|' +
        re.escape(package),
        re.I,
    )


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with Path(path).open('rb') as stream:
        value = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            value.update(block)
        return value.hexdigest()


def utc():
    return datetime.now(timezone.utc).isoformat()


def workspace_file(path, root=ROOT):
    path = Path(path).resolve()
    require(path.is_relative_to(root) and path.is_file(), 'workspace_input_required')
    return path


def identity(path, root=ROOT):
    path = workspace_file(path, root=root)
    return {'path': path.relative_to(root).as_posix(), 'bytes': path.stat().st_size, 'sha256': digest(path)}


def atomic_receipt(path, value):
    """Fsync a new pending file; do not overwrite a failed predecessor."""
    path = Path(path)
    pending = path.with_suffix('.pending')
    data = (json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + '\n').encode('utf-8')
    try:
        with pending.open('xb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
    except FileExistsError as error:
        raise Blocked('receipt_pending_already_exists') from error
    except OSError as error:
        raise Blocked('receipt_pending_write_failed') from error
    end = time.monotonic() + .9
    while True:
        try:
            os.replace(pending, path)
            return
        except PermissionError as error:
            remaining = end - time.monotonic()
            if remaining <= 0:
                raise Blocked('receipt_replace_permission_denied') from error
            time.sleep(min(.025, remaining))
        except OSError as error:
            raise Blocked('receipt_replace_failed') from error


def unique_json(text):
    def pairs(items):
        result = {}
        for key, value in items:
            if key in result:
                raise ValueError('duplicate_json_key')
            result[key] = value
        return result

    def constant(_):
        raise ValueError('nonfinite_json_value')

    return json.loads(text, object_pairs_hook=pairs, parse_constant=constant)


def parse_gate(ps, activity, busy_re):
    lines = [line.strip() for line in ps.splitlines() if line.strip()]
    require(lines and re.fullmatch(r'PID\s+NAME\s+ARGS', lines[0]) is not None,
            'process_inventory_header_missing')
    rows = [line.split(None, 2) for line in lines[1:]]
    require(all(len(row) >= 2 and row[0].isdigit() and row[1] for row in rows) and
            len({row[0] for row in rows}) == len(rows) and
            len(rows) >= 5 and any(row[1] == 'system_server' for row in rows) and
            any(row[1] == 'init' for row in rows), 'process_inventory_unparseable')
    busy = [row for row in rows if busy_re.search(' '.join(row[1:]))]
    active = []
    for line in activity.splitlines():
        if not re.search(r'(?i)activeinstrumentation', line):
            continue
        empty = re.search(r'\bmActiveInstrumentation\s*[:=]\s*(?:null|None|\[\]|\{\}|0)\s*$', line)
        if not empty:
            active.append(line)
    require('ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)' in activity and
            'ACTIVITY MANAGER RUNNING PROCESSES (dumpsys activity processes)' in activity and
            not re.search(r'(?i)permission\s+denial|permission\s+denied|can.t find service|error dumping service', activity),
            'activity_inventory_unparseable')
    return {'parsed_processes': len(rows), 'matching_test_processes': len(busy),
            'active_instrumentation': len(active),
            'result': 'PASS_OBSERVATIONAL_ONLY' if not busy and not active else 'BLOCKED'}


def parse_package_paths(text):
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    require(all(line.startswith('package:') for line in lines), 'package_path_unparseable')
    paths = [line[len('package:'):] for line in lines]
    require(len(paths) <= 1 and all(ANDROID_PATH.fullmatch(path) for path in paths), 'package_path_ambiguous')
    return paths


def safe_reason(error):
    value = str(error)
    if isinstance(error, Blocked) and re.fullmatch(r'[A-Za-z0-9_.-]{1,120}', value):
        return value
    if isinstance(error, subprocess.TimeoutExpired):
        return 'transport_timeout'
    return 'unexpected_' + type(error).__name__


def parse_xmltree_elements(tree, dup_reason='local_apk_manifest_duplicate_attribute', require_fn=require):
    """Parse aapt2 dump xmltree element lines and return a direct-attribute extractor."""
    lines = tree.splitlines()
    elements = [(i, match.group(1)) for i, line in enumerate(lines)
                if (match := re.match(r'^\s*E: ([A-Za-z0-9_-]+) \(', line))]

    def direct_attrs(index):
        indent = len(lines[index]) - len(lines[index].lstrip())
        attrs = {}
        for line in lines[index + 1:]:
            level = len(line) - len(line.lstrip())
            if line.strip() and level <= indent:
                break
            if level != indent + 2:
                continue
            match = re.match(
                r'^\s*A: http://schemas\.android\.com/apk/res/android:([A-Za-z0-9_]+)\(0x[0-9a-f]+\)=(.+)$',
                line,
            )
            if match:
                require_fn(match.group(1) not in attrs, dup_reason)
                attrs[match.group(1)] = match.group(2)
        return attrs

    return lines, elements, direct_attrs


def verify_elf_header(data, abi, reason='native_architecture_mismatch'):
    require(abi in ELF_ABI_SPEC, reason)
    elf_class, machine = ELF_ABI_SPEC[abi]
    require(len(data) >= 20 and data[:4] == b'\x7fELF' and data[4] == elf_class and data[5] == 1 and
            int.from_bytes(data[18:20], 'little') == machine, reason)


def host_tool(command, error_reason='local_apk_inspection_failed', errors='replace'):
    result = subprocess.run([str(x) for x in command], capture_output=True, timeout=30, check=False)
    require(result.returncode == 0, error_reason)
    return result.stdout.decode('utf-8', errors)


def verify_apk_zip_and_members(
    apk, aar, sdk_core, abi, libs, core_sha, jni_sha, classes_sha, dex_sha, *,
    check_meta_inf=True, fixture_sha=None, elf_error='native_architecture_mismatch',
    closure_error='native_closure_mismatch', aar_closure_error=None,
):
    with zipfile.ZipFile(apk) as app, zipfile.ZipFile(aar) as library:
        require(len(app.namelist()) == len(set(app.namelist())) and
                len(library.namelist()) == len(set(library.namelist())), 'duplicate_package_member')
        require(sorted(x for x in app.namelist() if x.endswith('.so')) ==
                sorted('lib/' + abi + '/' + x for x in libs), closure_error)
        if check_meta_inf:
            regular = {'AndroidManifest.xml', 'resources.arsc', 'classes.dex'} | {'lib/' + abi + '/' + x for x in libs}
            signatures = [x for x in app.namelist() if x.startswith('META-INF/')]
            require(set(app.namelist()) == regular | set(signatures) and
                    'META-INF/MANIFEST.MF' in signatures and
                    len([x for x in signatures if re.fullmatch(r'META-INF/[A-Z0-9_-]+\.SF', x)]) == 1 and
                    len([x for x in signatures if re.fullmatch(r'META-INF/[A-Z0-9_-]+\.(?:RSA|DSA|EC)', x)]) == 1 and
                    len(signatures) == 3, 'apk_unexpected_package_members')
        require(sorted(x for x in library.namelist() if x.endswith('.so')) ==
                sorted('jni/' + abi + '/' + x for x in libs[:2]), aar_closure_error or closure_error)
        binaries = [app.read('lib/' + abi + '/' + name) for name in libs]
        for item in binaries:
            verify_elf_header(item, abi, elf_error)
        core, jni = binaries[0], binaries[1]
        checks = (
            core == library.read('jni/' + abi + '/' + libs[0]) == sdk_core.read_bytes() and
            jni == library.read('jni/' + abi + '/' + libs[1]) and
            sha(core) == core_sha and sha(jni) == jni_sha and
            sha(library.read('classes.jar')) == classes_sha and
            sha(app.read('classes.dex')) == dex_sha
        )
        if fixture_sha is not None:
            checks = checks and len(binaries) >= 3 and sha(binaries[2]) == fixture_sha
        require(checks, 'apk_member_identity_mismatch')


def verify_apk_signature_and_badging(
    apk, package, abi, expected_certificate, aapt, java, signer, *,
    require_sdk_versions=None, errors='replace',
):
    cert = host_tool([java, '-jar', signer, 'verify', '--print-certs', apk], errors=errors)
    certificates = re.findall(r'certificate SHA-256 digest:\s*([0-9a-fA-F]{64})', cert)
    require(len(certificates) == 1 and certificates[0].lower() == expected_certificate, 'local_apk_signer_mismatch')
    badging = host_tool([aapt, 'dump', 'badging', apk], errors=errors)
    if package is not None:
        require(re.findall(r"(?m)^package: name='([^']+)'", badging) == [package] and
                re.findall(r"(?m)^native-code: '([^']+)'\s*$", badging) == [abi],
                'local_apk_package_or_abi_mismatch')
    if require_sdk_versions is not None:
        versions = [line.strip() for line in badging.splitlines()
                    if re.match(r'^\s*(?:minSdkVersion|targetSdkVersion)\b', line, re.I)]
        require(versions == list(require_sdk_versions), 'local_apk_badging_sdk_mismatch')
    tree = host_tool([aapt, 'dump', 'xmltree', apk, '--file', 'AndroidManifest.xml'], errors=errors)
    return badging, tree


class BaseDevice:
    PACKAGE = ''
    BUSY = None

    def __init__(self, args, out, private, receipt):
        self.args, self.out, self.private, self.receipt = args, out, private, receipt
        self.index = 0
        self.deadline = None

    def _run_transport(self, label, cmd, timeout):
        try:
            result = subprocess.run(cmd, capture_output=True, timeout=timeout, check=False)
            return result.stdout, result.stderr, result.returncode, False
        except subprocess.TimeoutExpired as error:
            return error.stdout or b'', error.stderr or b'', None, True

    def _parse_gate(self, ps, activities):
        return parse_gate(ps, activities, self.BUSY)

    def command(self, label, parts, timeout=20, allow_nonzero=False):
        self.index += 1
        if self.deadline is not None:
            timeout = min(timeout, max(.05, self.deadline - time.monotonic()))
        cmd = [str(self.args.adb), '-s', self.args.serial, *map(str, parts)]
        stdout, stderr, code, timed_out = self._run_transport(label, cmd, timeout)
        stem = f'{self.index:04d}-{label}'
        (self.private / (stem + '.stdout')).write_bytes(stdout)
        (self.private / (stem + '.stderr')).write_bytes(stderr)
        self.receipt['commands'].append({'name': label, 'exit_code': code, 'timed_out': timed_out,
                                         'stdout_sha256': sha(stdout), 'stderr_sha256': sha(stderr)})
        require(not timed_out, label + '_timeout')
        require(allow_nonzero or code == 0, label + '_failed')
        require(not re.search(rb'(?im)^\s*(?:error:|permission denial|permission denied|unknown command)', stdout + b'\n' + stderr),
                label + '_error')
        return code, stdout.decode('utf-8', 'replace'), stderr.decode('utf-8', 'replace')

    def gate(self, label):
        _, ps, _ = self.command(label + '-processes', ['shell', 'ps', '-A', '-o', 'PID,NAME,ARGS'])
        _, activities, _ = self.command(label + '-activity', ['shell', 'dumpsys', 'activity'])
        result = self._parse_gate(ps, activities)
        result['name'] = label
        self.receipt['gates'].append(result)
        require(result['result'] == 'PASS_OBSERVATIONAL_ONLY', label + '_other_test_or_own_process_present')

    def pid(self):
        code, text, _ = self.command('own-pid', ['shell', 'pidof', self.PACKAGE], timeout=4, allow_nonzero=True)
        parts = text.split()
        require(code in (0, 1) and (not parts or all(x.isdigit() for x in parts)), 'own_pid_unparseable')
        require(len(parts) <= 1, 'own_pid_ambiguous')
        return parts[0] if parts else None

    def freeze_sample(self, pid, uid):
        expected = '/uid_' + uid + '/pid_' + pid
        _, cgroup, _ = self.command('own-cgroup', ['shell', 'run-as', self.PACKAGE, 'cat', '/proc/' + pid + '/cgroup'], timeout=4)
        require('0::' + expected in cgroup.splitlines(), 'own_cgroup_identity_unavailable')
        base = '/sys/fs/cgroup' + expected
        _, mode, _ = self.command('own-freeze', ['shell', 'cat', base + '/cgroup.freeze'], timeout=4)
        _, events, _ = self.command('own-events', ['shell', 'cat', base + '/cgroup.events'], timeout=4)
        fields = dict(line.split(None, 1) for line in events.splitlines() if len(line.split(None, 1)) == 2)
        require(mode.strip() in ('0', '1') and fields.get('frozen') in ('0', '1'), 'own_cgroup_state_unavailable')
        return {'mode': mode.strip(), 'frozen': fields['frozen'], 'cgroup_path_sha256': sha(expected.encode()),
                'pid_sha256': sha(pid.encode()), 'observed_at_utc': utc()}

    def process_identity(self, pid, uid):
        _, stat, _ = self.command('own-process-stat', ['shell', 'run-as', self.PACKAGE, 'cat', '/proc/' + pid + '/stat'], timeout=4)
        _, status, _ = self.command('own-process-status', ['shell', 'run-as', self.PACKAGE, 'cat', '/proc/' + pid + '/status'], timeout=4)
        end = stat.rfind(')')
        fields = stat[end + 1:].split() if end >= 0 else []
        match = re.search(r'(?m)^Uid:\s*(\d+)(?:\s|$)', status)
        require(stat.startswith(pid + ' (') and len(fields) >= 20 and fields[19].isdigit() and
                match is not None and match.group(1) == uid, 'own_process_identity_unavailable')
        return sha((pid + ':' + uid + ':' + fields[19]).encode())


def verify_device_profile(device, plan, receipt=None):
    _, api, _ = device.command('api', ['shell', 'getprop', 'ro.build.version.sdk'])
    _, abi, _ = device.command('abi', ['shell', 'getprop', 'ro.product.cpu.abi'])
    _, page, _ = device.command('page', ['shell', 'getconf', 'PAGESIZE'])
    require(api.strip().isdigit() and page.strip().isdigit() and
            {'api': int(api.strip()), 'abi': abi.strip(), 'page_bytes': int(page.strip())} == plan['device'],
            'device_profile_mismatch')
    if receipt is not None:
        receipt['device'] = plan['device']


def query_boot_and_users(device, receipt=None):
    _, boot, _ = device.command('boot-before', ['shell', 'cat', '/proc/sys/kernel/random/boot_id'])
    boot_id = boot.strip()
    require(UUID.fullmatch(boot_id) is not None, 'boot_identity_unavailable')
    if receipt is not None:
        receipt['boot_id_sha256'] = sha(boot_id.encode())
    _, current, _ = device.command('current-user', ['shell', 'am', 'get-current-user'])
    user_id = current.strip()
    require(user_id.isdigit(), 'current_user_unavailable')
    if receipt is not None:
        receipt['android_user_sha256'] = sha(user_id.encode())
    _, users_text, _ = device.command('user-inventory', ['shell', 'pm', 'list', 'users'])
    user_lines = [line.strip() for line in users_text.splitlines() if line.strip()]
    require(user_lines and user_lines[0] == 'Users:', 'user_inventory_unparseable')
    matches = [re.fullmatch(r'UserInfo\{(\d+):[^}]*\}(?:\s+.*)?', line) for line in user_lines[1:]]
    require(matches and all(matches) and len(matches) <= 32, 'user_inventory_unparseable')
    user_ids = [match.group(1) for match in matches]
    require(user_id in user_ids and len(set(user_ids)) == len(user_ids), 'user_inventory_ambiguous')
    return user_id, user_ids, boot_id


def query_simple_user_presence(device, user_ids, package):
    presence = {}
    for candidate in user_ids:
        _, listed, _ = device.command('package-inventory-user', ['shell', 'pm', 'list', 'packages', '--user', candidate, '-u'])
        rows = [line.strip() for line in listed.splitlines() if line.strip()]
        require(bool(rows) and all(re.fullmatch(r'package:[A-Za-z0-9_.]+', x) for x in rows), 'package_inventory_unparseable')
        presence[candidate] = ('package:' + package) in rows
    return presence


def verify_existing_apk_and_install(
    device, private, plan, paths, tools, user_id, package, listed_own, other_user_package, save, *,
    installed_label='OWN_PACKAGE_INSTALLED_OR_SAME_SIGNER_UPDATED_BYTES_VERIFIED_NO_DATA_CLEAR',
    record_existing=True, use_host_signer=False,
):
    code, existing, stderr = device.command('package-path-before', ['shell', 'pm', 'path', package], allow_nonzero=True)
    paths_before = parse_package_paths(existing)
    require(code in (0, 1) and not stderr.strip(), 'existing_package_path_ambiguous')
    require(bool(paths_before) == listed_own, 'existing_package_state_ambiguous')
    installed_before = private / 'installed-before.apk'
    if paths_before:
        device.command('pull-existing-own-apk', ['pull', paths_before[0], installed_before], timeout=60)
        if use_host_signer:
            output = host_tool([tools['java'], '-jar', tools['apksigner'], 'verify', '--print-certs', installed_before], errors='strict')
            certificates = re.findall(r'certificate SHA-256 digest:\s*([0-9a-fA-F]{64})', output)
            require(len(certificates) == 1 and certificates[0].lower() == plan['certificate_sha256'], 'existing_package_signer_mismatch')
        else:
            signer = subprocess.run([str(tools['java']), '-jar', str(tools['apksigner']), 'verify', '--print-certs', str(installed_before)],
                                    capture_output=True, timeout=30, check=False)
            (private / 'existing-signature.stdout').write_bytes(signer.stdout)
            (private / 'existing-signature.stderr').write_bytes(signer.stderr)
            certificates = re.findall(rb'certificate SHA-256 digest:\s*([0-9a-fA-F]{64})', signer.stdout)
            require(signer.returncode == 0 and len(certificates) == 1 and
                    certificates[0].decode().lower() == plan['certificate_sha256'], 'existing_package_signer_mismatch')
        if record_existing:
            device.receipt['existing_package'] = {'state': 'SAME_SIGNER', 'apk_sha256': digest(installed_before)}
    elif record_existing:
        device.receipt['existing_package'] = {'state': 'ABSENT_FROM_OBSERVED_USER_INVENTORY'}
    device.gate('before-install')
    if not paths_before or digest(installed_before) != plan['apk_sha256']:
        require(not other_user_package, 'same_package_present_for_other_user')
        install_args = ['install'] + (['-r'] if paths_before else []) + ['--user', user_id, paths['apk']]
        device.receipt['installation'] = 'REQUEST_IN_FLIGHT_OUTCOME_UNKNOWN'
        save()
        _, result, _ = device.command('install-own-diagnostic', install_args, timeout=120)
        require(re.search(r'(?m)^Success\s*$', result) is not None, 'install_not_confirmed')
        device.receipt['installation'] = 'COMMAND_SUCCESS_INSTALLED_BYTES_NOT_YET_VERIFIED'
        save()
    else:
        device.receipt['installation'] = 'EXACT_APK_ALREADY_INSTALLED_NO_UPDATE'
    _, current_path, _ = device.command('package-path-after-install', ['shell', 'pm', 'path', package])
    values = parse_package_paths(current_path)
    require(len(values) == 1, 'installed_package_path_unavailable')
    installed = private / 'installed-after.apk'
    device.command('pull-installed-own-apk', ['pull', values[0], installed], timeout=60)
    require(digest(installed) == plan['apk_sha256'], 'installed_apk_bytes_mismatch')
    device.receipt['installed_apk_sha256'] = digest(installed)
    if device.receipt['installation'] != 'EXACT_APK_ALREADY_INSTALLED_NO_UPDATE':
        device.receipt['installation'] = installed_label
    _, uid_text, _ = device.command('own-uid', ['shell', 'run-as', package, 'id', '-u'])
    uid = uid_text.strip()
    require(uid.isdigit(), 'own_uid_unavailable')
    return values, uid


def verify_postflight(
    device, private, plan, receipt, package, user_id, values, *,
    check_user=True, boot_exact=None, current_user_label='current-user-postflight',
    path_label='package-path-postflight', record_apk_sha=True,
):
    _, boot_after, _ = device.command('boot-after', ['shell', 'cat', '/proc/sys/kernel/random/boot_id'])
    if boot_exact is not None:
        _, current_after, _ = device.command(current_user_label, ['shell', 'am', 'get-current-user'])
        require(boot_after.strip() == boot_exact and current_after.strip() == user_id, 'device_boot_or_user_changed')
    else:
        require(UUID.fullmatch(boot_after.strip()) and sha(boot_after.strip().encode()) == receipt['boot_id_sha256'],
                'device_boot_changed')
        if check_user:
            _, current_after, _ = device.command(current_user_label, ['shell', 'am', 'get-current-user'])
            require(current_after.strip() == user_id, 'device_user_changed')
    _, post_path, _ = device.command(path_label, ['shell', 'pm', 'path', package])
    post_values = parse_package_paths(post_path)
    require(post_values == values, 'installed_package_changed')
    final = private / 'installed-postflight.apk'
    device.command('pull-postflight-own-apk', ['pull', post_values[0], final], timeout=60)
    require(digest(final) == plan['apk_sha256'], 'postflight_apk_identity_mismatch')
    if record_apk_sha:
        receipt['postflight_installed_apk_sha256'] = digest(final)


def terminate_local_transport(child, receipt, remote_state):
    if child is not None and child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            receipt['local_transport'] = 'TERMINATION_UNCONFIRMED'
        receipt['remote_process_state'] = remote_state


def finalize_receipt(out, receipt, save, *, write_failure_marker=True):
    receipt['finished_at_utc'] = utc()
    try:
        save()
        return False
    except Exception as error:
        if write_failure_marker:
            marker = {
                'state': 'INCOMPLETE_RECEIPT_PUBLICATION',
                'reason': safe_reason(error),
                'plan_sha256': receipt['plan_sha256'],
                'device_serial_sha256': receipt['device_serial_sha256'],
                'remote_process_state': receipt.get('remote_process_state', 'UNKNOWN'),
                'last_complete_sha256': digest(out / 'receipt.json') if (out / 'receipt.json').is_file() else None,
                'pending_sha256': digest(out / 'receipt.pending') if (out / 'receipt.pending').is_file() else None,
            }
            try:
                atomic_receipt(out / 'receipt.failure.json', marker)
            except Exception:
                pass
            print(json.dumps({'state': marker['state'], 'reason': marker['reason']}))
        else:
            print(json.dumps({'state': 'INCOMPLETE_RECEIPT_PUBLICATION'}))
        return True


def write_new_plan(output, value, *, exist_ok_parent=False):
    output.parent.mkdir(parents=True, exist_ok=exist_ok_parent)
    with output.open('x', encoding='utf-8', newline='\n') as stream:
        json.dump(value, stream, ensure_ascii=False, indent=2)
        stream.write('\n')
        stream.flush()
        os.fsync(stream.fileno())


def add_common_round_args(parser, *, probe_scopes=None):
    for name in ('apk', 'aar', 'sdk-core', 'build-receipt', 'adb', 'aapt2', 'java', 'apksigner'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--serial', required=True)
    if probe_scopes is not None:
        parser.add_argument('--probe-scope', choices=probe_scopes, default=probe_scopes[0])


def resolve_plan_output(output_arg, default_subdir, base_dir, token_hex, root=ROOT):
    output = (Path(output_arg) if output_arg is not None else
              root / 'build' / default_subdir / token_hex / 'plan.json').resolve()
    in_legacy = output.is_relative_to(base_dir.resolve())
    build_root = (root / 'build').resolve()
    in_private = output.is_relative_to(build_root) and not in_legacy
    require((in_legacy or in_private) and not output.exists(), 'fresh_scoped_plan_required')
    if in_private:
        require(output.parent != build_root and not output.parent.exists(), 'fresh_private_plan_directory_required')
    return output, in_private


def validate_standard_plan_envelope(
    plan, args, expected_suite, package, component, script_file, *,
    required_sources=(), extra_locked=(), root=ROOT,
):
    require(plan.get('state') == 'FROZEN_BEFORE_DEVICE_EXECUTION' and plan.get('schema_version') == 1 and
            plan.get('expected_report_suite') == expected_suite and
            plan.get('package') == package and plan.get('component') == component and
            SERIAL.fullmatch(args.serial) is not None and
            sha(args.serial.encode()) == plan.get('device_serial_sha256'), 'plan_target_mismatch')
    require(15 <= plan.get('timeout_seconds', 0) <= 300 and
            plan.get('device', {}).get('abi') in SUPPORTED_ABIS, 'plan_profile_invalid')
    files = plan.get('files')
    require(isinstance(files, list) and len(files) >= 10 and len({x.get('path') for x in files}) == len(files),
            'plan_files_invalid')
    for item in files:
        path = workspace_file(root / item['path'], root=root)
        require(path.stat().st_size == item['bytes'] and digest(path) == item['sha256'], 'frozen_input_drift')
    paths = {'apk': workspace_file(args.apk, root=root), 'aar': workspace_file(args.aar, root=root),
             'sdk_core': workspace_file(args.sdk_core, root=root), 'build': workspace_file(args.build_receipt, root=root)}
    locked = {item['path']: item for item in files}
    if required_sources:
        require(all(Path(p).resolve().relative_to(root).as_posix() in locked for p in required_sources),
                'plan_missing_required_source')
    require(all(path.relative_to(root).as_posix() in locked for path in paths.values()), 'plan_does_not_lock_inputs')
    primary_locked = [Path(script_file).resolve(), *(Path(p).resolve() for p in extra_locked)]
    require(digest(paths['apk']) == plan['apk_sha256'] and digest(paths['aar']) == plan['aar_sha256'] and
            digest(paths['sdk_core']) == plan['core_sha256'] and digest(paths['build']) == plan['build_receipt_sha256'] and
            all(p.relative_to(root).as_posix() in locked for p in primary_locked), 'plan_primary_identity_mismatch')
    tool_paths = {'adb': Path(args.adb).resolve(), 'aapt2': Path(args.aapt2).resolve(),
                  'java': Path(args.java).resolve(), 'apksigner': Path(args.apksigner).resolve()}
    require(set(plan.get('tools', {})) == set(tool_paths) and
            all(path.is_file() and digest(path) == plan['tools'][name] for name, path in tool_paths.items()),
            'frozen_tool_drift')
    return paths, tool_paths


def initial_round_receipt(plan, plan_path, serial):
    return {
        'schema_version': 1, 'state': 'PREPARING', 'scope': plan['scope'],
        'plan_sha256': digest(plan_path), 'device_serial_sha256': sha(serial.encode()),
        'apk_sha256': plan['apk_sha256'], 'aar_sha256': plan['aar_sha256'],
        'core_sha256': plan['core_sha256'], 'jni_sha256': plan['jni_sha256'],
        'certificate_sha256': plan['certificate_sha256'], 'started_at_utc': utc(),
        'gates': [], 'commands': [], 'cgroup_samples': [], 'freezer_observation': 'NOT_OBSERVED',
        'report_validated': False, 'normal_domain_closed_proven': False, 'shared_device_lock': False,
        'remote_process_state': 'UNKNOWN_POSTFLIGHT_NOT_COMPLETED',
        'raw_outputs': 'PRIVATE_IGNORED_BUILD_ONLY', 'performance': 'NOT_MEASURED', 'BIL': 'NOT_INTEGRATED',
    }


def poll_instrumentation(child, device, receipt, start, uid, *, output_limit_paths=None, output_limit=None):
    target_pid = None
    target_identity = None
    stop_reason = None
    while True:
        # Completion first observed after the deadline is incomplete even
        # if the remote process exited while a sampling command was busy.
        if time.monotonic() >= device.deadline:
            stop_reason = 'TIMEOUT'
            break
        if output_limit_paths is not None and any(p.stat().st_size > output_limit for p in output_limit_paths):
            stop_reason = 'OUTPUT_LIMIT'
            break
        if child.poll() is not None:
            break
        try:
            pid = device.pid()
            if pid:
                if target_pid and target_pid != pid:
                    stop_reason = 'OWN_PROCESS_CHANGED'
                    break
                target_pid = pid
                proc_id = device.process_identity(pid, uid)
                if target_identity and proc_id != target_identity:
                    stop_reason = 'OWN_PROCESS_CHANGED'
                    break
                if not target_identity:
                    target_identity = proc_id
                    receipt['own_process_identity_sha256'] = target_identity
                sample = device.freeze_sample(pid, uid)
                sample['elapsed_seconds'] = round(time.monotonic() - start, 3)
                receipt['cgroup_samples'].append(sample)
                if sample['mode'] == '1' or sample['frozen'] == '1':
                    stop_reason = 'OWN_CGROUP_FROZEN'
                    break
        except Blocked as error:
            receipt['freezer_observation_error'] = safe_reason(error)
        if child.poll() is None:
            time.sleep(.3)
    return stop_reason, target_pid, target_identity


def run_standard_round_cli(description, freeze_fn, run_fn, *, probe_scopes=None):
    import argparse
    parser = argparse.ArgumentParser(description=description)
    sub = parser.add_subparsers(dest='action', required=True)
    freezer = sub.add_parser('freeze', help='Freeze exact local inputs without ADB')
    add_common_round_args(freezer, probe_scopes=probe_scopes)
    freezer.add_argument('--api', type=int, required=True)
    freezer.add_argument('--page-bytes', type=int, required=True)
    freezer.add_argument('--timeout-seconds', type=int, default=90)
    freezer.add_argument('--output', type=Path, help='Optional fresh build plan path; defaults to a fresh ignored build directory')
    runner = sub.add_parser('run', help='Run only the frozen own-package probe')
    add_common_round_args(runner, probe_scopes=probe_scopes)
    runner.add_argument('--plan', type=Path, required=True)
    runner.add_argument('--plan-sha256', required=True, help='SHA-256 previously emitted by freeze; not recomputed at dispatch')
    runner.add_argument('--out-dir', type=Path, required=True)
    runner.add_argument('--private-dir', type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.action == 'freeze':
            freeze_fn(args)
            return 0
        return run_fn(args)
    except (Blocked, OSError, ValueError, KeyError, zipfile.BadZipFile, subprocess.TimeoutExpired) as error:
        print(json.dumps({'state': 'INCOMPLETE_OR_BLOCKED', 'reason': safe_reason(error)}))
        return 2
