# !/usr/bin/env python3
"""
Tests for MEKO-1128: Markdown over 5 MiB that the api-server accepted failed
to index, because the Markdown fine-tuning path carried its own 5 MiB cap.

The cap was there because the parser held the whole document's AST, at a cost
that depends on the document's shape rather than only its size. md_parser now
cuts the source at heading boundaries and builds one block's inline tree at a
time, so peak memory tracks the source and one cap covers both paths.

The parity tests are the point of this module: streaming must emit exactly the
chunks the whole-document walk emitted, or the embeddings change.

There is one deliberate exception, pinned by
TestOversizedSectionPieces.test_a_forced_cut_changes_the_parse_of_that_block: a
section holding a single block larger than _MAX_FORCED_PIECE_BYTES is cut
mid-block, because nothing else bounds it. The chunk still holds all the text,
but the rows after the cut parse as prose rather than as table cells.

The count of chunks out of this walk is unchanged there, because chunks flush
on headings only and the forced cut is never taken before a setext underline
or an indented line, the two places a cut could add or drop a heading. The
number of rows finally stored is not unchanged: split_embed_text cuts each
chunk to the embed budget, and the shorter prose rendering yields fewer pieces.
Measured on the scale stack with a 4 MiB single table, 231 rows became 203.
"""

import gc
import random
import tracemalloc
from dataclasses import asdict

import mistune
import pytest

from rag_pipeline import md_parser
from rag_pipeline.md_parser import (
    CodeBlock,
    ParsedChunk,
    _extract_links,
    _extract_text,
    _fence_closes,
    _fence_opens,
    _iter_block_tokens,
    _iter_source_sections,
    _normalise,
    _table_to_block,
    parse_markdown,
    stream_markdown,
)

# A parser built the way md_parser's was, used only as the reference.
REFERENCE_PARSER = mistune.create_markdown(renderer=None, plugins=["table"])


def reference_walk(body: str) -> list[ParsedChunk]:
    """The pre-change walk: one whole-document AST, then split on headings.

    Kept verbatim so the streaming implementation has something independent to
    be equal to. If this and md_parser ever disagree, the embeddings for that
    document have changed. One deliberate change since, made in both: the last
    flush emits content even when no heading was seen (MEKO-1140).
    """
    ast = REFERENCE_PARSER(body) or []
    chunks: list[ParsedChunk] = []
    heading_stack: list[str] = []
    current_depth = 0
    current_text: list[str] = []
    current_codes: list[CodeBlock] = []
    current_tables: list = []
    current_links: list[str] = []

    def flush(final=False):
        if not heading_stack and not final:
            return
        table_prose = "\n\n".join(t.to_prose() for t in current_tables)
        full_text = "\n\n".join(filter(None, [
            "\n\n".join(p for p in current_text if p.strip()),
            table_prose,
        ])).strip()
        if full_text or current_codes:
            chunks.append(ParsedChunk(
                heading_path=list(heading_stack),
                heading_depth=current_depth,
                text=full_text,
                code_blocks=list(current_codes),
                tables=list(current_tables),
                links=list(current_links),
                chunk_index=len(chunks),
            ))
        current_text.clear()
        current_codes.clear()
        current_tables.clear()
        current_links.clear()

    for node in ast:
        ntype = node.get("type")
        if ntype == "blank_line":
            continue
        elif ntype == "heading":
            flush()
            depth = node["attrs"]["level"]
            title = _extract_text(node).strip()
            heading_stack = heading_stack[:depth - 1]
            heading_stack.append(title)
            current_depth = depth
        elif ntype == "block_code":
            lang = (node.get("attrs") or {}).get("info") or ""
            current_codes.append(
                CodeBlock(language=lang, code=node.get("raw", "").rstrip())
            )
        elif ntype == "table":
            current_tables.append(_table_to_block(node))
        elif ntype in ("paragraph", "block_quote", "list"):
            current_text.append(_extract_text(node).strip())
            current_links.extend(_extract_links(node))
    flush(final=True)
    return chunks


# Each case names the structure it is there to pin down. The awkward ones are
# the places a naive text split would go wrong: a "## " line that is not a
# heading because it sits in a fence, a comment, or raw HTML.
CASES = {
    "empty": "",
    "no headings at all": "just a paragraph\n\nand another\n",
    "preamble before the first heading": "preamble\n\n# Title\n\nbody\n",
    "single h1": "# Title\n\nbody text\n",
    "nested headings": (
        "# A\n\ntext a\n\n## B\n\ntext b\n\n### C\n\ntext c\n\n## D\n\ntext d\n"
    ),
    "heading levels skipped": "# A\n\n#### D\n\ndeep\n\n## B\n\nback\n",
    "setext headings": "Title\n=====\n\nbody\n\nSub\n---\n\nmore\n",
    "frontmatter": (
        "---\ntitle: T\ntags: [a, b]\nauthor: me\ndate: 2026\n---\n\n"
        "# H\n\nbody\n"
    ),
    "hashes inside a fence": (
        "# A\n\n```python\n## not a heading\nx = 1\n```\n\nafter\n"
    ),
    "hashes in an indented code block": "# A\n\n    ## not a heading\n\nafter\n",
    "table": "# A\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\ntext\n",
    "table then heading": (
        "# A\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n## B\n\n| c |\n|---|\n| 3 |\n"
    ),
    "inline links": "# A\n\n[one](http://a.com) and [two](http://b.com)\n",
    "blockquote and list": (
        "# A\n\n> quoted\n\n- item one\n- item two with [l](http://c.com)\n"
    ),
    "headings with no body": "# A\n\n## B\n\n### C\n",
    "empty heading text": "#\n\nbody\n",
    "crlf line endings": "# A\r\n\r\nbody\r\n\r\n## B\r\n\r\nmore\r\n",
    "no trailing newline": "# A\n\nbody",
    "softbreak and hard linebreak": "# A\n\nline one\nline two  \nline three\n",
    "unicode heading": "# Ünïcödé ☃\n\ntext\n",
    "raw html block": "# A\n\n<div>raw html</div>\n\ntext\n",
    "code block only, no prose": "# A\n\n```\ncode\n```\n",
    "ref link defined in the same section": (
        "# A\n\nsee [one][r1]\n\n[r1]: http://a.com\n"
    ),
    "ref link defined in a later section": (
        "# A\n\nsee [one][r1]\n\n## B\n\nmore\n\n[r1]: http://a.com\n"
    ),
    "ref link defined in an earlier section": (
        "# A\n\n[r1]: http://a.com\n\n## B\n\nsee [one][r1]\n"
    ),
    "shortcut ref link across sections": (
        "# A\n\n[r1]\n\n## B\n\n[r1]: http://a.com\n"
    ),
    "ref def inside a fence is not a definition": (
        "# A\n\n```\n[r1]: http://evil.com\n```\n\n## B\n\nsee [one][r1]\n"
    ),
    "heading inside an html comment": (
        "# A\n\n<!--\n## not a heading\n\nstill comment\n-->\n\nafter\n"
    ),
    "heading inside a pre element": (
        "# A\n\n<pre>\n## not a heading\n\nmore\n</pre>\n\nafter\n"
    ),
    "html block closed by a blank line": (
        "# A\n\n<div>\nraw\n</div>\n\n## B\n\nbody\n"
    ),
    "hashes on the line after an html opener": (
        "# A\n\n<div>\n## inside the html block\n</div>\n\nafter\n"
    ),
    "tilde fence": "# A\n\n~~~\n## not a heading\n~~~\n\nafter\n",
    "fence closed by a longer run": (
        "# A\n\n````\n## not a heading\n```\nstill code\n````\n\nafter\n"
    ),
    "fence indented inside a list": (
        "# A\n\n- item\n\n      ```\n      ## deep\n      ```\n\nafter\n"
    ),
    "heading inside a blockquote": "# A\n\n> ## quoted heading\n> text\n",
    "unclosed fence": "# A\n\n```\n## never closed\n",
    "unclosed html comment": "# A\n\n<!--\n## never closed\n",
    "all six heading levels": (
        "# a\n\n1\n\n## b\n\n2\n\n### c\n\n3\n\n#### d\n\n4\n\n"
        "##### e\n\n5\n\n###### f\n\n6\n"
    ),
    "hash without a space is not a heading": "# A\n\n#hashtag\n\ntext\n",
    "seven hashes is not a heading": "# A\n\n####### too many\n\ntext\n",
    "closing hashes on a heading": "# A ###\n\nbody\n\n## B ##\n\nmore\n",
    "headings with no blank lines between": "# A\n## B\n### C\ntext\n",
    # A raw-text element closed on its own line. The scanner used to arm the
    # close tag without checking the opener line for it, so everything after a
    # one-liner looked like raw HTML: no further splits, and the fence state
    # could invert.
    "one-line script element": (
        '# A\n\n<script src="x.js"></script>\n\n## B\n\nbody b\n\n## C\n\nc\n'
    ),
    "one-line style element": "# A\n\n<style>p{}</style>\n\n## B\n\nbody\n",
    "one-line pre element": "# A\n\n<pre>x</pre>\n\n## B\n\nbody\n",
    "one-line element then fences": (
        "<script src=a></script>\n\n# Usage\n\n```html\n<pre>x</pre>\n```\n\n"
        "```\n## x\n```\n\nafter\n"
    ),
    "one-line html comment": "# A\n\n<!-- c -->\n\n## B\n\nbody\n",
    # Openers that run to their own terminator, not to a blank line. "#" is a
    # PHP comment, so a blank line inside the block used to re-enable
    # splitting and invent a heading.
    "php block with a hash comment": (
        "# A\n\n<?php\n$x = 1;\n\n# set y\n$y = 2;\n?>\n\nafter\n"
    ),
    "cdata with hashes": (
        "# A\n\n<![CDATA[\n## not a heading\n\nmore\n]]>\n\nafter\n"
    ),
    "declaration with hashes": (
        "# A\n\n<!DOCTYPE html\n## not a heading\n>\n\nafter\n"
    ),
    # Reference definitions the section scan must agree with.
    "ref def inside an html comment": (
        "# A\n\n<!--\n[r1]: http://x\n-->\n\nsee [r1]\n"
    ),
    "ref def inside a pre element": (
        "# A\n\n<pre>\n[r1]: http://x\n</pre>\n\nsee [r1]\n"
    ),
    "commented ref def must not shadow the real one": (
        "# A\n\n<!--\n[r1]: http://old\n-->\n\nsee [r1]\n\n[r1]: http://new\n"
    ),
    "ref def in a blockquote, used earlier": (
        "# A\n\nsee [r1]\n\n## B\n\n> [r1]: http://x\n"
    ),
    "ref def in a nested blockquote": (
        "# A\n\nsee [r1]\n\n## B\n\n> > [r1]: http://x\n"
    ),
    "ref def in a bullet item": (
        "# A\n\nsee [r1]\n\n## B\n\n- [r1]: http://x\n"
    ),
    "ref def in a numbered item": (
        "# A\n\nsee [r1]\n\n## B\n\n1. [r1]: http://x\n"
    ),
    "ref def destination on the next line": (
        "# A\n\nsee [r1]\n\n## B\n\n[r1]:\nhttp://x\n"
    ),
    "ref def destination and title on later lines": (
        '# A\n\nsee [r1]\n\n## B\n\n[r1]:\nhttp://x\n"t"\n'
    ),
    # Raised in review, all four verified against mistune 3.4.0 and the
    # CommonMark reference. Each was a cut the scanner took that mistune's own
    # parse does not, which moves chunk text and so chunk ids.
    "heading straight after a quote line": "> quote\n## H2\n",
    "heading after a quote, blank line between": "> quote\n\n## H2\n",
    "heading after a lazy quote continuation": "> quote\nText\n## H2\n",
    "ref def cannot interrupt a paragraph": "Title\n[r]: http://x\n### H3\n",
    "ref def after a table row": (
        "| a |\n|---|\n| 1 |\n[r]: http://x\n### H3\nsee [r]\n"
    ),
    "fence closer indented four spaces": "```\n    ```\n# H1\n",
    "backtick in a fence info string": (
        "# A\n``` a`b\n## inside?\n```\n## B\nz\n"
    ),
    "tilde fence may hold a backtick": "# A\n\n~~~ a`b\n## x\n~~~\n\nafter\n",
    "heading with no blank line before it": "# A\ntext\n## B\nmore\n",
    "quote then fence then heading": "> q\n```\nx\n```\n## H2\n",
    # Second review round. An HTML opener indented 4 spaces is indented code,
    # not HTML; arming its terminator inverted the fence state and cut a
    # heading out of a later real fence.
    "indented html comment is code": (
        "# A\n\n    <!--\n\n```html\n-->\n```\n\n## B\n\ntext\n\n"
        "```\ncode\n\n## inside\n```\n"
    ),
    "indented php opener is code": "# A\n\n    <?php\n\n## B\n\nbody\n",
    "indented pre is code": "# A\n\n    <pre>\n\n## B\n\nbody\n",
    # A paragraph that starts with an inline tag is a paragraph, not an HTML
    # block, so the fence after it is still a fence.
    "inline tag paragraph then fence": (
        "<b>Note:</b> text\n```\ncode\n\nmore\n```\n\n## B\n\nx\n"
    ),
    # Rule 7: a complete unknown tag alone on its line is an HTML block, but
    # not when it would interrupt a paragraph.
    "custom tag alone starts html block": (
        "# A\n\n<custom>\n```\n\n```\ncode\n\n## x\n```\n"
    ),
    "custom tag after text is paragraph": (
        "# A\n\ntext\n<custom>\n\n## B\n\nbody\n"
    ),
    # Fences nested in a list item or a blockquote were invisible to the
    # scanner, so a blank-line cut could land inside one.
    "fence nested in a list item": (
        "# A\n\n1.  Step\n\n    ```bash\n    cmd\n\n    ## not a heading\n"
        "    ```\n\n## B\n\nbody\n"
    ),
    "fence nested in a blockquote": (
        "# A\n\n> ```\n> code\n>\n> ## not a heading\n> ```\n\n## B\n\nx\n"
    ),
    "html block then blank then heading": (
        "# A\n\n<div>\nx\n</div>\n\n## B\n\nbody\n"
    ),
    # mistune orders a quote-then-list run by the block after the next blank
    # line: alone it is [block_quote, list], before a heading it is [list,
    # block_quote]. Found by the random generator once it produced lines with
    # no blank after them. The blank and the block after it are held.
    "quote then list then blank then heading": (
        "# A\n\n> code\n- a\n- b\n\n## B\n\nbody\n"
    ),
    "quote then numbered list then blank then heading": (
        "# A\n\n> code\n1. a\n\n## B\n\nbody\n"
    ),
    "quote, lazy text, list, blank, heading": (
        "# A\n\n> code\nmore\n- a\n\n## B\n\nbody\n"
    ),
    "nested quote then list then blank then heading": (
        "# A\n\n> > code\n- a\n\n## B\n\nbody\n"
    ),
    "quote then list, blank, text, blank, heading": (
        "# A\n\n> code\n- a\n\ntext\n\n## B\n\nbody\n"
    ),
    "quote then list then blank then rule": (
        "# A\n\n> code\n- a\n\n---\n\n## B\n\nbody\n"
    ),
    "quote, blank, list, blank, heading is unaffected": (
        "# A\n\n> code\n\n- a\n\n## B\n\nbody\n"
    ),
}


def chunks_as_data(chunks) -> list[dict]:
    return [asdict(c) for c in chunks]


class TestStreamingMatchesTheWholeDocumentWalk:
    """Streaming must emit byte-identical chunks, or embeddings change."""

    @pytest.mark.parametrize("name", list(CASES))
    def test_case(self, name):
        import frontmatter

        text = CASES[name]
        expected = reference_walk(frontmatter.loads(text).content)

        _, streamed = stream_markdown(text)
        assert chunks_as_data(list(streamed)) == chunks_as_data(expected)

    @pytest.mark.parametrize("name", list(CASES))
    def test_parse_markdown_still_agrees(self, name):
        import frontmatter

        text = CASES[name]
        expected = reference_walk(frontmatter.loads(text).content)

        assert chunks_as_data(parse_markdown(text).chunks) == \
            chunks_as_data(expected)

    def test_document_fields_survive_streaming(self):
        text = CASES["frontmatter"]
        doc, chunks = stream_markdown(text, source_file="s3://b/doc.md")

        assert doc.title == "T"
        assert doc.tags == ["a", "b"]
        assert doc.author == "me"
        assert doc.source_file == "s3://b/doc.md"
        # The document is handed back before the walk runs, so the caller can
        # use doc.title while chunks are still being produced.
        assert doc.chunks == []
        assert list(chunks)

    def test_random_documents_match(self):
        import frontmatter

        frags = [
            "# H1\n\n", "## H2\n\n", "### H3\n\n", "text paragraph\n\n",
            "```py\nx=1\n## hash\n```\n\n",
            "| a | b |\n|---|---|\n| 1 | 2 |\n\n",
            "> quote\n\n", "- a\n- b\n\n", "[l](http://x.com)\n\n", "\n",
            "    indented\n\n", "Setext\n======\n\n", "#\n\n",
            "<p>html</p>\n\n", "see [one][r1]\n\n", "[r1]: http://a.com\n\n",
            "<!--\n## c\n-->\n\n", "<pre>\n## p\n</pre>\n\n",
            "<div>\n## d\n</div>\n\n", "~~~\n## t\n~~~\n\n",
            "#hashtag\n\n", "####### seven\n\n", "# A ###\n\n",
            "Sub\n---\n\n", "> ## quoted\n\n", "````\n```\n## x\n````\n\n",
            "- item\n\n      ```\n      ## deep\n      ```\n\n",
            # Single lines, so the generator also produces the no-blank-line
            # pile-ups that found the four review cases. Without these every
            # fragment ended in a blank line, which hid them.
            "> quote\n", "   > indented quote\n", "text line\n",
            "[r]: http://x\n", "see [r]\n", "```\n", "    ```\n",
            "``` a`b\n", "~~~\n", "## H2\n", "    indented code\n",
            "<div>\n", "<pre>x</pre>\n", "| a |\n", "|---|\n", "- item\n",
            # Second review round: indented HTML, nested fences, custom and
            # inline tags, setext underlines, indented headings.
            "    <!--\n", "    <?php\n", "-->\n", "?>\n",
            "1.  Step\n", "    ```bash\n", "    cmd\n", "    ```\n",
            "> ```\n", "> code\n", "> ```\n", ">\n",
            "<custom>\n", "</custom>\n", "<b>Note:</b> text\n",
            "Title\n", "=====\n", "  ## X\n", "|a1|b1|c1|\n", "|--|--|--|\n",
        ]
        rng = random.Random(7)
        for i in range(400):
            text = "".join(
                rng.choice(frags) for _ in range(rng.randint(1, 14))
            )
            expected = reference_walk(frontmatter.loads(text).content)
            _, streamed = stream_markdown(text)
            assert chunks_as_data(list(streamed)) == \
                chunks_as_data(expected), f"random document {i}: {text!r}"


# A rule-7 HTML block may not interrupt a paragraph. Whether "<custom>" on a
# line of its own is HTML or paragraph text therefore depends on the line
# before it, and the scanner has to agree with mistune about that for every
# kind of previous line: either direction of disagreement can move a cut when
# a fence follows. Each entry is (what precedes "<custom>", how mistune treats
# the tag), verified on mistune 3.4.0.
RULE7_PREVIOUS_LINES = {
    "paragraph text": ("text\n", "text"),
    "list item": ("- a\n", "text"),
    "numbered item": ("1. a\n", "text"),
    "quote line": ("> q\n", "text"),
    "lazy indented continuation": ("text\n    more\n", "text"),
    "ATX heading": ("# H\n", "html"),
    "thematic break ---": ("---\n", "html"),
    "thematic break ***": ("***\n", "html"),
    "thematic break - - -": ("- - -\n", "html"),
    "setext ===": ("Title\n=====\n", "html"),
    "setext --": ("Title\n--\n", "html"),
    "lone === is a paragraph": ("\n===\n", "text"),
    "table": ("| a | b |\n|---|---|\n| 1 | 2 |\n", "html"),
    "table, one column": ("| a |\n|---|\n", "html"),
    "pipes but no delimiter row": ("| a |\n| b |\n", "text"),
    "closed fence": ("```\nx\n```\n", "html"),
    "html block": ("<div>\n", "html"),
    "indented code after blank": ("\n    code\n", "html"),
    "blank line": ("\n", "html"),
    "start of document": ("", "html"),
}

# Two tails that each punish one direction of error. If the scanner calls the
# tag HTML when mistune calls it text, the fence right after it goes untracked
# and its internal blank line inverts the fence state; if it calls the tag
# text when mistune calls it HTML, the scanner tracks a fence that mistune
# treats as HTML content. Both end with a heading inside a real fence, which
# is where a wrong cut would land.
RULE7_TAILS = {
    "fence with internal blank, then heading in a fence": (
        "```\nx\n\ny\n```\n\n## B\n\n```\ncode\n\n## inside\n```\n"
    ),
    "empty fence pair, then heading in a fence": (
        "```\n\n```\ncode\n\n## inside\n```\n"
    ),
}


class TestRule7HtmlBlocks:
    """The scanner agrees with mistune on when "<custom>" is an HTML block."""

    @pytest.mark.parametrize("previous", list(RULE7_PREVIOUS_LINES))
    def test_the_scanner_agrees_with_mistune(self, previous):
        prefix, expected = RULE7_PREVIOUS_LINES[previous]
        body = prefix + "<custom>\nafter\n"
        tokens = [t["type"] for t in (REFERENCE_PARSER(body) or [])]
        mistune_says = "html" if "block_html" in tokens else "text"
        assert mistune_says == expected, (
            f"the table above is wrong for {previous!r}: mistune gives "
            f"{tokens}"
        )

        scanner = md_parser._BlockScanner()
        for line in _normalise(prefix).split("\n")[:-1]:
            scanner.feed(line)
        scanner.feed("<custom>")
        scanner_says = "html" if scanner._html_until_blank else "text"
        assert scanner_says == expected, (
            f"after {previous!r} mistune treats <custom> as {expected}, the "
            f"scanner as {scanner_says}"
        )

    @pytest.mark.parametrize("previous", list(RULE7_PREVIOUS_LINES))
    @pytest.mark.parametrize("tail", list(RULE7_TAILS))
    def test_parity_holds_across_the_tag(self, previous, tail):
        import frontmatter

        prefix, _ = RULE7_PREVIOUS_LINES[previous]
        text = "# A\n\n" + prefix + "<custom>\n" + RULE7_TAILS[tail]
        expected = reference_walk(frontmatter.loads(text).content)
        _, streamed = stream_markdown(text)

        assert chunks_as_data(list(streamed)) == chunks_as_data(expected)


class TestBlockTokensMatchMistune:
    """Pins the two-phase split to mistune's own behaviour.

    md_parser drives mistune's block and inline phases separately. A mistune
    upgrade that moves work between them would change chunk text silently;
    this fails instead.
    """

    @pytest.mark.parametrize("name", list(CASES))
    def test_tokens_equal_a_whole_document_parse(self, name):
        import frontmatter

        body = frontmatter.loads(CASES[name]).content
        streamed = list(_iter_block_tokens(body))
        expected = REFERENCE_PARSER(body) or []

        # blank_line tokens can fall on either side of a section boundary and
        # the walk skips them, so compare only the tokens that carry content.
        def meaningful(tokens):
            return [t for t in tokens if t.get("type") != "blank_line"]

        assert meaningful(streamed) == meaningful(expected)


class TestSourceSectionSplitting:
    """Where the source is cut, and where it deliberately is not."""

    def sections(self, text):
        return list(_iter_source_sections(_normalise(text)))

    def test_splits_at_each_column_zero_heading(self):
        assert self.sections("# A\n\nx\n\n## B\n\ny\n") == [
            "# A\n\nx\n\n", "## B\n\ny\n"
        ]

    def test_preamble_is_its_own_section(self):
        assert self.sections("intro\n\n# A\n\nx\n") == [
            "intro\n\n", "# A\n\nx\n"
        ]

    def test_no_heading_is_one_section(self):
        assert self.sections("just text\n\nmore\n") == ["just text\n\nmore\n"]

    @pytest.mark.parametrize("text,reason", [
        ("# A\n\n```\n## x\n```\n", "fenced with backticks"),
        ("# A\n\n~~~\n## x\n~~~\n", "fenced with tildes"),
        ("# A\n\n````\n```\n## x\n````\n", "fence closed by a longer run"),
        ("# A\n\n<!--\n## x\n-->\n", "html comment"),
        ("# A\n\n<pre>\n## x\n</pre>\n", "raw text element"),
        ("# A\n\n<div>\n## x\n</div>\n", "html block before a blank line"),
        ("# A\n\n    ## x\n", "indented code block"),
        ("# A\n\n> ## x\n", "inside a blockquote"),
        ("# A\n\n#hashtag\n", "no space after the hashes"),
        ("# A\n\n####### x\n", "seven hashes"),
    ])
    def test_does_not_split_on_a_non_heading(self, text, reason):
        assert len(self.sections(text)) == 1, (
            f"should not split on {reason}: {text!r}"
        )

    @pytest.mark.parametrize("opener", [
        '<script src="x.js"></script>',
        "<style>p{}</style>",
        "<pre>x</pre>",
        "<textarea>x</textarea>",
        "<!-- c -->",
        "<?php $x = 1; ?>",
        "<![CDATA[ x ]]>",
        "<!DOCTYPE html>",
    ])
    def test_a_one_line_html_block_does_not_disable_later_splits(
        self, opener
    ):
        # The block closes on its own line, so the heading after it still
        # starts a section. Arming the terminator here would swallow the rest
        # of the document and restore the whole-document memory multiple.
        sections = self.sections(f"# A\n\n{opener}\n\n## B\n\nbody\n")

        assert len(sections) == 2, (
            f"{opener!r} should not keep the scanner in HTML mode"
        )

    @pytest.mark.parametrize("text,reason", [
        ("# A\n\n<?php\n$x = 1;\n\n# set y\n?>\n", "php block"),
        ("# A\n\n<![CDATA[\n## x\n\nmore\n]]>\n", "cdata block"),
        ("# A\n\n<!DOCTYPE html\n## x\n>\n", "declaration"),
        ("# A\n\n<!--\n## x\n\nmore\n-->\n", "comment across a blank line"),
    ])
    def test_a_terminated_html_block_is_not_ended_by_a_blank_line(
        self, text, reason
    ):
        # These run to ?>, ]]>, > and --> respectively. Treating a blank line
        # as the end would split inside them and invent a heading.
        assert len(self.sections(text)) == 1, f"split inside a {reason}"

    @pytest.mark.parametrize("text,reason", [
        ("> quote\n## H2\n", "straight after a blockquote line"),
        ("> quote\nText\n## H2\n", "after a lazy quote continuation"),
        ("Title\n## H2\n", "straight after a paragraph"),
        ("- item\n## H2\n", "straight after a list item"),
        ("| a |\n|---|\n| 1 |\n## H2\n", "straight after a table row"),
        ("# A\ntext\n## B\n", "no blank line anywhere"),
    ])
    def test_a_heading_needs_a_blank_line_before_it(self, text, reason):
        """The rule that carries this approach's correctness.

        mistune keeps a heading inside an open blockquote, and in the general
        case its token *order* can depend on what follows, so cutting
        mid-construct is not something a line scanner can get right. Requiring
        a preceding blank line means no container is open at a cut. The cost is
        only a missed cut point, and `_iter_section_pieces` still bounds the
        section.
        """
        assert len(self.sections(text)) == 1, f"split {reason}"

    @pytest.mark.parametrize("text", [
        "# A\n\nx\n\n## B\n\ny\n",
        "intro\n\n# A\n\nx\n",
        "> quote\n\n## H2\n\nbody\n",
        "> q\n```\nx\n```\n\n## H2\n\nbody\n",
        # The blank line that ends an HTML block is itself top-level. An
        # earlier version reported it as not, which swallowed this split and
        # weakened the memory bound on HTML-heavy documents.
        "# A\n\n<div>\nx\n</div>\n\n## B\n\nbody\n",
        "# A\n\n<custom>\n\n## B\n\nbody\n",
    ])
    def test_a_blank_line_restores_the_split(self, text):
        assert len(self.sections(text)) == 2

    @pytest.mark.parametrize("text,reason", [
        ("# A\n\n> q\n- a\n\n## B\n\nbody\n", "list directly after a quote"),
        ("# A\n\n> q\nlazy\n1. a\n\n## B\n\nbody\n",
         "list after a lazy quote line"),
        ("# A\n\n> > q\n* a\n\n## B\n\nbody\n", "list after a nested quote"),
    ])
    def test_the_block_after_a_quote_then_list_run_is_held(self, text, reason):
        """mistune parses that run by the block after the blank line.

        Alone, "> q\\n- a\\n\\n" is [block_quote, list]; before a heading it is
        [list, block_quote]. A cut at the blank hands mistune the run without
        its deciding block and the chunk text comes out in a different order.
        Only one block is consulted, so the hold is one block long.
        """
        assert len(self.sections(text)) == 1, f"split after {reason}"

    @pytest.mark.parametrize("text", [
        # A blank line between the quote and the list breaks the run.
        "# A\n\n> q\n\n- a\n\n## B\n\nbody\n",
        # The hold is one block long: once text has followed the run, the
        # next heading splits normally.
        "# A\n\n> q\n- a\n\ntext\n\n## B\n\nbody\n",
        # A quote without a list in its run is not held.
        "# A\n\n> q\nlazy\n\n## B\n\nbody\n",
    ])
    def test_the_hold_is_exactly_one_block(self, text):
        assert len(self.sections(text)) == 2

    @pytest.mark.parametrize("text,reason", [
        ("# A\n\n    <!--\n\n## B\n\nbody\n", "indented comment opener"),
        ("# A\n\n    <?php\n\n## B\n\nbody\n", "indented php opener"),
        ("# A\n\n    <pre>\n\n## B\n\nbody\n", "indented pre opener"),
        ("# A\n\n    <div>\n\n## B\n\nbody\n", "indented div"),
    ])
    def test_indented_html_is_code_and_does_not_arm_a_terminator(
        self, text, reason
    ):
        # At 4 spaces mistune parses the line as indented code. Arming the
        # terminator kept the scanner in HTML mode to the end of the document
        # or, worse, until a terminator inside a real fence, inverting the
        # fence state.
        assert len(self.sections(text)) == 2, (
            f"{reason} should not suppress the later split"
        )

    @pytest.mark.parametrize("text,reason", [
        ("# A\n\n1.  Step\n\n    ```\n    x\n\n    ## y\n    ```\n",
         "fence nested in a list item"),
        ("# A\n\n> ```\n> x\n>\n> ## y\n> ```\n", "fence nested in a quote"),
    ])
    def test_a_nested_fence_is_tracked(self, text, reason):
        s = _normalise(text)
        scanner = md_parser._BlockScanner()
        verdicts = [scanner.feed(line) for line in s.split("\n")]
        inner = [v for v, line in zip(verdicts, s.split("\n"))
                 if "## y" in line]
        assert inner == [False], f"{reason}: heading inside fence reported top-level"

    def test_the_first_line_may_be_a_heading(self):
        # Start of source counts as preceded by a blank line.
        assert self.sections("# A\n\nx\n\n## B\n\ny\n")[0] == "# A\n\nx\n\n"

    def test_setext_heading_is_not_a_split_point(self):
        # It is still parsed as a heading inside its section; it just does not
        # start a new one.
        assert self.sections("# A\n\nSub\n---\n\nx\n") == [
            "# A\n\nSub\n---\n\nx\n"
        ]

    def test_sections_rejoin_to_the_source(self):
        for text in CASES.values():
            s = _normalise(text)
            assert "".join(_iter_source_sections(s)) == s


class TestFenceClosing:
    """One pair of helpers decides this for both cuts."""

    @pytest.mark.parametrize("opener,line,closes", [
        ("```", "```", True),
        ("```", "````", True),
        ("````", "```", False),
        ("~~~", "~~~", True),
        ("~~~", "```", False),
        ("```", "  ```", True),
        ("```", "   ```", True),
        # Four spaces makes it indented code, and mistune does not accept it
        # as a closer. Treating it as one left the scanner outside a code
        # block mistune still had open, so a later heading became a cut point
        # inside the code.
        ("```", "    ```", False),
        ("```", "\t```", False),
        ("```", "``` ", True),
        ("```", "```python", False),
        ("```", "x```", False),
        ("```", "", False),
        # A fence nested in a list item closes at an indent within 3 of its
        # opener's, either way. That is CommonMark's rule inside a container.
        ("    ```", "    ```", True),
        ("    ```", "      ```", True),
        ("      ```", "    ```", True),
        ("    ```", "```", False),
        # So a stray fence run at top level cannot close a nested fence, which
        # would invert the scanner's fence state against mistune's.
        ("    ```", "        ```", False),
        # Inside a blockquote the closer needs the same quote depth.
        ("> ```", "> ```", True),
        ("> ```", "```", False),
        ("> > ```", "> > ```", True),
        ("> > ```", "> ```", False),
    ])
    def test_fence_closes(self, opener, line, closes):
        fence = _fence_opens(opener)
        assert fence is not None, f"{opener!r} should open a fence"
        assert _fence_closes(line, fence) is closes

    @pytest.mark.parametrize("line,run,nested", [
        ("```", "```", False),
        ("~~~", "~~~", False),
        ("```python", "```", False),
        ("  ```py", "```", False),
        ("````", "````", False),
        # A backtick fence's info string may not hold a backtick, so this is
        # not a fence at all. Treating it as one paired the scanner's fences
        # differently from mistune's.
        ("``` a`b", None, None),
        ("```` x`y", None, None),
        # A tilde fence may: the info string only bars the fence character.
        ("~~~ a`b", "~~~", False),
        # Nested fences, which an earlier version did not see at all, so a
        # blank-line cut could land inside one.
        ("    ```bash", "```", True),
        ("\t```", "```", True),
        ("> ```", "```", True),
        ("> > ~~~", "~~~", True),
        ("text", None, None),
        ("", None, None),
    ])
    def test_fence_opens(self, line, run, nested):
        fence = _fence_opens(line)
        if run is None:
            assert fence is None
        else:
            assert fence is not None
            assert fence.run == run
            assert fence.nested is nested


class TestSharedScannerAgreement:
    """A container hides both a split point and a link definition.

    The split uses `_BlockScanner`; the definitions come from block-parsing
    the pieces and keeping what mistune registers, with no line scan of their
    own. These cases pin that neither route reads anything out of a fence or
    an HTML block. An earlier version that scanned lines for definitions
    tracked fences but not HTML, and seeded one out of an HTML comment.
    """

    @pytest.mark.parametrize("container", [
        "```\n{}\n```",
        "~~~\n{}\n~~~",
        "<!--\n{}\n-->",
        "<pre>\n{}\n</pre>",
        "<script>\n{}\n</script>",
    ])
    def test_a_ref_def_inside_a_container_is_not_seeded(self, container):
        body = container.format("[r1]: http://seeded-by-mistake.example")
        text = f"# A\n\n{body}\n\nsee [r1]\n"

        expected = reference_walk(text)
        _, streamed = stream_markdown(text)

        assert chunks_as_data(list(streamed)) == chunks_as_data(expected)

    @pytest.mark.parametrize("container", [
        "```\n{}\n```",
        "<!--\n{}\n-->",
    ])
    def test_a_container_is_not_a_split_point_either(self, container):
        body = container.format("## not a heading")
        assert len(list(_iter_source_sections(
            _normalise(f"# A\n\n{body}\n\nafter\n")
        ))) == 1


class TestLaziness:
    """The walk must not build every chunk before yielding the first."""

    def test_first_chunk_arrives_before_the_document_is_walked(self):
        text = "".join(f"## S{i}\n\nbody {i}\n\n" for i in range(500))
        _, chunks = stream_markdown(text)

        first = next(iter(chunks))

        assert first.heading_path == ["S0"]
        assert first.chunk_index == 0

    def test_chunk_index_counts_emitted_chunks(self):
        text = "".join(f"## S{i}\n\nbody {i}\n\n" for i in range(5))
        _, chunks = stream_markdown(text)

        assert [c.chunk_index for c in chunks] == [0, 1, 2, 3, 4]

    def test_a_heading_with_no_content_does_not_consume_an_index(self):
        # Matches the old walk: an empty section emits no chunk, so the next
        # real one still gets index 0. The path is ["A", "B"] because a level-2
        # heading truncates the stack to one entry and there is no h1 to hold
        # slot 0, so "A" stays in it.
        _, chunks = stream_markdown("## A\n\n## B\n\nbody\n")
        emitted = list(chunks)

        assert [c.heading_path for c in emitted] == [["A", "B"]]
        assert emitted[0].chunk_index == 0


def table_document_without_headings(target_bytes: int) -> str:
    """Many tables, no column-0 ATX heading: one section, one chunk.

    The shape that defeats the heading split, and so the one that forced the
    second bound in `_iter_section_pieces`. Note the blank line between each
    table, which gives that bound a legal cut point - see
    `single_table_document` for the shape that does not.
    """
    out, size = [], 0
    while size < target_bytes:
        s = ("\n| a | b | c |\n|---|---|---|\n"
             + "".join(f"| r{j} | v{j} | w{j} |\n" for j in range(50)))
        out.append(s)
        size += len(s)
    return "# T\n\n" + "".join(out)


def single_table_document(target_bytes: int) -> str:
    """ONE table: a header, a delimiter, then rows. No blank line anywhere.

    The blank-line rule cannot cut this, so it is the case the forced cut
    exists for. Measured unbounded before that: 90.3x at 2 MiB and 85.9x at
    5 MiB.
    """
    rows, size, i = [], 0, 0
    while size < target_bytes:
        i += 1
        row = f"| r{i} | v{i} | w{i} |\n"
        rows.append(row)
        size += len(row)
    return "# T\n\n| a | b | c |\n|---|---|---|\n" + "".join(rows)


def single_list_document(target_bytes: int) -> str:
    """One tight list, no blank line anywhere. Measured 45.5x at 5 MiB."""
    out, size, i = [], 0, 0
    while size < target_bytes:
        i += 1
        item = f"- item {i} text\n"
        out.append(item)
        size += len(item)
    return "# T\n\n" + "".join(out)


def single_fence_document(target_bytes: int) -> str:
    """One fenced code block. Cheap at any size: measured 4.0x."""
    return "# T\n\n```\n" + "x = 1\n" * (target_bytes // 6) + "```\n"


class TestOversizedSectionPieces:
    """A section too big to parse in one call is cut again.

    Without this, a document whose only column-0 heading is at the top is a
    single section, and the block token list for the whole file is live at
    once: the pre-change multiplier, about 92x for tables.

    Two cuts. At top-level blank lines first, which leaves the parse alone.
    Then, past `_MAX_FORCED_PIECE_BYTES`, mid-block, for a single table or
    list with no blank line in it; that one changes the block's text, which
    `test_a_forced_cut_changes_the_parse_of_that_block` pins, and is never
    taken before a line that would add or drop a heading.
    """

    def test_a_small_section_is_not_cut(self):
        section = "## A\n\nbody\n"
        assert list(md_parser._iter_section_pieces(section)) == [section]

    def test_an_oversized_section_is_cut_into_pieces(self):
        section = "## A\n\n" + "paragraph text\n\n" * 200_000
        pieces = list(md_parser._iter_section_pieces(section))

        assert len(pieces) > 1
        assert "".join(pieces) == section

    def test_every_piece_but_the_last_reaches_the_threshold(self):
        section = "## A\n\n" + "paragraph text\n\n" * 200_000
        pieces = list(md_parser._iter_section_pieces(section))

        for piece in pieces[:-1]:
            assert len(piece) >= md_parser._MAX_SECTION_BYTES

    def test_a_piece_boundary_never_lands_inside_a_fence(self):
        # A fence larger than the threshold must survive whole, or its content
        # would be parsed as Markdown.
        fence = "```\n" + "x = 1\n" * 200_000 + "```\n"
        pieces = list(md_parser._iter_section_pieces("## A\n\n" + fence))

        assert "".join(pieces) == "## A\n\n" + fence
        for piece in pieces:
            assert piece.count("```") % 2 == 0, (
                "a piece ended inside a fenced block"
            )

    @pytest.mark.parametrize("underline", ["=====", "-----", "  ===", "---"])
    def test_a_forced_cut_is_not_taken_before_a_setext_underline(
        self, underline
    ):
        """Cutting between "Title" and its underline drops the heading.

        Alone, "=====" is a paragraph and "---" a thematic break. A cut there
        changes heading_path and chunk_index for every later chunk, far wider
        than the documented one-block divergence.
        """
        filler = "x" * 79 + "\n"
        # Enough filler to reach the forced threshold exactly at "Title", so
        # the next line, the underline, is where the forced cut would fall.
        n = md_parser._MAX_FORCED_PIECE_BYTES // len(filler) + 1
        text = "# A\n\n" + filler * n + "Title\n" + underline + "\nafter\n"

        pieces = list(md_parser._iter_section_pieces(text))

        for piece in pieces:
            lines = piece.split("\n")
            assert lines[0].strip() != underline.strip(), (
                "a piece starts with the setext underline, cut off from its "
                "title"
            )
        # And the parse is the same as the whole-document walk's.
        expected = reference_walk(text)
        _, streamed = stream_markdown(text)
        got = list(streamed)
        assert [c.heading_path for c in got] == \
            [c.heading_path for c in expected]

    def test_a_forced_cut_is_not_taken_before_an_indented_line(self):
        """"  ## X" inside a list item is not a heading; cut loose, it is."""
        item = "- item line that is long enough to matter here\n"
        n = md_parser._MAX_FORCED_PIECE_BYTES // len(item) + 1
        text = "# A\n\n" + item * n + "  ## X\n" + item * 3

        pieces = list(md_parser._iter_section_pieces(text))

        for piece in pieces:
            assert not piece.startswith("  ## X"), (
                "a piece starts with the indented heading, promoted to top "
                "level"
            )
        expected = reference_walk(text)
        _, streamed = stream_markdown(text)
        got = list(streamed)
        assert [c.heading_path for c in got] == \
            [c.heading_path for c in expected]

    def test_a_forced_cut_changes_the_parse_of_that_block(self):
        """The one place chunk output is knowingly not identical.

        A cut inside a table leaves the rows after it without a header row, so
        they parse as a paragraph instead of table prose. This is the accepted
        cost of bounding a single block; the test exists so the divergence is
        a recorded decision rather than a surprise. Everything about it is
        confined to a section holding one block over the forced ceiling.
        """
        text = single_table_document(md_parser._MAX_FORCED_PIECE_BYTES * 2)

        expected = reference_walk(text)
        _, streamed = stream_markdown(text)
        got = list(streamed)

        # Still one chunk under the same heading: the cut does not add chunks,
        # because chunks flush on headings only.
        assert len(got) == len(expected) == 1
        assert got[0].heading_path == expected[0].heading_path
        # The text does differ, which is the point being recorded.
        assert got[0].text != expected[0].text
        # Nothing is lost: every row still reaches the chunk, as prose rather
        # than as table cells.
        assert "r1" in got[0].text and "r1" in expected[0].text
        last_row = text.rstrip().rsplit("\n", 1)[-1].split("|")[1].strip()
        assert last_row in got[0].text

    def test_chunks_are_unchanged_for_an_oversized_table_section(self):
        # Tables and paragraphs are separated by blank lines, so cutting there
        # produces the same block tokens and therefore the same chunk.
        text = table_document_without_headings(
            md_parser._MAX_SECTION_BYTES * 3
        )

        expected = reference_walk(text)
        _, streamed = stream_markdown(text)

        assert chunks_as_data(list(streamed)) == chunks_as_data(expected)

    def test_chunks_are_unchanged_for_an_oversized_prose_section(self):
        body = "paragraph number {} with some words in it\n\n"
        text = "# T\n\n" + "".join(
            body.format(i) for i in range(60_000)
        )
        assert len(text) > md_parser._MAX_SECTION_BYTES

        expected = reference_walk(text)
        _, streamed = stream_markdown(text)

        assert chunks_as_data(list(streamed)) == chunks_as_data(expected)

    @pytest.mark.parametrize("builder", [
        single_table_document,
        single_list_document,
    ])
    def test_one_enormous_block_is_still_cut(self, builder):
        """The blank-line rule alone leaves this unbounded.

        A single table or list has no blank line in it, so nothing capped the
        parse. Measured 90.3x for a 2 MiB table and 46.8x for a 2 MiB list
        before the forced cut.
        """
        text = builder(md_parser._MAX_FORCED_PIECE_BYTES * 2)
        pieces = list(md_parser._iter_section_pieces(text))

        assert len(pieces) > 1, "one block was never cut"
        assert "".join(pieces) == text

        # The cut lands on the first top-level line at or after the ceiling,
        # so a piece can overshoot by at most one line.
        longest_line = max(len(line) for line in text.split("\n")) + 1
        limit = md_parser._MAX_FORCED_PIECE_BYTES + longest_line
        longest = max(len(p) for p in pieces)
        assert longest <= limit, (
            f"longest piece is {longest} bytes, over the forced ceiling "
            f"{md_parser._MAX_FORCED_PIECE_BYTES} plus one line "
            f"({longest_line})"
        )

    def test_a_huge_fence_is_never_cut(self):
        """Cutting a fence would parse code as Markdown, and it is cheap.

        One fenced block is a single token holding raw text: measured 4.0x at
        both 2 and 5 MiB, so it needs no bound.
        """
        text = single_fence_document(md_parser._MAX_FORCED_PIECE_BYTES * 2)

        pieces = list(md_parser._iter_section_pieces(text))

        assert len(pieces) == 1, "a fenced block must not be split"
        assert pieces[0] == text

    @pytest.mark.parametrize("builder", [
        single_table_document,
        single_list_document,
    ])
    def test_one_enormous_block_stays_bounded_as_it_grows(self, builder):
        small = builder(md_parser._MAX_FORCED_PIECE_BYTES)
        large = builder(md_parser._MAX_FORCED_PIECE_BYTES * 4)

        def run(text):
            def go():
                _, chunks = stream_markdown(text)
                for _chunk in chunks:
                    pass
            return go

        small_ratio = peak_bytes(run(small)) / len(small.encode())
        large_ratio = peak_bytes(run(large)) / len(large.encode())

        # Unbounded, both sit at the same high multiple. Bounded, the parse
        # cost is capped at one piece while the source grows, so it falls.
        assert large_ratio < small_ratio * 0.75, (
            f"peak per source byte only went from {small_ratio:.1f}x to "
            f"{large_ratio:.1f}x on a 4x larger single block"
        )

    def test_the_bound_holds_for_a_headingless_document(self):
        """The case the heading split alone does not cover.

        A "does not grow" assertion would not discriminate here: without the
        bound the multiplier is flat *and* high, about 92x at every size. With
        it, the parse cost is capped at one piece while the source keeps
        growing, so the multiplier has to fall. Measured 80.0x at the
        threshold, 47.3x at twice it, 30.5x at four times.
        """
        # At exactly the threshold the section is not cut, so this is the
        # uncut cost of one piece.
        small = table_document_without_headings(
            md_parser._MAX_SECTION_BYTES
        )
        large = table_document_without_headings(
            md_parser._MAX_SECTION_BYTES * 4
        )

        def run(text):
            def go():
                _, chunks = stream_markdown(text)
                for _chunk in chunks:
                    pass
            return go

        small_ratio = peak_bytes(run(small)) / len(small.encode())
        large_ratio = peak_bytes(run(large)) / len(large.encode())

        assert large_ratio < small_ratio * 0.6, (
            f"peak per source byte only went from {small_ratio:.1f}x to "
            f"{large_ratio:.1f}x on a 4x larger headingless document; the "
            f"per-piece bound does not look to be in effect"
        )


def table_document(target_bytes: int) -> str:
    """Table-heavy Markdown: the shape with the worst AST multiplier."""
    out, size, i = [], 0, 0
    while size < target_bytes:
        i += 1
        s = (f"\n## Section {i}\n\n| a | b | c |\n|---|---|---|\n"
             + "".join(f"| r{j} | v{j} | w{j} |\n" for j in range(50)))
        out.append(s)
        size += len(s)
    return "".join(out)


def peak_bytes(fn, *args) -> int:
    gc.collect()
    tracemalloc.start()
    try:
        fn(*args)
        _, peak = tracemalloc.get_traced_memory()
    finally:
        tracemalloc.stop()
    gc.collect()
    return peak


class TestSectionedMemory:
    """The reason the cap could be raised.

    Peak memory for the worst-shaped Markdown used to be a large multiple of
    the file: 127.7x for table-heavy input, which at 64 MiB is about 8.9 GB.
    Measured peak RSS at a 64 MiB input after the change, by shape: 194 MB for
    20-byte paragraphs, 228 MB for prose, 242 MB for fenced code, 250 MB for
    tables, 303 MB for one section of prose, and 1,211 MB for the worst shape,
    table-heavy Markdown with no column-0 heading.

    These assertions use tracemalloc on a small document, so they are about
    the ratio between the two implementations, not the figures above.
    """

    def test_streaming_peak_is_far_below_the_whole_document_walk(self):
        text = table_document(512 * 1024)

        def streamed():
            _, chunks = stream_markdown(text)
            for _chunk in chunks:
                pass

        streaming_peak = peak_bytes(streamed)
        whole_peak = peak_bytes(reference_walk, text)

        # Measured about 9x apart on this shape; assert a wide margin so the
        # test is about the change in kind, not the exact figure.
        assert streaming_peak * 3 < whole_peak, (
            f"streaming peaked at {streaming_peak} bytes, whole-document at "
            f"{whole_peak}; the sectioned walk should be far lower"
        )

    def test_streaming_peak_is_a_small_multiple_of_the_source(self):
        text = table_document(512 * 1024)
        n = len(text.encode())

        def streamed():
            _, chunks = stream_markdown(text)
            for _chunk in chunks:
                pass

        # The whole-document walk is about 127x the source on this shape.
        assert peak_bytes(streamed) < 10 * n

    def test_the_multiplier_does_not_grow_with_the_document(self):
        """Peak per source byte stays flat, which is what bounds the cap.

        Peak still grows with the file, because the source itself is held. What
        must not grow is the multiple: that is the difference between a cap set
        by memory and a cap set by the product.
        """
        def streamed(text):
            def run():
                _, chunks = stream_markdown(text)
                for _chunk in chunks:
                    pass
            return run

        small = table_document(256 * 1024)
        large = table_document(1024 * 1024)

        small_ratio = peak_bytes(streamed(small)) / len(small.encode())
        large_ratio = peak_bytes(streamed(large)) / len(large.encode())

        assert large_ratio < small_ratio * 1.5, (
            f"peak per source byte grew from {small_ratio:.1f}x to "
            f"{large_ratio:.1f}x on a 4x larger document"
        )

    def test_the_whole_document_walk_multiplier_stays_high(self):
        """The control, so the comparisons above can't pass trivially.

        The old walk's multiplier does not grow with the document, it is just
        uniformly high: it holds every block token, every inline tree and every
        chunk at once. On this table-heavy shape it measures about 127x the
        source at both sizes, which is why a 64 MiB file could not be parsed.
        """
        small = table_document(256 * 1024)
        large = table_document(1024 * 1024)

        small_ratio = peak_bytes(reference_walk, small) / len(small.encode())
        large_ratio = peak_bytes(reference_walk, large) / len(large.encode())

        assert small_ratio > 20, f"expected a high multiplier, got {small_ratio:.1f}x"
        assert large_ratio > 20, f"expected a high multiplier, got {large_ratio:.1f}x"
