"""Tests for doc_index.doc_features: what is read out of one uploaded document."""

import json

import pytest

from doc_index import doc_features as feat


@pytest.fixture(autouse=True)
def _erag_profile(monkeypatch):
    """These tests describe the EnterpriseRAG-Bench behaviour: run them in the erag_eval profile.
    The general profile is tested in test_doc_index_profiles.py."""
    monkeypatch.setenv("ERAG_EVAL_ENABLED", "true")


TENANT = "00000000-0000-0000-0000-0000000000aa"
DOC = "00000000-0000-0000-0000-000000000001"

TICKET = {
    "title_field_name": "summary",
    "content_field_names": ["description"],
    "summary": "Checkout fails for EU cards (ENG-1042)",
    "description": "First paragraph.\n\n" + "A sentence about the fix. " * 200 + "See PR #4411.",
    "reporter": "Ana",
    "created_at": "2026-01-03",
    "customer_company": "Acme",
}


def _prepare(rel_path, raw, tenant=TENANT, doc=DOC):
    title, content, raw = feat.read_document(json.dumps(raw), rel_path)
    return feat.prepare_document(tenant, doc, "ds0", rel_path, title, content, raw)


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


class TestReadDocument:
    def test_json_in_the_corpus_layout_gives_its_fields(self):
        title, content, raw = feat.read_document(json.dumps(TICKET), "jira/ENG/ENG-1042.json")
        assert title == TICKET["summary"]
        assert content == TICKET["description"]
        assert raw["reporter"] == "Ana"

    def test_plain_text_is_titled_by_its_file_name(self):
        title, content, raw = feat.read_document("Runbook body.", "ops/runbooks/pager-rotation.md")
        assert (title, content, raw) == ("pager-rotation", "Runbook body.", {})

    def test_other_json_is_read_as_plain_text(self):
        text = json.dumps({"a": 1})
        title, content, raw = feat.read_document(text, "data.json")
        assert (title, content, raw) == ("data", text, {})

    def test_broken_json_is_read_as_plain_text(self):
        title, content, raw = feat.read_document("{not json", "notes.txt")
        assert (title, content, raw) == ("notes", "{not json", {})


class TestPrepareDocument:
    def test_every_chunk_carries_the_header(self):
        doc = _prepare("jira/ENG/ENG-1042.json", TICKET)
        assert len(doc["chunks"]) > 1
        for _chunk_id, _position, text, _meta in doc["chunks"]:
            assert text.startswith("[jira | jira > ENG > ENG 1042] Checkout fails for EU cards")
            assert "IDs: ENG-1042, PR-4411" in text

    def test_chunk_ids_depend_on_the_tenant_and_document_only(self):
        first = _prepare("jira/ENG/ENG-1042.json", TICKET)
        second = _prepare("jira/ENG/ENG-1042.json", TICKET)
        assert [c[0] for c in first["chunks"]] == [c[0] for c in second["chunks"]]
        other_tenant = _prepare("jira/ENG/ENG-1042.json", TICKET, tenant="00000000-0000-0000-0000-0000000000bb")
        other_doc = _prepare("jira/ENG/ENG-1042.json", TICKET, doc="00000000-0000-0000-0000-000000000002")
        assert first["chunks"][0][0] != other_tenant["chunks"][0][0]
        assert first["chunks"][0][0] != other_doc["chunks"][0][0]

    def test_facts_for_the_facet_table(self):
        doc = _prepare("jira/ENG/ENG-1042.json", TICKET)
        assert doc["source_type"] == "jira"
        assert doc["folder_prefix"] == "jira/ENG"
        assert doc["author"] == "Ana"
        assert doc["doc_date"] == "2026-01-03"
        assert doc["customer_org"] == "Acme"
        assert doc["issue_ids"] == ["ENG-1042", "PR-4411"]

    def test_keyword_counts_and_length(self):
        doc = _prepare("jira/ENG/ENG-1042.json", TICKET)
        assert doc["tf"]["checkout"] >= 3.0  # title field, weighted three times
        assert doc["dl"] > 0

    def test_link_features(self):
        doc = _prepare("jira/ENG/ENG-1042.json", TICKET)
        assert doc["g_feats"] == ["id:ENG-1042", "id:PR-4411", "dir:jira/ENG", "org:acme"]

    def test_mail_threads_link_on_the_subject_without_reply_prefixes(self):
        raw = {
            "title_field_name": "subject",
            "content_field_names": ["body"],
            "subject": "Re: Fwd: Renewal timeline",
            "body": "text",
        }
        doc = _prepare("gmail/ana/thread-9.json", raw)
        assert "subj:renewal timeline" in doc["g_feats"]

    def test_card_has_path_title_metadata_and_body(self):
        doc = _prepare("jira/ENG/ENG-1042.json", TICKET)
        card = doc["card"]
        assert card.startswith("[jira | jira > ENG > ENG 1042]\nTitle: Checkout fails for EU cards")
        assert "reporter=Ana" in card
        assert "[...]" in card  # a long body is cut to its start, middle and end
        assert len(card) <= 1850

    def test_plain_text_upload(self):
        title, content, raw = feat.read_document("Rotate the pager weekly. See OPS-77.", "pager-rotation.md")
        doc = feat.prepare_document(TENANT, DOC, "pager-rotation", "pager-rotation.md", title, content, raw)
        assert doc["source_type"] == "pager-rotation.md"
        assert doc["issue_ids"] == ["OPS-77"]
        assert len(doc["chunks"]) == 1

    def test_document_with_an_empty_body_still_gets_one_chunk(self):
        raw = {"title_field_name": "channel", "content_field_names": ["text"],
               "channel": "eng-oncall", "text": ""}
        doc = _prepare("slack.json", raw)
        assert len(doc["chunks"]) == 1
        assert doc["folder_prefix"] == "slack.json"
