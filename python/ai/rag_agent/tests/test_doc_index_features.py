"""Tests for doc_index: what is read out of one document, and the bulk loader's table names."""

import importlib
import json

import pytest

from doc_index import doc_features as feat


def _write(tmp_path, rel_path, raw):
    path = tmp_path / rel_path
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(raw))
    return (0, "ds0", "00000000-0000-0000-0000-000000000001", rel_path)


TICKET = {
    "title_field_name": "summary",
    "content_field_names": ["description"],
    "summary": "Checkout fails for EU cards (ENG-1042)",
    "description": "First paragraph.\n\n" + "A sentence about the fix. " * 200 + "See PR #4411.",
    "reporter": "Ana",
    "created_at": "2026-01-03",
    "customer_company": "Acme",
}


class TestTextHelpers:
    def test_issue_ids_are_normalised_and_unique(self):
        ids = feat.extract_issue_ids("ENG-1042 and PR #4411, PR 4411, rfc-7, RFC12, ENG-1042")
        assert ids == ["ENG-1042", "PR-4411", "RFC-12"]

    def test_issue_ids_stop_at_sixteen(self):
        text = " ".join(f"ENG-{n}" for n in range(100, 140))
        assert len(feat.extract_issue_ids(text)) == 16

    def test_short_text_is_one_chunk(self):
        assert feat.recursive_split("short text", 1500, 150) == ["short text"]

    def test_empty_text_is_one_empty_chunk(self):
        assert feat.recursive_split("   ", 1500, 150) == [""]

    def test_chunks_fit_the_size(self):
        text = "\n\n".join("word " * 60 for _ in range(30))
        chunks = feat.recursive_split(text, 400, 40)
        assert len(chunks) > 1
        assert all(0 < len(c) <= 400 for c in chunks)

    def test_text_with_no_separator_is_cut_by_length(self):
        chunks = feat.recursive_split("x" * 1000, 300, 30)
        assert all(len(c) <= 300 for c in chunks)
        assert chunks[0] == "x" * 300

    def test_tokens_drop_stop_words_and_add_stems(self):
        tokens = feat.tokenize_bm25("The cards were failing", include_bigrams=False)
        assert tokens == ["cards", "card", "failing", "fail"]

    def test_tokens_split_camel_case(self):
        assert feat.tokenize_bm25("rateLimiter", include_bigrams=False) == ["rate", "limiter"]

    def test_bigrams_join_neighbouring_words(self):
        assert "ratelimiter" in feat.tokenize_bm25("rate limiter")

    def test_bm25_fields_are_weighted_three_two_one(self):
        length, counts = feat.doc_bm25_tf_3field("alpha", "beta", "gamma")
        assert counts == {"alpha": 3.0, "beta": 2.0, "gamma": 1.0}
        assert length == 6.0

    def test_flatten_handles_lists_and_dicts(self):
        assert feat.flatten_val(["a", "", "b"]) == "a, b"
        assert feat.flatten_val({"k": "v", "empty": ""}) == "k: v"
        assert feat.flatten_val(None) == ""

    def test_several_content_fields_are_labelled(self):
        raw = {
            "title_field_name": "subject",
            "content_field_names": ["body", "attachments"],
            "subject": "Hello",
            "body": "text",
            "attachments": ["a.pdf", "b.pdf"],
        }
        title, content = feat.doc_title_and_content(raw)
        assert title == "Hello"
        assert content == "body:\ntext\n\nattachments:\na.pdf\nb.pdf"


class TestPrepareDoc:
    def test_every_chunk_carries_the_header(self, tmp_path):
        item = _write(tmp_path, "jira/ENG/ENG-1042.json", TICKET)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert len(doc["chunks"]) > 1
        for _chunk_id, _position, text, _meta in doc["chunks"]:
            assert text.startswith("[jira | jira > ENG > ENG 1042] Checkout fails for EU cards")
            assert "IDs: ENG-1042, PR-4411" in text

    def test_chunk_ids_do_not_change_between_runs(self, tmp_path):
        item = _write(tmp_path, "jira/ENG/ENG-1042.json", TICKET)
        first = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        second = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert [c[0] for c in first["chunks"]] == [c[0] for c in second["chunks"]]
        other = feat.prepare_doc(item, tmp_path, "another-datapack", 1500, 150, True)
        assert first["chunks"][0][0] != other["chunks"][0][0]

    def test_facts_for_the_facet_table(self, tmp_path):
        item = _write(tmp_path, "jira/ENG/ENG-1042.json", TICKET)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert doc["source_type"] == "jira"
        assert doc["folder_prefix"] == "jira/ENG"
        assert doc["author"] == "Ana"
        assert doc["doc_date"] == "2026-01-03"
        assert doc["customer_org"] == "Acme"
        assert doc["issue_ids"] == ["ENG-1042", "PR-4411"]

    def test_link_features(self, tmp_path):
        item = _write(tmp_path, "jira/ENG/ENG-1042.json", TICKET)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert doc["g_feats"] == ["id:ENG-1042", "id:PR-4411", "dir:jira/ENG", "org:acme"]

    def test_mail_threads_link_on_the_subject_without_reply_prefixes(self, tmp_path):
        raw = {
            "title_field_name": "subject",
            "content_field_names": ["body"],
            "subject": "Re: Fwd: Renewal timeline",
            "body": "text",
        }
        item = _write(tmp_path, "gmail/ana/thread-9.json", raw)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert "subj:renewal timeline" in doc["g_feats"]

    def test_embed_only_pass_returns_chunks_alone(self, tmp_path):
        item = _write(tmp_path, "jira/ENG/ENG-1042.json", TICKET)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, False)
        assert set(doc) == {"idx", "dsid", "doc_uuid", "chunks"}

    def test_document_with_an_empty_body_still_gets_one_chunk(self, tmp_path):
        raw = {"title_field_name": "channel", "content_field_names": ["text"],
               "channel": "eng-oncall", "text": ""}
        item = _write(tmp_path, "slack.json", raw)
        doc = feat.prepare_doc(item, tmp_path, "dp", 1500, 150, True)
        assert len(doc["chunks"]) == 1
        assert doc["folder_prefix"] == "slack.json"


class TestBulkIngestTables:
    @pytest.fixture
    def bulk(self):
        pytest.importorskip("numpy")
        pytest.importorskip("scipy")
        return importlib.import_module("doc_index.bulk_ingest")

    def test_default_tables(self, bulk, monkeypatch):
        monkeypatch.delenv("KB_DOC_CHUNK_TABLE", raising=False)
        assert bulk._table_from_env("KB_DOC_CHUNK_TABLE", "datapacks.kb_doc_chunks") == \
            "datapacks.kb_doc_chunks"

    def test_table_from_the_environment(self, bulk, monkeypatch):
        monkeypatch.setenv("KB_DOC_CHUNK_TABLE", "datapacks.kb_chunks_eval_1024")
        assert bulk._table_from_env("KB_DOC_CHUNK_TABLE", "x.y") == "datapacks.kb_chunks_eval_1024"

    @pytest.mark.parametrize("name", ["kb_doc_chunks", "datapacks.t; DROP TABLE x", "a.b.c", "A.B"])
    def test_anything_but_schema_dot_table_is_refused(self, bulk, monkeypatch, name):
        monkeypatch.setenv("KB_DOC_CHUNK_TABLE", name)
        with pytest.raises(SystemExit):
            bulk._table_from_env("KB_DOC_CHUNK_TABLE", "datapacks.kb_doc_chunks")
