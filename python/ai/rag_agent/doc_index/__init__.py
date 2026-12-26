"""Document-level search index for knowledge bases, built one document at a time as it is uploaded.

doc_features reads one document; indexer stores what the search needs for it. Both run inside the
worker's normal upload task (rag_pipeline.rag_handler), when KB_DOC_INDEX_ENABLED is set.
search_config picks the profile: general by default, erag_eval (ERAG_EVAL_ENABLED=true) to index
exactly as in the EnterpriseRAG-Bench runs.
"""
