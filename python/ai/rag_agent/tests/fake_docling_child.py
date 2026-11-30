"""A Docling child that does what the request's file tells it to.

Runs the real request loop (docling_child.serve) without Docling, so the
supervisor tests exercise a real process: its memory, its exit and its pipe.
The file at pdf_path holds one command:

    ok <text>          reply with <text> as the Markdown, after 3 progress events
    hold <MiB>         allocate and keep <MiB>, then wait to be killed
    keep <MiB>         allocate and keep <MiB>, then succeed
    hang               never reply
    exit <code>        exit with <code> part way through
    sigkill            kill itself with SIGKILL, as the OOM killer would
    reject <message>   fail preflight
    raise <message>    raise an ordinary error
"""

import os
import signal
import sys
import time

from pdf_processing.docling_child import serve
from pdf_processing.errors import PdfRejectedError

_kept = []


def _allocate(mib: int) -> None:
    block = bytearray(mib << 20)
    for i in range(0, len(block), 4096):  # touch every page so it is resident
        block[i] = 1
    _kept.append(block)


def handle(request, reply):
    with open(request["pdf_path"]) as fh:
        command, _, arg = fh.read().strip().partition(" ")
    reply({"event": "preflight", "page_count": 3})
    reply({"event": "progress", "pages_done": 1, "page_count": 3})
    if command == "ok":
        for done in (2, 3):
            reply({"event": "progress", "pages_done": done, "page_count": 3})
        with open(request["out_path"], "w") as fh:
            fh.write(arg)
        reply({"event": "done", "chars": len(arg)})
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


if __name__ == "__main__":
    serve(handle, lambda: None, int(sys.argv[sys.argv.index("--reply-fd") + 1]))
