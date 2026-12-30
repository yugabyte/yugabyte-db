import logging
import os
from typing import Any, Dict, Generator, Optional

from rag_pipeline.md_parser import (
    MAX_EMBED_TOKENS,
    split_embed_text,
    stream_markdown,
)
from rag_pipeline.partition_chunk_pipeline import (
    is_content_aware_chunking_enabled,
    max_file_size_bytes,
    read_whole_file,
)
from observability import meko_observe


MARKDOWN_MIME_TYPES = frozenset({"text/markdown", "text/x-markdown"})
_ENV_FLAG = "ENABLE_FINETUNING"


def is_markdown_finetuning_enabled(file_type: Optional[str]) -> bool:
    if file_type not in MARKDOWN_MIME_TYPES:
        return False
    return os.getenv(_ENV_FLAG, "false").strip().lower() == "true"


@meko_observe(name="Markdown Whole-File Chunking", as_type="span")
def chunk_markdown_whole_file(
    file_location: str,
    chunk_args: Optional[Dict[str, Any]] = None,
    max_tokens: Optional[float] = MAX_EMBED_TOKENS,
) -> Generator[str, None, None]:

    full_text = read_whole_file(
        file_location,
        max_size_bytes=max_file_size_bytes(),
        knob="MAX_FILE_SIZE_BYTES",
    )
    text_length = len(full_text)

    split_headingless = is_content_aware_chunking_enabled()
    doc, chunks = stream_markdown(full_text, source_file=file_location,
                                  split_headingless=split_headingless)
    # stream_markdown holds the body it needs; dropping this reference frees
    # the other copy of the file while the chunks are still being produced.
    del full_text

    # Logged before the walk as well as after it. The summary below needs the
    # chunk count, which is only known at the end, so on its own it would go
    # missing for exactly the documents that failed part way through.
    logging.info(
        f"Markdown fine-tuning chunker: file={file_location}, "
        f"length={text_length} chars, title={doc.title!r}, "
        f"split_headingless={split_headingless}, starting"
    )

    chunk_count = 0
    for chunk in chunks:
        chunk_count += 1
        yield from split_embed_text(chunk.to_embed_text(doc.title),
                                    max_tokens=max_tokens,
                                    header=chunk.embed_header(doc.title))

    logging.info(
        f"Markdown fine-tuning chunker: file={file_location}, "
        f"length={text_length} chars, "
        f"title={doc.title!r}, chunks={chunk_count}"
    )
