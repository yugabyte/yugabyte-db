from typing import Callable, Generator, Any, Dict, Optional
import codecs
import json
import mimetypes
import os
import boto3
import logging
import requests
from rag_pipeline.chunk import chunk, get_splitter_for_filetype
from rag_pipeline.content_profile import (
    CHUNKER_VERSION,
    DUMP,
    PROSE,
    PROSE_MERGE_CHARS,
    merge_paragraphs,
    profile_text,
    split_dump_objects,
)
from observability import meko_observe

# Guard against one get_object exhausting the worker's memory, since the whole
# object is read in one call. It is only that guard, not a product limit, so it
# has to stay above the largest per-file cap any caller enforces. Meko's
# api-server allows 60 MB per file on its top tier (ProTierMaxKBFileBytes in
# internal/service/free_tier.go; 5 MB free, 50 MB standard), and a source
# registered through dist_rag.create_source has no size check at all, because
# CreateSourceProcessorForAWS_S3 queues every object of a supported type. Keep
# this above 60 MB, or raise MAX_FILE_SIZE_BYTES per deployment.
#
# The Markdown fine-tuning path shares this cap. It costs more per byte than
# the plain-text path, because md_parser also holds the block tokens for the
# piece it is parsing and the chunk it is assembling. Peak RSS measured at this
# 64 MiB default, by document shape: 194 MB for 20-byte paragraphs, 228 MB for
# prose, 242 MB for fenced code, 250 MB for table-heavy, 303 MB for a single
# section of prose.
#
# The expensive shape is a table-heavy document with no column-0 ATX heading,
# which is one chunk holding every table in the file. What dominates there is
# the chunk under construction, not the parser: md_parser._table_to_block
# keeps one str per cell, so the cost scales with cells per source byte, and
# the TableBlock rows for the whole document are live at once. That is a
# property of one-chunk-per-heading-section, not of the read cap, and it has
# no fixed ceiling. Measured at 64 MiB: 1,211 MB with 3-column tables of
# 6-byte cells ("| r1 | v1 | w1 |"), 1,887 MB with 8-column tables of 2-byte
# cells ("|a1|b1|...|h1|"). A denser table costs more again.
#
# Those figures are per task. A worker claims one task at a time, so they are
# also per pod; concurrency is how many rag-agent replicas run, set in the
# agentic-cloud helm chart rather than by anything here. Size the text pod's
# memory limit above the densest table you expect to index, not above a
# number quoted here, and do not quote a single multiplier for this path.
DEFAULT_MAX_FILE_SIZE_BYTES = 64 * 1024 * 1024  # 64 MiB

_CONTENT_AWARE_FLAG = "ENABLE_CONTENT_AWARE_CHUNKING"

STRATEGY_PARAGRAPH = "paragraph"
STRATEGY_PROSE_MERGE = "prose_merge"
STRATEGY_DUMP_OBJECTS = "dump_objects"
_STRATEGIES = (STRATEGY_PARAGRAPH, STRATEGY_PROSE_MERGE, STRATEGY_DUMP_OBJECTS)


def is_content_aware_chunking_enabled() -> bool:
    """Off by default. On, it changes the chunks of text/plain uploads that
    name no splitter and profile as prose or a SQL dump. With
    ENABLE_FINETUNING, it also splits a Markdown file or PDF with no heading
    the way prose is split (md_parser._split_headingless).

    For text/plain it applies to a document's first attempt only. A retry reuses the strategy
    the earlier attempt recorded (see stream_partition_and_chunk), so flipping
    the flag mid-ingestion does not leave two chunk sets for one document.
    """
    return os.getenv(_CONTENT_AWARE_FLAG, "false").strip().lower() == "true"


def _env_size_bytes(var_name: str, default: int) -> int:
    """Read a positive byte count from the environment, else `default`."""
    raw = os.getenv(var_name, "").strip()
    if not raw:
        return default
    try:
        value = int(raw)
    except ValueError:
        logging.warning(
            f"{var_name}={raw!r} is not an integer; using {default}"
        )
        return default
    if value <= 0:
        logging.warning(
            f"{var_name}={value} is not positive; using {default}"
        )
        return default
    return value


# What a user may upload is the api-server's per-tier cap; what one worker can
# hold in memory is the cap above. They are set in different repos and not
# derived from one deployment value, so raising
# MEKO_PRO_TIER_KB_FILE_BYTES (agentic-cloud
# meko/api_server/internal/service/free_tier.go) lets through an upload this
# worker then rejects, and the document is marked FAILED after the upload
# succeeded. The api-server clamps any tier cap to its own 512 MiB ceiling
# (maxUploadFileBytes, applied in s3_service.go), so that is the worst case.
# When those variables are visible here, say so once instead of failing
# documents without explanation.
_API_TIER_CAP_VARS = (
    "MEKO_FREE_TIER_KB_FILE_BYTES",
    "MEKO_STANDARD_TIER_KB_FILE_BYTES",
    "MEKO_PRO_TIER_KB_FILE_BYTES",
)

_cap_drift_warned = False


def api_upload_cap_bytes() -> Optional[int]:
    """Largest per-file upload the api-server may accept, if it tells us."""
    caps = [
        cap for cap in (_env_size_bytes(var, 0) for var in _API_TIER_CAP_VARS)
        if cap > 0
    ]
    return max(caps) if caps else None


def _warn_on_cap_drift(worker_cap: int) -> None:
    global _cap_drift_warned
    if _cap_drift_warned:
        return
    api_cap = api_upload_cap_bytes()
    if api_cap is None or api_cap <= worker_cap:
        return
    _cap_drift_warned = True
    logging.warning(
        f"api-server accepts uploads up to {api_cap} bytes "
        f"({api_cap // (1024 * 1024)} MiB) but this worker reads at most "
        f"{worker_cap} bytes ({worker_cap // (1024 * 1024)} MiB), so a file "
        f"between the two will upload and then fail here. Raise "
        f"MAX_FILE_SIZE_BYTES on the worker (and size its memory for it) or "
        f"lower the tier cap."
    )


def max_file_size_bytes() -> int:
    """Size cap for a whole-file text read, overridable per deployment."""
    value = _env_size_bytes(
        "MAX_FILE_SIZE_BYTES", DEFAULT_MAX_FILE_SIZE_BYTES
    )
    _warn_on_cap_drift(value)
    return value


def _iter_lines(text: str) -> Generator[str, None, None]:
    """Yield `text` split on "\\n", one line at a time.

    Same result as text.split("\\n"), without building the list: that retained
    an entry and a string per line until chunking finished, hundreds of MiB on
    a large file. Splits on "\\n" only - splitlines() and io.StringIO also break
    on \\r and U+2028, which would change chunk output.
    """
    start = 0
    while True:
        end = text.find("\n", start)
        if end == -1:
            yield text[start:]
            return
        yield text[start:end]
        start = end + 1


def _decode_utf8(byte_chunks) -> Generator[str, None, None]:
    """Decode an iterable of byte slices as one UTF-8 stream.

    A character split across two slices decodes correctly, and the final flush
    raises if the stream ends mid-character rather than dropping the bytes.
    """
    decoder = codecs.getincrementaldecoder("utf-8")()
    for data in byte_chunks:
        if not data:
            continue
        text = decoder.decode(data)
        if text:
            yield text
    tail = decoder.decode(b"", final=True)
    if tail:
        yield tail


def read_file_stream(
    file_location: str, chunk_size: int = 1024 * 1024
) -> Generator[str, None, None]:
    """
    Reads a file from S3 or local (NFS) as a stream of chunks.
    Assumes S3 paths are prefixed with 's3://', otherwise treats as local.

    Byte slices are decoded with an incremental decoder, so a multi-byte
    character that straddles a slice boundary does not raise
    UnicodeDecodeError.
    """
    if file_location.startswith("s3://"):
        logging.debug(f"Reading file from S3: {file_location}")
        try:
            # Create S3 client - works for public objects without credentials
            s3 = boto3.client('s3')
            path = file_location[5:]
            bucket, key = path.split('/', 1)
            obj = s3.get_object(Bucket=bucket, Key=key)
            body = obj['Body']
            yield from _decode_utf8(
                iter(lambda: body.read(chunk_size), b"")
            )
        except Exception as e:
            if ("NoCredentialsError" in str(type(e).__name__) or
                    "Unable to locate credentials" in str(e)):
                logging.warning(
                    f"S3 credentials not found, trying alternative method "
                    f"for public S3 object: {file_location}"
                )
                try:
                    # Alternative method: use requests to download from S3 public URL
                    path = file_location[5:]
                    bucket, key = path.split('/', 1)
                    public_url = f"https://{bucket}.s3.amazonaws.com/{key}"
                    logging.debug(f"Attempting to download from public URL: {public_url}")

                    response = requests.get(public_url, stream=True)
                    response.raise_for_status()

                    # iter_content(decode_unicode=True) decodes incrementally
                    # only when the response declares an encoding, and yields
                    # bytes otherwise. Decode here instead, as UTF-8, to match
                    # the boto3 branch.
                    yield from _decode_utf8(
                        response.iter_content(chunk_size=chunk_size)
                    )

                except requests.exceptions.RequestException as req_e:
                    logging.error(
                        f"Failed to download S3 file using public URL "
                        f"{public_url}: {req_e}"
                    )
                    raise RuntimeError(
                        f"S3 file {file_location} is not accessible via boto3 "
                        f"(no credentials) or as a public URL. Please ensure "
                        f"the S3 object has public read permissions or "
                        f"configure AWS credentials."
                    )
                except Exception as alt_e:
                    logging.error(
                        f"Unexpected error with alternative S3 download method: "
                        f"{alt_e}"
                    )
                    raise RuntimeError(
                        f"Failed to access S3 file {file_location} using both "
                        f"boto3 and public URL methods: {alt_e}"
                    )
            else:
                logging.error(f"Error accessing S3 file {file_location}: {e}")
                raise RuntimeError(f"Failed to access S3 file {file_location}: {e}")
    else:
        logging.debug(f"Reading file from local: {file_location}")
        with open(file_location, "r", encoding="utf-8") as f:
            while True:
                chunk = f.read(chunk_size)
                if not chunk:
                    break
                yield chunk

@meko_observe(name="Chunking & Partitioning", as_type="span")
def stream_partition_and_chunk(
    pipeline_id: int,  # pipeline id of the document being processed
    file_location: str,
    chunk_args: Optional[Dict[str, Any]] = None,
    on_plan: Optional[Callable[[Dict[str, Any]], None]] = None,
    earlier_strategy: Optional[Callable[[], Optional[str]]] = None,
) -> Generator[str, None, None]:
    """
    Partitions a text file from s3 or nfs into logical paragraphs, and
    further chunks paragraphs using chunk function from chunk.py.

    A text/plain file is profiled (rag_pipeline.content_profile). With
    ENABLE_CONTENT_AWARE_CHUNKING on, prose has its small paragraphs merged
    and a SQL dump is packed one whole object at a time. Anything else, and
    every file with the flag off or a splitter named in chunk_args, is chunked
    per paragraph as before.
    on_plan, if given, is called once with the strategy, the chunker version
    and the profile, before the first chunk is yielded.

    earlier_strategy, if given, returns the strategy an earlier attempt at the
    same document recorded, or None on a first attempt. A known one is reused
    in place of the flag. Chunk ids hash position and text, and the insert
    skips matching ids without deleting stale ones, so a retry chunked another
    way would leave the first attempt's chunks next to its own.

    The file is read in one call before the first chunk is yielded. Reading it
    lazily held the S3 response open for the whole embedding run - minutes per
    megabyte - and the server dropped the idle connection mid-file.
    """
    def paragraph_stream(lines_iter):
        paragraph = []
        for line in lines_iter:
            if line.strip() == "":
                if paragraph:
                    yield "\n".join(paragraph).strip()
                    paragraph = []
            else:
                paragraph.append(line.rstrip('\n'))
        if paragraph:
            yield "\n".join(paragraph).strip()

    chunk_args = chunk_args or {}
    # nikhil-todo: chunk args should be configured from the request chunk_embedding_kwargs.
    auto_splitter, auto_args = get_splitter_for_filetype(file_location)
    splitter = chunk_args.get('splitter', auto_splitter)
    args = chunk_args.get('args', auto_args)
    logging.info(
        f"Using splitter '{splitter}' for file: {file_location} "
        f"(auto-detected: '{auto_splitter}')"
    )

    full_text = read_whole_file(
        file_location,
        max_size_bytes=max_file_size_bytes(),
        knob="MAX_FILE_SIZE_BYTES",
    )

    profile = None
    earlier = None
    strategy = STRATEGY_PARAGRAPH
    file_type, _ = mimetypes.guess_type(file_location)
    # A caller that names a splitter has chosen its chunking; keep it.
    if file_type == "text/plain" and "splitter" not in chunk_args:
        profile = profile_text(full_text)
        if is_content_aware_chunking_enabled():
            if profile.content_class == PROSE:
                strategy = STRATEGY_PROSE_MERGE
            elif profile.content_class == DUMP:
                strategy = STRATEGY_DUMP_OBJECTS
        earlier = earlier_strategy() if earlier_strategy is not None else None
        if earlier in _STRATEGIES:
            strategy = earlier
        elif earlier is not None:
            logging.warning(
                f"Earlier attempt at {file_location} used unknown chunking "
                f"strategy {earlier!r}; using {strategy!r}"
            )

    plan = {"chunker_version": CHUNKER_VERSION, "strategy": strategy}
    if profile is not None:
        plan["profile"] = profile.to_metadata()
    if earlier in _STRATEGIES:
        plan["reused_from_earlier_attempt"] = True
    logging.info(f"Chunking plan for {file_location}: {plan}")
    if on_plan is not None:
        on_plan(plan)

    if strategy == STRATEGY_PARAGRAPH:
        pieces = paragraph_stream(_iter_lines(full_text))
    else:
        # Never merge past the splitter's own chunk size.
        chunk_size = json.loads(args).get("chunk_size", 1000)
        if strategy == STRATEGY_DUMP_OBJECTS:
            pieces = merge_paragraphs(
                split_dump_objects(full_text), chunk_size
            )
        else:
            pieces = merge_paragraphs(
                paragraph_stream(_iter_lines(full_text)),
                min(PROSE_MERGE_CHARS, chunk_size),
            )
    for piece in pieces:
        for chunked_text in chunk(splitter, piece, args):
            yield chunked_text

def enforce_size_limit(
    file_location: str,
    size_bytes: Optional[int],
    max_size_bytes: Optional[int],
    knob: Optional[str] = None,
) -> None:
    if size_bytes is None or max_size_bytes is None:
        return
    if size_bytes > max_size_bytes:
        # Name the knob: the api-server may have accepted this upload under a
        # higher per-tier cap, and then the operator has to find out which
        # worker setting rejected it.
        hint = f" Raise {knob} to index it." if knob else ""
        raise ValueError(
            f"File {file_location} is {size_bytes} bytes which exceeds "
            f"the {max_size_bytes}-byte "
            f"({max_size_bytes // (1024 * 1024)} MiB) size limit; "
            f"rejecting.{hint}"
        )

def read_whole_file(
    file_location: str,
    max_size_bytes: Optional[int] = None,
    knob: Optional[str] = None,
) -> str:
    if file_location.startswith("s3://"):
        return _read_s3_whole(file_location, max_size_bytes, knob)

    size_bytes = os.path.getsize(file_location)
    enforce_size_limit(file_location, size_bytes, max_size_bytes, knob)
    logging.debug(
        f"Reading file from local: {file_location} ({size_bytes} bytes)"
    )
    with open(file_location, "r", encoding="utf-8") as f:
        return f.read()


def _read_s3_whole(
    file_location: str,
    max_size_bytes: Optional[int],
    knob: Optional[str] = None,
) -> str:
    path = file_location[5:]
    bucket, key = path.split("/", 1)

    logging.debug(f"Reading file from S3: {file_location}")
    try:
        s3 = boto3.client("s3")
        obj = s3.get_object(Bucket=bucket, Key=key)
        enforce_size_limit(
            file_location, obj.get("ContentLength"), max_size_bytes, knob
        )
        return obj["Body"].read().decode("utf-8")
    except UnicodeDecodeError as e:
        # Before ValueError, which it subclasses: without this a decode failure
        # would propagate bare, without naming the file.
        logging.error(f"Error decoding S3 file {file_location}: {e}")
        raise RuntimeError(f"Failed to decode S3 file {file_location}: {e}")
    except ValueError:
        # enforce_size_limit's rejection: already names the file.
        raise
    except Exception as e:
        no_credentials = (
            "NoCredentialsError" in str(type(e).__name__)
            or "Unable to locate credentials" in str(e)
        )
        if not no_credentials:
            logging.error(f"Error accessing S3 file {file_location}: {e}")
            raise RuntimeError(
                f"Failed to access S3 file {file_location}: {e}"
            )

        public_url = f"https://{bucket}.s3.amazonaws.com/{key}"
        logging.warning(
            f"S3 credentials not found, falling back to public URL for "
            f"{file_location}: {public_url}"
        )
        try:
            with requests.get(public_url, stream=True) as response:
                response.raise_for_status()
                content_length_header = response.headers.get("Content-Length")
                if content_length_header is not None:
                    enforce_size_limit(
                        file_location,
                        int(content_length_header),
                        max_size_bytes,
                        knob,
                    )
                return response.content.decode("utf-8")
        except UnicodeDecodeError as e:
            logging.error(f"Error decoding S3 file {file_location}: {e}")
            raise RuntimeError(
                f"Failed to decode S3 file {file_location}: {e}"
            )
        except ValueError:
            raise
        except requests.exceptions.RequestException as req_e:
            logging.error(
                f"Failed to download S3 file using public URL "
                f"{public_url}: {req_e}"
            )
            raise RuntimeError(
                f"S3 file {file_location} is not accessible via boto3 "
                f"(no credentials) or as a public URL. Please ensure "
                f"the S3 object has public read permissions or "
                f"configure AWS credentials."
            )
        except Exception as alt_e:
            logging.error(
                f"Unexpected error with alternative S3 download method: "
                f"{alt_e}"
            )
            raise RuntimeError(
                f"Failed to access S3 file {file_location} using both "
                f"boto3 and public URL methods: {alt_e}"
            )
