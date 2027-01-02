"""Settings for the document-level index: the general profile, or erag_eval for the benchmark.

The settings live in search_config.yaml next to this file. ERAG_EVAL_ENABLED=true (or false) in the
environment overrides the file's erag_eval.enabled, and KB_DOC_INDEX_CONFIG_FILE names another file.
"""
from __future__ import annotations

import os
import threading
from dataclasses import dataclass
from pathlib import Path
from typing import Optional, Tuple

import yaml

DEFAULT_FILE = Path(__file__).with_name("search_config.yaml")
HEADER_TEMPLATES = ("generic", "erag_9tools")

_cache: dict = {}
_lock = threading.Lock()


@dataclass(frozen=True)
class IngestionConfig:
    profile: str
    chunk_header_template: str
    metadata_fields: Tuple[str, ...]
    link_graph_enabled: bool
    link_keys: Tuple[str, ...]

    @property
    def erag(self) -> bool:
        return self.chunk_header_template == "erag_9tools"


def _env_flag(name: str) -> Optional[bool]:
    val = os.getenv(name, "").strip().lower()
    if val in ("1", "true", "yes", "on"):
        return True
    if val in ("0", "false", "no", "off"):
        return False
    return None


def _parse(doc: dict, source: str) -> IngestionConfig:
    env = _env_flag("ERAG_EVAL_ENABLED")
    erag = env if env is not None else bool((doc.get("erag_eval") or {}).get("enabled", False))
    profile = "erag_eval" if erag else "general"
    try:
        ing = doc["profiles"][profile]["ingestion"]
    except (KeyError, TypeError):
        raise ValueError(f"{source}: no profiles.{profile}.ingestion section") from None
    template = ing.get("chunk_header_template", "generic")
    if template not in HEADER_TEMPLATES:
        raise ValueError(f"{source}: chunk_header_template must be one of {HEADER_TEMPLATES}, not {template!r}")
    link = ing.get("link_graph") or {}
    return IngestionConfig(
        profile=profile,
        # The benchmark's header whenever the benchmark profile is on.
        chunk_header_template="erag_9tools" if erag else template,
        metadata_fields=tuple(str(f) for f in (ing.get("metadata_fields") or [])),
        link_graph_enabled=bool(link.get("enabled", True)),
        link_keys=tuple(str(k) for k in (link.get("link_keys") or [])),
    )


def load(path: Optional[str] = None) -> IngestionConfig:
    """The active ingestion settings. Re-read when the file or ERAG_EVAL_ENABLED changes."""
    file = Path(path or os.getenv("KB_DOC_INDEX_CONFIG_FILE") or DEFAULT_FILE)
    try:
        mtime = file.stat().st_mtime
    except OSError:
        raise ValueError(f"search config file {file} not found") from None
    key = (str(file), mtime, os.getenv("ERAG_EVAL_ENABLED", ""))
    with _lock:
        cfg = _cache.get(key)
        if cfg is None:
            with open(file, encoding="utf-8") as fh:
                cfg = _parse(yaml.safe_load(fh) or {}, str(file))
            _cache.clear()
            _cache[key] = cfg
        return cfg
