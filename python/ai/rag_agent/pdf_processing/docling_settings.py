"""Limits and tuning for PDF conversion, read from the environment.

Shared by the worker and the Docling child process, which reads the same
environment because the worker starts it with a copy of its own.
"""

from __future__ import annotations

import logging
import math
import os
from dataclasses import dataclass
from typing import List, Optional, Sequence, Tuple

logger = logging.getLogger(__name__)

DEFAULT_MAX_PAGES = 2000
# Pixel area of one page rendered at OCR scale. A4 is ~4.5 MP and A0 ~72 MP at
# that scale; the render buffer is ~3 bytes per pixel.
DEFAULT_MAX_PAGE_MEGAPIXELS = 150
# Decoded size of one embedded image. pdfium decodes an image at full
# resolution to draw it at any scale, so a page of normal size can still hold
# an image that needs gigabytes. A 600 dpi A4 scan is ~35 MP.
DEFAULT_MAX_IMAGE_MEGAPIXELS = 300
# Docling's OCR renders bitmap areas at 3x the 72 dpi page scale.
OCR_RENDER_SCALE = 3.0

# Off, every document is converted in one Docling call, as before MEKO-1393,
# and one that needs more memory than the budget fails. On, a document of up
# to DEFAULT_SINGLE_PASS_MAX_PAGES pages, whose images fit
# DEFAULT_RANGE_MAX_IMAGE_MB, is still one call; any other goes in ranges of
# up to DEFAULT_PAGE_RANGE_SIZE pages. Ranges bound memory but change the
# text: a paragraph that runs across a range boundary comes out as two. They
# are off until retrieval on documents converted in ranges has been checked.
DEFAULT_PAGE_RANGES = False
DEFAULT_SINGLE_PASS_MAX_PAGES = 100
DEFAULT_PAGE_RANGE_SIZE = 25
# Decoded size of the images one Docling call may take on, in MB, as
# PreflightResult.page_image_bytes counts it. Docling keeps every page of a
# call until the call ends, and a scanned page costs what its image decodes
# to, not its size in the file. On the prod image (3 CPUs, 6 GiB, no GPU), 50
# pages of 300 dpi colour scans (1.3 GB decoded) peaked at 4.9 GiB, 50 of 300
# dpi greyscale (0.44 GB) at 3.2 GiB, and text alone at 2.3 GiB. The colour
# scans peaked at 4.2 GiB in calls of 650 MB (24 pages) and 3.1 GiB in calls
# of 400 MB (15 pages), with the same text. 400 MB, about 45 greyscale 300 dpi
# pages, leaves the GPU path's own memory room under the 90% budget.
DEFAULT_RANGE_MAX_IMAGE_MB = 400
# 0 leaves Docling's own queue_max_size (100 pages between stages). A smaller
# queue did not lower peak memory on a scanned PDF in testing, so it is not
# changed unless set.
DEFAULT_QUEUE_MAX_SIZE = 0
# Time each range of pages may take, per page in it. On 3 CPUs with OCR on
# every page, conversion took about 10 s a page for text and 31 s for pages of
# tables, so this is a stall, not a slow document. A limit on the whole
# document instead would fail every document over a few hundred pages,
# however steadily it was converting.
DEFAULT_SECONDS_PER_PAGE = 120
# 0: no limit on the whole document beyond the per-range one.
DEFAULT_CONVERSION_TIMEOUT_SECONDS = 0

# Share of the container memory limit the worker and the Docling child may
# use together before the child is killed. The margin is for growth between two
# samples: Kubernetes sets memory.oom.group on cgroup v2, so reaching the limit
# kills every process in the container, not just the child.
# A document between this budget and the limit converted before MEKO-1393 and
# is now stopped, so the budget sits as close to the limit as the sampling
# interval allows.
DEFAULT_MAX_MEMORY_FRACTION = 0.9
# What converting one range is expected to add to the memory in use: a base
# for the pages themselves, plus a multiple of what the range's images decode
# to. Before a document, a child that has converted before is replaced when
# the memory in use now plus this for the document's largest range would pass
# the budget. On the prod image (3 CPUs, no GPU) the container held 1.4-1.7
# GiB after a document and 2.15 GiB between the ranges of one, and a range
# added 0.85 GiB for 25 text pages, 1.0 GiB for 400 MB of images, 2.0 GiB for
# 650 MB and 2.65 GiB for 1.3 GB; the estimate is over each of those.
RANGE_BASE_GROWTH_BYTES = 1_000_000_000
RANGE_IMAGE_GROWTH_FACTOR = 2

_CGROUP_V2_MEMORY = "/sys/fs/cgroup/memory.max"
_CGROUP_V1_MEMORY = "/sys/fs/cgroup/memory/memory.limit_in_bytes"
_CGROUP_V2_MEMORY_STAT = "/sys/fs/cgroup/memory.stat"
_CGROUP_V1_MEMORY_STAT = "/sys/fs/cgroup/memory/memory.stat"
_CGROUP_V2_CPU = "/sys/fs/cgroup/cpu.max"
_CGROUP_V1_CPU_QUOTA = "/sys/fs/cgroup/cpu/cpu.cfs_quota_us"
_CGROUP_V1_CPU_PERIOD = "/sys/fs/cgroup/cpu/cpu.cfs_period_us"
# cgroup v1 reports "no limit" as a number near 2**63.
_UNLIMITED_V1 = 1 << 60


def _read(path: str) -> Optional[str]:
    try:
        with open(path) as fh:
            return fh.read().strip()
    except OSError:
        return None


def container_memory_limit_bytes() -> Optional[int]:
    """The cgroup memory limit, or None when there isn't one."""
    raw = _read(_CGROUP_V2_MEMORY)
    if raw is not None:
        return None if raw == "max" else int(raw)
    raw = _read(_CGROUP_V1_MEMORY)
    if raw is not None and int(raw) < _UNLIMITED_V1:
        return int(raw)
    return None


def container_memory_in_use() -> Optional[int]:
    """Anonymous plus shared memory in the container's cgroup, or None.

    What the kernel can't reclaim when the container reaches its limit, so
    what an OOM kill depends on. RSS overstates it: it also counts mapped
    files, such as the 0.6 GiB of shared libraries Docling's child maps, which
    the kernel drops before it kills anything.
    """
    for path, keys in ((_CGROUP_V2_MEMORY_STAT, ("anon", "shmem")),
                       (_CGROUP_V1_MEMORY_STAT, ("total_rss", "total_shmem"))):
        raw = _read(path)
        if raw is None:
            continue
        stats = {}
        for line in raw.splitlines():
            key, _, value = line.partition(" ")
            stats[key] = value
        try:
            return sum(int(stats[key]) for key in keys)
        except (KeyError, ValueError):
            return None
    return None


def container_cpu_limit() -> Optional[int]:
    """The cgroup CPU quota rounded up to whole CPUs, or None."""
    raw = _read(_CGROUP_V2_CPU)
    if raw is not None:
        quota, _, period = raw.partition(" ")
        if quota == "max" or not period:
            return None
        return max(1, math.ceil(int(quota) / int(period)))
    quota, period = _read(_CGROUP_V1_CPU_QUOTA), _read(_CGROUP_V1_CPU_PERIOD)
    if quota is None or period is None or int(quota) <= 0:
        return None
    return max(1, math.ceil(int(quota) / int(period)))


def _env_int(name: str, default: int, minimum: int = 1) -> int:
    raw = os.getenv(name, "").strip()
    if not raw:
        return default
    try:
        value = int(raw)
    except ValueError:
        logger.warning("Ignoring %s=%r: not an integer", name, raw)
        return default
    if value < minimum:
        logger.warning("Ignoring %s=%r: below %d", name, raw, minimum)
        return default
    return value


def _env_bool(name: str, default: bool) -> bool:
    raw = os.getenv(name, "").strip().lower()
    if not raw:
        return default
    return raw in ("1", "true", "yes", "on")


@dataclass(frozen=True)
class PdfLimits:
    max_pages: int
    max_page_megapixels: int
    max_image_megapixels: int
    # Off: a PDF over a limit is logged and converted anyway. The limits are
    # estimates, so they log until production data shows no PDF that converts
    # today would be rejected. An unreadable or password-protected PDF is
    # rejected either way, since Docling cannot convert it.
    enforce: bool = False

    @classmethod
    def from_env(cls) -> "PdfLimits":
        return cls(
            max_pages=_env_int("PDF_MAX_PAGES", DEFAULT_MAX_PAGES),
            max_page_megapixels=_env_int(
                "PDF_MAX_PAGE_MEGAPIXELS", DEFAULT_MAX_PAGE_MEGAPIXELS),
            max_image_megapixels=_env_int(
                "PDF_MAX_IMAGE_MEGAPIXELS", DEFAULT_MAX_IMAGE_MEGAPIXELS),
            enforce=_env_bool("PDF_LIMITS_ENFORCE", False),
        )


@dataclass(frozen=True)
class DoclingSettings:
    single_pass_max_pages: int
    page_range_size: int
    # 0: Docling's default.
    queue_max_size: int
    # Converting in a separate process is the default; false converts in the
    # worker itself, as before, with no memory watchdog or timeout.
    isolate: bool
    # 0: none.
    conversion_timeout_seconds: int
    # Memory in use (DoclingSupervisor.memory_in_use) over which the child
    # is killed. 0 disables the watchdog: no limit could be found and none set.
    max_memory_bytes: int
    seconds_per_page: int = DEFAULT_SECONDS_PER_PAGE
    page_ranges: bool = DEFAULT_PAGE_RANGES
    # 0: ranges by page count only.
    range_max_image_bytes: int = DEFAULT_RANGE_MAX_IMAGE_MB * 1_000_000

    @classmethod
    def from_env(cls) -> "DoclingSettings":
        limit = container_memory_limit_bytes()
        default_max = int(limit * DEFAULT_MAX_MEMORY_FRACTION) if limit else 0
        max_memory = _env_int("DOCLING_MAX_MEMORY_BYTES", default_max, minimum=0)
        return cls(
            single_pass_max_pages=_env_int(
                "DOCLING_SINGLE_PASS_MAX_PAGES", DEFAULT_SINGLE_PASS_MAX_PAGES,
                minimum=0),
            page_range_size=_env_int(
                "DOCLING_PAGE_RANGE_SIZE", DEFAULT_PAGE_RANGE_SIZE),
            queue_max_size=_env_int(
                "DOCLING_QUEUE_MAX_SIZE", DEFAULT_QUEUE_MAX_SIZE, minimum=0),
            isolate=_env_bool("DOCLING_ISOLATION", True),
            conversion_timeout_seconds=_env_int(
                "DOCLING_CONVERSION_TIMEOUT_SECONDS",
                DEFAULT_CONVERSION_TIMEOUT_SECONDS, minimum=0),
            max_memory_bytes=max_memory,
            seconds_per_page=_env_int(
                "DOCLING_SECONDS_PER_PAGE", DEFAULT_SECONDS_PER_PAGE),
            page_ranges=_env_bool("DOCLING_PAGE_RANGES", DEFAULT_PAGE_RANGES),
            range_max_image_bytes=_env_int(
                "DOCLING_RANGE_MAX_IMAGE_MB", DEFAULT_RANGE_MAX_IMAGE_MB,
                minimum=0) * 1_000_000,
        )

    def plan_ranges(self, page_image_bytes: Sequence[int]) -> List[Tuple[int, int]]:
        """The page ranges, first and last page inclusive, to convert in.

        ``page_image_bytes`` has one entry per page. The whole document is one
        range when page_ranges is off, or when it has at most
        single_pass_max_pages pages and its images fit range_max_image_bytes.
        Otherwise each range has at most
        page_range_size pages and ends before the page that would take its
        images over range_max_image_bytes; a page over that on its own gets a
        range to itself.
        """
        pages = len(page_image_bytes)
        budget = self.range_max_image_bytes
        if not self.page_ranges or (pages <= self.single_pass_max_pages and (
                not budget or sum(page_image_bytes) <= budget)):
            return [(1, max(pages, 1))]
        ranges, start, used = [], 1, 0
        for page, cost in enumerate(page_image_bytes, start=1):
            if page > start and (page - start >= self.page_range_size
                                 or (budget and used + cost > budget)):
                ranges.append((start, page - 1))
                start, used = page, 0
            used += cost
        ranges.append((start, pages))
        return ranges

    @staticmethod
    def largest_range_image_bytes(ranges: Sequence[Tuple[int, int]],
                                  page_image_bytes: Sequence[int]) -> int:
        return max((sum(page_image_bytes[start - 1:end]) for start, end in ranges),
                   default=0)

    @staticmethod
    def expected_growth_bytes(range_image_bytes: int) -> int:
        """What converting a range whose images decode to ``range_image_bytes``
        is expected to add to the memory in use."""
        return RANGE_BASE_GROWTH_BYTES + RANGE_IMAGE_GROWTH_FACTOR * range_image_bytes


def child_environment(base: dict) -> dict:
    """The environment the Docling child starts with.

    Both settings take effect only at process start, which is why they are
    set here rather than by the child itself. An explicit value always wins.
    """
    env = dict(base)
    # glibc otherwise keeps up to 8 arenas per core, and memory freed by
    # Docling's worker threads stays in them instead of going back to the OS.
    env.setdefault("MALLOC_ARENA_MAX", "2")
    if "DOCLING_NUM_THREADS" not in env and "OMP_NUM_THREADS" not in env:
        cpus = container_cpu_limit()
        if cpus:
            env["DOCLING_NUM_THREADS"] = str(cpus)
            env["OMP_NUM_THREADS"] = str(cpus)
    return env
