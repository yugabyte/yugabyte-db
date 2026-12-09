"""A retry that chunks a document differently leaves no stale rows (MEKO-1392).

Run against a real database with pg_dist_rag installed. Skipped unless
RAG_TEST_DATABASE_URL is set. Unlike test_queue_db.py, it only touches the
sources, documents and pipelines it creates, and a vector table of its own,
which it drops afterwards.

    RAG_TEST_DATABASE_URL=postgresql://yugabyte@localhost:15433/agentdb \\
        pytest tests/test_stale_rows_db.py
"""

import os
from uuid import uuid4

import psycopg
import pytest

from db.connection_pool import ConnectionPool

DB_URL = os.environ.get("RAG_TEST_DATABASE_URL")

pytestmark = [
    pytest.mark.requires_db,
    pytest.mark.skipif(not DB_URL, reason="RAG_TEST_DATABASE_URL is not set"),
]


@pytest.fixture(scope="module", autouse=True)
def pool():
    ConnectionPool.initialize(DB_URL, min_size=1, max_size=5)
    yield
    ConnectionPool.close_all()


@pytest.fixture
def db():
    conn = psycopg.connect(DB_URL, autocommit=True)
    created = {"sources": [], "documents": []}
    conn.created = created
    yield conn
    for document in created["documents"]:
        conn.execute("DELETE FROM dist_rag.pipeline_details WHERE document_id = %s",
                     (document,))
        conn.execute("DELETE FROM dist_rag.documents WHERE document_id = %s", (document,))
    for source in created["sources"]:
        conn.execute("DELETE FROM dist_rag.sources WHERE id = %s", (source,))
    conn.close()


@pytest.fixture
def table(db):
    # The columns insert_embeddings writes. float8[] rather than vector: the
    # delete is under test, not the embeddings.
    name = f"stale_rows_{uuid4().hex[:12]}"
    db.execute(
        f"CREATE TABLE public.{name} (id UUID PRIMARY KEY, chunk_text TEXT NOT NULL, "
        "embeddings FLOAT8[] NOT NULL, document_id UUID NOT NULL, tenant_id UUID, "
        "metadata_filters JSONB NOT NULL DEFAULT '{}')")
    yield name
    db.execute(f"DROP TABLE public.{name}")


def _document(db):
    source = db.execute(
        "INSERT INTO dist_rag.sources (source_uri, status) "
        "VALUES ('s3://bucket/stale-rows/', 'COMPLETED') RETURNING id").fetchone()[0]
    db.created["sources"].append(source)
    document = db.execute(
        "INSERT INTO dist_rag.documents (source_id, document_name, document_uri, document_type) "
        "VALUES (%s, 'a.pdf', 's3://bucket/stale-rows/a.pdf', 'application/pdf') "
        "RETURNING document_id", (source,)).fetchone()[0]
    db.created["documents"].append(document)
    return str(document)  # as the work queue hands it to rag_handler


def _attempt(document, rows, tenant_id, table):
    """One pipeline attempt at the document, as rag_handler runs it."""
    from db.active_pipeline_tracking import PipelineTracking
    from db.yugabytedb_vector_store import YugabyteDBVectorStore

    pipeline = PipelineTracking().insert_pipeline_details(
        document_id=document, document_name="a.pdf")
    YugabyteDBVectorStore().insert_embeddings(
        document, table, iter(rows), pipeline_id=pipeline, schema="public",
        batch_size=2, tenant_id=tenant_id)


def _stored(db, table, document):
    return [row[0] for row in db.execute(
        f"SELECT chunk_text FROM public.{table} WHERE document_id = %s "
        "ORDER BY chunk_text", (document,))]


@pytest.mark.parametrize("tenant_id", [None, str(uuid4())])
def test_a_retry_that_splits_a_section_leaves_only_its_own_rows(db, table, tenant_id):
    document = _document(db)
    # The earlier build stored the first section whole, then failed.
    _attempt(document, [("a", [0.1]), ("b", [0.1]), ("c", [0.1])], tenant_id, table)
    # The new build splits "b", so "c" moves down a position and gets a new id.
    _attempt(document, [("a", [0.1]), ("b1", [0.1]), ("b2", [0.1]), ("c", [0.1]),
                        ("d", [0.1])], tenant_id, table)
    assert _stored(db, table, document) == ["a", "b1", "b2", "c", "d"]


def test_other_documents_and_tenants_are_untouched(db, table):
    tenant = str(uuid4())
    document, other = _document(db), _document(db)
    _attempt(other, [("other", [0.1])], tenant, table)
    _attempt(document, [("old", [0.1])], tenant, table)
    _attempt(document, [("new", [0.1])], tenant, table)
    assert _stored(db, table, document) == ["new"]
    assert _stored(db, table, other) == ["other"]


def test_a_first_attempt_finds_no_earlier_rows(db, table):
    from db.active_pipeline_tracking import PipelineTracking

    document = _document(db)
    pipeline = PipelineTracking().insert_pipeline_details(
        document_id=document, document_name="a.pdf")
    assert PipelineTracking().earlier_attempt_stored_rows(pipeline) is False
    _attempt(document, [("a", [0.1])], None, table)
    later = PipelineTracking().insert_pipeline_details(
        document_id=document, document_name="a.pdf")
    assert PipelineTracking().earlier_attempt_stored_rows(later) is True
