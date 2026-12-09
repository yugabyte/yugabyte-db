"""Small PDFs written by hand, for the PDF conversion tests.

No PDF library in requirements.txt can write text, and checked-in binaries
would hide what each test depends on.
"""

from typing import List, Optional, Sequence, Tuple


def _escape(text: str) -> str:
    return text.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


def _page_stream(lines: Sequence[Tuple[int, str]], height: float) -> bytes:
    """(font size, text) lines, top to bottom; size >= 16 is a bold heading."""
    out = ["BT"]
    y = height - 72
    for size, text in lines:
        font = "/F2" if size >= 16 else "/F1"
        out.append(f"{font} {size} Tf 1 0 0 1 72 {y:.0f} Tm ({_escape(text)}) Tj")
        y -= size * 1.8
    out.append("ET")
    return "\n".join(out).encode("latin-1")


def text_pdf(pages: List[Sequence[Tuple[int, str]]],
             page_size: Tuple[float, float] = (612, 792),
             sizes: Optional[List[Tuple[float, float]]] = None) -> bytes:
    """A PDF with a text layer, one entry of ``pages`` per page.

    ``sizes`` overrides ``page_size`` per page.
    """
    objs: List[bytes] = []

    def add(body: bytes) -> int:
        objs.append(body)
        return len(objs)

    catalog = add(b"")  # filled in below
    pages_obj = add(b"")
    f1 = add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    f2 = add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>")
    kids = []
    for i, lines in enumerate(pages):
        w, h = sizes[i] if sizes else page_size
        stream = _page_stream(lines, h)
        content = add(b"<< /Length %d >>\nstream\n" % len(stream) + stream
                      + b"\nendstream")
        kids.append(add(
            b"<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %d %d] "
            b"/Resources << /Font << /F1 %d 0 R /F2 %d 0 R >> >> "
            b"/Contents %d 0 R >>" % (pages_obj, w, h, f1, f2, content)))
    objs[catalog - 1] = b"<< /Type /Catalog /Pages %d 0 R >>" % pages_obj
    objs[pages_obj - 1] = (b"<< /Type /Pages /Kids [%s] /Count %d >>" % (
        b" ".join(b"%d 0 R" % k for k in kids), len(kids)))

    out = bytearray(b"%PDF-1.7\n")
    offsets = []
    for n, body in enumerate(objs, start=1):
        offsets.append(len(out))
        out += b"%d 0 obj\n" % n + body + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for off in offsets:
        out += b"%010d 00000 n \n" % off
    out += (b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, catalog, xref))
    return bytes(out)


def sectioned_pdf(page_count: int) -> bytes:
    """Each page opens a numbered section with a heading and two paragraphs."""
    pages = []
    for n in range(1, page_count + 1):
        pages.append([
            (20, f"Section {n} heading"),
            (11, f"This is the first paragraph of section {n}, which is about"),
            (11, f"topic number {n} and nothing else in this document."),
            (11, ""),
            (11, f"Second paragraph of section {n} closes the page."),
        ])
    return text_pdf(pages)
