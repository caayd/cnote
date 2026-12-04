// Offscreen PDF text selection test: opens a generated PDF through the real
// QtDocumentController + CanvasWidget, drags across the baked-in text and
// asserts the character boxes highlight, the selection commits as pdfText and
// the copied text is readable - the restored reference behavior
// (Selection.cpp:1360-1452, Clipboard.cpp:73-113).  It also pans a tiled PDF
// page and checks the revealed area shows the PDF.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QImage>
#include <QMouseEvent>
#include <QRegion>

#include "TestScratch.h"
#include "qt/QtDocumentController.h"
#include "shell/AppManager.h"
#include "document/SelectionClipboardQt.h"
#include "ui/CanvasWidget.h"
#include "ui/ChromeStyleQt.h"

namespace {

namespace ui = cnote::ui;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

// Wraps numbered objects into a minimal PDF (one cross-reference table).
std::vector<std::uint8_t> AssemblePdf(const std::vector<std::string>& objects) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<std::size_t> offsets(1, 0);
    for (std::size_t index = 0; index < objects.size(); ++index) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(index + 1U) + " 0 obj\n" + objects[index] + "\nendobj\n";
    }
    const std::size_t xrefOffset = pdf.size();
    pdf += "xref\n0 " + std::to_string(objects.size() + 1U) + "\n0000000000 65535 f \n";
    for (std::size_t index = 1; index < offsets.size(); ++index) {
        std::string offset = std::to_string(offsets[index]);
        pdf += std::string(10U - offset.size(), '0') + offset + " 00000 n \n";
    }
    pdf += "trailer\n<< /Size " + std::to_string(objects.size() + 1U) + " /Root 1 0 R >>\nstartxref\n";
    pdf += std::to_string(xrefOffset) + "\n%%EOF\n";
    return std::vector<std::uint8_t>(pdf.begin(), pdf.end());
}

// A generated PDF with two text lines on every page, same shape as the
// background tests.
std::vector<std::uint8_t> BuildTextPdf(int pageCount = 1) {
    std::vector<std::string> objects;
    objects.push_back("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int index = 0; index < pageCount; ++index) {
        kids += std::to_string(4 + (index * 2)) + " 0 R ";
    }
    objects.push_back("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pageCount) + " >>");
    objects.push_back("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    for (int index = 0; index < pageCount; ++index) {
        const std::string content =
            "BT /F1 24 Tf 72 720 Td (Hello pdf world) Tj ET\n"
            "BT /F1 24 Tf 72 660 Td (Second line here " + std::to_string(index + 1) + ") Tj ET\n";
        objects.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents "
            + std::to_string(5 + (index * 2)) + " 0 R /Resources << /Font << /F1 3 0 R >> >> >>");
        objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream");
    }
    return AssemblePdf(objects);
}

// One page with `lineCount` lines of `columns` characters each: the dense
// fixture for the per-move scan/damage measurements.
std::vector<std::uint8_t> BuildDenseTextPdf(int lineCount, int columns) {
    const std::string pattern = "The quick brown fox jumps over the lazy dog 0123456789 ";
    std::string line;
    while (static_cast<int>(line.size()) < columns) {
        line += pattern;
    }
    line.resize(static_cast<std::size_t>(columns));
    std::string content;
    for (int index = 0; index < lineCount; ++index) {
        const int y = 770 - (index * (740 / std::max(1, lineCount)));
        content += "BT /F1 5 Tf 20 " + std::to_string(y) + " Td (" + line + ") Tj ET\n";
    }
    std::vector<std::string> objects;
    objects.push_back("<< /Type /Catalog /Pages 2 0 R >>");
    objects.push_back("<< /Type /Pages /Kids [4 0 R] /Count 1 >>");
    objects.push_back("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    objects.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 5 0 R"
        " /Resources << /Font << /F1 3 0 R >> >> >>");
    objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream");
    return AssemblePdf(objects);
}

void SendMouse(
    QWidget& widget, QEvent::Type type, const QPointF& logical,
    Qt::MouseButton button, Qt::MouseButtons buttons) {
    QMouseEvent event(type, logical, widget.mapToGlobal(logical.toPoint()), button, buttons, Qt::NoModifier);
    QApplication::sendEvent(&widget, &event);
}

// Highlight pixels over the white page: the accent at alpha 96 blended over
// white, within a rounding tolerance.
int HighlightPixels(const QImage& image) {
    const QColor accent = ui::ChromeColor(ui::Chrome().accent);
    const auto expected = [](int channel) { return 255 + (((channel - 255) * 96) / 255); };
    const int r = expected(accent.red());
    const int g = expected(accent.green());
    const int b = expected(accent.blue());
    int count = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QRgb pixel = image.pixel(x, y);
            if (std::abs(qRed(pixel) - r) <= 3 && std::abs(qGreen(pixel) - g) <= 3 && std::abs(qBlue(pixel) - b) <= 3) {
                ++count;
            }
        }
    }
    return count;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);

    const std::filesystem::path scratch = cnote::test::UniqueScratchPath("cnote-pdf-text");
    std::error_code scratchError;
    std::filesystem::create_directories(scratch, scratchError);
    if (scratchError) {
        std::printf("FAIL: cannot create the scratch directory\n");
        return 1;
    }
    const std::filesystem::path pdfPath = scratch / "text.pdf";
    {
        const std::vector<std::uint8_t> bytes = BuildTextPdf();
        FILE* file = std::fopen(pdfPath.string().c_str(), "wb");
        if (file == nullptr) {
            std::printf("FAIL: cannot write pdf fixture\n");
            return 1;
        }
        std::fwrite(bytes.data(), 1U, bytes.size(), file);
        std::fclose(file);
    }

    cnote::AppManager manager;
    cnote::qt::QtDocumentController controller(manager);
    std::string error;
    Check(controller.OpenFile(pdfPath, &error), "generated PDF opens through the controller");
    if (!error.empty()) {
        std::printf("open error: %s\n", error.c_str());
    }
    const cnote::Document& document = controller.DocumentRef();
    Check(document.PageCount() == 1U, "the pdf has one page");
    Check(document.PageAt(0).sourcePdfPageIndex >= 0, "page 0 is backed by a pdf source");

    // A custom accent: the highlight must follow it, not a fixed colour.
    ui::SetChromeTheme(cnote::settings::Theme::Dark, 0xFFFF6A00U);
    ui::CanvasWidget canvas(controller);
    canvas.SetPdfBackgroundProvider(controller.PdfBackground());
    canvas.resize(1200, 900);
    canvas.show();
    QCoreApplication::processEvents();
    canvas.SetTool(ui::Tool::Select);
    canvas.SetZoom(1.0f);
    QCoreApplication::processEvents();
    canvas.CenterOnPage(0);
    canvas.repaint();

    const ui::CanvasPageView view = canvas.CalculatePageView(0);
    Check(view.valid, "page view is valid");
    Check(controller.PdfTextCharBoxesFor(0) != nullptr
              && !controller.PdfTextCharBoxesFor(0)->empty(),
          "char boxes extract for page 0");
    if (!view.valid) {
        std::printf("%d PDF TEXT CHECK(S) FAILED\n", g_failures);
        return 1;
    }

    const std::vector<cnote::PdfTextCharBox>& boxes = *controller.PdfTextCharBoxesFor(0);
    const cnote::PdfTextCharBox& first = boxes.front();
    const QPointF textPoint(
        view.rect.left() + ((first.left + first.right) * 0.5f * view.scale),
        view.rect.top() + ((first.top + first.bottom) * 0.5f * view.scale));
    const QPointF blankPoint(
        view.rect.left() + (view.scale * (document.PageAt(0).width * 0.5f)),
        view.rect.top() + (view.scale * 80.0f));

    // Hit test: the text char reports the page, blank paper does not.
    Check(canvas.PageWithPdfTextAt(textPoint).has_value(), "cursor on a char box reports pdf text");
    Check(!canvas.PageWithPdfTextAt(blankPoint).has_value(), "cursor on blank paper reports no pdf text");

    // Drag from the first character into the second line: a pdf text range
    // commits, not an object selection.
    const std::size_t lastIndex = boxes.size() - 1U;
    const cnote::PdfTextCharBox& last = boxes[lastIndex];
    const QPointF dragEnd(
        view.rect.left() + ((last.left + last.right) * 0.5f * view.scale),
        view.rect.top() + ((last.top + last.bottom) * 0.5f * view.scale));

    SendMouse(canvas, QEvent::MouseButtonPress, textPoint, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, textPoint + QPointF(30.0, 20.0), Qt::NoButton, Qt::LeftButton);
    QCoreApplication::processEvents();
    canvas.repaint();
    const int livePixels = HighlightPixels(canvas.grab().toImage());
    std::printf("LIVE-HIGHLIGHT pixels=%d\n", livePixels);
    Check(livePixels > 0, "the drag highlights covered pdf characters live");

    SendMouse(canvas, QEvent::MouseMove, dragEnd, Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, dragEnd, Qt::LeftButton, Qt::NoButton);
    QCoreApplication::processEvents();
    canvas.repaint();

    const ui::PageSelection& selection = controller.SelectionFor(0);
    std::printf("PDF-SELECT chars=%zu strokes=%zu texts=%zu\n",
                selection.pdfText.size(), selection.strokes.size(), selection.texts.size());
    Check(selection.pdfText.size() == boxes.size(), "the whole text range is selected");
    Check(selection.strokes.empty() && selection.texts.empty()
              && selection.images.empty() && selection.latexes.empty(),
          "pdf text selection carries no object indices");

    const QImage committedImage = canvas.grab().toImage();
    const int committedPixels = HighlightPixels(committedImage);
    Check(committedPixels > 0, "the committed selection paints the highlight");
    // The highlight sits behind the baked text: with every char selected, the
    // glyphs' cores stay black instead of taking the accent's tint.
    int darkest = 255;
    const QRect pageRect = view.rect.toAlignedRect().intersected(committedImage.rect());
    for (int y = pageRect.top(); y <= pageRect.bottom(); ++y) {
        for (int x = pageRect.left(); x <= pageRect.right(); ++x) {
            const QRgb pixel = committedImage.pixel(x, y);
            darkest = std::min(darkest, std::max({ qRed(pixel), qGreen(pixel), qBlue(pixel) }));
        }
    }
    std::printf("HIGHLIGHTED-TEXT darkest=%d\n", darkest);
    Check(darkest <= 16, "highlighted text stays black (the highlight paints behind it)");

    // Copy path: the selected text assembles in document order with a line
    // break between the two lines.
    const QString copied = controller.SelectedPdfText();
    std::printf("PDF-TEXT copied='%s'\n", copied.toUtf8().constData());
    Check(copied.contains(QStringLiteral("Hello pdf world")), "copied text contains line one");
    Check(copied.contains(QStringLiteral("Second line here")), "copied text contains line two");
    Check(copied.contains(QLatin1Char('\n')), "a line break separates the two lines");
    Check(controller.HasSelectedPdfText(), "the selection reports as pdf text");

    // The clipboard branch publishes plain text (offscreen QClipboard mirrors
    // the app clipboard in-process).
    Check(cnote::clipboard::WritePlainText(copied),
          "WritePlainText accepts the pdf selection");
    if (QClipboard* clip = QGuiApplication::clipboard()) {
        Check(clip->text().contains(QStringLiteral("Hello pdf world")),
              "the clipboard holds the pdf text");
    }

    // Delete clears a pdf selection without recording an undo step.
    const bool undoBefore = controller.CanUndo();
    Check(controller.RemoveSelection(), "RemoveSelection clears the pdf selection");
    Check(!controller.HasSelectedPdfText() && controller.SelectionFor(0).pdfText.empty(),
          "the pdf selection is gone");
    Check(controller.CanUndo() == undoBefore, "clearing pdf text records no undo step");
    canvas.repaint();
    Check(HighlightPixels(canvas.grab().toImage()) == 0, "the highlight is gone after clearing");

    // A drag that starts on blank paper keeps the object path (no pdfText).
    SendMouse(canvas, QEvent::MouseButtonPress, blankPoint, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, blankPoint + QPointF(60.0, 60.0), Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, blankPoint + QPointF(60.0, 60.0), Qt::LeftButton, Qt::NoButton);
    QCoreApplication::processEvents();
    Check(controller.SelectionFor(0).pdfText.empty(),
          "a drag off the text is an ordinary (empty) object selection");

    // Copied-text ordering, fed with the same char shapes PDFium emits for
    // word gaps and line ends: degenerate (zero-area) space and \r/\n boxes.
    // The regression this pins copied "fractionF" and broke "Design]In" and
    // dropped real line breaks in Homework-3.pdf.
    {
        ui::PageSelection crafted;
        const auto charBox = [](std::uint32_t unicode, float left, float right, float top, float bottom) {
            return cnote::PdfTextCharBox { unicode, left, top, right, bottom };
        };
        // "ab cd" where the space is a zero-width box, \r\n, then "ef" whose
        // own gap needs no geometric break (the \r\n supplies it).
        crafted.pdfText = {
            charBox(u'a', 10.0f, 15.0f, 0.0f, 10.0f),
            charBox(u'b', 15.0f, 20.0f, 0.0f, 10.0f),
            charBox(u' ', 20.0f, 20.0f, 10.0f, 10.0f),
            charBox(u'c', 25.0f, 30.0f, 0.0f, 10.0f),
            charBox(u'd', 30.0f, 35.0f, 0.0f, 10.0f),
            charBox(u'\r', 35.0f, 35.0f, 10.0f, 10.0f),
            charBox(u'\n', 35.0f, 35.0f, 10.0f, 10.0f),
            charBox(u'e', 10.0f, 15.0f, 20.0f, 30.0f),
            charBox(u'f', 15.0f, 20.0f, 20.0f, 30.0f),
        };
        controller.SelectObjects(0, crafted);
        const QString ordered = controller.SelectedPdfText();
        Check(ordered == QStringLiteral("ab cd\nef"),
              "real \\r\\n markers collapse to one break and zero-width spaces survive: '"
              + ordered.toUtf8().toStdString() + "'");

        // A PDF without \r\n markers still breaks geometrically: second line
        // drops below the first and wraps back to the left margin.
        ui::PageSelection geometric;
        geometric.pdfText = {
            charBox(u'x', 10.0f, 15.0f, 0.0f, 10.0f),
            charBox(u'y', 40.0f, 45.0f, 30.0f, 40.0f),
        };
        controller.SelectObjects(0, geometric);
        Check(controller.SelectedPdfText() == QStringLiteral("x\ny"),
              "the geometric line-break fallback still applies without markers");
        controller.ClearSelection();
    }

    // --- Cached probes, resolved endpoints, narrowed live damage -
    {
        const std::filesystem::path densePath = scratch / "dense.pdf";
        {
            const std::vector<std::uint8_t> bytes = BuildDenseTextPdf(60, 120);
            FILE* file = std::fopen(densePath.string().c_str(), "wb");
            Check(file != nullptr, "the dense text fixture is writable");
            if (file != nullptr) {
                std::fwrite(bytes.data(), 1U, bytes.size(), file);
                std::fclose(file);
            }
        }
        cnote::qt::QtDocumentController denseController(manager);
        std::string denseError;
        Check(denseController.OpenFile(densePath, &denseError), "the dense PDF opens");
        const std::vector<cnote::PdfTextCharBox>* denseBoxes =
            denseController.PdfTextCharBoxesFor(0);
        Check(denseBoxes != nullptr && denseBoxes->size() > 2000U,
            "the dense fixture extracts thousands of character boxes");
        if (denseBoxes != nullptr && denseBoxes->size() > 2000U) {
            ui::CanvasWidget dragCanvas(denseController);
            dragCanvas.SetPdfBackgroundProvider(denseController.PdfBackground());
            dragCanvas.resize(1200, 900);
            dragCanvas.show();
            QCoreApplication::processEvents();
            dragCanvas.SetTool(ui::Tool::Select);
            dragCanvas.SetZoom(1.0f);
            QCoreApplication::processEvents();
            dragCanvas.CenterOnPage(0);
            dragCanvas.repaint();
            const ui::CanvasPageView denseView = dragCanvas.CalculatePageView(0);
            Check(denseView.valid, "the dense page view is valid");
            const cnote::Document& denseDocument = denseController.DocumentRef();
            const auto boxCenter = [&](std::size_t index) {
                const cnote::PdfTextCharBox& box = (*denseBoxes)[index];
                return QPointF(
                    denseView.rect.left() + ((box.left + box.right) * 0.5f * denseView.scale),
                    denseView.rect.top() + ((box.top + box.bottom) * 0.5f * denseView.scale));
            };
            const auto boxArea = [&](std::size_t index) {
                const cnote::PdfTextCharBox& box = (*denseBoxes)[index];
                const qreal width = ((box.right - box.left) * denseView.scale) + 3.5;
                const qreal height = ((box.bottom - box.top) * denseView.scale) + 3.5;
                return width * height;
            };
            // The page's bottom margin is guaranteed blank.
            const QPointF blank(
                denseView.rect.left() + (450.0 * denseView.scale),
                denseView.rect.top() + ((denseDocument.PageAt(0).height - 5.0f) * denseView.scale));

            // A completed probe, hit or miss, is reused at the same position.
            const std::uint64_t probeScans = dragCanvas.PdfTextProbeScanCount();
            Check(!dragCanvas.PageWithPdfTextAt(blank).has_value(), "the margin is a probe miss");
            Check(!dragCanvas.PageWithPdfTextAt(blank).has_value(), "a repeated miss reuses the probe");
            Check(dragCanvas.PdfTextProbeScanCount() == probeScans + 1U,
                "a repeated miss scans the character boxes once");
            const std::uint64_t hitScans = dragCanvas.PdfTextProbeScanCount();
            Check(dragCanvas.PageWithPdfTextAt(boxCenter(0)).has_value(), "a glyph centre is a probe hit");
            Check(dragCanvas.PageWithPdfTextAt(boxCenter(0)).has_value(), "a repeated hit reuses the probe");
            Check(dragCanvas.PdfTextProbeScanCount() == hitScans + 1U,
                "a repeated hit scans the character boxes once");

            // Drag from glyph 1, landing inside the next glyph each move.
            constexpr int kMoves = 12;
            constexpr std::size_t kFirst = 1U;
            const std::uint64_t pressProbes = dragCanvas.PdfTextProbeScanCount();
            const std::uint64_t pressNearest = dragCanvas.PdfTextNearestScanCount();
            SendMouse(dragCanvas, QEvent::MouseButtonPress, boxCenter(kFirst), Qt::LeftButton, Qt::LeftButton);
            Check(dragCanvas.PdfTextProbeScanCount() == pressProbes + 1U,
                "the press probes the anchor once");
            Check(dragCanvas.PdfTextNearestScanCount() == pressNearest + 1U,
                "the anchor is resolved once at press (the current point reuses it)");
            // Flush the press's own full update before measuring samples.
            QCoreApplication::processEvents();
            const std::uint64_t moveProbes = dragCanvas.PdfTextProbeScanCount();
            const std::uint64_t moveNearest = dragCanvas.PdfTextNearestScanCount();
            qreal maxGlyphArea = boxArea(kFirst);
            std::uint64_t maxDamage = 0;
            std::uint64_t maxPaintArea = 0;
            const auto started = std::chrono::steady_clock::now();
            for (int move = 1; move <= kMoves; ++move) {
                const std::size_t index = kFirst + static_cast<std::size_t>(move);
                maxGlyphArea = std::max(maxGlyphArea, boxArea(index));
                SendMouse(dragCanvas, QEvent::MouseMove, boxCenter(index), Qt::NoButton, Qt::LeftButton);
                maxDamage = std::max(maxDamage, dragCanvas.LastTransientRepaintArea());
                // processEvents delivers the queued update() region, unlike
                // repaint() which forces a full-widget paint.
                QCoreApplication::processEvents();
                std::uint64_t paintArea = 0;
                for (const QRect& part : dragCanvas.LastPaintRegion()) {
                    paintArea += static_cast<std::uint64_t>(part.width())
                        * static_cast<std::uint64_t>(part.height());
                }
                maxPaintArea = std::max(maxPaintArea, paintArea);
            }
            const double elapsedMicros = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - started).count();
            Check(dragCanvas.PdfTextProbeScanCount() == moveProbes,
                "moves do not re-probe the anchor");
            Check(dragCanvas.PdfTextNearestScanCount() == moveNearest + static_cast<std::uint64_t>(kMoves),
                "one endpoint resolution per move, and paint resolves none");

            const std::uint64_t pageArea = static_cast<std::uint64_t>(
                denseView.rect.width() * denseView.rect.height());
            std::printf("DENSE-DRAG boxes=%zu moves=%d us_per_move=%.1f max_damage=%llu"
                        " max_paint=%llu page_area=%llu\n",
                denseBoxes->size(), kMoves, elapsedMicros / kMoves,
                static_cast<unsigned long long>(maxDamage),
                static_cast<unsigned long long>(maxPaintArea),
                static_cast<unsigned long long>(pageArea));
            Check(maxDamage > 0U, "a glyph change queues damage");
            Check(maxDamage <= static_cast<std::uint64_t>((6.0 * maxGlyphArea) + 64.0),
                "per-move damage is bounded by the changed glyphs");
            Check(maxDamage < pageArea / 4U, "per-move damage is far below a page repaint");
            Check(maxPaintArea < pageArea / 4U, "the actual paint region is far below a page repaint");

            // The narrowed paint must cover every pixel a full repaint changes.
            dragCanvas.update();
            dragCanvas.repaint();
            const QImage beforeImage = dragCanvas.grab().toImage();
            const std::size_t parityIndex = kFirst + static_cast<std::size_t>(kMoves) + 1U;
            SendMouse(dragCanvas, QEvent::MouseMove, boxCenter(parityIndex), Qt::NoButton, Qt::LeftButton);
            QCoreApplication::processEvents();
            const QRegion narrowPaint = dragCanvas.LastPaintRegion();
            const std::uint64_t parityNearest = dragCanvas.PdfTextNearestScanCount();
            dragCanvas.update();
            dragCanvas.repaint();
            const QImage fullImage = dragCanvas.grab().toImage();
            Check(beforeImage.size() == fullImage.size(), "the parity images share a size");
            QRegion changed;
            if (beforeImage.size() == fullImage.size()) {
                for (int y = 0; y < beforeImage.height(); ++y) {
                    int run = -1;
                    for (int x = 0; x < beforeImage.width(); ++x) {
                        if (beforeImage.pixel(x, y) != fullImage.pixel(x, y)) {
                            if (run < 0) {
                                run = x;
                            }
                        } else if (run >= 0) {
                            changed += QRect(run, y, x - run, 1);
                            run = -1;
                        }
                    }
                    if (run >= 0) {
                        changed += QRect(run, y, beforeImage.width() - run, 1);
                    }
                }
            }
            const qreal dpr = dragCanvas.devicePixelRatioF();
            QRegion narrowPaintDevice;
            for (const QRect& part : narrowPaint) {
                narrowPaintDevice += QRectF(part.x() * dpr, part.y() * dpr,
                    part.width() * dpr, part.height() * dpr).toAlignedRect();
            }
            Check(!changed.isEmpty(), "the parity move changed pixels");
            Check(changed.subtracted(narrowPaintDevice).isEmpty(),
                "the narrowed paint region covers every changed pixel");

            // Releasing reuses both resolved endpoints and commits the range.
            SendMouse(dragCanvas, QEvent::MouseButtonRelease, boxCenter(parityIndex),
                Qt::LeftButton, Qt::NoButton);
            Check(dragCanvas.PdfTextNearestScanCount() == parityNearest,
                "commit reuses the resolved endpoints instead of rescanning");
            QCoreApplication::processEvents();
            const ui::PageSelection& denseSelection = denseController.SelectionFor(0);
            const std::size_t expectedCount = parityIndex - kFirst + 1U;
            Check(denseSelection.pdfText.size() == expectedCount,
                "the commit selects exactly the dragged box range");
            bool sameRange = denseSelection.pdfText.size() == expectedCount;
            for (std::size_t offset = 0; sameRange && offset < expectedCount; ++offset) {
                const cnote::PdfTextCharBox& expected = (*denseBoxes)[kFirst + offset];
                const cnote::PdfTextCharBox& actual = denseSelection.pdfText[offset];
                sameRange = actual.unicode == expected.unicode
                    && actual.left == expected.left && actual.top == expected.top
                    && actual.right == expected.right && actual.bottom == expected.bottom;
            }
            Check(sameRange, "the committed boxes are the dragged characters, in order");

            // A blank anchor's miss is cached too: the drag never re-probes it.
            denseController.ClearSelection();
            dragCanvas.repaint();
            const QPointF blankDragStart = blank + QPointF(12.0, 0.0);
            const std::uint64_t blankProbes = dragCanvas.PdfTextProbeScanCount();
            SendMouse(dragCanvas, QEvent::MouseButtonPress, blankDragStart, Qt::LeftButton, Qt::LeftButton);
            Check(dragCanvas.PdfTextProbeScanCount() == blankProbes + 1U,
                "a blank anchor probes once");
            for (int move = 1; move <= 3; ++move) {
                SendMouse(dragCanvas, QEvent::MouseMove,
                    blankDragStart + QPointF(10.0 * move, 0.0), Qt::NoButton, Qt::LeftButton);
                dragCanvas.repaint();
            }
            Check(dragCanvas.PdfTextProbeScanCount() == blankProbes + 1U,
                "the missed anchor is not re-probed on moves");
            SendMouse(dragCanvas, QEvent::MouseButtonRelease, blankDragStart + QPointF(30.0, 0.0),
                Qt::LeftButton, Qt::NoButton);
            Check(denseController.SelectionFor(0).pdfText.empty(),
                "the blank drag commits no pdf text");
        }
        std::error_code denseEc;
        std::filesystem::remove(densePath, denseEc);
    }

    // --- one text-cache miss evicts one entry, not the whole cache ----------
    std::error_code ec;
    {
        const std::filesystem::path manyPath = scratch / "many.pdf";
        {
            const std::vector<std::uint8_t> bytes = BuildTextPdf(70);
            FILE* file = std::fopen(manyPath.string().c_str(), "wb");
            Check(file != nullptr, "the 70-page text fixture is writable");
            if (file != nullptr) {
                std::fwrite(bytes.data(), 1U, bytes.size(), file);
                std::fclose(file);
            }
        }
        cnote::qt::QtDocumentController evictionController(manager);
        std::string evictionError;
        Check(evictionController.OpenFile(manyPath, &evictionError),
              "the 70-page PDF opens through a fresh controller");
        Check(evictionController.DocumentRef().PageCount() == 70U,
              "the eviction fixture has 70 pages");
        const std::uint64_t base = evictionController.PdfTextExtractionCount();
        for (std::size_t page = 0; page < 64U; ++page) {
            Check(evictionController.PdfTextCharBoxesFor(page) != nullptr,
                  "each page of the eviction fixture extracts text");
        }
        Check(evictionController.PdfTextExtractionCount() == base + 64U,
              "64 pages fill the text cache with one extraction each");
        Check(evictionController.PdfTextCharBoxesFor(0) != nullptr
                && evictionController.PdfTextExtractionCount() == base + 64U,
              "a cached page is a cache hit");
        Check(evictionController.PdfTextCharBoxesFor(64) != nullptr
                && evictionController.PdfTextExtractionCount() == base + 65U,
              "one miss at capacity evicts a single entry instead of clearing the cache");
        Check(evictionController.PdfTextCharBoxesFor(0) != nullptr
                && evictionController.PdfTextExtractionCount() == base + 65U,
              "the recently used page survives the single-entry eviction");
        Check(evictionController.PdfTextCharBoxesFor(1) != nullptr
                && evictionController.PdfTextExtractionCount() == base + 66U,
              "the least recently used page was the one evicted");

        // The hover probe never waits on PDFium: an uncached page answers
        // "not ready", extracts once in the background, then serves the same
        // cached boxes the blocking query returns.
        int readySignals = 0;
        QObject::connect(&evictionController, &cnote::qt::QtDocumentController::PdfTextReady,
            [&readySignals]() { ++readySignals; });
        const std::uint64_t beforeBackground = evictionController.PdfTextExtractionCount();
        Check(evictionController.PdfTextCharBoxesIfReady(66) == nullptr, "an uncached page is not ready at once");
        Check(evictionController.PdfTextCharBoxesIfReady(66) == nullptr
                && evictionController.PdfTextExtractionCount() == beforeBackground + 1U,
              "a repeated probe while extracting queues no second extraction");
        QElapsedTimer readyTimer;
        readyTimer.start();
        while (readySignals == 0 && readyTimer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        Check(readySignals == 1, "the background extraction reports once");
        const std::vector<cnote::PdfTextCharBox>* background = evictionController.PdfTextCharBoxesIfReady(66);
        Check(background != nullptr && !background->empty(), "the background extraction found the page's text");
        Check(background == evictionController.PdfTextCharBoxesFor(66)
                && evictionController.PdfTextExtractionCount() == beforeBackground + 1U,
              "the blocking query serves the background result without extracting again");
        std::filesystem::remove(manyPath, ec);
    }

    // Panning a PDF page tiled at max zoom: every tile carries the PDF
    // background over its whole rect, so the area a pan reveals matches a
    // cold render of the same view instead of showing blank paper until the
    // zoom changes.
    {
        const std::filesystem::path tiledPath = scratch / "tiled.pdf";
        {
            const std::vector<std::uint8_t> bytes = BuildDenseTextPdf(60, 120);
            FILE* file = std::fopen(tiledPath.string().c_str(), "wb");
            Check(file != nullptr, "the tiled-pan fixture is writable");
            if (file != nullptr) {
                std::fwrite(bytes.data(), 1U, bytes.size(), file);
                std::fclose(file);
            }
        }
        cnote::qt::QtDocumentController tiledController(manager);
        std::string tiledError;
        Check(tiledController.OpenFile(tiledPath, &tiledError), "the tiled-pan PDF opens");
        // Shows the page at max zoom, moved by `pan` before any tile renders,
        // and settles the zoom session so the paints render tiles at this scale.
        const auto showTiled = [&tiledController](ui::CanvasWidget& view, const QPointF& pan) {
            view.SetPdfBackgroundProvider(tiledController.PdfBackground());
            view.resize(1200, 900);
            view.show();
            QCoreApplication::processEvents();
            view.SetZoom(ui::CanvasWidget::kMaxZoom);
            view.CenterOnPage(0);
            view.PanBy(pan);
            QElapsedTimer settle;
            settle.start();
            while (settle.elapsed() < 250) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            }
            view.repaint();
        };
        // The fixture's text sits on the page's left side: pan right and down
        // so the revealed strip lies inside tiles the first view only partly
        // showed.
        const QPointF pan(500.0, 400.0);
        ui::CanvasWidget panned(tiledController);
        showTiled(panned, QPointF());
        Check(panned.CachedTileCount() > 0U, "max zoom tiles the PDF page");
        panned.PanBy(pan);
        panned.repaint();
        const QImage pannedImage = panned.grab().toImage();

        ui::CanvasWidget cold(tiledController);
        showTiled(cold, pan);
        const QImage coldImage = cold.grab().toImage();

        // Text pixels of the cold view that `image` shows as blank paper.
        int coldInk = 0;
        const auto missingInk = [&coldImage, &coldInk](const QImage& image) {
            int missing = 0;
            coldInk = 0;
            if (coldImage.size() != image.size()) {
                return -1;
            }
            for (int y = 0; y < coldImage.height(); ++y) {
                for (int x = 0; x < coldImage.width(); ++x) {
                    if (qGray(coldImage.pixel(x, y)) < 96) {
                        ++coldInk;
                        missing += qGray(image.pixel(x, y)) > 240 ? 1 : 0;
                    }
                }
            }
            return missing;
        };
        const int pannedMissing = missingInk(pannedImage);
        std::printf("TILED-PDF-PAN coldInk=%d missingInk=%d\n", coldInk, pannedMissing);
        Check(coldInk > 1000, "the cold view shows the PDF text");
        Check(pannedMissing == 0, "a pan over cached tiles shows the PDF text a cold render shows");

        // The same pan with the page rasters rendered on the background
        // worker (its own PDF source, adopted back into the canvas cache).
        ui::CanvasWidget background(tiledController);
        background.SetBackgroundRendering(true);
        showTiled(background, QPointF());
        background.FinishPendingRenders();
        background.PanBy(pan);
        static_cast<void>(background.grab());
        background.FinishPendingRenders();
        const int backgroundMissing = missingInk(background.grab().toImage());
        std::printf("TILED-PDF-PAN background missingInk=%d\n", backgroundMissing);
        Check(backgroundMissing == 0, "background-rendered PDF tiles show the text a cold render shows");
        std::filesystem::remove(tiledPath, ec);
    }

    std::filesystem::remove(pdfPath, ec);
    std::filesystem::remove_all(scratch, ec);
    std::printf(g_failures == 0 ? "ALL PDF TEXT CHECKS PASSED\n" : "%d PDF TEXT CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
