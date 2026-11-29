// Canvas damage regression test (PERF-012).
//
// A local pen action must repaint only the pixels it changes: press (initial
// dot), each appended segment, a line/oval replacement of the preview, a
// stroke commit, and a cancel.  The test drives the real CanvasWidget +
// QtDocumentController offscreen and, for every action:
//   * records the union of the actual QPaintEvent::region() rectangles,
//   * asserts that union stays inside the stroke's own bounds (point bounds
//     grown by half the pen width and the smoothing lookahead margin),
//   * asserts every pixel that differs between the pre-action frame and a
//     full repaint afterwards lies inside that painted region.  A stale pixel
//     outside it would be exactly the ghost ink a too-narrow invalidation
//     leaves on screen.
// It also asserts a stroke commit emits no ViewportChanged (the commit
// changes page content, not the viewport).
//
// The last phase repeats the commit through the real QtMainWindow connection
// (SessionChanged -> CanvasWidget::NotifyDocumentChanged), then asserts that
// an undo damages only its page and an inserted page still repaints the whole
// canvas -- the document-change path must not put the full canvas back on
// every commit.  The suite runs at DPR 1.0 and 1.75 (QT_SCALE_FACTOR, like the
// canvas geometry test) because the dirty rect maps page units through the
// page view's scale.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <thread>
#include <vector>

#include <QApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QImage>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QRegion>
#include <QWidget>

#include "Document.h"
#include "TestScratch.h"
#include "qt/QtDocumentController.h"
#include "qt/QtMainWindow.h"
#include "settings/SettingsStoreQt.h"
#include "shell/AppManager.h"
#include "shell/CaptureDriver.h"
#include "ui/CanvasWidget.h"

namespace {

namespace ui = cnote::ui;
using cnote::Vec2;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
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

// Union of the actual paint regions queued since the last Reset.
class PaintRegionWatcher : public QObject {
public:
    QRegion region;
    int paints = 0;

    void Reset() {
        region = QRegion();
        paints = 0;
    }

    [[nodiscard]] qint64 Area() const {
        qint64 area = 0;
        for (const QRect& part : region) {
            area += static_cast<qint64>(part.width()) * static_cast<qint64>(part.height());
        }
        return area;
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Paint) {
            region = region.united(static_cast<QPaintEvent*>(event)->region());
            ++paints;
        }
        return QObject::eventFilter(watched, event);
    }
};

// The implementation's dirty-rect contract: point bounds grown by half the
// pen width and the smoothing lookahead margin, mapped through the page view.
constexpr float kDamageMargin = 12.0f;

QRect StrokeDirtyRect(const ui::CanvasPageView& view, const std::vector<Vec2>& points, float width,
    const QRect& widgetRect) {
    if (points.empty() || !view.valid) {
        return widgetRect;
    }
    float minX = points.front().x;
    float minY = points.front().y;
    float maxX = minX;
    float maxY = minY;
    for (const Vec2& point : points) {
        minX = std::min(minX, point.x);
        minY = std::min(minY, point.y);
        maxX = std::max(maxX, point.x);
        maxY = std::max(maxY, point.y);
    }
    const float margin = (width * 0.5f) + kDamageMargin;
    return QRectF(
        view.rect.left() + static_cast<qreal>((minX - margin) * view.scale),
        view.rect.top() + static_cast<qreal>((minY - margin) * view.scale),
        static_cast<qreal>(((maxX - minX) + (margin * 2.0f)) * view.scale),
        static_cast<qreal>(((maxY - minY) + (margin * 2.0f)) * view.scale))
        .toAlignedRect()
        .intersected(widgetRect);
}

QImage Grab(QWidget& widget) {
    return widget.grab().toImage();
}

// Every pixel of `after` that differs from `before` must lie inside the
// logical paint region; otherwise the incremental paint leaves stale pixels.
// Returns the number of differing pixels outside the region; `differing`
// receives the total number of changed pixels.
qint64 DifferencesOutside(const QImage& before, const QImage& after, const QRegion& painted,
    const QSize& logicalWidgetSize, qint64* differing) {
    *differing = 0;
    if (before.size() != after.size()) {
        return static_cast<qint64>(after.width()) * after.height();
    }
    const qreal dpr = after.devicePixelRatio() > 0.0 ? after.devicePixelRatio() : 1.0;
    // Only device pixels wholly inside the widget's logical rect belong to the
    // canvas paint.  At a fractional DPR the widget's last device row/column is
    // only partially covered: Qt composites that fragment from the window, not
    // from paintEvent (which clips to the logical rect), and the offscreen
    // backing store may leave a different fragment there between grabs.
    const int paintedWidth = std::min(after.width(),
        static_cast<int>(std::floor(static_cast<qreal>(logicalWidgetSize.width()) * dpr)));
    const int paintedHeight = std::min(after.height(),
        static_cast<int>(std::floor(static_cast<qreal>(logicalWidgetSize.height()) * dpr)));
    qint64 outside = 0;
    for (int y = 0; y < paintedHeight; ++y) {
        for (int x = 0; x < paintedWidth; ++x) {
            if (before.pixel(x, y) == after.pixel(x, y)) {
                continue;
            }
            ++*differing;
            const QPoint logical(
                static_cast<int>(std::floor((x + 0.5) / dpr)),
                static_cast<int>(std::floor((y + 0.5) / dpr)));
            if (!painted.contains(logical)) {
                ++outside;
            }
        }
    }
    return outside;
}

struct Record {
    const char* action;
    qint64 area;
    qint64 expectedArea;
    int paints;
    qint64 differing;
    qint64 outside;
};

void Report(const Record& record, const QWidget& widget, const ui::CanvasPageView& view) {
    std::printf(
        "DAMAGE %-10s area=%lld expected=%lld paints=%d widget=%lld page=%lld differing=%lld outside=%lld\n",
        record.action, static_cast<long long>(record.area),
        static_cast<long long>(record.expectedArea), record.paints,
        static_cast<long long>(widget.width()) * widget.height(),
        static_cast<long long>(view.rect.width()) * static_cast<long long>(view.rect.height()),
        static_cast<long long>(record.differing), static_cast<long long>(record.outside));
}

// One measured action: before frame, the event(s), then the actual paint
// region, the full repaint and the changed-pixel containment check.
Record Measure(QWidget& widget, PaintRegionWatcher& watcher, const char* action,
    const std::function<void()>& mutate, const std::function<QRect()>& expectedDirty,
    const ui::CanvasPageView& view) {
    const QImage before = Grab(widget);
    watcher.Reset();
    mutate();
    Pump(20);
    // Read the actual damage before the reference grab, whose own full repaint
    // would otherwise be counted as part of this action's region.
    const QRegion painted = watcher.region;
    const int paints = watcher.paints;
    const QImage after = Grab(widget);
    const QRect expected = expectedDirty();
    qint64 area = 0;
    for (const QRect& part : painted) {
        area += static_cast<qint64>(part.width()) * static_cast<qint64>(part.height());
    }
    Record record { action, area, static_cast<qint64>(expected.width()) * expected.height(),
        paints, 0, 0 };
    record.outside = DifferencesOutside(before, after, painted, widget.size(), &record.differing);
    std::printf("  view=(%.0f,%.0f %.0fx%.0f) scale=%.3f paintedRects=%d\n",
        view.rect.left(), view.rect.top(), view.rect.width(), view.rect.height(),
        static_cast<double>(view.scale), painted.rectCount());
    Report(record, widget, view);
    // The painted region is the stroke's own bounds, not the widget/page.
    Check(!painted.isEmpty(), std::string(action) + " paints (no pending damage was dropped)");
    Check(painted.subtracted(QRegion(expected)).isEmpty(),
        std::string(action) + " stays inside the stroke's dirty bounds");
    Check(record.outside == 0,
        std::string(action) + " left no changed pixel outside the actual paint region");
    return record;
}

std::vector<Vec2> PendingPoints(cnote::qt::QtDocumentController& controller) {
    if (const cnote::Stroke* pending = controller.PendingStroke(); pending != nullptr) {
        return pending->points;
    }
    return {};
}

float PendingWidth(cnote::qt::QtDocumentController& controller) {
    const cnote::Stroke* pending = controller.PendingStroke();
    return pending != nullptr ? pending->style.width : 3.0f;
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
        std::fprintf(stderr, "canvas damage: QApplication did not initialize within 30 s\n");
        std::fflush(stderr);
        std::_Exit(7);
    });
    watchdog.detach();

    QApplication app(argc, argv);
    appReady.store(true);

    // Scratch settings: the QtMainWindow phase below must never read or write
    // the user's real settings file.
    std::error_code fsError;
    const std::filesystem::path settingsDir = cnote::test::UniqueScratchPath("cnote-canvas-damage-settings");
    std::filesystem::remove_all(settingsDir, fsError);
    std::filesystem::create_directories(settingsDir, fsError);
    cnote::settings::SettingsStoreQt::OverrideSettingsPath(settingsDir / "settings.ini");

    cnote::AppManager manager;
    cnote::qt::QtDocumentController controller(manager);
    controller.NewBlankDocument();

    ui::CanvasWidget canvas(controller);
    canvas.resize(1200, 1000);
    canvas.SetTool(ui::Tool::Draw);
    canvas.show();
    QCoreApplication::processEvents();
    canvas.SetZoom(1.0f);
    canvas.CenterOnPage(0);
    Pump(200);
    canvas.repaint();
    QCoreApplication::processEvents();

    int viewportChanges = 0;
    QObject::connect(&canvas, &ui::CanvasWidget::ViewportChanged, &canvas,
        [&viewportChanges]() { ++viewportChanges; });

    const ui::CanvasPageView view = canvas.CalculatePageView(0);
    Check(view.valid, "page view is valid");
    const QRect widgetRect(canvas.rect());
    const QPointF center = view.rect.center();
    // A diagonal squiggle whose bounds stay well inside the page.
    const QPointF start = center + QPointF(-90.0, -70.0);
    const QPointF mid = center + QPointF(-10.0, 40.0);
    const QPointF end = center + QPointF(80.0, -20.0);

    PaintRegionWatcher watcher;
    canvas.installEventFilter(&watcher);

    // (1) Press, two appends and the commit.  Each action's actual paint
    // region must stay inside the whole pending/committed stroke's bounds.
    {
        Record press {};
        press = Measure(canvas, watcher, "press", [&]() {
            SendMouse(canvas, QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
        }, [&]() {
            return StrokeDirtyRect(view, PendingPoints(controller), PendingWidth(controller), widgetRect);
        }, view);
        Check(press.area < widgetRect.width() * 24,
            "the press repaints a dot-sized region, not the widget");
        Check(PendingPoints(controller).size() >= 1U, "the press begun a pending stroke");

        const std::vector<Vec2> firstPending = PendingPoints(controller);
        Measure(canvas, watcher, "append-1", [&]() {
            SendMouse(canvas, QEvent::MouseMove, mid, Qt::NoButton, Qt::LeftButton);
        }, [&]() {
            return StrokeDirtyRect(view, PendingPoints(controller), PendingWidth(controller), widgetRect);
        }, view);
        Check(PendingPoints(controller).size() > firstPending.size(), "the move appended a point");

        Measure(canvas, watcher, "append-2", [&]() {
            SendMouse(canvas, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
        }, [&]() {
            return StrokeDirtyRect(view, PendingPoints(controller), PendingWidth(controller), widgetRect);
        }, view);

        viewportChanges = 0;
        const std::vector<Vec2> committedPoints = PendingPoints(controller);
        const float committedWidth = PendingWidth(controller);
        Measure(canvas, watcher, "commit", [&]() {
            SendMouse(canvas, QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
        }, [&]() {
            return StrokeDirtyRect(view, committedPoints, committedWidth, widgetRect);
        }, view);
        Check(viewportChanges == 0, "a stroke commit emits no ViewportChanged");
        Check(controller.DocumentRef().PageAt(0).strokes.size() == 1U, "the stroke committed");
    }

    // (2) Straight-line and oval replacement: the new geometry replaces the
    // freehand preview, so the old and the new stroke both need damage.
    {
        ui::InteractionModifiers modifiers = canvas.Router().Modifiers();
        modifiers.straightLine = true;
        modifiers.oval = false;
        canvas.SetInteractionModifiers(modifiers);

        const QPointF lineStart = center + QPointF(-110.0, 70.0);
        const QPointF lineMid = center + QPointF(-40.0, -90.0);
        const QPointF lineEnd = center + QPointF(100.0, -70.0);
        SendMouse(canvas, QEvent::MouseButtonPress, lineStart, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, lineMid, Qt::NoButton, Qt::LeftButton);
        Pump(20);

        const std::vector<Vec2> oldLine = PendingPoints(controller);
        const float width = PendingWidth(controller);
        const QRect oldLineRect = StrokeDirtyRect(view, oldLine, width, widgetRect);
        Measure(canvas, watcher, "line", [&]() {
            SendMouse(canvas, QEvent::MouseMove, lineEnd, Qt::NoButton, Qt::LeftButton);
        }, [&]() {
            return oldLineRect.united(StrokeDirtyRect(view, PendingPoints(controller), width, widgetRect));
        }, view);
        Check(PendingPoints(controller).size() == 2U, "straight-line mode replaced the preview with a line");

        const std::vector<Vec2> oldLine2 = PendingPoints(controller);
        modifiers.oval = true;
        canvas.SetInteractionModifiers(modifiers);
        const QPointF ovalEnd = center + QPointF(120.0, 40.0);
        Measure(canvas, watcher, "oval", [&]() {
            SendMouse(canvas, QEvent::MouseMove, ovalEnd, Qt::NoButton, Qt::LeftButton);
        }, [&]() {
            return StrokeDirtyRect(view, oldLine2, width, widgetRect)
                .united(StrokeDirtyRect(view, PendingPoints(controller), width, widgetRect));
        }, view);
        Check(PendingPoints(controller).size() > 2U, "oval mode replaced the preview with an oval");

        viewportChanges = 0;
        const std::vector<Vec2> committedPoints = PendingPoints(controller);
        Measure(canvas, watcher, "shape-commit", [&]() {
            SendMouse(canvas, QEvent::MouseButtonRelease, ovalEnd, Qt::LeftButton, Qt::NoButton);
        }, [&]() {
            return StrokeDirtyRect(view, committedPoints, width, widgetRect);
        }, view);
        Check(viewportChanges == 0, "a shape commit emits no ViewportChanged");
        Check(controller.DocumentRef().PageAt(0).strokes.size() == 2U, "the shape committed");

        modifiers.oval = false;
        modifiers.straightLine = false;
        canvas.SetInteractionModifiers(modifiers);
    }

    // (3) Cancel discards the preview without committing: the dirty region is
    // the cancelled stroke, and no ViewportChanged is emitted.
    {
        const QPointF cancelStart = center + QPointF(60.0, 90.0);
        SendMouse(canvas, QEvent::MouseButtonPress, cancelStart, Qt::LeftButton, Qt::LeftButton);
        SendMouse(canvas, QEvent::MouseMove, cancelStart + QPointF(40.0, -30.0), Qt::NoButton, Qt::LeftButton);
        Pump(20);
        const std::vector<Vec2> pending = PendingPoints(controller);
        const float width = PendingWidth(controller);
        viewportChanges = 0;
        Measure(canvas, watcher, "cancel", [&]() {
            canvas.CancelStroke();
        }, [&]() {
            return StrokeDirtyRect(view, pending, width, widgetRect);
        }, view);
        Check(viewportChanges == 0, "a cancel emits no ViewportChanged");
        Check(controller.DocumentRef().PageAt(0).strokes.size() == 2U, "the cancelled stroke was not committed");
        Check(controller.PendingStroke() == nullptr, "the cancelled stroke left no pending preview");
    }

    canvas.removeEventFilter(&watcher);
    canvas.hide();
    QCoreApplication::processEvents();

    // (4) The real app path.  QtMainWindow connects SessionChanged to
    // canvas_->NotifyDocumentChanged(), so a commit must stay inside the
    // stroke there too; undo (a page-content change this view did not
    // composite) damages only its page; a page insert moves the layout and
    // still repaints the whole canvas.
    {
        cnote::qt::QtMainWindow::SetHeadlessModals(true);
        cnote::shell::OffscreenWindows offscreen;
        app.installEventFilter(&offscreen);
        cnote::AppManager windowManager;
        cnote::qt::QtMainWindow window(windowManager);
        window.resize(1200, 1000);
        offscreen.SetPrimaryWindow(&window);
        window.show();
        QCoreApplication::processEvents();

        ui::CanvasWidget* appCanvas = window.Canvas();
        Check(appCanvas != nullptr, "the window owns a canvas");
        if (appCanvas != nullptr) {
            appCanvas->SetTool(ui::Tool::Draw);
            appCanvas->SetZoom(1.0f);
            appCanvas->CenterOnPage(0);
            Pump(250);
            appCanvas->repaint();
            QCoreApplication::processEvents();

            PaintRegionWatcher appWatcher;
            appCanvas->installEventFilter(&appWatcher);
            int appViewportChanges = 0;
            QObject::connect(appCanvas, &ui::CanvasWidget::ViewportChanged, appCanvas,
                [&appViewportChanges]() { ++appViewportChanges; });

            const ui::CanvasPageView appView = appCanvas->CalculatePageView(0);
            Check(appView.valid, "the window's page view is valid");
            const QRect appWidgetRect(appCanvas->rect());
            const QPointF appCenter = appView.rect.center();
            const QPointF appStart = appCenter + QPointF(-70.0, -50.0);
            const QPointF appEnd = appCenter + QPointF(60.0, 40.0);

            SendMouse(*appCanvas, QEvent::MouseButtonPress, appStart, Qt::LeftButton, Qt::LeftButton);
            SendMouse(*appCanvas, QEvent::MouseMove, appCenter, Qt::NoButton, Qt::LeftButton);
            SendMouse(*appCanvas, QEvent::MouseMove, appEnd, Qt::NoButton, Qt::LeftButton);
            Pump(20);
            const std::vector<Vec2> appCommitted = PendingPoints(window.Controller());
            const float appWidth = PendingWidth(window.Controller());
            appViewportChanges = 0;
            const Record inAppCommit = Measure(*appCanvas, appWatcher, "app-commit", [&]() {
                SendMouse(*appCanvas, QEvent::MouseButtonRelease, appEnd, Qt::LeftButton, Qt::NoButton);
            }, [&]() {
                return StrokeDirtyRect(appView, appCommitted, appWidth, appWidgetRect);
            }, appView);
            Check(appViewportChanges == 0, "the app-level stroke commit emits no ViewportChanged");
            Check(inAppCommit.area < static_cast<qint64>(appWidgetRect.width()) * appWidgetRect.height() / 4,
                "the app-level commit does not repaint the whole canvas");
            Check(window.Controller().DocumentRef().PageAt(0).strokes.size() == 1U,
                "the app-level stroke committed");

            // Undo arrives through the same SessionChanged handler but this
            // view did not composite the change: the page's cached surface is
            // stale, so that page's rect (not the widget) is damaged.
            const QRect pageRect = appView.rect.toAlignedRect().intersected(appWidgetRect);
            const QRegion pageRegion(pageRect);
            const QImage beforeUndo = Grab(*appCanvas);
            appWatcher.Reset();
            window.Undo();
            Check(window.Controller().DocumentRef().PageAt(0).strokes.empty(), "the app-level stroke undoes");
            Pump(20);
            const QRegion undoRegion = appWatcher.region;
            qint64 undoArea = 0;
            for (const QRect& part : undoRegion) {
                undoArea += static_cast<qint64>(part.width()) * static_cast<qint64>(part.height());
            }
            const QImage afterUndo = Grab(*appCanvas);
            qint64 undoDiffering = 0;
            const qint64 undoOutside = DifferencesOutside(beforeUndo, afterUndo, undoRegion, appWidgetRect.size(), &undoDiffering);
            std::printf("DAMAGE %-10s area=%lld expected=%lld paints=%d widget=%lld page=%lld differing=%lld outside=%lld\n",
                "app-undo", static_cast<long long>(undoArea),
                static_cast<long long>(pageRect.width()) * pageRect.height(),
                appWatcher.paints, static_cast<long long>(appWidgetRect.width()) * appWidgetRect.height(),
                static_cast<long long>(pageRect.width()) * pageRect.height(),
                static_cast<long long>(undoDiffering), static_cast<long long>(undoOutside));
            Check(!undoRegion.isEmpty(), "the undo paints");
            Check(undoRegion.subtracted(pageRegion).isEmpty(), "the undo damages only its page's rect");
            Check(undoOutside == 0, "the undo left no changed pixel outside its paint region");
            Check(undoArea < static_cast<qint64>(appWidgetRect.width()) * appWidgetRect.height(),
                "the undo does not repaint the whole canvas");

            // An inserted page moves the layout: the whole canvas repaints.
            const QImage beforeInsert = Grab(*appCanvas);
            appWatcher.Reset();
            window.AddPage();
            Pump(250);
            const QRegion insertRegion = appWatcher.region;
            const QImage afterInsert = Grab(*appCanvas);
            qint64 insertDiffering = 0;
            const qint64 insertOutside = DifferencesOutside(
                beforeInsert, afterInsert, insertRegion, appWidgetRect.size(), &insertDiffering);
            qint64 insertArea = 0;
            for (const QRect& part : insertRegion) {
                insertArea += static_cast<qint64>(part.width()) * static_cast<qint64>(part.height());
            }
            std::printf("DAMAGE %-10s area=%lld expected=%lld paints=%d widget=%lld page=%lld differing=%lld outside=%lld\n",
                "app-insert", static_cast<long long>(insertArea),
                static_cast<long long>(appWidgetRect.width()) * appWidgetRect.height(),
                appWatcher.paints, static_cast<long long>(appWidgetRect.width()) * appWidgetRect.height(),
                static_cast<long long>(pageRect.width()) * pageRect.height(),
                static_cast<long long>(insertDiffering), static_cast<long long>(insertOutside));
            Check(window.Controller().DocumentRef().PageCount() == 2U, "the window appended a page");
            Check(QRegion(appWidgetRect).subtracted(insertRegion).isEmpty(),
                "a page insert repaints the whole canvas");
            Check(insertOutside == 0, "the page insert left no changed pixel outside its paint region");

            appCanvas->removeEventFilter(&appWatcher);
        }
        window.hide();
        QCoreApplication::processEvents();
    }

    if (g_failures == 0) {
        std::printf("PASS: canvas damage dpr=%.2f\n", canvas.devicePixelRatioF());
        return 0;
    }
    std::printf("FAILED: %d checks\n", g_failures);
    return 1;
}
