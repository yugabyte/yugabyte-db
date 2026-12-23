from embeddings import EmbeddingsGenerator
from embeddings.embed import embed_concurrency_from_env
from db import YugabyteDBVectorStore, PipelineTracking, PipelineStatus
from source_location_crawlers import S3BucketCrawler
from observability import meko_observe
from doc_index import indexer as doc_indexer
import logging


class RagPipelineHandler:
    """
    Orchestrates the RAG pipeline by integrating document ingestion, embedding, and storage
    into YugabyteDB vector store.
    """
    def __init__(self,
                 table_name='pg_rag_default_store',
                 vector_dimension=1536,
                 pipeline_config=None,
                 embed_function=None):
        """
        Args:
            db_connection_string (str): YugabyteDB connection string.
            table_name (str): Name of the vector store table.
            vector_dimension (int): The dimensions of the embeddings.
            pipeline_config (dict, optional): Configuration for the pipeline.
            embed_function (callable, optional): Function to generate
                embeddings (defaults to global).
        """
        self.logger = logging.getLogger(__name__)
        self.vector_store = YugabyteDBVectorStore()
        self.pipeline_tracking = PipelineTracking()
        self.doc_index_writer = None

    @meko_observe(name="Ingest Document / RagPipelineHandler", as_type="chain", capture_input=False)
    def _ingest_document(
        self,
        pipeline_id,
        source_id,
        document_id,
        document_uri,
        table_name,
        schema_name=None,
        metadata=None,
        chunk_kwargs=None,
        embedding_model_params=None,
        ai_provider=None,
        tenant_id=None,
        lease_check=None
    ):
        """
        Runs the pipeline: splits document, creates embeddings, and stores in YugabyteDB.

        Args:
            document_uri (str): Document URI to process.
            schema_name (str, optional): Schema the backing vector table lives in.
                If None, the vector store falls back to its constructor default
                (currently 'public').
            metadata (dict, optional): Additional metadata to store.
            document_id (int, optional): document identifier of the file to be ingested.
            chunk_kwargs (dict, optional): Additional arguments for text chunking (e.g. chunk_size).
            tenant_id (UUID/str, optional): Tenant identifier propagated to the
                vector store row. Falls back to the all-zero UUID default when
                not provided.
        """

        self.logger.debug(f"Ingesting document: {document_uri} with chunk_kwargs: {chunk_kwargs}")

        # nikhil-todo: make embedding_model configurable.
        embedding_model = embedding_model_params.get('model')
        if not embedding_model:
            self.logger.error(
                f"Embedding model not found in embedding_model_params: "
                f"{embedding_model_params}"
            )
            raise ValueError(
                f"Embedding model not found in embedding_model_params: "
                f"{embedding_model_params}"
            )

        embedding_dimension = embedding_model_params.get('dimensions')
        if not embedding_dimension:
            self.logger.error(
                f"Embedding dimension not found in embedding_model_params: "
                f"{embedding_model_params}"
            )
            raise ValueError(
                f"Embedding dimension not found in embedding_model_params: "
                f"{embedding_model_params}"
            )

        embedder = EmbeddingsGenerator(
            embedding_model=embedding_model,
            embedding_model_params=embedding_model_params,
            ai_provider=ai_provider,
            embed_concurrency=embed_concurrency_from_env(),
        )
        # 1. Process file and Generate embeddings
        embedding_iterator = embedder.generate_embeddings(
            pipeline_id=pipeline_id, file_location=document_uri, chunk_args=chunk_kwargs)

        # 2. Insert into vector store
        self.logger.debug(
            f"Inserting embeddings into vector store for document: {document_uri} "
            f"target=({schema_name or 'public'}.{table_name})"
        )
        self.vector_store.insert_embeddings(
            document_id=document_id,
            table_name=table_name,
            schema=schema_name,
            embedding_iterator=embedding_iterator,
            metadata=metadata or {},
            pipeline_id=pipeline_id,
            tenant_id=tenant_id,
            lease_check=lease_check
        )

        # 3. Document-level search index (KB_DOC_INDEX_ENABLED): the same document, indexed
        # on its own for the document-level search. A failure fails the task, like a failure
        # above, and the queue retries the document.
        if doc_indexer.enabled() and tenant_id is not None:
            if self.doc_index_writer is None:
                self.doc_index_writer = doc_indexer.DocIndexWriter()
            self.doc_index_writer.index_document(
                tenant_id=tenant_id,
                document_id=document_id,
                document_uri=document_uri,
                lease_check=lease_check,
                metadata=metadata or {},
            )
        return True

    @meko_observe(
        name="Start Processing / RagPipelineHandler",
        as_type="agent",
        capture_input=False,
    )
    def start_processing(
        self,
        source_id,
        document_id,
        document_uri,
        table_name,
        schema_name=None,
        metadata=None,
        chunk_kwargs=None,
        embedding_model_params=None,
        ai_provider=None,
        tenant_id=None,
        lease_check=None
    ):
        """
        Starts the processing of the document.

        lease_check: optional callable that returns False once the task's
        lease is lost; the vector store then stops before its next commit.
        """
        pipeline_id = None
        try:
            self.logger.info(f"Starting processing of document: {document_uri}")
            pipeline_id = self.pipeline_tracking.insert_pipeline_details(
                document_id=document_id,
                document_name=document_uri,
                pipeline_status=PipelineStatus.PROCESSING.value
            )
            self._ingest_document(
                source_id=source_id,
                document_id=document_id,
                pipeline_id=pipeline_id,
                document_uri=document_uri,
                table_name=table_name,
                schema_name=schema_name,
                metadata=metadata,
                chunk_kwargs=chunk_kwargs,
                embedding_model_params=embedding_model_params,
                ai_provider=ai_provider,
                tenant_id=tenant_id,
                lease_check=lease_check
            )
            # No CREATE INDEX here: whoever creates the chunk table owns its
            # vector index (init_vector_index builds idx_<name>_embeddings with
            # the table; Meko's migrations build knowledge_bases_embeddings_idx).
            # Run per document, the DDL raced between workers and failed
            # documents whose chunks were already inserted, and on Meko's table
            # it added a second HNSW index under a different name.
            self.logger.info(f"Processing of document: {document_uri} completed")

            # mark_pipeline_completed also sets completed_at, which the ingest
            # duration (completed_at - last_started_at) and the "last indexed"
            # time of a document are read from.
            self.pipeline_tracking.mark_pipeline_completed(pipeline_id)
            return True
        except Exception as e:
            self.logger.error(f"Error during RAG pipeline processing: {str(e)}")
            if pipeline_id is not None:
                # No completed_at on failure: readers take a non-NULL
                # completed_at to mean the document was indexed then.
                self.pipeline_tracking.update_pipeline_status(
                    pipeline_id=pipeline_id,
                    pipeline_status=PipelineStatus.FAILED.value)
                self.pipeline_tracking.record_pipeline_error(
                    pipeline_id=pipeline_id, error_message=str(e))
            raise
