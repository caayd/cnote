// Deterministic offscreen canvas geometry/placement test (migration plan
// steps 3.1-3.3): widget geometry is Qt logical pixels, document geometry is
// page units, and render::PageRenderParams::devicePixelRatio is used only to
// allocate raster surfaces.
//
// Reported defect: "actions' preview ... and result ... ends up in the wrong
// area/size seemingly dependent on the canvas' zoom level (might also be dpi
// related)".  This test drives the real CanvasWidget + QtDocumentController
// through Qt input events at the DPR selected by QT_SCALE_FACTOR (the suite
// registers dpr 1.0 and 1.75 runs of the same binary) and at several zoom
// levels, asserting:
//   (a) a known widget point converts to the expected page coordinates,
//   (b) a committed stroke stores the page coordinates that were drawn
//       (tolerance: one logical pixel converted to page units),
//   (c) the transient live-stroke preview lands on the same device pixels as
//       the stroke after it has been composited into the cached page raster,
//   (d) the text/LaTeX edit overlay sits at the committed object's page rect.
//
// These four things are exactly what a DPR applied twice (or not at all) in
// the raster composite would break, so the test fails on the pre-fix code at
// non-1 DPR and passes afterwards.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <thread>

#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QImage>
#include <QMouseEvent>
#include <QPointingDevice>
#include <QTabletEvent>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QTextEdit>
#include <QWidget>

#include "Document.h"
#include "latex/LatexEngine.h"
#include "qt/QtDocumentController.h"
#include "render/PageRecolor.h"
#include "shell/AppManager.h"
#include "Unicode.h"
#include "text/TextEditingQt.h"
#include "text/TextLayoutQt.h"
#include <QTextBlock>
#include <QKeyEvent>
#include "ui/CanvasWidget.h"
#include "ui/PageDefaultsQt.h"

namespace {

namespace text = cnote::text;
namespace ui = cnote::ui;
using cnote::Vec2;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

void CheckNear(bool condition, const std::string& what, double actual, double expected, double tolerance) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s (actual=%.4f expected=%.4f tol=%.4f)\n", what.c_str(), actual, expected, tolerance);
    }
}

void Pump(int milliseconds) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < milliseconds) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

void SendMouse(
    QWidget& widget, QEvent::Type type, const QPointF& logical,
    Qt::MouseButton button, Qt::MouseButtons buttons) {
    QMouseEvent event(type, logical, widget.mapToGlobal(logical.toPoint()), button, buttons, Qt::NoModifier);
    QApplication::sendEvent(&widget, &event);
}

struct InkBox {
    int x0 = 1 << 30;
    int y0 = 1 << 30;
    int x1 = -1;
    int y1 = -1;
    int count = 0;
    [[nodiscard]] bool valid() const { return count > 0; }
};

std::string FormatBox(const InkBox& box) {
    char buffer[80] = {};
    if (!box.valid()) {
        std::snprintf(buffer, sizeof(buffer), "<none>");
        return buffer;
    }
    std::snprintf(buffer, sizeof(buffer), "[%d,%d..%d,%d] ink=%d", box.x0, box.y0, box.x1, box.y1, box.count);
    return buffer;
}

// Ink of the pure-red test stroke on the white blank page.
InkBox RedInk(const QImage& image) {
    InkBox box;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QRgb pixel = image.pixel(x, y);
            if (qRed(pixel) > 150 && qGreen(pixel) < 120 && qBlue(pixel) < 120) {
                box.x0 = std::min(box.x0, x);
                box.y0 = std::min(box.y0, y);
                box.x1 = std::max(box.x1, x);
                box.y1 = std::max(box.y1, y);
                ++box.count;
            }
        }
    }
    return box;
}

bool BoxNear(const InkBox& a, const InkBox& b, int tolerance) {
    return a.valid() && b.valid()
        && std::abs(a.x0 - b.x0) <= tolerance
        && std::abs(a.y0 - b.y0) <= tolerance
        && std::abs(a.x1 - b.x1) <= tolerance
        && std::abs(a.y1 - b.y1) <= tolerance;
}

void TypeText(QWidget& widget, const QString& text) {
    for (const QChar character : text) {
        QKeyEvent press(QEvent::KeyPress, 0, Qt::NoModifier, QString(character));
        QApplication::sendEvent(&widget, &press);
        QKeyEvent release(QEvent::KeyRelease, 0, Qt::NoModifier, QString(character));
        QApplication::sendEvent(&widget, &release);
    }
}

// --- Page-layout parity oracle ---------------------------------------------
//
// The pre-cache CanvasWidget::CalculatePageViews, kept verbatim (same float
// expressions, same integer rounding) so a long document at several zooms and
// fractional pans can be compared view for view.  The cached layout must
// reproduce every CanvasPageView exactly.
struct ReferencePageView {
    std::size_t pageIndex = 0;
    QRectF rect {};
    float scale = 1.0f;
    bool valid = false;
};

std::vector<ReferencePageView> ReferencePageViews(
    const cnote::Document& document, const QRectF& canvasRect, float zoom,
    float panX, float panY, float referenceWidth) {
    const float canvasWidth = std::max(1.0f, static_cast<float>(canvasRect.width()));
    float widestPage = 1.0f;
    for (std::size_t index = 0; index < document.PageCount(); ++index) {
        widestPage = std::max(widestPage, document.PageAt(index).width);
    }
    const float fitScale =
        (referenceWidth - static_cast<float>(ui::CanvasWidget::kZoomReferenceInset)) / widestPage;
    // kMinimumPageScale, kept out of the public header.
    const float scale = std::max(0.1f, fitScale * zoom);
    const float canvasCenterX = static_cast<float>(canvasRect.left()) + (canvasWidth / 2.0f);
    float top = static_cast<float>(canvasRect.top()) + static_cast<float>(ui::CanvasWidget::kTopInset)
        + static_cast<float>(std::lround(panY));

    std::vector<ReferencePageView> views;
    views.reserve(document.PageCount());
    for (std::size_t index = 0; index < document.PageCount(); ++index) {
        const cnote::Page& page = document.PageAt(index);
        const int pageWidth = static_cast<int>(std::lround(page.width * scale));
        const int pageHeight = static_cast<int>(std::lround(page.height * scale));
        const int left = static_cast<int>(
            std::lround(canvasCenterX - (static_cast<float>(pageWidth) / 2.0f) + panX));
        views.push_back(ReferencePageView {
            index,
            QRectF(static_cast<qreal>(left), static_cast<qreal>(top),
                static_cast<qreal>(pageWidth), static_cast<qreal>(pageHeight)),
            scale,
            pageWidth > 0 && pageHeight > 0,
        });
        top += static_cast<float>(pageHeight + ui::CanvasWidget::kPageGap);
    }
    return views;
}

bool SamePageView(const ui::CanvasPageView& actual, const ReferencePageView& expected,
    std::size_t index, std::string* detail) {
    if (actual.pageIndex == expected.pageIndex && actual.rect == expected.rect
        && actual.scale == expected.scale && actual.valid == expected.valid) {
        return true;
    }
    char buffer[256] = {};
    std::snprintf(buffer, sizeof(buffer),
        "page %zu actual=(%.4f,%.4f %.4fx%.4f scale=%.6f valid=%d) "
        "expected=(%.4f,%.4f %.4fx%.4f scale=%.6f valid=%d)",
        index, actual.rect.x(), actual.rect.y(), actual.rect.width(), actual.rect.height(),
        static_cast<double>(actual.scale), actual.valid ? 1 : 0,
        expected.rect.x(), expected.rect.y(), expected.rect.width(), expected.rect.height(),
        static_cast<double>(expected.scale), expected.valid ? 1 : 0);
    *detail = buffer;
    return false;
}

// Compares every cached view with the oracle for the widget's current zoom,
// pan and layout width.  Returns false on the first differing view.
bool CheckPageLayoutParity(ui::CanvasWidget& canvas, const cnote::Document& document,
    const char* label, std::string* detail) {
    const QRectF canvasRect(canvas.rect());
    const std::vector<ReferencePageView> expected = ReferencePageViews(
        document, canvasRect, canvas.Zoom(), canvas.ViewportPanX(), canvas.ViewportPanY(),
        canvas.ZoomReferenceWidth());
    const std::vector<ui::CanvasPageView> actual = canvas.CalculatePageViews();
    if (actual.size() != expected.size()) {
        *detail = std::string(label) + ": view count differs";
        return false;
    }
    for (std::size_t index = 0; index < expected.size(); ++index) {
        if (!SamePageView(actual[index], expected[index], index, detail)) {
            *detail = std::string(label) + ": " + *detail;
            return false;
        }
    }
    return true;
}


}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    std::atomic<bool> appReady { false };
    std::thread watchdog([&appReady] {
        for (int attempt = 0; attempt < 300; ++attempt) {
            if (appReady.load()) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::fprintf(stderr, "canvas geometry: QApplication did not initialize within 30 s "
            "(missing Qt platform plugin? QT_PLUGIN_PATH=%s)\n",
            qgetenv("QT_PLUGIN_PATH").constData());
        std::fflush(stderr);
        std::_Exit(7);
    });
    watchdog.detach();

    QApplication app(argc, argv);
    appReady.store(true);

    if (!cnote::latex::Initialize(std::filesystem::path(CNOTE_LATEX_RES_ROOT))) {
        std::printf("FAIL: latex engine did not initialize\n");
        return 1;
    }

    cnote::AppManager manager;
    cnote::qt::QtDocumentController controller(manager);
    controller.NewBlankDocument();

    ui::CanvasWidget canvas(controller);
    canvas.resize(1200, 900);
    canvas.show();
    QCoreApplication::processEvents();

    const double devicePixelRatio = canvas.devicePixelRatioF();
    const double requestedDpr = qgetenv("QT_SCALE_FACTOR").toDouble();
    std::printf("PLATFORM %s dpr=%.4f requestedDpr=%.4f\n",
                QApplication::platformName().toUtf8().constData(), devicePixelRatio, requestedDpr);
    if (requestedDpr > 0.0) {
        // Guard the regression value: if the platform ignored QT_SCALE_FACTOR
        // this run would silently be a dpr-1 run and could not catch the bug.
        CheckNear(std::abs(devicePixelRatio - requestedDpr) < 0.01,
                  "devicePixelRatioF matches QT_SCALE_FACTOR", devicePixelRatio, requestedDpr, 0.01);
    } else {
        CheckNear(std::abs(devicePixelRatio - 1.0) < 0.01,
                  "devicePixelRatioF is 1.0 without QT_SCALE_FACTOR", devicePixelRatio, 1.0, 0.01);
    }

    const cnote::Document& document = controller.DocumentRef();
    Check(document.PageCount() == 1U, "blank document has one page");
    const cnote::Page& page = document.PageAt(0);
    std::printf("PAGE %.0fx%.0f canvas=%dx%d logical\n", page.width, page.height, canvas.width(), canvas.height());

    // Thick pure-red stroke so the transient preview and the committed raster
    // can be compared pixel-by-pixel against the page backdrop.
    cnote::StrokeStyle strokeStyle;
    strokeStyle.color = 0xFFFF0000U;
    strokeStyle.width = 8.0f;
    controller.SetActiveStrokeStyle(strokeStyle);

    const double toleranceDevice = std::max(2.0, 3.0 * devicePixelRatio);

    // (e) Zoom-session snapshot blit.  While a zoom is in flight FindSurface
    // misses at the new scale and the newest raster (a snapshot at the previous
    // scale) is reused; it must be resampled into the new view rect.  Keying the
    // 1:1 blit on the device pixel ratio alone left the page at the stale scale
    // for the whole gesture ("wrong ... size seemingly dependent on the canvas'
    // zoom level", the blit-rect-vs-keys candidate).  A red marker committed at
    // the page centre shows the scale the snapshot is drawn at; the page centre
    // stays in view regardless of clipping.
    canvas.SetTool(ui::Tool::Draw);
    canvas.ResetView();
    Pump(160);
    canvas.CenterOnPage(0);
    canvas.repaint();

    const ui::CanvasPageView fitView = canvas.CalculatePageView(0);
    const Vec2 snapshotPageCenter { page.width * 0.5f, page.height * 0.5f };
    const QPointF centerLogical = canvas.PageToScreen(0, snapshotPageCenter);
    ui::InteractionModifiers snapshotModifiers = canvas.Router().Modifiers();
    snapshotModifiers.straightLine = true;
    canvas.SetInteractionModifiers(snapshotModifiers);
    SendMouse(canvas, QEvent::MouseButtonPress, centerLogical + QPointF(-30.0, 0.0), Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, centerLogical + QPointF(30.0, 0.0), Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, centerLogical + QPointF(30.0, 0.0), Qt::LeftButton, Qt::NoButton);
    QCoreApplication::processEvents();
    snapshotModifiers.straightLine = false;
    canvas.SetInteractionModifiers(snapshotModifiers);
    Check(controller.DocumentRef().PageAt(0).strokes.size() == 1U, "zoom-session marker stroke committed");
    canvas.repaint();

    canvas.SetZoom(1.8f);  // do not settle: the zoom session must stay active
    const ui::CanvasPageView snapshotView = canvas.CalculatePageView(0);
    const QImage snapshotFrame = canvas.grab().toImage();
    const InkBox snapshotMarker = RedInk(snapshotFrame);
    const double expectedMarkerX =
        (snapshotView.rect.left() + (static_cast<double>(snapshotPageCenter.x) * snapshotView.scale)) * devicePixelRatio;
    const double expectedMarkerY =
        (snapshotView.rect.top() + (static_cast<double>(snapshotPageCenter.y) * snapshotView.scale)) * devicePixelRatio;
    const double observedMarkerX = (snapshotMarker.x0 + snapshotMarker.x1) * 0.5;
    const double observedMarkerY = (snapshotMarker.y0 + snapshotMarker.y1) * 0.5;
    std::printf("SNAPSHOT fitScale=%.4f zoomScale=%.4f marker=%s expectedDevice=(%.1f,%.1f) observed=(%.1f,%.1f)\n",
                fitView.scale, snapshotView.scale, FormatBox(snapshotMarker).c_str(),
                expectedMarkerX, expectedMarkerY, observedMarkerX, observedMarkerY);
    Check(snapshotView.scale > fitView.scale, "the snapshot probe zooms past the cached raster scale");
    Check(snapshotMarker.valid(), "zoom-session frame shows the page marker");
    CheckNear(std::abs(observedMarkerX - expectedMarkerX) <= 6.0 * devicePixelRatio,
              "zoom-session snapshot is drawn at the new scale (x)",
              observedMarkerX, expectedMarkerX, 6.0 * devicePixelRatio);
    CheckNear(std::abs(observedMarkerY - expectedMarkerY) <= 6.0 * devicePixelRatio,
              "zoom-session snapshot is drawn at the new scale (y)",
              observedMarkerY, expectedMarkerY, 6.0 * devicePixelRatio);
    Pump(160);  // settle before the zoom matrix below
    Check(controller.Undo(), "undo removes the zoom-session marker");
    QCoreApplication::processEvents();
    Check(controller.DocumentRef().PageAt(0).strokes.empty(), "page has no stroke after the snapshot probe");

    const float zoomLevels[] = { 0.5f, 1.0f, 2.0f };

    for (const float zoom : zoomLevels) {
        canvas.SetTool(ui::Tool::Draw);
        canvas.SetZoom(zoom);
        Pump(160);  // let the zoom session settle so the raster is at this scale
        canvas.CenterOnPage(0);
        Pump(20);
        canvas.repaint();

        const ui::CanvasPageView view = canvas.CalculatePageView(0);
        Check(view.valid, "page view is valid at zoom " + std::to_string(zoom));
        if (!view.valid) {
            continue;
        }
        const float scale = view.scale;
        const double pageTolerance = 1.0 / static_cast<double>(scale);
        const QPointF center(canvas.rect().center());

        // (a) widget -> page -> widget through the real CanvasWidget path.
        const Vec2 expectedCenter {
            static_cast<float>((center.x() - view.rect.left()) / scale),
            static_cast<float>((center.y() - view.rect.top()) / scale),
        };
        const Vec2 mappedCenter = canvas.ScreenToPage(view, center, false);
        std::printf("MAP zoom=%.2f scale=%.4f widget=(%.2f,%.2f) page=(%.3f,%.3f) expected=(%.3f,%.3f)\n",
                    zoom, scale, center.x(), center.y(), mappedCenter.x, mappedCenter.y,
                    expectedCenter.x, expectedCenter.y);
        CheckNear(std::abs(mappedCenter.x - expectedCenter.x) <= pageTolerance,
                  "widget->page x at zoom " + std::to_string(zoom),
                  mappedCenter.x, expectedCenter.x, pageTolerance);
        CheckNear(std::abs(mappedCenter.y - expectedCenter.y) <= pageTolerance,
                  "widget->page y at zoom " + std::to_string(zoom),
                  mappedCenter.y, expectedCenter.y, pageTolerance);

        const Vec2 pageCenter { page.width * 0.5f, page.height * 0.5f };
        const QPointF screenCenter = canvas.PageToScreen(0, pageCenter);
        const QPointF expectedScreen(
            view.rect.left() + (pageCenter.x * scale),
            view.rect.top() + (pageCenter.y * scale));
        CheckNear(std::abs(screenCenter.x() - expectedScreen.x()) <= 1.0,
                  "page->widget x at zoom " + std::to_string(zoom),
                  screenCenter.x(), expectedScreen.x(), 1.0);
        CheckNear(std::abs(screenCenter.y() - expectedScreen.y()) <= 1.0,
                  "page->widget y at zoom " + std::to_string(zoom),
                  screenCenter.y(), expectedScreen.y(), 1.0);

        // Stroke endpoints stay inside both the page and the visible widget.
        const double offsetX = std::min(static_cast<double>(page.width) * scale * 0.25, canvas.width() * 0.4);
        const double offsetY = std::min(static_cast<double>(page.height) * scale * 0.25, canvas.height() * 0.4);
        const QPointF aLogical = center + QPointF(-offsetX, -offsetY);
        const QPointF bLogical = center + QPointF(offsetX, offsetY);
        const Vec2 expectedA = canvas.ScreenToPage(view, aLogical, true);
        const Vec2 expectedB = canvas.ScreenToPage(view, bLogical, true);

        // Straight-line modifier (the reference "A" chord) replaces the filtered
        // freehand points with the exact drawn segment, so the committed page
        // coordinates are the precise ones the pointer described.
        ui::InteractionModifiers modifiers = canvas.Router().Modifiers();
        modifiers.straightLine = true;
        canvas.SetInteractionModifiers(modifiers);

        SendMouse(canvas, QEvent::MouseButtonPress, aLogical, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, bLogical, Qt::NoButton, Qt::LeftButton);
        QCoreApplication::processEvents();
        const QImage preview = canvas.grab().toImage();

        SendMouse(canvas, QEvent::MouseButtonRelease, bLogical, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        const QImage committed = canvas.grab().toImage();

        modifiers.straightLine = false;
        canvas.SetInteractionModifiers(modifiers);

        // (b) the committed stroke stores the page coordinates that were drawn.
        const cnote::Page& pageAfter = controller.DocumentRef().PageAt(0);
        Check(pageAfter.strokes.size() == 1U, "one stroke committed at zoom " + std::to_string(zoom));
        if (pageAfter.strokes.size() == 1U) {
            const cnote::Stroke& stroke = pageAfter.strokes.front();
            Check(stroke.points.size() >= 2U, "committed stroke has two endpoints at zoom " + std::to_string(zoom));
            const Vec2 first = stroke.points.front();
            const Vec2 last = stroke.points.back();
            std::printf(
                "COMMIT zoom=%.2f points=%zu first=(%.3f,%.3f) expected=(%.3f,%.3f) last=(%.3f,%.3f) expected=(%.3f,%.3f) tol=%.3f\n",
                zoom, stroke.points.size(), first.x, first.y, expectedA.x, expectedA.y,
                last.x, last.y, expectedB.x, expectedB.y, pageTolerance);
            CheckNear(std::abs(first.x - expectedA.x) <= pageTolerance, "stroke start x at zoom " + std::to_string(zoom), first.x, expectedA.x, pageTolerance);
            CheckNear(std::abs(first.y - expectedA.y) <= pageTolerance, "stroke start y at zoom " + std::to_string(zoom), first.y, expectedA.y, pageTolerance);
            CheckNear(std::abs(last.x - expectedB.x) <= pageTolerance, "stroke end x at zoom " + std::to_string(zoom), last.x, expectedB.x, pageTolerance);
            CheckNear(std::abs(last.y - expectedB.y) <= pageTolerance, "stroke end y at zoom " + std::to_string(zoom), last.y, expectedB.y, pageTolerance);
        }

        // (c) the transient preview and the committed raster must land on the
        // same device pixels: the preview is painted through the widget painter
        // (logical coordinates) while the committed stroke is composited into
        // the cached page raster (device pixel ratio stamped on the QImage).
        const InkBox previewBox = RedInk(preview);
        const InkBox committedBox = RedInk(committed);
        std::printf("PIXELS zoom=%.2f preview=%s committed=%s tolDevice=%.1f\n",
                    zoom, FormatBox(previewBox).c_str(), FormatBox(committedBox).c_str(), toleranceDevice);
        Check(previewBox.valid(), "live stroke preview has ink at zoom " + std::to_string(zoom));
        Check(committedBox.valid(), "committed stroke raster has ink at zoom " + std::to_string(zoom));
        Check(BoxNear(previewBox, committedBox, static_cast<int>(std::lround(toleranceDevice))),
              "committed stroke lands on the preview pixels at zoom " + std::to_string(zoom));
        CheckNear(std::abs(previewBox.count - committedBox.count) <= std::max(64, previewBox.count / 4),
                  "committed stroke ink area matches the preview at zoom " + std::to_string(zoom),
                  committedBox.count, previewBox.count, std::max(64, previewBox.count / 4));

        Check(controller.Undo(), "undo removes the geometry-test stroke at zoom " + std::to_string(zoom));
        QCoreApplication::processEvents();
        Check(controller.DocumentRef().PageAt(0).strokes.empty(), "page has no stroke after undo at zoom " + std::to_string(zoom));

        // (c2) Freehand ink renders from raw samples through the stroke's
        // recorded stabilization; the live preview must draw that same
        // stabilized curve, or the ink jumps when the stroke commits.  Heavy
        // stabilization makes the stabilized tail lag the pointer by far more
        // than the pixel tolerance, so a preview drawn from the raw samples
        // fails here.
        canvas.Router().SetTuning(ui::InteractionTuning { 0.85f, 0.8f });
        // The path spans the middle 60% of the visible page width at every zoom.
        const double span = std::min(static_cast<double>(page.width) * scale, canvas.width() * 0.8);
        const QPointF wiggleStart = center + QPointF(-0.3 * span, 0.0);
        SendMouse(canvas, QEvent::MouseButtonPress, wiggleStart, Qt::LeftButton, Qt::LeftButton);
        QPointF wigglePoint = wiggleStart;
        for (int step = 1; step <= 40; ++step) {
            wigglePoint = wiggleStart + QPointF(0.015 * span * step, 0.06 * span * std::sin(step * 0.35));
            SendMouse(canvas, QEvent::MouseMove, wigglePoint, Qt::NoButton, Qt::LeftButton);
        }
        QCoreApplication::processEvents();
        const QImage freehandPreview = canvas.grab().toImage();
        SendMouse(canvas, QEvent::MouseButtonRelease, wigglePoint, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        const QImage freehandCommitted = canvas.grab().toImage();
        canvas.Router().SetTuning(ui::InteractionTuning {});

        const InkBox freehandPreviewBox = RedInk(freehandPreview);
        const InkBox freehandCommittedBox = RedInk(freehandCommitted);
        std::printf("FREEHAND zoom=%.2f preview=%s committed=%s\n",
                    zoom, FormatBox(freehandPreviewBox).c_str(), FormatBox(freehandCommittedBox).c_str());
        Check(BoxNear(freehandPreviewBox, freehandCommittedBox, static_cast<int>(std::lround(toleranceDevice))),
              "committed freehand stroke lands on the preview pixels at zoom " + std::to_string(zoom));
        CheckNear(std::abs(freehandPreviewBox.count - freehandCommittedBox.count) <= std::max(64, freehandPreviewBox.count / 10),
                  "committed freehand ink area matches the preview at zoom " + std::to_string(zoom),
                  freehandCommittedBox.count, freehandPreviewBox.count, std::max(64, freehandPreviewBox.count / 10));
        Check(controller.Undo(), "undo removes the freehand stroke at zoom " + std::to_string(zoom));
        QCoreApplication::processEvents();

        // (c3) Pen ink: tablet samples carry their pressure into the stroke,
        // which renders as a filled pressure-width outline; the live layer's
        // incremental outline must land on the committed pixels too.
        {
            static const QPointingDevice stylus(QStringLiteral("geometry test stylus"), 4242,
                QInputDevice::DeviceType::Stylus, QPointingDevice::PointerType::Pen,
                QInputDevice::Capability::Position | QInputDevice::Capability::Pressure, 1, 3);
            const auto sendTablet = [&canvas](QEvent::Type type, const QPointF& position, qreal pressure,
                                        Qt::MouseButton button, Qt::MouseButtons buttons) {
                QTabletEvent event(type, &stylus, position, canvas.mapToGlobal(position), pressure,
                    0.0f, 0.0f, 0.0f, 0.0, 0.0f, Qt::NoModifier, button, buttons);
                QApplication::sendEvent(&canvas, &event);
                return event.isAccepted();
            };
            const QPointF penStart = center + QPointF(-0.3 * span, 0.0);
            bool accepted = sendTablet(QEvent::TabletPress, penStart, 0.1, Qt::LeftButton, Qt::LeftButton);
            QPointF penPoint = penStart;
            for (int step = 1; step <= 40; ++step) {
                penPoint = penStart + QPointF(0.015 * span * step, 0.06 * span * std::sin(step * 0.35));
                accepted = sendTablet(QEvent::TabletMove, penPoint, 0.1 + (0.85 * step / 40.0), Qt::NoButton,
                    Qt::LeftButton) && accepted;
            }
            QCoreApplication::processEvents();
            const QImage penPreview = canvas.grab().toImage();
            accepted = sendTablet(QEvent::TabletRelease, penPoint, 0.0, Qt::LeftButton, Qt::NoButton) && accepted;
            QCoreApplication::processEvents();
            const QImage penCommitted = canvas.grab().toImage();

            const cnote::Page& penPage = controller.DocumentRef().PageAt(0);
            Check(accepted, "the canvas accepts tablet events at zoom " + std::to_string(zoom));
            Check(penPage.strokes.size() == 1U && !penPage.strokes.front().pressures.empty()
                    && penPage.strokes.front().pressures.size() == penPage.strokes.front().points.size(),
                "a pen stroke stores a pressure per point at zoom " + std::to_string(zoom));
            const InkBox penPreviewBox = RedInk(penPreview);
            const InkBox penCommittedBox = RedInk(penCommitted);
            std::printf("PEN zoom=%.2f preview=%s committed=%s\n",
                        zoom, FormatBox(penPreviewBox).c_str(), FormatBox(penCommittedBox).c_str());
            Check(BoxNear(penPreviewBox, penCommittedBox, static_cast<int>(std::lround(toleranceDevice))),
                  "committed pen stroke lands on the preview pixels at zoom " + std::to_string(zoom));
            CheckNear(std::abs(penPreviewBox.count - penCommittedBox.count) <= std::max(64, penPreviewBox.count / 10),
                      "committed pen ink area matches the preview at zoom " + std::to_string(zoom),
                      penCommittedBox.count, penPreviewBox.count, std::max(64, penPreviewBox.count / 10));
            Check(controller.Undo(), "undo removes the pen stroke at zoom " + std::to_string(zoom));
            QCoreApplication::processEvents();
        }

        // (d) text edit overlay position vs the committed object's page rect.
        canvas.SetTool(ui::Tool::Text);
        const QPointF textLogical = center;
        SendMouse(canvas, QEvent::MouseButtonPress, textLogical, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, textLogical, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        Check(canvas.EditOverlayActive(), "text overlay opens at zoom " + std::to_string(zoom));
        const cnote::PageText* editingText = controller.EditingTextObject();
        Check(editingText != nullptr, "controller reports the edited text at zoom " + std::to_string(zoom));
        if (editingText != nullptr && canvas.TextEditor() != nullptr && canvas.TextEditor()->isVisible()) {
            const QPointF expectedOverlay(
                view.rect.left() + (static_cast<double>(editingText->x) * scale),
                view.rect.top() + (static_cast<double>(editingText->y) * scale));
            const QPointF overlay(canvas.TextEditor()->geometry().topLeft());
            std::printf("TEXT zoom=%.2f object=(%.3f,%.3f) overlay=(%.1f,%.1f) expected=(%.1f,%.1f)\n",
                        zoom, editingText->x, editingText->y, overlay.x(), overlay.y(),
                        expectedOverlay.x(), expectedOverlay.y());
            CheckNear(std::abs(overlay.x() - expectedOverlay.x()) <= 1.0,
                      "text overlay x at the object page rect at zoom " + std::to_string(zoom),
                      overlay.x(), expectedOverlay.x(), 1.0);
            CheckNear(std::abs(overlay.y() - expectedOverlay.y()) <= 1.0,
                      "text overlay y at the object page rect at zoom " + std::to_string(zoom),
                      overlay.y(), expectedOverlay.y(), 1.0);
            const Vec2 expectedText = canvas.ScreenToPage(view, textLogical, true);
            CheckNear(std::abs(editingText->x - expectedText.x) <= pageTolerance,
                      "created text page x at zoom " + std::to_string(zoom), editingText->x, expectedText.x, pageTolerance);
            CheckNear(std::abs(editingText->y - expectedText.y) <= pageTolerance,
                      "created text page y at zoom " + std::to_string(zoom), editingText->y, expectedText.y, pageTolerance);

            // A caret entering a rendered formula expands its source; the
            // live editor must widen for it without refitting the model box
            // (the internal swap emits QTextEdit::textChanged but not a
            // content edit).
            canvas.TextEditor()->setPlainText(QStringLiteral("Hi $x$ ok"));
            QCoreApplication::processEvents();
            const cnote::text::DocumentContent formulaRead =
                cnote::text::ReadDocumentContent(*canvas.TextEditor()->document());
            Check(formulaRead.map.math.size() == 1U,
                  "the live-editor probe formula renders at zoom " + std::to_string(zoom));
            if (formulaRead.map.math.size() == 1U) {
                QTextCursor caret = canvas.TextEditor()->textCursor();
                caret.setPosition(static_cast<int>(
                    cnote::text::DocumentOffsetForModel(formulaRead.map, formulaRead.map.math.front().start)));
                canvas.TextEditor()->setTextCursor(caret);
                QCoreApplication::processEvents();
                const int idealWidth = static_cast<int>(std::ceil(canvas.TextEditor()->document()->idealWidth()));
                Check(canvas.TextEditor()->geometry().width() >= idealWidth,
                      "the live editor widens for an expanded formula at zoom " + std::to_string(zoom)
                          + " (width " + std::to_string(canvas.TextEditor()->geometry().width())
                          + ", ideal " + std::to_string(idealWidth) + ")");
            }

            canvas.TextEditor()->setPlainText(QStringLiteral("placement probe"));
            canvas.CommitActiveEdit();
            QCoreApplication::processEvents();
            const cnote::Page& pageWithText = controller.DocumentRef().PageAt(0);
            Check(!pageWithText.texts.empty(), "committed text object exists at zoom " + std::to_string(zoom));
            if (!pageWithText.texts.empty()) {
                const cnote::PageText& committedText = pageWithText.texts.back();
                CheckNear(std::abs(committedText.x - expectedText.x) <= pageTolerance,
                          "committed text page x at zoom " + std::to_string(zoom), committedText.x, expectedText.x, pageTolerance);
                CheckNear(std::abs(committedText.y - expectedText.y) <= pageTolerance,
                          "committed text page y at zoom " + std::to_string(zoom), committedText.y, expectedText.y, pageTolerance);
                Check(committedText.content == u"placement probe", "committed text content kept at zoom " + std::to_string(zoom) + " got '" + cnote::Utf16ToUtf8(committedText.content) + "'");
            }
            Check(controller.Undo(), "undo removes the geometry-test text at zoom " + std::to_string(zoom));
            QCoreApplication::processEvents();
        } else {
            // Close the overlay once so the next iteration starts clean.
            canvas.CancelActiveEdit();
        }

        // (d) LaTeX edit overlay position vs the committed object's page rect.
        canvas.SetTool(ui::Tool::Latex);
        const QPointF latexLogical = center;
        SendMouse(canvas, QEvent::MouseButtonPress, latexLogical, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, latexLogical, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        const cnote::PageLatex* editingLatex = controller.EditingLatexObject();
        Check(editingLatex != nullptr, "controller reports the edited LaTeX at zoom " + std::to_string(zoom));
        if (editingLatex != nullptr && canvas.LatexEditor() != nullptr && canvas.LatexEditor()->isVisible()) {
            const double expectedLeft = view.rect.left() + (static_cast<double>(editingLatex->x) * scale);
            const double overlayLeft = canvas.LatexEditor()->geometry().left();
            const Vec2 expectedLatex = canvas.ScreenToPage(view, latexLogical, true);
            std::printf("LATEX zoom=%.2f object=(%.3f,%.3f) sourceLeft=%.1f expectedLeft=%.1f\n",
                        zoom, editingLatex->x, editingLatex->y, overlayLeft, expectedLeft);
            CheckNear(std::abs(overlayLeft - expectedLeft) <= 1.0,
                      "LaTeX source box x aligns with the object at zoom " + std::to_string(zoom),
                      overlayLeft, expectedLeft, 1.0);
            CheckNear(std::abs(editingLatex->x - expectedLatex.x) <= pageTolerance,
                      "created LaTeX page x at zoom " + std::to_string(zoom), editingLatex->x, expectedLatex.x, pageTolerance);
            CheckNear(std::abs(editingLatex->y - expectedLatex.y) <= pageTolerance,
                      "created LaTeX page y at zoom " + std::to_string(zoom), editingLatex->y, expectedLatex.y, pageTolerance);

            // The source box must stay clear of the live preview as the typed
            // formula grows (a new object starts empty, so measuring the
            // object as it was when the edit began put the box over it).
            const QString tallSource = QStringLiteral("\\sum_{i=0}^{n}\\frac{\\frac{a_i}{b_i}}{\\frac{c_i}{d_i}}");
            const std::uint64_t parsesBeforeSource = canvas.LatexPreviewParseCount();
            const std::uint64_t popupRefreshesBeforeSource = canvas.LatexPopupRefreshCount();
            canvas.LatexEditor()->setPlainText(tallSource);
            canvas.repaint();
            QCoreApplication::processEvents();
            Check(canvas.LatexPreviewParseCount() == parsesBeforeSource + 1U,
                "one live-preview parse per source change at zoom " + std::to_string(zoom));
            Check(canvas.LatexPopupRefreshCount() == popupRefreshesBeforeSource + 1U,
                "textChanged and cursorPositionChanged coalesce to one completion refresh at zoom "
                    + std::to_string(zoom));
            const cnote::latex::FormulaMetrics tall = cnote::latex::Measure(
                cnote::latex::Parse(tallSource.toStdU16String(), editingLatex->fontSize, true));
            Check(tall.height > 0.0f, "tall probe formula parses at zoom " + std::to_string(zoom));
            const QRectF previewRect(
                view.rect.left() + static_cast<double>(editingLatex->x) * scale,
                view.rect.top() + static_cast<double>(editingLatex->y) * scale,
                static_cast<double>(tall.width) * scale,
                static_cast<double>(tall.height) * scale);
            const QRect tallBox = canvas.LatexEditor()->geometry();
            std::printf("LATEX zoom=%.2f preview=(%.1f,%.1f %.1fx%.1f) box=(%d,%d %dx%d)\n", zoom,
                previewRect.left(), previewRect.top(), previewRect.width(), previewRect.height(),
                tallBox.left(), tallBox.top(), tallBox.width(), tallBox.height());
            Check(!QRectF(tallBox).intersects(previewRect),
                "LaTeX source box does not cover the live preview at zoom " + std::to_string(zoom));

            // A repaint is not a preview or placement trigger.
            const std::uint64_t parsesBeforeRepaint = canvas.LatexPreviewParseCount();
            const std::uint64_t placementsBeforeRepaint = canvas.OverlayPlacementCount();
            for (int frame = 0; frame < 3; ++frame) {
                canvas.repaint();
            }
            QCoreApplication::processEvents();
            Check(canvas.LatexPreviewParseCount() == parsesBeforeRepaint,
                "repaint does not re-parse the live LaTeX preview at zoom " + std::to_string(zoom));
            Check(canvas.OverlayPlacementCount() == placementsBeforeRepaint,
                "repaint does not reapply overlay masks/geometry at zoom " + std::to_string(zoom));

            // Half-typed source that does not parse keeps the box in place.
            canvas.LatexEditor()->setPlainText(tallSource + QStringLiteral("+\\frac{}{}"));
            canvas.repaint();
            QCoreApplication::processEvents();
            Check(canvas.LatexEditor()->geometry() == tallBox,
                "unparsable LaTeX source keeps the source box in place at zoom " + std::to_string(zoom));

            // A mid-edit zoom repositions the box without re-parsing.
            const std::uint64_t parsesBeforeZoom = canvas.LatexPreviewParseCount();
            canvas.SetZoom(canvas.Zoom() * 1.5f);
            QCoreApplication::processEvents();
            Check(canvas.LatexPreviewParseCount() == parsesBeforeZoom,
                "zoom does not re-parse the live LaTeX preview at zoom " + std::to_string(zoom));
            const ui::CanvasPageView zoomedView = canvas.CalculatePageView(0);
            const double zoomedLeft = zoomedView.rect.left()
                + static_cast<double>(editingLatex->x) * zoomedView.scale;
            CheckNear(std::abs(canvas.LatexEditor()->geometry().left() - zoomedLeft) <= 1.0,
                "LaTeX source box follows a mid-edit zoom at zoom " + std::to_string(zoom),
                canvas.LatexEditor()->geometry().left(), zoomedLeft, 1.0);
        }
        canvas.CancelActiveEdit();
        QCoreApplication::processEvents();
        Check(controller.DocumentRef().PageAt(0).latexes.empty(), "cancelled LaTeX leaves no object at zoom " + std::to_string(zoom));
    }

    // (f) Pending-erase feedback (App.cpp:172 kPendingEraseObjectOpacity,
    // App.cpp:9453-9568): while the eraser drag has marked an object, the page
    // skips the cached surface and repaints it at 0.5 opacity; clearing the
    // mark restores full opacity.  The probe stroke is pure red, so the faded
    // frame keeps red high while green/blue rise to ~128 over the white page.
    canvas.SetTool(ui::Tool::Draw);
    canvas.SetZoom(1.0f);
    Pump(160);
    canvas.CenterOnPage(0);
    Pump(20);
    canvas.repaint();
    {
        const QPointF center(canvas.rect().center());
        ui::InteractionModifiers modifiers = canvas.Router().Modifiers();
        modifiers.straightLine = true;
        canvas.SetInteractionModifiers(modifiers);
        SendMouse(canvas, QEvent::MouseButtonPress, center + QPointF(-40.0, 0.0), Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, center + QPointF(40.0, 0.0), Qt::NoButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, center + QPointF(40.0, 0.0), Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        modifiers.straightLine = false;
        canvas.SetInteractionModifiers(modifiers);
    }
    Check(controller.DocumentRef().PageAt(0).strokes.size() == 1U, "pending-erase probe stroke committed");
    const QImage fullFrame = canvas.grab().toImage();
    const InkBox fullInk = RedInk(fullFrame);
    Check(fullInk.valid(), "pending-erase probe stroke has ink");
    if (fullInk.valid()) {
        const QPoint inkCenter((fullInk.x0 + fullInk.x1) / 2, (fullInk.y0 + fullInk.y1) / 2);
        const QRgb fullPixel = fullFrame.pixel(inkCenter);

        canvas.UpdatePendingErase({ ui::ObjectRef { 0U, ui::ObjectKind::Stroke, 0U } }, {});
        const QImage fadedFrame = canvas.grab().toImage();
        const QRgb fadedPixel = fadedFrame.pixel(inkCenter);
        std::printf("PENDING-ERASE full=(%d,%d,%d) faded=(%d,%d,%d)\n",
                    qRed(fullPixel), qGreen(fullPixel), qBlue(fullPixel),
                    qRed(fadedPixel), qGreen(fadedPixel), qBlue(fadedPixel));
        Check(qRed(fadedPixel) > 200, "the pending stroke keeps its red channel");
        Check(qGreen(fadedPixel) > 90 && qGreen(fadedPixel) < 170,
              "the pending stroke fades to 0.5 opacity over the white page");
        Check(qGreen(fadedPixel) > qGreen(fullPixel) + 60,
              "the pending stroke is visibly lighter than the committed one");
        // The fade patch is a per-object tile; it must cover the stroke's full
        // ink, not just the pixels around the probe.
        int fadedColumns = 0;
        for (int x = fullInk.x0; x <= fullInk.x1; ++x) {
            fadedColumns += qGreen(fadedFrame.pixel(x, inkCenter.y()))
                    > qGreen(fullFrame.pixel(x, inkCenter.y())) + 20
                ? 1 : 0;
        }
        Check(fadedColumns >= (fullInk.x1 - fullInk.x0 + 1) * 9 / 10,
              "the fade patch covers the whole pending stroke");
        Check(canvas.PendingEraseObjectCount() == 1U && canvas.PendingEraseTileCount() == 1U
                && canvas.PendingEraseTileBytes() > 0U,
            "one marked object keeps one fade tile");

        canvas.UpdatePendingErase({}, { ui::ObjectRef { 0U, ui::ObjectKind::Stroke, 0U } });
        Check(canvas.PendingEraseObjectCount() == 0U && canvas.PendingEraseTileCount() == 0U
                && canvas.PendingEraseTileBytes() == 0U,
            "clearing the pending mark releases the fade patch");
        const QImage restoredFrame = canvas.grab().toImage();
        const QRgb restoredPixel = restoredFrame.pixel(inkCenter);
        Check(qRed(restoredPixel) > 200 && qGreen(restoredPixel) < 60,
              "clearing the pending mark restores full opacity");
    }
    Check(controller.Undo(), "undo removes the pending-erase probe stroke");
    QCoreApplication::processEvents();

    // (f1) The fade patch is diffed per newly marked object: adding a second,
    // far-away mark renders only that object's tile, not the growing union, and
    // committing releases the patch.
    canvas.SetTool(ui::Tool::Draw);
    canvas.SetZoom(1.0f);
    Pump(160);
    canvas.CenterOnPage(0);
    Pump(20);
    canvas.repaint();
    {
        const QPointF center(canvas.rect().center());
        ui::InteractionModifiers modifiers = canvas.Router().Modifiers();
        modifiers.straightLine = true;
        canvas.SetInteractionModifiers(modifiers);
        const auto drawLine = [&](const QPointF& from, const QPointF& to) {
            SendMouse(canvas, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
            SendMouse(canvas, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
            SendMouse(canvas, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
            QCoreApplication::processEvents();
        };
        drawLine(center + QPointF(-110.0, -90.0), center + QPointF(110.0, -90.0));
        drawLine(center + QPointF(-110.0, 90.0), center + QPointF(110.0, 90.0));
        // A third stroke crosses the first: marking it must re-render the tile
        // it overlaps so the two faded layers composite in stroke order.
        drawLine(center + QPointF(0.0, -110.0), center + QPointF(0.0, 110.0));
        modifiers.straightLine = false;
        canvas.SetInteractionModifiers(modifiers);
        canvas.repaint();
        Check(controller.DocumentRef().PageAt(0).strokes.size() == 3U, "diff patch probe strokes committed");

        const QImage unmarkedFrame = canvas.grab().toImage();
        const ui::ObjectRef first { 0U, ui::ObjectKind::Stroke, 0U };
        const ui::ObjectRef second { 0U, ui::ObjectKind::Stroke, 1U };
        const ui::ObjectRef third { 0U, ui::ObjectKind::Stroke, 2U };
        const std::uint64_t rendersBefore = canvas.PendingEraseRenderCount();
        const std::uint64_t areaBefore = canvas.PendingEraseRenderArea();
        canvas.UpdatePendingErase({ first }, {});
        const std::uint64_t firstDirty = canvas.LastTransientRepaintArea();
        const QImage firstFrame = canvas.grab().toImage();
        const std::uint64_t firstRenders = canvas.PendingEraseRenderCount() - rendersBefore;
        const std::uint64_t firstArea = canvas.PendingEraseRenderArea() - areaBefore;

        canvas.UpdatePendingErase({ second }, {});
        const std::uint64_t secondDirty = canvas.LastTransientRepaintArea();
        const QImage secondFrame = canvas.grab().toImage();
        const std::uint64_t secondRenders = canvas.PendingEraseRenderCount()
            - rendersBefore - firstRenders;
        const std::uint64_t secondArea = canvas.PendingEraseRenderArea() - areaBefore - firstArea;
        std::printf("ERASE-DIFF first=%llu/%llu second=%llu/%llu dirty=%llu/%llu\n",
            static_cast<unsigned long long>(firstRenders), static_cast<unsigned long long>(firstArea),
            static_cast<unsigned long long>(secondRenders), static_cast<unsigned long long>(secondArea),
            static_cast<unsigned long long>(firstDirty), static_cast<unsigned long long>(secondDirty));
        Check(firstRenders == 1U && secondRenders == 1U,
            "each newly marked object renders one fade tile");
        Check(firstArea > 0U && secondArea > 0U && secondArea <= firstArea * 2U,
            "a later mark renders only its own region, not the accumulated union");
        Check(firstDirty > 0U && secondDirty > 0U && secondDirty <= firstDirty * 2U,
            "disjoint marks keep sparse repaint damage instead of one bounding rect");
        Check(canvas.PendingEraseTileCount() == 2U, "both marked objects keep their tiles");

        // Locate each committed line's ink row away from the crossing stroke;
        // the faded frames must show both at 0.5 opacity.
        const int probeOffset = static_cast<int>(std::lround(55.0 * devicePixelRatio));
        const int probeColumn = unmarkedFrame.width() / 2 + probeOffset;
        const auto inkRowNear = [&](int fromY, int toY) {
            for (int y = std::max(0, fromY); y < std::min(unmarkedFrame.height(), toY); ++y) {
                const QRgb pixel = unmarkedFrame.pixel(probeColumn, y);
                if (qRed(pixel) > 150 && qGreen(pixel) < 120 && qBlue(pixel) < 120) {
                    return y;
                }
            }
            return -1;
        };
        const int firstRow = inkRowNear(0, unmarkedFrame.height() / 2);
        const int secondRow = inkRowNear(unmarkedFrame.height() / 2, unmarkedFrame.height());
        Check(firstRow >= 0 && secondRow >= 0, "diff probe lines have ink");
        const auto fadedAt = [](const QImage& image, int x, int y) {
            const QRgb pixel = image.pixel(x, y);
            return qRed(pixel) > 200 && qGreen(pixel) > 90 && qGreen(pixel) < 170;
        };
        if (firstRow >= 0 && secondRow >= 0) {
            Check(fadedAt(firstFrame, probeColumn, firstRow),
                "the first marked stroke is faded in the first diff frame");
            Check(!fadedAt(firstFrame, probeColumn, secondRow),
                "the unmarked second stroke is still full opacity in the first diff frame");
            Check(fadedAt(secondFrame, probeColumn, firstRow)
                    && fadedAt(secondFrame, probeColumn, secondRow),
                "both marked strokes are faded after the second diff");
        }

        // Marking the crossing stroke invalidates the tile it overlaps; at the
        // crossing the later stroke paints its 0.5 opacity over the earlier
        // one's faded pixels (red at 0.5 over red at 0.5 over white).
        canvas.UpdatePendingErase({ third }, {});
        const QImage thirdFrame = canvas.grab().toImage();
        std::printf("ERASE-TILES after crossing mark=%zu objects=%zu\n",
            canvas.PendingEraseTileCount(), canvas.PendingEraseObjectCount());
        Check(canvas.PendingEraseTileCount() >= 3U, "the crossing mark keeps its tile");
        const int verticalColumn = unmarkedFrame.width() / 2;
        const int middleRow = unmarkedFrame.height() / 2;
        const auto anyNear = [](const QImage& image, int centerX, int y, bool (*predicate)(QRgb)) {
            for (int x = centerX - 6; x <= centerX + 6; ++x) {
                if (x >= 0 && x < image.width() && predicate(image.pixel(x, y))) {
                    return true;
                }
            }
            return false;
        };
        const auto fadedPixel = [](QRgb pixel) {
            return qRed(pixel) > 200 && qGreen(pixel) > 90 && qGreen(pixel) < 170;
        };
        const auto doubleFadedPixel = [](QRgb pixel) {
            return qRed(pixel) > 200 && qGreen(pixel) >= 40 && qGreen(pixel) <= 90;
        };
        Check(anyNear(thirdFrame, verticalColumn, middleRow, fadedPixel),
            "the crossing stroke is faded");
        if (firstRow >= 0) {
            Check(anyNear(thirdFrame, verticalColumn, firstRow, doubleFadedPixel),
                "overlapping faded tiles composite in stroke order at the crossing");
        }

        // Commit clears the patch and the marked objects vanish.
        const std::uint64_t committedRenders = canvas.PendingEraseRenderCount();
        canvas.CommitErase({ first, second, third });
        Check(canvas.PendingEraseObjectCount() == 0U && canvas.PendingEraseTileCount() == 0U
                && canvas.PendingEraseTileBytes() == 0U,
            "committing the erase releases the fade patch");
        Check(controller.DocumentRef().PageAt(0).strokes.empty(), "the commit erased every marked stroke");
        canvas.grab().toImage();
        Check(canvas.PendingEraseRenderCount() == committedRenders,
            "a released patch renders nothing afterwards");
        QCoreApplication::processEvents();
    }

    // (f1b) Session replacement releases pending marks and gesture buffers
    // instead of painting refs into the old document.
    {
        cnote::qt::QtDocumentController sessionController(manager);
        sessionController.NewBlankDocument();
        cnote::Stroke sessionStroke;
        sessionStroke.style.width = 3.0f;
        sessionStroke.points = { { 100.0f, 100.0f }, { 200.0f, 100.0f } };
        sessionController.Session()->document.PageAt(0).strokes.push_back(sessionStroke);
        sessionController.Session()->document.TouchPage(0);
        ui::CanvasWidget sessionCanvas(sessionController);
        sessionCanvas.resize(800, 600);
        sessionCanvas.NotifyDocumentChanged();
        sessionCanvas.UpdatePendingErase({ ui::ObjectRef { 0U, ui::ObjectKind::Stroke, 0U } }, {});
        sessionCanvas.grab().toImage();
        Check(sessionCanvas.PendingEraseTileCount() == 1U, "session probe tile rendered");
        sessionController.AttachSession(std::make_shared<cnote::ProjectSession>());
        sessionCanvas.NotifyDocumentChanged();
        Check(sessionCanvas.PendingEraseObjectCount() == 0U && sessionCanvas.PendingEraseTileCount() == 0U
                && sessionCanvas.PendingEraseTileBytes() == 0U,
            "a session replacement releases the fade patch");
        Check(sessionCanvas.ActiveInteraction() == ui::InteractionKind::None,
            "a session replacement ends the live interaction");
    }

    // (f2) Eraser trail: an erase drag leaves a translucent gray comet behind
    // the pointer (Excalidraw's EraserTrail) that fades out after release and
    // leaves no pixels behind.
    canvas.SetTool(ui::Tool::Erase);
    {
        const QPointF center(canvas.rect().center());
        const double dpr = canvas.devicePixelRatioF();
        const QRect area = QRectF((center + QPointF(-130.0, -40.0)) * dpr, (center + QPointF(130.0, 40.0)) * dpr)
            .toAlignedRect();
        // 20% black over the white page is a neutral light gray.
        const auto trailPixels = [&area](const QImage& image) {
            int count = 0;
            const QRect clipped = area.intersected(image.rect());
            for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
                for (int x = clipped.left(); x <= clipped.right(); ++x) {
                    const QRgb pixel = image.pixel(x, y);
                    const int r = qRed(pixel);
                    count += (r >= 170 && r <= 235 && std::abs(r - qGreen(pixel)) < 6 && std::abs(r - qBlue(pixel)) < 6) ? 1 : 0;
                }
            }
            return count;
        };
        Check(trailPixels(canvas.grab().toImage()) == 0, "no eraser trail before erasing");
        SendMouse(canvas, QEvent::MouseButtonPress, center + QPointF(-100.0, 0.0), Qt::LeftButton, Qt::LeftButton);
        // A resting head is the same geometry on every frame, so
        // repeated repaints must reuse the trail's outline, painter path and
        // centerline scratch instead of growing them.
        canvas.grab();
        const std::uint64_t outlineGrowths = canvas.EraserTrailOutlineGrowthCount();
        const std::uint64_t pathGrowths = canvas.EraserTrailPathGrowthCount();
        const std::uint64_t bufferGrowths = canvas.EraserTrailBufferGrowthCount();
        canvas.grab();
        canvas.grab();
        std::printf("ERASER-TRAIL reuse outlineGrowths=%llu pathGrowths=%llu bufferGrowths=%llu\n",
            static_cast<unsigned long long>(canvas.EraserTrailOutlineGrowthCount() - outlineGrowths),
            static_cast<unsigned long long>(canvas.EraserTrailPathGrowthCount() - pathGrowths),
            static_cast<unsigned long long>(canvas.EraserTrailBufferGrowthCount() - bufferGrowths));
        Check(canvas.EraserTrailOutlineGrowthCount() == outlineGrowths
                && canvas.EraserTrailPathGrowthCount() == pathGrowths
                && canvas.EraserTrailBufferGrowthCount() == bufferGrowths,
            "a steady eraser trail repaint grows no outline, path or centerline buffers");
        for (int step = 1; step <= 20; ++step) {
            SendMouse(canvas, QEvent::MouseMove, center + QPointF(-100.0 + (10.0 * step), 0.0), Qt::NoButton, Qt::LeftButton);
        }
        const int duringDrag = trailPixels(canvas.grab().toImage());
        SendMouse(canvas, QEvent::MouseButtonRelease, center + QPointF(100.0, 0.0), Qt::LeftButton, Qt::NoButton);
        Pump(350);
        const int afterRelease = trailPixels(canvas.grab().toImage());
        std::printf("ERASER-TRAIL during=%d after=%d\n", duringDrag, afterRelease);
        Check(duringDrag > 100, "an erase drag paints its trail");
        Check(afterRelease == 0, "the eraser trail fades out after release");
    }
    // (f3) With dark pages on the trail is 20% white: 20% black on dark paper
    // barely shows.
    {
        constexpr std::uint32_t kDarkPaper = 0xFF202020U;
        canvas.SetDarkPages(std::make_shared<const cnote::render::DarkPages>(
            kDarkPaper, 0xFFE0E0E0U, std::vector<std::uint32_t> {}, std::vector<std::uint32_t> {}));
        const QPointF center(canvas.rect().center());
        const double dpr = canvas.devicePixelRatioF();
        const QRect area = QRectF((center + QPointF(-130.0, -40.0)) * dpr, (center + QPointF(130.0, 40.0)) * dpr)
            .toAlignedRect();
        // 20% white over 0x20 paper is a neutral gray of about 0x4D, lighter
        // than the paper; 20% black would be darker than it.
        const auto trailPixels = [&area](const QImage& image) {
            int count = 0;
            const QRect clipped = area.intersected(image.rect());
            for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
                for (int x = clipped.left(); x <= clipped.right(); ++x) {
                    const QRgb pixel = image.pixel(x, y);
                    const int r = qRed(pixel);
                    count += (r >= 0x40 && r <= 0x5A && std::abs(r - qGreen(pixel)) < 6 && std::abs(r - qBlue(pixel)) < 6) ? 1 : 0;
                }
            }
            return count;
        };
        Check(trailPixels(canvas.grab().toImage()) == 0, "no light eraser trail on the dark page before erasing");
        SendMouse(canvas, QEvent::MouseButtonPress, center + QPointF(-100.0, 0.0), Qt::LeftButton, Qt::LeftButton);
        for (int step = 1; step <= 20; ++step) {
            SendMouse(canvas, QEvent::MouseMove, center + QPointF(-100.0 + (10.0 * step), 0.0), Qt::NoButton, Qt::LeftButton);
        }
        const int duringDrag = trailPixels(canvas.grab().toImage());
        SendMouse(canvas, QEvent::MouseButtonRelease, center + QPointF(100.0, 0.0), Qt::LeftButton, Qt::NoButton);
        Pump(350);
        const int afterRelease = trailPixels(canvas.grab().toImage());
        std::printf("ERASER-TRAIL dark during=%d after=%d\n", duringDrag, afterRelease);
        Check(duringDrag > 100, "an erase drag on a dark page paints a light trail");
        Check(afterRelease == 0, "the light eraser trail fades out after release");
        canvas.SetDarkPages(nullptr);
    }
    canvas.SetTool(ui::Tool::Draw);

    // (g) Move-gesture rendering: dragging a selection must not re-rasterize
    // the page per pointer sample.  The gesture paints the committed raster,
    // a once-per-gesture patch over the vacated region and the dragged objects
    // on top, so the surface render count stays flat across the drag and the
    // original position shows no ghost ink.
    canvas.SetTool(ui::Tool::Draw);
    canvas.SetZoom(1.0f);
    Pump(160);
    canvas.CenterOnPage(0);
    Pump(20);
    canvas.repaint();
    {
        // A diagonal stroke gives the frame a centre far from every edge
        // handle, so pressing it starts a move, not a resize.
        const QPointF center(canvas.rect().center());
        ui::InteractionModifiers modifiers = canvas.Router().Modifiers();
        modifiers.straightLine = true;
        canvas.SetInteractionModifiers(modifiers);
        SendMouse(canvas, QEvent::MouseButtonPress, center + QPointF(-50.0, -50.0), Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, center + QPointF(50.0, 50.0), Qt::NoButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, center + QPointF(50.0, 50.0), Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        modifiers.straightLine = false;
        canvas.SetInteractionModifiers(modifiers);
    }
    Check(controller.DocumentRef().PageAt(0).strokes.size() == 1U, "move-gesture probe stroke committed");
    canvas.repaint();

    // Select the stroke and drag it with the Select tool through the real
    // router path (press inside the selection frame starts a move).
    {
        cnote::ui::PageSelection selection;
        selection.strokes.push_back(0);
        controller.SelectObjects(0, selection);
    }
    canvas.SetTool(ui::Tool::Select);
    canvas.repaint();
    const QPointF center(canvas.rect().center());
    const QImage beforeDrag = canvas.grab().toImage();
    const InkBox beforeInk = RedInk(beforeDrag);
    Check(beforeInk.valid(), "selected stroke has ink before the drag");
    const cnote::Stroke originalStroke = controller.DocumentRef().PageAt(0).strokes[0];

    const std::uint64_t gestureRendersBefore = canvas.SurfaceRenderCount();
    SendMouse(canvas, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
    Check(canvas.ActiveInteraction() == ui::InteractionKind::MoveSelection,
          "pressing inside the selection starts a move");
    for (int step = 1; step <= 10; ++step) {
        SendMouse(canvas, QEvent::MouseMove, center + QPointF(step * 10.0, step * 6.0), Qt::NoButton, Qt::LeftButton);
        canvas.repaint();
    }
    const std::uint64_t gestureRendersMid = canvas.SurfaceRenderCount();
    Check(gestureRendersMid - gestureRendersBefore <= 2U,
          "a move gesture renders at most the patch and the item rasters once");

    const QImage midDrag = canvas.grab().toImage();
    const InkBox midInk = RedInk(midDrag);
    Check(midInk.valid(), "the dragged stroke still has ink mid-gesture");
    if (midInk.valid() && beforeInk.valid()) {
        const int movedX = midInk.x0 - beforeInk.x0;
        const int movedY = midInk.y0 - beforeInk.y0;
        std::printf("MOVE-DRAG ink moved by (%d,%d) device px\n", movedX, movedY);
        Check(movedX > 50, "the dragged stroke follows the pointer horizontally");
        Check(movedY > 30, "the dragged stroke follows the pointer vertically");
    }
    // No ghost: the stroke's original position shows page white, not red ink.
    if (beforeInk.valid()) {
        const QPoint originCenter((beforeInk.x0 + beforeInk.x1) / 2, (beforeInk.y0 + beforeInk.y1) / 2);
        const QRgb originPixel = midDrag.pixel(originCenter);
        Check(qGreen(originPixel) > 200 && qBlue(originPixel) > 200,
              "the vacated region is repainted without the dragged stroke");
    }

    SendMouse(canvas, QEvent::MouseButtonRelease, center + QPointF(100.0, 60.0), Qt::LeftButton, Qt::NoButton);
    QCoreApplication::processEvents();
    canvas.repaint();
    const QImage afterDrag = canvas.grab().toImage();
    const InkBox afterInk = RedInk(afterDrag);
    std::printf("MOVE-COMMIT mid=%s after=%s\n", FormatBox(midInk).c_str(), FormatBox(afterInk).c_str());
    Check(BoxNear(afterInk, midInk, static_cast<int>(4 * devicePixelRatio) + 2),
          "the committed frame matches the last drag frame");
    // The move is one ReplaceObjects action carrying only the dragged stroke;
    // undo/redo must restore its exact state without a whole-page snapshot.
    const std::shared_ptr<cnote::ProjectSession> session = controller.Session();
    Check(!session->undoActions.empty()
            && session->undoActions.back().type == cnote::HistoryActionType::ReplaceObjects,
          "a move records one object-delta history action");
    if (!session->undoActions.empty()) {
        const cnote::HistoryAction& moveAction = session->undoActions.back();
        Check(moveAction.pages.empty() && moveAction.replacementPages.empty(),
              "the move history keeps no whole-page snapshot");
        Check(moveAction.beforeObjects.size() == 1U
                && moveAction.afterObjects.size() == 1U
                && moveAction.pageIndices == std::vector<std::size_t> { 0U }
                && moveAction.beforeObjects.front().strokes.size() == 1U
                && moveAction.afterObjects.front().strokes.size() == 1U
                && moveAction.beforeObjects.front().strokeIndices == std::vector<std::size_t> { 0U },
              "the move history retains only the dragged stroke");
    }
    const cnote::Stroke movedStroke = controller.DocumentRef().PageAt(0).strokes[0];
    Check(!cnote::StrokeEqual(originalStroke, movedStroke), "the drag changed the stroke position");
    Check(controller.Undo(), "undo restores the probe stroke position");
    Check(cnote::StrokeEqual(controller.DocumentRef().PageAt(0).strokes[0], originalStroke),
          "undo restores the moved stroke exactly");
    Check(controller.Redo(), "redo reapplies the move");
    Check(cnote::StrokeEqual(controller.DocumentRef().PageAt(0).strokes[0], movedStroke),
          "redo restores the moved stroke exactly");
    controller.ClearSelection();
    Check(controller.Undo(), "undo restores the probe stroke position again");
    Check(controller.Undo(), "undo removes the move-gesture probe stroke");
    QCoreApplication::processEvents();

    Check(canvas.SurfaceRenderCount() > 0U, "the cached page surface was rendered at least once");


    // (h) Text box resize -> reopen: the editor wraps at the object's pixel
    // width (FixedPixelWidth + lineWrapColumnOrWidth). Regression: the column
    // width was never set, so a fixed-width object wrapped one char per line.
    canvas.SetTool(ui::Tool::Text);
    SendMouse(canvas, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, center, Qt::LeftButton, Qt::NoButton);
    QCoreApplication::processEvents();
    if (canvas.TextEditor() != nullptr && canvas.TextEditor()->isVisible()) {
        canvas.TextEditor()->setPlainText(QStringLiteral("wrap me after a resize"));
        canvas.CommitActiveEdit();
        QCoreApplication::processEvents();
    }
    Check(controller.DocumentRef().PageAt(0).texts.size() == 1U, "wrap probe text committed");
    if (!controller.DocumentRef().PageAt(0).texts.empty()) {
        // Drive the same code path the resize handle uses: an absolute
        // SelectionTransform that narrows the box horizontally.
        const cnote::PageText& original = controller.DocumentRef().PageAt(0).texts[0];
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(original, controller.DocumentRef().PageAt(0).width);
        ui::SelectionTransform transform;
        transform.from.valid = true;
        transform.from.left = bounds.left;
        transform.from.top = bounds.top;
        transform.from.right = bounds.right;
        transform.from.bottom = bounds.bottom;
        transform.to = transform.from;
        transform.to.right = transform.from.left + (transform.from.right - transform.from.left) * 0.25f;
        {
            ui::PageSelection sel;
            sel.texts.push_back(0);
            controller.SelectObjects(0, sel);
        }
        controller.BeginPageGesture(0);
        controller.TransformSelection(0, transform);
        controller.CommitPageGesture();
        canvas.repaint();
        const cnote::PageText& resized = controller.DocumentRef().PageAt(0).texts[0];
        Check(resized.width > 0.0f, "resize gave the text a fixed width");

        // Reopen the editor on the object.
        const QPointF textPt = canvas.PageToScreen(0, { resized.x + resized.width * 0.5f, resized.y + 8.0f });
        SendMouse(canvas, QEvent::MouseButtonPress, textPt, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, textPt, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        Check(canvas.EditOverlayActive(), "text editor reopens on the resized object");
        if (canvas.EditOverlayActive() && canvas.TextEditor() != nullptr) {
            QTextEdit* editor = canvas.TextEditor();
            Check(editor->lineWrapMode() == QTextEdit::FixedPixelWidth,
                  "fixed-width text uses pixel-width wrapping");
            Check(editor->lineWrapColumnOrWidth() > 0,
                  "wrap width is set, not the 0 that wraps one char per line");
            const QTextBlock block = editor->document()->begin();
            const int lines = block.layout() ? block.layout()->lineCount() : 0;
            std::printf("WRAP lines=%d colOrWidth=%d\n", lines, editor->lineWrapColumnOrWidth());
            Check(lines < static_cast<int>(resized.content.size()),
                  "the editor does not wrap one char per line");
            canvas.CancelActiveEdit();
            QCoreApplication::processEvents();
        }
        controller.ClearSelection();
        controller.Undo();
        controller.Undo();
        QCoreApplication::processEvents();
        Check(controller.DocumentRef().PageAt(0).texts.empty(), "wrap probe cleaned up");
    }

    // (j) Reopening an existing text keeps it visible while editing.  The
    // committed object is excluded from the cached raster during the edit and
    // the transparent editor draws it instead; the reopened editor must show
    // the object's glyphs (and fresh keystrokes), not a blank page.
    {
        ui::CanvasInputSettings input = controller.InputSettings();
        const std::uint32_t savedColor = input.objectColor;
        input.objectColor = 0xFFFF0000U;
        controller.SetInputSettings(input);
        canvas.SetTool(ui::Tool::Text);
        SendMouse(canvas, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, center, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        Check(canvas.TextEditor() != nullptr && canvas.TextEditor()->isVisible(), "reopen probe editor opens");
        if (canvas.TextEditor() != nullptr && canvas.TextEditor()->isVisible()) {
            TypeText(*canvas.TextEditor(), QStringLiteral("WWWW MMMM"));
            QCoreApplication::processEvents();
            const InkBox typing = RedInk(canvas.grab().toImage());
            canvas.CommitActiveEdit();
            QCoreApplication::processEvents();
            canvas.repaint();
            const InkBox committed = RedInk(canvas.grab().toImage());

            const QPointF textPt = canvas.PageToScreen(0, {
                controller.DocumentRef().PageAt(0).texts.back().x + 4.0f,
                controller.DocumentRef().PageAt(0).texts.back().y + 4.0f });
            SendMouse(canvas, QEvent::MouseButtonPress, textPt, Qt::LeftButton, Qt::LeftButton);
            SendMouse(canvas, QEvent::MouseButtonRelease, textPt, Qt::LeftButton, Qt::NoButton);
            QCoreApplication::processEvents();
            Check(controller.EditingTextIndex().has_value(), "clicking the committed text reopens it");
            const InkBox reopened = RedInk(canvas.grab().toImage());
            TypeText(*canvas.TextEditor(), QStringLiteral(" WWWW"));
            QCoreApplication::processEvents();
            const InkBox edited = RedInk(canvas.grab().toImage());
            std::printf("REOPEN typing=%s committed=%s reopened=%s edited=%s\n",
                        FormatBox(typing).c_str(), FormatBox(committed).c_str(),
                        FormatBox(reopened).c_str(), FormatBox(edited).c_str());
            Check(typing.valid() && committed.valid(), "new text is visible while typing and after commit");
            Check(BoxNear(reopened, committed, static_cast<int>(3 * devicePixelRatio) + 2),
                  "the reopened editor shows the text where it was committed");
            Check(edited.valid() && edited.x1 > reopened.x1, "keystrokes in the reopened editor are visible");
            canvas.CancelActiveEdit();
            QCoreApplication::processEvents();
            Check(controller.Undo(), "undo removes the reopen probe text");
            QCoreApplication::processEvents();
        }
        input.objectColor = savedColor;
        controller.SetInputSettings(input);
    }

    // (k) EditOverlayActive follows the controller, not the canvas cache: a
    // controller-side cancel makes the canvas report inactive immediately and
    // SyncEditOverlay hides the now-stale editor.
    {
        canvas.SetTool(ui::Tool::Text);
        const QPointF at(canvas.rect().center());
        SendMouse(canvas, QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, at, Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        Check(canvas.EditOverlayActive(), "edit overlay reports active while the controller edits");
        Check(controller.EditingTextIndex().has_value(), "the controller owns the live text edit");

        controller.CancelTextEdit();
        Check(!canvas.EditOverlayActive(), "EditOverlayActive follows the controller, not the cached key");
        canvas.SyncEditOverlay();
        Check(canvas.TextEditor() == nullptr || !canvas.TextEditor()->isVisible(),
              "SyncEditOverlay hides an editor the controller no longer owns");
        Check(controller.DocumentRef().PageAt(0).texts.empty(), "a cancelled text creation removes its placeholder");
        canvas.NotifyDocumentChanged();
        QCoreApplication::processEvents();
    }

    // (i) Precision touchpad routing over overlay chrome.  The sidebar is a
    // child of the main window layered on top of the canvas, so a cursor over
    // it is still "inside the canvas rect"; the Win32 pointer-frame hook used
    // to consume touchpad scrolls anyway and suppress the wheel event the
    // sidebar's own wheelEvent needs.  The route check must walk the window's
    // widget tree like wheel dispatch does.
    QWidget host;
    host.resize(1200, 900);
    ui::CanvasWidget hosted(controller);
    hosted.setParent(&host);
    hosted.setGeometry(0, 0, 1200, 900);
    QWidget overlay(&host);
    overlay.setGeometry(20, 20, 200, 400);
    host.show();
    hosted.show();
    overlay.show();
    QCoreApplication::processEvents();
    const QPoint overOverlay = hosted.mapToGlobal(QPoint(80, 60));
    Check(hosted.rect().contains(hosted.mapFromGlobal(overOverlay)),
          "the overlay sits inside the canvas rect (same overlap as the sidebar)");
    Check(hosted.RoutePrecisionInput(overOverlay) == ui::PrecisionInputRoute::PassThrough,
          "a gesture over the overlay is not claimed by the canvas");
    const QPoint overCanvas = hosted.mapToGlobal(hosted.rect().bottomRight() - QPoint(20, 20));
    Check(hosted.RoutePrecisionInput(overCanvas) == ui::PrecisionInputRoute::Canvas,
          "a gesture over uncovered canvas still routes to the canvas");
    overlay.hide();
    host.hide();
    QCoreApplication::processEvents();



    // (i) Raster budget at max zoom and high DPR.  A page whose full raster
    // exceeds the per-surface budget renders visible tiles (bounded bytes, and
    // at most one paint's worth of them per frame so a zoom settle spreads
    // across frames).  A nearby page that leaves the viewport stays cached, so
    // scrolling back blits instead of re-rendering.
    {
        cnote::AppManager budgetManager;
        cnote::qt::QtDocumentController budgetController(budgetManager);
        budgetController.NewBlankDocument();
        ui::CanvasWidget budgetCanvas(budgetController);
        budgetCanvas.resize(1400, 1400);
        budgetCanvas.SetTool(ui::Tool::Draw);
        budgetCanvas.SetZoom(ui::CanvasWidget::kMaxZoom);
        budgetCanvas.show();
        budgetCanvas.CenterOnPage(0);
        Pump(300);
        budgetCanvas.repaint();
        const std::size_t tiledCount = budgetCanvas.CachedTileCount();
        const std::size_t tiledBytes = budgetCanvas.CachedSurfaceBytes();
        const std::size_t lastPaintBytes = budgetCanvas.LastPaintSurfaceBytes();
        std::printf("RASTER-BUDGET dpr=%.2f zoom=%.2f tiles=%zu bytes=%zu peak=%zu lastPaint=%zu peakPaint=%zu renders=%llu\n",
            devicePixelRatio, static_cast<double>(ui::CanvasWidget::kMaxZoom),
            tiledCount, tiledBytes, budgetCanvas.PeakSurfaceBytes(), lastPaintBytes,
            budgetCanvas.PeakPaintSurfaceBytes(),
            static_cast<unsigned long long>(budgetCanvas.SurfaceRenderCount()));
        Check(tiledCount > 0U, "the max-zoom page renders as tiles above the surface budget");
        Check(budgetCanvas.PeakPaintSurfaceBytes() <= cnote::render::kSurfaceRenderBytesPerPaint,
            "every paint's raster bytes stay inside the per-paint budget");
        Check(tiledBytes <= cnote::render::kCanvasSurfaceCacheBytes,
            "the settled raster cache stays inside the canvas budget");
        Check(budgetCanvas.PeakSurfaceBytes()
                <= cnote::render::kCanvasSurfaceCacheBytes + cnote::render::kSurfaceRenderBytesPerPaint,
            "peak raster bytes stay bounded at max zoom");
        if (devicePixelRatio > 1.5) {
            // The visible tiles need more bytes than one paint may render, so
            // they only all exist because deferred frames filled in the rest.
            Check(tiledBytes > cnote::render::kSurfaceRenderBytesPerPaint,
                "the tile set spans more than one paint's budget (spread across frames)");
        }

        // Tiles draw the real page content at the right place: a red stroke
        // committed at the page centre shows up in the grab.  The commit fast
        // path must composite into the cached tiles (no page re-render) and the
        // composited tiles must match a fresh tiled render of the same page.
        const cnote::Page& page = budgetController.DocumentRef().PageAt(0);
        cnote::StrokeStyle budgetStyle;
        budgetStyle.color = 0xFFFF0000U;
        budgetStyle.width = 8.0f;
        budgetController.SetActiveStrokeStyle(budgetStyle);
        const QPointF center = budgetCanvas.PageToScreen(0, { page.width * 0.5f, page.height * 0.5f });

        // Draw a few strokes first so the page is not trivially sparse when the
        // timing below re-renders it.
        for (int index = 0; index < 12; ++index) {
            const QPointF offset(0.0, -40.0 + (static_cast<double>(index) * 6.0));
            SendMouse(budgetCanvas, QEvent::MouseButtonPress, center + offset + QPointF(-18.0, 0.0),
                Qt::LeftButton, Qt::LeftButton);
            SendMouse(budgetCanvas, QEvent::MouseMove, center + offset + QPointF(18.0, 0.0),
                Qt::NoButton, Qt::LeftButton);
            SendMouse(budgetCanvas, QEvent::MouseButtonRelease, center + offset + QPointF(18.0, 0.0),
                Qt::LeftButton, Qt::NoButton);
        }
        QCoreApplication::processEvents();
        Pump(300);
        budgetCanvas.repaint();
        const std::size_t tilesBeforeCommit = budgetCanvas.CachedTileCount();
        const std::uint64_t rendersBeforeCommit = budgetCanvas.SurfaceRenderCount();

        // A stroke spanning a tile edge (tile origins are multiples of
        // render::PageTileSize's aligned grid in device pixels).
        const ui::CanvasPageView commitView = budgetCanvas.CalculatePageView(0);
        cnote::render::PageRenderParams tileParams;
        tileParams.scale = commitView.scale;
        tileParams.devicePixelRatio = static_cast<float>(devicePixelRatio);
        tileParams.textPixelRatio = 1.0f;
        const int tileSize = cnote::render::PageTileSize(tileParams);
        const double deviceScale = static_cast<double>(commitView.scale) * devicePixelRatio;
        const double centerDeviceX = (static_cast<double>(page.width) * 0.5) * deviceScale;
        const int boundary = std::max(1, static_cast<int>(std::llround(centerDeviceX / tileSize))) * tileSize;
        const double boundaryPageX = boundary / deviceScale;
        const QPointF spanCenter = budgetCanvas.PageToScreen(
            0, { static_cast<float>(boundaryPageX), page.height * 0.5f });

        QElapsedTimer commitClock;
        commitClock.start();
        SendMouse(budgetCanvas, QEvent::MouseButtonPress, spanCenter + QPointF(-8.0, 0.0),
            Qt::LeftButton, Qt::LeftButton);
        SendMouse(budgetCanvas, QEvent::MouseMove, spanCenter + QPointF(8.0, 0.0),
            Qt::NoButton, Qt::LeftButton);
        SendMouse(budgetCanvas, QEvent::MouseButtonRelease, spanCenter + QPointF(8.0, 0.0),
            Qt::LeftButton, Qt::NoButton);
        const qint64 commitMicros = commitClock.nsecsElapsed() / 1000;
        QCoreApplication::processEvents();
        budgetCanvas.repaint();
        const std::uint64_t rendersAfterCommit = budgetCanvas.SurfaceRenderCount();
        const QImage composited = budgetCanvas.grab().toImage();
        const InkBox tiledInk = RedInk(composited);
        std::printf("RASTER-BUDGET commit us=%lld rendersBefore=%llu rendersAfter=%llu tiles=%zu->%zu tiledInk=%s\n",
            static_cast<long long>(commitMicros),
            static_cast<unsigned long long>(rendersBeforeCommit),
            static_cast<unsigned long long>(rendersAfterCommit),
            tilesBeforeCommit, budgetCanvas.CachedTileCount(), FormatBox(tiledInk).c_str());
        Check(tiledInk.valid(), "the tiled surface paints committed ink at max zoom");
        Check(rendersAfterCommit == rendersBeforeCommit,
            "committing a stroke on a tiled page composites instead of re-rendering it");
        Check(budgetCanvas.CachedTileCount() >= tilesBeforeCommit,
            "committing keeps the cached tiles");

        // Reference: a fresh tiled render of the same page.  Undo then redo
        // bumps the epoch twice, invalidating the tiles; the next paints
        // rasterize them from the page content (what the old commit fallback
        // forced).  Time that re-render for the latency comparison.
        QElapsedTimer rerenderClock;
        rerenderClock.start();
        Check(budgetController.Undo(), "tiled-commit probe: undo removes the stroke");
        Check(budgetController.Redo(), "tiled-commit probe: redo restores the stroke");
        std::size_t rerenderTiles = budgetCanvas.CachedTileCount();
        for (int attempt = 0; attempt < 12; ++attempt) {
            Pump(20);
            budgetCanvas.repaint();
            const std::size_t now = budgetCanvas.CachedTileCount();
            if (now == rerenderTiles && attempt > 0) {
                break;
            }
            rerenderTiles = now;
        }
        const qint64 rerenderMicros = rerenderClock.nsecsElapsed() / 1000;
        const QImage fresh = budgetCanvas.grab().toImage();
        const std::uint64_t rendersAfterFresh = budgetCanvas.SurfaceRenderCount();
        int differingPixels = 0;
        int maxChannelDelta = 0;
        for (int y = 0; y < fresh.height(); ++y) {
            if (std::memcmp(fresh.constScanLine(y), composited.constScanLine(y),
                    static_cast<std::size_t>(fresh.width()) * 4U) == 0) {
                continue;
            }
            for (int x = 0; x < fresh.width(); ++x) {
                const QRgb a = composited.pixel(x, y);
                const QRgb b = fresh.pixel(x, y);
                if (a != b) {
                    ++differingPixels;
                    for (int shift = 0; shift <= 24; shift += 8) {
                        maxChannelDelta = std::max(maxChannelDelta,
                            std::abs((static_cast<int>((a >> shift) & 0xFFU))
                                - static_cast<int>((b >> shift) & 0xFFU)));
                    }
                }
            }
        }
        std::printf("TILED-COMMIT freshRender us=%lld freshRenders=%llu differingPixels=%d maxChannelDelta=%d\n",
            static_cast<long long>(rerenderMicros),
            static_cast<unsigned long long>(rendersAfterFresh - rendersAfterCommit),
            differingPixels, maxChannelDelta);
        Check(rendersAfterFresh > rendersAfterCommit,
            "tiled-commit probe: the epoch bump really re-rendered the tiles");
        Check(differingPixels == 0,
            "composited tiles match a fresh tiled render (no seam at the tile edge)");
        Check(budgetCanvas.PeakSurfaceBytes()
                <= cnote::render::kCanvasSurfaceCacheBytes + cnote::render::kSurfaceRenderBytesPerPaint,
            "committed-ink repaint keeps peak raster bytes bounded");
    }
    // (j) Zoom ticks stretch a snapshot instead of rendering the page every
    // tick: on page 0 (PendingStrokePage() reports 0 when no stroke is
    // pending), from a view tiled at max zoom (its backdrop is the snapshot),
    // and after a stroke committed at that zoom (the commit composites into
    // the backdrop instead of dropping it).
    {
        cnote::AppManager zoomManager;
        cnote::qt::QtDocumentController zoomController(zoomManager);
        zoomController.NewBlankDocument();
        ui::CanvasWidget zoomCanvas(zoomController);
        zoomCanvas.resize(1200, 900);
        zoomCanvas.SetTool(ui::Tool::Draw);
        zoomCanvas.show();
        zoomCanvas.CenterOnPage(0);
        const auto settle = [&zoomCanvas]() {
            Pump(300);
            zoomCanvas.repaint();
            // Backdrops deferred by the per-paint budget land on the next frame.
            Pump(100);
        };
        const auto rendersOverTicks = [&zoomCanvas](int steps) {
            const std::uint64_t before = zoomCanvas.SurfaceRenderCount();
            const QPointF anchor = QRectF(zoomCanvas.rect()).center();
            for (int tick = 0; tick < 3; ++tick) {
                zoomCanvas.ZoomBySteps(steps, anchor);
                zoomCanvas.repaint();
            }
            return zoomCanvas.SurfaceRenderCount() - before;
        };
        settle();
        Check(rendersOverTicks(1) == 0U, "zoom ticks on page 0 stretch the snapshot instead of re-rendering");

        zoomCanvas.SetZoom(ui::CanvasWidget::kMaxZoom);
        settle();
        Check(zoomCanvas.CachedTileCount() > 0U, "max zoom tiles the page");
        Check(rendersOverTicks(-1) == 0U, "zoom ticks from a tiled view stretch its backdrop");

        zoomCanvas.SetZoom(ui::CanvasWidget::kMaxZoom);
        settle();
        const QPointF strokeAt = QRectF(zoomCanvas.rect()).center();
        SendMouse(zoomCanvas, QEvent::MouseButtonPress, strokeAt + QPointF(-30.0, 0.0),
            Qt::LeftButton, Qt::LeftButton);
        SendMouse(zoomCanvas, QEvent::MouseMove, strokeAt + QPointF(30.0, 0.0), Qt::NoButton, Qt::LeftButton);
        SendMouse(zoomCanvas, QEvent::MouseButtonRelease, strokeAt + QPointF(30.0, 0.0),
            Qt::LeftButton, Qt::NoButton);
        QCoreApplication::processEvents();
        zoomCanvas.repaint();
        Check(zoomController.DocumentRef().PageAt(0).strokes.size() == 1U, "the tiled-zoom stroke committed");
        Check(rendersOverTicks(-1) == 0U, "a stroke committed on a tiled page keeps its zoom backdrop");
    }
    // (k) Erasing on a tiled page re-renders only the erased region into the
    // cached tiles and backdrop (no page re-render), and the result matches a
    // cold render of the same view.  (l) An edit whose replacement tiles do
    // not fit one paint's budget never shows a hole: the first paint after it
    // draws the page's previous rasters under the tiles it could render.
    {
        cnote::AppManager eraseManager;
        cnote::qt::QtDocumentController eraseController(eraseManager);
        eraseController.NewBlankDocument();
        const auto showAtMaxZoom = [](ui::CanvasWidget& view) {
            view.resize(1400, 1400);
            view.show();
            view.SetZoom(ui::CanvasWidget::kMaxZoom);
            view.CenterOnPage(0);
            Pump(300);
            view.repaint();
            Pump(100);
        };
        ui::CanvasWidget eraseCanvas(eraseController);
        // The app's SessionChanged wiring (QtMainWindow): commits and undo
        // reach the canvas through NotifyDocumentChanged.
        QObject::connect(&eraseController, &cnote::qt::QtDocumentController::SessionChanged,
            &eraseCanvas, [&eraseCanvas]() { eraseCanvas.NotifyDocumentChanged(); });
        eraseCanvas.NotifyDocumentChanged();
        eraseCanvas.SetTool(ui::Tool::Draw);
        showAtMaxZoom(eraseCanvas);
        const QPointF middle = QRectF(eraseCanvas.rect()).center();
        for (int index = 0; index < 4; ++index) {
            const QPointF offset(0.0, -90.0 + (index * 60.0));
            SendMouse(eraseCanvas, QEvent::MouseButtonPress, middle + offset + QPointF(-200.0, 0.0),
                Qt::LeftButton, Qt::LeftButton);
            SendMouse(eraseCanvas, QEvent::MouseMove, middle + offset + QPointF(200.0, 10.0),
                Qt::NoButton, Qt::LeftButton);
            SendMouse(eraseCanvas, QEvent::MouseButtonRelease, middle + offset + QPointF(200.0, 10.0),
                Qt::LeftButton, Qt::NoButton);
        }
        Pump(100);
        eraseCanvas.repaint();
        Check(eraseCanvas.CachedTileCount() > 0U, "erase probe: the page is tiled");
        const std::uint64_t rendersBeforeErase = eraseCanvas.SurfaceRenderCount();
        const std::uint64_t patchesBeforeErase = eraseCanvas.SurfacePatchCount();
        eraseCanvas.SetTool(ui::Tool::Erase);
        SendMouse(eraseCanvas, QEvent::MouseButtonPress, middle + QPointF(-40.0, -120.0), Qt::LeftButton, Qt::LeftButton);
        SendMouse(eraseCanvas, QEvent::MouseMove, middle + QPointF(-40.0, -50.0), Qt::NoButton, Qt::LeftButton);
        SendMouse(eraseCanvas, QEvent::MouseButtonRelease, middle + QPointF(-40.0, -50.0), Qt::LeftButton, Qt::NoButton);
        // Let the eraser trail fade before comparing pixels.
        Pump(1200);
        eraseCanvas.repaint();
        Check(eraseController.DocumentRef().PageAt(0).strokes.size() < 4U, "erase probe: the drag erased ink");
        Check(eraseCanvas.SurfaceRenderCount() == rendersBeforeErase,
            "an erase on a tiled page re-renders no tile or backdrop");
        Check(eraseCanvas.SurfacePatchCount() > patchesBeforeErase,
            "an erase on a tiled page patches the erased region into the cached rasters");
        const QImage patched = eraseCanvas.grab().toImage();
        ui::CanvasWidget coldCanvas(eraseController);
        showAtMaxZoom(coldCanvas);
        const QImage cold = coldCanvas.grab().toImage();
        int differing = 0;
        if (patched.size() == cold.size()) {
            for (int y = 0; y < cold.height(); ++y) {
                for (int x = 0; x < cold.width(); ++x) {
                    differing += patched.pixel(x, y) != cold.pixel(x, y) ? 1 : 0;
                }
            }
        }
        std::printf("ERASE-PATCH differing=%d\n", differing);
        Check(patched.size() == cold.size() && differing == 0,
            "the patched tiles match a cold render of the erased page");
        coldCanvas.hide();

        // (l) Undo bumps the page epoch with no patch: every tile re-renders.
        Check(eraseController.Undo(), "no-hole probe: undo restores the erased ink");
        const double dpr = eraseCanvas.devicePixelRatioF();
        // Canvas-colored device pixels inside the page (inset past its border).
        const auto canvasInsidePage = [&eraseCanvas, dpr](const QImage& frame) {
            const ui::CanvasPageView pageView = eraseCanvas.CalculatePageView(0);
            const QRect pageDevice = QRectF(pageView.rect.topLeft() * dpr, pageView.rect.bottomRight() * dpr)
                .toAlignedRect().adjusted(2, 2, -2, -2).intersected(frame.rect());
            int count = 0;
            for (int y = pageDevice.top(); y <= pageDevice.bottom(); ++y) {
                for (int x = pageDevice.left(); x <= pageDevice.right(); ++x) {
                    count += (frame.pixel(x, y) & 0xFFFFFFU) == (cnote::settings::kDefaultCanvasColor & 0xFFFFFFU) ? 1 : 0;
                }
            }
            return count;
        };
        const int holes = canvasInsidePage(eraseCanvas.grab().toImage());
        std::printf("NO-HOLE lastPaintBytes=%zu holes=%d\n", eraseCanvas.LastPaintSurfaceBytes(), holes);
        Check(holes == 0, "the first paint after an edit shows no canvas through the page");

        // Tiles meet without a seam wherever the page origin falls between
        // device pixels: a fractional DPR puts it on a half pixel for some
        // pans, and adjacent tiles straddling the zero crossing used to round
        // apart and leave a device column/row of canvas between them.
        int seams = 0;
        for (int step = 0; step < 4; ++step) {
            eraseCanvas.PanBy(QPointF(1.0, 1.0));
            Pump(50);
            eraseCanvas.grab();
            seams += canvasInsidePage(eraseCanvas.grab().toImage());
        }
        std::printf("TILE-SEAMS seams=%d\n", seams);
        Check(seams == 0, "adjacent tiles leave no canvas seam at any sub-pixel page origin");
    }
    // (m) Background rendering: a paint queues the rasters it lacks instead of
    // rendering them inline, the finished frame is pixel-identical to an inline
    // render of the same view, and the page below the viewport is rendered
    // ahead so scrolling to it renders nothing.
    {
        cnote::AppManager asyncManager;
        cnote::qt::QtDocumentController asyncController(asyncManager);
        asyncController.NewBlankDocument();
        static_cast<void>(asyncController.InsertPages(1, 4, ui::NewPageDraft {}));
        const auto showAt = [](ui::CanvasWidget& view, float zoom) {
            view.resize(1200, 900);
            view.show();
            view.SetZoom(zoom);
            view.CenterOnPage(0);
            Pump(300);
        };
        ui::CanvasWidget inlineCanvas(asyncController);
        inlineCanvas.SetTool(ui::Tool::Draw);
        showAt(inlineCanvas, ui::CanvasWidget::kMaxZoom);
        const QPointF middle = QRectF(inlineCanvas.rect()).center();
        for (int index = 0; index < 5; ++index) {
            const QPointF offset(0.0, -120.0 + (index * 60.0));
            SendMouse(inlineCanvas, QEvent::MouseButtonPress, middle + offset + QPointF(-300.0, 0.0),
                Qt::LeftButton, Qt::LeftButton);
            SendMouse(inlineCanvas, QEvent::MouseMove, middle + offset + QPointF(300.0, 20.0),
                Qt::NoButton, Qt::LeftButton);
            SendMouse(inlineCanvas, QEvent::MouseButtonRelease, middle + offset + QPointF(300.0, 20.0),
                Qt::LeftButton, Qt::NoButton);
        }
        Pump(100);
        inlineCanvas.repaint();
        const QImage inlineFrame = inlineCanvas.grab().toImage();
        inlineCanvas.hide();

        // A cold canvas: its first paint queues the tiles it lacks and renders
        // none inline.  grab() paints synchronously; finished renders are only
        // applied by the event loop, so nothing arrives in between.
        ui::CanvasWidget asyncCanvas(asyncController);
        asyncCanvas.SetBackgroundRendering(true);
        asyncCanvas.resize(1200, 900);
        asyncCanvas.SetZoom(ui::CanvasWidget::kMaxZoom);
        asyncCanvas.CenterOnPage(0);
        static_cast<void>(asyncCanvas.grab());
        asyncCanvas.show();
        Check(asyncCanvas.PendingRenderCount() > 0U, "a paint queues the rasters it lacks");
        Check(asyncCanvas.SurfaceRenderCount() == 0U, "a paint renders no raster inline");
        asyncCanvas.FinishPendingRenders();
        Check(asyncCanvas.SurfaceRenderCount() > 0U, "the queued rasters arrive");
        Pump(300);
        asyncCanvas.repaint();
        asyncCanvas.FinishPendingRenders();
        const QImage asyncFrame = asyncCanvas.grab().toImage();
        int differing = 0;
        if (asyncFrame.size() == inlineFrame.size()) {
            for (int y = 0; y < asyncFrame.height(); ++y) {
                for (int x = 0; x < asyncFrame.width(); ++x) {
                    differing += asyncFrame.pixel(x, y) != inlineFrame.pixel(x, y) ? 1 : 0;
                }
            }
        }
        std::printf("BACKGROUND-RENDER renders=%llu differing=%d\n",
            static_cast<unsigned long long>(asyncCanvas.SurfaceRenderCount()), differing);
        Check(asyncCanvas.CachedTileCount() > 0U, "background probe: the page is tiled");
        Check(asyncFrame.size() == inlineFrame.size() && differing == 0,
            "background-rendered tiles match an inline render of the same view");

        // Fit zoom: the first page below the viewport is rendered ahead, so
        // its raster is cached before it scrolls in.
        asyncCanvas.SetZoom(1.0f);
        asyncCanvas.CenterOnPage(0);
        Pump(300);
        asyncCanvas.repaint();
        asyncCanvas.FinishPendingRenders();
        std::size_t below = 0;
        while (below < 5U && asyncCanvas.CalculatePageView(below).rect.top() <= asyncCanvas.height()) {
            ++below;
        }
        Check(below < 5U && asyncCanvas.CalculatePageView(below).rect.top() < 2 * asyncCanvas.height(),
            "prefetch probe: a page starts within one viewport below");
        // One raster per page in view, plus the page below.
        Check(asyncCanvas.CachedSurfaceCount() >= below + 1U,
            "the page below the viewport was rendered ahead of the scroll");
    }
    // (n) A stroke committed while its page's tiles are still on the render
    // worker: the commit renders nothing inline, the stroke stays on screen
    // (drawn from the stroke itself over the placeholder), and once the tiles
    // land the frame matches an inline render, with no double-drawn ink.
    {
        cnote::AppManager inkManager;
        cnote::qt::QtDocumentController inkController(inkManager);
        inkController.NewBlankDocument();
        ui::CanvasWidget canvas(inkController);
        QObject::connect(&inkController, &cnote::qt::QtDocumentController::SessionChanged, &canvas,
            [&canvas]() { canvas.NotifyDocumentChanged(); });
        canvas.SetBackgroundRendering(true);
        canvas.SetTool(ui::Tool::Draw);
        canvas.resize(1200, 900);
        canvas.SetZoom(ui::CanvasWidget::kMaxZoom);
        canvas.CenterOnPage(0);
        canvas.show();
        // Paints synchronously and queues the tiles; finished renders are only
        // applied by the event loop, which this block does not run until the
        // stroke is committed.
        static_cast<void>(canvas.grab());
        const QPointF middle = QRectF(canvas.rect()).center();
        const QPointF from = middle + QPointF(-300.0, 0.0);
        const QPointF to = middle + QPointF(300.0, 0.0);
        SendMouse(canvas, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, middle, Qt::NoButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        Check(inkController.DocumentRef().PageAt(0).strokes.size() == 1U, "committed-ink probe: the stroke committed");
        Check(canvas.PendingRenderCount() > 0U, "committed-ink probe: the page's tiles are still pending");
        const std::uint64_t rendersBefore = canvas.SurfaceRenderCount();
        const QImage committedFrame = canvas.grab().toImage();
        Check(canvas.SurfaceRenderCount() == rendersBefore, "a stroke committed over pending tiles renders nothing inline");
        const auto inkNear = [](const QImage& image, QPoint centre) {
            int ink = 0;
            for (int y = centre.y() - 6; y <= centre.y() + 6; ++y) {
                for (int x = centre.x() - 6; x <= centre.x() + 6; ++x) {
                    ink += image.rect().contains(x, y) && qGray(image.pixel(x, y)) < 160 ? 1 : 0;
                }
            }
            return ink;
        };
        const qreal dpr = committedFrame.devicePixelRatio();
        const QPoint probe = (middle * dpr).toPoint();
        std::printf("COMMITTED-INK ink=%d pending=%zu\n", inkNear(committedFrame, probe), canvas.PendingRenderCount());
        Check(inkNear(committedFrame, probe) > 0, "the committed stroke stays visible while its tiles render");
        // Undo takes the stroke off the page: its ink goes with it at once,
        // and redo brings the stroke back through the page's own raster.
        Check(inkController.Undo(), "committed-ink probe: the stroke undoes");
        Check(inkNear(canvas.grab().toImage(), probe) == 0, "an undone stroke leaves no committed ink behind");
        Check(inkController.Redo(), "committed-ink probe: the stroke redoes");
        Check(inkNear(canvas.grab().toImage(), probe) > 0, "a redone stroke shows again");

        canvas.FinishPendingRenders();
        canvas.repaint();
        canvas.FinishPendingRenders();
        const QImage settledFrame = canvas.grab().toImage();
        ui::CanvasWidget reference(inkController);
        reference.resize(1200, 900);
        reference.show();
        reference.SetZoom(ui::CanvasWidget::kMaxZoom);
        reference.CenterOnPage(0);
        Pump(300);
        reference.repaint();
        const QImage referenceFrame = reference.grab().toImage();
        int differing = 0;
        if (settledFrame.size() == referenceFrame.size()) {
            for (int y = 0; y < settledFrame.height(); ++y) {
                for (int x = 0; x < settledFrame.width(); ++x) {
                    differing += settledFrame.pixel(x, y) != referenceFrame.pixel(x, y) ? 1 : 0;
                }
            }
        }
        std::printf("COMMITTED-INK settled differing=%d\n", differing);
        Check(settledFrame.size() == referenceFrame.size() && differing == 0,
            "once the tiles land, the stroke is drawn exactly once");
    }
    // Text edits keep the page on screen: creating, committing, re-opening
    // and cancelling a text patch the object's bounds into the page's raster.
    // Creating and committing bump the page epoch, which used to drop the
    // raster, so the next paint waited on the worker with the page blank.
    {
        cnote::AppManager textManager;
        cnote::qt::QtDocumentController textController(textManager);
        textController.NewBlankDocument();
        ui::CanvasWidget canvas(textController);
        QObject::connect(&textController, &cnote::qt::QtDocumentController::SessionChanged, &canvas,
            [&canvas]() { canvas.NotifyDocumentChanged(); });
        canvas.SetBackgroundRendering(true);
        canvas.resize(1200, 900);
        canvas.show();
        canvas.CenterOnPage(0);
        Pump(300);
        canvas.repaint();
        canvas.FinishPendingRenders();
        Pump(100);
        canvas.repaint();
        Check(canvas.PendingRenderCount() == 0U, "text-edit probe: the page's raster is cached");
        const QPointF middle = QRectF(canvas.rect()).center();
        canvas.CreateTextAt(0, canvas.ScreenToPage(canvas.CalculatePageView(0), middle, false), 0.0f);
        static_cast<void>(canvas.grab());
        Check(canvas.TextEditor() != nullptr && canvas.EditOverlayActive(), "text-edit probe: the editor opens");
        Check(canvas.PendingRenderCount() == 0U, "creating a text keeps the page's raster");
        if (canvas.TextEditor() != nullptr) {
            canvas.TextEditor()->insertPlainText(QStringLiteral("hello"));
        }
        canvas.CommitActiveEdit();
        const QImage committedFrame = canvas.grab().toImage();
        Check(textController.DocumentRef().PageAt(0).texts.size() == 1U, "text-edit probe: the text commits");
        Check(canvas.PendingRenderCount() == 0U, "committing a text keeps the page's raster");
        canvas.BeginTextEdit(0, 0);
        static_cast<void>(canvas.grab());
        Check(canvas.PendingRenderCount() == 0U, "re-opening a text keeps the page's raster");
        canvas.CancelActiveEdit();
        const QImage cancelledFrame = canvas.grab().toImage();
        Check(canvas.PendingRenderCount() == 0U, "cancelling a text edit keeps the page's raster");

        ui::CanvasWidget reference(textController);
        reference.resize(1200, 900);
        reference.show();
        reference.CenterOnPage(0);
        Pump(300);
        reference.repaint();
        const QImage referenceFrame = reference.grab().toImage();
        const auto differing = [&referenceFrame](const QImage& frame) {
            if (frame.size() != referenceFrame.size()) {
                return -1;
            }
            int count = 0;
            for (int y = 0; y < frame.height(); ++y) {
                for (int x = 0; x < frame.width(); ++x) {
                    count += frame.pixel(x, y) != referenceFrame.pixel(x, y) ? 1 : 0;
                }
            }
            return count;
        };
        std::printf("TEXT-EDIT-PATCH committed=%d cancelled=%d\n", differing(committedFrame), differing(cancelledFrame));
        Check(differing(committedFrame) == 0, "the committed text's patch matches a cold render");
        Check(differing(cancelledFrame) == 0, "the cancelled edit's patch matches a cold render");
    }
    // (o) A page with formulas (display and inline) renders on the worker too:
    // its first paint renders nothing inline, the result is pixel-identical to
    // an inline render, and the GUI thread can keep parsing formulas while the
    // worker draws (MicroTeX runs under its engine lock).
    {
        cnote::Page mathPage;
        mathPage.width = 612.0f;
        mathPage.height = 792.0f;
        const std::u16string formulas[] = {
            u"\\int_0^1 x^2\\,dx = \\frac{1}{3}", u"e^{i\\pi} + 1 = 0", u"\\sum_{k=1}^{n} k = \\frac{n(n+1)}{2}",
            u"\\sqrt{a^2 + b^2}", u"\\begin{pmatrix} 1 & 0 \\\\ 0 & 1 \\end{pmatrix}",
        };
        std::uint64_t id = 1;
        float y = 300.0f;
        for (const std::u16string& source : formulas) {
            cnote::PageLatex latex;
            latex.id = id++;
            latex.x = 200.0f;
            latex.y = y;
            latex.fontSize = 20.0f;
            latex.content = source;
            latex.rotationDegrees = id == 4U ? 12.0f : 0.0f;
            mathPage.latexes.push_back(std::move(latex));
            y += 40.0f;
        }
        cnote::PageText inlineMath;
        inlineMath.id = id++;
        inlineMath.x = 200.0f;
        inlineMath.y = 260.0f;
        inlineMath.width = 300.0f;
        inlineMath.fontSize = 16.0f;
        inlineMath.content = u"Area $\\pi r^2$ and ratio $\\frac{a}{b}$";
        mathPage.texts.push_back(std::move(inlineMath));
        std::vector<cnote::Page> mathPages;
        mathPages.push_back(std::move(mathPage));
        auto mathSession = std::make_shared<cnote::ProjectSession>();
        mathSession->document = cnote::Document::CreateEditable(
            std::filesystem::path("math.cnote"), std::move(mathPages), 0, cnote::Document::PageDefaults {});
        cnote::AppManager mathManager;
        cnote::qt::QtDocumentController mathController(mathManager);
        mathController.AttachSession(mathSession);
        const auto place = [](ui::CanvasWidget& view) {
            view.resize(1200, 900);
            view.SetZoom(ui::CanvasWidget::kMaxZoom * 0.5f);
            view.CenterOnPage(0);
        };

        ui::CanvasWidget inlineCanvas(mathController);
        place(inlineCanvas);
        inlineCanvas.show();
        Pump(300);
        inlineCanvas.repaint();
        const QImage inlineFrame = inlineCanvas.grab().toImage();
        inlineCanvas.hide();

        ui::CanvasWidget mathCanvas(mathController);
        mathCanvas.SetBackgroundRendering(true);
        place(mathCanvas);
        static_cast<void>(mathCanvas.grab());
        Check(mathCanvas.PendingRenderCount() > 0U, "a page with formulas queues its rasters");
        Check(mathCanvas.SurfaceRenderCount() == 0U, "a page with formulas renders nothing inline");
        // The GUI thread parses and measures while the worker draws.
        for (int index = 0; index < 200; ++index) {
            const std::u16string source = u"x_{" + std::u16string(1, static_cast<char16_t>(u'a' + (index % 26))) + u"}^{"
                + std::u16string(1, static_cast<char16_t>(u'0' + (index % 10))) + u"}";
            static_cast<void>(cnote::latex::Measure(cnote::latex::Parse(source, 12.0f + static_cast<float>(index % 7), false)));
        }
        mathCanvas.show();
        mathCanvas.FinishPendingRenders();
        Pump(300);
        mathCanvas.repaint();
        mathCanvas.FinishPendingRenders();
        const QImage mathFrame = mathCanvas.grab().toImage();
        int differing = 0;
        if (mathFrame.size() == inlineFrame.size()) {
            for (int row = 0; row < mathFrame.height(); ++row) {
                for (int column = 0; column < mathFrame.width(); ++column) {
                    differing += mathFrame.pixel(column, row) != inlineFrame.pixel(column, row) ? 1 : 0;
                }
            }
        }
        // Dark pixels on the (white) page, not the backdrop around it.
        const qreal frameDpr = mathFrame.devicePixelRatio();
        const QRect pageRect = QRectF(mathCanvas.CalculatePageView(0).rect.topLeft() * frameDpr,
            mathCanvas.CalculatePageView(0).rect.size() * frameDpr).toAlignedRect().intersected(mathFrame.rect());
        int ink = 0;
        for (int row = pageRect.top(); row <= pageRect.bottom(); row += 2) {
            for (int column = pageRect.left(); column <= pageRect.right(); column += 2) {
                ink += qGray(mathFrame.pixel(column, row)) < 96 ? 1 : 0;
            }
        }
        std::printf("FORMULA-BACKGROUND renders=%llu differing=%d ink=%d\n",
            static_cast<unsigned long long>(mathCanvas.SurfaceRenderCount()), differing, ink);
        Check(ink > 200, "formula probe: the formulas are on screen");
        Check(mathFrame.size() == inlineFrame.size() && differing == 0,
            "formulas rendered on the worker match an inline render");
    }
    {
        cnote::AppManager nearbyManager;
        cnote::qt::QtDocumentController nearbyController(nearbyManager);
        nearbyController.NewBlankDocument();
        ui::CanvasWidget nearbyCanvas(nearbyController);
        nearbyCanvas.resize(1200, 900);
        nearbyCanvas.SetTool(ui::Tool::Select);
        nearbyCanvas.show();
        QCoreApplication::processEvents();
        ui::NewPageDraft draft {};
        Check(nearbyController.InsertPages(1, 1, draft) == 1U, "nearby-cache probe: second page appended");
        nearbyCanvas.SetZoom(1.0f);
        Pump(200);
        nearbyCanvas.CenterOnPage(0);
        nearbyCanvas.repaint();
        nearbyCanvas.CenterOnPage(1);
        Pump(20);
        nearbyCanvas.repaint();
        const std::uint64_t beforeReturn = nearbyCanvas.SurfaceRenderCount();
        const std::size_t cachedBeforeReturn = nearbyCanvas.CachedSurfaceCount();
        nearbyCanvas.CenterOnPage(0);
        Pump(20);
        nearbyCanvas.repaint();
        std::printf("NEARBY-CACHE cachedPages=%zu rendersBefore=%llu rendersAfter=%llu bytes=%zu\n",
            cachedBeforeReturn, static_cast<unsigned long long>(beforeReturn),
            static_cast<unsigned long long>(nearbyCanvas.SurfaceRenderCount()),
            nearbyCanvas.CachedSurfaceBytes());
        Check(cachedBeforeReturn >= 2U, "the page that left the viewport stays cached");
        Check(nearbyCanvas.SurfaceRenderCount() == beforeReturn,
            "scrolling back to a nearby page reuses its cached raster");
    }

    // --- Cached document-space page layout ----------------------------------
    //
    // The layout cache must reproduce the pre-cache views exactly at every
    // zoom and fractional pan in short and long documents, invalidate through
    // the window's SessionChanged -> NotifyDocumentChanged wiring when pages
    // are inserted, and cost O(log pages) per pointer event instead of
    // O(pages).  The oracle above is the old implementation verbatim.
    {
        cnote::AppManager layoutManager;
        cnote::qt::QtDocumentController layoutController(layoutManager);
        layoutController.NewBlankDocument();
        ui::CanvasWidget layoutCanvas(layoutController);
        layoutCanvas.resize(940, 720);
        layoutCanvas.SetTool(ui::Tool::Select);
        layoutCanvas.show();
        // The application wiring (QtMainWindow): every committed session change
        // notifies the canvas, which is where a page count/size change must
        // invalidate the cached layout.
        QObject::connect(&layoutController, &cnote::qt::QtDocumentController::SessionChanged,
            &layoutCanvas, [&layoutCanvas]() { layoutCanvas.NotifyDocumentChanged(); });
        QCoreApplication::processEvents();

        const float zooms[] = { 0.35f, 0.5f, 1.0f, 1.75f, 3.0f };
        const QPointF pans[] = {
            QPointF(0.0, 0.0),
            QPointF(0.25, -0.75),
            QPointF(-6.5, 3.25),
            QPointF(31.75, -12.5),
        };
        const ui::NewPageDraft drafts[] = {
            ui::NewPageDraft { 595.0f, 842.0f, 0xFFFFFFFFU },
            ui::NewPageDraft { 842.0f, 595.0f, 0xFFF8FAFCU },
            ui::NewPageDraft { 320.0f, 1240.0f, 0xFFFFFFFFU },
            ui::NewPageDraft { 1240.0f, 320.0f, 0xFFFFF7EDU },
        };
        const std::size_t pageCounts[] = { 1U, 10U, 100U, 1000U };
        std::size_t parityChecks = 0;
        std::size_t parityPages = 0;
        for (const std::size_t pageCount : pageCounts) {
            while (layoutController.DocumentRef().PageCount() < pageCount) {
                const std::size_t index = layoutController.DocumentRef().PageCount();
                const ui::NewPageDraft& draft = drafts[index % (sizeof(drafts) / sizeof(drafts[0]))];
                Check(layoutController.InsertPages(index, 1, draft) == index,
                    "page-layout probe: page inserted at the end");
            }
            // Insertion went through SessionChanged, so the cache must already
            // describe the new page count.
            Check(layoutController.DocumentRef().PageCount() == pageCount,
                "page-layout probe: document reached its page count");
            for (const float zoom : zooms) {
                layoutCanvas.SetZoom(zoom);
                std::string detail;
                const auto runCheck = [&](const char* what) {
                    if (CheckPageLayoutParity(layoutCanvas, layoutController.DocumentRef(), what, &detail)) {
                        ++parityChecks;
                        parityPages += pageCount;
                    } else {
                        Check(false, detail);
                    }
                };
                runCheck("page-layout parity at zoom");
                for (const QPointF& pan : pans) {
                    layoutCanvas.PanBy(pan);
                    runCheck("page-layout parity after fractional pan");
                }
            }
        }
        std::printf("PAGE-LAYOUT parityChecks=%zu pagesChecked=%zu builds=%llu work=%llu\n",
            parityChecks, parityPages,
            static_cast<unsigned long long>(layoutCanvas.PageLayoutBuildCount()),
            static_cast<unsigned long long>(layoutCanvas.PageLayoutWorkCount()));
        Check(parityChecks == (sizeof(zooms) / sizeof(zooms[0])) * (1U + (sizeof(pans) / sizeof(pans[0])))
                * (sizeof(pageCounts) / sizeof(pageCounts[0])),
            "page-layout parity ran for every zoom, pan and page count");
        // Repeated lookups and pans after a warm build reuse the cache.
        const std::uint64_t buildsAfterParity = layoutCanvas.PageLayoutBuildCount();
        for (std::size_t index = 0; index < 4U; ++index) {
            static_cast<void>(layoutCanvas.CalculatePageView(index * 97U % 1000U));
            static_cast<void>(layoutCanvas.HitTestPageView(QPointF(400.0, 300.0 + static_cast<qreal>(index))));
        }
        layoutCanvas.PanBy(QPointF(0.5, -0.5));
        static_cast<void>(layoutCanvas.CalculatePageView(0));
        Check(layoutCanvas.PageLayoutBuildCount() == buildsAfterParity,
            "warm page lookups and pans reuse the cached layout");

        // Hit testing must agree with the oracle's linear scan, including
        // points in page gaps and side margins.
        std::size_t hitProbes = 0;
        for (int y = -30; y < layoutCanvas.height() + 30; y += 37) {
            for (int x = -30; x < layoutCanvas.width() + 30; x += 53) {
                const QPointF point(x, y);
                std::optional<std::size_t> expected;
                const std::vector<ReferencePageView> views = ReferencePageViews(
                    layoutController.DocumentRef(), QRectF(layoutCanvas.rect()), layoutCanvas.Zoom(),
                    layoutCanvas.ViewportPanX(), layoutCanvas.ViewportPanY(), layoutCanvas.ZoomReferenceWidth());
                for (const ReferencePageView& view : views) {
                    if (view.valid && view.rect.contains(point)) {
                        expected = view.pageIndex;
                        break;
                    }
                }
                const std::optional<ui::CanvasPageView> actual = layoutCanvas.HitTestPageView(point);
                Check(actual.has_value() == expected.has_value(),
                    "page hit test presence matches the linear scan");
                if (actual.has_value() && expected.has_value()) {
                    Check(actual->pageIndex == *expected, "page hit test index matches the linear scan");
                }
                ++hitProbes;
            }
        }
        std::printf("PAGE-HIT probes=%zu\n", hitProbes);
        layoutCanvas.hide();
        QCoreApplication::processEvents();
    }

    // Per-event page-view work: a pointer hover with the Select tool probes the
    // PDF text on the page under the pointer (and, when something is selected,
    // the selected pages' handles).  After a warm layout the work must stay a
    // logarithmic handful at 10, 100 and 1000 pages, and no rebuild may happen.
    {
        std::uint64_t workPerEvent10 = 0;
        std::uint64_t workPerEvent1000 = 0;
        for (const std::size_t pageCount : { 10U, 100U, 1000U }) {
            cnote::AppManager counterManager;
            cnote::qt::QtDocumentController counterController(counterManager);
            counterController.NewBlankDocument();
            ui::CanvasWidget counterCanvas(counterController);
            counterCanvas.resize(940, 720);
            counterCanvas.SetTool(ui::Tool::Select);
            counterCanvas.setMouseTracking(true);
            counterCanvas.show();
            QObject::connect(&counterController, &cnote::qt::QtDocumentController::SessionChanged,
                &counterCanvas, [&counterCanvas]() { counterCanvas.NotifyDocumentChanged(); });
            ui::NewPageDraft draft {};
            while (counterController.DocumentRef().PageCount() < pageCount) {
                counterController.InsertPages(counterController.DocumentRef().PageCount(), 1, draft);
            }
            counterCanvas.SetZoom(1.0f);
            counterCanvas.CenterOnPage(0);
            QCoreApplication::processEvents();
            const QPointF probe = QRectF(counterCanvas.rect()).center();
            static_cast<void>(counterCanvas.HitTestPageView(probe));  // warm the layout

            const std::uint64_t buildsBefore = counterCanvas.PageLayoutBuildCount();
            const std::uint64_t workBefore = counterCanvas.PageLayoutWorkCount();
            constexpr int kMoves = 48;
            for (int move = 0; move < kMoves; ++move) {
                const QPointF at = probe + QPointF((move % 4) * 0.25, ((move / 4) % 4) * 0.25);
                SendMouse(counterCanvas, QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton);
            }
            const std::uint64_t builds = counterCanvas.PageLayoutBuildCount() - buildsBefore;
            const std::uint64_t work = counterCanvas.PageLayoutWorkCount() - workBefore;
            const double perEvent = static_cast<double>(work) / static_cast<double>(kMoves);
            std::printf("PAGE-EVENT pages=%zu moves=%d workPerEvent=%.2f builds=%llu\n",
                pageCount, kMoves, perEvent, static_cast<unsigned long long>(builds));
            Check(builds == 0U, "a pointer move does not rebuild the page layout");
            Check(perEvent < 16.0 * (std::log2(static_cast<double>(pageCount)) + 1.0),
                "pointer-event page-layout work is logarithmic in the page count");
            if (pageCount == 10U) {
                workPerEvent10 = work;
            } else if (pageCount == 1000U) {
                workPerEvent1000 = work;
            }

            // Before/after cost on the same fixture: the old implementation
            // (the oracle above) materialized every page view per lookup; the
            // new one derives one cached view.  A Select hover performs two of
            // those lookups (PageWithPdfTextAt and HitTestSelectionHandle).
            constexpr int kTimingIterations = 200;
            QElapsedTimer timer;
            double sink = 0.0;
            timer.start();
            for (int iteration = 0; iteration < kTimingIterations; ++iteration) {
                const std::vector<ReferencePageView> views = ReferencePageViews(
                    counterController.DocumentRef(), QRectF(counterCanvas.rect()), counterCanvas.Zoom(),
                    counterCanvas.ViewportPanX(), counterCanvas.ViewportPanY(),
                    counterCanvas.ZoomReferenceWidth());
                for (const ReferencePageView& view : views) {
                    sink += view.rect.top();
                }
            }
            const double oldBuildUs =
                static_cast<double>(timer.nsecsElapsed()) / 1000.0 / kTimingIterations;
            timer.start();
            for (int iteration = 0; iteration < kTimingIterations; ++iteration) {
                const ui::CanvasPageView view = counterCanvas.CalculatePageView(
                    static_cast<std::size_t>(iteration) % pageCount);
                sink += view.rect.top();
            }
            const double newLookupUs =
                static_cast<double>(timer.nsecsElapsed()) / 1000.0 / kTimingIterations;
            timer.start();
            for (int iteration = 0; iteration < kTimingIterations; ++iteration) {
                const QPointF at = probe + QPointF((iteration % 4) * 0.25, ((iteration / 4) % 4) * 0.25);
                SendMouse(counterCanvas, QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton);
            }
            const double newMoveUs =
                static_cast<double>(timer.nsecsElapsed()) / 1000.0 / kTimingIterations;
            std::printf("PAGE-COST pages=%zu oldBuildUs=%.3f oldHoverUs=%.3f "
                "newLookupUs=%.4f newHoverUs=%.3f (sink=%.1f)\n",
                pageCount, oldBuildUs, oldBuildUs * 2.0, newLookupUs, newMoveUs, sink);
            counterCanvas.hide();
            QCoreApplication::processEvents();
        }
        Check(workPerEvent10 > 0U, "a pointer move performs page-view work");
        Check(workPerEvent1000 < workPerEvent10 * 4U,
            "pointer-event page-view work does not scale with the page count");
    }

    // --- Selections that overhang their page --------------------------------
    //
    // An auto-height text box can extend below its page.  The selection chrome
    // and its handles must still paint and hit-test while the page itself is
    // scrolled off-screen: the overlay and handle probe must walk the selected
    // pages (and their cached bounds), not the pages in the viewport.
    {
        cnote::AppManager overhangManager;
        cnote::qt::QtDocumentController overhangController(overhangManager);
        overhangController.NewBlankDocument();
        ui::CanvasWidget overhangCanvas(overhangController);
        overhangCanvas.resize(940, 720);
        overhangCanvas.show();
        QObject::connect(&overhangController, &cnote::qt::QtDocumentController::SessionChanged,
            &overhangCanvas, [&overhangCanvas]() { overhangCanvas.NotifyDocumentChanged(); });
        QCoreApplication::processEvents();

        const cnote::Page& page = overhangController.DocumentRef().PageAt(0);
        const std::size_t textIndex = overhangController.AddTextObject(
            0, Vec2 { 80.0f, page.height - 60.0f }, 24.0f, 0.0f);
        const cnote::PageText* editing = overhangController.EditingTextObject();
        Check(editing != nullptr, "overhang probe: the text edit opened");
        if (editing != nullptr) {
            cnote::PageText text = *editing;
            text.content.clear();
            for (int line = 0; line < 12; ++line) {
                text.content += u"The quick brown fox jumps over the lazy dog\n";
            }
            overhangController.CommitTextEdit(text);
        }
        QCoreApplication::processEvents();
        const cnote::Document& overhangDocument = overhangController.DocumentRef();
        Check(overhangDocument.PageAt(0).texts.size() == 1U,
            "overhang probe: the auto-height text committed");
        ui::PageSelection selection;
        selection.texts.push_back(textIndex);
        overhangController.SelectObjects(0, selection);

        const cnote::PageText& committed = overhangDocument.PageAt(0).texts[textIndex];
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(committed, page.width);
        Check(bounds.bottom > page.height + 100.0f, "the text overhangs the page bottom");

        // Scroll page 1 fully above the viewport; only the overhang remains.
        const ui::CanvasPageView pageView = overhangCanvas.CalculatePageView(0);
        Check(pageView.valid, "overhang probe: page view is valid");
        overhangCanvas.PanBy(QPointF(0.0, -50.0 - pageView.rect.bottom()));
        QCoreApplication::processEvents();
        const ui::CanvasPageView scrolled = overhangCanvas.CalculatePageView(0);
        const double overhangBottom = scrolled.rect.top() + (static_cast<double>(bounds.bottom) * scrolled.scale);
        const double overhangTop = static_cast<double>(scrolled.rect.bottom());
        Check(scrolled.rect.bottom() < 0.0, "overhang probe: page 1 is off-screen above the viewport");
        Check(overhangBottom > 120.0, "overhang probe: the overhanging text is still on screen");

        // The frame paints inside the widget even though no page is visible.
        const QImage frameImage = overhangCanvas.grab().toImage();
        const double dpr = frameImage.devicePixelRatio();
        int selectionPixels = 0;
        const int scanBottom = std::min(frameImage.height(),
            static_cast<int>(std::floor(overhangBottom * dpr)) + 2);
        for (int y = 0; y < scanBottom; ++y) {
            for (int x = 0; x < frameImage.width(); ++x) {
                const QColor pixel = frameImage.pixelColor(x, y);
                if (std::abs(pixel.red() - 105) <= 45 && std::abs(pixel.green() - 101) <= 45
                    && std::abs(pixel.blue() - 219) <= 45) {
                    ++selectionPixels;
                }
            }
        }
        std::printf("OVERHANG pageBottom=%.1f textBottom=%.1f selectionPixels=%d\n",
            scrolled.rect.bottom(), overhangBottom, selectionPixels);
        Check(selectionPixels > 0, "the off-page selection frame paints while its page is off-screen");

        // The bottom-right handle is inside the overhang and must hit.
        const QPointF handlePoint(
            scrolled.rect.left() + (static_cast<qreal>(bounds.right) * scrolled.scale),
            scrolled.rect.top() + (static_cast<qreal>(bounds.bottom) * scrolled.scale));
        const std::optional<ui::TransformRequest> handle = overhangCanvas.HitTestSelectionHandle(handlePoint);
        Check(handle.has_value(), "the off-page selection handle is hit-testable");
        if (handle.has_value()) {
            Check(handle->pageIndex == 0U && handle->handle == ui::TransformHandle::BottomRight,
                "the overhang hit resolves the bottom-right handle on page 1");
        }

        overhangCanvas.hide();
        QCoreApplication::processEvents();
    }

    cnote::latex::Shutdown();
    return g_failures == 0 ? 0 : 1;
}
