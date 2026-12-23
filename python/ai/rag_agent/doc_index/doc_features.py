"""What is read out of one document for the document-level index.

Pure functions of one document, no I/O. Nothing here depends on other documents, so a document is
indexed on its own, when it is uploaded:
  - title and body text, a short metadata line, ticket IDs
  - chunks with a header (source, path, title, ticket IDs, key metadata) on each
  - term counts for the three-field BM25F keyword index
  - facts for the facet table (source system, folder, author, date, customer) and link features
  - the short "card" the OpenAI document vector is made from

The metadata field names are those of the EnterpriseRAG-Bench corpus, the only corpus this was
measured on. A JSON document in that layout names its title field in `title_field_name` and its body
fields in `content_field_names`; any other document is read as plain text (read_document).
"""
from __future__ import annotations

import json
import re
import uuid
from typing import Any, Dict, List, Tuple

_COMPACT_META_KEYS = (
    "key", "pr_number", "repo", "channel", "space", "project",
    "customer_company", "company_name", "related_account",
    "author", "owner", "mailbox_owner", "reporter", "assignee", "creator",
    "created_at", "recorded_at", "first_email_at",
    "status", "priority", "severity", "labels", "tags",
)
_TITLE_KEYS = (
    "title", "subject", "summary", "company_name", "channel", "key",
    "pr_number", "repo", "space", "project", "team", "path", "drive_area",
    "doc_type", "issue_type", "thread_type", "call_type", "meeting_id",
    "thread_id", "company_id", "company_domain",
)
_META_KEYS = (
    "author", "owner", "owner_team", "mailbox_owner", "reporter", "assignee",
    "creator", "redwood_owner", "account_owner", "solutions_engineer",
    "customer_success_manager", "se_assigned", "customer_company",
    "related_account", "participants", "participants_internal",
    "participants_external", "redwood_attendees", "customer_attendees",
    "reviewers", "collaborators", "created_at", "recorded_at",
    "first_email_at", "last_email_at", "updated_at", "last_updated",
    "merged_at", "status", "state", "priority", "severity", "stage",
    "account_tier", "industry", "hq_region", "region", "labels", "tags",
    "topics", "components", "affected_models", "affected_regions",
    "competitors", "competitors_mentioned", "interested_products",
    "linked_linear", "linked_jira", "linked_issues", "related_github_prs",
    "head_branch", "forecast_close_month", "estimated_arr_range",
)
_AUTHOR_KEYS = ("author", "owner", "mailbox_owner", "reporter", "creator", "sender", "from", "redwood_owner")
_DATE_KEYS = ("created_at", "recorded_at", "first_email_at", "date", "updated_at", "merged_at", "last_updated")
_ORG_KEYS = ("customer_company", "company_name", "related_account", "account", "customer")

_BM25_STOP = {
    "the", "and", "for", "that", "with", "this", "from", "are", "was", "were",
    "been", "have", "has", "had", "not", "but", "what", "which", "who", "when",
    "where", "why", "how", "can", "will", "should", "would", "could", "may",
    "about", "into", "over", "after", "before", "between", "under", "our",
    "their", "your", "they", "them", "its", "any", "all", "some", "more",
    "most", "than", "then", "also", "just", "only", "very", "such", "does",
    "did", "use", "used", "using", "based", "each", "other", "both", "one",
    "two", "new", "make", "made", "making", "get", "need", "needs", "true",
    "false", "null", "none", "json", "http", "https", "com", "www",
}
_CAMEL_RE = re.compile(r"([a-z0-9])([A-Z])")
_TOK_RE = re.compile(r"[A-Za-z0-9]+")
_ISSUE_RE = re.compile(r"\b(?:[A-Z]{2,8}-\d{2,6}|RFC-?\d{1,5}|PR\s*#?\d{2,6}|ISSUE-\d{2,6})\b")
_SUBJ_PREFIX_RE = re.compile(r"^(?:(?:re|fwd|fw)\s*:\s*)+", re.I)


def sanitize(s: str) -> str:
    return s.replace("\x00", "") if "\x00" in s else s


def flatten_val(v: Any, max_chars: int = 240) -> str:
    if v is None:
        return ""
    if isinstance(v, (str, int, float, bool)):
        return sanitize(str(v)).strip()[:max_chars]
    if isinstance(v, list):
        parts = [flatten_val(x, 100) for x in v[:12]]
        return ", ".join(p for p in parts if p)[:max_chars]
    if isinstance(v, dict):
        parts = [f"{k}: {flatten_val(val, 70)}" for k, val in list(v.items())[:6]]
        return "; ".join(p for p in parts if not p.endswith(": "))[:max_chars]
    return ""


def doc_title_and_content(raw: dict) -> Tuple[str, str]:
    title = sanitize(str(raw[raw["title_field_name"]])).strip()
    fields = raw["content_field_names"]
    if len(fields) == 1:
        val = raw[fields[0]]
        if isinstance(val, list):
            val = "\n".join(str(v) for v in val)
        return title, sanitize(str(val))
    parts = []
    for name in fields:
        value = raw[name]
        if isinstance(value, list):
            value = "\n".join(str(v) for v in value)
        parts.append(f"{name}:\n{sanitize(str(value))}")
    return title, "\n\n".join(parts)


def extract_compact_meta(raw: dict, source_type: str) -> str:
    parts = [f"source={source_type}"]
    for k in _COMPACT_META_KEYS:
        if k in raw and raw[k] not in (None, "", [], {}):
            val = flatten_val(raw[k], max_chars=75)
            if val:
                parts.append(f"{k}={val}")
    return " | ".join(parts)[:340]


def extract_meta_text(raw: dict, source_type: str) -> str:
    parts = [f"source: {source_type}"]
    seen = set()
    for k in _TITLE_KEYS:
        if k in raw and raw[k] not in (None, "", [], {}):
            val = flatten_val(raw[k], max_chars=220)
            if val:
                parts.append(f"{k}: {val}")
                seen.add(k)
    for k in _META_KEYS:
        if k in seen:
            continue
        if k in raw and raw[k] not in (None, "", [], {}):
            val = flatten_val(raw[k], max_chars=180)
            if val:
                parts.append(f"{k}: {val}")
    return " | ".join(parts)[:1400]


def first_field(raw: dict, keys: Tuple[str, ...], max_chars: int = 120) -> str:
    for k in keys:
        if k in raw and raw[k] not in (None, "", [], {}):
            v = flatten_val(raw[k], max_chars=max_chars)
            if v:
                return v
    return ""


def extract_issue_ids(text: str) -> List[str]:
    found = _ISSUE_RE.findall(text or "")
    out: List[str] = []
    seen = set()
    for tok in found:
        norm = re.sub(r"\s*#?", "", tok.upper())
        if norm.startswith("PR") and len(norm) > 2 and norm[2].isdigit():
            norm = "PR-" + norm[2:]
        elif norm.startswith("RFC") and len(norm) > 3 and norm[3].isdigit():
            norm = "RFC-" + norm[3:]
        if norm not in seen:
            seen.add(norm)
            out.append(norm)
            if len(out) >= 16:
                break
    return out


def recursive_split(text: str, chunk_size: int = 1500, chunk_overlap: int = 150) -> List[str]:
    text = text.strip()
    if not text:
        return [""]
    if len(text) <= chunk_size:
        return [text]
    seps = ["\n\n", "\n", ". ", " "]

    def _split(s: str, sep_idx: int) -> List[str]:
        if len(s) <= chunk_size:
            return [s]
        if sep_idx >= len(seps):
            step = max(1, chunk_size - chunk_overlap)
            return [s[i : i + chunk_size] for i in range(0, len(s), step)]
        sep = seps[sep_idx]
        pieces = s.split(sep)
        if len(pieces) == 1:
            return _split(s, sep_idx + 1)
        out: List[str] = []
        cur: List[str] = []
        cur_len = 0
        sep_len = len(sep)
        for p in pieces:
            p_len = len(p)
            if p_len > chunk_size:
                if cur:
                    out.append(sep.join(cur))
                    cur, cur_len = [], 0
                out.extend(_split(p, sep_idx + 1))
                continue
            add_len = p_len + (sep_len if cur else 0)
            if cur and cur_len + add_len > chunk_size:
                out.append(sep.join(cur))
                ov: List[str] = []
                ov_len = 0
                for prev in reversed(cur):
                    nxt_len = ov_len + len(prev) + (sep_len if ov else 0)
                    if nxt_len > chunk_overlap:
                        break
                    ov.append(prev)
                    ov_len = nxt_len
                cur = list(reversed(ov))
                cur_len = ov_len
                add_len = p_len + (sep_len if cur else 0)
            cur.append(p)
            cur_len += add_len
        if cur:
            out.append(sep.join(cur))
        return out

    chunks = [c.strip() for c in _split(text, 0) if c.strip()]
    return chunks or [text[:chunk_size]]


def tokenize_bm25(text: str, include_bigrams: bool = True) -> List[str]:
    if not text:
        return []
    expanded = _CAMEL_RE.sub(r"\1 \2", text)
    raw_tokens = _TOK_RE.findall(expanded.lower())
    out: List[str] = []
    for tok in raw_tokens:
        if len(tok) < 2 or tok in _BM25_STOP:
            continue
        out.append(tok)
        n = len(tok)
        if n > 4 and tok.endswith("ies"):
            out.append(tok[:-3] + "y")
        elif n > 4 and tok.endswith("ing"):
            out.append(tok[:-3])
        elif n > 4 and tok.endswith("ed"):
            out.append(tok[:-2])
        elif n > 3 and tok.endswith("s") and not tok.endswith("ss"):
            out.append(tok[:-1])
    if include_bigrams:
        clean = [t for t in raw_tokens if len(t) >= 2 and t not in _BM25_STOP]
        for a, b in zip(clean, clean[1:]):
            if len(a) <= 10 and len(b) <= 10 and a.isalpha() and b.isalpha():
                out.append(a + b)
    return out


def doc_bm25_tf_3field(title_path_ids: str, meta_text: str, body: str) -> Tuple[float, Dict[str, float]]:
    """3-Field True-IDF Okapi BM25F: 3.0x title/path/IDs + 2.0x metadata + 1.0x full body."""
    tf: Dict[str, float] = {}
    tp_toks = tokenize_bm25(title_path_ids, include_bigrams=True)
    m_toks = tokenize_bm25(meta_text, include_bigrams=True)
    b_toks = tokenize_bm25(body, include_bigrams=False)
    for t in b_toks:
        tf[t] = tf.get(t, 0.0) + 1.0
    for t in m_toks:
        tf[t] = tf.get(t, 0.0) + 2.0
    for t in tp_toks:
        tf[t] = tf.get(t, 0.0) + 3.0
    dl = float(len(b_toks) + 2.0 * len(m_toks) + 3.0 * len(tp_toks))
    return dl, tf


def read_document(text: str, document_name: str) -> Tuple[str, str, dict]:
    """Title, body and metadata fields of one uploaded document.

    A JSON object that names its title field in `title_field_name` and its body fields in
    `content_field_names` (the EnterpriseRAG-Bench layout) gives those fields, and its other keys
    are read as metadata. Anything else is plain text: the title is the file name without its
    extension, the body is the whole text and there is no metadata.
    """
    stripped = text.lstrip()
    if stripped.startswith("{"):
        try:
            raw = json.loads(text)
        except ValueError:
            raw = None
        if isinstance(raw, dict) and raw.get("title_field_name") in raw and isinstance(raw.get("content_field_names"), list):
            title, content = doc_title_and_content(raw)
            return title, content, raw
    stem = document_name.rsplit("/", 1)[-1]
    stem = stem.rsplit(".", 1)[0] if "." in stem else stem
    return sanitize(stem).strip(), sanitize(text), {}


def prepare_document(
    tenant_id: str,
    document_id: str,
    dsid: str,
    rel_path: str,
    title: str,
    content: str,
    raw: dict,
    chunk_size: int = 1500,
    chunk_overlap: int = 150,
) -> dict:
    """Everything the document-level index stores for one document, computed from that document alone.

    rel_path is the document's path in its source (for the benchmark corpus, "jira/ENG/ENG-1042.json");
    its first part names the source system and its first two parts the folder.
    """
    parts = rel_path.split("/")
    source_type = parts[0]
    folder_prefix = "/".join(parts[:2]) if len(parts) >= 2 else source_type
    parent_dir = "/".join(parts[:-1]) if len(parts) > 1 else source_type
    path_clean = rel_path[:-5] if rel_path.endswith(".json") else rel_path
    path_clean = path_clean.replace("/", " > ").replace("-", " ").replace("_", " ")

    compact_meta = extract_compact_meta(raw, source_type)
    issue_ids = extract_issue_ids(f"{rel_path} {title} {content[:8000]}")
    id_str = f" | IDs: {', '.join(issue_ids[:6])}" if issue_ids else ""

    # Put the header on every chunk, after splitting, so each chunk says which document it is from.
    chunk_hdr = f"[{source_type} | {path_clean[:160]}] {title[:140]}{id_str}\n[Meta] {compact_meta}"[:420]
    raw_bodies = recursive_split(content, chunk_size=chunk_size, chunk_overlap=chunk_overlap)

    chunks: List[Tuple[str, int, str, str]] = []
    for c_idx, body_piece in enumerate(raw_bodies):
        c_text = f"{chunk_hdr}\n\n{body_piece}" if body_piece else chunk_hdr
        c_uuid = str(uuid.uuid5(uuid.NAMESPACE_URL, f"meko-kb-doc-chunk:{tenant_id}:{document_id}:{c_idx}"))
        meta_json = json.dumps({
            "source_type": source_type,
            "dsid": dsid,
            "chunk_index": c_idx,
        })
        chunks.append((c_uuid, c_idx, c_text, meta_json))

    canonical = f"{title}\n\n{content}"
    meta_text = extract_meta_text(raw, source_type)
    title_path_ids = f"{title} | {path_clean} | {' '.join(issue_ids)}"
    dl, tf = doc_bm25_tf_3field(title_path_ids, meta_text, canonical)

    author = first_field(raw, _AUTHOR_KEYS, 120)
    doc_date = first_field(raw, _DATE_KEYS, 40)[:32]
    customer_org = first_field(raw, _ORG_KEYS, 120)

    # Link features. Two documents are linked at search time when they share one of these and the
    # feature is selective (shared by 2 to 60 documents of the knowledge base).
    g_feats: List[str] = []
    for iid in issue_ids:
        g_feats.append(f"id:{iid}")
    if source_type == "gmail" and title:
        norm_subj = _SUBJ_PREFIX_RE.sub("", title.strip().lower()).strip()
        if len(norm_subj) >= 6:
            g_feats.append(f"subj:{norm_subj[:100]}")
    if parent_dir and "/" in parent_dir:
        g_feats.append(f"dir:{parent_dir[:100]}")
    if customer_org:
        g_feats.append(f"org:{customer_org.lower()[:80]}")

    return {
        "dsid": dsid,
        "document_id": document_id,
        "source_type": source_type,
        "rel_path": rel_path,
        "folder_prefix": folder_prefix,
        "title": title[:300],
        "author": author,
        "doc_date": doc_date,
        "customer_org": customer_org,
        "issue_ids": issue_ids,
        "chunks": chunks,
        "dl": dl,
        "tf": tf,
        "g_feats": g_feats,
        "card": build_card(rel_path, title, content, raw),
    }


_CARD_META_KEYS = (
    "key", "pr_number", "repo", "channel", "space", "project",
    "customer_company", "company_name", "related_account", "industry",
    "account_tier", "hq_region", "region", "author", "owner", "mailbox_owner",
    "reporter", "created_at", "recorded_at", "first_email_at", "status",
    "priority", "severity", "labels", "tags", "topics", "components",
)


def _card_flat(v: Any, cap: int = 80) -> str:
    if v is None:
        return ""
    if isinstance(v, (str, int, float, bool)):
        return str(v).replace("\x00", "").strip()[:cap]
    if isinstance(v, list):
        return ", ".join(_card_flat(x, 40) for x in v[:8] if x is not None)[:cap]
    if isinstance(v, dict):
        return "; ".join(f"{k}:{_card_flat(val, 30)}" for k, val in list(v.items())[:5])[:cap]
    return ""


def build_card(rel_path: str, title: str, content: str, raw: dict) -> str:
    """The short text the OpenAI document vector is made from: path, title, metadata and parts of the body."""
    src = rel_path.split("/", 1)[0]
    path_clean = (rel_path[:-5] if rel_path.endswith(".json") else rel_path).replace("/", " > ").replace("-", " ").replace("_", " ")
    title = title.replace("\x00", "").strip()[:180]
    if raw:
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
    else:
        body = content.replace("\x00", "")

    mparts = [f"source={src}"]
    for k in _CARD_META_KEYS:
        if k in raw and raw[k] not in (None, "", [], {}):
            fv = _card_flat(raw[k], 70)
            if fv:
                mparts.append(f"{k}={fv}")
    meta = " | ".join(mparts)[:340]

    # Start, middle and end of the body: about 1,700 characters, roughly 360 tokens per document.
    if len(body) <= 1350:
        excerpt = body
    else:
        mid_i = len(body) // 2
        excerpt = body[:820] + "\n[...]\n" + body[mid_i : mid_i + 260] + "\n[...]\n" + body[-320:]
    return f"[{src} | {path_clean[:160]}]\nTitle: {title}\nMeta: {meta}\n\n{excerpt}"[:1850].strip() or "empty"
