"""Titan itself agrees with the embed token budget (MEKO-1392). Calls Bedrock.

Skipped unless TITAN_LIVE_REGION is set; the AWS credentials are boto3's usual
ones. About 60 calls to Titan Text Embeddings, a fraction of a cent:

    TITAN_LIVE_REGION=us-east-1 pytest tests/test_titan_live.py

The unit tests check the estimator against token counts Titan reported once
(tests/titan_samples.py). This checks those counts still hold, that the parts
split_embed_text makes are accepted by the real model, and that the error
Titan returns for an input over its limit is still the one the embedding step
recognises and splits on. It calls Bedrock through boto3 directly, so it needs
md_parser's dependencies but not langchain-aws.
"""

import json
import os

import pytest

from rag_pipeline.md_parser import (
    MAX_EMBED_TOKENS,
    estimate_tokens,
    split_embed_text,
    token_limit_overrun,
)
from titan_samples import SAMPLES, TITAN_V1_TOKENS, sample

REGION = os.getenv("TITAN_LIVE_REGION", "")
MODEL = os.getenv("TITAN_LIVE_MODEL", "amazon.titan-embed-text-v1")
TITAN_LIMIT = 8192
MIN_ESTIMATE_RATIO = 0.95
HEADER = "Document: Report\nSection: Terms > Liability"

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(not REGION, reason="TITAN_LIVE_REGION is not set"),
]


@pytest.fixture(scope="module")
def titan_tokens():
    import boto3

    client = boto3.client("bedrock-runtime", region_name=REGION)

    def count(text: str) -> int:
        response = client.invoke_model(
            modelId=MODEL,
            body=json.dumps({"inputText": text}),
            contentType="application/json",
            accept="application/json",
        )
        return json.loads(response["body"].read())["inputTextTokenCount"]

    return count


@pytest.mark.parametrize("name", sorted(SAMPLES))
def test_the_saved_counts_still_hold(titan_tokens, name):
    # A change here means Titan's tokenizer changed: measure the samples
    # again and recheck the estimator before trusting MAX_EMBED_TOKENS.
    assert titan_tokens(SAMPLES[name]) == TITAN_V1_TOKENS[name]


@pytest.mark.parametrize("name", [
    "hu_legal", "en_meeting_notes", "en_table_as_prose",
    "csv_numeric", "zh_prose", "ja_prose", "en_prose",
    "el_prose", "th_prose", "hi_prose", "ko_prose",
])
def test_titan_accepts_every_part_and_the_estimate_holds(titan_tokens, name):
    # One heading-scoped chunk of 40,000 characters: over the old
    # 24,000-character cap, and over Titan's limit for every dense sample.
    paragraphs = "\n\n".join(
        sample(SAMPLES[name], 800) for _ in range(40000 // 800))
    parts = split_embed_text(f"{HEADER}\n\n{paragraphs}", header=HEADER)
    assert len(parts) > 1
    for part in parts:
        tokens = titan_tokens(part)  # raises if Titan rejects it
        assert tokens <= TITAN_LIMIT
        assert estimate_tokens(part) >= MIN_ESTIMATE_RATIO * tokens, \
            f"{name}: estimate {estimate_tokens(part):.0f} for {tokens} tokens"
        assert estimate_tokens(part) <= MAX_EMBED_TOKENS


def test_the_rejection_is_the_error_the_embed_step_splits_on(titan_tokens):
    too_long = sample(SAMPLES["csv_numeric"], 12000)  # ~11,300 tokens
    with pytest.raises(Exception) as raised:
        titan_tokens(too_long)
    overrun = token_limit_overrun(raised.value)
    assert overrun is not None, f"unrecognised rejection: {raised.value}"
    limit, count = overrun
    assert limit == TITAN_LIMIT and count > TITAN_LIMIT
