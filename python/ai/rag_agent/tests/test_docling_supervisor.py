"""DoclingSupervisor against a real child process (MEKO-1393).

The child is tests/fake_docling_child.py: the real request loop with Docling
replaced by commands, so memory, exits and timeouts are real.
"""

import os
import signal
import sys

import psutil
import pytest

from pdf_processing.docling_settings import DoclingSettings
from pdf_processing.docling_supervisor import DoclingSupervisor, parse_status_memory
from pdf_processing.errors import (
    PdfConversionError,
    PdfConversionMemoryError,
    PdfConversionTimeoutError,
    PdfRejectedError,
)

FAKE_CHILD = os.path.join(os.path.dirname(__file__), "fake_docling_child.py")
MiB = 1 << 20


def settings(**overrides):
    base = dict(single_pass_max_pages=100, page_range_size=25,
                queue_max_size=0, isolate=True,
                conversion_timeout_seconds=30, max_memory_bytes=0)
    base.update(overrides)
    return DoclingSettings(**base)


@pytest.fixture
def make_supervisor():
    created = []

    def make(container_memory=None, **overrides):
        # None: the worker's and the child's own memory, whatever cgroup the
        # tests run in.
        sup = DoclingSupervisor(settings(**overrides),
                                child_command=[sys.executable, FAKE_CHILD],
                                container_memory=container_memory)
        created.append(sup)
        return sup

    yield make
    for sup in created:
        sup.stop()


@pytest.fixture
def command(tmp_path):
    def write(text):
        path = tmp_path / f"cmd{len(list(tmp_path.iterdir()))}.pdf"
        path.write_text(text)
        return str(path)
    return write


def child_pid(sup):
    return sup._proc.pid if sup._proc and sup._proc.poll() is None else None


class TestConvert:

    def test_returns_the_markdown_and_keeps_the_child(self, make_supervisor, command):
        sup = make_supervisor()
        assert sup.convert(command("ok # Title"), "a.pdf") == "# Title"
        pid = child_pid(sup)
        assert sup.convert(command("ok second"), "b.pdf") == "second"
        assert child_pid(sup) == pid

    def test_leaves_no_output_file_behind(self, make_supervisor, command, tmp_path,
                                          monkeypatch):
        out_dir = tmp_path / "out"
        out_dir.mkdir()
        monkeypatch.setenv("TMPDIR", str(out_dir))
        import tempfile
        monkeypatch.setattr(tempfile, "tempdir", str(out_dir))
        sup = make_supervisor()
        sup.convert(command("ok x"), "a.pdf")
        with pytest.raises(PdfConversionError):
            sup.convert(command("raise boom"), "b.pdf")
        assert list(out_dir.iterdir()) == []

    def test_preflight_rejection_keeps_the_child(self, make_supervisor, command):
        sup = make_supervisor()
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)
        with pytest.raises(PdfRejectedError, match="password-protected"):
            sup.convert(command("reject The PDF is password-protected."), "b.pdf")
        assert child_pid(sup) == pid

    def test_an_error_in_the_child_is_reported_and_the_child_kept(self, make_supervisor,
                                                                  command):
        sup = make_supervisor()
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)
        with pytest.raises(PdfConversionError, match="RuntimeError: boom"):
            sup.convert(command("raise boom"), "b.pdf")
        assert child_pid(sup) == pid


class TestContainment:
    """A document that goes wrong fails alone, and the next one converts."""

    def test_over_the_memory_budget_kills_the_child_and_fails_the_document(
            self, make_supervisor, command):
        # Held to the child's memory alone: pytest's own RSS, which would
        # otherwise count too, shrinks by more than 600 MiB when macOS
        # compresses it once the suite has loaded Docling.
        sup = make_supervisor(max_memory_bytes=300 * MiB)
        sup._container_memory = sup._child_memory
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)

        with pytest.raises(PdfConversionMemoryError) as raised:
            sup.convert(command("hold 600"), "big.pdf")
        # The watchdog's message, not the one for a kill from outside.
        assert "needed more than" in str(raised.value)
        assert "after 1 of 3 pages" in str(raised.value)
        assert not psutil.pid_exists(pid) or \
            psutil.Process(pid).status() == psutil.STATUS_ZOMBIE

        assert sup.convert(command("ok next"), "c.pdf") == "next"
        assert child_pid(sup) != pid

    def test_in_a_container_the_cgroups_count_is_what_is_held_to_the_budget(
            self, make_supervisor, command):
        # The child's own 300 MiB is over the budget, but the container
        # reports little in use: no kill.
        sup = make_supervisor(max_memory_bytes=50 * MiB,
                              container_memory=lambda: 10 * MiB)
        assert sup.convert(command("keep 300"), "a.pdf") == "kept"
        # And the other way round.
        sup = make_supervisor(max_memory_bytes=1024 * MiB,
                              container_memory=lambda: 2048 * MiB)
        with pytest.raises(PdfConversionMemoryError, match="needed more than 1.0 GiB"):
            sup.convert(command("hold 1"), "b.pdf")

    def test_falls_back_to_the_processes_when_the_cgroup_cannot_be_read(
            self, make_supervisor, command):
        own = psutil.Process().memory_info().rss
        sup = make_supervisor(max_memory_bytes=own + 300 * MiB,
                              container_memory=lambda: None)
        with pytest.raises(PdfConversionMemoryError):
            sup.convert(command("hold 600"), "big.pdf")

    def test_killed_by_the_system_reads_as_out_of_memory(self, make_supervisor, command):
        sup = make_supervisor()
        with pytest.raises(PdfConversionMemoryError, match="ran out of memory"):
            sup.convert(command("sigkill"), "big.pdf")
        assert sup.convert(command("ok next"), "c.pdf") == "next"

    def test_a_crash_fails_the_document_and_the_next_one_converts(
            self, make_supervisor, command):
        sup = make_supervisor()
        with pytest.raises(PdfConversionError, match="exit code 3"):
            sup.convert(command("exit 3"), "bad.pdf")
        assert sup.convert(command("ok next"), "c.pdf") == "next"

    def test_over_the_time_limit_kills_the_child(self, make_supervisor, command):
        sup = make_supervisor(conversion_timeout_seconds=2)
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)
        with pytest.raises(PdfConversionTimeoutError, match="after 1 of 3 pages"):
            sup.convert(command("hang"), "slow.pdf")
        assert sup.convert(command("ok next"), "c.pdf") == "next"
        assert child_pid(sup) != pid

    def test_a_stalled_range_kills_the_child_and_names_the_pages(
            self, make_supervisor, command):
        sup = make_supervisor(seconds_per_page=1)
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)
        with pytest.raises(PdfConversionTimeoutError,
                           match=r"pages 2-2 of this PDF took longer than 1 seconds "
                                 r"\(after 1 of 3 pages\)"):
            sup.convert(command("stall"), "stuck.pdf")
        assert sup.convert(command("ok next"), "c.pdf") == "next"
        assert child_pid(sup) != pid

    def test_a_document_that_keeps_moving_is_not_stopped(self, make_supervisor, command):
        # 2.4 s in all, more than any one range may take, but each range
        # finishes inside its 1 s.
        sup = make_supervisor(seconds_per_page=1, conversion_timeout_seconds=0)
        assert sup.convert(command("slow 0.6"), "long.pdf") == "0.6"

    def test_opening_the_pdf_has_its_own_limit(self, make_supervisor, command,
                                               monkeypatch):
        import pdf_processing.docling_supervisor as supervisor
        monkeypatch.setattr(supervisor, "_PREFLIGHT_TIMEOUT_SECONDS", 1)
        sup = make_supervisor(seconds_per_page=60)
        with pytest.raises(PdfConversionTimeoutError,
                           match="Opening this PDF took longer than 1 seconds"):
            sup.convert(command("slow 2"), "big.pdf")

    def test_a_dead_idle_child_is_replaced(self, make_supervisor, command):
        sup = make_supervisor()
        sup.convert(command("ok warm"), "a.pdf")
        pid = child_pid(sup)
        os.kill(pid, signal.SIGKILL)
        sup._proc.wait()
        assert sup.convert(command("ok next"), "c.pdf") == "next"
        assert child_pid(sup) != pid


class TestWarmup:

    def test_a_new_child_loads_its_models_before_its_first_document(
            self, make_supervisor, command, tmp_path, monkeypatch):
        log = tmp_path / "warmups"
        monkeypatch.setenv("FAKE_WARMUP_LOG", str(log))
        sup = make_supervisor()
        sup.convert(command("ok a"), "a.pdf")
        first = child_pid(sup)
        sup.convert(command("ok b"), "b.pdf")
        assert log.read_text().split() == [str(first)]

        os.kill(first, signal.SIGKILL)
        sup._proc.wait()
        sup.convert(command("ok c"), "c.pdf")
        assert log.read_text().split() == [str(first), str(child_pid(sup))]

    def test_a_slow_load_gets_the_warmup_limit_not_the_ranges(
            self, make_supervisor, command, monkeypatch):
        monkeypatch.setenv("FAKE_WARMUP_SECONDS", "2")
        sup = make_supervisor(seconds_per_page=1)
        assert sup.convert(command("ok a"), "a.pdf") == "a"

    def test_a_load_over_the_limit_is_not_the_documents_fault(
            self, make_supervisor, command, monkeypatch):
        import pdf_processing.docling_supervisor as supervisor
        monkeypatch.setattr(supervisor, "_WARMUP_TIMEOUT_SECONDS", 1)
        monkeypatch.setenv("FAKE_WARMUP_SECONDS", "3")
        sup = make_supervisor()
        with pytest.raises(PdfConversionError,
                           match="Loading the PDF models took longer") as raised:
            sup.convert(command("ok a"), "a.pdf")
        # A ValueError would fail the document for good.
        assert not isinstance(raised.value, ValueError)


class TestFreshChild:
    """Before a document, a used child is replaced if the document's largest
    range is not expected to fit beside the memory in use now."""

    def used(self, make_supervisor, in_use=3 << 30, budget=5 << 30):
        return make_supervisor(max_memory_bytes=budget,
                               container_memory=lambda: in_use)

    def test_replaced_before_a_document_that_would_not_fit(
            self, make_supervisor, command):
        # 3 GiB in use, and 1 GB + 2 x 800 MB expected: over 5 GiB.
        sup = self.used(make_supervisor)
        sup.convert(command("ok a"), "a.pdf")
        pid = child_pid(sup)
        assert sup.convert(command("heavy 800 b"), "b.pdf") == "b"
        assert child_pid(sup) != pid

    def test_kept_for_a_document_that_fits(self, make_supervisor, command):
        # 3 GiB in use, and 1 GB + 2 x 100 MB expected: under 5 GiB.
        sup = self.used(make_supervisor)
        sup.convert(command("heavy 800 a"), "a.pdf")
        pid = child_pid(sup)
        assert sup.convert(command("heavy 100 b"), "b.pdf") == "b"
        assert sup.convert(command("ok c"), "c.pdf") == "c"
        assert child_pid(sup) == pid

    def test_a_fresh_child_is_not_replaced(self, make_supervisor, command):
        sup = self.used(make_supervisor)
        sup.warmup()
        pid = child_pid(sup)
        assert sup.convert(command("heavy 800 a"), "a.pdf") == "a"
        assert child_pid(sup) == pid

    def test_replaced_once_even_if_the_fresh_child_would_not_fit(
            self, make_supervisor, command):
        # The fresh child is not replaced again; the watchdog decides.
        sup = self.used(make_supervisor, in_use=4 << 30)
        sup.convert(command("ok a"), "a.pdf")
        pid = child_pid(sup)
        assert sup.convert(command("heavy 2000 b"), "b.pdf") == "b"
        assert child_pid(sup) != pid

    def test_never_replaced_without_a_budget(self, make_supervisor, command):
        sup = self.used(make_supervisor, budget=0)
        sup.convert(command("ok a"), "a.pdf")
        pid = child_pid(sup)
        sup.convert(command("heavy 5000 b"), "b.pdf")
        assert child_pid(sup) == pid


def test_stop_ends_the_child(make_supervisor, command):
    sup = make_supervisor()
    sup.convert(command("ok warm"), "a.pdf")
    proc = sup._proc
    sup.stop()
    assert proc.poll() is not None


def test_process_memory_counts_anon_and_shmem_not_mapped_files():
    status = ("Name:\tpython\nVmRSS:\t 4000000 kB\nRssAnon:\t 3400000 kB\n"
              "RssFile:\t  590000 kB\nRssShmem:\t   10000 kB\n")
    assert parse_status_memory(status) == 3410000 * 1024
    assert parse_status_memory("Name:\tkthreadd\n") is None
