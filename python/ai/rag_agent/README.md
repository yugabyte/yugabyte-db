# YugabyteDB RAG Agent

A lightweight, high-performance Python RAG Agent built with FastAPI for RAG (Retrieval-Augmented Generation) text preprocessing operations alongside YugabyteDB.

## Features

- **Lightweight & Fast**: Built with FastAPI for maximum performance
- **Database Integration**: Seamless integration with YugabyteDB
- **Async Operations**: Full async/await support for high concurrency
- **Text Processing**: Built-in text preprocessing operations
- **Document Storage**: Store and retrieve processed documents
- **Search Capabilities**: Vector similarity search across processed documents

## Quick Start

### 1. Ubuntu Install Dependencies

Ubuntu System Dependencies
```
sudo apt-get update && sudo apt-get install -y tesseract-ocr libtesseract-dev leptonica-dev
sudo apt-get install -y \
  libgl1-mesa-glx \
  libglib2.0-0 \
  libsm6 \
  libxext6 \
  libxrender-dev \
  libgomp1
sudo apt-get install -y libpq-dev
sudo apt-get install -y poppler-utils
```

Python Dependencies

Pre-req: Install UV 

```bash
uv venv --python=3.11
source .venv/bin/activate
uv pip install -r requirements.txt
pip install -r requirements.txt
```

### 2. Configure Database (Optional)

Set environment variables for YugabyteDB connection:

```bash
export OPENAI_API_KEY=
export YUGABYTEDB_CONNECTION_STRING="postgresql://yugabyte:@127.0.0.1:5433/yugabyte"
export AWS_ACCESS_KEY_ID=
export AWS_SECRET_ACCESS_KEY=
export AWS_REGION=us-east-2
export AWS_S3_BUCKET_NAME=
```

`EMBED_CONCURRENCY` (default 1, max 32) sets how many embedding calls KB ingestion runs at once
for Bedrock models that take one text per call, such as Titan. OpenAI and Bedrock Cohere
already send a batch per call and ignore it, and prompt embedding never reads it. Column embedding
(`WORKER_TYPE=AUTO_COLUMN_EMBEDDING`) uses it too, and writes vectors back in groups of
`COLUMN_EMBED_WRITE_BATCH_SIZE` (default 50). A row it marks `FAILED` in
`dist_rag.column_embedding_progress` stays failed until that progress row is deleted. Every worker in an AWS account shares one Bedrock
requests-per-minute quota (2,000/min for Titan Text Embeddings v1), so 2-4 is the useful range.

`ENABLE_CONTENT_AWARE_CHUNKING` (default false) chunks uploads by what they contain. A `.txt`
file that profiles as prose has its paragraphs merged to about 300 characters, and a SQL dump is
packed one whole object at a time (`rag_pipeline/content_profile.py`). With `ENABLE_FINETUNING`,
a Markdown file or PDF with no heading is split the same way as prose. Without the flag it is one
chunk, cut only at the embedding size limit, so a search hit returns most of the document.
Documents with headings chunk the same either way.

#### PDF conversion (`ENABLE_FINETUNING=true`)

Docling runs in a child process (`pdf_processing/docling_supervisor.py`). The worker kills it
when the memory in use passes a budget, and fails that one document with the
reason in `pipeline_details.last_error_message`, instead of the container being OOMKilled. The
budget has to be under the container limit: on cgroup v2 Kubernetes sets `memory.oom.group`, so
an OOM kill takes the worker as well. The child keeps the models loaded between documents, and
is replaced before a document only when the memory in use, plus what the document's largest
range of pages is expected to add, would pass the budget. Every setting below has a default;
the budget left unset is a share of the container's memory limit.

| Variable | Default | |
|---|---|---|
| `DOCLING_MAX_MEMORY_BYTES` | 90% of the memory limit | Memory in use, over which the child is killed: the cgroup's `anon` + `shmem`, or outside a container the worker's and child's. Not RSS, which also counts mapped libraries the kernel reclaims. 0 turns the check off |
| `DOCLING_SECONDS_PER_PAGE` | 120 | Time each range of pages may take, per page in it; over it the child is killed. Opening the PDF gets 600 s |
| `DOCLING_CONVERSION_TIMEOUT_SECONDS` | 0 (none) | Whole document. A 1,000-page scan takes about 3 hours on 3 CPUs |
| `DOCLING_PAGE_RANGES` | false | Convert large or scanned PDFs in ranges of pages, which bounds memory. Off, every PDF is one Docling call, and one that needs more than `DOCLING_MAX_MEMORY_BYTES` fails. The three settings below apply only when it is on |
| `DOCLING_SINGLE_PASS_MAX_PAGES` | 100 | Up to this many pages, and images within `DOCLING_RANGE_MAX_IMAGE_MB`, one Docling call. Other PDFs go in ranges, which bounds memory but splits a paragraph that crosses a range boundary |
| `DOCLING_PAGE_RANGE_SIZE` | 25 | Most pages in a range |
| `DOCLING_RANGE_MAX_IMAGE_MB` | 400 | Most a range's images may decode to; a scanned page costs its image's decoded size (a 300 dpi A4 colour scan is ~26 MB). 0 sizes ranges by page count only |
| `DOCLING_QUEUE_MAX_SIZE` | Docling's own (100) | Pages buffered between Docling's stages |
| `PDF_MAX_PAGES` | 2000 | |
| `PDF_MAX_PAGE_MEGAPIXELS` | 150 | One page rendered for OCR (A4 is ~4.5) |
| `PDF_MAX_IMAGE_MEGAPIXELS` | 300 | One embedded image, decoded |
| `PDF_LIMITS_ENFORCE` | false | false logs `PDF over limit, not enforced` and converts the file; true rejects it |
| `DOCLING_ISOLATION` | true | false converts in the worker, with no budget or timeout |

The child also gets `MALLOC_ARENA_MAX=2` unless it is already set, and `DOCLING_NUM_THREADS` and
`OMP_NUM_THREADS` set to the container's CPU limit unless either of those is already set.

### 3. Run the Server

```bash
python start_rag_agent.py
```

