"""The final index build over a tiny corpus: four documents in two shards."""

import gzip
import json

import pytest

np = pytest.importorskip("numpy")
sp = pytest.importorskip("scipy.sparse")

from doc_index import bulk_ingest  # noqa: E402
from doc_index.doc_features import doc_bm25_tf_3field  # noqa: E402

DOCS = [
    # (position, id in the source system, title, body, sparse tokens, link features)
    (0, "ds0", "refund policy", "refund within thirty days", {5: 0.5, 9: 0.25}, ["id:ENG-1", "org:acme"]),
    (1, "ds1", "refund policy", "refund within thirty days", {5: 1.0}, ["id:ENG-1"]),
    (2, "ds2", "launch plan", "launch date moved", {7: 0.75}, ["org:acme"]),
    (3, "ds3", "oncall guide", "pager rotation", {9: 0.5}, ["dir:eng/oncall"]),
]


def _write_shards(scratch):
    for sub in ("bm25_shards", "sparse_shards", "graph_shards"):
        (scratch / sub).mkdir(parents=True)
    for shard, docs in enumerate((DOCS[:2], DOCS[2:])):
        rows = []
        for idx, dsid, title, body, _sparse, _links in docs:
            length, counts = doc_bm25_tf_3field(title, "", body)
            rows.append([idx, dsid, f"sha-{title}", length, counts])
        with gzip.open(scratch / "bm25_shards" / f"shard_{shard:04d}.json.gz", "wt") as gz:
            json.dump(rows, gz)
        indptr, token_ids, weights = [0], [], []
        for _idx, _dsid, _title, _body, sparse, _links in docs:
            token_ids += list(sparse)
            weights += list(sparse.values())
            indptr.append(len(token_ids))
        np.savez(
            scratch / "sparse_shards" / f"shard_{shard:04d}.npz",
            doc_indices=np.asarray([d[0] for d in docs], dtype=np.int32),
            sp_indptr=np.asarray(indptr, dtype=np.int64),
            sp_tids=np.asarray(token_ids, dtype=np.int32),
            sp_wts_f16=np.asarray(weights, dtype=np.float16),
        )
        with gzip.open(scratch / "graph_shards" / f"shard_{shard:04d}.json.gz", "wt") as gz:
            json.dump([[d[0], d[5]] for d in docs], gz)


@pytest.fixture
def index_dir(tmp_path):
    scratch = tmp_path / "scratch"
    out = tmp_path / "index"
    out.mkdir()
    _write_shards(scratch)
    bulk_ingest.build_final_artifacts(out, scratch, n_docs=4, n_shards=2)
    return out


def _postings(index_dir, term):
    vocab = json.loads((index_dir / "bm25_vocab.json").read_text())
    indptr = np.load(index_dir / "bm25_term_indptr.npy")
    docs = np.load(index_dir / "bm25_post_docs.npy")
    term_id = vocab[term]
    return sorted(int(d) for d in docs[indptr[term_id]:indptr[term_id + 1]])


def test_keyword_index_lists_the_documents_holding_a_term(index_dir):
    assert _postings(index_dir, "refund") == [0, 1]
    assert _postings(index_dir, "launch") == [2]
    assert _postings(index_dir, "pager") == [3]


def test_rarer_terms_weigh_more(index_dir):
    vocab = json.loads((index_dir / "bm25_vocab.json").read_text())
    idf = np.load(index_dir / "bm25_term_idf.npy")
    assert idf[vocab["pager"]] > idf[vocab["refund"]]


def test_document_lengths_are_kept_per_document(index_dir):
    lengths = np.load(index_dir / "bm25_doc_lens.npy")
    assert lengths.shape == (4,)
    assert lengths[0] == lengths[1]


def test_documents_with_the_same_text_are_recorded_as_twins(index_dir):
    twins = json.loads((index_dir / "twins.json").read_text())
    assert sorted(next(iter(twins.values()))) == ["ds0", "ds1"]
    assert len(twins) == 1


def test_learned_sparse_index_is_inverted_by_token(index_dir):
    indptr = np.load(index_dir / "bge_sp_indptr.npy")
    docs = np.load(index_dir / "bge_sp_docs.npy")
    weights = np.load(index_dir / "bge_sp_wts.npy")
    assert sorted(docs[indptr[5]:indptr[6]].tolist()) == [0, 1]
    assert sorted(docs[indptr[9]:indptr[10]].tolist()) == [0, 3]
    assert docs[indptr[7]:indptr[8]].tolist() == [2]
    assert float(weights[indptr[7]]) == 0.75


def test_link_graph_joins_documents_that_share_a_feature(index_dir):
    graph = sp.load_npz(index_dir / "kb_graph.npz").tocsr()
    assert graph.shape == (4, 4)
    assert graph[0, 1] > 0 and graph[1, 0] > 0   # same ticket ID
    assert graph[0, 2] > 0                       # same customer
    assert graph[3].nnz == 0                     # a feature only one document has links nothing


def test_meta_file_records_what_was_built(index_dir):
    meta = json.loads((index_dir / "meta.json").read_text())
    assert meta["embed_dim"] == 1024
