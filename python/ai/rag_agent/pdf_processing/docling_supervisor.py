"""Runs Docling in a child process the worker can kill.

Docling's memory grows with the document, and a document that needs more than
the container has used to get the whole worker OOMKilled. The work queue then
handed the same file to the next worker, until the task had expired three
times (MEKO-1393). Here the worker samples the memory in use, kills the child
once it passes DOCLING_MAX_MEMORY_BYTES, and fails the one document with a reason.
In a container that is the cgroup's anonymous and shared memory, which is what
an OOM kill depends on; elsewhere, the same for the worker and the child.

The watchdog has to act before the container limit, not rely on the kernel:
on cgroup v2 Kubernetes sets memory.oom.group, so an OOM kill takes every
process in the container, the worker included. Where that isn't set, the child
asks to be the OOM killer's first choice (docling_child.main).

The child keeps the models loaded between documents and is replaced when it
dies, or before a document that would not fit beside what it holds now:
memory freed by Python and the model runtimes is not always returned to the
OS, so a document that converts on a fresh child could otherwise fail on one
a heavy document left large. The check waits for the document's preflight,
which says how much its largest range of pages will need
(DoclingSettings.expected_growth_bytes), so a light document still reuses a
warm child after a heavy one. A replaced document starts again, preflight
included, on the fresh child.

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

from pdf_processing.docling_settings import (
    DoclingSettings,
    child_environment,
    container_memory_in_use,
    container_memory_limit_bytes,
)
from pdf_processing.errors import (
    PdfConversionError,
    PdfConversionMemoryError,
    PdfConversionTimeoutError,
    PdfRejectedError,
    PdfWorkerUnavailableError,
)

logger = logging.getLogger(__name__)

_POLL_SECONDS = 0.25
_STOP_GRACE_SECONDS = 5
_WARMUP_TIMEOUT_SECONDS = 600
# Opening and checking the PDF, before the first range of pages starts.
_PREFLIGHT_TIMEOUT_SECONDS = 600
_PACKAGE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_CHILD_COMMAND = (sys.executable, "-m", "pdf_processing.docling_child")
_FROM_CGROUP = object()


def _gib(n: int) -> str:
    return f"{n / (1 << 30):.1f} GiB"


class _ChildDied(Exception):
    def __init__(self, returncode: Optional[int]):
        super().__init__(returncode)
        self.returncode = returncode


class _NeedsFreshChild(Exception):
    pass


class DoclingSupervisor:
    def __init__(self, settings: DoclingSettings,
                 child_command: Optional[List[str]] = None,
                 container_memory=_FROM_CGROUP):
        """``container_memory`` returns the container's memory in use, or None
        to fall back to the worker's and the child's. By default the cgroup's,
        when the container has a memory limit."""
        self.settings = settings
        self.child_command = list(child_command or DEFAULT_CHILD_COMMAND)
        if container_memory is _FROM_CGROUP:
            container_memory = (container_memory_in_use
                                if container_memory_limit_bytes() else None)
        self._container_memory: Optional[Callable[[], Optional[int]]] = container_memory
        self._proc: Optional[subprocess.Popen] = None
        self._reply_fd: Optional[int] = None
        self._buffer = b""
        self._lock = threading.Lock()
        self._peak_memory = 0
        # Documents the current child has been sent. A fresh child gains
        # nothing from being replaced.
        self._documents = 0
        # Whether the current child has loaded its models.
        self._warm = False

    # ---------------------------------------------------------------- public

    def warmup(self) -> None:
        """Start the child and load the models, so the first PDF doesn't wait."""
        with self._lock:
            self._ensure_warm()

    def convert(self, pdf_path: str, label: str) -> str:
        """Convert a local PDF to Markdown in the child. ``label`` names it in messages."""
        with self._lock:
            try:
                return self._convert(pdf_path, label, may_replace=True)
            except _NeedsFreshChild:
                return self._convert(pdf_path, label, may_replace=False)

    def stop(self) -> None:
        with self._lock:
            self._stop()

    # -------------------------------------------------------------- internals

    def _convert(self, pdf_path: str, label: str, may_replace: bool) -> str:
        self._ensure_warm()
        fd, out_path = tempfile.mkstemp(suffix=".md")
        os.close(fd)
        started = time.monotonic()
        self._peak_memory = 0
        progress = {"page_count": None, "pages_done": 0}
        replace_if_full = may_replace and self._documents > 0
        self._documents += 1

        def on_event(event: Dict) -> None:
            if event["event"] == "preflight":
                if replace_if_full:
                    self._check_room(event, label)
                progress["page_count"] = event["page_count"]
                logger.info(
                    "PDF preflight passed: file=%s, pages=%d, image_mb=%d, "
                    "ranges=%s", label, event["page_count"],
                    event.get("image_bytes", 0) // 1_000_000,
                    event.get("ranges"))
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
            "peak_memory=%s",
            label, progress["page_count"], time.monotonic() - started,
            _gib(self._peak_memory),
        )
        return markdown

    def _check_room(self, preflight: Dict, label: str) -> None:
        """Raise _NeedsFreshChild if the document's largest range is not
        expected to fit beside the memory in use now."""
        budget = self.settings.max_memory_bytes
        if not budget:
            return
        used = self.memory_in_use()
        needed = self.settings.expected_growth_bytes(
            preflight.get("range_image_bytes", 0))
        if used + needed > budget:
            logger.info(
                "Replacing Docling child pid=%d before file=%s: %s in use and "
                "%s expected for its largest range of pages is over %s",
                self._proc.pid, label, _gib(used), _gib(needed), _gib(budget))
            # Stopped here, before _convert removes the output file: the child
            # is converting meanwhile, and would otherwise write it again.
            self._stop(kill=True)
            raise _NeedsFreshChild()

    def _ensure_warm(self) -> None:
        """Start the child if needed, and have it load its models.

        Docling otherwise loads them in the first convert(), inside the first
        range's time limit, which is sized for converting pages: a short
        document on a new child would fail over a slow model load.
        """
        self._ensure_started()
        if self._warm:
            return
        try:
            self._request({"op": "warmup"}, timeout=_WARMUP_TIMEOUT_SECONDS,
                          label="model warmup")
        except PdfConversionTimeoutError:
            reason = f"took longer than {_WARMUP_TIMEOUT_SECONDS} seconds"
        except PdfConversionMemoryError:
            # The messages _request raises here blame the PDF, which is not
            # open yet.
            reason = "ran out of memory"
        except PdfConversionError as e:
            reason = f"failed ({e})"
        else:
            self._warm = True
            return
        # A child whose models failed to load is not reused. Not the
        # document's fault: the preprocessor retries the task.
        self._stop(kill=True)
        raise PdfWorkerUnavailableError(
            f"Loading the PDF models {reason}, before the PDF was opened."
        )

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
                # Its own process group, so _stop can kill anything it started.
                start_new_session=True,
            )
        except BaseException:
            os.close(read_fd)
            raise
        finally:
            os.close(write_fd)
        self._reply_fd = read_fd
        self._buffer = b""
        self._documents = 0
        self._warm = False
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
        if proc is not None:
            # The group, not only the child: a process Docling started would
            # otherwise outlive it and keep its memory in the container.
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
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

    def _child_memory(self) -> int:
        """Memory of the child and anything it started (process_memory)."""
        try:
            child = psutil.Process(self._proc.pid)
            procs = [child] + child.children(recursive=True)
        except psutil.Error:
            return 0
        return sum(process_memory(p) for p in procs)

    def memory_in_use(self) -> int:
        """What the watchdog holds against DOCLING_MAX_MEMORY_BYTES."""
        if self._container_memory is not None:
            used = self._container_memory()
            if used is not None:
                return used
        return self._child_memory() + process_memory(psutil.Process())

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
        budget = self.settings.max_memory_bytes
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
                used = self.memory_in_use()
                self._peak_memory = max(self._peak_memory, used)
                if budget and used > budget:
                    self._stop(kill=True)
                    raise PdfConversionMemoryError(
                        f"Converting this PDF needed more than {_gib(budget)} "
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


def process_memory(proc: psutil.Process) -> int:
    """A process's anonymous plus shared memory; its RSS where Linux's
    /proc/<pid>/status is not available.

    RSS also counts mapped files, which the kernel can drop under pressure.
    """
    try:
        with open(f"/proc/{proc.pid}/status") as fh:
            anon = parse_status_memory(fh.read())
        if anon is not None:
            return anon
    except OSError:
        pass
    try:
        return proc.memory_info().rss
    except psutil.Error:
        return 0


def parse_status_memory(status: str) -> Optional[int]:
    """RssAnon + RssShmem in bytes from /proc/<pid>/status, or None."""
    fields = {}
    for line in status.splitlines():
        key, _, value = line.partition(":")
        if key in ("RssAnon", "RssShmem"):
            fields[key] = int(value.split()[0]) * 1024  # reported in kB
    if "RssAnon" not in fields:
        return None
    return fields["RssAnon"] + fields.get("RssShmem", 0)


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
                    "Docling runs in a child process: max_memory=%s, "
                    "seconds_per_page=%d, timeout=%s, page_ranges=%s, "
                    "single_pass_max_pages=%d, page_range=%d, "
                    "range_max_image_mb=%d, queue_max_size=%s",
                    _gib(settings.max_memory_bytes) if settings.max_memory_bytes else "unlimited",
                    settings.seconds_per_page,
                    f"{settings.conversion_timeout_seconds}s"
                    if settings.conversion_timeout_seconds else "none",
                    settings.page_ranges,
                    settings.single_pass_max_pages, settings.page_range_size,
                    settings.range_max_image_bytes // 1_000_000,
                    settings.queue_max_size or "docling default",
                )
                _supervisor = DoclingSupervisor(settings)
    return _supervisor
