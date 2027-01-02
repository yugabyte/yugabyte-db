"""The two profiles of the document-level index: general (default) and erag_eval.

The erag_eval cases are golden values: what the worker wrote for this EnterpriseRAG-Bench email
before the profiles were added. The email is a document of the public EnterpriseRAG-Bench corpus
(onyx-dot-app/EnterpriseRAG-Bench, generated_data/sources/gmail/connor_obrien/...).
"""

import hashlib
import json
from pathlib import Path

import pytest

from doc_index import doc_features as feat
from doc_index import search_config

TENANT = "00000000-0000-0000-0000-0000000000aa"
DOC = "00000000-0000-0000-0000-000000000001"
ERAG_EMAIL = Path(__file__).parent / "test_data" / "doc_index" / "erag_gmail_marketplace_rto.json"
ERAG_REL_PATH = "gmail/connor_obrien/20270504-marketplace-technical-evidence-support-rto-query.json"

# What the worker wrote for the email before the profiles were added.
GOLDEN_HEADER = (
    "[gmail | gmail > connor obrien > 20270504 marketplace technical evidence support rto query] "
    "Marketplace technical evidence & support RTO for AWS/Azure/GCP listing | IDs: SLA-8421\n"
    "[Meta] source=gmail | related_account=Acme Data Inc. | mailbox_owner=connor_obrien | "
    "first_email_at=2027-05-04T09:12:00-07:00"
)
GOLDEN_CHUNK_SHA = [
    "c42873a7a542c8be", "7d939915d1d3b67f", "e94367b488687d46", "6bc30f74fa34f164",
    "24ebeb79f26835f9", "69cc5e0b91fb26af", "2aa038861abadeba",
]
GOLDEN_LINKS = [
    "id:SLA-8421",
    "subj:marketplace technical evidence & support rto for aws/azure/gcp listing",
    "dir:gmail/connor_obrien",
    "org:acme data inc.",
]
GOLDEN_WHOLE_SHA = "07f499cd08c31f7165d6d02a805b1ac6aa2821ad474614442ca7e30a278a98b1"


def _sha(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _prepare_email():
    text = ERAG_EMAIL.read_text(encoding="utf-8")
    cfg = search_config.load()
    title, content, raw = feat.read_document(text, ERAG_REL_PATH, generic_json=not cfg.erag)
    return feat.prepare_document(TENANT, DOC, raw["dataset_doc_uuid"], ERAG_REL_PATH, title, content, raw, config=cfg)


class TestProfileChoice:
    def test_general_is_the_default(self, monkeypatch):
        monkeypatch.delenv("ERAG_EVAL_ENABLED", raising=False)
        cfg = search_config.load()
        assert cfg.profile == "general"
        assert cfg.chunk_header_template == "generic"
        assert cfg.metadata_fields == ("title", "source", "author", "date", "tags")
        assert cfg.link_graph_enabled and cfg.link_keys == ("project_id", "thread_id", "tags")

    def test_erag_eval_enabled_by_the_environment(self, monkeypatch):
        monkeypatch.setenv("ERAG_EVAL_ENABLED", "true")
        cfg = search_config.load()
        assert cfg.profile == "erag_eval" and cfg.erag
        assert cfg.chunk_header_template == "erag_9tools"
        assert cfg.link_keys == ("ticket_id", "subject", "folder", "customer")
        assert cfg.metadata_fields == feat._COMPACT_META_KEYS

    def test_the_file_can_turn_it_on_and_the_environment_off(self, monkeypatch, tmp_path):
        doc = json.loads(json.dumps(__import__("yaml").safe_load(search_config.DEFAULT_FILE.read_text())))
        doc["erag_eval"]["enabled"] = True
        f = tmp_path / "cfg.yaml"
        f.write_text(json.dumps(doc))  # JSON is valid YAML
        monkeypatch.setenv("KB_DOC_INDEX_CONFIG_FILE", str(f))
        monkeypatch.delenv("ERAG_EVAL_ENABLED", raising=False)
        assert search_config.load().profile == "erag_eval"
        monkeypatch.setenv("ERAG_EVAL_ENABLED", "false")
        assert search_config.load().profile == "general"

    def test_an_unknown_header_template_is_refused(self, monkeypatch, tmp_path):
        f = tmp_path / "cfg.yaml"
        f.write_text("profiles:\n  general:\n    ingestion:\n      chunk_header_template: fancy\n")
        monkeypatch.setenv("KB_DOC_INDEX_CONFIG_FILE", str(f))
        monkeypatch.delenv("ERAG_EVAL_ENABLED", raising=False)
        with pytest.raises(ValueError, match="chunk_header_template"):
            search_config.load()


class TestGeneralProfile:
    """ERAG_EVAL_ENABLED=false: a messy upload with no customer, no ticket ID and custom tags."""

    @pytest.fixture(autouse=True)
    def _general(self, monkeypatch):
        monkeypatch.setenv("ERAG_EVAL_ENABLED", "false")

    def _messy(self, metadata):
        body = "Quarterly planning notes.\n\n" + "We agreed to move the launch to May. " * 120
        title, content, raw = feat.read_document(body, "doc_final_v2.pdf")
        raw = {**metadata, **raw}
        return feat.prepare_document(TENANT, DOC, "doc_final_v2", "doc_final_v2.pdf", title, content, raw)

    def test_messy_upload_indexes_without_noise(self):
        doc = self._messy({
            "tags": ["Q3-Planning", " draft ", None, ""],
            "customer": None,
            "ticket_id": None,
            "author": "",
            "owner": "dana",
            "project_id": "PRJ-7",
            "thread_id": "",
            "team": None,
        })
        header = doc["chunks"][0][2].split("\n\n", 1)[0]
        assert header == "doc_final_v2\n[Meta] author: dana | tags: Q3-Planning, draft"
        assert len(header) <= 420
        for noise in ("None", "null", "customer", "ticket", ": |", "source:", "[gmail", "IDs:"):
            assert noise not in header
        assert all(c[2].startswith(header + "\n\n") for c in doc["chunks"])
        assert len(doc["chunks"]) > 1
        assert doc["g_feats"] == ["project_id:prj-7", "tags:q3-planning", "tags:draft"]
        assert doc["customer_org"] == "" and doc["issue_ids"] == []
        assert doc["source_type"] == "" and doc["folder_prefix"] == ""
        assert doc["title"] == "doc_final_v2" and doc["author"] == "dana"
        assert doc["card"].startswith("[doc final v2]\nTitle: doc_final_v2\nMeta: author=dana | tags=Q3-Planning, draft\n\n")
        assert "tags" in doc["tf"] or "q3" in doc["tf"]

    def test_no_metadata_at_all(self):
        doc = self._messy({})
        assert doc["chunks"][0][2].split("\n\n", 1)[0] == "doc_final_v2"
        assert doc["g_feats"] == []

    def test_no_title_and_no_metadata_gives_bare_chunks(self):
        doc = feat.prepare_document(TENANT, DOC, "x", "x", "", "Just a body.", {})
        assert doc["chunks"][0][2] == "Just a body."

    def test_link_graph_can_be_turned_off(self, monkeypatch, tmp_path):
        f = tmp_path / "cfg.yaml"
        f.write_text(
            "profiles:\n  general:\n    ingestion:\n      chunk_header_template: generic\n"
            "      metadata_fields: [title, tags]\n      link_graph: {enabled: false, link_keys: [tags]}\n"
        )
        monkeypatch.setenv("KB_DOC_INDEX_CONFIG_FILE", str(f))
        doc = self._messy({"tags": ["a"]})
        assert doc["g_feats"] == []
        assert doc["chunks"][0][2].split("\n\n", 1)[0] == "doc_final_v2\n[Meta] tags: a"

    def test_source_and_date_from_common_keys_and_folder_from_the_path(self):
        raw = {"created_at": "2026-02-01", "source": "confluence", "labels": ["ops"]}
        doc = feat.prepare_document(TENANT, DOC, "x", "wiki/runbooks/pager.md", "Pager runbook", "Rotate weekly.", raw)
        assert doc["chunks"][0][2].startswith(
            "Pager runbook\n[Meta] source: confluence | date: 2026-02-01 | tags: ops\n\nRotate weekly."
        )
        assert doc["source_type"] == "confluence" and doc["doc_date"] == "2026-02-01"
        assert doc["folder_prefix"] == "wiki/runbooks"

    def test_a_long_header_is_cut_at_420_characters(self):
        raw = {"tags": [f"tag-{i}-" + "x" * 30 for i in range(40)], "owner": "y" * 300}
        doc = feat.prepare_document(TENANT, DOC, "x", "a.txt", "T" * 300, "Body.", raw)
        assert len(doc["chunks"][0][2].split("\n\n", 1)[0]) <= 420

    def test_a_custom_extractor_can_be_registered(self, monkeypatch):
        monkeypatch.setitem(feat.METADATA_EXTRACTORS, "tags", lambda ctx: "from-extractor")
        doc = self._messy({"tags": ["ignored"]})
        assert "tags: from-extractor" in doc["chunks"][0][2]

    def test_generic_json_upload(self):
        text = json.dumps({"title": "Release notes", "body": "Version 2 ships.", "tags": ["release"], "owner": "kim"})
        title, content, raw = feat.read_document(text, "notes.json")
        assert (title, content) == ("Release notes", "Version 2 ships.")
        doc = feat.prepare_document(TENANT, DOC, "x", "notes.json", title, content, raw)
        assert doc["chunks"][0][2] == "Release notes\n[Meta] author: kim | tags: release\n\nVersion 2 ships."

    def test_the_benchmark_email_in_the_general_profile(self):
        doc = _prepare_email()
        header = doc["chunks"][0][2].split("\n\n", 1)[0]
        assert header == (
            "Marketplace technical evidence & support RTO for AWS/Azure/GCP listing\n"
            "[Meta] source: gmail"
        )
        # The general link keys: this email has a thread_id, and no project_id or tags.
        assert doc["g_feats"] == ["thread_id:gmail-connor-20270504-8421"]
        assert doc["source_type"] == "gmail"


class TestEragEvalProfile:
    """ERAG_EVAL_ENABLED=true: exactly what the worker wrote before the profiles were added."""

    @pytest.fixture(autouse=True)
    def _erag(self, monkeypatch):
        monkeypatch.setenv("ERAG_EVAL_ENABLED", "true")

    def test_header_and_seven_chunks(self):
        doc = _prepare_email()
        assert len(doc["chunks"]) == 7
        assert all(c[2].startswith(GOLDEN_HEADER + "\n\n") for c in doc["chunks"])
        assert [_sha(c[2])[:16] for c in doc["chunks"]] == GOLDEN_CHUNK_SHA

    def test_link_keys_and_facts(self):
        doc = _prepare_email()
        assert doc["g_feats"] == GOLDEN_LINKS
        assert (doc["source_type"], doc["folder_prefix"], doc["author"], doc["doc_date"], doc["customer_org"]) == (
            "gmail", "gmail/connor_obrien", "connor_obrien", "2027-05-04T09:12:00-07:00", "Acme Data Inc.",
        )
        assert doc["issue_ids"] == ["SLA-8421"]
        assert (doc["dl"], len(doc["tf"])) == (1431.0, 434)

    def test_everything_written_is_unchanged(self):
        doc = _prepare_email()
        assert _sha(json.dumps(doc, sort_keys=True)) == GOLDEN_WHOLE_SHA
