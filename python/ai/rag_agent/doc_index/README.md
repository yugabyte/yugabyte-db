# Document-level index for knowledge bases

What meko-mcp-server's document-level search reads (`KB_SEARCH_MODE=llm_rerank` or `no_llm` there),
written one document at a time as documents are uploaded. It is a step of the worker's normal upload
task, not a separate tool: with `KB_DOC_INDEX_ENABLED=true`, `rag_pipeline/rag_handler.py` calls
`indexer.DocIndexWriter.index_document` for a document right after it has stored that document's
chunks in the knowledge-base table, in the same queue task. Without the flag nothing changes.

It was measured on the EnterpriseRAG-Bench evaluation (511,958 documents, December 2026). What it
reads out of a document depends on the profile in `search_config.yaml`:

- **general** (the default): works on any upload. The chunk header is the document's title and
  whichever of `metadata_fields` it has (`title, source, author, date, tags`); missing, null and
  empty fields are left out, and a document with neither title nor metadata gets no header. Links
  between documents come from the `link_keys` the document has (`project_id, thread_id, tags`).
  Metadata is the document's own JSON fields and the metadata the upload stores with its chunks.
- **erag_eval**: exactly as benchmarked. It reads the benchmark's JSON layout, its nine source tools
  (Slack, Gmail, Google Drive, Confluence, Jira, Linear, GitHub, Fireflies, HubSpot) and their
  metadata fields, and links documents on ticket ID, Gmail subject, folder and customer. On all
  511,962 documents of the benchmark corpus it writes the same values as the code before the
  profiles were added.

`ERAG_EVAL_ENABLED=true` selects erag_eval (`=false` forces general); without it the file's
`erag_eval.enabled` decides, and that is `false`. The search's own settings are in meko-mcp-server's
`src/search_config.yaml`, which the same variable switches.

## What one upload does

1. Read the file with the worker's own reader and size limit (`read_whole_file`), and its name from
   `dist_rag.documents`.
2. `doc_features.read_document`: a JSON object that names its title field in `title_field_name` and
   its body fields in `content_field_names` (the benchmark's layout) gives its title, body and
   metadata. In the general profile, any other JSON object with a `body`, `content` or `text` field
   does too. Any other file is plain text titled by its file name.
3. `doc_features.prepare_document`: split the body into chunks of 1,500 characters (150 overlap)
   and put a header of up to 420 characters on each (general: title and metadata; erag_eval:
   source, path, title, ticket IDs and the benchmark's metadata); count the document's words for
   the BM25F keyword index (title, path and IDs weighted 3, metadata 2, body 1); pick out its facts
   (source, folder, author, date, customer, IDs found in the text) and its link features; write a
   short card of it. `doc_features.register_metadata_extractor` changes how a metadata field is read.
4. Embed the chunks with BAAI/bge-m3 on the embedding service: a 1,024-d vector per chunk and the
   document's 80 heaviest learned-sparse tokens. The document's head vector is its first chunk's
   vector, its body vector the normalised mean of the others.
5. With `KB_DOC_OPENAI_VECTORS=true`, embed the card with OpenAI `text-embedding-3-large` (3,072-d).
6. In one transaction, delete the document's earlier rows and insert the new ones (below). The
   transaction commits only while the task still holds its lease.

A failure at any step fails the task, as a failed embedding does today, and the queue retries it.

## Where it is stored

| Table | One row per | Holds |
| --- | --- | --- |
| `datapacks.kb_doc_chunks` | chunk | chunk text with its header, bge-m3 vector (HNSW index) |
| `datapacks.kb_doc_facets` | document | source system, path, folder, title, author, date, customer, ticket IDs |
| `datapacks.kb_doc_features` | document | word counts and length for BM25F, sparse tokens and weights, link features, head, body and OpenAI vectors (half precision) |

Numbers that depend on the whole knowledge base (how many documents contain a word, the average
document length, which documents share a ticket ID or folder) are not stored. The search computes
them from these rows, so they stay right after each upload and each delete.

The tables are created by Meko's data migration `000010_kb_doc_search` (agentic-cloud,
`meko/api_server/internal/db/migrations/data`), and Meko's document delete, datapack purge and
fork remove or copy a document's rows in them together with its knowledge-base chunks.

## Settings

| Variable | Default | |
| --- | --- | --- |
| `KB_DOC_INDEX_ENABLED` | off | turns the step on |
| `KB_DOC_EMBED_URL` | `http://localhost:8766/embed_documents` | the bge-m3 embedding service (agentic-cloud, `meko/kb_search_models`) |
| `KB_DOC_OPENAI_VECTORS` | off | also store the OpenAI document vector; needs `OPENAI_API_KEY` |
| `ERAG_EVAL_ENABLED` | unset | `true` indexes as in the EnterpriseRAG-Bench runs (erag_eval profile); `false` forces general |
| `KB_DOC_INDEX_CONFIG_FILE` | `doc_index/search_config.yaml` | another settings file of the same shape |

Changing the profile changes what new uploads write; documents already indexed keep their rows
until they are uploaded again.

## Cost per document

The document is chunked and embedded twice: once for the knowledge-base table, as today, with the
knowledge base's own model and chunk settings, and once here with bge-m3 and headers. The
document-level search reads only the second; the stock search reads only the first.

## Tests

`tests/test_doc_index_features.py` (what is read out of a document, erag_eval profile),
`tests/test_doc_index_profiles.py` (the two profiles: a messy upload in general, and golden values
of a benchmark email in erag_eval, its header and 7 chunks), `tests/test_doc_index_indexer.py` (the
rows written, with a fake database and a fake embedder) and the `TestDocumentLevelIndexStep` cases
in `tests/test_rag_handler.py` (when the step runs). The embedding service and a real database
are not covered.
