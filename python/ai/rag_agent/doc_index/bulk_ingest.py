#!/usr/bin/env python3
"""Bulk-load a corpus of JSON documents into the document-level index.

Per document: split the body into chunks, put a short header on every chunk, and embed the chunks
with BAAI/bge-m3 (1,024-d dense vectors plus learned-sparse keyword weights) through the embedding
service (agentic-cloud, meko/kb_search_models).

Writes:
  - chunk text and vectors to the chunk table and one row per document to the facet table
    (created by Meko's data migration 000009_kb_doc_search)
  - to --out-dir: head/body document vectors, a three-field BM25F index, a learned-sparse index and
    a link graph, the files meko-mcp-server reads (src/kb_doc_index.py)

Modes, all resumable shard by shard:
  - local         : embed on the local embedding service and write the database and index files
  - embed-only    : embed only, saving compressed shards for another machine to load
  - consume-inbox : load shards produced by embed-only on another machine
  - finalize      : assemble the keyword indexes and the link graph once every shard is done

This is a batch tool, run by hand from the rag_agent directory:
    python -m doc_index.bulk_ingest --mode local --datapack-id <uuid> --source-dir <corpus> --out-dir <index dir>
It does not go through the work queue: the keyword indexes and the link graph are built over the
whole corpus at once, so a document uploaded later is not added to them.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import fcntl
import gzip
import io
import json
import math
import os
import queue
import re
import sys
import threading
import time
import urllib.request
import uuid
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
import psycopg
import scipy.sparse as sp

from doc_index.doc_features import prepare_doc

EMBED_MODEL = "BAAI/bge-m3"
EMBED_DIM = 1024

_TABLE_NAME_RE = re.compile(r"^[a-z_][a-z0-9_]*\.[a-z_][a-z0-9_]*$")


def _table_from_env(var: str, default: str) -> str:
    """A schema-qualified table name from the environment. It is put into SQL text, so only plain
    lower-case identifiers are accepted."""
    name = os.getenv(var, "").strip() or default
    if not _TABLE_NAME_RE.match(name):
        raise SystemExit(f"{var}={name!r} is not a schema.table name")
    return name


CHUNK_TABLE = _table_from_env("KB_DOC_CHUNK_TABLE", "datapacks.kb_doc_chunks")
FACET_TABLE = _table_from_env("KB_DOC_FACET_TABLE", "datapacks.kb_doc_facets")


def log(msg: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} {msg}", flush=True)


def load_or_create_manifest(source_dir: Path, out_dir: Path, datapack_id: str) -> List[List[str]]:
    manifest_path = out_dir / "manifest.json"
    if manifest_path.exists():
        return json.loads(manifest_path.read_text())
    log("Building deterministic manifest from uuid_index.json ...")
    uuid_idx = json.loads((source_dir / "uuid_index.json").read_text())
    manifest: List[List[str]] = []
    doc_ids: Dict[str, str] = {}
    dsid_to_doc_id: Dict[str, str] = {}
    for dsid in sorted(uuid_idx.keys()):
        doc_uuid = str(uuid.uuid5(uuid.NAMESPACE_URL, f"meko-erb-512k-v2:{datapack_id}:{dsid}"))
        manifest.append([dsid, doc_uuid, uuid_idx[dsid]])
        doc_ids[doc_uuid] = dsid
        dsid_to_doc_id[dsid] = doc_uuid
    out_dir.mkdir(parents=True, exist_ok=True)
    tmp = manifest_path.with_suffix(".tmp")
    tmp.write_text(json.dumps(manifest))
    tmp.replace(manifest_path)
    (out_dir / "doc_ids.json").write_text(json.dumps(doc_ids))
    (out_dir / "dsid_to_doc_id.json").write_text(json.dumps(dsid_to_doc_id))
    log(f"Manifest saved: {len(manifest):,} documents")
    return manifest


def embed_shard_gpu(embed_url: str, texts: List[str], doc_chunk_counts: List[int], timeout_s: float = 240.0) -> dict:
    payload = json.dumps({
        "texts": texts,
        "doc_chunk_counts": doc_chunk_counts,
        "max_length": 512,
        "sparse_top_k": 80,
    }).encode("utf-8")
    last_err: Optional[Exception] = None
    for attempt in range(6):
        try:
            req = urllib.request.Request(
                embed_url, data=payload, headers={"Content-Type": "application/json"}, method="POST"
            )
            with urllib.request.urlopen(req, timeout=timeout_s) as resp:
                raw = resp.read()
            npz = np.load(io.BytesIO(raw))
            res = {
                "chunk_vecs_f16": npz["chunk_vecs_f16"],
                "sp_indptr": npz["sp_indptr"],
                "sp_tids": npz["sp_tids"],
                "sp_wts_f16": npz["sp_wts_f16"],
            }
            if res["chunk_vecs_f16"].shape != (len(texts), EMBED_DIM):
                raise RuntimeError(f"Embed shape mismatch: {res['chunk_vecs_f16'].shape} vs {(len(texts), EMBED_DIM)}")
            return res
        except Exception as e:
            last_err = e
            log(f"GPU embed retry {attempt + 1}: {str(e)[:140]}")
            time.sleep(2.0 * (attempt + 1))
    raise RuntimeError(f"GPU embed failed after retries: {last_err}")


def write_shard_db_and_artifacts(
    dsn: str,
    datapack_id: str,
    shard_id: int,
    prepared: List[dict],
    emb_res: dict,
    out_dir: Path,
    scratch_dir: Path,
    dense_head_mmap: np.memmap,
    dense_body_mmap: np.memmap,
    mmap_lock_path: Path,
) -> Tuple[int, float]:
    t0 = time.perf_counter()
    chunk_vecs_f16: np.ndarray = emb_res["chunk_vecs_f16"]
    n_total_chunks = sum(len(d["chunks"]) for d in prepared)
    assert chunk_vecs_f16.shape == (n_total_chunks, EMBED_DIM), (
        f"shard {shard_id}: chunk count mismatch {chunk_vecs_f16.shape} vs {n_total_chunks}"
    )

    # Fast float16 -> pgvector text formatting (4 decimals is lossless for float16 unit vectors)
    vecs_f32 = chunk_vecs_f16.astype(np.float32)
    fmt = "{:.4f}".format
    vec_lits = ["[" + ",".join(map(fmt, row)) + "]" for row in vecs_f32.tolist()]

    n_docs = len(prepared)
    head_mat = np.empty((n_docs, EMBED_DIM), dtype=np.float16)
    body_mat = np.empty((n_docs, EMBED_DIM), dtype=np.float16)

    kb_rows = []
    facet_rows = []
    doc_uuids = []
    v_pos = 0
    for d_i, d in enumerate(prepared):
        n_ch = len(d["chunks"])
        doc_uuids.append(d["doc_uuid"])
        c0 = vecs_f32[v_pos]
        head_mat[d_i] = chunk_vecs_f16[v_pos]
        if n_ch == 1:
            body_mat[d_i] = chunk_vecs_f16[v_pos]
        else:
            b_mean = vecs_f32[v_pos + 1 : v_pos + n_ch].mean(axis=0)
            bn = float(np.linalg.norm(b_mean))
            body_mat[d_i] = (b_mean / bn if bn > 0 else c0).astype(np.float16)

        facet_rows.append((
            datapack_id,
            d["doc_uuid"],
            d["dsid"],
            d["source_type"],
            d["rel_path"],
            d["folder_prefix"],
            d["title"],
            d["author"],
            d["doc_date"],
            d["customer_org"],
            d["issue_ids"],
        ))
        for c_uuid, c_idx, c_text, meta_json in d["chunks"]:
            kb_rows.append((
                datapack_id,
                c_uuid,
                c_text,
                vec_lits[v_pos],
                d["doc_uuid"],
                c_idx,
                meta_json,
            ))
            v_pos += 1

    # Write 2-vector FP16 doc-cards under cross-process flock
    start_idx = prepared[0]["idx"]
    end_idx = prepared[-1]["idx"] + 1
    with open(mmap_lock_path, "a+") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        dense_head_mmap[start_idx:end_idx] = head_mat
        dense_body_mmap[start_idx:end_idx] = body_mat
        dense_head_mmap.flush()
        dense_body_mmap.flush()
        fcntl.flock(lf.fileno(), fcntl.LOCK_UN)

    # Save disposable intermediate BM25, BGE-M3 sparse, and KB-Graph shards on NVMe scratch
    bm25_dir = scratch_dir / "bm25_shards"
    sp_dir = scratch_dir / "sparse_shards"
    gr_dir = scratch_dir / "graph_shards"
    bm25_dir.mkdir(parents=True, exist_ok=True)
    sp_dir.mkdir(parents=True, exist_ok=True)
    gr_dir.mkdir(parents=True, exist_ok=True)

    bm25_tmp = bm25_dir / f"shard_{shard_id:04d}.json.gz.tmp"
    with gzip.open(bm25_tmp, "wt", encoding="utf-8", compresslevel=1) as gz:
        json.dump([[d["idx"], d["dsid"], d["sha"], d["dl"], d["tf"]] for d in prepared], gz, separators=(",", ":"))
    bm25_tmp.replace(bm25_dir / f"shard_{shard_id:04d}.json.gz")

    sp_tmp = sp_dir / f"shard_{shard_id:04d}.npz.tmp"
    np.savez(
        sp_tmp,
        doc_indices=np.asarray([d["idx"] for d in prepared], dtype=np.int32),
        sp_indptr=emb_res["sp_indptr"],
        sp_tids=emb_res["sp_tids"],
        sp_wts_f16=emb_res["sp_wts_f16"],
    )
    (sp_dir / f"shard_{shard_id:04d}.npz.tmp.npz").replace(sp_dir / f"shard_{shard_id:04d}.npz")

    gr_tmp = gr_dir / f"shard_{shard_id:04d}.json.gz.tmp"
    with gzip.open(gr_tmp, "wt", encoding="utf-8", compresslevel=1) as gz:
        json.dump([[d["idx"], d["g_feats"]] for d in prepared], gz, separators=(",", ":"))
    gr_tmp.replace(gr_dir / f"shard_{shard_id:04d}.json.gz")

    # Fast idempotent COPY into isolated YugabyteDB eval tables
    for attempt in range(5):
        try:
            with psycopg.connect(dsn, autocommit=False) as conn:
                with conn.cursor() as cur:
                    if attempt > 0:
                        cur.execute(
                            f"DELETE FROM {CHUNK_TABLE} WHERE tenant_id = %s::uuid AND document_id = ANY(%s::uuid[])",
                            (datapack_id, doc_uuids),
                        )
                        cur.execute(
                            f"DELETE FROM {FACET_TABLE} WHERE tenant_id = %s::uuid AND document_id = ANY(%s::uuid[])",
                            (datapack_id, doc_uuids),
                        )
                    with cur.copy(
                        f"COPY {CHUNK_TABLE} "
                        "(tenant_id, id, chunk_text, embeddings, document_id, chunk_index, metadata_filters) FROM STDIN"
                    ) as cp:
                        for row in kb_rows:
                            cp.write_row(row)
                    with cur.copy(
                        f"COPY {FACET_TABLE} "
                        "(tenant_id, document_id, dsid, connector, rel_path, folder_prefix, title, author, doc_date, customer_org, issue_ids) FROM STDIN"
                    ) as cp:
                        for row in facet_rows:
                            cp.write_row(row)
                conn.commit()
            break
        except Exception as e:
            if attempt == 4:
                raise
            log(f"shard {shard_id:04d} DB COPY retry {attempt + 1}: {str(e)[:150]}")
            time.sleep(2.0 * (attempt + 1))

    done_dir = out_dir / "done_shards"
    done_dir.mkdir(parents=True, exist_ok=True)
    (done_dir / f"shard_{shard_id:04d}.ok").write_text(
        json.dumps({"docs": n_docs, "chunks": len(kb_rows), "embed_model": EMBED_MODEL, "dim": EMBED_DIM, "ts": time.time()})
    )
    return len(kb_rows), time.perf_counter() - t0


def build_final_artifacts(out_dir: Path, scratch_dir: Path, n_docs: int, n_shards: int) -> None:
    t0 = time.perf_counter()
    # 1. Assemble 3-field BM25F CSR mmap
    log(f"=== [Finalize 1/3] Assembling 3-field BM25F mmap ({n_docs:,} docs, {n_shards} shards) ===")
    bm25_dir = scratch_dir / "bm25_shards"
    doc_lens = np.zeros(n_docs, dtype=np.float32)
    df: Dict[str, int] = collections.defaultdict(int)
    sha_to_dsids: Dict[str, List[str]] = collections.defaultdict(list)
    total_nnz = 0
    for s in range(n_shards):
        with gzip.open(bm25_dir / f"shard_{s:04d}.json.gz", "rt", encoding="utf-8") as gz:
            rows = json.load(gz)
        for doc_idx, dsid, sha, dl, tf in rows:
            doc_lens[doc_idx] = float(dl)
            sha_to_dsids[sha].append(dsid)
            total_nnz += len(tf)
            for term in tf.keys():
                df[term] += 1
        if (s + 1) % 100 == 0 or s + 1 == n_shards:
            log(f"  BM25F pass 1: {s + 1}/{n_shards} · vocab={len(df):,} · nnz={total_nnz:,}")

    twins = {sha: ds for sha, ds in sha_to_dsids.items() if len(ds) > 1}
    (out_dir / "twins.json").write_text(json.dumps(twins))

    terms = sorted(df.keys())
    vocab = {t: i for i, t in enumerate(terms)}
    n_terms = len(terms)
    term_idf = np.zeros(n_terms, dtype=np.float32)
    term_indptr = np.zeros(n_terms + 1, dtype=np.int64)
    offset = 0
    for tid, t in enumerate(terms):
        d = df[t]
        term_idf[tid] = math.log((n_docs - d + 0.5) / (d + 0.5) + 1.0)
        term_indptr[tid] = offset
        offset += d
    term_indptr[n_terms] = offset

    post_docs = np.lib.format.open_memmap(out_dir / "bm25_post_docs.npy", mode="w+", dtype=np.int32, shape=(total_nnz,))
    post_tfs = np.lib.format.open_memmap(out_dir / "bm25_post_tfs.npy", mode="w+", dtype=np.float16, shape=(total_nnz,))
    write_pos = term_indptr[:-1].copy()
    for s in range(n_shards):
        with gzip.open(bm25_dir / f"shard_{s:04d}.json.gz", "rt", encoding="utf-8") as gz:
            rows = json.load(gz)
        for doc_idx, _dsid, _sha, _dl, tf in rows:
            for term, w_tf in tf.items():
                tid = vocab[term]
                pos = int(write_pos[tid])
                post_docs[pos] = doc_idx
                post_tfs[pos] = w_tf
                write_pos[tid] = pos + 1
        if (s + 1) % 100 == 0 or s + 1 == n_shards:
            log(f"  BM25F pass 2: {s + 1}/{n_shards} scattered")
    post_docs.flush()
    post_tfs.flush()
    np.save(out_dir / "bm25_doc_lens.npy", doc_lens)
    np.save(out_dir / "bm25_term_idf.npy", term_idf)
    np.save(out_dir / "bm25_term_indptr.npy", term_indptr)
    (out_dir / "bm25_vocab.json").write_text(json.dumps(vocab))
    log(f"  BM25F done in {time.perf_counter() - t0:.1f}s")

    # 2. Assemble the BGE-M3 learned-sparse index, inverted by token (250,002-token vocabulary)
    t_sp = time.perf_counter()
    log("=== [Finalize 2/3] Assembling BGE-M3 Learned-Sparse inverted mmap ===")
    sp_dir = scratch_dir / "sparse_shards"
    VOCAB_N = 250002
    tok_df = np.zeros(VOCAB_N, dtype=np.int64)
    sp_nnz = 0
    for s in range(n_shards):
        z = np.load(sp_dir / f"shard_{s:04d}.npz")
        tids = z["sp_tids"]
        sp_nnz += int(tids.size)
        np.add.at(tok_df, tids, 1)
    sp_indptr = np.zeros(VOCAB_N + 1, dtype=np.int64)
    np.cumsum(tok_df, out=sp_indptr[1:])
    sp_post_docs = np.lib.format.open_memmap(out_dir / "bge_sp_docs.npy", mode="w+", dtype=np.int32, shape=(sp_nnz,))
    sp_post_wts = np.lib.format.open_memmap(out_dir / "bge_sp_wts.npy", mode="w+", dtype=np.float16, shape=(sp_nnz,))
    sp_wpos = sp_indptr[:-1].copy()
    for s in range(n_shards):
        z = np.load(sp_dir / f"shard_{s:04d}.npz")
        d_idxs = z["doc_indices"]
        indp = z["sp_indptr"]
        tids = z["sp_tids"]
        wts = z["sp_wts_f16"]
        for i, doc_idx in enumerate(d_idxs):
            p0, p1 = int(indp[i]), int(indp[i + 1])
            for k in range(p0, p1):
                tid = int(tids[k])
                pos = int(sp_wpos[tid])
                sp_post_docs[pos] = int(doc_idx)
                sp_post_wts[pos] = wts[k]
                sp_wpos[tid] = pos + 1
    sp_post_docs.flush()
    sp_post_wts.flush()
    np.save(out_dir / "bge_sp_indptr.npy", sp_indptr)
    log(f"  BGE-M3 sparse done in {time.perf_counter() - t_sp:.1f}s · nnz={sp_nnz:,}")

    # 3. Assemble Zero-LLM Enterprise KB-Graph (top-15 selective feature neighbors)
    t_gr = time.perf_counter()
    log("=== [Finalize 3/3] Assembling Zero-LLM Enterprise KB-Graph (kb_graph.npz) ===")
    gr_dir = scratch_dir / "graph_shards"
    feat_to_docs: Dict[str, List[int]] = collections.defaultdict(list)
    for s in range(n_shards):
        with gzip.open(gr_dir / f"shard_{s:04d}.json.gz", "rt", encoding="utf-8") as gz:
            rows = json.load(gz)
        for doc_idx, g_feats in rows:
            for f in g_feats:
                feat_to_docs[f].append(int(doc_idx))

    # Keep only selective features (shared by 2 to 60 documents) so the graph stays sparse.
    weight_map = {"subj:": 3.5, "id:": 3.0, "org:": 2.2, "dir:": 1.0}
    adj: List[Dict[int, float]] = [dict() for _ in range(n_docs)]
    kept_feats = 0
    for f, dlist in feat_to_docs.items():
        df_f = len(dlist)
        if df_f < 2 or df_f > 60:
            continue
        kept_feats += 1
        base_w = 1.0
        for pfx, w in weight_map.items():
            if f.startswith(pfx):
                base_w = w
                break
        w_eff = base_w / math.log2(df_f + 1.0)
        for i in range(df_f):
            u = dlist[i]
            au = adj[u]
            for j in range(df_f):
                if i == j:
                    continue
                v = dlist[j]
                au[v] = au.get(v, 0.0) + w_eff

    rows_g: List[int] = []
    cols_g: List[int] = []
    vals_g: List[float] = []
    for u, nbrs in enumerate(adj):
        if not nbrs:
            continue
        top_n = sorted(nbrs.items(), key=lambda kv: -kv[1])[:15]
        s_w = sum(w for _, w in top_n) or 1.0
        for v, w in top_n:
            rows_g.append(u)
            cols_g.append(v)
            vals_g.append(w / s_w)
    A = sp.csr_matrix(
        (np.asarray(vals_g, dtype=np.float32), (np.asarray(rows_g, dtype=np.int32), np.asarray(cols_g, dtype=np.int32))),
        shape=(n_docs, n_docs),
    )
    sp.save_npz(out_dir / "kb_graph.npz", A)
    log(f"  KB-Graph done in {time.perf_counter() - t_gr:.1f}s · selective_feats={kept_feats:,} · edges={A.nnz:,}")

    (out_dir / "meta.json").write_text(json.dumps({
        "n_docs": n_docs,
        "n_terms": n_terms,
        "total_nnz": total_nnz,
        "bge_sp_nnz": sp_nnz,
        "graph_edges": int(A.nnz),
        "avg_dl": float(doc_lens.mean()) if n_docs else 1.0,
        "embed_model": EMBED_MODEL,
        "embed_dim": EMBED_DIM,
        "doc_card_version": 2,
        "built_at": time.strftime("%Y-%m-%d %H:%M:%S"),
    }, indent=2))
    log(f"=== ALL FINAL MMAP ARTIFACTS COMPLETE in {(time.perf_counter() - t0)/60:.1f}m ===")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", required=True, choices=["local", "embed-only", "consume-inbox", "finalize"])
    ap.add_argument("--datapack-id", required=True)
    ap.add_argument("--source-dir", required=True, help="corpus folder that holds sources/")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--scratch-dir", default="scratch/ingest")
    ap.add_argument("--embed-out-dir", default="scratch/embedded_shards")
    ap.add_argument("--inbox-dir", default="scratch/inbox_shards")
    ap.add_argument("--db-dsn", default=os.getenv("KB_INGEST_DB_DSN", ""), help="libpq connection string; or set KB_INGEST_DB_DSN")
    ap.add_argument("--embed-url", default=os.getenv("KB_DOC_EMBED_URL", "http://127.0.0.1:8766/embed_shard_bin"),
                    help="the embedding service's /embed_shard_bin; or set KB_DOC_EMBED_URL")
    ap.add_argument("--shard-size", type=int, default=1000)
    ap.add_argument("--chunk-size", type=int, default=1500)
    ap.add_argument("--chunk-overlap", type=int, default=150)
    ap.add_argument("--start-shard", type=int, default=0)
    ap.add_argument("--end-shard", type=int, default=0, help="exclusive; 0 = all")
    ap.add_argument("--db-writers", type=int, default=2)
    a = ap.parse_args()

    source_dir = Path(a.source_dir)
    sources_root = source_dir / "sources"
    out_dir = Path(a.out_dir)
    scratch_dir = Path(a.scratch_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    scratch_dir.mkdir(parents=True, exist_ok=True)

    manifest = load_or_create_manifest(source_dir, out_dir, a.datapack_id)
    n_docs = len(manifest)
    n_shards = (n_docs + a.shard_size - 1) // a.shard_size
    end_shard = a.end_shard if a.end_shard > 0 else n_shards

    if a.mode == "finalize":
        done_count = len(list((out_dir / "done_shards").glob("shard_*.ok")))
        if done_count < n_shards:
            log(f"ERROR: only {done_count}/{n_shards} shards are done")
            return 1
        build_final_artifacts(out_dir, scratch_dir, n_docs, n_shards)
        return 0

    if a.mode == "embed-only":
        eout = Path(a.embed_out_dir)
        eout.mkdir(parents=True, exist_ok=True)
        todo = [s for s in range(a.start_shard, end_shard) if not (eout / f"shard_{s:04d}.npz.gz").exists()]
        log(f"[embed-only] shards [{a.start_shard}, {end_shard}) · todo={len(todo)}/{end_shard - a.start_shard}")
        started = time.perf_counter()
        prep_q: queue.Queue = queue.Queue(maxsize=3)
        fatal: List[BaseException] = []

        def prep_w():
            try:
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    for s in todo:
                        if fatal:
                            break
                        lo, hi = s * a.shard_size, min((s + 1) * a.shard_size, n_docs)
                        items = [(idx, manifest[idx][0], manifest[idx][1], manifest[idx][2]) for idx in range(lo, hi)]
                        t_p = time.perf_counter()
                        prepped = list(pool.map(
                            lambda it: prepare_doc(it, sources_root, a.datapack_id, a.chunk_size, a.chunk_overlap, False),
                            items,
                        ))
                        texts = [c[2] for d in prepped for c in d["chunks"]]
                        counts = [len(d["chunks"]) for d in prepped]
                        prep_q.put((s, texts, counts, time.perf_counter() - t_p))
            except BaseException as e:
                fatal.append(e)
            finally:
                for _ in range(2):
                    prep_q.put(None)

        done_chunks = 0
        done_shards = 0
        lock = threading.Lock()

        def gpu_w():
            nonlocal done_chunks, done_shards
            try:
                while True:
                    item = prep_q.get()
                    if item is None:
                        break
                    if fatal:
                        continue
                    s, texts, counts, ps = item
                    t_e = time.perf_counter()
                    emb_res = embed_shard_gpu(a.embed_url, texts, counts)
                    es = time.perf_counter() - t_e
                    buf = io.BytesIO()
                    np.savez(
                        buf,
                        chunk_vecs_f16=emb_res["chunk_vecs_f16"],
                        sp_indptr=emb_res["sp_indptr"],
                        sp_tids=emb_res["sp_tids"],
                        sp_wts_f16=emb_res["sp_wts_f16"],
                    )
                    tmp = eout / f"shard_{s:04d}.npz.gz.tmp"
                    with gzip.open(tmp, "wb", compresslevel=1) as gz:
                        gz.write(buf.getvalue())
                    tmp.replace(eout / f"shard_{s:04d}.npz.gz")
                    with lock:
                        done_chunks += len(texts)
                        done_shards += 1
                        el = time.perf_counter() - started
                        rate = done_chunks / max(el, 0.001)
                        rem = len(todo) - done_shards
                        eta_m = (rem * (done_chunks / done_shards)) / max(rate, 1.0) / 60.0
                        log(
                            f"[embed-only] shard {s:04d} ok · {len(texts)} ch · prep={ps:.1f}s emb={es:.1f}s · "
                            f"{done_shards}/{len(todo)} · agg={rate:.1f} ch/s · ETA={eta_m:.1f}m"
                        )
            except BaseException as e:
                fatal.append(e)

        tp = threading.Thread(target=prep_w, daemon=True)
        gws = [threading.Thread(target=gpu_w, daemon=True) for _ in range(2)]
        tp.start()
        for g in gws:
            g.start()
        tp.join()
        for g in gws:
            g.join()
        if fatal:
            raise fatal[0]
        log(f"[embed-only] COMPLETE: {done_shards} shards, {done_chunks:,} chunks in {(time.perf_counter()-started)/60:.1f}m")
        return 0

    # Local or consume-inbox mode: needs DB DSN + pre-allocated 2-vec mmaps
    dsn = a.db_dsn
    if not dsn:
        log("ERROR: pass --db-dsn or set KB_INGEST_DB_DSN")
        return 1

    mmap_lock_path = out_dir / ".mmap.lock"
    head_path = out_dir / "dense_head_fp16.npy"
    body_path = out_dir / "dense_body_fp16.npy"
    with open(mmap_lock_path, "a+") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        if not head_path.exists():
            log(f"Pre-allocating {head_path} ({n_docs} x {EMBED_DIM} fp16 = {n_docs*EMBED_DIM*2/1e9:.2f} GB)")
            dense_head_mmap = np.lib.format.open_memmap(head_path, mode="w+", dtype=np.float16, shape=(n_docs, EMBED_DIM))
        else:
            dense_head_mmap = np.lib.format.open_memmap(head_path, mode="r+", dtype=np.float16, shape=(n_docs, EMBED_DIM))
        if not body_path.exists():
            log(f"Pre-allocating {body_path} ({n_docs} x {EMBED_DIM} fp16 = {n_docs*EMBED_DIM*2/1e9:.2f} GB)")
            dense_body_mmap = np.lib.format.open_memmap(body_path, mode="w+", dtype=np.float16, shape=(n_docs, EMBED_DIM))
        else:
            dense_body_mmap = np.lib.format.open_memmap(body_path, mode="r+", dtype=np.float16, shape=(n_docs, EMBED_DIM))
        fcntl.flock(lf.fileno(), fcntl.LOCK_UN)

    done_dir = out_dir / "done_shards"
    done_dir.mkdir(parents=True, exist_ok=True)
    todo = [s for s in range(a.start_shard, end_shard) if not (done_dir / f"shard_{s:04d}.ok").exists()]

    if a.mode == "consume-inbox":
        inbox = Path(a.inbox_dir)
        inbox.mkdir(parents=True, exist_ok=True)
        pending = set(todo)
        log(f"[consume-inbox] waiting on {len(pending)} shards in [{a.start_shard}, {end_shard}) from {inbox}")
        started = time.perf_counter()
        done_n = 0
        done_ch = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            while pending:
                ready = sorted(s for s in pending if (inbox / f"shard_{s:04d}.npz.gz").exists())
                if not ready:
                    time.sleep(3.0)
                    continue
                for s in ready:
                    f_path = inbox / f"shard_{s:04d}.npz.gz"
                    lo, hi = s * a.shard_size, min((s + 1) * a.shard_size, n_docs)
                    items = [(idx, manifest[idx][0], manifest[idx][1], manifest[idx][2]) for idx in range(lo, hi)]
                    t_p = time.perf_counter()
                    prepared = list(pool.map(
                        lambda it: prepare_doc(it, sources_root, a.datapack_id, a.chunk_size, a.chunk_overlap, True),
                        items,
                    ))
                    with gzip.open(f_path, "rb") as gz:
                        npz = np.load(io.BytesIO(gz.read()))
                        emb_res = {k: npz[k] for k in ("chunk_vecs_f16", "sp_indptr", "sp_tids", "sp_wts_f16")}
                    ps = time.perf_counter() - t_p
                    n_ch, db_s = write_shard_db_and_artifacts(
                        dsn, a.datapack_id, s, prepared, emb_res, out_dir, scratch_dir,
                        dense_head_mmap, dense_body_mmap, mmap_lock_path,
                    )
                    f_path.unlink(missing_ok=True)  # free scratch space once the shard is committed
                    pending.remove(s)
                    done_n += 1
                    done_ch += n_ch
                    log(f"[consume-inbox] shard {s:04d} committed · {n_ch} ch · prep={ps:.1f}s db={db_s:.1f}s · {done_n}/{len(todo)}")
        log(f"[consume-inbox] COMPLETE: {done_n} shards ({done_ch:,} ch) in {(time.perf_counter()-started)/60:.1f}m")
        return 0

    # Local mode: embed on the embedding service, then COPY to the database
    log(f"[local] shards [{a.start_shard}, {end_shard}) · todo={len(todo)}/{end_shard - a.start_shard} · dp={a.datapack_id}")
    started = time.perf_counter()
    prep_q: queue.Queue = queue.Queue(maxsize=2)
    db_q: queue.Queue = queue.Queue(maxsize=3)
    fatal: List[BaseException] = []
    stats_lock = threading.Lock()
    docs_done = 0
    chunks_done = 0
    shards_finished = 0

    def prep_worker():
        try:
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                for s in todo:
                    if fatal:
                        break
                    lo, hi = s * a.shard_size, min((s + 1) * a.shard_size, n_docs)
                    items = [(idx, manifest[idx][0], manifest[idx][1], manifest[idx][2]) for idx in range(lo, hi)]
                    t_p = time.perf_counter()
                    prepared = list(pool.map(
                        lambda it: prepare_doc(it, sources_root, a.datapack_id, a.chunk_size, a.chunk_overlap, True),
                        items,
                    ))
                    texts = [c[2] for d in prepared for c in d["chunks"]]
                    counts = [len(d["chunks"]) for d in prepared]
                    prep_q.put((s, prepared, texts, counts, time.perf_counter() - t_p))
        except BaseException as e:
            fatal.append(e)
        finally:
            for _ in range(2):
                prep_q.put(None)

    def gpu_worker():
        try:
            while True:
                item = prep_q.get()
                if item is None:
                    break
                if fatal:
                    continue
                s, prepared, texts, counts, ps = item
                t_e = time.perf_counter()
                emb_res = embed_shard_gpu(a.embed_url, texts, counts)
                db_q.put((s, prepared, emb_res, ps, time.perf_counter() - t_e))
        except BaseException as e:
            fatal.append(e)

    def db_worker():
        nonlocal docs_done, chunks_done, shards_finished
        try:
            while True:
                item = db_q.get()
                if item is None:
                    break
                if fatal:
                    continue
                s, prepared, emb_res, ps, es = item
                n_ch, db_s = write_shard_db_and_artifacts(
                    dsn, a.datapack_id, s, prepared, emb_res, out_dir, scratch_dir,
                    dense_head_mmap, dense_body_mmap, mmap_lock_path,
                )
                with stats_lock:
                    docs_done += len(prepared)
                    chunks_done += n_ch
                    shards_finished += 1
                    el = time.perf_counter() - started
                    rate_ch = chunks_done / max(el, 0.001)
                    rem = len(todo) - shards_finished
                    eta_m = (rem * (chunks_done / shards_finished)) / max(rate_ch, 1.0) / 60.0
                    log(
                        f"[local] shard {s:04d} ok · {len(prepared)} docs / {n_ch} ch · "
                        f"prep={ps:.1f}s emb={es:.1f}s db={db_s:.1f}s · {shards_finished}/{len(todo)} ({chunks_done:,} ch) · "
                        f"agg={rate_ch:.1f} ch/s · ETA={eta_m:.1f}m ({eta_m/60:.2f}h)"
                    )
        except BaseException as e:
            fatal.append(e)

    tp = threading.Thread(target=prep_worker, daemon=True)
    gws = [threading.Thread(target=gpu_worker, daemon=True) for _ in range(2)]
    dws = [threading.Thread(target=db_worker, daemon=True) for _ in range(a.db_writers)]
    tp.start()
    for t in gws:
        t.start()
    for t in dws:
        t.start()
    tp.join()
    for t in gws:
        t.join()
    for _ in range(a.db_writers):
        db_q.put(None)
    for t in dws:
        t.join()
    if fatal:
        raise fatal[0]
    log(f"[local] COMPLETE: {docs_done:,} docs ({chunks_done:,} ch) in {(time.perf_counter()-started)/60:.1f}m")
    return 0


if __name__ == "__main__":
    sys.exit(main())
