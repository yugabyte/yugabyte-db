"""Why a PDF could not be converted.

The messages end up in dist_rag.pipeline_details.last_error_message, so they
are written for the person who uploaded the file.

Errors that retrying the same file cannot fix subclass ValueError, which the
preprocessor treats as a validation failure, the same as the size cap in
partition_chunk_pipeline.enforce_size_limit. PdfWorkerUnavailableError is the
one the preprocessor retries; any other error fails the document.
"""


class PdfRejectedError(ValueError):
    """The PDF failed a preflight check: unreadable, encrypted or too large."""


class PdfConversionMemoryError(ValueError):
    """Converting the PDF needed more memory than the worker allows."""


class PdfConversionTimeoutError(ValueError):
    """Converting the PDF took longer than the worker allows."""


class PdfConversionError(RuntimeError):
    """Docling failed, or its process stopped, for a reason other than the above."""


class PdfWorkerUnavailableError(RuntimeError):
    """The worker could not load the PDF models, before the PDF was opened."""
