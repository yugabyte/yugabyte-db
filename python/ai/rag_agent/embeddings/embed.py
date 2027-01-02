from db.active_pipeline_tracking import PipelineTracking
from langchain_openai import OpenAIEmbeddings
from langchain_aws import BedrockEmbeddings
from pdf_processing import PDFProcessor
from html_processing import HTMLProcessor
from observability import meko_observe
import logging
import psycopg
import os
import mimetypes
import time
from concurrent.futures import ThreadPoolExecutor
from typing import List, Tuple

from botocore.config import Config

from rag_pipeline.markdown_finetuning_chunker import is_markdown_finetuning_enabled
from rag_pipeline.markdown_finetuning_chunker import chunk_markdown_whole_file
from rag_pipeline.pdf_finetuning_chunker import is_pdf_finetuning_enabled
from rag_pipeline.pdf_finetuning_chunker import chunk_pdf_whole_file
from rag_pipeline.md_parser import (
    MAX_EMBED_TOKENS,
    split_embed_text,
    token_limit_overrun,
)

AI_PROVIDER_OPENAI = "OPENAI"
AI_PROVIDER_AWS_BEDROCK = "AWS_BEDROCK"

SUPPORTED_AI_PROVIDERS = {AI_PROVIDER_OPENAI, AI_PROVIDER_AWS_BEDROCK}

# Concurrent embedding calls per batch, for Bedrock models that take one text
# per call (Titan). 1 keeps the sequential path. All workers in an AWS account
# share one requests-per-minute quota (2,000/min by default for Titan Text
# Embeddings v1), and one sequential worker already uses about 600/min, so
# values above 4 mostly buy throttling.
EMBED_CONCURRENCY_ENV = "EMBED_CONCURRENCY"
MAX_EMBED_CONCURRENCY = 32

# A text Titan rejects as over its token limit is split to this share of the
# size its count says would fit, and split again if a part is still rejected,
# at most _MAX_RESPLITS deep (MEKO-1392).
_RESPLIT_MARGIN = 0.85
_MAX_RESPLITS = 3


def embed_concurrency_from_env() -> int:
    """Read EMBED_CONCURRENCY, falling back to 1 on a missing or bad value."""
    raw = os.getenv(EMBED_CONCURRENCY_ENV, "1").strip()
    try:
        value = int(raw)
    except ValueError:
        logging.warning(f"Ignoring {EMBED_CONCURRENCY_ENV}={raw!r}: not an integer")
        return 1
    return max(1, min(value, MAX_EMBED_CONCURRENCY))


class EmbeddingsGenerator:
    """Generates embeddings for various file types (text, PDF, video)."""

    def __init__(
        self,
        embedding_model: str = "text-embedding-ada-002",
        llm_api_key: str = None,
        embedding_model_params: dict = None,
        batch_size: int = 100,
        ai_provider: str = AI_PROVIDER_OPENAI,
        embed_concurrency: int = 1,
    ):
        """
        Initialize the EmbeddingsGenerator.

        Args:
            embedding_model (str): Model name for the embedding provider.
                For OPENAI, e.g. "text-embedding-ada-002",
                "text-embedding-3-large".
                For AWS_BEDROCK, a Bedrock model id, e.g.
                "amazon.titan-embed-text-v2:0",
                "amazon.titan-embed-text-v1",
                "cohere.embed-english-v3".
            llm_api_key (str, optional): API key. Only consumed by the OPENAI
                provider; falls back to OPENAI_API_KEY env var. AWS_BEDROCK
                uses standard AWS credential resolution (env vars,
                ~/.aws/credentials, instance profile) and the AWS_REGION
                env var.
            embedding_model_params (dict): Provider params; must include
                ``dimensions``. Note that for AWS_BEDROCK the actual output
                dimension is determined by the chosen ``model`` -- the
                ``dimensions`` key is consumed by the SQL extension to size
                the backing ``vector(N)`` column and must match the model.
            batch_size (int): Number of chunks to embed in a single API call.
                Defaults to 100. Max supported by OpenAI is 2048.
            ai_provider (str): Embedding provider. One of "OPENAI" or
                "AWS_BEDROCK". Defaults to "OPENAI".
            embed_concurrency (int): Concurrent embedding calls per batch, for
                Bedrock models that take one text per call. KB ingestion passes
                embed_concurrency_from_env(). Other callers keep 1, so their
                Bedrock clients keep botocore's default retries.
        """
        self.embedding_model = embedding_model
        self.embedding_model_params = embedding_model_params or {}
        self.embedding_dimensions = self.embedding_model_params.get('dimensions')
        self.batch_size = batch_size
        self.embed_concurrency = max(1, min(int(embed_concurrency or 1),
                                            MAX_EMBED_CONCURRENCY))
        self.ai_provider = (ai_provider or AI_PROVIDER_OPENAI).upper()
        self.llm_api_key = llm_api_key or os.getenv("OPENAI_API_KEY")
        self.embedder = self._build_embedder()
        # Cohere sends a whole batch in one request, so only other Bedrock
        # models (Titan) fan out.
        self.embeds_concurrently = (
            self.embed_concurrency > 1
            and self.ai_provider == AI_PROVIDER_AWS_BEDROCK
            and self._bedrock_provider() != "cohere"
        )
        # Titan takes one text per call and rejects one over its token limit,
        # so those texts are embedded one at a time and split on rejection.
        self.resplits_rejected_texts = (
            self.ai_provider == AI_PROVIDER_AWS_BEDROCK
            and self._bedrock_provider() == "amazon"
        )
        # The estimated-token budget is fitted to Titan's tokenizer. Other
        # providers keep the parts they had before it (the character cap only).
        self.embed_token_budget = (
            MAX_EMBED_TOKENS if self.resplits_rejected_texts else None)

        # self.model = ChatOpenAI(temperature=0.6, model="gpt-4o-mini",
        #                         callbacks=[ConsoleCallbackHandler()])

        self.pdf_processor = PDFProcessor()
        self.html_processor = HTMLProcessor()
        self.pipeline_tracking = PipelineTracking()

    def _embed_batch(self, texts):
        """Embed one batch of chunks and log how long the provider took.

        The time is logged per batch so ingestion logs show how much of a
        document's run goes to the embedding provider and how much to the
        database (see the insert timing in yugabytedb_vector_store).
        """
        started = time.perf_counter()
        if self.embeds_concurrently and len(texts) > 1:
            # embed_documents on one text, not embed_query: newer langchain-aws
            # embeds a Cohere query as input_type "search_query", so only
            # embed_documents is sure to give the vectors the sequential path
            # stores.
            vectors, workers = self._per_text(
                lambda text: self.embedder.embed_documents([text])[0], texts)
        else:
            vectors, workers = self.embedder.embed_documents(texts), 1
        self._log_batch_timing(len(texts), started, workers)
        return vectors

    def embed_each(self, texts):
        """One entry per text, in order: its vector, or the exception it raised.

        For callers that record each text's outcome separately, so one failed
        call doesn't discard the vectors the others got. A provider that sends
        the whole batch in one request has only one outcome to share.
        """
        one_text_per_call = (
            self.ai_provider == AI_PROVIDER_AWS_BEDROCK
            and self._bedrock_provider() != "cohere")
        if not one_text_per_call:
            try:
                vectors = self.embedder.embed_documents(texts)
                if len(vectors) != len(texts):
                    raise ValueError(
                        f"got {len(vectors)} vectors for {len(texts)} texts")
                return vectors
            except Exception as e:
                return [e] * len(texts)

        def embed(text):
            try:
                return self.embedder.embed_documents([text])[0]
            except Exception as e:
                return e

        started = time.perf_counter()
        workers = max(1, min(self.embed_concurrency, len(texts)))
        with ThreadPoolExecutor(max_workers=workers) as pool:
            results = list(pool.map(embed, texts))
        self._log_batch_timing(len(texts), started, workers)
        return results

    def _per_text(self, fn, texts):
        """``fn`` on each text, in input order, and the number of threads used.

        Concurrent when embed_concurrency allows. map() returns results in
        input order, which chunk ids depend on. The first error propagates.
        """
        if self.embeds_concurrently and len(texts) > 1:
            workers = min(self.embed_concurrency, len(texts))
            with ThreadPoolExecutor(max_workers=workers) as pool:
                return list(pool.map(fn, texts)), workers
        return [fn(text) for text in texts], 1

    def _log_batch_timing(self, count: int, started: float, workers: int) -> None:
        elapsed_ms = (time.perf_counter() - started) * 1000
        if count:
            logging.info(
                f"Embedded batch of {count} chunks in {elapsed_ms:.0f} ms "
                f"({elapsed_ms / count:.1f} ms per chunk, "
                f"{workers} concurrent, model {self.embedding_model})"
            )

    def _embed_rows(self, texts) -> List[Tuple[str, List[float]]]:
        """Embed a batch and return (text, vector) rows, in input order.

        A row per text, except where Titan rejected a text as over its token
        limit: that text comes back as several rows, one per part it was split
        into, instead of failing the document.
        """
        if not self.resplits_rejected_texts:
            return [(str(t), v) for t, v in zip(texts, self._embed_batch(texts))]
        started = time.perf_counter()
        groups, workers = self._per_text(self._embed_fitting, texts)
        rows = [row for group in groups for row in group]
        self._log_batch_timing(len(texts), started, workers)
        return rows

    def _embed_fitting(self, text, depth: int = 0) -> List[Tuple[str, List[float]]]:
        """Embed one text, splitting it until each part fits the token limit.

        The split depends only on the text and the count Titan reports for it,
        so a retried document gets the same rows and the same chunk ids.
        """
        try:
            return [(str(text), self.embedder.embed_documents([str(text)])[0])]
        except Exception as e:
            overrun = token_limit_overrun(e)
            if overrun is None or depth >= _MAX_RESPLITS:
                raise
            limit, count = overrun
            max_chars = max(1, int(len(text) * limit / count * _RESPLIT_MARGIN))
            parts = split_embed_text(text, max_tokens=float("inf"),
                                     header=getattr(text, "header", ""),
                                     max_chars=max_chars)
            if len(parts) < 2:
                raise
        # Outside the except block, so an error from a part is not raised with
        # this rejection as its __context__.
        logging.warning(
            f"Embedding model rejected a {len(text)}-character text at "
            f"{count} tokens (limit {limit}); embedding it as "
            f"{len(parts)} parts"
        )
        return [row for part in parts
                for row in self._embed_fitting(part, depth + 1)]

    def _bedrock_provider(self) -> str:
        """The model provider as langchain-aws infers it. Newer releases strip
        a cross-region prefix ("us.cohere..." is Cohere) in _inferred_provider;
        0.2.15 exposes model_id.split(".")[0] as provider."""
        for attr in ("_inferred_provider", "provider"):
            value = getattr(self.embedder, attr, None)
            if isinstance(value, str) and value:
                return value
        return str(self.embedding_model).split(".")[0]

    def _build_embedder(self):
        """Construct the underlying LangChain embedder for the configured provider."""
        if self.ai_provider == AI_PROVIDER_OPENAI:
            return OpenAIEmbeddings(
                model=self.embedding_model,
                openai_api_key=self.llm_api_key,
                dimensions=self.embedding_dimensions,
            )
        if self.ai_provider == AI_PROVIDER_AWS_BEDROCK:
            kwargs = {}
            if self.embed_concurrency > 1:
                # One client serves every thread. Size its connection pool to
                # the thread count, and use adaptive retries: on a throttle
                # they back off and slow the whole client, not one thread.
                kwargs["config"] = Config(
                    max_pool_connections=max(10, self.embed_concurrency),
                    retries={"mode": "adaptive", "max_attempts": 10},
                )
            return BedrockEmbeddings(
                model_id=self.embedding_model,
                region_name=os.getenv("AWS_REGION"),
                **kwargs,
            )
        raise ValueError(
            f"Unsupported ai_provider: {self.ai_provider!r}. "
            f"Supported providers: {sorted(SUPPORTED_AI_PROVIDERS)}"
        )

    def _generate_embeddings_for_text_files(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_args=None
    ):
        """Generate embeddings for text files by chunking and embedding."""
        from rag_pipeline import stream_partition_and_chunk
        yielded_count = 0
        chunk_count = 0
        empty_chunk_count = 0
        batch_texts = []

        def record_plan(plan):
            # Not optional: a retry reads this back to chunk the same way, so
            # an attempt must not insert chunks without its strategy recorded.
            self.pipeline_tracking.record_chunking_plan(pipeline_id, plan)

        def earlier_strategy():
            return self.pipeline_tracking.get_earlier_chunking_strategy(pipeline_id)

        for chunk_text in stream_partition_and_chunk(
            pipeline_id, file_location, chunk_args,
            on_plan=record_plan, earlier_strategy=earlier_strategy,
        ):
            chunk_count += 1
            if chunk_text.strip():
                batch_texts.append(chunk_text)

                if len(batch_texts) >= self.batch_size:
                    try:
                        rows = self._embed_rows(batch_texts)
                    except Exception as e:
                        # Log with batch context for forensics, then re-raise so
                        # the surrounding pipeline marks the task as FAILED.
                        # Previously this exception was swallowed, which caused
                        # the document to be reported as completed with zero
                        # embeddings persisted.
                        logging.error(
                            f"Failed to generate embeddings for batch "
                            f"ending at chunk {chunk_count} in file "
                            f"{file_location}: {str(e)}"
                        )
                        raise
                    for text, vec in rows:
                        yielded_count += 1
                        yield text, vec
                    batch_texts = []

                    try:
                        self.pipeline_tracking.update_chunks_processed(
                            pipeline_id=pipeline_id,
                            chunks_count=chunk_count
                        )
                    except Exception as e:
                        logging.error(
                            f"Failed to update embeddings generated: {str(e)}"
                        )
            else:
                empty_chunk_count += 1

        if batch_texts:
            try:
                rows = self._embed_rows(batch_texts)
            except Exception as e:
                logging.error(
                    f"Failed to generate embeddings for final batch "
                    f"in file {file_location}: {str(e)}"
                )
                raise
            for text, vec in rows:
                yielded_count += 1
                yield text, vec

        try:
            self.pipeline_tracking.update_chunks_processed(
                pipeline_id=pipeline_id, chunks_count=chunk_count
            )
        except Exception as e:
            logging.error(f"Failed to update embeddings generated: {str(e)}")

        logging.info(
            f"Finished generating embeddings for {file_location}: "
            f"{chunk_count} total chunks, {empty_chunk_count} "
            f"empty/whitespace chunks, {yielded_count} embeddings yielded"
        )

        # Defensive post-condition: if we partitioned non-empty chunks but
        # produced zero embeddings, something silently dropped output. Fail
        # the pipeline so the task isn't marked COMPLETED on bad state.
        if chunk_count > empty_chunk_count and yielded_count == 0:
            raise RuntimeError(
                f"Embedding generation produced 0 vectors from "
                f"{chunk_count - empty_chunk_count} non-empty chunks for "
                f"{file_location}"
            )

    def _safe_update_chunks_processed(self, pipeline_id: int, chunk_count: int):
        """Update the chunk-progress counter, logging (not raising) on failure."""
        try:
            self.pipeline_tracking.update_chunks_processed(
                pipeline_id=pipeline_id, chunks_count=chunk_count
            )
        except Exception as e:
            logging.error(f"Failed to update embeddings generated: {str(e)}")

    def _generate_embeddings_for_finetuning_chunks(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_iter,
        label: str,
    ):
        """Embed an iterator of pre-built fine-tuning chunks in batches.

        Shared by the Markdown and PDF fine-tuning paths. Embedding failures
        re-raise so the surrounding pipeline marks the document FAILED rather
        than silently completing with missing/partial embeddings.
        """
        yielded_count = 0
        chunk_count = 0
        empty_chunk_count = 0
        batch_texts = []

        for chunk_text in chunk_iter:
            chunk_count += 1
            if chunk_text.strip():
                batch_texts.append(chunk_text)

                if len(batch_texts) >= self.batch_size:
                    try:
                        rows = self._embed_rows(batch_texts)
                    except Exception as e:
                        logging.error(
                            f"Failed to generate embeddings for batch "
                            f"ending at chunk {chunk_count} in file "
                            f"{file_location}: {str(e)}"
                        )
                        raise
                    for text, vec in rows:
                        yielded_count += 1
                        yield text, vec
                    batch_texts = []
                    self._safe_update_chunks_processed(pipeline_id, chunk_count)
            else:
                empty_chunk_count += 1

        if batch_texts:
            try:
                rows = self._embed_rows(batch_texts)
            except Exception as e:
                logging.error(
                    f"Failed to generate embeddings for final batch "
                    f"in file {file_location}: {str(e)}"
                )
                raise
            for text, vec in rows:
                yielded_count += 1
                yield text, vec

        self._safe_update_chunks_processed(pipeline_id, chunk_count)

        logging.info(
            f"Finished generating embeddings for {label} "
            f"{file_location}: {chunk_count} total chunks, "
            f"{empty_chunk_count} empty/whitespace chunks, "
            f"{yielded_count} embeddings yielded"
        )

        # Defensive post-condition: non-empty chunks that produced zero
        # embeddings mean output was silently dropped -- fail the pipeline so
        # the task isn't marked COMPLETED on bad state.
        if chunk_count > empty_chunk_count and yielded_count == 0:
            raise RuntimeError(
                f"Embedding generation produced 0 vectors from "
                f"{chunk_count - empty_chunk_count} non-empty chunks for "
                f"{file_location}"
            )

    def _generate_embeddings_for_markdown_finetuning(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_args=None,
    ):
        return self._generate_embeddings_for_finetuning_chunks(
            pipeline_id,
            file_location,
            chunk_markdown_whole_file(file_location, chunk_args,
                                      max_tokens=self.embed_token_budget),
            label="markdown fine-tuning",
        )

    def _generate_embeddings_for_pdf_finetuning(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_args=None,
    ):
        return self._generate_embeddings_for_finetuning_chunks(
            pipeline_id,
            file_location,
            chunk_pdf_whole_file(file_location, chunk_args,
                                 max_tokens=self.embed_token_budget),
            label="PDF fine-tuning",
        )


    @meko_observe(
        name="Generate Embeddings for PDF Files / EmbeddingsGenerator",
        as_type="embedding",
    )
    def _generate_embeddings_for_pdf_files(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_args=None
    ):
        """Generate embeddings for PDF files."""
        yielded_count = 0
        chunk_count = 0
        batch_texts = []

        for chunk_doc in self.pdf_processor.process_pdf_data(file_location):
            chunk_count += 1
            batch_texts.append(chunk_doc.page_content)

            if len(batch_texts) >= self.batch_size:
                rows = self._embed_rows(batch_texts)
                for text, vec in rows:
                    yielded_count += 1
                    yield text, vec
                batch_texts = []

                try:
                    self.pipeline_tracking.update_chunks_processed(
                        pipeline_id=pipeline_id, chunks_count=chunk_count
                    )
                except Exception as e:
                    logging.error(
                        f"Failed to update embeddings generated: {str(e)}"
                    )

        if batch_texts:
            rows = self._embed_rows(batch_texts)
            for text, vec in rows:
                yielded_count += 1
                yield text, vec

        try:
            self.pipeline_tracking.update_chunks_processed(
                pipeline_id=pipeline_id, chunks_count=chunk_count
            )
        except Exception as e:
            logging.error(f"Failed to update embeddings generated: {str(e)}")

        logging.info(
            f"Finished generating embeddings for {file_location}: "
            f"{chunk_count} total chunks, {yielded_count} embeddings yielded"
        )

        if chunk_count > 0 and yielded_count == 0:
            raise RuntimeError(
                f"Embedding generation produced 0 vectors from "
                f"{chunk_count} chunks for {file_location}"
            )

    @meko_observe(
        name="Generate Embeddings for HTML Files / EmbeddingsGenerator",
        as_type="embedding",
    )
    def _generate_embeddings_for_html_file(
        self,
        pipeline_id: int,
        file_location: str,
        chunk_args=None
    ):
        """Generate embeddings for HTML files using structure-aware partitioning."""
        yielded_count = 0
        chunk_count = 0
        batch_texts = []

        for chunk_doc in self.html_processor.process_html_data(
            file_location, chunk_args or {}
        ):
            chunk_count += 1
            batch_texts.append(chunk_doc.page_content)

            if len(batch_texts) >= self.batch_size:
                rows = self._embed_rows(batch_texts)
                for text, vec in rows:
                    yielded_count += 1
                    yield text, vec
                batch_texts = []

                try:
                    self.pipeline_tracking.update_chunks_processed(
                        pipeline_id=pipeline_id, chunks_count=chunk_count
                    )
                except Exception as e:
                    logging.error(
                        f"Failed to update embeddings generated: {str(e)}"
                    )

        if batch_texts:
            rows = self._embed_rows(batch_texts)
            for text, vec in rows:
                yielded_count += 1
                yield text, vec

        try:
            self.pipeline_tracking.update_chunks_processed(
                pipeline_id=pipeline_id, chunks_count=chunk_count
            )
        except Exception as e:
            logging.error(f"Failed to update embeddings generated: {str(e)}")

        logging.info(
            f"Finished generating embeddings for {file_location}: "
            f"{chunk_count} total chunks, {yielded_count} embeddings yielded"
        )

        if chunk_count > 0 and yielded_count == 0:
            raise RuntimeError(
                f"Embedding generation produced 0 vectors from "
                f"{chunk_count} chunks for {file_location}"
            )

    @meko_observe(
        name="Generate Embeddings for Video Files / EmbeddingsGenerator",
        as_type="embedding",
    )
    def _generate_embeddings_for_video_files(self, file_location: str, chunk_args=None):
        """Generate embeddings for video files."""
        pass

    @meko_observe(name="Generate Embeddings / EmbeddingsGenerator", as_type="chain")
    def generate_embeddings(self, pipeline_id: int, file_location: str, chunk_args=None):
        """
        Generator that yields (chunk_text, embedding_vector) tuples.

        Args:
            file_location (str): Path to the file (local or s3://...).
            chunk_args (dict, optional): Arguments for chunking. Default splitter settings if None.

        Yields:
            Tuple[str, list[float]]: (chunk_text, embedding_vector)

        Raises:
            ValueError: If the file type is not supported.
        """
        if chunk_args is None:
            chunk_args = {}

        logging.info(
            f"Generating embedding using model: {self.embedding_model} "
            f"for file: {file_location}"
        )

        if file_location.startswith(("http://", "https://")):
            return self._generate_embeddings_for_html_file(
                pipeline_id, file_location, chunk_args
            )

        file_type, _ = mimetypes.guess_type(file_location)
        
        if is_markdown_finetuning_enabled(file_type):
            return self._generate_embeddings_for_markdown_finetuning(
                pipeline_id, file_location, chunk_args
            )

        if is_pdf_finetuning_enabled(file_type):
            return self._generate_embeddings_for_pdf_finetuning(
                pipeline_id, file_location, chunk_args
            )

        if file_type in (
            'text/plain',
            'application/json',
            'text/markdown',
            'text/csv',
            'text/xml',
        ):
            return self._generate_embeddings_for_text_files(
                pipeline_id, file_location, chunk_args
            )
        elif file_type == 'text/html':
            return self._generate_embeddings_for_html_file(
                pipeline_id, file_location, chunk_args
            )
        elif file_type == 'application/pdf':
            return self._generate_embeddings_for_pdf_files(
                pipeline_id, file_location, chunk_args
            )
        elif file_type == 'video/mp4':
            return self._generate_embeddings_for_video_files(
                file_location, chunk_args
            )
        else:
            raise ValueError(f"Unsupported file type: {file_type}")

    @meko_observe(name="Generate User Prompt Embeddings / EmbeddingsGenerator", as_type="embedding")
    def generate_user_prompt_embeddings(self, user_prompt: str) -> list[float]:
        """Generate embeddings for user prompt."""

        return self.embedder.embed_query(user_prompt)
