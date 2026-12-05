"""A Docling child that does what the request's file tells it to.

Runs the real request loop (docling_child.serve) without Docling, so the
supervisor tests exercise a real process: its memory, its exit and its pipe.
The file at pdf_path holds one command:

    ok <text>          reply with <text> as the Markdown, after 3 one-page ranges
    heavy <MB> <text>  the same, for a document whose largest range has <MB> of images
    slow <seconds>     the same, taking <seconds> over each range
    stall              start range 2 and never finish it
    hold <MiB>         allocate and keep <MiB>, then wait to be killed
    keep <MiB>         allocate and keep <MiB>, then succeed
    hang               never reply
    exit <code>        exit with <code> part way through
    sigkill            kill itself with SIGKILL, as the OOM killer would
    reject <message>   fail preflight
    raise <message>    raise an ordinary error

Warming up appends the child's pid to $FAKE_WARMUP_LOG, if set, after
sleeping $FAKE_WARMUP_SECONDS. As with Docling, a child not warmed up does it
in its first range.
"""

import os
import signal
import sys
import time

from pdf_processing.docling_child import serve
from pdf_processing.errors import PdfRejectedError

_kept = []
_warm = False


def _allocate(mib: int) -> None:
    block = bytearray(mib << 20)
    # Random rather than touched once a page: macOS compresses a page of zeros,
    # and its RSS then never reaches the budget.
    for i in range(0, len(block), 1 << 20):
        block[i:i + (1 << 20)] = os.urandom(1 << 20)
    _kept.append(block)


def handle(request, reply):
    with open(request["pdf_path"]) as fh:
        command, _, arg = fh.read().strip().partition(" ")
    range_image_bytes = 0
    if command == "heavy":
        mb, _, arg = arg.partition(" ")
        range_image_bytes = int(mb) * 1_000_000
        command = "ok"
    reply({"event": "preflight", "page_count": 3,
           "range_image_bytes": range_image_bytes})
    if command == "slow":
        time.sleep(float(arg))  # opening the PDF counts against preflight, not a range
    reply({"event": "range", "start": 1, "end": 1})
    if not _warm:
        warmup()
    if command == "slow":
        time.sleep(float(arg))
    reply({"event": "progress", "pages_done": 1, "page_count": 3})
    if command in ("ok", "slow"):
        for done in (2, 3):
            reply({"event": "range", "start": done, "end": done})
            if command == "slow":
                time.sleep(float(arg))
            reply({"event": "progress", "pages_done": done, "page_count": 3})
        with open(request["out_path"], "w") as fh:
            fh.write(arg)
        reply({"event": "done", "chars": len(arg)})
    elif command == "stall":
        reply({"event": "range", "start": 2, "end": 2})
        time.sleep(3600)
    elif command in ("hold", "keep"):
        _allocate(int(arg))
        if command == "hold":
            time.sleep(3600)
        with open(request["out_path"], "w") as fh:
            fh.write("kept")
        reply({"event": "done", "chars": 4})
    elif command == "hang":
        time.sleep(3600)
    elif command == "exit":
        os._exit(int(arg))
    elif command == "sigkill":
        os.kill(os.getpid(), signal.SIGKILL)
    elif command == "reject":
        raise PdfRejectedError(arg)
    elif command == "raise":
        raise RuntimeError(arg)


def warmup():
    global _warm
    _warm = True
    time.sleep(float(os.environ.get("FAKE_WARMUP_SECONDS", "0")))
    log = os.environ.get("FAKE_WARMUP_LOG")
    if log:
        with open(log, "a") as fh:
            fh.write(f"{os.getpid()}\n")


if __name__ == "__main__":
    serve(handle, warmup, int(sys.argv[sys.argv.index("--reply-fd") + 1]))
