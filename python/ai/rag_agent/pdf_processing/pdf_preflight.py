"""Checks a PDF must pass before Docling converts it.

Each limit catches a file whose memory cost has no upper bound before Docling
starts on it. Page ranges bound memory by page count, but not for a single
huge page or a single huge image, so those are checked here. Unless
PdfLimits.enforce is on, a file over a limit is only reported, and converts.

Runs in the Docling child process when conversion is isolated, because pdfium
parses the file here and a malformed file can crash it.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import List, Tuple

import pypdfium2 as pdfium
import pypdfium2.raw as pdfium_c

from pdf_processing.docling_settings import OCR_RENDER_SCALE, PdfLimits
from pdf_processing.errors import PdfRejectedError

_MEGA = 1_000_000


@dataclass(frozen=True)
class PreflightResult:
    page_count: int
    # The limits the file is over, when they are not enforced.
    over_limits: Tuple[str, ...] = ()
    # Per page, what its images decode to, at no less than a byte per pixel:
    # pdfium expands 1-bit scans to 8-bit to draw them. What a scanned page
    # costs Docling, which a text page's empty entry does not.
    page_image_bytes: Tuple[int, ...] = ()


def preflight_pdf(path: str, limits: PdfLimits) -> PreflightResult:
    """Return the page count, or raise PdfRejectedError saying what is wrong."""
    try:
        doc = pdfium.PdfDocument(path)
    except pdfium.PdfiumError as e:
        if "password" in str(e).lower():
            raise PdfRejectedError(
                "The PDF is password-protected. Remove the password and "
                "upload it again."
            ) from e
        raise PdfRejectedError(
            f"The file could not be read as a PDF ({e})."
        ) from e

    try:
        page_count = len(doc)
        if page_count == 0:
            raise PdfRejectedError("The PDF has no pages.")
        over: List[str] = []
        image_bytes: List[int] = []
        if page_count > limits.max_pages:
            over.append(
                f"The PDF has {page_count} pages; at most {limits.max_pages} "
                f"can be processed. Split it into smaller files."
            )
            if limits.enforce:
                raise PdfRejectedError(over[0])
        for index in range(page_count):
            page = doc[index]
            try:
                problem, cost = _check_page(page, index + 1, limits)
            finally:
                page.close()
            image_bytes.append(cost)
            if problem:
                over.append(problem)
                if limits.enforce:
                    break
        if over and limits.enforce:
            raise PdfRejectedError(over[0])
        return PreflightResult(page_count=page_count, over_limits=tuple(over),
                               page_image_bytes=tuple(image_bytes))
    finally:
        doc.close()


def _check_page(page, page_no: int, limits: PdfLimits) -> Tuple[str, int]:
    """The limit this page is over, or an empty string, and its image bytes."""
    width, height = page.get_size()
    megapixels = width * height * OCR_RENDER_SCALE ** 2 / _MEGA
    problem, cost = "", 0
    if megapixels > limits.max_page_megapixels:
        problem = (
            f"Page {page_no} is {width / 72:.0f} x {height / 72:.0f} inches, "
            f"too large to process (at most {limits.max_page_megapixels} "
            f"megapixels when rendered for text recognition)."
        )
    # Counted even on a page over a limit: unless the limits are enforced, it
    # still converts, and its images are what it costs.
    # Metadata only: the image is not decoded.
    for obj in page.get_objects(filter=(pdfium_c.FPDF_PAGEOBJ_IMAGE,)):
        meta = obj.get_metadata()
        cost += meta.width * meta.height * max(1, meta.bits_per_pixel // 8)
        image_mp = meta.width * meta.height / _MEGA
        if image_mp > limits.max_image_megapixels and not problem:
            problem = (
                f"Page {page_no} contains a {meta.width} x {meta.height} pixel "
                f"image, too large to process (at most "
                f"{limits.max_image_megapixels} megapixels)."
            )
    return problem, cost
