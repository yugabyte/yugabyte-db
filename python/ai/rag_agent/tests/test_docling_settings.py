"""Limits read from the environment and the container (MEKO-1393)."""

import pytest

from pdf_processing import docling_settings as ds


@pytest.fixture
def cgroup(tmp_path, monkeypatch):
    """Point the cgroup paths at files the test writes."""
    paths = {}
    for name in ("_CGROUP_V2_MEMORY", "_CGROUP_V1_MEMORY", "_CGROUP_V2_CPU",
                 "_CGROUP_V1_CPU_QUOTA", "_CGROUP_V1_CPU_PERIOD",
                 "_CGROUP_V2_MEMORY_STAT", "_CGROUP_V1_MEMORY_STAT"):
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

    def test_memory_in_use_is_anon_and_shmem_not_page_cache_or_mapped_files(
            self, cgroup):
        cgroup["_CGROUP_V2_MEMORY_STAT"].write_text(
            "anon 4000\nfile 9000\nfile_mapped 600\nshmem 25\nkernel 70\n")
        assert ds.container_memory_in_use() == 4025

    def test_memory_in_use_on_cgroup_v1(self, cgroup):
        cgroup["_CGROUP_V1_MEMORY_STAT"].write_text(
            "cache 9000\nrss 1\ntotal_cache 9000\ntotal_rss 4000\ntotal_shmem 25\n")
        assert ds.container_memory_in_use() == 4025

    def test_memory_in_use_unknown_without_a_cgroup(self, cgroup):
        assert ds.container_memory_in_use() is None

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
        monkeypatch.delenv("DOCLING_MAX_MEMORY_BYTES", raising=False)
        cgroup["_CGROUP_V2_MEMORY"].write_text(str(8 << 30))
        assert ds.DoclingSettings.from_env().max_memory_bytes == int(0.9 * (8 << 30))

    def test_no_container_limit_means_no_watchdog(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_MAX_MEMORY_BYTES", raising=False)
        assert ds.DoclingSettings.from_env().max_memory_bytes == 0

    def test_explicit_values_win(self, cgroup, monkeypatch):
        cgroup["_CGROUP_V2_MEMORY"].write_text(str(8 << 30))
        monkeypatch.setenv("DOCLING_MAX_MEMORY_BYTES", "1000")
        monkeypatch.setenv("DOCLING_PAGE_RANGE_SIZE", "10")
        monkeypatch.setenv("DOCLING_ISOLATION", "false")
        s = ds.DoclingSettings.from_env()
        assert (s.max_memory_bytes, s.page_range_size, s.isolate) == (1000, 10, False)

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
        assert (s.seconds_per_page, s.conversion_timeout_seconds) == (120, 0)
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


MB = 1_000_000


class TestPlanRanges:

    def settings(self, single_pass_max_pages=100, page_range_size=25,
                 range_max_image_mb=400):
        return ds.DoclingSettings(
            single_pass_max_pages=single_pass_max_pages,
            page_range_size=page_range_size, queue_max_size=0, isolate=True,
            conversion_timeout_seconds=0, max_memory_bytes=0, page_ranges=True,
            range_max_image_bytes=range_max_image_mb * MB)

    def test_off_every_document_is_one_call(self, cgroup, monkeypatch):
        monkeypatch.delenv("DOCLING_PAGE_RANGES", raising=False)
        s = ds.DoclingSettings.from_env()
        assert not s.page_ranges
        assert s.plan_ranges([0] * 1000) == [(1, 1000)]
        assert s.plan_ranges([26 * MB] * 50) == [(1, 50)]

    def test_a_text_document_up_to_the_threshold_is_one_call(self):
        s = self.settings()
        assert s.plan_ranges([0]) == [(1, 1)]
        assert s.plan_ranges([0] * 100) == [(1, 100)]

    def test_over_the_page_threshold_uses_ranges(self):
        assert self.settings().plan_ranges([0] * 60 + [0] * 41) == [
            (1, 25), (26, 50), (51, 75), (76, 100), (101, 101)]

    def test_zero_threshold_always_uses_ranges(self):
        assert self.settings(single_pass_max_pages=0).plan_ranges([0] * 3) == [(1, 3)]
        assert self.settings(single_pass_max_pages=0, page_range_size=2).plan_ranges(
            [0] * 3) == [(1, 2), (3, 3)]

    def test_light_scans_up_to_the_threshold_stay_one_call(self):
        # 45 greyscale 300 dpi A4 pages: 8.7 MB each.
        assert self.settings().plan_ranges([8_700_000] * 45) == [(1, 45)]

    def test_heavy_scans_split_by_what_their_images_decode_to(self):
        # 50 colour 300 dpi pages, 26 MB each: one call needed 4.9 GiB.
        plan = self.settings().plan_ranges([26 * MB] * 50)
        assert plan == [(1, 15), (16, 30), (31, 45), (46, 50)]
        # 600 dpi greyscale, 35 MB a page: 11 pages to a range.
        plan = self.settings().plan_ranges([35 * MB] * 50)
        assert plan == [(1, 11), (12, 22), (23, 33), (34, 44), (45, 50)]

    def test_ranges_cover_every_page_once_in_order(self):
        costs = [0, 400 * MB, 0, 300 * MB, 900 * MB, 0, 0, 10 * MB] * 20
        plan = self.settings(page_range_size=5).plan_ranges(costs)
        pages = [p for start, end in plan for p in range(start, end + 1)]
        assert pages == list(range(1, len(costs) + 1))
        for start, end in plan:
            assert end - start + 1 <= 5
            assert end == start or sum(costs[start - 1:end]) <= 400 * MB

    def test_a_page_over_the_budget_alone_gets_its_own_range(self):
        assert self.settings().plan_ranges([MB, 2000 * MB, MB]) == [
            (1, 1), (2, 2), (3, 3)]

    def test_zero_budget_plans_by_page_count_only(self):
        s = self.settings(range_max_image_mb=0)
        assert s.plan_ranges([10_000 * MB] * 30) == [(1, 30)]

    def test_budget_and_threshold_from_the_environment(self, cgroup, monkeypatch):
        monkeypatch.setenv("DOCLING_PAGE_RANGES", "true")
        monkeypatch.setenv("DOCLING_SINGLE_PASS_MAX_PAGES", "40")
        monkeypatch.setenv("DOCLING_RANGE_MAX_IMAGE_MB", "100")
        s = ds.DoclingSettings.from_env()
        assert s.plan_ranges([0] * 40) == [(1, 40)]
        assert s.plan_ranges([60 * MB] * 3) == [(1, 1), (2, 2), (3, 3)]
        monkeypatch.delenv("DOCLING_RANGE_MAX_IMAGE_MB")
        assert ds.DoclingSettings.from_env().range_max_image_bytes == 400 * MB


class TestExpectedGrowth:

    def test_largest_range_by_what_its_images_decode_to(self):
        sizes = [10 * MB, 300 * MB, 50 * MB, 0, 200 * MB]
        assert ds.DoclingSettings.largest_range_image_bytes(
            [(1, 2), (3, 4), (5, 5)], sizes) == 310 * MB
        assert ds.DoclingSettings.largest_range_image_bytes([(1, 1)], [0]) == 0

    def test_a_base_for_the_pages_plus_twice_the_images(self):
        assert ds.DoclingSettings.expected_growth_bytes(0) == 1000 * MB
        assert ds.DoclingSettings.expected_growth_bytes(400 * MB) == 1800 * MB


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
