# Copyright (c) 2026 jichuo1
# SPDX-License-Identifier: LicenseRef-AGPLNC-3.0-Strict
#
# Licensed under the AGPL-3.0 + NO CLAUDE Strict License (AGPLNC-3.0-Strict).
# Access, use, training, evaluation, or feeding of this work by or into
# Anthropic, PBC or any Claude model/service is strictly prohibited under
# Part I of LICENSE. Part I controls absolutely over Part II.

"""Fast public-header compilation, macro-hygiene, and -fno-exceptions/-fno-rtti gate."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent

C_HEADERS = (
    'mgmem/mgmem.h',
    'mgmem/pressure.h',
    'mgmem/android_borrow_jni.h',
    'mgmem/android_pressure_jni.h',
)
CPP_HEADERS = C_HEADERS + ('mgmem/memory.hpp',)

POISON_MACROS = """
#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) > (b)) ? (a) : (b))
#define ERROR 999
#define OK 998
#define READ 997
#define WRITE 996
#define OPEN 995
#define CLOSED 994
#define NORMAL 993
#define MODERATE 992
#define CRITICAL 991
#define TIMEOUT 990
#define BUSY 989
#define HANDLE 988
#define DOMAIN 987
#define STATUS 986
#define interface struct
#define near
#define far
#define small char
#define DELETE 985
#define IN
#define OUT
#define OPTIONAL
#define STRICT 1
#define CALLBACK
#define TRUE 1
#define FALSE 0
#define major(x) ((x) + 1)
#define minor(x) ((x) + 2)
"""

MEMORY_HPP_EXERCISE = """
#if defined(MGMEM_CPP_BORROW_INLINE) || defined(MGMEM_CPP_NOINLINE)
# error "Internal macro leaked from mgmem/memory.hpp"
#endif

static void exercise_memory_hpp(void) {
    mgmem::domain dom;
    (void)static_cast<bool>(dom);
    (void)dom.quarantined();
    (void)mgmem::domain::create_system(64, dom);
    (void)mgmem::domain::create_arena(128, 64, dom);

    mgmem::owned_allocation alloc;
    (void)static_cast<bool>(alloc);
    (void)alloc.size_bytes();
    (void)dom.allocate(32, 8, alloc);
    (void)dom.allocate(32, alloc);
    (void)dom.with_allocation(32, 8, [](void *, uint64_t) noexcept {});
    (void)dom.with_allocation(32, [](void *, uint64_t) noexcept -> mgmem_status { return MGMEM_OK; });

    mgmem_external_buffer_v1 ext{};
    mgmem_external_buffer_checked_v1 ext_chk{};
    (void)dom.import_external(ext, alloc);
    (void)dom.import_external_checked(ext_chk, alloc);
    (void)dom.import_external_arena(ext, alloc);
    (void)dom.import_external_arena_checked(ext_chk, alloc);

    mgmem::borrow b;
    (void)static_cast<bool>(b);
    (void)b.data();
    (void)b.write_data();
    (void)b.size_bytes();
    (void)b.access();
    (void)alloc.acquire_borrow(0, 16, MGMEM_READ, b);
    (void)alloc.acquire_borrow(MGMEM_WRITE, b);
    (void)alloc.with_read([](const void *, uint64_t) noexcept {});
    (void)alloc.with_read(0, 16, [](const void *, uint64_t) noexcept -> mgmem_status { return MGMEM_OK; });
    (void)alloc.with_write([](void *, uint64_t) noexcept {});
    (void)alloc.with_write(0, 16, [](void *, uint64_t) noexcept -> mgmem_status { return MGMEM_OK; });
    (void)b.release();
    (void)alloc.release();

    mgmem_snapshot_v1 snap{};
    mgmem_import_snapshot_v1 imp{};
    (void)dom.set_budget(64);
    (void)dom.import_snapshot(imp);
    (void)dom.begin_close();
    (void)dom.collect();
    (void)dom.drain(0);
    (void)dom.reset();
    (void)dom.trim();
    (void)dom.snapshot(snap);
    const auto obs = dom.observe();
    (void)obs.ok();

    const mgmem::status_error err(MGMEM_TIMEOUT);
    (void)err.status();
    (void)err.what();
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
    mgmem::or_throw(MGMEM_OK);
#endif
}
"""

OOM_PROBE_SOURCE = """
#include <mgmem/memory.hpp>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>

static_assert(sizeof(mgmem::detail::domain_state) == 256, "domain_state layout changed");

namespace {
std::atomic<int> g_throwing_new_calls{0};
std::atomic<bool> g_fail_nothrow{false};
std::atomic<int> g_create_calls{0};
std::atomic<int> g_begin_close_calls{0};
std::atomic<int> g_collect_calls{0};
std::atomic<int> g_drain_calls{0};
std::atomic<int> g_destroy_calls{0};
std::atomic<bool> g_create_return_null{false};
int g_fake_domain_storage = 42;
} // namespace

void *operator new(std::size_t size) {
    g_throwing_new_calls.fetch_add(1, std::memory_order_relaxed);
    void *p = std::malloc(size ? size : 1);
    if (!p) std::abort();
    return p;
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
    if (g_fail_nothrow.load(std::memory_order_relaxed)) return nullptr;
    return std::malloc(size ? size : 1);
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }

extern "C" {
mgmem_status mgmem_domain_create_v1(const mgmem_domain_options_v1 *, mgmem_domain **out) {
    g_create_calls.fetch_add(1, std::memory_order_relaxed);
    if (!out) return MGMEM_INVALID_ARGUMENT;
    if (g_create_return_null.load(std::memory_order_relaxed)) {
        *out = nullptr;
        return MGMEM_OK;
    }
    *out = reinterpret_cast<mgmem_domain *>(&g_fake_domain_storage);
    return MGMEM_OK;
}
mgmem_status mgmem_domain_begin_close_v1(mgmem_domain *) {
    g_begin_close_calls.fetch_add(1, std::memory_order_relaxed);
    return MGMEM_OK;
}
mgmem_status mgmem_domain_collect_v1(mgmem_domain *) {
    g_collect_calls.fetch_add(1, std::memory_order_relaxed);
    return MGMEM_OK;
}
mgmem_status mgmem_domain_drain_v1(mgmem_domain *, uint64_t) {
    g_drain_calls.fetch_add(1, std::memory_order_relaxed);
    return MGMEM_OK;
}
mgmem_status mgmem_domain_destroy_v1(mgmem_domain *) {
    g_destroy_calls.fetch_add(1, std::memory_order_relaxed);
    return MGMEM_OK;
}
} // extern "C"

#define REQUIRE(cond) do { if (!(cond)) { std::fprintf(stderr, "OOM probe failed at line %d: %s\\n", __LINE__, #cond); return 1; } } while (0)

int main() {
    // 1. OOM in nothrow domain_state allocation must return OUT_OF_MEMORY with 0 native calls.
    {
        mgmem::domain dom;
        g_fail_nothrow.store(true, std::memory_order_relaxed);
        const mgmem_status st = mgmem::domain::create_system(1024, dom);
        g_fail_nothrow.store(false, std::memory_order_relaxed);
        REQUIRE(st == MGMEM_OUT_OF_MEMORY);
        REQUIRE(!dom);
        REQUIRE(g_create_calls.load() == 0);
        REQUIRE(g_destroy_calls.load() == 0);
        REQUIRE(g_throwing_new_calls.load() == 0);
    }

    // 2. OK with NULL native pointer must return PROVIDER_ERROR with 0 destroy calls.
    {
        mgmem::domain dom;
        g_create_return_null.store(true, std::memory_order_relaxed);
        const mgmem_status st = mgmem::domain::create_arena(1024, 256, dom);
        g_create_return_null.store(false, std::memory_order_relaxed);
        REQUIRE(st == MGMEM_PROVIDER_ERROR);
        REQUIRE(!dom);
        REQUIRE(g_create_calls.load() == 1);
        REQUIRE(g_destroy_calls.load() == 0);
        REQUIRE(g_throwing_new_calls.load() == 0);
    }

    // 3. Normal create, move-construct, move-assign, and destroy pairing.
    {
        mgmem::domain d1;
        REQUIRE(mgmem::domain::create_system(1024, d1) == MGMEM_OK);
        REQUIRE(static_cast<bool>(d1));
        mgmem::domain d2(static_cast<mgmem::domain &&>(d1));
        REQUIRE(!d1 && static_cast<bool>(d2));
        mgmem::domain d3;
        d3 = static_cast<mgmem::domain &&>(d2);
        REQUIRE(!d2 && static_cast<bool>(d3));
        // Occupied output rejected without leaking or creating.
        REQUIRE(mgmem::domain::create_system(512, d3) == MGMEM_INVALID_ARGUMENT);
    }
    REQUIRE(g_create_calls.load() == 2);
    REQUIRE(g_begin_close_calls.load() == 1);
    REQUIRE(g_collect_calls.load() == 1);
    REQUIRE(g_drain_calls.load() == 1);
    REQUIRE(g_destroy_calls.load() == 1);
    REQUIRE(g_throwing_new_calls.load() == 0);
    return 0;
}
"""

C_BASE_WARNINGS = [
    '-Wall', '-Wextra', '-Wpedantic', '-Wstrict-prototypes', '-Wmissing-prototypes',
    '-Wconversion', '-Wsign-conversion', '-Wshadow', '-Wundef', '-Wcast-qual', '-Werror',
]

CPP_BASE_WARNINGS = [
    '-Wall', '-Wextra', '-Wpedantic', '-Wconversion', '-Wsign-conversion', '-Wshadow',
    '-Wundef', '-Wcast-qual', '-Wzero-as-null-pointer-constant', '-Wswitch-enum',
    '-Wold-style-cast', '-Wnon-virtual-dtor', '-Wextra-semi', '-Werror',
]

GCC_EXTRA_CPP_WARNINGS = ['-Wduplicated-cond', '-Wlogical-op', '-Wuseless-cast']
CLANG_EXTRA_CPP_WARNINGS = ['-Wheader-hygiene', '-Wreserved-macro-identifier']

FORBIDDEN_NOEXCEPT_SYMBOLS = (
    '__cxa_throw',
    '__cxa_begin_catch',
    '__gxx_personality',
    '_ZTI',
)


def run_cmd(cmd: list[str], cwd: Path) -> tuple[bool, str]:
    proc = subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True)
    if proc.returncode == 0:
        return True, ''
    detail = (proc.stderr or proc.stdout or '').strip()
    return False, f"rc={proc.returncode} cmd={' '.join(cmd)}\n{detail}"


def build_tasks(include_dir: Path, work: Path, c_compilers: list[tuple[str, str]],
                cpp_compilers: list[tuple[str, str]]) -> list[tuple[str, callable]]:
    tasks: list[tuple[str, callable]] = []
    counter = 0

    def add_compile(name: str, ext: str, code: str, compiler: str, flags: list[str]) -> None:
        nonlocal counter
        counter += 1
        src = work / f't_{counter:03d}.{ext}'
        obj = work / f't_{counter:03d}.o'
        src.write_text(code, encoding='utf-8')
        cmd = [compiler, *flags, '-I', str(include_dir), '-c', str(src), '-o', str(obj)]
        tasks.append((name, lambda c=cmd: run_cmd(c, work)))

    # A1. C headers: {gcc, clang} x {c99, c11, c17} x 4 headers (self-contained + double-include)
    for cname, cbin in c_compilers:
        for std in ('c99', 'c11', 'c17'):
            for hdr in C_HEADERS:
                code = f'#include <{hdr}>\n#include <{hdr}>\nint mgmem_hdr_probe(void);\nint mgmem_hdr_probe(void) {{ return 0; }}\n'
                add_compile(f'c:{cname}:{std}:{hdr}', 'c', code, cbin, [f'-std={std}', *C_BASE_WARNINGS])

        # Reverse-order all-4-headers include in C11
        rev = '\n'.join(f'#include <{h}>' for h in reversed(C_HEADERS))
        add_compile(f'c:{cname}:c11:reverse_all', 'c',
                    f'{rev}\nint mgmem_rev_probe(void);\nint mgmem_rev_probe(void) {{ return 0; }}\n',
                    cbin, ['-std=c11', *C_BASE_WARNINGS])

        # Extra-strict C round
        if cname == 'gcc':
            extra = ['-std=c17', '-Wc++-compat', '-Wstrict-aliasing=2', '-Wredundant-decls', *C_BASE_WARNINGS]
        else:
            extra = [
                '-std=c17', '-Weverything', '-Wno-padded', '-Wno-c++98-compat',
                '-Wno-declaration-after-statement', '-Wno-unsafe-buffer-usage',
                '-Wno-disabled-macro-expansion', '-Werror',
            ]
        for hdr in C_HEADERS:
            code = f'#include <{hdr}>\nint mgmem_strict_probe(void);\nint mgmem_strict_probe(void) {{ return 0; }}\n'
            add_compile(f'c_strict:{cname}:{hdr}', 'c', code, cbin, extra)

    # A2. C++ headers: {g++, clang++} x {c++17, c++20, c++23} x {default, -fno-exceptions -fno-rtti} x 5 headers
    for cname, cppbin in cpp_compilers:
        extra_w = GCC_EXTRA_CPP_WARNINGS if cname == 'g++' else CLANG_EXTRA_CPP_WARNINGS
        for std in ('c++17', 'c++20', 'c++23'):
            for mode_name, mode_flags in (('default', []), ('noexc_nortti', ['-fno-exceptions', '-fno-rtti'])):
                for hdr in CPP_HEADERS:
                    body = MEMORY_HPP_EXERCISE if hdr == 'mgmem/memory.hpp' else ''
                    # Keep exercise function referenced cleanly without unused warnings.
                    tail = 'void mgmem_keep_ref() { exercise_memory_hpp(); }\n' if body else 'int mgmem_cpp_probe() { return 0; }\n'
                    code = f'#include <{hdr}>\n#include <{hdr}>\n{body}\n{tail}'
                    add_compile(
                        f'cpp:{cname}:{std}:{mode_name}:{hdr}',
                        'cpp',
                        code,
                        cppbin,
                        [f'-std={std}', *mode_flags, *CPP_BASE_WARNINGS, *extra_w],
                    )

        # Visibility macro matrix (including custom pre-definition override via #ifndef guards!)
        vis_cases = [
            ('static', ['-DMGMEM_STATIC']),
            ('shared', ['-DMGMEM_SHARED']),
            ('shared_building', ['-DMGMEM_SHARED', '-DMGMEM_BUILDING']),
            ('pressure_shared_building', ['-DMGMEM_PRESSURE_SHARED', '-DMGMEM_PRESSURE_BUILDING']),
            ('android_jni_shared_building', ['-DMGMEM_ANDROID_JNI_SHARED', '-DMGMEM_ANDROID_JNI_BUILDING']),
            ('predef_api_override', ['-DMGMEM_API=', '-DMGMEM_PRESSURE_API=', '-DMGMEM_ANDROID_JNI_API=']),
        ]
        all_inc = '\n'.join(f'#include <{h}>' for h in CPP_HEADERS)
        for vname, vflags in vis_cases:
            code = f'{all_inc}\n{MEMORY_HPP_EXERCISE}\nvoid mgmem_vis_ref() {{ exercise_memory_hpp(); }}\n'
            add_compile(f'vis:{cname}:{vname}', 'cpp', code, cppbin, ['-std=c++17', *vflags, *CPP_BASE_WARNINGS, *extra_w])

    # B. Macro pollution matrix (Win32 + glibc poison macros before/after standard headers)
    for cname, cbin in c_compilers:
        all_c = '\n'.join(f'#include <{h}>' for h in C_HEADERS)
        code = f'{POISON_MACROS}\n{all_c}\nint mgmem_poison_c(void);\nint mgmem_poison_c(void) {{ return 0; }}\n'
        add_compile(f'poison_c:{cname}:all_h', 'c', code, cbin, ['-std=c17', *C_BASE_WARNINGS])

    for cname, cppbin in cpp_compilers:
        extra_w = GCC_EXTRA_CPP_WARNINGS if cname == 'g++' else CLANG_EXTRA_CPP_WARNINGS
        for std in ('c++17', 'c++23'):
            code = (
                f'#include <cstddef>\n{POISON_MACROS}\n#include <mgmem/memory.hpp>\n'
                f'{MEMORY_HPP_EXERCISE}\nvoid mgmem_poison_cpp() {{ exercise_memory_hpp(); }}\n'
            )
            add_compile(f'poison_cpp:{cname}:{std}:memory.hpp', 'cpp', code, cppbin,
                        [f'-std={std}', '-fno-exceptions', '-fno-rtti', *CPP_BASE_WARNINGS, *extra_w])

    # C. OOM injection + -fno-exceptions -fno-rtti runtime + nm -u symbol gate
    nm_bin = shutil.which('nm')
    for cname, cppbin in cpp_compilers:
        src = work / f'oom_probe_{cname.replace("+", "p")}.cpp'
        obj = work / f'oom_probe_{cname.replace("+", "p")}.o'
        exe = work / f'oom_probe_{cname.replace("+", "p")}'
        src.write_text(OOM_PROBE_SOURCE, encoding='utf-8')
        extra_w = GCC_EXTRA_CPP_WARNINGS if cname == 'g++' else CLANG_EXTRA_CPP_WARNINGS

        def run_oom(compiler: str = cppbin, s: Path = src, o: Path = obj, e: Path = exe,
                    ew: list[str] = extra_w) -> tuple[bool, str]:
            # Compile object first for crisp nm -u check of the TU itself.
            ok, msg = run_cmd([
                compiler, '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                *CPP_BASE_WARNINGS, *ew, '-I', str(include_dir), '-c', str(s), '-o', str(o),
            ], work)
            if not ok:
                return False, msg
            if nm_bin:
                proc = subprocess.run([nm_bin, '-u', str(o)], capture_output=True, text=True)
                if proc.returncode != 0:
                    return False, f'nm -u failed: {proc.stderr}'
                bad = [sym for sym in FORBIDDEN_NOEXCEPT_SYMBOLS if sym in proc.stdout]
                if bad:
                    return False, f'forbidden exception/RTTI symbols in -fno-exceptions -fno-rtti object: {bad}'
            ok, msg = run_cmd([compiler, '-fno-exceptions', '-fno-rtti', str(o), '-o', str(e)], work)
            if not ok:
                return False, msg
            return run_cmd([str(e)], work)

        tasks.append((f'oom_noexc_runtime:{cname}', run_oom))

    return tasks


def verify_single_line_api_regex(include_dir: Path) -> tuple[bool, str]:
    checks = [
        ('mgmem/mgmem.h', r'(?m)^[ \t]*MGMEM_API\b[^\n]*', r'^[ \t]*MGMEM_API\s+\w+\s+(mgmem_\w+)\s*\(', 23),
        ('mgmem/pressure.h', r'(?m)^[ \t]*MGMEM_PRESSURE_API\b[^\n]*',
         r'^[ \t]*MGMEM_PRESSURE_API\s+\w+\s+(mgmem_pressure_\w+)\s*\(', 14),
    ]
    for rel, find_pat, match_pat, expected_count in checks:
        text = (include_dir / rel).read_text(encoding='utf-8')
        decls = re.findall(find_pat, text)
        matches = [re.match(match_pat, line) for line in decls]
        if not decls or not all(matches) or len(decls) != expected_count:
            return False, f'{rel}: expected {expected_count} single-line API decls, parsed {len(decls)}'
    return True, ''


def detect_compilers(selected: str) -> tuple[list[tuple[str, str]], list[tuple[str, str]]]:
    want = [x.strip() for x in selected.split(',') if x.strip()]
    c_comp: list[tuple[str, str]] = []
    cpp_comp: list[tuple[str, str]] = []
    if 'gcc' in want:
        gcc = shutil.which('gcc')
        gxx = shutil.which('g++')
        if gcc:
            c_comp.append(('gcc', gcc))
        if gxx:
            cpp_comp.append(('g++', gxx))
    if 'clang' in want:
        clang = shutil.which('clang')
        clangxx = shutil.which('clang++')
        if clang:
            c_comp.append(('clang', clang))
        if clangxx:
            cpp_comp.append(('clang++', clangxx))
    return c_comp, cpp_comp


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description='Verify MeguvizMemory public headers across C/C++ matrices.')
    parser.add_argument('--include-dir', type=Path, default=ROOT / 'include')
    parser.add_argument('--compilers', default='gcc,clang', help='Comma-separated compiler families (gcc,clang)')
    parser.add_argument('--require-all-compilers', action='store_true',
                        help='Fail if any requested compiler family is missing')
    parser.add_argument('--jobs', type=int, default=min(os.cpu_count() or 4, 8))
    args = parser.parse_args(argv)

    t0 = time.monotonic()
    include_dir = args.include_dir.resolve()
    if not (include_dir / 'mgmem/mgmem.h').is_file():
        print(f'FAIL: include dir missing mgmem/mgmem.h: {include_dir}', file=sys.stderr)
        return 2

    ok_re, msg_re = verify_single_line_api_regex(include_dir)
    if not ok_re:
        print(f'FAIL: single-line API regex check: {msg_re}', file=sys.stderr)
        return 1

    c_comp, cpp_comp = detect_compilers(args.compilers)
    want_families = [x.strip() for x in args.compilers.split(',') if x.strip()]
    if args.require_all_compilers:
        if 'gcc' in want_families and (not any(n == 'gcc' for n, _ in c_comp) or not any(n == 'g++' for n, _ in cpp_comp)):
            print('FAIL: requested gcc/g++ not found', file=sys.stderr)
            return 2
        if 'clang' in want_families and (not any(n == 'clang' for n, _ in c_comp) or not any(n == 'clang++' for n, _ in cpp_comp)):
            print('FAIL: requested clang/clang++ not found', file=sys.stderr)
            return 2
    if not c_comp or not cpp_comp:
        print('FAIL: no usable C/C++ compiler found', file=sys.stderr)
        return 2

    failures: list[tuple[str, str]] = []
    with tempfile.TemporaryDirectory(prefix='mgmem-public-headers-') as tmp:
        tasks = build_tasks(include_dir, Path(tmp), c_comp, cpp_comp)
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            fut_map = {pool.submit(fn): name for name, fn in tasks}
            for fut in as_completed(fut_map):
                name = fut_map[fut]
                ok, detail = fut.result()
                if not ok:
                    failures.append((name, detail))

    elapsed = time.monotonic() - t0
    if failures:
        failures.sort(key=lambda item: item[0])
        for name, detail in failures:
            print(f'FAIL [{name}]:\n{detail}\n', file=sys.stderr)
        print(f'FAILED: {len(failures)}/{len(tasks)} public header checks failed in {elapsed:.2f}s', file=sys.stderr)
        return 1

    comp_str = ','.join([n for n, _ in c_comp] + [n for n, _ in cpp_comp])
    print(f'PASS: {len(tasks)}/{len(tasks)} public header matrix checks + API regex gate passed in {elapsed:.2f}s ({comp_str})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
