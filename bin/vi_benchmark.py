#!/usr/bin/env python3
# Copyright (c) YugabyteDB, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
# in compliance with the License.  You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License
# is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
# or implied.  See the License for the specific language governing permissions and limitations
# under the License.

"""
Run hnsw_tool benchmark on a public vector dataset.

Downloads the dataset into the cache directory on first use, then runs hnsw_tool benchmark on its
base vectors, queries and ground truth. Options of this script go before the dataset name. The
arguments after it go to hnsw_tool, and override the dataset's files or distance kind. With any
of them overridden, or --num_vectors_to_insert given, hnsw_tool computes the ground truth unless
--ground_truth_path is given. For a dataset without ground truth, hnsw_tool computes it, and the
script keeps it in the dataset's cache directory for later runs. --subset runs on the first base
vectors of a dataset, and the script keeps the ground truth of each subset size the same way. For a
subset of an .fbin base file that is not in the cache, only those vectors are downloaded. sift1b
comes with the ground truth of some subset sizes, which hnsw_tool then does not compute. Its gzipped
base file is downloaded whole, also for --subset, and decompressed into the cache, which takes
230 GB until the 98 GB archive is deleted. cohere10m is converted from parquet files, which are
downloaded whole, also for --subset, and take 78 GB until they are deleted. The conversion needs
pyarrow and numpy; the script offers to install them when run in a terminal. The output of hnsw_tool
is also written to a log file in --run_log_dir, whose header gives the commands, the checkout
revision and the modification time of hnsw_tool.

With --ann_method kPgVector, hnsw_tool loads the base vectors into a YugabyteDB table, and reuses
the table in later runs that fit it. The default --pg_table is vi_<dataset>, with an _n<N> suffix
for the first N base vectors, so that each dataset and subset keeps its own table. Read-only runs
(--pg_read_only, --pg_index or --pg_id_type bigint) leave out the base vectors when the ground
truth is in a file, so that a table loaded by another tool needs no download of them, unless they
come in one archive with the queries (siftsmall, sift, gist).

Examples:
  bin/vi_benchmark.py --list_datasets
  bin/vi_benchmark.py siftsmall
  bin/vi_benchmark.py --cache_dir ~/vi_cache sift --ann_method kHnswlib --ef_values 64,128 --k 10
  bin/vi_benchmark.py deep10m --ann_method kHnswlib --k 10,100 --num_validation_queries 1000
  bin/vi_benchmark.py --subset 100m deep1b --ann_method kHnswlib --num_validation_queries 1000
  bin/vi_benchmark.py sift --ann_method kPgVector --pg_host 10.0.0.1 --ef_values 64,128 --k 10
  bin/vi_benchmark.py cohere10m --ann_method kPgVector --pg_table cohere --pg_id_type bigint
"""

import argparse
import datetime
import ftplib
import glob
import gzip
import http.client
import importlib
import os
import re
import shlex
import shutil
import site
import struct
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from dataclasses import dataclass, field
from types import ModuleType
from typing import BinaryIO, Dict, Iterable, List, NoReturn, Optional, Set, Tuple


REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_CACHE_DIR = os.path.join(REPO_ROOT, 'build', 'vi_cache')
CHUNK_SIZE = 1 << 20
PROGRESS_INTERVAL_SEC = 10
TIMEOUT_SEC = 60
# The ground truth of the first Q queries, with the K nearest of the first N base vectors (all
# without .nN) for each.
GROUND_TRUTH_CACHE_RE = re.compile(r'gt(?:\.n(\d+))?\.q(\d+)\.k(\d+)\.ivecs')
# The bytes per item of the files that bin_size describes.
BIN_ITEM_SIZES = {'.fbin': 4, '.ibin': 8}
SUBSET_RE = re.compile(r'(\d+)([kmb]?)', re.IGNORECASE)
# Rows of parquet files converted at a time.
PARQUET_BATCH_ROWS = 8192
# hnsw_tool's default --k.
DEFAULT_K = '10'


@dataclass
class Dataset:
    base_file: str
    query_file: str
    num_vectors: int
    dimensions: int
    num_queries: int
    source: str
    ground_truth_file: Optional[str] = None
    distance_kind: str = 'kL2Squared'
    # A .tar.gz archive with the files above, or else the URL of their directory.
    archive_url: Optional[str] = None
    files_url: Optional[str] = None
    # Whether the files in files_url are gzipped, with a .gz suffix.
    gzipped: bool = False
    # Where the ground truth file is when it is not with the other files, or a .tar.gz archive
    # with it and the subset ground truth files.
    ground_truth_url: Optional[str] = None
    # The ground truth files of the first N base vectors by N.
    subset_ground_truth: Dict[int, str] = field(default_factory=dict)
    # The parquet files in files_url that each of the files above is converted from.
    parquet: Dict[str, List[str]] = field(default_factory=dict)

    def files(self) -> List[str]:
        return [name for name in (self.base_file, self.query_file, self.ground_truth_file) if name]

    def ground_truth_files(self) -> List[str]:
        return [name for name in (self.ground_truth_file, *self.subset_ground_truth.values())
                if name]


def texmex(name: str, num_vectors: int, dimensions: int, num_queries: int) -> Dataset:
    return Dataset(
        archive_url=f'ftp://ftp.irisa.fr/local/texmex/corpus/{name}.tar.gz',
        base_file=f'{name}_base.fvecs',
        query_file=f'{name}_query.fvecs',
        num_vectors=num_vectors,
        dimensions=dimensions,
        num_queries=num_queries,
        source='TEXMEX (Inria)',
        ground_truth_file=f'{name}_groundtruth.ivecs')


def parse_subset(value: str) -> int:
    match = SUBSET_RE.fullmatch(value)
    if not match or int(match[1]) == 0:
        raise argparse.ArgumentTypeError(f'expected a positive number with k, m or b, got {value}')
    return int(match[1]) * {'': 1, 'k': 10**3, 'm': 10**6, 'b': 10**9}[match[2].lower()]


def big_ann(directory: str, size: str, dimensions: int, num_queries: int,
            distance_kind: str) -> Dataset:
    url = 'https://storage.yandexcloud.net/yandex-research/ann-datasets/'
    queries = f'public.{num_queries // 1000}K'
    # Only the 1B datasets come with ground truth. The groundtruth.*.ibin files next to their base
    # files have no distances, which hnsw_tool needs; big-ann-benchmarks' own files have them.
    ground_truth = f'{directory.lower()}_new_groundtruth.{queries}' if size == '1B' else None
    return Dataset(
        files_url=f'{url}{directory}/',
        base_file=f'base.{size}.fbin',
        query_file=f'query.{queries}.fbin',
        num_vectors=parse_subset(size),
        dimensions=dimensions,
        num_queries=num_queries,
        source=f'big-ann-benchmarks {directory} (Yandex)',
        # hnsw_tool reads ground truth with distances from .ibin files.
        ground_truth_file=f'{ground_truth}.ibin' if ground_truth else None,
        ground_truth_url=f'{url}{ground_truth}.bin' if ground_truth else None,
        distance_kind=distance_kind)


def bigann() -> Dataset:
    url = 'ftp://ftp.irisa.fr/local/texmex/corpus/'
    return Dataset(
        files_url=url,
        gzipped=True,
        base_file='bigann_base.bvecs',
        query_file='bigann_query.bvecs',
        num_vectors=10**9,
        dimensions=128,
        num_queries=10_000,
        source='TEXMEX (Inria) BIGANN',
        ground_truth_file='idx_1000M.ivecs',
        ground_truth_url=f'{url}bigann_gnd.tar.gz',
        subset_ground_truth={n * 10**6: f'idx_{n}M.ivecs'
                             for n in (1, 2, 5, 10, 20, 50, 100, 200, 500)})


def cohere() -> Dataset:
    return Dataset(
        files_url='https://assets.zilliz.com/benchmark/cohere_large_10m/',
        base_file='base.fbin',
        query_file='query.fbin',
        num_vectors=10_000_000,
        dimensions=768,
        num_queries=1_000,
        source='VectorDBBench Cohere (Zilliz)',
        ground_truth_file='groundtruth.ivecs',
        # The embeddings are not normalized.
        distance_kind='kCosine',
        parquet={'base.fbin': [f'shuffle_train-{i:02d}-of-10.parquet' for i in range(10)],
                 'query.fbin': ['test.parquet'],
                 'groundtruth.ivecs': ['neighbors.parquet']})


DATASETS = {
    'siftsmall': texmex('siftsmall', 10_000, 128, 100),
    'sift': texmex('sift', 1_000_000, 128, 10_000),
    'gist': texmex('gist', 1_000_000, 960, 1_000),
    'sift1b': bigann(),
    'deep10m': big_ann('DEEP', '10M', 96, 10_000, 'kL2Squared'),
    't2i10m': big_ann('T2I', '10M', 200, 100_000, 'kInnerProduct'),
    'deep1b': big_ann('DEEP', '1B', 96, 10_000, 'kL2Squared'),
    't2i1b': big_ann('T2I', '1B', 200, 100_000, 'kInnerProduct'),
    'cohere10m': cohere(),
}


def bin_size(rows: int, columns: int, item_size: int) -> int:
    # After an 8-byte header with the numbers of rows and columns as uint32, .fbin files hold n
    # vectors of d float32 coordinates, and .ibin ground truth files the ids and distances of k
    # neighbors of n queries.
    return 8 + item_size * rows * columns


def fbin_size(num_vectors: int, dimensions: int) -> int:
    return bin_size(num_vectors, dimensions, BIN_ITEM_SIZES['.fbin'])


def vectors_file_size(name: str, num_vectors: int, dimensions: int) -> int:
    if name.endswith(('.fvecs', '.ivecs')):
        # Each vector is its number of dimensions as int32, then that many float32 (.fvecs) or
        # int32 (.ivecs) values.
        return num_vectors * (4 + 4 * dimensions)
    if name.endswith('.bvecs'):
        # Each vector is its number of dimensions as int32, then that many uint8 coordinates.
        return num_vectors * (4 + dimensions)
    if name.endswith('.fbin'):
        return fbin_size(num_vectors, dimensions)
    raise ValueError(f'Unknown format of {name}')


def base_file_size(dataset: Dataset) -> int:
    return vectors_file_size(dataset.base_file, dataset.num_vectors, dataset.dimensions)


def format_size(size: int) -> str:
    for unit, scale in (('GB', 1e9), ('MB', 1e6)):
        if size >= scale:
            return f'{size / scale:.1f} {unit}'
    return f'{size / 1e3:.1f} KB'


def list_datasets() -> None:
    rows = [('dataset', 'vectors', 'dimensions', 'queries', 'distance', 'base file', 'source')]
    for name, dataset in DATASETS.items():
        rows.append((name, f'{dataset.num_vectors:,}', str(dataset.dimensions),
                     f'{dataset.num_queries:,}', dataset.distance_kind,
                     format_size(base_file_size(dataset)), dataset.source))
    widths = [max(len(row[i]) for row in rows) for i in range(len(rows[0]))]
    numeric = (1, 2, 3, 5)
    for row in rows:
        print('  '.join(cell.rjust(width) if i in numeric else cell.ljust(width)
                        for i, (cell, width) in enumerate(zip(row, widths))).rstrip())


def default_tool() -> Optional[str]:
    # Times measured with a debug or sanitizer build are not representative.
    tools = glob.glob(os.path.join(REPO_ROOT, 'build', 'release-*', 'bin', 'hnsw_tool'))
    return max(tools, key=os.path.getmtime) if tools else None


def option_index(option: str, tool_args: List[str]) -> Optional[int]:
    for i, arg in enumerate(tool_args):
        name = arg.split('=', 1)[0]
        # hnsw_tool also takes an unambiguous prefix of an option name.
        if name.startswith('--') and len(name) > 2 and option.startswith(name):
            return i
    return None


def given_options(options: Iterable[str], tool_args: List[str]) -> Set[str]:
    return {option for option in options if option_index(option, tool_args) is not None}


def option_value(option: str, tool_args: List[str]) -> Optional[str]:
    i = option_index(option, tool_args)
    if i is None:
        return None
    _, eq, value = tool_args[i].partition('=')
    return value if eq else next(iter(tool_args[i + 1:]), None)


def enum_option_is(option: str, value: str, tool_args: List[str]) -> bool:
    given = (option_value(option, tool_args) or '').lower()
    # hnsw_tool takes enum values in any case, with or without the k.
    return given in (value.lower(), value[1:].lower())


def is_pg_read_only(tool_args: List[str]) -> bool:
    return (bool(given_options(['--pg_read_only', '--pg_index'], tool_args)) or
            enum_option_is('--pg_id_type', 'kBigint', tool_args))


def cached_ground_truth(dataset: Dataset, dataset_dir: str, subset: Optional[int],
                        tool_args: List[str]) -> List[str]:
    try:
        k_values = (option_value('--k', tool_args) or DEFAULT_K).split(',')
        # hnsw_tool skips empty values.
        max_k = max(int(k) for k in k_values if k.strip())
        num_queries = int(option_value('--num_validation_queries', tool_args) or 0)
    except ValueError:
        # hnsw_tool reports the bad value.
        return []
    # hnsw_tool uses all queries when --num_validation_queries is 0 or exceeds their number.
    if not 0 < num_queries < dataset.num_queries:
        num_queries = dataset.num_queries
    cached = []
    if os.path.isdir(dataset_dir):
        for name in os.listdir(dataset_dir):
            match = GROUND_TRUTH_CACHE_RE.fullmatch(name)
            if (match and (int(match[1]) if match[1] else None) == subset and
                    int(match[2]) >= num_queries and int(match[3]) >= max_k):
                cached.append((int(match[3]), int(match[2]), name))
    if cached:
        return ['--ground_truth_path', os.path.join(dataset_dir, min(cached)[2])]
    # hnsw_tool computes the ground truth and saves it, under a temporary name until it is complete.
    subset_tag = f'.n{subset}' if subset else ''
    return ['--save_ground_truth_path',
            os.path.join(dataset_dir, f'gt{subset_tag}.q{num_queries}.k{max_k}.ivecs')]


def check_bin_size(path: str, url: str, item_size: int) -> None:
    with open(path, 'rb') as f:
        header = f.read(8)
    size = os.path.getsize(path)
    if len(header) < 8 or size != bin_size(*struct.unpack('<II', header), item_size):
        os.remove(path)
        sys.exit(f'The size of {url}, {size} bytes, does not fit its header; deleted it, '
                 'rerun to download it again')


class Progress:
    def __init__(self, done: int, total: Optional[int]) -> None:
        self.done = done
        self.total = total
        self.started = self.reported = time.monotonic()
        self.start_done = done

    def add(self, size: int) -> None:
        self.done += size
        now = time.monotonic()
        if now - self.reported >= PROGRESS_INTERVAL_SEC:
            self.reported = now
            rate = (self.done - self.start_done) / (now - self.started)
            total = f' of {format_size(self.total)}' if self.total else ''
            print(f'  {format_size(self.done)}{total}, {format_size(int(rate))}/s', flush=True)


def download_http(url: str, partial: str, end: Optional[int] = None) -> None:
    """Appends the bytes of url from the size of partial up to end, or to the end of the file."""
    start = os.path.getsize(partial) if os.path.exists(partial) else 0
    headers = {'User-Agent': 'vi_benchmark.py'}
    if start or end is not None:
        headers['Range'] = f'bytes={start}-{"" if end is None else end - 1}'
    try:
        response = urllib.request.urlopen(urllib.request.Request(url, headers=headers),
                                          timeout=TIMEOUT_SEC)
    except urllib.error.HTTPError as e:
        content_range = e.headers.get('Content-Range', '')
        if e.code == 416 and end is None and content_range != f'bytes */{start}':
            # The .part file is longer than the file, which changed or is another one.
            os.remove(partial)
            return download_http(url, partial)
        if e.code == 416 and end is None:
            return
        sys.exit(f'Failed to download {url}: HTTP {e.code} {e.reason}')
    except (OSError, http.client.HTTPException) as e:
        sys.exit(f'Failed to download {url}: {e}')
    with response:
        if 'Range' in headers and response.status != 206:
            if end is not None:
                sys.exit(f'{url} does not support HTTP Range requests; download the whole file')
            # The server sends the whole file.
            start = 0
        elif 'Range' in headers:
            expected = headers['Range'].replace('=', ' ') + ('' if end is None else '/')
            if not response.headers.get('Content-Range', '').startswith(expected):
                sys.exit(f'Failed to download {url}: it sent another range than {expected}')
        length = response.headers.get('Content-Length', '')
        size = end if end is not None else start + int(length) if length.isdigit() else None
        progress = Progress(start, size)
        try:
            with open(partial, 'ab' if start else 'wb') as output:
                # Never more than the range, even when the server sends more.
                while chunk := response.read(
                        CHUNK_SIZE if size is None else min(CHUNK_SIZE, size - progress.done)):
                    output.write(chunk)
                    progress.add(len(chunk))
        except (OSError, http.client.HTTPException) as e:
            sys.exit(f'Failed to download {url}: {e}; rerun to resume')
    if size is not None and progress.done != size:
        sys.exit(f'Failed to download {url}: got {progress.done} of {size} bytes; '
                 'rerun to resume')


def download_ftp(url: str, partial: str) -> None:
    start = os.path.getsize(partial) if os.path.exists(partial) else 0
    parsed = urllib.parse.urlparse(url)
    restart = False
    try:
        with ftplib.FTP(parsed.hostname, timeout=TIMEOUT_SEC) as ftp:
            ftp.login()
            ftp.voidcmd('TYPE I')
            size = ftp.size(parsed.path)
            if size is None:
                sys.exit(f'Failed to download {url}: the server does not report its size')
            if start > size:
                # The file changed, or is another one.
                start = 0
            if start and start == size:
                return
            progress = Progress(start, size)
            with open(partial, 'ab' if start else 'wb') as output:
                def write(chunk: bytes) -> None:
                    output.write(chunk)
                    progress.add(len(chunk))
                try:
                    ftp.retrbinary(f'RETR {parsed.path}', write, CHUNK_SIZE, start or None)
                except ftplib.error_perm:
                    # A server that does not resume refuses REST before sending any data.
                    if not start or output.tell() != start:
                        raise
                    restart = True
    except (OSError, ftplib.Error, EOFError) as e:
        sys.exit(f'Failed to download {url}: {e}; rerun to resume')
    if restart:
        os.remove(partial)
        download_ftp(url, partial)
        return
    if os.path.getsize(partial) != size:
        sys.exit(f'Failed to download {url}: got {os.path.getsize(partial)} of {size} bytes; '
                 'rerun to resume')


def download(url: str, path: str) -> None:
    print(f'Downloading {url}', flush=True)
    # Resumes the download that an earlier run left in the .part file.
    partial = path + '.part'
    if url.startswith('ftp://'):
        download_ftp(url, partial)
    else:
        download_http(url, partial)
    # A resumed download of a file that changed can end at another size.
    item_size = BIN_ITEM_SIZES.get(os.path.splitext(path)[1])
    if item_size:
        check_bin_size(partial, url, item_size)
    os.rename(partial, path)


def download_prefix(url: str, path: str, num_vectors: int, dimensions: int) -> None:
    print(f'Downloading the first {num_vectors:,} vectors of {url}', flush=True)
    size = fbin_size(num_vectors, dimensions)
    partial = path + '.part'
    start = os.path.getsize(partial) if os.path.exists(partial) else 0
    if start < size:
        download_http(url, partial, size)
    with open(partial, 'r+b') as f:
        file_dimensions = None
        if os.path.getsize(partial) == size:
            _, file_dimensions = struct.unpack('<II', f.read(8))
        if file_dimensions != dimensions:
            f.close()
            os.remove(partial)
            sys.exit(f'The first {size} bytes of {url} do not hold {num_vectors} vectors of '
                     f'{dimensions} dimensions; deleted them, rerun to download them again')
        # The header gives the number of vectors in the whole file.
        f.seek(0)
        f.write(struct.pack('<I', num_vectors))
    os.rename(partial, path)


def subset_base_file(dataset: Dataset, dataset_dir: str, subset: int) -> Tuple[str, bool]:
    """Returns the base file for the first subset vectors, and whether it has more of them."""
    if os.path.exists(os.path.join(dataset_dir, dataset.base_file)):
        return dataset.base_file, True
    stem, extension = os.path.splitext(dataset.base_file)
    # Each parquet file of a converted base file holds vectors from the whole range of ids.
    if extension != '.fbin' or dataset.files_url is None or dataset.parquet:
        return dataset.base_file, True
    # The smallest downloaded prefix with enough vectors, or else a new one.
    prefix_re = re.compile(re.escape(stem) + r'\.n(\d+)\.fbin')
    prefixes = []
    if os.path.isdir(dataset_dir):
        for name in os.listdir(dataset_dir):
            match = prefix_re.fullmatch(name)
            if match and int(match[1]) >= subset:
                prefixes.append((int(match[1]), name))
    if prefixes:
        num_vectors, name = min(prefixes)
        return name, num_vectors > subset
    return f'{stem}.n{subset}.fbin', False


def extract(archive: str, dataset_dir: str, names: List[str]) -> None:
    print(f'Extracting {archive}', flush=True)
    # Renamed once the whole archive is checked, so an existing file is never partial or corrupt.
    parts: Dict[str, str] = {}
    try:
        with gzip.open(archive) as stream:
            # Writes only the named files, so the paths in the archive don't matter.
            with tarfile.open(fileobj=stream, mode='r|') as tar:
                for member in tar:
                    name = os.path.basename(member.name)
                    if member.isfile() and name in names and name not in parts:
                        parts[name] = os.path.join(dataset_dir, name + '.part')
                        with open(parts[name], 'wb') as output:
                            shutil.copyfileobj(tar.extractfile(member), output)
            # gzip checks the CRC of the data at its end. A corrupt archive need not fail before
            # that: tarfile takes a garbled header for the end of the archive.
            while stream.read(1 << 20):
                pass
    except (tarfile.TarError, EOFError, zlib.error, gzip.BadGzipFile) as e:
        for part in parts.values():
            os.remove(part)
        os.remove(archive)
        sys.exit(f'Failed to read {archive}, deleted it, rerun to download it again: {e}')
    missing = set(names) - parts.keys()
    if missing:
        for part in parts.values():
            os.remove(part)
        # The archive passed the CRC check, so downloading it again would not help.
        sys.exit(f'{archive} has no {", ".join(sorted(missing))}; kept the archive')
    for name, part in parts.items():
        os.replace(part, os.path.join(dataset_dir, name))


def gunzip(archive: str, path: str, size: int) -> None:
    print(f'Decompressing {archive}', flush=True)
    partial = path + '.part'
    progress = Progress(0, size)
    try:
        with gzip.open(archive) as stream, open(partial, 'wb') as output:
            while chunk := stream.read(CHUNK_SIZE):
                output.write(chunk)
                progress.add(len(chunk))
    except (EOFError, zlib.error, gzip.BadGzipFile) as e:
        os.remove(partial)
        os.remove(archive)
        sys.exit(f'Failed to read {archive}, deleted it, rerun to download it again: {e}')
    except OSError as e:
        # Most likely a full disk: the archive and the decompressed file are both there.
        if os.path.exists(partial):
            os.remove(partial)
        sys.exit(f'Failed to decompress {archive} to {path}, which takes {format_size(size)}: '
                 f'{e}; kept the archive, rerun to decompress it')
    os.rename(partial, path)


def download_archive(url: str, dataset_dir: str, names: List[str]) -> None:
    # All missing files are extracted, so a run with other arguments does not download again.
    missing = [name for name in names if not os.path.exists(os.path.join(dataset_dir, name))]
    archive = os.path.join(dataset_dir, os.path.basename(url))
    if not os.path.exists(archive):
        download(url, archive)
    extract(archive, dataset_dir, missing)
    os.remove(archive)


def parquet_modules() -> Tuple[ModuleType, ModuleType]:
    importlib.import_module('pyarrow.parquet')
    return importlib.import_module('pyarrow'), importlib.import_module('numpy')


def import_parquet() -> None:
    """Imports the modules that convert parquet files, offering to install them in a terminal."""
    try:
        parquet_modules()
        return
    except ImportError:
        pass
    # pip rejects --user in a virtualenv.
    user = ['--user'] if sys.prefix == sys.base_prefix else []
    cmd = [sys.executable, '-m', 'pip', 'install', *user, 'pyarrow', 'numpy']
    message = ('Converting parquet files needs pyarrow and numpy; install them with '
               f'{shlex.join(cmd)}')
    if not (sys.stdin.isatty() and sys.stdout.isatty()):
        sys.exit(message)
    try:
        answer = input(f'{message}? [y/N] ')
    except EOFError:
        answer = ''
    if answer.strip().lower() not in ('y', 'yes'):
        sys.exit('Not installed')
    if subprocess.call(cmd) != 0:
        sys.exit('Failed to install pyarrow and numpy; install them into a virtualenv and run this '
                 'script with its python')
    if user:
        # The user site directory is on sys.path only if it existed when Python started.
        site.addsitedir(site.getusersitepackages())
    importlib.invalidate_caches()
    parquet_modules()


def convert_parquet(inputs: List[str], path: str) -> None:
    """Writes the vectors, or neighbor ids, of the parquet files to path, each at its row id."""
    print(f'Converting {len(inputs)} parquet files to {path}', flush=True)
    pa, np = parquet_modules()
    partial = path + '.part'

    def fail(reason: str) -> NoReturn:
        if os.path.exists(partial):
            os.remove(partial)
        sys.exit(f'Failed to convert to {path}: {reason}')

    current = inputs[0]
    try:
        files = []
        for current in inputs:
            # Reads column chunks in parts: a base file of cohere10m holds 4.7 GB in one.
            files.append(pa.parquet.ParquetFile(current, pre_buffer=False,
                                                buffer_size=CHUNK_SIZE))
        current = inputs[0]
        # Besides the row ids, the files have one column, of vectors or neighbor ids.
        column = [name for name in files[0].schema_arrow.names if name != 'id'][0]
        num_rows = sum(parquet_file.metadata.num_rows for parquet_file in files)
        first = next(files[0].iter_batches(batch_size=1, columns=[column]), None)
        if first is None:
            fail(f'{current} has no rows')
        if first.column(0).null_count:
            fail(f'{current} has nulls')
        dimensions = first.column(0).value_lengths()[0].as_py()
        # .fbin files have a header with the numbers of rows and dimensions, and .ivecs files
        # prefix each row with its dimensions.
        if path.endswith('.fbin'):
            vectors, header, prefix = True, 8, 0
        elif path.endswith('.ivecs'):
            vectors, header, prefix = False, 0, 1
        else:
            fail('cannot convert parquet files to this format')
        size = vectors_file_size(path, num_rows, dimensions)
        # Allocates the whole file first: the rows are written through a memory map, and a write
        # to a sparse file fails with SIGBUS once the disk is full.
        try:
            with open(partial, 'wb') as output:
                if hasattr(os, 'posix_fallocate'):
                    os.posix_fallocate(output.fileno(), 0, size)
                else:
                    zeros = bytes(CHUNK_SIZE)
                    for offset in range(0, size, CHUNK_SIZE):
                        output.write(zeros[:min(CHUNK_SIZE, size - offset)])
                if header:
                    output.seek(0)
                    output.write(struct.pack('<II', num_rows, dimensions))
            rows = np.memmap(partial, dtype=np.float32 if vectors else np.int32, mode='r+',
                             offset=header, shape=(num_rows, prefix + dimensions))
        except OSError as e:
            fail(f'cannot allocate {format_size(size)}: {e}')
        rows[:, :prefix] = dimensions
        seen = np.zeros(num_rows, dtype=bool)
        progress = Progress(0, rows.nbytes)
        for current, parquet_file in zip(inputs, files):
            for batch in parquet_file.iter_batches(batch_size=PARQUET_BATCH_ROWS,
                                                   columns=['id', column]):
                ids, values = batch.column(0), batch.column(1)
                flat = values.flatten()
                if ids.null_count or values.null_count or flat.null_count:
                    fail(f'{current} has nulls')
                ids = ids.to_numpy()
                if ids.min() < 0 or ids.max() >= num_rows:
                    fail(f'{current} has row ids outside [0, {num_rows})')
                if (values.value_lengths().to_numpy() != dimensions).any():
                    fail(f'{current} has rows without {dimensions} values')
                values = flat.to_numpy().reshape(-1, dimensions)
                if not vectors and (values.min() < 0 or values.max() >= 2**31):
                    fail(f'{current} has neighbor ids outside int32')
                rows[ids, prefix:] = values
                seen[ids] = True
                progress.add(len(ids) * rows.itemsize * rows.shape[1])
        if not seen.all():
            fail(f'not every row id in [0, {num_rows}) is in {", ".join(inputs)}')
    # pyarrow raises OSError, not ArrowException, for a damaged file.
    except (pa.ArrowException, OSError) as e:
        fail(f'cannot read {current}: {e}; delete it to download it again')
    try:
        rows.flush()
    except OSError as e:
        fail(f'cannot write {partial}: {e}')
    del rows
    os.rename(partial, path)


def prepare(dataset: Dataset, dataset_dir: str, needed: List[str]) -> None:
    if all(os.path.exists(os.path.join(dataset_dir, name)) for name in needed):
        return
    os.makedirs(dataset_dir, exist_ok=True)
    if dataset.archive_url is not None:
        download_archive(dataset.archive_url, dataset_dir, dataset.files())
        return
    for name in needed:
        path = os.path.join(dataset_dir, name)
        if os.path.exists(path):
            continue
        if name in dataset.ground_truth_files() and dataset.ground_truth_url:
            if dataset.ground_truth_url.endswith('.tar.gz'):
                download_archive(dataset.ground_truth_url, dataset_dir,
                                 dataset.ground_truth_files())
            else:
                download(dataset.ground_truth_url, path)
        elif name in dataset.parquet:
            # Before the downloads, which convert_parquet needs these modules for.
            import_parquet()
            inputs = [os.path.join(dataset_dir, input_name)
                      for input_name in dataset.parquet[name]]
            for input_name, input_path in zip(dataset.parquet[name], inputs):
                if not os.path.exists(input_path):
                    download(dataset.files_url + input_name, input_path)
            convert_parquet(inputs, path)
            for input_path in inputs:
                os.remove(input_path)
        elif dataset.gzipped:
            archive = path + '.gz'
            if not os.path.exists(archive):
                download(dataset.files_url + name + '.gz', archive)
            num_vectors = dataset.num_vectors if name == dataset.base_file else dataset.num_queries
            gunzip(archive, path, vectors_file_size(name, num_vectors, dataset.dimensions))
            os.remove(archive)
        else:
            download(dataset.files_url + name, path)


def git_revision() -> str:
    try:
        return subprocess.run(
            ['git', '-C', REPO_ROOT, 'describe', '--always', '--dirty', '--exclude=*'],
            capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return 'unknown'


def cannot_write_log(error: str) -> NoReturn:
    sys.exit(f'Cannot write the run log: {error}; pass --run_log_dir or --no_run_log')


def make_log_dir(log_dir: str) -> None:
    try:
        os.makedirs(log_dir, exist_ok=True)
    except OSError as e:
        cannot_write_log(str(e))
    if not os.access(log_dir, os.W_OK):
        cannot_write_log(f'{log_dir} is not writable')


def open_log(log_dir: str, dataset_name: str) -> BinaryIO:
    name = f'{datetime.datetime.now():%Y%m%d-%H%M%S}.{dataset_name}'
    suffix = ''
    while True:
        try:
            return open(os.path.join(log_dir, f'{name}{suffix}.log'), 'xb')
        except FileExistsError:
            # Another run started in the same second.
            suffix = f'.{int(suffix[1:] or 1) + 1}'
        except OSError as e:
            cannot_write_log(str(e))


def modification_time(path: str) -> str:
    return datetime.datetime.fromtimestamp(os.path.getmtime(path)).isoformat(timespec='seconds')


def run_logged(cmd: List[str], log: BinaryIO) -> int:
    tool_path = shutil.which(cmd[0]) or cmd[0]
    header = [
        f'time: {datetime.datetime.now().isoformat(timespec="seconds")}',
        # hnsw_tool may be older than the checkout, or come from another one.
        f'checkout revision: {git_revision()}',
        f'hnsw_tool modified: {modification_time(tool_path)}',
        f'script command: {shlex.join(sys.argv)}',
        f'hnsw_tool command: {shlex.join(cmd)}',
    ]
    log.write(''.join(f'# {line}\n' for line in header).encode())
    log.flush()
    # stderr goes to the pipe too, so the log keeps the order of the lines.
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    assert proc.stdout is not None
    with proc:
        try:
            for line in proc.stdout:
                sys.stdout.buffer.write(line)
                sys.stdout.buffer.flush()
                log.write(line)
                log.flush()
        except BaseException:
            # Otherwise the benchmark keeps running unattended until it ends.
            proc.kill()
            raise
    return proc.returncode


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
        # Only the full names of the options below are rejected after the dataset name.
        allow_abbrev=False)
    parser.add_argument('--cache_dir', default=DEFAULT_CACHE_DIR,
                        help='Directory the datasets are downloaded to (default: %(default)s).')
    parser.add_argument('--tool', help='hnsw_tool binary (default: the newest release build).')
    parser.add_argument('--dry_run', action='store_true',
                        help='Print the hnsw_tool command without downloading or running anything.')
    parser.add_argument('--list_datasets', action='store_true',
                        help='Print the datasets with their sizes and distance kinds.')
    parser.add_argument('--run_log_dir',
                        help='Directory for the run logs (default: <cache_dir>/logs).')
    parser.add_argument('--no_run_log', action='store_true', help='Do not write a run log.')
    parser.add_argument('--subset', type=parse_subset,
                        help='Number of base vectors to run on, from the start of the dataset, '
                             'with an optional k, m or b suffix.')
    parser.add_argument('dataset', nargs='?', help=f'One of {", ".join(sorted(DATASETS))}.')
    parser.add_argument('tool_args', nargs=argparse.REMAINDER,
                        help='Arguments for hnsw_tool benchmark.')
    # Unknown options before the dataset name are returned, not taken as hnsw_tool arguments.
    args, misplaced = parser.parse_known_args()
    if misplaced:
        parser.error(f'{misplaced[0]}: hnsw_tool arguments go after the dataset name')
    # hnsw_tool has no options with these names.
    for name in [arg.split('=', 1)[0] for arg in args.tool_args]:
        if name in ('--cache_dir', '--tool', '--dry_run', '--list_datasets',
                    '--run_log_dir', '--no_run_log', '--subset'):
            parser.error(f'{name}: options of this script go before the dataset name')
    if args.list_datasets:
        list_datasets()
        return 0
    if args.dataset is None:
        parser.error('the dataset name is required')
    dataset = DATASETS.get(args.dataset)
    if dataset is None:
        parser.error(f'unknown dataset {args.dataset}; use one of {", ".join(sorted(DATASETS))}')
    tool = args.tool or default_tool()
    # A dry run needs no build.
    if args.dry_run:
        tool = tool or 'hnsw_tool'
    elif tool is None:
        sys.exit('No release build of hnsw_tool; build it with '
                 '"./yb_build.sh release --target hnsw_tool", or pass --tool')
    elif shutil.which(tool) is None:
        sys.exit(f'{tool}: no such executable')

    subset = args.subset
    if subset is not None:
        for option in sorted(given_options(['--build_vecs_path', '--num_vectors_to_insert'],
                                           args.tool_args)):
            parser.error(f'{option} does not go with --subset')
        if subset > dataset.num_vectors:
            parser.error(f'--subset {subset} exceeds the {dataset.num_vectors} vectors of '
                         f'{args.dataset}')
        if subset == dataset.num_vectors:
            subset = None

    dataset_dir = os.path.join(args.cache_dir, args.dataset)
    base_file, insert_subset = dataset.base_file, False
    if subset:
        base_file, insert_subset = subset_base_file(dataset, dataset_dir, subset)
    dataset_files = {
        '--build_vecs_path': base_file,
        '--query_vecs_path': dataset.query_file,
    }
    ground_truth = dataset.subset_ground_truth.get(subset) if subset else dataset.ground_truth_file
    if ground_truth:
        dataset_files['--ground_truth_path'] = ground_truth
    dataset_args = {option: os.path.join(dataset_dir, name)
                    for option, name in dataset_files.items()}
    dataset_args['--distance_kind'] = dataset.distance_kind
    overridden = given_options([*dataset_args, '--ground_truth_path'], args.tool_args)
    if overridden or given_options(['--num_vectors_to_insert'], args.tool_args):
        # The dataset's ground truth does not fit other or fewer base vectors, other queries or
        # another distance kind, so hnsw_tool computes it, unless --ground_truth_path is given too.
        overridden.add('--ground_truth_path')
    pgvector = enum_option_is('--ann_method', 'kPgVector', args.tool_args)
    own_base = '--build_vecs_path' not in overridden
    if pgvector and any(dataset_args[option].endswith('.bvecs')
                        for option in ('--build_vecs_path', '--query_vecs_path')
                        if option not in overridden):
        parser.error(f'{args.dataset} has uint8 vectors, which kPgVector does not take')
    cmd = [tool, 'benchmark']
    for option, value in dataset_args.items():
        # hnsw_tool rejects an option given twice.
        if option not in overridden:
            cmd += [option, value]
    if insert_subset:
        cmd += ['--num_vectors_to_insert', str(subset)]
    if ('--ground_truth_path' not in dataset_files and '--ground_truth_path' not in overridden and
            not given_options(['--save_ground_truth_path'], args.tool_args)):
        cmd += cached_ground_truth(dataset, dataset_dir, subset, args.tool_args)
    if pgvector and own_base and not given_options(['--pg_table'], args.tool_args):
        num_vectors = subset
        if num_vectors is None:
            try:
                num_vectors = int(option_value('--num_vectors_to_insert', args.tool_args) or 0)
            except ValueError:
                # hnsw_tool reports the bad value.
                num_vectors = 0
        # hnsw_tool inserts all base vectors when --num_vectors_to_insert is 0 or exceeds them.
        suffix = f'_n{num_vectors}' if num_vectors and num_vectors < dataset.num_vectors else ''
        cmd += ['--pg_table', f'vi_{args.dataset}{suffix}']
    # Read-only runs need the base vectors only to compute or validate the ground truth. hnsw_tool
    # rejects a ground truth file with fewer records than queries unless --save_ground_truth_path
    # extends it.
    if (pgvector and own_base and is_pg_read_only(args.tool_args) and
            ('--ground_truth_path' in cmd or
             given_options(['--ground_truth_path'], args.tool_args)) and
            not given_options(['--save_ground_truth_path', '--validate_ground_truth'],
                              args.tool_args)):
        i = cmd.index('--build_vecs_path')
        del cmd[i:i + 2]
        del dataset_files['--build_vecs_path']
    cmd += args.tool_args
    print('+ ' + shlex.join(cmd), flush=True)
    if args.dry_run:
        return 0
    log_dir = None
    if not args.no_run_log:
        log_dir = args.run_log_dir or os.path.join(args.cache_dir, 'logs')
        # Checked before the download, which can take long.
        make_log_dir(log_dir)
    needed = [name for option, name in dataset_files.items() if option not in overridden]
    if base_file in needed and base_file != dataset.base_file:
        needed.remove(base_file)
        path = os.path.join(dataset_dir, base_file)
        if not os.path.exists(path):
            os.makedirs(dataset_dir, exist_ok=True)
            download_prefix(dataset.files_url + dataset.base_file, path, subset,
                            dataset.dimensions)
    if needed:
        prepare(dataset, dataset_dir, needed)
    if log_dir is None:
        return subprocess.call(cmd)
    with open_log(log_dir, args.dataset) as log:
        try:
            return run_logged(cmd, log)
        finally:
            print(f'Log: {log.name}', flush=True)


if __name__ == '__main__':
    sys.exit(main())
