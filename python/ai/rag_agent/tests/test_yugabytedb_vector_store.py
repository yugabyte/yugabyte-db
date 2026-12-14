# !/usr/bin/env python3
"""
Test suite for YugabyteDBVectorStore class.

This test file focuses on testing the core functionality of YugabyteDBVectorStore
including initialization, table existence checks, embedding insertion, and connection management.
"""

import pytest
import json
from unittest.mock import Mock, patch, MagicMock, call

from db.yugabytedb_vector_store import LeaseLostError, YugabyteDBVectorStore, chunk_id

PIPELINE_ID = 1


def _sql_text(sql_obj):
    """Render a psycopg.sql.Composed (or plain str) as a comparable string.

    insert_embeddings / create_index now build their statements with
    psycopg.sql.Identifier so user-controlled (schema, table) are safely
    quoted. The downside is that test assertions that used to do
    `"INSERT INTO" in call_args[0][0]` against an f-string now see a
    Composed object instead.
    """
    if hasattr(sql_obj, 'as_string'):
        return sql_obj.as_string(None)
    return sql_obj


def _create_store(mock_pool_cls, mock_pt_cls):
    """Helper to create a YugabyteDBVectorStore with mocked dependencies."""
    mock_pool = Mock()
    mock_pool_cls.return_value = mock_pool
    mock_pt = Mock()
    # A first attempt at the document, unless a test says otherwise.
    mock_pt.earlier_attempt_stored_rows.return_value = False
    mock_pt_cls.return_value = mock_pt
    mock_conn = Mock()
    mock_cur = Mock()
    mock_cur.rowcount = 0
    mock_pool.get_connection.return_value = mock_conn
    mock_conn.cursor.return_value = mock_cur
    store = YugabyteDBVectorStore()
    return store, mock_pool, mock_pt, mock_conn, mock_cur


class TestYugabyteDBVectorStore:
    """Test cases for YugabyteDBVectorStore class."""

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_init_valid_parameters(self, mock_pool_cls, mock_pt_cls):
        """Test initialization with valid parameters."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        assert store.schema == "public"
        assert store.pool == mock_pool
        assert store.pipeline_tracking == mock_pt

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_init_custom_schema(self, mock_pool_cls, mock_pt_cls):
        """Test initialization with custom schema."""
        mock_pool = Mock()
        mock_pool_cls.return_value = mock_pool
        mock_pt = Mock()
        mock_pt_cls.return_value = mock_pt

        store = YugabyteDBVectorStore(schema="custom_schema")

        assert store.schema == "custom_schema"

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_init_default_parameters(self, mock_pool_cls, mock_pt_cls):
        """Test initialization with default parameters."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        assert store.schema == "public"

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_ensure_table_exists_true(self, mock_pool_cls, mock_pt_cls):
        """Test _ensure_table_exists returns True when table exists."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        result = store._ensure_table_exists("test_table", "public")

        assert result is True
        assert mock_cur.execute.call_args[0][1] == ("public", "test_table")

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_ensure_table_exists_false(self, mock_pool_cls, mock_pt_cls):
        """Test _ensure_table_exists returns False when table does not exist."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (False,)

        result = store._ensure_table_exists("nonexistent_table", "public")

        assert result is False

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_basic(self, mock_pool_cls, mock_pt_cls):
        """Test basic embedding insertion functionality."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        # _ensure_table_exists should return True
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [
            ("chunk 1", [0.1, 0.2, 0.3]),
            ("chunk 2", [0.4, 0.5, 0.6])
        ]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=16
        )

        mock_cur.executemany.assert_called_once()
        call_args = mock_cur.executemany.call_args
        rendered_sql = _sql_text(call_args[0][0])
        assert "INSERT INTO" in rendered_sql
        # Identifier quoting wraps the name in double quotes.
        assert '"test_table"' in rendered_sql
        # Default schema (constructor fallback) is "public".
        assert '"public"' in rendered_sql
        mock_conn.commit.assert_called()

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_batch_processing(self, mock_pool_cls, mock_pt_cls):
        """Test embedding insertion with batch processing."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [
            (f"chunk {i}", [0.1, 0.2, 0.3]) for i in range(20)
        ]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=5
        )

        # 20 items / 5 batch_size = 4 batches
        assert mock_cur.executemany.call_count == 4

    def _persisted_counts(self, store, items, batch_size, rowcounts):
        """Run insert_embeddings with a given rowcount per batch, and return the
        value passed to update_embeddings_persisted after each one."""
        store.pipeline_tracking.update_embeddings_persisted.reset_mock()
        cur = store._get_connection().cursor.return_value
        cur.fetchone.return_value = (True,)
        remaining = iter(rowcounts)
        cur.executemany.side_effect = lambda *a, **k: setattr(
            cur, "rowcount", next(remaining)
        )
        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=[(f"chunk {i}", [0.1]) for i in range(items)],
            pipeline_id=PIPELINE_ID,
            batch_size=batch_size
        )
        return [c.kwargs["embeddings_count"]
                for c in store.pipeline_tracking.update_embeddings_persisted.call_args_list]

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_embeddings_persisted_is_the_running_total(self, mock_pool_cls, mock_pt_cls):
        """update_embeddings_persisted stores the value as-is, so each call must
        carry the total so far. Per-batch counts left only the last batch."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        # 15 items at 5 divides evenly, so only the in-loop call site runs.
        assert self._persisted_counts(store, 15, 5, [5, 5, 5]) == [5, 10, 15]
        # 12 items at 5 leaves a remainder, which is the second call site.
        assert self._persisted_counts(store, 12, 5, [5, 5, 2]) == [5, 10, 12]

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_the_total_counts_only_the_rows_this_attempt_inserted(
            self, mock_pool_cls, mock_pt_cls):
        """A chunk an earlier attempt committed conflicts under ON CONFLICT DO
        NOTHING, so executemany reports 0 rows for it and this attempt does not
        count it. pipeline_stats sums the column over a document's attempts, so
        counting rows already present would double-count there."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        # A retry that re-submits 15 chunks of which only the last 5 are new.
        assert self._persisted_counts(store, 15, 5, [0, 0, 5]) == [0, 0, 5]

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_remaining_batch(self, mock_pool_cls, mock_pt_cls):
        """Test insertion of remaining items after batching."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [
            ("chunk 1", [0.1, 0.2, 0.3]),
            ("chunk 2", [0.4, 0.5, 0.6])
        ]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=5
        )

        # 2 items < 5 batch_size, so only the remainder batch fires
        assert mock_cur.executemany.call_count == 1

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_close_connections(self, mock_pool_cls, mock_pt_cls):
        """Test proper connection cleanup."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        store.close()
        # close() now just logs; connections managed by pool singleton

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_destructor(self, mock_pool_cls, mock_pt_cls):
        """Test destructor calls close method."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        store.__del__()
        # Should not raise

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_destructor_with_exception(self, mock_pool_cls, mock_pt_cls):
        """Test destructor handles exceptions gracefully."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        with patch.object(store, 'close', side_effect=Exception("Test exception")):
            store.__del__()  # Should not raise

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_empty_iterator(self, mock_pool_cls, mock_pt_cls):
        """Test insert_embeddings with empty iterator."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=[],
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=16
        )

        mock_cur.executemany.assert_not_called()

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_none_metadata(self, mock_pool_cls, mock_pt_cls):
        """Test insert_embeddings with None metadata."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [("chunk 1", [0.1, 0.2, 0.3])]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata=None,
            batch_size=16
        )

        call_args = mock_cur.executemany.call_args
        data = call_args[0][1]
        # metadata is serialized as JSON '{}' when None
        assert data == [(
            chunk_id(1, 1, "chunk 1"), "chunk 1", [0.1, 0.2, 0.3], 1,
            None, '{}',
        )]

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_large_batch(self, mock_pool_cls, mock_pt_cls):
        """Test embedding insertion with large batch size."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [
            (f"chunk {i}", [0.1, 0.2, 0.3]) for i in range(5)
        ]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=100
        )

        assert mock_cur.executemany.call_count == 1

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_single_item_batch(self, mock_pool_cls, mock_pt_cls):
        """Test embedding insertion with batch size of 1."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [
            ("chunk 1", [0.1, 0.2, 0.3]),
            ("chunk 2", [0.4, 0.5, 0.6])
        ]

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata={"source": "test"},
            batch_size=1
        )

        assert mock_cur.executemany.call_count == 2

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_complex_metadata(self, mock_pool_cls, mock_pt_cls):
        """Test embedding insertion with complex metadata."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (True,)

        embedding_iterator = [("chunk 1", [0.1, 0.2, 0.3])]

        complex_metadata = {
            "source": "test_document.pdf",
            "page": 1,
            "section": "introduction",
            "author": "test_author",
            "timestamp": "2024-01-01T00:00:00Z",
            "tags": ["important", "review"],
            "nested": {"key": "value", "number": 42}
        }

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=embedding_iterator,
            pipeline_id=PIPELINE_ID,
            metadata=complex_metadata,
            batch_size=16
        )

        call_args = mock_cur.executemany.call_args
        data = call_args[0][1]
        assert data[0][0] == chunk_id(1, 1, "chunk 1")
        assert data[0][1] == "chunk 1"
        assert data[0][2] == [0.1, 0.2, 0.3]
        assert data[0][3] == 1
        assert data[0][4] is None
        assert json.loads(data[0][5]) == complex_metadata

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_table_not_exists(self, mock_pool_cls, mock_pt_cls):
        """Test insert_embeddings raises when table doesn't exist."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        mock_cur.fetchone.return_value = (False,)

        embedding_iterator = [("chunk 1", [0.1, 0.2, 0.3])]

        with pytest.raises(ValueError, match="doesn't exist"):
            store.insert_embeddings(
                document_id=1,
                table_name="nonexistent_table",
                embedding_iterator=embedding_iterator,
                pipeline_id=PIPELINE_ID,
                metadata={"source": "test"},
                batch_size=16
            )

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_create_index(self, mock_pool_cls, mock_pt_cls):
        """Test create_index executes correct SQL."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        result = store.create_index(table_name="test_table")

        assert result is True
        mock_cur.execute.assert_called_once()
        call_sql = _sql_text(mock_cur.execute.call_args[0][0])
        assert "CREATE INDEX IF NOT EXISTS" in call_sql
        # Identifier quoting wraps both the index name and the table.
        assert '"idx_test_table_embeddings"' in call_sql
        assert '"public"."test_table"' in call_sql
        mock_conn.commit.assert_called()

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_create_index_custom_schema(self, mock_pool_cls, mock_pt_cls):
        """create_index honors a per-call schema override."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )

        store.create_index(table_name="test_table", table_schema="tenant_a")

        call_sql = _sql_text(mock_cur.execute.call_args[0][0])
        assert '"tenant_a"."test_table"' in call_sql

    @patch('db.yugabytedb_vector_store.PipelineTracking')
    @patch('db.yugabytedb_vector_store.ConnectionPool')
    def test_insert_embeddings_custom_schema(self, mock_pool_cls, mock_pt_cls):
        """insert_embeddings honors a per-call schema override."""
        store, mock_pool, mock_pt, mock_conn, mock_cur = _create_store(
            mock_pool_cls, mock_pt_cls
        )
        # _ensure_table_exists must see the per-call schema, not the constructor default.
        mock_cur.fetchone.return_value = (True,)

        store.insert_embeddings(
            document_id=1,
            table_name="test_table",
            embedding_iterator=[("chunk 1", [0.1, 0.2, 0.3])],
            pipeline_id=PIPELINE_ID,
            schema="tenant_a",
            metadata={"source": "test"},
            batch_size=16
        )

        # Existence query should have been parameterized with the override schema.
        assert mock_cur.execute.call_args[0][1] == ("tenant_a", "test_table")
        rendered_sql = _sql_text(mock_cur.executemany.call_args[0][0])
        assert '"tenant_a"."test_table"' in rendered_sql


@patch('db.yugabytedb_vector_store.PipelineTracking')
@patch('db.yugabytedb_vector_store.ConnectionPool')
class TestDeleteStaleRows:
    """Rows an earlier attempt stored that this attempt did not write (MEKO-1392)."""

    ROWS = [(f"chunk {i}", [0.1]) for i in range(5)]

    def _insert(self, mock_pool_cls, mock_pt_cls, earlier=True, tenant_id=None,
                lease_check=None, rows=None):
        store, _, mock_pt, mock_conn, mock_cur = _create_store(mock_pool_cls, mock_pt_cls)
        mock_pt.earlier_attempt_stored_rows.return_value = earlier
        store._ensure_table_exists = Mock(return_value=True)
        mock_cur.rowcount = 2
        store.insert_embeddings(
            document_id="doc-1", table_name="kb",
            embedding_iterator=iter(self.ROWS if rows is None else rows),
            pipeline_id=PIPELINE_ID, batch_size=2, tenant_id=tenant_id,
            lease_check=lease_check)
        return store, mock_pt, mock_conn, mock_cur

    @staticmethod
    def _deletes(mock_cur):
        return [c for c in mock_cur.execute.call_args_list
                if "DELETE" in _sql_text(c[0][0])]

    def test_a_first_attempt_deletes_nothing(self, mock_pool_cls, mock_pt_cls):
        _, mock_pt, _, mock_cur = self._insert(mock_pool_cls, mock_pt_cls, earlier=False)
        mock_pt.earlier_attempt_stored_rows.assert_called_once_with(PIPELINE_ID)
        assert self._deletes(mock_cur) == []

    def test_a_retry_deletes_every_row_it_did_not_write(self, mock_pool_cls, mock_pt_cls):
        _, _, mock_conn, mock_cur = self._insert(mock_pool_cls, mock_pt_cls)
        [delete] = self._deletes(mock_cur)
        sql_text = _sql_text(delete[0][0])
        assert '"public"."kb"' in sql_text
        assert "document_id = %s" in sql_text and "id <> ALL(%s::uuid[])" in sql_text
        written = [chunk_id("doc-1", i, text) for i, (text, _) in enumerate(self.ROWS, 1)]
        assert delete[0][1] == ["doc-1", written]
        # After the last batch, and committed.
        assert mock_cur.execute.call_args_list[-1] == delete
        assert mock_conn.commit.call_count == 4  # three batches, then the delete

    def test_the_delete_stays_in_the_tenant(self, mock_pool_cls, mock_pt_cls):
        _, _, _, mock_cur = self._insert(mock_pool_cls, mock_pt_cls, tenant_id="t-1")
        [delete] = self._deletes(mock_cur)
        assert "tenant_id = %s AND document_id = %s" in _sql_text(delete[0][0])
        assert delete[0][1][:2] == ["t-1", "doc-1"]
        _, _, _, mock_cur = self._insert(mock_pool_cls, mock_pt_cls, tenant_id=None)
        [delete] = self._deletes(mock_cur)
        assert "tenant_id IS NULL AND document_id = %s" in _sql_text(delete[0][0])

    def test_no_delete_once_the_lease_is_lost(self, mock_pool_cls, mock_pt_cls):
        # Held for the three batches, lost before the delete: another worker
        # may be writing rows this attempt did not.
        checks = iter([True, True, True, False])
        with pytest.raises(LeaseLostError):
            self._insert(mock_pool_cls, mock_pt_cls, lease_check=lambda: next(checks))

    def test_a_failed_delete_does_not_fail_the_document(self, mock_pool_cls, mock_pt_cls,
                                                        caplog):
        store, _, mock_pt, mock_conn, mock_cur = _create_store(mock_pool_cls, mock_pt_cls)
        mock_pt.earlier_attempt_stored_rows.return_value = True
        store._ensure_table_exists = Mock(return_value=True)

        def execute(statement, params=None):
            if "DELETE" in _sql_text(statement):
                raise RuntimeError("timeout")
        mock_cur.execute.side_effect = execute
        store.insert_embeddings(
            document_id="doc-1", table_name="kb", embedding_iterator=iter(self.ROWS),
            pipeline_id=PIPELINE_ID, batch_size=2)
        mock_conn.rollback.assert_called_once()
        assert "Could not delete stale rows of document doc-1" in caplog.text

    def test_a_failed_lookup_does_not_fail_the_document(self, mock_pool_cls, mock_pt_cls,
                                                        caplog):
        # Every batch is committed by then; failing would re-embed the document.
        store, _, mock_pt, mock_conn, mock_cur = _create_store(mock_pool_cls, mock_pt_cls)
        mock_pt.earlier_attempt_stored_rows.side_effect = RuntimeError("pool exhausted")
        store._ensure_table_exists = Mock(return_value=True)
        store.insert_embeddings(
            document_id="doc-1", table_name="kb", embedding_iterator=iter(self.ROWS),
            pipeline_id=PIPELINE_ID, batch_size=2)
        assert self._deletes(mock_cur) == []
        mock_conn.rollback.assert_not_called()
        assert "Could not tell whether an earlier attempt stored rows of document doc-1" \
            in caplog.text

    def test_a_failed_rollback_does_not_fail_the_document(self, mock_pool_cls, mock_pt_cls,
                                                          caplog):
        store, _, mock_pt, mock_conn, mock_cur = _create_store(mock_pool_cls, mock_pt_cls)
        mock_pt.earlier_attempt_stored_rows.return_value = True
        store._ensure_table_exists = Mock(return_value=True)

        def execute(statement, params=None):
            if "DELETE" in _sql_text(statement):
                raise RuntimeError("connection dropped")
        mock_cur.execute.side_effect = execute
        mock_conn.rollback.side_effect = RuntimeError("connection already closed")
        store.insert_embeddings(
            document_id="doc-1", table_name="kb", embedding_iterator=iter(self.ROWS),
            pipeline_id=PIPELINE_ID, batch_size=2)
        assert "Could not delete stale rows of document doc-1" in caplog.text

    def test_a_document_with_no_rows_is_not_looked_up(self, mock_pool_cls, mock_pt_cls):
        _, mock_pt, _, mock_cur = self._insert(mock_pool_cls, mock_pt_cls, rows=[])
        mock_pt.earlier_attempt_stored_rows.assert_not_called()
        assert self._deletes(mock_cur) == []


if __name__ == "__main__":
    pytest.main([__file__])
