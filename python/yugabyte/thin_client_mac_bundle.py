"""
Copyright (c) YugabyteDB, Inc.

Bundles a macOS libyb_thin_client.dylib with every non-system dylib it loads into one directory,
so the shim can be shipped and loaded from wherever it is unpacked.

Linux ships the shim as one full-LTO .so. On macOS each library's binds are two-level (scoped to
the dylib that provides them), so a set of dylibs does not interpose on the host process's own
copies of protobuf, OpenSSL and the like. The exceptions are symbols looked up through the flat
namespace (libraries linked with -undefined dynamic_lookup); the check below requires each of
those to be defined inside the bundle.
"""

import argparse
import functools
import os
import re
import shutil
import sys

from typing import Dict, List, Set

from yugabyte.build_paths import BuildPaths
from yugabyte.command_util import run_program

SHIM_LIB = 'libyb_thin_client.dylib'
SYSTEM_PREFIXES = ('/usr/lib/', '/System/')


def run(*cmd: str) -> str:
    return run_program(list(cmd)).stdout


def install_id(path: str) -> str:
    lines = run('otool', '-D', path).splitlines()[1:]
    return lines[0].strip() if lines else ''


def load_commands(path: str) -> List[str]:
    """Dylibs path loads, as recorded (absolute, @rpath/... or @loader_path/...)."""
    own_id = install_id(path)
    refs = [line.strip().split(' (compatibility')[0]
            for line in run('otool', '-L', path).splitlines()[1:] if line.strip()]
    return [ref for ref in refs if ref != own_id]


@functools.lru_cache(maxsize=None)
def rpaths(path: str) -> List[str]:
    lines = run('otool', '-l', path).splitlines()
    loader_dir = os.path.dirname(os.path.realpath(path))
    return [lines[i + 2].split()[1].replace('@loader_path', loader_dir)
            for i, line in enumerate(lines) if line.strip() == 'cmd LC_RPATH']


def resolve(ref: str, referrer: str) -> str:
    prefix, _, rest = ref.partition('/')
    if prefix == '@rpath':
        dirs = rpaths(referrer)
    elif prefix == '@loader_path':
        dirs = [os.path.dirname(os.path.realpath(referrer))]
    else:
        dirs, rest = [''], ref
    for d in dirs:
        candidate = os.path.join(d, rest)
        if os.path.exists(candidate):
            return os.path.realpath(candidate)
    raise RuntimeError(f'Cannot resolve {ref}, loaded by {referrer}')


def collect(seed: str) -> Dict[str, str]:
    """Bundled file name -> source path, for the seed and its transitive non-system dylibs."""
    sources: Dict[str, str] = {}
    pending = [(SHIM_LIB, os.path.realpath(seed))]
    while pending:
        name, src = pending.pop()
        if name in sources:
            continue
        sources[name] = src
        for ref in load_commands(src):
            if not ref.startswith(SYSTEM_PREFIXES):
                pending.append((os.path.basename(ref), resolve(ref, src)))
    return sources


def relocate(path: str, install_name_tool: str) -> None:
    """Point path's id and dependencies at its own directory, and drop build-host rpaths."""
    name = os.path.basename(path)
    args = [install_name_tool, '-id', f'@rpath/{name}']
    for ref in load_commands(path):
        if not ref.startswith(SYSTEM_PREFIXES):
            args += ['-change', ref, f'@loader_path/{os.path.basename(ref)}']
    for rpath in rpaths(path):
        args += ['-delete_rpath', rpath]
    run(*args, path)
    # install_name_tool invalidates the signature, and arm64 refuses to load unsigned code.
    run('codesign', '--force', '--sign', '-', path)


def exported_symbols(path: str) -> Set[str]:
    return {line.split()[-1] for line in run('nm', '-gU', path).splitlines() if line.strip()}


def flat_lookup_symbols(path: str) -> Set[str]:
    # nm -m prints e.g. "(undefined) external __ZN2yb3ash... (dynamically looked up)".
    return {match.group(1) for line in run('nm', '-m', path).splitlines()
            if 'dynamically looked up' in line
            for match in [re.search(r'external (\S+)', line)] if match}


def check(out_dir: str, names: List[str]) -> None:
    problems = []
    for name in names:
        for ref in load_commands(os.path.join(out_dir, name)):
            if 'tcmalloc' in ref:
                problems.append(f'{name} loads tcmalloc ({ref})')
            if ref.startswith(SYSTEM_PREFIXES):
                continue
            if not (ref.startswith('@loader_path/') and
                    os.path.basename(ref) in names):
                problems.append(f'{name} loads {ref}, which is not in the bundle')

    exported: Set[str] = set()
    for name in names:
        exported |= exported_symbols(os.path.join(out_dir, name))
    for name in names:
        for symbol in sorted(flat_lookup_symbols(os.path.join(out_dir, name)) - exported):
            problems.append(f'{name} looks up {symbol} at runtime and no bundled dylib defines it')

    if problems:
        raise RuntimeError('Bundle check failed:\n  ' + '\n  '.join(problems))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-root', required=True,
                        help='Build root holding lib/' + SHIM_LIB)
    parser.add_argument('--output-dir', required=True,
                        help='Directory to write the bundled dylibs to')
    args = parser.parse_args()

    # The toolchain's tool, as MacLibraryPackager uses for the server release.
    install_name_tool = BuildPaths(args.build_root).get_llvm_tool_path('llvm-install-name-tool')
    sources = collect(os.path.join(args.build_root, 'lib', SHIM_LIB))
    for name, src in sources.items():
        dst = os.path.join(args.output_dir, name)
        shutil.copyfile(src, dst)
        os.chmod(dst, 0o755)
        relocate(dst, install_name_tool)
    check(args.output_dir, sorted(sources))
    print(f'Bundled {len(sources)} dylibs into {args.output_dir}')


if __name__ == '__main__':
    try:
        main()
    except RuntimeError as ex:
        sys.exit(f'thin_client_mac_bundle: {ex}')
