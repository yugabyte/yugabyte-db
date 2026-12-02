"""Limits and tuning for PDF conversion, read from the environment.

Shared by the worker and the Docling child process, which reads the same
environment because the worker starts it with a copy of its own.
"""

from __future__ import annotations

import logging
import math
import os
from dataclasses import dataclass
from typing import Optional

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

# A document of up to this many pages is converted in one call, as before
# MEKO-1393; a longer one in ranges of DEFAULT_PAGE_RANGE_SIZE. Ranges bound
# memory but change the text: a paragraph that runs across a range boundary
# comes out as two. So they are used only where one call risks running out of
# memory.
DEFAULT_SINGLE_PASS_MAX_PAGES = 100
DEFAULT_PAGE_RANGE_SIZE = 25
# 0 leaves Docling's own queue_max_size (100 pages between stages). A smaller
# queue did not lower peak memory on a scanned PDF in testing, so it is not
# changed unless set.
DEFAULT_QUEUE_MAX_SIZE = 0
# Time each range of pages may take, per page in it. Converting runs at about
# 10 s a page on 3 CPUs with OCR on every page, so this is a stall, not a slow
# document. A limit on the whole document instead would fail every document
# over a few hundred pages, however steadily it was converting.
DEFAULT_SECONDS_PER_PAGE = 60
# 0: no limit on the whole document beyond the per-range one.
DEFAULT_CONVERSION_TIMEOUT_SECONDS = 0

# Share of the container memory limit the worker and the Docling child may
# use together before the child is killed, and the share the child alone may
# keep between documents before it is replaced. The margin is for growth between two
# samples: Kubernetes sets memory.oom.group on cgroup v2, so reaching the limit
# kills every process in the container, not just the child.
# A document between this budget and the limit converted before MEKO-1393 and
# is now stopped, so the budget sits as close to the limit as the sampling
# interval allows.
DEFAULT_MAX_RSS_FRACTION = 0.9
DEFAULT_RECYCLE_RSS_FRACTION = 0.6

_CGROUP_V2_MEMORY = "/sys/fs/cgroup/memory.max"
_CGROUP_V1_MEMORY = "/sys/fs/cgroup/memory/memory.limit_in_bytes"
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
    # RSS of the worker and the child together, over which the child is
    # killed. 0 disables the watchdog: no limit could be found and none set.
    max_rss_bytes: int
    # RSS of the child alone, over which it is replaced between documents.
    recycle_rss_bytes: int
    seconds_per_page: int = DEFAULT_SECONDS_PER_PAGE

    @classmethod
    def from_env(cls) -> "DoclingSettings":
        limit = container_memory_limit_bytes()
        default_max = int(limit * DEFAULT_MAX_RSS_FRACTION) if limit else 0
        max_rss = _env_int("DOCLING_MAX_RSS_BYTES", default_max, minimum=0)
        recycle = _env_int(
            "DOCLING_RECYCLE_RSS_BYTES",
            int(limit * DEFAULT_RECYCLE_RSS_FRACTION) if limit else 0,
            minimum=0,
        )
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
            max_rss_bytes=max_rss,
            recycle_rss_bytes=recycle,
            seconds_per_page=_env_int(
                "DOCLING_SECONDS_PER_PAGE", DEFAULT_SECONDS_PER_PAGE),
        )

    def range_size_for(self, page_count: int) -> int:
        """Pages per Docling call for a document of ``page_count`` pages."""
        if page_count <= self.single_pass_max_pages:
            return max(page_count, 1)
        return self.page_range_size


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
