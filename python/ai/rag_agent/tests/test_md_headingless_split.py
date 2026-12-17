#!/usr/bin/env python3
"""
Tests for MEKO-1279: with ENABLE_CONTENT_AWARE_CHUNKING, a Markdown file or
PDF with no heading is cut into paragraph-sized chunks, the way plain-text
prose is, instead of being one chunk that only split_embed_text cuts.

Documents with a heading, and every document with the flag off, chunk as
before.
"""

import sys
import types

import pytest

from rag_pipeline.content_profile import PROSE_MERGE_CHARS, merge_paragraphs
from rag_pipeline.markdown_finetuning_chunker import chunk_markdown_whole_file
from rag_pipeline.md_parser import parse_markdown, stream_markdown
from rag_pipeline.pdf_finetuning_chunker import chunk_pdf_whole_file

FLAG = "ENABLE_CONTENT_AWARE_CHUNKING"


def prose(count: int = 200) -> list[str]:
    """Paragraphs of 30-300 characters, about 20 KB at the default count."""
    return [
        f"Paragraph {i}: " + " ".join(f"word{j}" for j in range(i % 40 + 5)) + "."
        for i in range(count)
    ]


def transcript(turns: int = 120) -> str:
    """Shaped like a Krisp export: frontmatter, bold speaker lines, no heading."""
    body = "\n\n".join(
        f"**Speaker {i % 3 + 1} | 00:{i // 60:02d}:{i % 60:02d}**\n"
        f"We discussed item {i} of the rollout plan and agreed on next steps."
        for i in range(turns)
    )
    return f"---\ntitle: Weekly sync\n---\n{body}\n"


def chunks(text: str, split: bool):
    return parse_markdown(text, "x.md", split_headingless=split).chunks


def as_data(parsed):
    return [(c.heading_path, c.heading_depth, c.text, c.chunk_index,
             [(cb.language, cb.code) for cb in c.code_blocks],
             [t.rows for t in c.tables], c.links) for c in parsed]


class TestHeadinglessSplit:
    def test_a_large_headingless_document_becomes_paragraph_sized_chunks(self):
        paras = prose()
        out = chunks("\n\n".join(paras) + "\n", split=True)
        assert len(out) > 50
        assert all(c.heading_path == [] for c in out)
        assert [c.chunk_index for c in out] == list(range(len(out)))
        # The pieces are the merge of the paragraphs, in order, nothing lost.
        assert [c.text for c in out] == list(merge_paragraphs(paras, PROSE_MERGE_CHARS))

    def test_flag_off_keeps_one_chunk(self):
        out = chunks("\n\n".join(prose()) + "\n", split=False)
        assert len(out) == 1

    def test_a_paragraph_over_the_splitter_size_is_cut_with_overlap(self):
        long_para = " ".join(f"token{i}" for i in range(600))  # ~6,000 chars
        out = chunks(f"Short intro.\n\n{long_para}\n", split=True)
        assert len(out) > 5
        assert all(len(c.text) <= 1000 for c in out)
        assert out[0].text == "Short intro."
        assert out[-1].text.endswith("token599")

    def test_a_small_headingless_document_stays_one_chunk(self):
        out = chunks("Note one.\n\nNote two.\n", split=True)
        assert [c.text for c in out] == ["Note one.\n\nNote two."]

    def test_tables_stay_in_place_and_code_goes_with_the_text_before_it(self):
        filler = " ".join(["filler"] * 50)  # 349 chars: a piece of its own
        md = (f"{filler}\n\n"
              "Before code.\n\n```py\nx = 1\n```\n\n"
              f"{filler}\n\n"
              "| A | B |\n|---|---|\n| 1 | 2 |\n\n"
              f"{filler}\n")
        out = chunks(md, split=True)
        texts = [c.text for c in out]
        assert texts == [filler, "Before code.", filler, "A: 1; B: 2", filler]
        assert [[cb.code for cb in c.code_blocks] for c in out] == \
            [[], ["x = 1"], [], [], []]
        assert [len(c.tables) for c in out] == [0, 0, 0, 1, 0]

    def test_code_before_any_text_goes_with_the_first_chunk(self):
        md = "```sh\nmake\n```\n\n" + "\n\n".join(prose(40)) + "\n"
        out = chunks(md, split=True)
        assert len(out) > 1
        assert [cb.code for cb in out[0].code_blocks] == ["make"]
        assert all(not c.code_blocks for c in out[1:])

    def test_a_document_of_only_code_stays_one_chunk(self):
        out = chunks("```\na\n```\n\n```\nb\n```\n", split=True)
        assert len(out) == 1 and [cb.code for cb in out[0].code_blocks] == ["a", "b"]

    def test_links_go_with_their_chunk(self):
        filler = " ".join(["filler"] * 50)
        out = chunks(f"{filler}\n\nSee [docs](https://example.com/a).\n", split=True)
        assert [c.links for c in out] == [[], ["https://example.com/a"]]

    def test_links_before_any_text_go_with_the_first_chunk(self):
        filler = " ".join(["filler"] * 50)
        out = chunks(f"[](https://example.com/a)\n\n{filler}\n\n{filler}\n", split=True)
        assert len(out) == 2
        assert [c.links for c in out] == [["https://example.com/a"], []]

    def test_stream_and_parse_agree(self):
        text = transcript()
        _, streamed = stream_markdown(text, split_headingless=True)
        assert as_data(streamed) == as_data(chunks(text, split=True))

    def test_the_split_is_deterministic(self):
        text = transcript()
        assert as_data(chunks(text, split=True)) == as_data(chunks(text, split=True))


class TestDocumentsWithHeadingsAreUnchanged:
    DOCS = [
        "# Title\n\n" + "\n\n".join(prose(50)) + "\n",
        "Intro before the heading.\n\n# H1\n\nBody.\n\n## H2\n\nMore.\n",
        "Para.\n\n| A | B |\n|---|---|\n| 1 | 2 |\n\n# H\n\n```py\nx\n```\n\nText.\n",
        "#\n\nUnder an empty heading.\n",
        "Setext\n======\n\nBody.\n",
    ]

    @pytest.mark.parametrize("doc", DOCS)
    def test_same_chunks_with_and_without_the_split(self, doc):
        assert as_data(chunks(doc, split=True)) == as_data(chunks(doc, split=False))

    def test_text_before_the_first_heading_still_joins_the_first_chunk(self):
        out = chunks("Intro.\n\n# H1\n\nBody.\n", split=True)
        assert [(c.heading_path, c.text) for c in out] == [(["H1"], "Intro.\n\nBody.")]


class TestFineTuningPaths:
    def test_markdown_transcript_chunks_keep_the_document_line(self, tmp_path, monkeypatch):
        monkeypatch.setenv(FLAG, "true")
        f = tmp_path / "sync.md"
        f.write_text(transcript(), encoding="utf-8")
        out = list(chunk_markdown_whole_file(str(f)))
        assert len(out) > 20
        assert all(part.startswith("Document: Weekly sync\n\n") for part in out)
        assert all(len(part) <= len("Document: Weekly sync\n\n") + 1000 for part in out)

    def test_markdown_without_a_title_has_no_header(self, tmp_path, monkeypatch):
        monkeypatch.setenv(FLAG, "true")
        f = tmp_path / "notes.md"
        f.write_text("\n\n".join(prose()) + "\n", encoding="utf-8")
        out = list(chunk_markdown_whole_file(str(f)))
        assert len(out) > 50
        assert out[0].startswith("Paragraph 0:")
        assert not any(part.startswith("Document:") for part in out)

    def test_markdown_with_the_flag_off_is_one_chunk(self, tmp_path, monkeypatch):
        monkeypatch.delenv(FLAG, raising=False)
        f = tmp_path / "sync.md"
        f.write_text(transcript(), encoding="utf-8")
        assert len(list(chunk_markdown_whole_file(str(f)))) == 1

    def test_headingless_pdf_is_split(self, monkeypatch):
        # Docling found no headings in a single-font PDF, so its Markdown is
        # plain paragraphs. Stand in for the converter so Docling isn't loaded.
        monkeypatch.setenv(FLAG, "true")
        fake = types.ModuleType("pdf_processing.docling_loader")
        fake.convert_pdf_to_markdown = lambda location: "\n\n".join(prose()) + "\n"
        monkeypatch.setitem(sys.modules, "pdf_processing.docling_loader", fake)
        out = list(chunk_pdf_whole_file("s3://bucket/report.pdf"))
        assert len(out) > 50
        assert all(len(part) <= 1000 for part in out)
