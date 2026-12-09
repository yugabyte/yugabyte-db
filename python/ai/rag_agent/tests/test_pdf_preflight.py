"""Preflight checks on a PDF before Docling converts it (MEKO-1393)."""

import pikepdf
import pypdfium2 as pdfium
import pytest
from PIL import Image

from pdf_fixtures import sectioned_pdf, text_pdf
from pdf_processing.docling_settings import PdfLimits
from pdf_processing.errors import PdfRejectedError
from pdf_processing.pdf_preflight import preflight_pdf

LIMITS = PdfLimits(max_pages=10, max_page_megapixels=150, max_image_megapixels=5,
                   enforce=True)
OBSERVE = PdfLimits(max_pages=10, max_page_megapixels=150, max_image_megapixels=5,
                    enforce=False)


def write(tmp_path, name, data):
    path = tmp_path / name
    path.write_bytes(data)
    return str(path)


def pdf_with_image(tmp_path, width, height, mode="RGB", pages=1, page_size=(612, 792)):
    doc = pdfium.PdfDocument.new()
    for _ in range(pages):
        page = doc.new_page(*page_size)
        image = pdfium.PdfImage.new(doc)
        image.set_bitmap(pdfium.PdfBitmap.from_pil(Image.new(mode, (width, height))))
        image.set_matrix(pdfium.PdfMatrix().scale(*page_size))
        page.insert_obj(image)
        page.gen_content()
    path = str(tmp_path / f"image_{mode}_{width}x{height}x{pages}_{page_size[0]}.pdf")
    doc.save(path)
    return path


def test_a_normal_pdf_passes_with_its_page_count(tmp_path):
    path = write(tmp_path, "ok.pdf", sectioned_pdf(4))
    assert preflight_pdf(path, LIMITS).page_count == 4


def test_not_a_pdf(tmp_path):
    path = write(tmp_path, "junk.pdf", b"this is not a pdf")
    with pytest.raises(PdfRejectedError, match="could not be read as a PDF"):
        preflight_pdf(path, LIMITS)


def test_truncated_pdf(tmp_path):
    data = sectioned_pdf(2)
    path = write(tmp_path, "cut.pdf", data[: len(data) // 3])
    with pytest.raises(PdfRejectedError, match="could not be read as a PDF"):
        preflight_pdf(path, LIMITS)


def test_password_protected(tmp_path):
    plain = write(tmp_path, "plain.pdf", sectioned_pdf(1))
    locked = str(tmp_path / "locked.pdf")
    with pikepdf.open(plain) as pdf:
        pdf.save(locked, encryption=pikepdf.Encryption(owner="o", user="secret"))
    with pytest.raises(PdfRejectedError, match="password-protected"):
        preflight_pdf(locked, LIMITS)


def test_owner_password_only_opens_and_passes(tmp_path):
    # Restricts editing but opens without a password, as viewers do.
    plain = write(tmp_path, "plain.pdf", sectioned_pdf(1))
    restricted = str(tmp_path / "restricted.pdf")
    with pikepdf.open(plain) as pdf:
        pdf.save(restricted, encryption=pikepdf.Encryption(owner="o", user=""))
    assert preflight_pdf(restricted, LIMITS).page_count == 1


def test_too_many_pages(tmp_path):
    path = write(tmp_path, "long.pdf", sectioned_pdf(11))
    with pytest.raises(PdfRejectedError, match="has 11 pages; at most 10"):
        preflight_pdf(path, LIMITS)


def test_too_many_pages_is_rejected_without_opening_a_page(tmp_path, monkeypatch):
    # A PDF of tens of thousands of pages would otherwise be read to the end.
    import pdf_processing.pdf_preflight as preflight
    monkeypatch.setattr(preflight, "_check_page",
                        lambda *a: pytest.fail("opened a page"))
    path = write(tmp_path, "long.pdf", sectioned_pdf(11))
    with pytest.raises(PdfRejectedError, match="has 11 pages; at most 10"):
        preflight_pdf(path, LIMITS)


def test_exactly_the_page_limit_passes(tmp_path):
    path = write(tmp_path, "ten.pdf", sectioned_pdf(10))
    assert preflight_pdf(path, LIMITS).page_count == 10


def test_a_huge_page_is_rejected_even_in_a_short_pdf(tmp_path):
    # 100 x 100 inches: 7200pt square, ~466 MP at OCR scale.
    path = write(tmp_path, "poster.pdf", text_pdf(
        [[(11, "a")], [(11, "b")]], sizes=[(612, 792), (7200, 7200)]))
    with pytest.raises(PdfRejectedError, match="Page 2 is 100 x 100 inches"):
        preflight_pdf(path, LIMITS)


def test_a_huge_embedded_image_is_rejected(tmp_path):
    path = pdf_with_image(tmp_path, 3000, 2000)  # 6 MP, limit is 5
    with pytest.raises(PdfRejectedError, match="3000 x 2000 pixel image"):
        preflight_pdf(path, LIMITS)


def test_an_image_under_the_limit_passes(tmp_path):
    path = pdf_with_image(tmp_path, 2000, 2000)  # 4 MP
    assert preflight_pdf(path, LIMITS).page_count == 1


class TestImageBytes:
    """What each page's images decode to, which sizes the page ranges."""

    def test_a_text_page_costs_nothing(self, tmp_path):
        path = write(tmp_path, "text.pdf", sectioned_pdf(3))
        assert preflight_pdf(path, LIMITS).page_image_bytes == (0, 0, 0)

    @pytest.mark.parametrize("mode, per_pixel", [("RGB", 3), ("L", 1)])
    def test_an_image_costs_its_decoded_size(self, tmp_path, mode, per_pixel):
        path = pdf_with_image(tmp_path, 1000, 800, mode=mode, pages=2)
        assert preflight_pdf(path, LIMITS).page_image_bytes == (
            1000 * 800 * per_pixel,) * 2

    def test_one_entry_per_page_when_a_limit_is_not_enforced(self, tmp_path):
        path = pdf_with_image(tmp_path, 3000, 2000, pages=2)  # over 5 MP
        result = preflight_pdf(path, OBSERVE)
        assert result.page_image_bytes == (3000 * 2000 * 3,) * 2

    def test_a_page_over_the_size_limit_still_counts_its_images(self, tmp_path):
        # 100 x 100 inches: over the page limit, and converted anyway.
        path = pdf_with_image(tmp_path, 1000, 800, page_size=(7200, 7200))
        result = preflight_pdf(path, OBSERVE)
        assert "100 x 100 inches" in result.over_limits[0]
        assert result.page_image_bytes == (1000 * 800 * 3,)


class TestNotEnforced:
    """The default: a PDF over a limit is reported and still converts."""

    def test_over_every_limit_passes_and_lists_each(self, tmp_path):
        pages = [[(11, f"page {n}")] for n in range(11)]
        sizes = [(612, 792)] * 10 + [(7200, 7200)]
        path = write(tmp_path, "long_poster.pdf", text_pdf(pages, sizes=sizes))
        result = preflight_pdf(path, OBSERVE)
        assert result.page_count == 11
        assert len(result.over_limits) == 2
        assert "has 11 pages; at most 10" in result.over_limits[0]
        assert "Page 11 is 100 x 100 inches" in result.over_limits[1]

    def test_a_huge_image_is_reported(self, tmp_path):
        path = pdf_with_image(tmp_path, 3000, 2000)
        result = preflight_pdf(path, OBSERVE)
        assert result.page_count == 1
        assert "3000 x 2000 pixel image" in result.over_limits[0]

    def test_within_the_limits_reports_nothing(self, tmp_path):
        path = write(tmp_path, "ten.pdf", sectioned_pdf(10))
        assert preflight_pdf(path, OBSERVE).over_limits == ()

    def test_unreadable_and_password_protected_are_still_rejected(self, tmp_path):
        with pytest.raises(PdfRejectedError, match="could not be read"):
            preflight_pdf(write(tmp_path, "x.pdf", b"not a pdf"), OBSERVE)
        plain = write(tmp_path, "plain.pdf", sectioned_pdf(1))
        locked = str(tmp_path / "locked.pdf")
        with pikepdf.open(plain) as pdf:
            pdf.save(locked, encryption=pikepdf.Encryption(owner="o", user="u"))
        with pytest.raises(PdfRejectedError, match="password-protected"):
            preflight_pdf(locked, OBSERVE)
