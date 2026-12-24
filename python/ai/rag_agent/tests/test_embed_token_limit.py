"""Embed-ready parts stay under Titan's 8,192-token limit (MEKO-1392).

The estimator is checked against the counts Titan itself reported for
tests/titan_samples.py. The embedding tests use a fake Titan that counts
tokens at a fixed number of characters per token and rejects an input over
the limit with Bedrock's own message.
"""

import re
import threading
from unittest.mock import Mock, patch

import pytest

from embeddings.embed import _MAX_RESPLITS, EmbeddingsGenerator
from rag_pipeline.md_parser import (
    MAX_EMBED_CHARS,
    MAX_EMBED_TOKENS,
    EmbedText,
    estimate_tokens,
    split_embed_text,
    stream_markdown,
    token_limit_overrun,
)
from titan_samples import HU_LEGAL, SAMPLES, TITAN_V1_TOKENS, sample

TITAN_LIMIT = 8192
# The lowest share of Titan's count the estimate may come to, which
# MAX_EMBED_TOKENS is sized for.
MIN_ESTIMATE_RATIO = 0.95
HEADER = "Document: Report\nSection: Terms > Liability"


def rejection(count):
    return ValueError(
        "Error raised by inference endpoint: An error occurred "
        "(ValidationException) when calling the InvokeModel operation: 400 "
        f"Bad Request: Too many input tokens. Max input tokens: {TITAN_LIMIT}, "
        f"request input token count: {count}")


class FakeTitan:
    """Titan's one-text-per-call contract, counting ``chars_per_token``."""

    def __init__(self, chars_per_token):
        self.chars_per_token = chars_per_token
        self.calls = []
        self.lock = threading.Lock()

    def tokens(self, text):
        return int(len(text) / self.chars_per_token) + 1

    def embed_documents(self, texts):
        assert len(texts) == 1
        text = texts[0]
        with self.lock:
            self.calls.append(text)
        if self.tokens(text) > TITAN_LIMIT:
            raise rejection(self.tokens(text))
        return [[float(len(text))]]


@pytest.fixture
def titan_generator():
    def make(embedder, concurrency=1, model="amazon.titan-embed-text-v1"):
        with patch("embeddings.embed.BedrockEmbeddings", return_value=embedder), \
                patch("embeddings.embed.PipelineTracking"), \
                patch("embeddings.embed.PDFProcessor"):
            return EmbeddingsGenerator(
                embedding_model=model,
                embedding_model_params={"dimensions": 1},
                ai_provider="AWS_BEDROCK",
                embed_concurrency=concurrency,
            )
    return make


def split_before_meko_1392(text, max_chars=MAX_EMBED_CHARS, header=""):
    """split_embed_text as it was before the token budget, verbatim."""
    if len(text) <= max_chars:
        return [text]

    body = text
    if header and text.startswith(header + "\n\n"):
        body = text[len(header) + 2:]
    else:
        header = ""

    budget = max(1, max_chars - len(header) - 2)
    parts = []
    current = ""
    for para in re.split(r"\n{2,}", body):
        if not para.strip():
            continue
        candidate = f"{current}\n\n{para}" if current else para
        if len(candidate) <= budget:
            current = candidate
            continue
        if current:
            parts.append(current)
            current = ""
        if len(para) <= budget:
            current = para
        else:
            for i in range(0, len(para), budget):
                parts.append(para[i:i + budget])
    if current:
        parts.append(current)

    return [f"{header}\n\n{p}" if header else p for p in parts] or [text]


# A document whose sections the Titan budget splits and the old character cap
# doesn't, and one paragraph over the character cap, which the two cut in
# different places.
DENSE_MARKDOWN = (
    "# Notes\n\n"
    + "\n\n".join(sample(SAMPLES["en_meeting_notes"], 900) for _ in range(20))
    + "\n\n# Figures\n\n" + SAMPLES["csv_numeric"].replace("\n", " ") * 2
    + "\n\n# Terms\n\n" + " ".join(["clause"] * 6000)
    + "\n\n" + sample(SAMPLES["zh_prose"], 3000) + "\n"
)


def hungarian_section(chars):
    """A heading-scoped chunk of Hungarian paragraphs, as the chunkers build it."""
    paragraphs = "\n\n".join(HU_LEGAL.strip() for _ in range(chars // len(HU_LEGAL) + 1))
    return f"{HEADER}\n\n{paragraphs[:chars]}"


class TestEstimate:

    @pytest.mark.parametrize("name", sorted(SAMPLES))
    def test_never_far_under_titans_own_count(self, name):
        ratio = estimate_tokens(SAMPLES[name]) / TITAN_V1_TOKENS[name]
        assert ratio >= MIN_ESTIMATE_RATIO, f"{name}: {ratio:.2f}"

    @pytest.mark.parametrize("name", sorted(SAMPLES))
    def test_not_so_high_that_ordinary_text_splits_early(self, name):
        ratio = estimate_tokens(SAMPLES[name]) / TITAN_V1_TOKENS[name]
        assert ratio <= 2.1, f"{name}: {ratio:.2f}"

    def test_the_budget_leaves_room_for_the_estimate_to_be_low(self):
        # A part at the budget, header included, at the lowest ratio allowed.
        assert MAX_EMBED_TOKENS / MIN_ESTIMATE_RATIO < TITAN_LIMIT

    def test_spaces_are_free_and_newlines_are_not(self):
        assert estimate_tokens("a b") == estimate_tokens("ab")
        assert estimate_tokens("1\n2") == 3

    @pytest.mark.parametrize("ch", ["①", "²", "½", "・", "ー", "一", "あ", "_"])
    def test_numerals_and_cjk_marks_cost_one_token(self, ch):
        assert estimate_tokens(ch * 10) == 10

    @pytest.mark.parametrize("ch", ["\u093e", "\u094d", "\u0e31", "\u0e48", "\u0301"])
    def test_a_combining_mark_costs_what_a_letter_does(self, ch):
        # Hindi vowel sign and virama, Thai vowel and tone marks, an accent.
        assert estimate_tokens(ch) == estimate_tokens("a")

    def test_a_hangul_syllable_costs_less_than_a_chinese_character(self):
        assert estimate_tokens("한국어") == pytest.approx(2.1)


class TestSplitEmbedText:

    def test_english_prose_under_the_old_cap_is_one_part_as_before(self):
        text = f"{HEADER}\n\n" + sample(SAMPLES["en_prose"], 18000)
        assert split_embed_text(text, header=HEADER) == [text]

    def test_hungarian_under_24000_characters_is_split_to_fit_titan(self):
        # Prod: Hungarian legal text at ~2.66 characters per token was sent
        # in parts of up to 24,000 characters, over 9,000 tokens.
        text = hungarian_section(20000)
        parts = split_embed_text(text, header=HEADER)
        assert len(parts) > 1
        for part in parts:
            assert estimate_tokens(part) <= MAX_EMBED_TOKENS
            assert len(part) / 2.66 < TITAN_LIMIT

    def test_every_part_repeats_the_header_and_carries_it(self):
        parts = split_embed_text(hungarian_section(20000), header=HEADER)
        assert all(p.startswith(HEADER + "\n\n") for p in parts)
        assert all(isinstance(p, EmbedText) and p.header == HEADER for p in parts)

    def test_no_text_is_lost_or_reordered(self):
        text = hungarian_section(20000)
        parts = split_embed_text(text, header=HEADER)
        bodies = [p[len(HEADER) + 2:] for p in parts]
        assert "\n\n".join(bodies) == text[len(HEADER) + 2:]

    def test_numbers_split_far_smaller_than_prose(self):
        csv = "\n\n".join(sample(SAMPLES["csv_numeric"], 20000).split("\n"))
        parts = split_embed_text(csv)
        assert len(parts) >= 3
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)

    def test_one_paragraph_over_budget_is_cut_at_whitespace(self):
        para = " ".join(f"{i:06d}" for i in range(3000))  # 21,000 chars, no blank line
        parts = split_embed_text(para)
        assert len(parts) > 1
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)
        assert "".join(parts) == para
        assert all(len(word) == 6 for p in parts for word in p.split())

    def test_a_paragraph_with_no_whitespace_is_cut_anywhere(self):
        parts = split_embed_text("7" * 15000)
        assert "".join(parts) == "7" * 15000
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)

    @pytest.mark.parametrize("ch", ["①", "・", "a", "7", "あ"])
    def test_a_hard_split_part_fits_the_same_estimate(self, ch):
        # _hard_split and the paragraph packer measure with one rule, so no
        # part comes out over budget by estimate_tokens.
        parts = split_embed_text(ch * 30000)
        assert len(parts) > 1
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)
        assert "".join(parts) == ch * 30000

    def test_the_character_cap_still_applies(self):
        # Spaces cost nothing, but no part may be longer than before.
        text = "\n\n".join(["a " * 2000] * 20)
        assert all(len(p) <= MAX_EMBED_CHARS for p in split_embed_text(text))

    @pytest.mark.parametrize("para", [
        "  " + "1" * 7001,
        "a " + "b" * 17499 + "1",
        "  " + "1" * 20000,
    ], ids=["leading-spaces", "short-prefix", "several-pieces"])
    def test_a_cut_back_at_whitespace_still_fits(self, para):
        # Cutting at the last space can free fewer tokens than the next
        # character costs; that piece is cut again rather than sent over.
        parts = split_embed_text(para)
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)
        assert "".join(parts).strip() == para.strip()

    def test_a_header_that_fills_the_character_budget_is_dropped(self):
        # Titan's re-split can shrink max_chars below a long heading path.
        header = "Section: " + "word " * 500
        text = f"{header}\n\n" + "x " * 3000
        parts = split_embed_text(text, max_tokens=float("inf"), header=header,
                                 max_chars=2500)
        assert len(parts) <= 5  # 8,509 characters, the header a paragraph of its own
        assert all(len(p) <= 2500 and p.header == "" for p in parts)
        assert "".join(parts).replace(" ", "").replace("\n", "") == \
            text.replace(" ", "").replace("\n", "")

    def test_a_header_over_half_the_token_budget_is_dropped(self):
        header = "Section: " + "1" * 4000
        text = f"{header}\n\n" + "word " * 2000
        parts = split_embed_text(text, header=header)
        assert len(parts) == 2
        assert all(estimate_tokens(p) <= MAX_EMBED_TOKENS for p in parts)

    def test_a_long_header_is_kept_without_a_token_budget(self):
        # OpenAI and Cohere get the parts they did before MEKO-1392.
        header = "Section: " + "word " * 2500
        text = f"{header}\n\n" + "\n\n".join(["x" * 9000] * 3)
        assert split_embed_text(text, max_tokens=None, header=header) == \
            split_before_meko_1392(text, header=header)

    @pytest.mark.parametrize("max_tokens", [None, float("inf")])
    def test_no_token_budget_estimates_nothing(self, max_tokens):
        text = "\n\n".join(["word " * 2000] * 10)
        with patch("rag_pipeline.md_parser.estimate_tokens",
                   side_effect=AssertionError("estimated")):
            assert len(split_embed_text(text, max_tokens=max_tokens)) > 1


class TestTokenLimitOverrun:

    def test_reads_limit_and_count(self):
        assert token_limit_overrun(rejection(9033)) == (8192, 9033)

    def test_reads_it_through_a_wrapped_error(self):
        try:
            try:
                raise rejection(10588)
            except ValueError as inner:
                raise RuntimeError("embedding failed") from inner
        except RuntimeError as outer:
            assert token_limit_overrun(outer) == (8192, 10588)

    def test_other_errors_are_not_overruns(self):
        assert token_limit_overrun(ValueError("ThrottlingException: slow down")) is None

    def test_an_error_raised_while_handling_a_rejection_is_not_one(self):
        try:
            try:
                raise rejection(9033)
            except ValueError:
                raise ValueError("ThrottlingException: slow down")
        except ValueError as unrelated:
            assert unrelated.__context__ is not None
            assert token_limit_overrun(unrelated) is None


class TestSplitOnRejection:
    """Titan rejects a part the estimate let through: the part becomes several rows."""

    def test_a_rejected_text_becomes_rows_that_each_fit(self, titan_generator):
        # 1.5 characters per token: far denser than the Hungarian text fed in
        # (2.66 measured), so the estimate lets the part through and Titan
        # rejects it.
        titan = FakeTitan(chars_per_token=1.5)
        gen = titan_generator(titan)
        text = split_embed_text(hungarian_section(20000), header=HEADER)[0]
        assert titan.tokens(text) > TITAN_LIMIT

        rows = gen._embed_rows([text])

        assert len(rows) > 1
        assert all(titan.tokens(t) <= TITAN_LIMIT for t, _ in rows)
        assert all(t.startswith(HEADER + "\n\n") for t, _ in rows)
        assert "\n\n".join(t[len(HEADER) + 2:] for t, _ in rows) == text[len(HEADER) + 2:]
        assert all(type(t) is str for t, _ in rows)  # psycopg adapts str exactly

    def test_rows_keep_batch_order_around_the_split(self, titan_generator):
        gen = titan_generator(FakeTitan(chars_per_token=1.5))
        big = split_embed_text(hungarian_section(20000), header=HEADER)[0]
        rows = gen._embed_rows(["first", big, "last"])
        assert rows[0][0] == "first" and rows[-1][0] == "last"
        assert len(rows) > 3

    def test_the_split_is_the_same_every_time(self, titan_generator):
        # Chunk ids hash position and text, so a retried document has to get
        # the same rows to skip the ones an earlier attempt stored.
        big = split_embed_text(hungarian_section(20000), header=HEADER)[0]
        first = titan_generator(FakeTitan(1.5))._embed_rows([big])
        second = titan_generator(FakeTitan(1.5))._embed_rows([big])
        assert [t for t, _ in first] == [t for t, _ in second]

    def test_concurrent_embedding_gives_the_same_rows(self, titan_generator):
        big = split_embed_text(hungarian_section(20000), header=HEADER)[0]
        texts = ["a", big, "b", big, "c"]
        sequential = titan_generator(FakeTitan(1.5))._embed_rows(texts)
        concurrent = titan_generator(FakeTitan(1.5), concurrency=4)._embed_rows(texts)
        assert concurrent == sequential

    def test_other_errors_still_fail_the_batch(self, titan_generator):
        embedder = Mock()
        embedder.embed_documents.side_effect = ValueError("ThrottlingException")
        gen = titan_generator(embedder)
        with pytest.raises(ValueError, match="Throttling"):
            gen._embed_rows(["a"])
        assert embedder.embed_documents.call_count == 1

    def test_gives_up_after_a_bounded_number_of_splits(self, titan_generator):
        embedder = Mock()
        embedder.embed_documents.side_effect = lambda texts: (_ for _ in ()).throw(
            rejection(TITAN_LIMIT * 2))
        gen = titan_generator(embedder)
        with pytest.raises(ValueError, match="Too many input tokens"):
            gen._embed_rows(["word " * 4000])
        # Each rejection splits the text and embeds the first part, which is
        # rejected too, until the depth limit raises: one call per level.
        assert embedder.embed_documents.call_count == _MAX_RESPLITS + 1

    def test_an_unrelated_error_from_a_part_is_not_taken_for_a_rejection(
            self, titan_generator):
        # The parts are embedded while the rejection is still the most recent
        # error. A throttling error from a part has to propagate as itself,
        # not be read as that rejection and split again.
        calls = []

        def embed(texts):
            calls.append(texts[0])
            if len(calls) == 1:
                raise rejection(TITAN_LIMIT * 2)
            raise ValueError("ThrottlingException: Rate exceeded")

        embedder = Mock()
        embedder.embed_documents.side_effect = embed
        gen = titan_generator(embedder)
        with pytest.raises(ValueError, match="Throttling"):
            gen._embed_rows(["word " * 4000])
        assert len(calls) == 2

    def test_a_fine_tuning_document_no_longer_fails(self, titan_generator):
        gen = titan_generator(FakeTitan(chars_per_token=1.5))
        chunks = split_embed_text(hungarian_section(60000), header=HEADER)
        rows = list(gen._generate_embeddings_for_finetuning_chunks(
            pipeline_id=1, file_location="s3://b/doc.pdf",
            chunk_iter=iter(chunks), label="PDF"))
        assert len(rows) >= len(chunks)


class TestOtherProviders:

    @patch("embeddings.embed.PipelineTracking")
    @patch("embeddings.embed.PDFProcessor")
    @patch("embeddings.embed.BedrockEmbeddings")
    def test_cohere_keeps_one_batched_call(self, mock_bedrock, mock_pdf, mock_pt):
        embedder = Mock()
        embedder.embed_documents.return_value = [[1.0], [2.0]]
        mock_bedrock.return_value = embedder
        gen = EmbeddingsGenerator(
            embedding_model="cohere.embed-english-v3",
            embedding_model_params={"dimensions": 1}, ai_provider="AWS_BEDROCK")
        assert not gen.resplits_rejected_texts
        assert gen._embed_rows(["a", "b"]) == [("a", [1.0]), ("b", [2.0])]
        embedder.embed_documents.assert_called_once_with(["a", "b"])

    @patch("embeddings.embed.PipelineTracking")
    @patch("embeddings.embed.PDFProcessor")
    @patch("embeddings.embed.OpenAIEmbeddings")
    def test_openai_keeps_one_batched_call(self, mock_openai, mock_pdf, mock_pt):
        # langchain-openai already splits an input over the model's context
        # length (check_embedding_ctx_length).
        embedder = Mock()
        embedder.embed_documents.return_value = [[1.0]]
        mock_openai.return_value = embedder
        gen = EmbeddingsGenerator(embedding_model_params={"dimensions": 1})
        assert not gen.resplits_rejected_texts
        assert gen._embed_rows([EmbedText("a", "h")]) == [("a", [1.0])]

    @pytest.mark.parametrize("model, budget", [
        ("amazon.titan-embed-text-v1", MAX_EMBED_TOKENS),
        ("amazon.titan-embed-text-v2:0", MAX_EMBED_TOKENS),
        ("cohere.embed-english-v3", None),
    ])
    def test_only_titan_gets_the_token_budget(self, titan_generator, model, budget):
        assert titan_generator(Mock(), model=model).embed_token_budget == budget

    @patch("embeddings.embed.PipelineTracking")
    @patch("embeddings.embed.PDFProcessor")
    @patch("embeddings.embed.OpenAIEmbeddings")
    def test_openai_embeds_the_parts_it_did_before_the_token_budget(
            self, mock_openai, mock_pdf, mock_pt, tmp_path):
        embedder = Mock()
        embedder.embed_documents.side_effect = lambda texts: [[0.0]] * len(texts)
        mock_openai.return_value = embedder
        gen = EmbeddingsGenerator(embedding_model_params={"dimensions": 1})
        f = tmp_path / "dense.md"
        f.write_text(DENSE_MARKDOWN, encoding="utf-8")

        embedded = [t for t, _ in gen._generate_embeddings_for_markdown_finetuning(1, str(f))]

        doc, chunks = stream_markdown(DENSE_MARKDOWN, source_file=str(f))
        before = [part for chunk in chunks
                  for part in split_before_meko_1392(chunk.to_embed_text(doc.title),
                                                     header=chunk.embed_header(doc.title))]
        assert embedded == before
        # The document is one the Titan budget does split differently.
        assert [p for c in stream_markdown(DENSE_MARKDOWN)[1]
                for p in split_embed_text(c.to_embed_text(doc.title),
                                          header=c.embed_header(doc.title))] != before

    def test_no_token_budget_cuts_where_it_used_to(self):
        para = " ".join(["clause"] * 6000)  # 41,999 characters, no blank line
        assert split_embed_text(para, max_tokens=None) == split_before_meko_1392(para)
        assert split_embed_text(para, max_tokens=float("inf")) != split_before_meko_1392(para)
