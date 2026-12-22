#!/usr/bin/env python3
"""Add OpenAI text-embedding-3-large document vectors (3,072-d) to an index built by doc_index.bulk_ingest.

For each document, builds a "document card" (source and path, title, key metadata, and the start,
middle and end of the body, about 1,850 characters) and embeds it. Writes unit-length float16 vectors
to <index dir>/dense_oai3k_fp16.npy. Resumable: finished batches are marked in --done-dir.
Needs OPENAI_API_KEY. The 511,958-document benchmark corpus cost about 24 USD.
"""
from __future__ import annotations

import argparse
import asyncio
import concurrent.futures
import json
import sys
import time
from pathlib import Path
from typing import Any, Tuple

import numpy as np
from openai import AsyncOpenAI

MODEL = "text-embedding-3-large"
DIM = 3072
BATCH_DOCS = 256
WORKERS = 6

_META_KEYS = (
    "key", "pr_number", "repo", "channel", "space", "project",
    "customer_company", "company_name", "related_account", "industry",
    "account_tier", "hq_region", "region", "author", "owner", "mailbox_owner",
    "reporter", "created_at", "recorded_at", "first_email_at", "status",
    "priority", "severity", "labels", "tags", "topics", "components",
)


def log(msg: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} {msg}", flush=True)


def _flat(v: Any, cap: int = 80) -> str:
    if v is None:
        return ""
    if isinstance(v, (str, int, float, bool)):
        return str(v).replace("\x00", "").strip()[:cap]
    if isinstance(v, list):
        return ", ".join(_flat(x, 40) for x in v[:8] if x is not None)[:cap]
    if isinstance(v, dict):
        return "; ".join(f"{k}:{_flat(val, 30)}" for k, val in list(v.items())[:5])[:cap]
    return ""


def build_card(item: Tuple[int, str], sources_root: Path) -> Tuple[int, str]:
    idx, rel_path = item
    src = rel_path.split("/", 1)[0]
    path_clean = (rel_path[:-5] if rel_path.endswith(".json") else rel_path).replace("/", " > ").replace("-", " ").replace("_", " ")
    raw = json.loads((sources_root / rel_path).read_text(encoding="utf-8", errors="replace"))
    title = str(raw[raw["title_field_name"]]).replace("\x00", "").strip()[:180]
    fields = raw["content_field_names"]
    if len(fields) == 1:
        val = raw[fields[0]]
        body = ("\n".join(str(x) for x in val) if isinstance(val, list) else str(val)).replace("\x00", "")
    else:
        parts = []
        for f in fields:
            v = raw[f]
            parts.append(f"{f}: " + ("\n".join(str(x) for x in v) if isinstance(v, list) else str(v)))
        body = "\n".join(parts).replace("\x00", "")

    mparts = [f"source={src}"]
    for k in _META_KEYS:
        if k in raw and raw[k] not in (None, "", [], {}):
            fv = _flat(raw[k], 70)
            if fv:
                mparts.append(f"{k}={fv}")
    meta = " | ".join(mparts)[:340]

    # Start, middle and end of the body: about 1,700 characters, roughly 360 tokens per document.
    if len(body) <= 1350:
        excerpt = body
    else:
        mid_i = len(body) // 2
        excerpt = body[:820] + "\n[...]\n" + body[mid_i : mid_i + 260] + "\n[...]\n" + body[-320:]
    card = f"[{src} | {path_clean[:160]}]\nTitle: {title}\nMeta: {meta}\n\n{excerpt}"[:1850].strip() or "empty"
    return idx, card


async def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--index-dir", required=True, help="<KB_DOC_INDEX_DIR>/<datapack id>, as written by doc_index.bulk_ingest")
    ap.add_argument("--sources-root", required=True, help="corpus folder that holds the JSON documents")
    ap.add_argument("--done-dir", default="scratch/openai_doc_vectors_done")
    a = ap.parse_args()
    idx_dir = Path(a.index_dir)
    sources_root = Path(a.sources_root)
    manifest = json.loads((idx_dir / "manifest.json").read_text())
    n_docs = len(manifest)
    out_path = idx_dir / "dense_oai3k_fp16.npy"
    done_dir = Path(a.done_dir)
    done_dir.mkdir(parents=True, exist_ok=True)
    if out_path.exists():
        mm = np.lib.format.open_memmap(out_path, mode="r+", dtype=np.float16, shape=(n_docs, DIM))
    else:
        log(f"Pre-allocating {out_path} ({n_docs:,} x {DIM} fp16 = {n_docs*DIM*2/1e9:.2f} GB)...")
        mm = np.lib.format.open_memmap(out_path, mode="w+", dtype=np.float16, shape=(n_docs, DIM))

    n_batches = (n_docs + BATCH_DOCS - 1) // BATCH_DOCS
    todo = [b for b in range(n_batches) if not (done_dir / f"b_{b:04d}.ok").exists()]
    log(f"OAI-3072 Doc-Cards: total={n_docs:,} ({n_batches} batches of {BATCH_DOCS}) · todo={len(todo)} · workers={WORKERS}")

    client = AsyncOpenAI(timeout=90.0, max_retries=6)
    sem = asyncio.Semaphore(WORKERS)
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=12)
    loop = asyncio.get_running_loop()

    t0 = time.perf_counter()
    done_docs = 0
    done_batches = 0
    total_tokens = 0
    write_lock = asyncio.Lock()

    async def process_batch(b: int):
        nonlocal done_docs, done_batches, total_tokens
        lo = b * BATCH_DOCS
        hi = min((b + 1) * BATCH_DOCS, n_docs)
        items = [(i, manifest[i][2]) for i in range(lo, hi)]
        async with sem:
            cards_pairs = await loop.run_in_executor(pool, lambda: [build_card(it, sources_root) for it in items])
            texts = [c for _, c in cards_pairs]
            for attempt in range(25):
                try:
                    resp = await client.embeddings.create(model=MODEL, input=texts)
                    break
                except Exception as e:
                    if attempt == 24:
                        raise
                    wait = min(30.0, 1.5 * (2 ** attempt))
                    log(f"batch {b:04d} retry {attempt+1} after {wait:.1f}s: {str(e)[:120]}")
                    await asyncio.sleep(wait)
            mat = np.asarray([x.embedding for x in resp.data], dtype=np.float32)
            norms = np.linalg.norm(mat, axis=1, keepdims=True)
            mat_f16 = (mat / np.where(norms > 0, norms, 1.0)).astype(np.float16)
            toks = int(getattr(resp.usage, "total_tokens", 0) or 0)
            async with write_lock:
                mm[lo:hi] = mat_f16
                if (done_batches + 1) % 25 == 0 or done_batches + 1 == len(todo):
                    mm.flush()
                (done_dir / f"b_{b:04d}.ok").write_text(str(toks))
                done_docs += (hi - lo)
                done_batches += 1
                total_tokens += toks
                if done_batches % 40 == 0 or done_batches == len(todo):
                    el = time.perf_counter() - t0
                    rate = done_docs / max(el, 0.001)
                    eta_m = ((len(todo) - done_batches) * BATCH_DOCS) / max(rate, 1.0) / 60.0
                    cost = total_tokens * 0.13 / 1e6
                    log(f"batch {done_batches}/{len(todo)} ({done_docs:,} docs) · {rate:.0f} doc/s · toks={total_tokens/1e6:.1f}M (~${cost:.2f}) · ETA={eta_m:.1f}m")

    await asyncio.gather(*(process_batch(b) for b in todo))
    mm.flush()
    el = time.perf_counter() - t0
    log(f"OAI-3072 COMPLETE: {done_docs:,} docs in {el/60:.1f}m · total_tokens={total_tokens/1e6:.2f}M (~${total_tokens*0.13/1e6:.2f})")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
