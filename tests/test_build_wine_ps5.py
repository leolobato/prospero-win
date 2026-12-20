#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""The PS5 Wine patch series is well-formed and applied in numeric order."""
from __future__ import annotations
import os
import re
import shlex
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/build_wine_ps5.sh"
PATCH = "Subject: [PATCH] test\n---\n"


def check(names: list[str], contents: str = PATCH) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory() as directory:
        for name in names:
            (Path(directory) / name).write_text(contents)
        return subprocess.run(["sh", str(SCRIPT), "--check-patches", "--patches", directory],
                              capture_output=True, text=True)


def check_patched_pe_staging() -> None:
    # Execute the real staging stanza with a fake compiler backend. This checks
    # both architecture targets, emitted bytes, stale staging cleanup and errors
    # without requiring the SDK/full Wine rebuild for this focused contract.
    text = SCRIPT.read_text()
    # Every assignment, in order: later lines append to the list.
    modules = ''.join(re.findall(r'^PE_MODULES="[^"\n]+"\n', text, re.M))
    block = text.split('# The patched PE modules,', 1)[1].split('# The PRX link.', 1)[0]
    block = block[block.index('rm -rf'):]
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        build, work = base / 'build', base / 'work'
        build.mkdir(); work.mkdir()
        stale = work / 'pe/i386-windows/stale.dll'
        stale.parent.mkdir(parents=True); stale.write_bytes(b'old')
        env = dict(os.environ, PW_PE_BUILD=str(build), PW_PE_WORK=str(work))
        setup = """
set -eu
build=$PW_PE_BUILD
work=$PW_PE_WORK
jobs=1
cflags="-O2 -ffile-prefix-map=$work=/build/prospero-wine"
media_root=
pe_epoch=1234567890
cc_launcher=
status=0
# A make that builds every target it is given except PW_PE_FAIL_TARGET, as
# -k does, and fails if one failed.
make() {
    printf '%s\n' "${SOURCE_DATE_EPOCH:-unset}" >> "$work/calls"
    result=0
    while [ $# -gt 0 ]; do
        case "$1" in
        -C) shift ;;
        *_CFLAGS=*) printf '%s\n' "$1" >> "$work/cflags" ;;
        -*) ;;
        *)
            printf '%s\n' "$1" >> "$work/requests"
            if [ "$1" = "${PW_PE_FAIL_TARGET:-}" ]; then
                result=17
            else
                mkdir -p "$build/$(dirname "$1")"
                printf 'MZfresh:%s' "$1" > "$build/$1"
            fi ;;
        esac
        shift
    done
    return $result
}
"""
        script = setup + modules + block + '\nprintf "%s" "$status" > "$work/status"\n'
        result = subprocess.run(['sh'], input=script, env=env, capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert not stale.exists()
        requests = (work / 'requests').read_text().splitlines()
        compile_flags = (work / 'cflags').read_text().splitlines()
        # One make run for every module of both architectures, linked at the
        # pinned epoch, and the assembler gets the work folder's map too.
        assert (work / 'calls').read_text().splitlines() == ['1234567890']
        for arch in ('i386', 'x86_64'):
            assert (f'{arch}_CFLAGS=-O2 -ffile-prefix-map={work}=/build/prospero-wine '
                    f'-Wa,--debug-prefix-map={work}=/build/prospero-wine') in compile_flags
        for arch in ('i386', 'x86_64'):
            target = f'dlls/winevulkan/{arch}-windows/winevulkan.dll'
            assert requests.count(target) == 1
            assert (work / f'pe/{arch}-windows/winevulkan.dll').read_bytes() == ('MZfresh:' + target).encode()
        for arch in ('i386', 'x86_64'):
            for module in ('ntdll', 'win32u', 'rtworkq', 'xaudio2_7', 'xactengine3_7'):
                assert requests.count(f'dlls/{module}/{arch}-windows/{module}.dll') == 1
                if module == 'rtworkq':
                    target = f'dlls/{module}/{arch}-windows/{module}.dll'
                    assert (work / f'pe/{arch}-windows/{module}.dll').read_bytes() == ('MZfresh:' + target).encode()
        assert requests.count('dlls/wow64/x86_64-windows/wow64.dll') == 1
        assert 'dlls/wow64/i386-windows/wow64.dll' not in requests
        assert (work / 'status').read_text() == '0'
        failed = 'dlls/winevulkan/i386-windows/winevulkan.dll'
        (build / failed).unlink()
        (work / 'calls').unlink()
        env['PW_PE_FAIL_TARGET'] = failed
        result = subprocess.run(['sh'], input=script, env=env, capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert (work / 'status').read_text() == '17'
        assert not (work / 'pe/i386-windows/winevulkan.dll').exists()
        # The other modules still build and are staged.
        assert (work / 'pe/x86_64-windows/winevulkan.dll').exists()
        assert (work / 'pe/i386-windows/rtworkq.dll').exists()


def check_input_key() -> None:
    # Execute the real input-key stanza against a scratch checkout and scratch
    # inputs: the key is stable, follows every input it hashes, and is absent
    # while the checkout has changes git does not record.
    text = SCRIPT.read_text()
    start = text.index('pe_epoch=${SOURCE_DATE_EPOCH')
    block = text[start:text.index('if [ "$print_key" -eq 1 ]; then', start)]
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        root, sdk, tools, media = base / 'root', base / 'sdk', base / 'host/tools', base / 'media'
        for path in (root, sdk / 'bin', sdk / 'target', tools, media):
            path.mkdir(parents=True)
        # A clang driver: its resource folder holds its headers; -### names what it runs.
        resource, real_clang = base / 'clang/resource', base / 'clang/bin/clang'
        resource.mkdir(parents=True); real_clang.parent.mkdir(parents=True)
        (resource / 'stddef.h').write_text('a'); real_clang.write_text('clang-1')
        clang = sdk / 'bin/prospero-clang'
        clang.write_text('#!/bin/sh\ncase "$1" in\n'
                         '--version) echo "clang version 18.1.8" ;;\n'
                         f'-print-resource-dir) echo {resource} ;;\n'
                         f'-###) echo \' "{real_clang}" "-cc1"\' >&2 ;;\nesac\n')
        clang.chmod(0o755)
        (sdk / 'target/libc.a').write_bytes(b'libc')
        # A MinGW gcc in the GNU cross layout: bin/, lib/gcc/<triple>/<version>, <triple>/.
        gcc_root = base / 'mingw'
        gcc_lib = gcc_root / 'lib/gcc/x86_64-w64-mingw32/13'
        for path in (gcc_root / 'bin', gcc_lib, gcc_root / 'x86_64-w64-mingw32/lib'):
            path.mkdir(parents=True)
        (gcc_lib / 'cc1').write_text('cc1'); (gcc_lib / 'libgcc.a').write_text('libgcc')
        (gcc_root / 'x86_64-w64-mingw32/lib/libmsvcrt.a').write_text('crt')
        for name in ('x86_64-w64-mingw32-as', 'x86_64-w64-mingw32-ld'):
            (gcc_root / 'bin' / name).write_text(name)
        gcc = gcc_root / 'bin/x86_64-w64-mingw32-gcc'
        gcc.write_text('#!/bin/sh\ncase "$1" in\n'
                       '--version) echo "x86_64-w64-mingw32-gcc (GCC) 13" ;;\n'
                       f'-print-libgcc-file-name) echo {gcc_lib}/libgcc.a ;;\n'
                       '-dumpmachine) echo x86_64-w64-mingw32 ;;\n'
                       f'-print-prog-name=as) echo {gcc_root}/bin/x86_64-w64-mingw32-as ;;\n'
                       f'-print-prog-name=ld) echo {gcc_root}/bin/x86_64-w64-mingw32-ld ;;\n'
                       f'-###) echo \' {gcc_lib}/cc1 -quiet\' >&2 ;;\nesac\n')
        gcc.chmod(0o755)
        radv_sdk = base / 'radv/.deps/native/ps5-payload-sdk/target/lib'
        radv_sdk.mkdir(parents=True); (radv_sdk / 'libkernel.so').write_text('stub')
        # Only the tools the stanza needs, so the real compilers on this machine are not hashed.
        path_dir = base / 'path'
        path_dir.mkdir()
        for tool in ('sh', 'git', 'sha256sum', 'find', 'sort', 'xargs', 'cut', 'sed', 'head', 'cat', 'uname',
                     'grep', 'tr', 'dirname', 'env', 'printf'):
            found = shutil.which(tool)
            if found:
                (path_dir / tool).symlink_to(found)
        (tools / 'winebuild').write_bytes(b'winebuild')
        (media / 'libgst.a').write_bytes(b'gst')
        env = {key: value for key, value in os.environ.items() if not key.startswith('GIT_')}
        env.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t',
                   GIT_COMMITTER_EMAIL='t@t', GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1',
                   SOURCE_DATE_EPOCH='1234567890')
        env.pop('CFLAGS', None)
        env['PATH'] = f'{gcc_root / "bin"}:{path_dir}'
        for name in ('CPATH', 'C_INCLUDE_PATH', 'LIBRARY_PATH', 'LDFLAGS', 'CPPFLAGS'):
            env.pop(name, None)
        def git(*args: str) -> None:
            subprocess.run(['git', '-C', str(root), *args], env=env, check=True, capture_output=True)
        git('init', '-q'); (root / 'a.txt').write_text('a'); git('add', 'a.txt'); git('commit', '-q', '-m', 'a')
        setup = f"""
set -eu
fail() {{ echo "$*" >&2; exit 1; }}
root={shlex.quote(str(root))}
WINE_COMMIT=490f6d5dcbb2a5047345b8af88d114bbcaad69a8
source_dir=/absent
patches={shlex.quote(str(root))}
sdk={shlex.quote(str(sdk))}
host_tools={shlex.quote(str(base / 'host'))}
foundation=/absent
prx_foundation=
ps5vk_sdk=
radv={shlex.quote(str(base / 'radv'))}
media_root={shlex.quote(str(media))}
work={shlex.quote(str(base / 'work'))}
ccache=${{PW_CCACHE:-0}}
"""
        script = setup + block + 'printf "%s" "$input_key"\n'
        def key() -> str:
            result = subprocess.run(['sh'], input=script, env=env, capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            return result.stdout
        first = key()
        assert len(first) == 64 and key() == first
        changes = [lambda: (sdk / 'target/libc.a').write_bytes(b'libc2'),
                   lambda: (tools / 'winebuild').write_bytes(b'winebuild2'),
                   lambda: (media / 'libgst.a').write_bytes(b'gst2'),
                   lambda: env.update(CFLAGS='-O3'),
                   lambda: env.update(SOURCE_DATE_EPOCH='1'),
                   lambda: env.update(PW_CCACHE='1'),
                   lambda: (resource / 'stddef.h').write_text('b'),
                   lambda: real_clang.write_text('clang-2'),
                   lambda: (gcc_lib / 'cc1').write_text('cc1-2'),
                   lambda: (gcc_lib / 'libgcc.a').write_text('libgcc-2'),
                   lambda: (gcc_root / 'x86_64-w64-mingw32/lib/libmsvcrt.a').write_text('crt-2'),
                   lambda: (gcc_root / 'bin/x86_64-w64-mingw32-as').write_text('as-2'),
                   lambda: (gcc_root / 'bin/x86_64-w64-mingw32-ld').write_text('ld-2'),
                   lambda: (radv_sdk / 'libkernel.so').write_text('stub-2'),
                   lambda: env.update(CPATH='/x'),
                   lambda: ((root / 'a.txt').write_text('b'), git('commit', '-q', '-am', 'b'))]
        seen = {first}
        for change in changes:
            change()
            now = key()
            assert len(now) == 64 and now not in seen, change
            seen.add(now)
        (root / 'a.txt').write_text('dirty')
        assert key() == ''
        (root / 'a.txt').write_text('b'); (root / 'new.txt').write_text('untracked')
        assert key() == ''


def check_protocol_step() -> None:
    # #894: the series is checked against stock Wine's protocol right after it
    # is applied, before anything compiles.
    text = SCRIPT.read_text()
    applied = text.index('git -C "$tree" apply --index "$patches/$patch"')
    check = text.index('python3 "$root/tools/check_server_protocol.py" "$source_dir" "$tree" ||')
    assert applied < check < text.index('tools/stage_vk_batch.py'), 'protocol check not right after the patches'


def check_input_key_publication() -> None:
    # Execute the real closing stanza: only a complete build (make, report and
    # PRX link all good) writes <work>/input-key; a failed report stops.
    text = SCRIPT.read_text()
    start = text.index('[ "$status" -eq 0 ] || fail "build failed')
    block = text[start:text.index('echo "report: $work/report.json"', start)]
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        def run(prx_status: str, title_status: int, key: str = 'k' * 64) -> subprocess.CompletedProcess[str]:
            for name in ('input-key', 'input-key.txt'):
                (work / name).unlink(missing_ok=True)
            script = (f'set -eu\nfail() {{ echo "$*" >&2; exit 1; }}\nwork={shlex.quote(str(work))}\n'
                      f'root=/r\nprx=/p\nstatus=0\ntitle_status={title_status}\n'
                      f'prx_status={shlex.quote(prx_status)}\ninput_key={key}\nmaterial=m\n' + block)
            return subprocess.run(['sh'], input=script, capture_output=True, text=True)
        result = run('0', 0)
        assert result.returncode == 0 and (work / 'input-key').read_text() == 'k' * 64 + '\n', result.stderr
        result = run('0', 4)  # raw-syscall warning only
        assert result.returncode == 0 and (work / 'input-key').exists(), result.stderr
        result = run('skipped: no built ps5-native-tool in /f', 0)
        assert result.returncode == 0 and not (work / 'input-key').exists(), result.stderr
        assert 'input key: none (PRX link skipped' in result.stdout, result.stdout
        result = run('0', 1)  # the report itself failed
        assert result.returncode != 0 and 'report failed' in result.stderr and not (work / 'input-key').exists()
        result = run('0', 0, key='')
        assert result.returncode == 0 and not (work / 'input-key').exists()


def check_ccache_settings() -> None:
    # Execute the real compiler-cache stanza: with --ccache the compilers go
    # through ccache, which shares objects between work folders (base
    # directory, no current-directory hash, prefix maps out of the hash);
    # without it nothing changes; without ccache on PATH it stops.
    text = SCRIPT.read_text()
    start = text.index('# Compiler cache (--ccache)')
    block = text[start:text.index('# Reconfigure whenever', start)]
    with tempfile.TemporaryDirectory() as directory:
        bin_dir = Path(directory) / 'bin'
        bin_dir.mkdir()
        (bin_dir / 'ccache').write_text('#!/bin/sh\n'); (bin_dir / 'ccache').chmod(0o755)
        script = ('set -eu\nfail() { echo "$*" >&2; exit 1; }\nwork=$PW_WORK\nccache=$PW_CCACHE\n'
                  'cflags="-O2 -ffile-prefix-map=$work=/build/prospero-wine"\n' + block +
                  'printf "[%s]|%s|%s|%s|%s|%s\\n" "$cc_launcher" "${CCACHE_BASEDIR:-}" "${CCACHE_NOHASHDIR:-}" '
                  '"${CCACHE_IGNOREOPTIONS:-}" "$cflags" "${CCACHE_NAMESPACE:-}"\n')
        script_file = Path(directory) / 'script.sh'
        script_file.write_text(script)
        def run(cache: str, path: str, ignore: str = '', work: str = '/w/one') -> subprocess.CompletedProcess[str]:
            # The digest needs the usual tools; the no-ccache cases search an empty PATH.
            env = {'PATH': f"{path}:{os.environ['PATH']}" if cache == '1' and path != system else path,
                   'PW_CCACHE': cache, 'PW_WORK': work}
            if ignore: env['CCACHE_IGNOREOPTIONS'] = ignore
            return subprocess.run(['/bin/sh', str(script_file)], env=env, capture_output=True, text=True)
        empty = Path(directory) / 'empty'
        empty.mkdir()
        system = str(empty)  # the stanza needs no program but ccache
        result = run('1', f'{bin_dir}:{system}', '-fkeep')
        assert result.returncode == 0, result.stderr
        launcher, basedir, nohash, ignore, cflags, namespace = result.stdout.strip().split('|')
        assert launcher == '[ccache ]' and basedir == '/w/one' and nohash == '1'
        # The relative paths ccache passes map to the same name as the work folder.
        assert cflags == ('-O2 -ffile-prefix-map=/w/one=/build/prospero-wine -ffile-prefix-map=..=/build/prospero-wine '
                          '-fmacro-prefix-map=..=/build/prospero-wine'), cflags
        # Work folders share a namespace; a change to the script or its flags gets a new one.
        assert namespace.startswith('build_wine_ps5-') and len(namespace) == len('build_wine_ps5-') + 16
        other = run('1', f'{bin_dir}:{system}', '-fkeep', work='/w/two').stdout.strip().split('|')
        assert other[5] == namespace and other[1] == '/w/two'
        script_file.write_text(script.replace('cflags="-O2 ', 'cflags="-O3 '))
        assert run('1', f'{bin_dir}:{system}', '-fkeep').stdout.strip().split('|')[5] != namespace
        script_file.write_text(script)
        assert ignore.split() == ['-fkeep', '-ffile-prefix-map=*', '-fmacro-prefix-map=*',
                                  '-fdebug-prefix-map=*', '-Wa,--debug-prefix-map=*'], ignore
        result = run('0', system)
        assert result.returncode == 0, result.stderr
        assert result.stdout.strip() == '[]||||-O2 -ffile-prefix-map=/w/one=/build/prospero-wine|', result.stdout
        result = run('1', system)
        assert result.returncode != 0 and 'no ccache' in result.stderr, result.stderr


def check_prx_foundation_gate() -> None:
    # Execute the real PRX gate against a scratch foundation repository. Any
    # commit of MODULE_EXPORTS_COMMITS in its history enables the link (the
    # exp/prx-module merge or the same change rebased onto main); none skips it.
    text = SCRIPT.read_text()
    commits = re.search(r'^MODULE_EXPORTS_COMMITS="([0-9a-f ]+)"$', text, re.M).group(1).split()
    assert len(commits) >= 2 and all(len(commit) == 40 for commit in commits)
    start = text.index('if [ ! -x "$tool" ] || [ ! -f "$pie" ]; then')
    block = text[start:text.index('\nfi\n', start) + 4]
    with tempfile.TemporaryDirectory() as directory:
        foundation = Path(directory)
        tool, pie = foundation / 'ps5-native-tool', foundation / 'ps5-pie.ld'
        tool.write_text('#!/bin/sh\n'); tool.chmod(0o755); pie.write_text('')
        env = {key: value for key, value in os.environ.items()
               if key not in ('GIT_DIR', 'GIT_WORK_TREE', 'GIT_INDEX_FILE', 'GIT_OBJECT_DIRECTORY',
                              'GIT_ALTERNATE_OBJECT_DIRECTORIES', 'GIT_CEILING_DIRECTORIES')}
        env.update(GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@t', GIT_COMMITTER_NAME='t',
                   GIT_COMMITTER_EMAIL='t@t', GIT_CONFIG_GLOBAL='/dev/null', GIT_CONFIG_NOSYSTEM='1')
        def git(*args: str) -> str:
            return subprocess.run(['git', '-C', str(foundation), *args], env=env, check=True,
                                  capture_output=True, text=True).stdout.strip()
        git('init', '-q')
        git('commit', '-q', '--allow-empty', '-m', 'base')
        base = git('rev-parse', 'HEAD')
        git('checkout', '-q', '-b', 'side')
        git('commit', '-q', '--allow-empty', '-m', 'side')
        side = git('rev-parse', 'HEAD')
        git('checkout', '-q', '-')
        git('commit', '-q', '--allow-empty', '-m', 'head')
        def gate(listed: str) -> str:
            script = (f'set -eu\nprx_foundation={foundation}\ntool={tool}\npie={pie}\n'
                      f'MODULE_EXPORTS_COMMITS="{listed}"\n{block}\nprintf "%s" "$prx_status"\n')
            result = subprocess.run(['sh'], input=script, env=env, capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            return result.stdout
        missing = '0123456789abcdef' * 2 + '01234567'  # not an object in the repository
        assert gate(f'{side} {base}') == '0'
        assert gate(f'{base} {side}') == '0'
        assert gate(f'{missing} {base}') == '0' and gate(f'{base} {missing}') == '0'
        assert gate(missing).startswith('skipped:')
        assert gate(side).startswith('skipped:') and 'lacks module exports' in gate(side)
        tool.unlink()
        assert gate(base).startswith('skipped: no built ps5-native-tool')


# Patched dlls/ directories the PE staging does not rebuild, and why. A new
# one fails check_patched_dlls_staged: add its module to PE_MODULES, or, if
# the patch changes only its Unix side, say so here. A kit swaps in only the
# staged PE modules, so a module missing from PE_MODULES ships unpatched.
NOT_PE_STAGED = {
    'crypt32': 'Unix side only (unixlib.c), built as crypt32.so',
    'nsiproxy.sys': 'Unix side only (ndis.c), built as nsiproxy.so',
    'secur32': 'Unix side only (schannel_gnutls.c)',
    'winspool.drv': 'a header of the Unix calls (wspool.h)',
    'winegstreamer': 'staged when the media backend is built',
    'ws2_32': 'PE side ships from the full release build (patches 0760, 0780)',
}


def check_patched_dlls_staged() -> None:
    text = SCRIPT.read_text()
    staged = set(' '.join(re.findall(r'^PE_MODULES="([^"\n]+)"', text, re.M)).replace('$PE_MODULES', '').split())
    staged |= set(re.search(r'modules="\$modules ([^"]+)"', text).group(1).split())
    patched = set()
    for patch in (ROOT / 'wine/patches').glob('*.patch'):
        patched |= set(re.findall(r'^\+\+\+ b/dlls/([^/]+)/', patch.read_text(errors='replace'), re.M))
    missing = sorted(patched - staged - set(NOT_PE_STAGED))
    assert not missing, f'patched modules not in PE_MODULES: {missing}'
    assert {'colorcnv', 'resampledmo', 'advapi32'} <= staged, staged


def main() -> int:
    check_memory_status()
    check_vk_runtime_staging()
    check_patched_pe_staging()
    check_patched_dlls_staged()
    check_input_key()
    check_protocol_step()
    check_input_key_publication()
    check_ccache_settings()
    check_prx_foundation_gate()
    # The committed series itself.
    result = subprocess.run(["sh", str(SCRIPT), "--check-patches"], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    listed = result.stdout.split()
    assert listed == sorted(p.name for p in (ROOT / "wine/patches").glob("*.patch"))
    assert listed and all(100 <= int(name[:4]) <= 1999 for name in listed)
    assert check(["0900-clock.patch", "0901-input.patch", "0999-boundary.patch"]).returncode == 0
    # Numeric order across owners' ranges.
    result = check(["0500-core-b.patch", "0100-services-a.patch", "0101-services-c.patch"])
    assert result.returncode == 0 and result.stdout.split() == [
        "0100-services-a.patch", "0101-services-c.patch", "0500-core-b.patch"]
    for bad in (["0099-too-low.patch"], ["2000-too-high.patch"], ["0100-Upper.patch"],
                ["0100-a.patch", "0100-b.patch"], ["100-short.patch"], ["0100-a.diff"],
                ["notes.txt"]):
        assert check(bad).returncode != 0, bad
    assert check(["0100-no-subject.patch"], "diff --git a/x b/x\n").returncode != 0
    # libvulkan.prx comes from ps5vk or RADV, never both.
    result = subprocess.run(["sh", str(SCRIPT), "--check-patches", "--ps5vk-sdk", "/x", "--radv", "/y"],
                            capture_output=True, text=True)
    assert result.returncode != 0 and "give one" in result.stderr, result.stderr
    # The RADV link names the adapter's two entry points and writes what the
    # report audits.
    link = (ROOT / "tools/link_radv_prx.sh").read_text()
    assert "vkGetInstanceProcAddr vkGetDeviceProcAddr" in link
    assert all(name in link for name in ("libvulkan.shared.elf", "libvulkan.link.log",
                                         "sce_module/libvulkan.prx", "radv_link_recipe"))
    adapter = (ROOT / "wine/ps5/pw_vulkan_radv.c").read_text()
    assert "vk_icdGetInstanceProcAddr" in adapter and "vk_common_GetDeviceProcAddr" in adapter
    # The pinned revision matches the host runtime build.
    for tool in ("build_wine_ps5.sh", "build_wine_runtime.sh"):
        assert "WINE_COMMIT=490f6d5dcbb2a5047345b8af88d114bbcaad69a8" in (ROOT / "tools" / tool).read_text()
    print(f"wine ps5 patch series passed: {len(listed)} patch(es)")
    return 0


def check_memory_status() -> None:
    """Run the patched Wine queries and its Windows field conversion, if sourced."""
    source = Path(os.environ.get("PROSPERO_WINE_SOURCE", ROOT / ".deps/wine/source"))
    paths = ("dlls/ntdll/unix/system.c", "dlls/ntdll/unix/virtual.c")
    if not all((source / path).is_file() for path in (*paths, "dlls/kernelbase/memory.c")):
        print("wine memory status integration skipped: needs the pinned Wine source")
        return

    def function(text: str, signature: str) -> str:
        start = text.index(signature)
        end = text.index("\n{", start) + 2
        depth = 1
        while depth:
            depth += (text[end] == "{") - (text[end] == "}")
            end += 1
        return text[start:end]

    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory)
        for path in paths:
            target = tree / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text((source / path).read_text())
            for patch in sorted((ROOT / "wine/patches").glob("*.patch")):
                if f"diff --git a/{path} " in patch.read_text():
                    subprocess.run(["git", "apply", f"--include={path}", str(patch)],
                                   cwd=tree, check=True)
        perf = function((tree / paths[0]).read_text(), "static void get_performance_info(")
        basic = function((tree / paths[1]).read_text(), "void virtual_get_system_info(")
        memory = (source / "dlls/kernelbase/memory.c").read_text()
        fields = memory[memory.index("    status->dwMemoryLoad     = 0;"):]
        fields = fields[:fields.index("\n    TRACE_(virtual)")]
        harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#undef linux
#undef __APPLE__
#define __PROSPERO__ 1
#define max(a,b) ((a) > (b) ? (a) : (b))
#define MESSAGE(...) fprintf(stderr, __VA_ARGS__)
typedef unsigned long long ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef int BOOL;
typedef struct {
    unsigned MmHighestPhysicalPage, unknown, KeMaximumIncrement, PageSize;
    unsigned MmLowestPhysicalPage, MmNumberOfPhysicalPages, AllocationGranularity;
    void *LowestUserAddress, *HighestUserAddress;
    uintptr_t ActiveProcessorsAffinityMask;
    unsigned NumberOfProcessors;
} SYSTEM_BASIC_INFORMATION;
typedef struct {
    struct { ULONGLONG QuadPart; } IdleTime;
    unsigned AvailablePages, TotalCommittedPages, TotalCommitLimit;
} SYSTEM_PERFORMANCE_INFORMATION;
typedef struct {
    unsigned dwMemoryLoad;
    ULONGLONG ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile;
    ULONGLONG ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual;
} MEMORYSTATUSEX;
static unsigned page_size = 4096, granularity_mask = 65535;
static char *user_space_limit = (char *)0x7fff0000;
static struct { unsigned NumberOfProcessors; } peb_value = {8}, *peb = &peb_value;
static uintptr_t get_system_affinity_mask(void) { return 255; }
static char *get_wow_user_space_limit(void) { return user_space_limit; }
static ULONGLONG budget_total, budget_available;
void __wine_ps5_memory_budget(ULONGLONG *total, ULONGLONG *available)
{
    *total = budget_total;
    *available = budget_available;
}
'''
        harness += perf + "\n" + basic + r'''
static void memory_status(MEMORYSTATUSEX *status)
{
    SYSTEM_BASIC_INFORMATION basic_info;
    SYSTEM_PERFORMANCE_INFORMATION perf_info;
    struct { ULONGLONG WorkingSetSize; } vmc = {0};
    virtual_get_system_info(&basic_info, 0);
    get_performance_info(&perf_info);
'''
        harness += fields + r'''
}
int main(void)
{
    const ULONGLONG gib = 1024ull * 1024 * 1024;
    const ULONGLONG cases[][2] = {{12 * gib, 10 * gib}, {256 * 1024 * 1024, 256 * 1024 * 1024}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        MEMORYSTATUSEX status = {0};
        budget_total = cases[i][0]; budget_available = cases[i][1];
        memory_status(&status);
        assert(status.ullTotalPhys == cases[i][0]);
        assert(status.ullAvailPhys == cases[i][1]);
        assert(status.ullTotalPageFile == 2 * cases[i][0]);
        assert(status.ullAvailPageFile == 2 * cases[i][1]);
        assert(status.ullAvailPageFile >= 0x20000000);
        assert(status.dwMemoryLoad <= 100);
    }
}
'''
        cfile, executable = tree / "memory_status.c", tree / "memory_status"
        cfile.write_text(harness)
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                       ["-std=c11", "-Wall", "-Wextra", "-Werror", str(cfile), "-o", str(executable)],
                       check=True)
        result = subprocess.run([str(executable)], capture_output=True, text=True)
        assert result.returncode == 0, result.stdout + result.stderr
    print("wine memory status integration passed: physical pages, commit budget and memory load")


def check_vk_runtime_staging() -> None:
    text = SCRIPT.read_text()
    block = text.split('# Stage Vulkan batching', 1)[1].split('\ncflags=', 1)[0]
    block = block[block.index('python3'):]
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        (base / 'tools').mkdir()
        source = base / 'source'
        source.mkdir()
        headers = []
        for family, module, name in [('time', 'ntdll', 'pw_qpc_clock.h'),
                                     ('menu', 'ntdll', 'pw_title_menu.h'),
                                     ('menu', 'ntdll', 'pw_title_notify.h'),
                                     ('input', 'win32u', 'pw_key_shared.h')]:
            if f'wine/ps5/{family}/' not in block:
                continue
            original = base / f'wine/ps5/{family}/{name}'
            original.parent.mkdir(parents=True, exist_ok=True)
            original.write_text(f'{family} shared ABI fixture\n')
            target = source / f'dlls/{module}/{name}'
            target.parent.mkdir(parents=True, exist_ok=True)
            headers.append((original, target))
        helper = base / 'tools/stage_vk_batch.py'
        helper.write_text('import sys, pathlib\nassert sys.argv[1:] == ["--source", '
                          + repr(str(source)) + ', "--repo", ' + repr(str(base))
                          + ']\npathlib.Path(sys.argv[2], "staged").write_text("paired")\n')
        setup = 'set -eu\nroot=$PW_STAGE_ROOT\ntree=$PW_STAGE_SOURCE\nfail() { exit 29; }\n'
        env = dict(os.environ, PW_STAGE_ROOT=str(base), PW_STAGE_SOURCE=str(source))
        result = subprocess.run(['sh'], input=setup + block, env=env, capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert (source / 'staged').read_text() == 'paired'
        for original, target in headers:
            assert target.read_bytes() == original.read_bytes()
        helper.write_text('raise SystemExit(9)\n')
        result = subprocess.run(['sh'], input=setup + block, env=env, capture_output=True, text=True)
        assert result.returncode == 29, result.stderr
    # The fingerprint covers both producer and replay sources and the staging
    # recipe; otherwise an old generated Makefile can omit a newly added unit.
    stamp = text.split('stamp=$(\n', 1)[1].split('build=$work/build', 1)[0]
    assert '"$root/tools/stage_vk_batch.py"' in stamp
    assert '"$root/tools/generate_vk_codecs.py"' in stamp
    assert '"$root"/wine/ps5/pw_vk_*.[ch]' in stamp
    assert '"$root"/wine/ps5/vulkan/*.[ch]' in stamp


if __name__ == "__main__":
    raise SystemExit(main())
