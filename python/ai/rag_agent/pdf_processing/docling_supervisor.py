"""Runs Docling in a child process the worker can kill.

Docling's memory grows with the document, and a document that needs more than
the container has used to get the whole worker OOMKilled. The work queue then
handed the same file to the next worker, until the task had expired three
times (MEKO-1393). Here the worker samples its own RSS and the child's, kills
the child once the two together pass DOCLING_MAX_RSS_BYTES, and fails the one
document with a reason.

The watchdog has to act before the container limit, not rely on the kernel:
on cgroup v2 Kubernetes sets memory.oom.group, so an OOM kill takes every
process in the container, the worker included. Where that isn't set, the child
asks to be the OOM killer's first choice (docling_child.main).

The child keeps the models loaded between documents and is replaced when it
dies, or between documents once its RSS stays above DOCLING_RECYCLE_RSS_BYTES:
memory freed by Python and the model runtimes is not always returned to the
OS, so a long-lived converter otherwise ratchets up.

The child is started with subprocess rather than multiprocessing so the worker
never imports torch or initializes CUDA, and so the child does not re-import
the worker's __main__.
"""

from __future__ import annotations

import json
import logging
import os
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Callable, Dict, List, Optional

import psutil

from pdf_processing.docling_settings import DoclingSettings, child_environment
from pdf_processing.errors import (
    PdfConversionError,
    PdfConversionMemoryError,
    PdfConversionTimeoutError,
    PdfRejectedError,
)

logger = logging.getLogger(__name__)

_POLL_SECONDS = 0.25
_STOP_GRACE_SECONDS = 5
_WARMUP_TIMEOUT_SECONDS = 600
# Opening and checking the PDF, before the first range of pages starts.
_PREFLIGHT_TIMEOUT_SECONDS = 600
_PACKAGE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_CHILD_COMMAND = (sys.executable, "-m", "pdf_processing.docling_child")


def _gib(n: int) -> str:
    return f"{n / (1 << 30):.1f} GiB"


class _ChildDied(Exception):
    def __init__(self, returncode: Optional[int]):
        super().__init__(returncode)
        self.returncode = returncode


class DoclingSupervisor:
    def __init__(self, settings: DoclingSettings,
                 child_command: Optional[List[str]] = None):
        self.settings = settings
        self.child_command = list(child_command or DEFAULT_CHILD_COMMAND)
        self._proc: Optional[subprocess.Popen] = None
        self._reply_fd: Optional[int] = None
        self._buffer = b""
        self._lock = threading.Lock()
        self._peak_rss = 0

    # ---------------------------------------------------------------- public

    def warmup(self) -> None:
        """Start the child and load the models, so the first PDF doesn't wait."""
        with self._lock:
            self._ensure_started()
            self._request({"op": "warmup"}, timeout=_WARMUP_TIMEOUT_SECONDS,
                          label="model warmup")

    def convert(self, pdf_path: str, label: str) -> str:
        """Convert a local PDF to Markdown in the child. ``label`` names it in messages."""
        with self._lock:
            self._ensure_started()
            fd, out_path = tempfile.mkstemp(suffix=".md")
            os.close(fd)
            started = time.monotonic()
            self._peak_rss = 0
            progress = {"page_count": None, "pages_done": 0}

            def on_event(event: Dict) -> None:
                if event["event"] == "preflight":
                    progress["page_count"] = event["page_count"]
                    logger.info("PDF preflight passed: file=%s, pages=%d",
                                label, event["page_count"])
                    log_over_limits(label, event.get("over_limits") or ())
                elif event["event"] == "progress":
                    progress["pages_done"] = event["pages_done"]
                    logger.info("Converted pages 1-%d of %d: file=%s",
                                event["pages_done"], event["page_count"], label)

            try:
                self._request(
                    {"op": "convert", "pdf_path": pdf_path, "out_path": out_path},
                    timeout=self.settings.conversion_timeout_seconds,
                    label=label, on_event=on_event, progress=progress,
                    seconds_per_page=self.settings.seconds_per_page,
                )
                with open(out_path, encoding="utf-8") as fh:
                    markdown = fh.read()
            finally:
                try:
                    os.remove(out_path)
                except OSError:
                    pass
            logger.info(
                "Docling child converted file=%s: pages=%s, seconds=%.1f, "
                "peak_rss=%s",
                label, progress["page_count"], time.monotonic() - started,
                _gib(self._peak_rss),
            )
            self._maybe_recycle()
            return markdown

    def stop(self) -> None:
        with self._lock:
            self._stop()

    # -------------------------------------------------------------- internals

    def _ensure_started(self) -> None:
        if self._proc is not None and self._proc.poll() is None:
            return
        self._stop()
        read_fd, write_fd = os.pipe()
        env = child_environment(os.environ)
        env["PYTHONPATH"] = os.pathsep.join(
            p for p in (_PACKAGE_ROOT, env.get("PYTHONPATH")) if p)
        try:
            self._proc = subprocess.Popen(
                self.child_command + ["--reply-fd", str(write_fd)],
                stdin=subprocess.PIPE,
                pass_fds=(write_fd,),
                env=env,
                cwd=_PACKAGE_ROOT,
            )
        except BaseException:
            os.close(read_fd)
            raise
        finally:
            os.close(write_fd)
        self._reply_fd = read_fd
        self._buffer = b""
        logger.info("Started Docling child process pid=%d", self._proc.pid)

    def _stop(self, kill: bool = False) -> None:
        proc, self._proc = self._proc, None
        if proc is not None and proc.poll() is None:
            if not kill:
                try:
                    proc.stdin.write(b'{"op": "exit"}\n')
                    proc.stdin.flush()
                    proc.wait(timeout=_STOP_GRACE_SECONDS)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        if proc is not None and proc.stdin is not None:
            try:
                proc.stdin.close()
            except OSError:
                pass
        if self._reply_fd is not None:
            os.close(self._reply_fd)
            self._reply_fd = None
        self._buffer = b""

    def _rss(self) -> int:
        """RSS of the child and anything it started."""
        try:
            child = psutil.Process(self._proc.pid)
            procs = [child] + child.children(recursive=True)
            return sum(p.memory_info().rss for p in procs)
        except psutil.Error:
            return 0

    def _maybe_recycle(self) -> None:
        limit = self.settings.recycle_rss_bytes
        if not limit or self._proc is None:
            return
        rss = self._rss()
        if rss > limit:
            logger.info("Replacing Docling child pid=%d: RSS %s is over %s",
                        self._proc.pid, _gib(rss), _gib(limit))
            self._stop()

    def _send(self, message: Dict) -> None:
        try:
            self._proc.stdin.write((json.dumps(message) + "\n").encode())
            self._proc.stdin.flush()
        except OSError:
            raise _ChildDied(self._proc.wait())

    def _read_event(self, wait: float) -> Optional[Dict]:
        """One reply, or None if none arrived within ``wait`` seconds."""
        while b"\n" not in self._buffer:
            ready, _, _ = select.select([self._reply_fd], [], [], wait)
            if not ready:
                return None
            data = os.read(self._reply_fd, 65536)
            if not data:  # the child closed its end: it has exited
                raise _ChildDied(self._proc.wait())
            self._buffer += data
        line, self._buffer = self._buffer.split(b"\n", 1)
        return json.loads(line)

    def _request(self, message: Dict, timeout: float, label: str,
                 on_event: Optional[Callable[[Dict], None]] = None,
                 progress: Optional[Dict] = None,
                 seconds_per_page: int = 0) -> Dict:
        """Send ``message`` and wait for its reply, policing the child meanwhile.

        ``timeout`` bounds the whole request (0: no bound). With
        ``seconds_per_page``, each range of pages the child starts must also
        finish within that many seconds per page in it, so a document of any
        length converts as long as it keeps moving, and a stall is caught
        within one range.
        """
        started = time.monotonic()
        deadline = started + timeout if timeout else None
        stage = None  # None before the first range: opening and checking the PDF
        stage_budget = _PREFLIGHT_TIMEOUT_SECONDS
        stage_deadline = started + stage_budget if seconds_per_page else None
        max_rss = self.settings.max_rss_bytes
        try:
            self._send(message)
            while True:
                event = self._read_event(_POLL_SECONDS)
                if event is not None:
                    kind = event["event"]
                    if kind in ("ok", "done"):
                        return event
                    if kind == "rejected":
                        raise PdfRejectedError(event["message"])
                    if kind == "error":
                        raise PdfConversionError(
                            f"{event['error_type']}: {event['message']}")
                    if kind == "range" and seconds_per_page:
                        stage = (event["start"], event["end"])
                        stage_budget = seconds_per_page * (stage[1] - stage[0] + 1)
                        stage_deadline = time.monotonic() + stage_budget
                    if on_event is not None:
                        on_event(event)
                rss = self._rss()
                self._peak_rss = max(self._peak_rss, rss)
                if max_rss and rss + _own_rss() > max_rss:
                    self._stop(kill=True)
                    raise PdfConversionMemoryError(
                        f"Converting this PDF needed more than {_gib(max_rss)} "
                        f"of memory{_where(progress)}, and was stopped. Split "
                        f"it into smaller files or remove scanned pages."
                    )
                now = time.monotonic()
                if deadline is not None and now > deadline:
                    self._stop(kill=True)
                    raise PdfConversionTimeoutError(
                        f"Converting this PDF took longer than "
                        f"{timeout:.0f} seconds{_where(progress)}, and was "
                        f"stopped. Split it into smaller files."
                    )
                if stage_deadline is not None and now > stage_deadline:
                    self._stop(kill=True)
                    what = ("Opening this PDF" if stage is None
                            else f"Converting pages {stage[0]}-{stage[1]} of this PDF")
                    raise PdfConversionTimeoutError(
                        f"{what} took longer than {stage_budget:.0f} seconds"
                        f"{_where(progress)}, and was stopped. Split it into "
                        f"smaller files."
                    )
        except _ChildDied as died:
            self._stop(kill=True)
            raise _died_error(died.returncode, progress, label) from None


def log_over_limits(label: str, over_limits) -> None:
    """Report the PDF limits a file is over while they are not enforced.

    Searched for in the logs to decide whether PDF_LIMITS_ENFORCE is safe.
    """
    for message in over_limits:
        logger.warning("PDF over limit, not enforced: file=%s: %s",
                       label, message)


def _own_rss() -> int:
    try:
        return psutil.Process().memory_info().rss
    except psutil.Error:
        return 0


def _where(progress: Optional[Dict]) -> str:
    if not progress or not progress.get("page_count"):
        return ""
    return (f" (after {progress['pages_done']} of "
            f"{progress['page_count']} pages)")


def _died_error(returncode: Optional[int], progress: Optional[Dict],
                label: str) -> Exception:
    logger.error("Docling child exited with code %s while converting %s",
                 returncode, label)
    if returncode == -signal.SIGKILL:
        # Not the watchdog, which raises its own error. The kernel's OOM
        # killer, where memory.oom.group is off and it picked the child.
        return PdfConversionMemoryError(
            f"Converting this PDF ran out of memory{_where(progress)}, and "
            f"was stopped. Split it into smaller files or remove scanned pages."
        )
    return PdfConversionError(
        f"The PDF converter stopped unexpectedly (exit code {returncode})"
        f"{_where(progress)}."
    )


_supervisor: Optional[DoclingSupervisor] = None
_supervisor_lock = threading.Lock()


def get_supervisor() -> DoclingSupervisor:
    global _supervisor
    if _supervisor is None:
        with _supervisor_lock:
            if _supervisor is None:
                settings = DoclingSettings.from_env()
                logger.info(
                    "Docling runs in a child process: max_rss=%s, recycle_rss=%s, "
                    "seconds_per_page=%d, timeout=%s, single_pass_max_pages=%d, "
                    "page_range=%d, queue_max_size=%s",
                    _gib(settings.max_rss_bytes) if settings.max_rss_bytes else "unlimited",
                    _gib(settings.recycle_rss_bytes) if settings.recycle_rss_bytes else "never",
                    settings.seconds_per_page,
                    f"{settings.conversion_timeout_seconds}s"
                    if settings.conversion_timeout_seconds else "none",
                    settings.single_pass_max_pages, settings.page_range_size,
                    settings.queue_max_size or "docling default",
                )
                _supervisor = DoclingSupervisor(settings)
    return _supervisor
