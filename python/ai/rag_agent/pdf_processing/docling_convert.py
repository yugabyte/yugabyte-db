"""PDF to Markdown with Docling, a range of pages at a time.

Imports Docling, so only the process that converts may import this module:
the Docling child, or the worker itself when isolation is off.
"""

from __future__ import annotations

import gc
import logging
import os
from pathlib import Path
from typing import Callable, Optional, Sequence, Tuple

from pdf_processing.docling_settings import DoclingSettings
from pdf_processing.errors import PdfConversionError

logger = logging.getLogger(__name__)
ARTIFACTS_PATH_ENV = "DOCLING_ARTIFACTS_PATH"

# Same export langchain_docling's DoclingLoader made with ExportType.MARKDOWN,
# which this module replaces, so chunk text does not change on upgrade.
MD_EXPORT_KWARGS = {"image_placeholder": ""}

ProgressCallback = Callable[[int, int], None]
RangeCallback = Callable[[int, int], None]


def _resolve_artifacts_path() -> Optional[str]:
    raw = os.getenv(ARTIFACTS_PATH_ENV, "").strip()
    if not raw:
        logger.warning(
            "%s is not set; Docling may attempt to download model weights on "
            "first use. Set it to the pre-downloaded artifacts directory for "
            "offline, no-download-on-the-fly operation.",
            ARTIFACTS_PATH_ENV,
        )
        return None

    resolved = str(Path(raw).expanduser().resolve())
    if not os.path.isdir(resolved):
        logger.warning(
            "%s=%s does not point to an existing directory; Docling may try "
            "to download models on first use.",
            ARTIFACTS_PATH_ENV,
            resolved,
        )
    return resolved


def build_converter(settings: DoclingSettings):
    from docling.datamodel.base_models import InputFormat
    from docling.datamodel.pipeline_options import PdfPipelineOptions
    from docling.document_converter import DocumentConverter, PdfFormatOption

    extra = {}
    if settings.queue_max_size:
        extra["queue_max_size"] = settings.queue_max_size
    pipeline_options = PdfPipelineOptions(
        artifacts_path=_resolve_artifacts_path(),
        # Hard guarantee: never ship document content to any external service.
        enable_remote_services=False,
        **extra,
        # No document_timeout: a timed-out conversion returns PARTIAL_SUCCESS,
        # which reads the same as a page that failed, so the pages after the
        # timeout would be dropped without a trace. The supervisor enforces the
        # time limit by stopping the process instead.
    )
    return DocumentConverter(
        format_options={
            InputFormat.PDF: PdfFormatOption(pipeline_options=pipeline_options),
        }
    )


def initialize(converter) -> None:
    """Load the PDF models now rather than on the first document."""
    from docling.datamodel.base_models import InputFormat

    converter.initialize_pipeline(InputFormat.PDF)


def convert_pdf_in_ranges(
    converter,
    path: str,
    ranges: Sequence[Tuple[int, int]],
    on_progress: Optional[ProgressCallback] = None,
    on_range_start: Optional[RangeCallback] = None,
) -> str:
    """Convert ``path`` one range of pages at a time and join the Markdown.

    ``ranges`` are (first, last) pages, inclusive, covering the document in
    order (DoclingSettings.plan_ranges). Each range's result is dropped before
    the next one starts, so peak memory follows the largest range rather than
    the document. The ranges are joined
    before anything is chunked: the chunker is heading-aware, and text that
    continues past a range boundary belongs to the heading before it. A
    paragraph that crosses a boundary still comes out as two, which is why
    DoclingSettings.plan_ranges converts most documents in one range.
    """
    from docling.datamodel.base_models import ConversionStatus

    parts = []
    page_count = ranges[-1][1]
    for start, end in ranges:
        if on_range_start is not None:
            on_range_start(start, end)
        result = converter.convert(path, page_range=(start, end))
        if result.status == ConversionStatus.PARTIAL_SUCCESS:
            # Kept as before this module existed: index the pages that
            # converted rather than fail the whole file for one bad page.
            logger.warning(
                "Docling converted pages %d-%d of %s only in part: %s",
                start, end, path,
                "; ".join(e.error_message for e in result.errors)[:500],
            )
        elif result.status != ConversionStatus.SUCCESS:
            raise PdfConversionError(
                f"Docling could not convert pages {start}-{end}: "
                f"{result.status.value}"
            )
        markdown = result.document.export_to_markdown(**MD_EXPORT_KWARGS)
        if markdown.strip():
            parts.append(markdown)
        del result, markdown
        gc.collect()
        if on_progress is not None:
            on_progress(end, page_count)
    return "\n\n".join(parts).strip()
