"""The process Docling runs in, started by DoclingSupervisor.

    python -m pdf_processing.docling_child --reply-fd N

Requests are JSON lines on stdin, replies JSON lines on fd N. stdout and
stderr stay the worker's, so Docling's own logging reaches the container log.

Requests and their replies:
    {"op": "warmup"}
        {"event": "ok"}
    {"op": "convert", "pdf_path": p, "out_path": o}
        {"event": "preflight", "page_count": n, "over_limits": [m, ...],
         "image_bytes": b, "ranges": r, "range_image_bytes": l}
            l: what the images of the largest range decode to
        {"event": "range", "start": a, "end": b}                  before each range
        {"event": "progress", "pages_done": k, "page_count": n}   after each range
        {"event": "done", "chars": c}
Either may instead end with
    {"event": "rejected", "message": m}                 the file failed preflight
    {"event": "error", "error_type": t, "message": m}   anything else

The Markdown is written to out_path rather than sent over the pipe.
The process exits when stdin closes, which is also what happens when the
worker exits.
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import sys
from typing import Callable, Dict

Reply = Callable[[Dict], None]
Handler = Callable[[Dict, Reply], None]


def serve(handler: Handler, warmup: Callable[[], None], reply_fd: int) -> None:
    """Answer requests until stdin closes. Exposed for tests."""
    out = os.fdopen(reply_fd, "w", buffering=1)

    def reply(message: Dict) -> None:
        out.write(json.dumps(message) + "\n")
        out.flush()

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        request = json.loads(line)
        op = request.get("op")
        if op == "exit":
            return
        try:
            if op == "warmup":
                warmup()
                reply({"event": "ok"})
            elif op == "convert":
                handler(request, reply)
            else:
                reply({"event": "error", "error_type": "ValueError",
                       "message": f"unknown op {op!r}"})
        except Exception as e:  # reported to the worker, which owns the task
            from pdf_processing.errors import PdfRejectedError

            if isinstance(e, PdfRejectedError):
                reply({"event": "rejected", "message": str(e)})
            else:
                logging.getLogger(__name__).exception("PDF conversion failed")
                reply({"event": "error", "error_type": type(e).__name__,
                       "message": str(e)})


def _docling_handler():
    from pdf_processing.docling_convert import (
        build_converter, convert_pdf_in_ranges, initialize,
    )
    from pdf_processing.docling_settings import DoclingSettings, PdfLimits
    from pdf_processing.pdf_preflight import preflight_pdf

    settings = DoclingSettings.from_env()
    converter = build_converter(settings)

    def warmup() -> None:
        initialize(converter)

    def handle(request: Dict, reply: Reply) -> None:
        pdf_path = request["pdf_path"]
        checked = preflight_pdf(pdf_path, PdfLimits.from_env())
        ranges = settings.plan_ranges(checked.page_image_bytes)
        reply({"event": "preflight", "page_count": checked.page_count,
               "over_limits": list(checked.over_limits),
               "image_bytes": sum(checked.page_image_bytes),
               "ranges": len(ranges),
               "range_image_bytes": settings.largest_range_image_bytes(
                   ranges, checked.page_image_bytes)})
        markdown = convert_pdf_in_ranges(
            converter, pdf_path, ranges,
            on_progress=lambda done, total: reply(
                {"event": "progress", "pages_done": done, "page_count": total}),
            on_range_start=lambda start, end: reply(
                {"event": "range", "start": start, "end": end}),
        )
        with open(request["out_path"], "w", encoding="utf-8") as fh:
            fh.write(markdown)
        reply({"event": "done", "chars": len(markdown)})

    return handle, warmup


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--reply-fd", type=int, required=True)
    args = parser.parse_args()
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s - docling-child - %(name)s - %(levelname)s - %(message)s",
        stream=sys.stderr,
    )
    _prefer_oom_kill()
    handler, warmup = _docling_handler()
    serve(handler, warmup, args.reply_fd)


def _prefer_oom_kill() -> None:
    """Make this process the kernel OOM killer's first choice over the worker.

    Only matters where memory.oom.group is off; with it on, an OOM kill takes
    the whole container regardless. Raising the score needs no privilege.
    """
    try:
        with open("/proc/self/oom_score_adj", "w") as fh:
            fh.write("1000")
    except OSError:
        pass  # not Linux, or /proc is read-only


if __name__ == "__main__":
    main()
