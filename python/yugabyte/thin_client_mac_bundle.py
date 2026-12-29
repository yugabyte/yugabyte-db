"""
Copyright (c) YugabyteDB, Inc.

Bundles a macOS libyb_thin_client.dylib with every non-system dylib it loads into one directory,
so the shim can be shipped and loaded from wherever it is unpacked.

Linux ships the shim as one full-LTO .so. On macOS each library's binds are two-level (scoped to
the dylib that provides them), so a set of dylibs does not interpose on the host process's own
copies of protobuf, OpenSSL and the like. The exceptions are symbols looked up through the flat
namespace (libraries linked with -undefined dynamic_lookup), which dyld binds to the first loaded
image that defines them. The check below requires each to be defined inside the bundle; a host
would still win only if it loaded its own YugabyteDB libraries.

Weak definitions (C++ inline functions, template instantiations, typeinfo) are also coalesced
across images, first loaded wins. The bundle exports a few thousand, from yb, libc++, protobuf,
absl and boost, so a host carrying its own C++ copies of these libraries may share them with the
bundle.

Only the shim gets an @rpath install name: dyld hands an @rpath load any loaded image with that
install name, so the other dylibs get a unique one and load each other through @loader_path.
"""

import argparse
import functools
import os
import re
import shutil
import sys

from typing import Dict, List, Set, Tuple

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
    """LC_RPATH entries as recorded, e.g. for install_name_tool -delete_rpath."""
    lines = run('otool', '-l', path).splitlines()
    return [lines[i + 2].split()[1]
            for i, line in enumerate(lines) if line.strip() == 'cmd LC_RPATH']


def rpath_dirs(path: str) -> List[str]:
    loader_dir = os.path.dirname(os.path.realpath(path))
    return [rpath.replace('@loader_path', loader_dir) for rpath in rpaths(path)]


def resolve(ref: str, referrer: str, search_dirs: List[str]) -> str:
    prefix, _, rest = ref.partition('/')
    if prefix == '@rpath':
        dirs = search_dirs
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
    """
    Bundled file name -> source path, for the seed and its transitive non-system dylibs.

    An @rpath reference is looked up in the shim's own rpaths first, so the whole bundle uses the
    libc++ the shim links (thirdparty libraries also carry rpaths into the LLVM toolchain's), then
    as dyld would: the referrer's rpaths, then those of the libraries that loaded it.
    """
    seed = os.path.realpath(seed)
    seed_dirs = rpath_dirs(seed)
    sources: Dict[str, str] = {}
    names: Dict[str, str] = {}
    pending: List[Tuple[str, str, List[str]]] = [(SHIM_LIB, seed, [])]
    while pending:
        name, src, loader_dirs = pending.pop()
        if names.setdefault(src, name) != name:
            raise RuntimeError(f'{src} is loaded as both {names[src]} and {name}')
        if name in sources:
            if sources[name] != src:
                raise RuntimeError(f'{name} resolves to both {sources[name]} and {src}')
            continue
        sources[name] = src
        dirs = rpath_dirs(src) + loader_dirs
        for ref in load_commands(src):
            if not ref.startswith(SYSTEM_PREFIXES):
                dep = resolve(ref, src, seed_dirs + dirs)
                pending.append((os.path.basename(ref), dep, dirs))
    return sources


def relocate(path: str, install_name_tool: str) -> None:
    """Point path's id and dependencies at its own directory, and drop build-host rpaths."""
    name = os.path.basename(path)
    new_id = f'@rpath/{name}' if name == SHIM_LIB else f'/yb_thin_client/{name}'
    args = [install_name_tool, '-id', new_id]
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
