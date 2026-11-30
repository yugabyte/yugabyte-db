from __future__ import annotations

import logging
import os
import shutil
import tempfile
import threading
from typing import Callable, Tuple

import boto3

from observability import meko_observe
from pdf_processing.docling_settings import DoclingSettings, PdfLimits
from pdf_processing.docling_supervisor import get_supervisor, log_over_limits

logger = logging.getLogger(__name__)
_converter = None
_converter_lock = threading.Lock()


def _isolated() -> bool:
    return DoclingSettings.from_env().isolate


def get_converter():
    """The in-process converter, used only when DOCLING_ISOLATION is off."""
    global _converter
    if _converter is None:
        with _converter_lock:
            if _converter is None:
                from pdf_processing.docling_convert import build_converter

                logger.info("Initialising Docling DocumentConverter (offline)...")
                _converter = build_converter(DoclingSettings.from_env())
                logger.info("Docling DocumentConverter ready")
    return _converter


def preload_docling_models() -> bool:
    try:
        if _isolated():
            get_supervisor().warmup()
        else:
            from pdf_processing.docling_convert import initialize

            initialize(get_converter())
        logger.info("Docling PDF models preloaded successfully")
        return True
    except Exception as e:
        logger.error(
            "Failed to preload Docling models: %s.",
            str(e),
            exc_info=True,
        )
        return False


def _resolve_local_pdf_path(
    file_location: str,
) -> Tuple[str, Callable[[], None]]:
    # Imported here, not at module scope, to keep this module importable
    # without the chunking pipeline.
    from rag_pipeline.partition_chunk_pipeline import (
        enforce_size_limit,
        max_file_size_bytes,
    )

    if not file_location.startswith("s3://"):
        # generate_embeddings accepts local paths too, and routes a local PDF
        # through this same fine-tuning path, so the guard has to cover it.
        enforce_size_limit(
            file_location,
            os.path.getsize(file_location),
            max_file_size_bytes(),
            knob="MAX_FILE_SIZE_BYTES",
        )
        return file_location, lambda: None

    path = file_location[len("s3://"):]
    bucket, key = path.split("/", 1)
    logger.info("Downloading PDF from S3 for Docling: bucket=%s key=%s", bucket, key)

    s3 = boto3.client("s3")
    obj = s3.get_object(Bucket=bucket, Key=key)
    body = obj["Body"]
    # Same out-of-memory guard the text and Markdown reads use. Checked
    # against the length S3 reports, before any of the body is pulled down, so
    # an oversized object costs nothing. There was no size check here at all.
    try:
        enforce_size_limit(
            file_location,
            obj.get("ContentLength"),
            max_file_size_bytes(),
            knob="MAX_FILE_SIZE_BYTES",
        )
    except ValueError:
        # Release the unread stream rather than leaving its connection to be
        # reclaimed whenever the object is collected.
        body.close()
        raise

    fd, temp_path = tempfile.mkstemp(suffix=".pdf")
    try:
        # Copied in fixed-size blocks rather than through one bytes object, so
        # peak memory does not track the size of the PDF.
        with os.fdopen(fd, "wb") as fh:
            shutil.copyfileobj(body, fh, length=1024 * 1024)
    except BaseException:
        # The temp file exists from here on, and the caller only gets its
        # cleanup callback on success. A read that dies part way through would
        # otherwise strand a file of up to MAX_FILE_SIZE_BYTES on a worker
        # that stays up and retries the document.
        try:
            os.remove(temp_path)
        except OSError:
            logger.debug("Temp PDF already removed: %s", temp_path)
        raise

    def _cleanup() -> None:
        try:
            os.remove(temp_path)
        except OSError:
            logger.debug("Temp PDF already removed: %s", temp_path)

    return temp_path, _cleanup


@meko_observe(name="Convert PDF to Markdown (Docling)", as_type="span")
def convert_pdf_to_markdown(file_location: str) -> str:
    local_path, cleanup = _resolve_local_pdf_path(file_location)
    try:
        if _isolated():
            markdown = get_supervisor().convert(local_path, label=file_location)
        else:
            markdown = _convert_in_process(local_path, file_location)
        markdown = markdown.strip()

        if not markdown:
            raise RuntimeError(
                f"Docling produced no Markdown content for {file_location}"
            )

        logger.info(
            "Converted PDF to Markdown via Docling: file=%s, markdown_chars=%d",
            file_location,
            len(markdown),
        )
        return markdown
    finally:
        cleanup()


def _convert_in_process(local_path: str, label: str) -> str:
    from pdf_processing.docling_convert import convert_pdf_in_ranges
    from pdf_processing.pdf_preflight import preflight_pdf

    settings = DoclingSettings.from_env()
    checked = preflight_pdf(local_path, PdfLimits.from_env())
    log_over_limits(label, checked.over_limits)
    return convert_pdf_in_ranges(
        get_converter(), local_path, checked.page_count,
        settings.range_size_for(checked.page_count),
    )
