"""Index one uploaded document for the document-level knowledge-base search.

Runs in the worker's normal upload path: rag_handler._ingest_document calls index_document for a
document right after that document's chunks are stored in the knowledge-base table, in the same
queue task. Nothing here reads any other document, so a document is searchable as soon as its task
finishes, and an upload of one file costs the same whatever the size of the knowledge base.

For one document it:
  1. reads the file (the worker's own reader, with the worker's size limit)
  2. splits it into chunks of 1,500 characters and puts a short header on each
     (doc_features.prepare_document; what goes in the header depends on the profile in
     search_config.yaml: general by default, erag_eval for the EnterpriseRAG-Bench runs)
  3. embeds the chunks with BAAI/bge-m3 on the embedding service: a 1,024-d vector per chunk and the
     document's 80 heaviest learned-sparse tokens
  4. optionally embeds a short "card" of the document with OpenAI text-embedding-3-large
  5. replaces the document's rows in three tables, in one transaction:
       datapacks.kb_doc_chunks    chunk text and vector, one row per chunk
       datapacks.kb_doc_facets    source system, folder, title, author, date, customer, ticket IDs
       datapacks.kb_doc_features  the document's keyword counts, sparse tokens, link features and
                                  its head, body and OpenAI vectors

Corpus-wide numbers (how many documents hold a word, the average document length, which documents
share a ticket ID) are not stored: the search computes them from these rows, so they are right
after every upload and every delete.

Settings (environment):
  KB_DOC_INDEX_ENABLED   "true" turns this step on; off by default
  KB_DOC_EMBED_URL       the embedding service's /embed_documents endpoint
  KB_DOC_OPENAI_VECTORS  "true" also stores the OpenAI document vector (needs OPENAI_API_KEY)
  ERAG_EVAL_ENABLED      "true" indexes exactly as in the EnterpriseRAG-Bench runs (search_config.yaml)
  KB_DOC_INDEX_CONFIG_FILE  another settings file in place of doc_index/search_config.yaml
"""
from __future__ import annotations

import io
import json
import logging
import os
import time
import urllib.request
from typing import Callable, List, Optional, Sequence, Tuple

import numpy as np

from doc_index import search_config
from doc_index.doc_features import prepare_document, read_document

logger = logging.getLogger(__name__)

EMBED_DIM = 1024
OPENAI_MODEL = "text-embedding-3-large"
OPENAI_DIM = 3072
SPARSE_TOP_K = 80

CHUNK_TABLE = "datapacks.kb_doc_chunks"
FACET_TABLE = "datapacks.kb_doc_facets"
FEATURE_TABLE = "datapacks.kb_doc_features"


def _env_true(name: str) -> bool:
    return os.getenv(name, "").strip().lower() in ("1", "true", "yes", "on")


def enabled() -> bool:
    return _env_true("KB_DOC_INDEX_ENABLED")


def head_and_body(chunk_vecs_f16: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """The document's two vectors: its first chunk, and the normalised mean of the other chunks.

    A document of one chunk uses that chunk for both.
    """
    vecs = chunk_vecs_f16.astype(np.float32)
    head = chunk_vecs_f16[0].astype(np.float16)
    if len(vecs) == 1:
        return head, head.copy()
    mean = vecs[1:].mean(axis=0)
    norm = float(np.linalg.norm(mean))
    body = (mean / norm if norm > 0 else vecs[0]).astype(np.float16)
    return head, body


def embed_chunks(url: str, texts: Sequence[str], timeout_s: float = 240.0) -> dict:
    """bge-m3 vectors for one document's chunks, and the document's pooled sparse tokens."""
    payload = json.dumps({
        "texts": list(texts),
        "doc_chunk_counts": [len(texts)],
        "max_length": 512,
        "sparse_top_k": SPARSE_TOP_K,
    }).encode("utf-8")
    last_err: Optional[Exception] = None
    for attempt in range(4):
        try:
            req = urllib.request.Request(url, data=payload, headers={"Content-Type": "application/json"}, method="POST")
            with urllib.request.urlopen(req, timeout=timeout_s) as resp:
                npz = np.load(io.BytesIO(resp.read()))
                out = {k: npz[k] for k in ("chunk_vecs_f16", "sp_tids", "sp_wts_f16")}
            if out["chunk_vecs_f16"].shape != (len(texts), EMBED_DIM):
                raise RuntimeError(f"embedding shape {out['chunk_vecs_f16'].shape}, expected {(len(texts), EMBED_DIM)}")
            return out
        except Exception as e:  # the task fails, and is retried by the queue, after the last attempt
            last_err = e
            logger.warning("doc index embed attempt %d failed: %s", attempt + 1, str(e)[:200])
            time.sleep(2.0 * (attempt + 1))
    raise RuntimeError(f"doc index: embedding failed: {last_err}")


def embed_card(card: str) -> np.ndarray:
    from openai import OpenAI  # langchain-openai's dependency, already installed with the worker

    resp = OpenAI(timeout=90.0, max_retries=6).embeddings.create(model=OPENAI_MODEL, input=[card])
    vec = np.asarray(resp.data[0].embedding, dtype=np.float32)
    norm = float(np.linalg.norm(vec))
    return (vec / norm if norm > 0 else vec).astype(np.float16)


def _f16_bytes(vec: Optional[np.ndarray]) -> Optional[bytes]:
    return None if vec is None else np.ascontiguousarray(vec, dtype="<f2").tobytes()


def _vector_literal(row_f16: np.ndarray) -> str:
    return "[" + ",".join(f"{x:.4f}" for x in row_f16.astype(np.float32).tolist()) + "]"


class DocIndexWriter:
    """Writes one document's rows. Holds no state between documents."""

    def __init__(self, connection_pool=None, embed_url: Optional[str] = None,
                 openai_vectors: Optional[bool] = None):
        if connection_pool is None:
            from db.connection_pool import ConnectionPool
            connection_pool = ConnectionPool()
        self.pool = connection_pool
        self.embed_url = embed_url or os.getenv("KB_DOC_EMBED_URL", "http://localhost:8766/embed_documents")
        self.openai_vectors = _env_true("KB_DOC_OPENAI_VECTORS") if openai_vectors is None else openai_vectors

    def _document_name(self, cur, document_id) -> str:
        cur.execute("SELECT document_name FROM dist_rag.documents WHERE document_id = %s", (str(document_id),))
        row = cur.fetchone()
        return (row[0] if row else "") or ""

    def index_document(
        self,
        tenant_id,
        document_id,
        document_uri: str,
        lease_check: Optional[Callable[[], bool]] = None,
        metadata: Optional[dict] = None,
    ) -> int:
        """Index one document and return how many chunks were stored.

        metadata is what the upload stores with the document's chunks in the knowledge-base table;
        the general profile reads it as the document's metadata, under the document's own fields.
        """
        from rag_pipeline.partition_chunk_pipeline import max_file_size_bytes, read_whole_file

        if tenant_id is None:
            raise ValueError("doc index: a knowledge-base document needs its tenant (datapack) id")
        t0 = time.perf_counter()
        text = read_whole_file(document_uri, max_file_size_bytes(), "WORKER_MAX_FILE_SIZE_BYTES")

        conn = self.pool.get_connection()
        try:
            with conn.cursor() as cur:
                # The name the document was uploaded under. An uploader that keeps the source path in
                # the name ("jira/ENG/ENG-1042.json") gives the search the source system and folder.
                name = self._document_name(cur, document_id) or document_uri.rsplit("/", 1)[-1]
            conn.commit()

            cfg = search_config.load()
            title, content, raw = read_document(text, name, generic_json=not cfg.erag)
            if metadata and not cfg.erag:
                raw = {**metadata, **raw}
            dsid = str(raw.get("dsid") or raw.get("id") or name.rsplit("/", 1)[-1].rsplit(".", 1)[0])
            doc = prepare_document(str(tenant_id), str(document_id), dsid, name, title, content, raw, config=cfg)

            emb = embed_chunks(self.embed_url, [c[2] for c in doc["chunks"]])
            chunk_vecs = emb["chunk_vecs_f16"]
            head, body = head_and_body(chunk_vecs)
            oai = embed_card(doc["card"]) if self.openai_vectors else None

            terms = list(doc["tf"].keys())
            tfs = [float(doc["tf"][t]) for t in terms]
            chunk_rows = [
                (str(tenant_id), c_uuid, c_text, _vector_literal(chunk_vecs[i]), str(document_id), c_idx, meta_json)
                for i, (c_uuid, c_idx, c_text, meta_json) in enumerate(doc["chunks"])
            ]
            with conn.cursor() as cur:
                for table in (CHUNK_TABLE, FACET_TABLE, FEATURE_TABLE):
                    cur.execute(
                        f"DELETE FROM {table} WHERE tenant_id = %s::uuid AND document_id = %s::uuid",
                        (str(tenant_id), str(document_id)),
                    )
                cur.executemany(
                    f"INSERT INTO {CHUNK_TABLE} "
                    "(tenant_id, id, chunk_text, embeddings, document_id, chunk_index, metadata_filters) "
                    "VALUES (%s::uuid, %s::uuid, %s, %s::vector, %s::uuid, %s, %s::jsonb)",
                    chunk_rows,
                )
                cur.execute(
                    f"INSERT INTO {FACET_TABLE} "
                    "(tenant_id, document_id, dsid, connector, rel_path, folder_prefix, title, author, doc_date, customer_org, issue_ids) "
                    "VALUES (%s::uuid, %s::uuid, %s, %s, %s, %s, %s, %s, %s, %s, %s)",
                    (str(tenant_id), str(document_id), doc["dsid"], doc["source_type"], doc["rel_path"],
                     doc["folder_prefix"], doc["title"], doc["author"], doc["doc_date"], doc["customer_org"],
                     doc["issue_ids"]),
                )
                cur.execute(
                    f"INSERT INTO {FEATURE_TABLE} "
                    "(tenant_id, document_id, doc_len, bm25_terms, bm25_tfs, sparse_tids, sparse_wts, link_feats, "
                    "head_vec, body_vec, openai_vec) "
                    "VALUES (%s::uuid, %s::uuid, %s, %s, %s, %s, %s, %s, %s, %s, %s)",
                    (str(tenant_id), str(document_id), float(doc["dl"]), terms, tfs,
                     [int(x) for x in emb["sp_tids"].tolist()],
                     [float(x) for x in emb["sp_wts_f16"].astype(np.float32).tolist()],
                     doc["g_feats"], _f16_bytes(head), _f16_bytes(body), _f16_bytes(oai)),
                )
            # Another worker that took the task over may be writing this document: only the lease
            # holder commits.
            if lease_check is not None and not lease_check():
                raise RuntimeError(f"doc index: lease lost for document {document_id}; not committing")
            conn.commit()
        except Exception:
            conn.rollback()
            raise
        finally:
            self.pool.return_connection(conn)

        logger.info(
            "doc index: document %s indexed, %d chunks, %d terms, openai=%s, %.0f ms",
            document_id, len(chunk_rows), len(terms), oai is not None, (time.perf_counter() - t0) * 1000.0,
        )
        return len(chunk_rows)
