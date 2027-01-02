"""Tests for doc_index.indexer: one uploaded document written to the document-level index tables."""

import json
from unittest.mock import MagicMock, patch

import pytest

np = pytest.importorskip("numpy")

from doc_index import indexer  # noqa: E402


@pytest.fixture(autouse=True)
def _erag_profile(monkeypatch):
    """These tests describe the EnterpriseRAG-Bench behaviour: run them in the erag_eval profile.
    The general profile is tested in test_doc_index_profiles.py."""
    monkeypatch.setenv("ERAG_EVAL_ENABLED", "true")


TENANT = "00000000-0000-0000-0000-0000000000aa"
DOC = "00000000-0000-0000-0000-000000000001"
RAW = {
    "title_field_name": "summary",
    "content_field_names": ["description"],
    "summary": "Checkout fails for EU cards (ENG-1042)",
    "description": "A sentence about the fix. " * 150,
    "reporter": "Ana",
}


def _unit(rows):
    rows = np.asarray(rows, dtype=np.float32)
    return rows / np.linalg.norm(rows, axis=1, keepdims=True)


class FakeCursor:
    def __init__(self, name):
        self.name = name
        self.executed = []
        self.many = []

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def execute(self, query, params=None):
        self.executed.append((query, params))

    def executemany(self, query, rows):
        self.many.append((query, list(rows)))

    def fetchone(self):
        return (self.name,)


class FakePool:
    def __init__(self, name="jira/ENG/ENG-1042.json"):
        self.cursor = FakeCursor(name)
        self.conn = MagicMock()
        self.conn.cursor.return_value = self.cursor
        self.returned = 0

    def get_connection(self):
        return self.conn

    def return_connection(self, conn):
        self.returned += 1


def _fake_embed(url, texts, timeout_s=240.0):
    n = len(texts)
    vecs = _unit(np.random.default_rng(n).normal(size=(n, indexer.EMBED_DIM))).astype(np.float16)
    return {
        "chunk_vecs_f16": vecs,
        "sp_tids": np.asarray([17, 42], dtype=np.int32),
        "sp_wts_f16": np.asarray([0.5, 0.25], dtype=np.float16),
    }


def _run(pool, lease_check=None, openai_vectors=False):
    writer = indexer.DocIndexWriter(connection_pool=pool, embed_url="http://embedder/embed_documents",
                                    openai_vectors=openai_vectors)
    with patch("rag_pipeline.partition_chunk_pipeline.read_whole_file", return_value=json.dumps(RAW)), \
         patch.object(indexer, "embed_chunks", side_effect=_fake_embed), \
         patch.object(indexer, "embed_card", return_value=np.ones(indexer.OPENAI_DIM, dtype=np.float16)):
        return writer.index_document(TENANT, DOC, "s3://bucket/key", lease_check=lease_check)


class TestHeadAndBody:
    def test_one_chunk_is_both_vectors(self):
        v = _unit([[1.0, 2.0, 2.0]]).astype(np.float16)
        head, body = indexer.head_and_body(v)
        assert np.array_equal(head, v[0]) and np.array_equal(body, v[0])

    def test_body_is_the_normalised_mean_of_the_other_chunks(self):
        v = _unit([[1, 0, 0], [0, 1, 0], [0, 0, 1]]).astype(np.float16)
        head, body = indexer.head_and_body(v)
        assert np.array_equal(head, v[0])
        assert np.allclose(body.astype(np.float32), [0, 2 ** -0.5, 2 ** -0.5], atol=1e-3)


class TestIndexDocument:
    def test_replaces_the_documents_rows_in_one_transaction(self):
        pool = FakePool()
        n_chunks = _run(pool)
        cur = pool.cursor
        deletes = [q for q, _ in cur.executed if q.startswith("DELETE")]
        assert [d.split()[2] for d in deletes] == [indexer.CHUNK_TABLE, indexer.FACET_TABLE, indexer.FEATURE_TABLE]
        (chunk_sql, chunk_rows), = cur.many
        assert indexer.CHUNK_TABLE in chunk_sql
        assert len(chunk_rows) == n_chunks > 1
        assert all(r[0] == TENANT and r[4] == DOC for r in chunk_rows)
        assert chunk_rows[0][2].startswith("[jira | jira > ENG > ENG 1042]")
        pool.conn.commit.assert_called()
        pool.conn.rollback.assert_not_called()
        assert pool.returned == 1

    def test_feature_row(self):
        pool = FakePool()
        _run(pool, openai_vectors=True)
        (_, params), = [(q, p) for q, p in pool.cursor.executed if q.startswith(f"INSERT INTO {indexer.FEATURE_TABLE}")]
        (tenant, doc, doc_len, terms, tfs, sp_tids, sp_wts, links, head, body, oai) = params
        assert (tenant, doc) == (TENANT, DOC)
        assert doc_len > 0 and len(terms) == len(tfs) > 0
        assert sp_tids == [17, 42] and sp_wts == [0.5, 0.25]
        assert links == ["id:ENG-1042", "dir:jira/ENG"]
        assert len(head) == len(body) == indexer.EMBED_DIM * 2
        assert len(oai) == indexer.OPENAI_DIM * 2

    def test_no_openai_vector_unless_asked(self):
        pool = FakePool()
        _run(pool)
        (params,) = [p for q, p in pool.cursor.executed if q.startswith(f"INSERT INTO {indexer.FEATURE_TABLE}")]
        assert params[-1] is None

    def test_facet_row(self):
        pool = FakePool()
        _run(pool)
        (params,) = [p for q, p in pool.cursor.executed if q.startswith(f"INSERT INTO {indexer.FACET_TABLE}")]
        assert params[3:6] == ("jira", "jira/ENG/ENG-1042.json", "jira/ENG")
        assert params[-1] == ["ENG-1042"]

    def test_a_lost_lease_commits_nothing(self):
        pool = FakePool()
        with pytest.raises(RuntimeError, match="lease lost"):
            _run(pool, lease_check=lambda: False)
        pool.conn.rollback.assert_called()
        assert pool.returned == 1

    def test_general_profile_reads_the_upload_metadata(self, monkeypatch):
        monkeypatch.setenv("ERAG_EVAL_ENABLED", "false")
        pool = FakePool(name="doc_final_v2.pdf")
        writer = indexer.DocIndexWriter(connection_pool=pool, embed_url="x", openai_vectors=False)
        with patch("rag_pipeline.partition_chunk_pipeline.read_whole_file", return_value="Launch moves to May."), \
             patch.object(indexer, "embed_chunks", side_effect=_fake_embed):
            writer.index_document(TENANT, DOC, "s3://bucket/key",
                                  metadata={"tags": ["q3"], "customer": None, "project_id": "PRJ-7"})
        (_, chunk_rows), = pool.cursor.many
        assert chunk_rows[0][2] == "doc_final_v2\n[Meta] tags: q3\n\nLaunch moves to May."
        (params,) = [p for q, p in pool.cursor.executed if q.startswith(f"INSERT INTO {indexer.FEATURE_TABLE}")]
        assert params[7] == ["project_id:prj-7", "tags:q3"]

    def test_erag_profile_ignores_the_upload_metadata(self):
        pool = FakePool()
        writer = indexer.DocIndexWriter(connection_pool=pool, embed_url="x", openai_vectors=False)
        with patch("rag_pipeline.partition_chunk_pipeline.read_whole_file", return_value=json.dumps(RAW)), \
             patch.object(indexer, "embed_chunks", side_effect=_fake_embed):
            writer.index_document(TENANT, DOC, "s3://bucket/key", metadata={"tags": ["q3"]})
        (params,) = [p for q, p in pool.cursor.executed if q.startswith(f"INSERT INTO {indexer.FEATURE_TABLE}")]
        assert params[7] == ["id:ENG-1042", "dir:jira/ENG"]

    def test_an_embedding_failure_rolls_back(self):
        pool = FakePool()
        writer = indexer.DocIndexWriter(connection_pool=pool, embed_url="x", openai_vectors=False)
        with patch("rag_pipeline.partition_chunk_pipeline.read_whole_file", return_value="text"), \
             patch.object(indexer, "embed_chunks", side_effect=RuntimeError("embedder down")):
            with pytest.raises(RuntimeError, match="embedder down"):
                writer.index_document(TENANT, DOC, "s3://bucket/key")
        pool.conn.rollback.assert_called()
        assert not any(q.startswith("INSERT") for q, _ in pool.cursor.executed)

    def test_a_document_needs_its_tenant(self):
        with pytest.raises(ValueError):
            indexer.DocIndexWriter(connection_pool=FakePool(), embed_url="x").index_document(None, DOC, "uri")


class TestEnabled:
    @pytest.mark.parametrize("value,expected", [("true", True), ("1", True), ("", False), ("false", False)])
    def test_flag(self, monkeypatch, value, expected):
        monkeypatch.setenv("KB_DOC_INDEX_ENABLED", value)
        assert indexer.enabled() is expected
