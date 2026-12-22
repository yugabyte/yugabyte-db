# Document-level index for knowledge bases (batch build)

Builds what meko-mcp-server's document-level search reads (`KB_SEARCH_MODE=llm_rerank` or `no_llm`
there). It is a batch tool run by hand over a corpus on disk. It is not part of the work queue, and a
document uploaded through `dist_rag` is not added to this index.

It was written for the EnterpriseRAG-Bench evaluation (511,958 documents, December 2026) and has
been run on that corpus only.

## What it builds

| Output | Where | Built by |
| --- | --- | --- |
| Chunk text and BGE-M3 vectors (1,024-d) | `datapacks.kb_doc_chunks` | `bulk_ingest.py` |
| One row of facts per document (source system, folder, author, date, customer, ticket IDs) | `datapacks.kb_doc_facets` | `bulk_ingest.py` |
| Head and body vector per document | `<index dir>/dense_head_fp16.npy`, `dense_body_fp16.npy` | `bulk_ingest.py` |
| Three-field BM25F keyword index | `<index dir>/bm25_*.npy`, `bm25_vocab.json` | `bulk_ingest.py --mode finalize` |
| BGE-M3 learned-keyword index | `<index dir>/bge_sp_*.npy` | `bulk_ingest.py --mode finalize` |
| Link graph (shared ticket ID, mail subject, folder, customer) | `<index dir>/kb_graph.npz` | `bulk_ingest.py --mode finalize` |
| OpenAI document vectors (3,072-d) | `<index dir>/dense_oai3k_fp16.npy` | `openai_doc_vectors.py` |

`<index dir>` is `<KB_DOC_INDEX_DIR>/<datapack id>`, the folder the MCP server is pointed at.

## Who owns the other pieces

- The two tables and the vector index on the chunk table: Meko's data migration
  `000009_kb_doc_search` (agentic-cloud, `meko/api_server/internal/db/migrations/data`).
- The embedding service this calls (`/embed_shard_bin`, BAAI/bge-m3 dense and learned-sparse):
  agentic-cloud, `meko/kb_search_models`.
- The search that reads the result: meko-mcp-server, `src/kb_search_*.py` and `src/kb_doc_index.py`.

## Input

`--source-dir` holds `uuid_index.json` (document ID to relative path) and `sources/<relative path>`,
one JSON object per document. Each object names its title field in `title_field_name` and its body
fields in `content_field_names`. The metadata field names read into chunk headers and facts
(`doc_features.py`) are those of the benchmark corpus.

## Run

From `python/ai/rag_agent`, with `pip install -r requirements.txt -r doc_index/requirements.txt`:

```bash
export KB_INGEST_DB_DSN="host=... port=5433 dbname=... user=..."

# 1. chunk, embed and load, shard by shard (resumable)
python -m doc_index.bulk_ingest --mode local --datapack-id <uuid> \
    --source-dir <corpus dir> --out-dir <index dir>

# 2. keyword indexes and link graph, once every shard is done
python -m doc_index.bulk_ingest --mode finalize --datapack-id <uuid> \
    --source-dir <corpus dir> --out-dir <index dir>

# 3. OpenAI document vectors (needs OPENAI_API_KEY; about 24 USD for the benchmark corpus)
python -m doc_index.openai_doc_vectors --help
```

With a second GPU machine, run `--mode embed-only` there and `--mode consume-inbox` on the first,
each over its own range of shards (`--start-shard`, `--end-shard`).

| Variable | Default | |
| --- | --- | --- |
| `KB_INGEST_DB_DSN` | none | libpq connection string of the datapack database |
| `KB_DOC_EMBED_URL` | `http://127.0.0.1:8766/embed_shard_bin` | embedding service |
| `KB_DOC_CHUNK_TABLE` | `datapacks.kb_doc_chunks` | the benchmark database named it `datapacks.kb_chunks_eval_1024` |
| `KB_DOC_FACET_TABLE` | `datapacks.kb_doc_facets` | |

A bulk load is quicker with the vector index dropped first and created again afterwards; the
statement is in the migration.

## Tests

`tests/test_doc_index_features.py` and `tests/test_doc_index_finalize.py` cover what is read out of
a document and the final build on a four-document corpus. Loading into a database and the embedding
call are not covered by tests.
