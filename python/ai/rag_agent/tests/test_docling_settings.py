"""Limits read from the environment and the container (MEKO-1393)."""

import pytest

from pdf_processing import docling_settings as ds


@pytest.fixture
def cgroup(tmp_path, monkeypatch):
    """Point the cgroup paths at files the test writes."""
    paths = {}
    for name in ("_CGROUP_V2_MEMORY", "_CGROUP_V1_MEMORY", "_CGROUP_V2_CPU",
                 "_CGROUP_V1_CPU_QUOTA", "_CGROUP_V1_CPU_PERIOD"):
        path = tmp_path / name
        monkeypatch.setattr(ds, name, str(path))
        paths[name] = path
    return paths


class TestContainerLimits:

    def test_v2_memory(self, cgroup):
        cgroup["_CGROUP_V2_MEMORY"].write_text("6442450944\n")
        assert ds.container_memory_limit_bytes() == 6442450944

    def test_v2_unlimited(self, cgroup):
        cgroup["_CGROUP_V2_MEMORY"].write_text("max\n")
        assert ds.container_memory_limit_bytes() is None

    def test_v1_memory_and_its_unlimited_value(self, cgroup):
        cgroup["_CGROUP_V1_MEMORY"].write_text("4294967296\n")
        assert ds.container_memory_limit_bytes() == 4294967296
        cgroup["_CGROUP_V1_MEMORY"].write_text("9223372036854771712\n")
        assert ds.container_memory_limit_bytes() is None

    def test_no_cgroup(self, cgroup):
        assert ds.container_memory_limit_bytes() is None
        assert ds.container_cpu_limit() is None

    def test_v2_cpu_rounds_up(self, cgroup):
        cgroup["_CGROUP_V2_CPU"].write_text("300000 100000\n")
        assert ds.container_cpu_limit() == 3
        cgroup["_CGROUP_V2_CPU"].write_text("150000 100000\n")
        assert ds.container_cpu_limit() == 2
        cgroup["_CGROUP_V2_CPU"].write_text("max 100000\n")
        assert ds.container_cpu_limit() is None

    def test_v1_cpu(self, cgroup):
        cgroup["_CGROUP_V1_CPU_QUOTA"].write_text("200000")
        cgroup["_CGROUP_V1_CPU_PERIOD"].write_text("100000")
        assert ds.container_cpu_limit() == 2
        cgroup["_CGROUP_V1_CPU_QUOTA"].write_text("-1")
        assert ds.container_cpu_limit() is None


class TestDoclingSettings:

    def test_budgets_default_to_shares_of_the_container_limit(self, cgroup, monkeypatch):
        for var in ("DOCLING_MAX_RSS_BYTES", "DOCLING_RECYCLE_RSS_BYTES"):
            monkeypatch.delenv(var, raising=False)
        cgroup["_CGROUP_V2_MEMORY"].write_text(str(8 << 30))
        s = ds.DoclingSettings.from_env()
        assert s.max_rss_bytes == int(0.9 * (8 << 30))
        assert s.recycle_rss_bytes == int(0.6 * (8 << 30))

    def test_no_container_limit_means_no_watchdog(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_MAX_RSS_BYTES", raising=False)
        monkeypatch.delenv("DOCLING_RECYCLE_RSS_BYTES", raising=False)
        s = ds.DoclingSettings.from_env()
        assert s.max_rss_bytes == 0 and s.recycle_rss_bytes == 0

    def test_explicit_values_win(self, cgroup, monkeypatch):
        cgroup["_CGROUP_V2_MEMORY"].write_text(str(8 << 30))
        monkeypatch.setenv("DOCLING_MAX_RSS_BYTES", "1000")
        monkeypatch.setenv("DOCLING_RECYCLE_RSS_BYTES", "500")
        monkeypatch.setenv("DOCLING_PAGE_RANGE_SIZE", "10")
        monkeypatch.setenv("DOCLING_ISOLATION", "false")
        s = ds.DoclingSettings.from_env()
        assert (s.max_rss_bytes, s.recycle_rss_bytes, s.page_range_size,
                s.isolate) == (1000, 500, 10, False)

    def test_bad_values_fall_back_to_defaults(self, cgroup, monkeypatch):
        monkeypatch.setenv("DOCLING_PAGE_RANGE_SIZE", "lots")
        monkeypatch.setenv("PDF_MAX_PAGES", "0")
        assert ds.DoclingSettings.from_env().page_range_size == \
            ds.DEFAULT_PAGE_RANGE_SIZE
        assert ds.PdfLimits.from_env().max_pages == ds.DEFAULT_MAX_PAGES

    def test_isolation_is_on_by_default(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_ISOLATION", raising=False)
        assert ds.DoclingSettings.from_env().isolate is True

    def test_time_is_limited_per_range_not_per_document(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_SECONDS_PER_PAGE", raising=False)
        monkeypatch.delenv("DOCLING_CONVERSION_TIMEOUT_SECONDS", raising=False)
        s = ds.DoclingSettings.from_env()
        assert (s.seconds_per_page, s.conversion_timeout_seconds) == (60, 0)
        monkeypatch.setenv("DOCLING_SECONDS_PER_PAGE", "20")
        monkeypatch.setenv("DOCLING_CONVERSION_TIMEOUT_SECONDS", "7200")
        s = ds.DoclingSettings.from_env()
        assert (s.seconds_per_page, s.conversion_timeout_seconds) == (20, 7200)

    def test_docling_keeps_its_own_queue_size_unless_set(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_QUEUE_MAX_SIZE", raising=False)
        assert ds.DoclingSettings.from_env().queue_max_size == 0
        monkeypatch.setenv("DOCLING_QUEUE_MAX_SIZE", "8")
        assert ds.DoclingSettings.from_env().queue_max_size == 8

    def test_pdf_limits_are_not_enforced_by_default(self, monkeypatch):
        monkeypatch.delenv("PDF_LIMITS_ENFORCE", raising=False)
        assert ds.PdfLimits.from_env().enforce is False
        monkeypatch.setenv("PDF_LIMITS_ENFORCE", "true")
        assert ds.PdfLimits.from_env().enforce is True


class TestRangeSize:

    def settings(self, single_pass_max_pages=100, page_range_size=25):
        return ds.DoclingSettings(
            single_pass_max_pages=single_pass_max_pages,
            page_range_size=page_range_size, queue_max_size=0, isolate=True,
            conversion_timeout_seconds=60, max_rss_bytes=0, recycle_rss_bytes=0)

    def test_up_to_the_threshold_is_one_call(self):
        s = self.settings()
        assert s.range_size_for(1) == 1
        assert s.range_size_for(100) == 100

    def test_over_the_threshold_uses_ranges(self):
        assert self.settings().range_size_for(101) == 25

    def test_zero_threshold_always_uses_ranges(self):
        assert self.settings(single_pass_max_pages=0).range_size_for(3) == 25

    def test_threshold_from_the_environment(self, cgroup, monkeypatch):
        monkeypatch.setenv("DOCLING_SINGLE_PASS_MAX_PAGES", "40")
        assert ds.DoclingSettings.from_env().single_pass_max_pages == 40
        monkeypatch.delenv("DOCLING_SINGLE_PASS_MAX_PAGES")
        assert ds.DoclingSettings.from_env().single_pass_max_pages == 100


class TestChildEnvironment:

    def test_sets_arena_cap_and_threads_from_the_cpu_limit(self, cgroup):
        cgroup["_CGROUP_V2_CPU"].write_text("300000 100000")
        env = ds.child_environment({"PATH": "/bin"})
        assert env["MALLOC_ARENA_MAX"] == "2"
        assert env["DOCLING_NUM_THREADS"] == "3"
        assert env["OMP_NUM_THREADS"] == "3"
        assert env["PATH"] == "/bin"

    def test_explicit_values_win(self, cgroup):
        cgroup["_CGROUP_V2_CPU"].write_text("300000 100000")
        env = ds.child_environment({"MALLOC_ARENA_MAX": "4", "OMP_NUM_THREADS": "8"})
        assert env["MALLOC_ARENA_MAX"] == "4"
        assert env["OMP_NUM_THREADS"] == "8"
        assert "DOCLING_NUM_THREADS" not in env  # Docling reads OMP_NUM_THREADS

    def test_no_cpu_limit_leaves_threads_to_docling(self, cgroup):
        env = ds.child_environment({})
        assert "DOCLING_NUM_THREADS" not in env

    def test_does_not_change_the_workers_environment(self, cgroup):
        base = {}
        ds.child_environment(base)
        assert base == {}
