"""PDF to Markdown in page ranges (MEKO-1393).

The fakes cover the range arithmetic and how each Docling status is handled.
TestAgainstDocling runs the real converter and is marked slow: its first run
downloads Docling's models unless DOCLING_ARTIFACTS_PATH points at them.
"""

from types import SimpleNamespace

import pytest

from pdf_fixtures import sectioned_pdf, text_pdf
from pdf_processing.docling_settings import DoclingSettings
from pdf_processing.errors import PdfConversionError

docling = pytest.importorskip("docling")
from docling.datamodel.base_models import ConversionStatus  # noqa: E402

from pdf_processing.docling_convert import (  # noqa: E402
    build_converter,
    convert_pdf_in_ranges,
)


def even(pages, size):
    """Ranges of ``size`` pages covering ``pages`` pages."""
    return [(s, min(s + size - 1, pages)) for s in range(1, pages + 1, size)]


class FakeConverter:
    """Returns one Markdown line per page, like a document of one-line pages."""

    def __init__(self, statuses=None, blank_ranges=()):
        self.calls = []
        self.statuses = statuses or {}
        self.blank_ranges = set(blank_ranges)

    def convert(self, path, page_range):
        self.calls.append(page_range)
        start, end = page_range
        md = "" if page_range in self.blank_ranges else "\n\n".join(
            f"page {n}" for n in range(start, end + 1))
        return SimpleNamespace(
            status=self.statuses.get(page_range, ConversionStatus.SUCCESS),
            errors=[SimpleNamespace(error_message="page 2: bad glyph")],
            document=SimpleNamespace(export_to_markdown=lambda **kw: md),
        )


class TestRanges:

    def test_converts_every_page_once_in_order(self):
        conv = FakeConverter()
        md = convert_pdf_in_ranges(conv, "x.pdf", even(7, 3))
        assert conv.calls == [(1, 3), (4, 6), (7, 7)]
        assert md == "\n\n".join(f"page {n}" for n in range(1, 8))

    def test_one_range_when_the_document_fits(self):
        conv = FakeConverter()
        convert_pdf_in_ranges(conv, "x.pdf", even(5, 25))
        assert conv.calls == [(1, 5)]

    def test_exact_multiple_of_the_range_size(self):
        conv = FakeConverter()
        convert_pdf_in_ranges(conv, "x.pdf", even(6, 3))
        assert conv.calls == [(1, 3), (4, 6)]

    def test_reports_progress_after_each_range(self):
        seen = []
        convert_pdf_in_ranges(FakeConverter(), "x.pdf", even(7, 3),
                              on_progress=lambda done, total: seen.append((done, total)))
        assert seen == [(3, 7), (6, 7), (7, 7)]

    def test_announces_each_range_before_converting_it(self):
        conv, seen = FakeConverter(), []
        convert_pdf_in_ranges(
            conv, "x.pdf", even(7, 3),
            on_range_start=lambda start, end: seen.append((start, end, len(conv.calls))))
        assert seen == [(1, 3, 0), (4, 6, 1), (7, 7, 2)]

    def test_a_range_with_no_text_adds_no_blank_lines(self):
        conv = FakeConverter(blank_ranges={(4, 6)})
        md = convert_pdf_in_ranges(conv, "x.pdf", even(7, 3))
        assert md == "page 1\n\npage 2\n\npage 3\n\npage 7"

    def test_partial_success_keeps_the_pages_that_converted(self, caplog):
        conv = FakeConverter(statuses={(4, 6): ConversionStatus.PARTIAL_SUCCESS})
        md = convert_pdf_in_ranges(conv, "x.pdf", even(7, 3))
        assert "page 5" in md
        assert "only in part: page 2: bad glyph" in caplog.text

    def test_failure_stops_with_the_range_named(self):
        conv = FakeConverter(statuses={(4, 6): ConversionStatus.FAILURE})
        with pytest.raises(PdfConversionError, match="pages 4-6"):
            convert_pdf_in_ranges(conv, "x.pdf", even(7, 3))
        assert conv.calls == [(1, 3), (4, 6)]


def _old_loader_markdown(path):
    """What docling_loader produced before MEKO-1393: one DoclingLoader pass
    with Docling's default pipeline options."""
    from docling.datamodel.base_models import InputFormat
    from docling.datamodel.pipeline_options import PdfPipelineOptions
    from docling.document_converter import DocumentConverter, PdfFormatOption
    from langchain_docling.loader import DoclingLoader, ExportType

    converter = DocumentConverter(format_options={InputFormat.PDF: PdfFormatOption(
        pipeline_options=PdfPipelineOptions(enable_remote_services=False))})
    docs = DoclingLoader(file_path=path, export_type=ExportType.MARKDOWN,
                         converter=converter).load()
    return "\n\n".join(d.page_content for d in docs if d.page_content).strip()


@pytest.mark.slow
class TestAgainstDocling:

    @pytest.fixture(scope="class")
    def converter(self):
        return build_converter(DoclingSettings.from_env())

    def test_ranges_match_what_the_old_loader_produced(self, converter, tmp_path):
        path = tmp_path / "sections.pdf"
        path.write_bytes(sectioned_pdf(7))
        ranged = convert_pdf_in_ranges(converter, str(path), even(7, 3))
        assert ranged == _old_loader_markdown(str(path))
        assert ranged.count("## Section") == 7

    def test_a_section_running_past_a_range_boundary_keeps_its_heading(
            self, converter, tmp_path):
        from rag_pipeline.md_parser import parse_markdown

        # Section 2 starts on page 2 and runs on through page 3, with no
        # heading of its own on page 3; the range boundary falls between them.
        pages = [
            [(20, "Section 1 heading"), (11, "Text of section one.")],
            [(20, "Section 2 heading"), (11, "Section two starts here.")],
            [(11, "Section two continues on this page."),
             (11, "And ends on it.")],
            [(20, "Section 3 heading"), (11, "Text of section three.")],
        ]
        path = tmp_path / "running.pdf"
        path.write_bytes(text_pdf(pages))

        ranged = convert_pdf_in_ranges(converter, str(path), even(4, 2))
        assert ranged == convert_pdf_in_ranges(converter, str(path), even(4, 100))

        chunks = parse_markdown(ranged).chunks
        under_two = [c for c in chunks if c.heading_path[-1:] == ["Section 2 heading"]]
        assert any("Section two continues" in c.text for c in under_two)

    def test_a_paragraph_across_pages_is_kept_whole_under_the_threshold(
            self, converter, tmp_path):
        # The sentence starts on the last line of page 2 and ends on page 3.
        filler = [(11, f"Filler line {n} of page two.") for n in range(30)]
        pages = [
            [(20, "Section 1 heading"), (11, "Text of section one.")],
            [(20, "Section 2 heading")] + filler
            + [(11, "This sentence starts at the bottom of page two and")],
            [(11, "finishes at the top of page three without a break.")],
            [(20, "Section 3 heading"), (11, "Text of section three.")],
        ]
        path = str(tmp_path / "across.pdf")
        with open(path, "wb") as fh:
            fh.write(text_pdf(pages))

        # A boundary between pages 2 and 3 splits the paragraph in two ...
        split = convert_pdf_in_ranges(converter, path, even(4, 2))
        assert "page two and\n\nfinishes" in split

        # ... so a document under the threshold is converted in one call, and
        # comes out as the old loader made it.
        plan = DoclingSettings.from_env().plan_ranges([0] * 4)
        whole = convert_pdf_in_ranges(converter, path, plan)
        assert "page two and finishes" in whole
        assert whole == _old_loader_markdown(path)
