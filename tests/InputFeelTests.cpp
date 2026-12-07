// Deterministic offscreen input-feel regression test.  Two user-reported defects
// on a precision-touchpad laptop:
//
//   1. "the laptop touchpad gestures feel laggy/slow and backwards for left/right
//      scrolling".  Contract (migration plan 5.3 and the reference front end):
//      ordinary wheel notches (QWheelEvent::angleDelta) keep the reference
//      WheelScrollPixels conversion - three scroll lines of 18 logical pixels
//      (54 px) per 120-unit notch - and animate through an accumulating
//      exponential chase (CanvasWidget::StartSmoothScroll): every notch adds
//      its full distance to the running target, so rapid notches sum instead
//      of capping at one notch per animation restart, while precision
//      scrolling (QWheelEvent::pixelDelta) is applied 1:1 inside its
//      own event, with no animation and no second smoothing, because the OS
//      already delivers smooth, momentum-carrying deltas.  Horizontal motion
//      keeps the native direction: the reference panned with the raw
//      WM_MOUSEHWHEEL delta -SmoothPanBy(+...) (MessageLoop.cpp:539) and Qt
//      negates that delta (Qt 6.11 qwindowspointerhandler.cpp:748-752), so Qt's
//      positive angleDelta().x() must pan +54 px, not -54.  A single physical
//      gesture must never be applied twice (native adapter pan + the wheel or
//      native gesture Qt synthesises on top of it).
//
//   2. "the custom cursors dont display at all, it always uses the default mouse
//      cursor".  Contract: the configured draw cursor (settings
//      draw_cursor_kind / draw_cursor_size, reference
//      App::DrawCursorForCurrentSize App.cpp:7465-7485) is shown on the canvas
//      while the drawing tool is active, as a device-pixel-ratio-correct pixmap
//      of the configured logical diameter; the precision crosshair stays the
//      system crosshair; every other tool and the default selection keep the
//      plain system arrow; the cursor is rebuilt when the setting changes and
//      re-applied when the pointer enters or leaves the canvas.
//
// Injecting real QWheelEvents/mouse events into the real CanvasWidget pins the
// behaviour above; touchpad FEEL on real hardware cannot be automated here (no
// touchpad in CI, and the offscreen platform has no cursor surface - a widget
// grab cannot capture the painted cursor), so the desktop checks are listed in
// the run's output and must be confirmed by hand.
//
// The same binary runs at QT_SCALE_FACTOR 1.0 and 1.75 (registered twice in
// CTest) so the cursor pixmap's device pixel ratio and the 1:1 pixelDelta pan
// are checked at a non-1 DPR as well.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include <QApplication>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QEvent>
#include <QEventLoop>
#include <QImage>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QPaintEvent>
#include <QPixmap>
#include <QPointingDevice>
#include <QTextEdit>
#include <QScreen>
#include <QWheelEvent>
#include <QWidget>

#include "qt/QtDocumentController.h"
#include "shell/AppManager.h"
#include "settings/SettingsStoreQt.h"
#include "ui/CanvasWidget.h"
#include "ui/InteractionRouter.h"
#include "ui/PrecisionInputFilterQt.h"
#include "ui/SelectionMath.h"

#if defined(Q_OS_WIN)
#include <windows.h>

#include "platform/windows/PrecisionTouchpadQt.h"
#endif

namespace {

namespace ui = cnote::ui;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

void CheckNear(double actual, double expected, double tolerance, const std::string& what) {
    if (std::abs(actual - expected) > tolerance) {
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

std::string FormatPoint(const QPointF& point) {
    char buffer[80] = {};
    std::snprintf(buffer, sizeof(buffer), "(%.2f,%.2f)", point.x(), point.y());
    return buffer;
}

QPointF ViewportPan(const ui::CanvasWidget& canvas) {
    return QPointF(canvas.ViewportPanX(), canvas.ViewportPanY());
}

// One injected wheel event and what it did to the viewport: the delta visible
// the instant the event returned (a direct application is already complete; an
// animated one has not moved yet) and the delta after the event loop settles.
struct WheelOutcome {
    QPointF immediate {};
    QPointF settled {};
    qreal zoomBefore = 1.0;
    qreal zoomAfter = 1.0;
    bool animated = false;
    bool dropped = false;

    [[nodiscard]] bool isNull() const {
        return immediate.isNull() && settled.isNull();
    }
};

WheelOutcome InjectWheel(
    ui::CanvasWidget& canvas,
    const QPoint& pixelDelta,
    const QPoint& angleDelta,
    Qt::KeyboardModifiers modifiers = Qt::NoModifier,
    int settleMs = 200) {
    const QPointF before = ViewportPan(canvas);
    WheelOutcome outcome;
    outcome.zoomBefore = canvas.Zoom();
    const QPointF position(canvas.width() / 2.0, canvas.height() / 2.0);
    QWheelEvent event(
        position,
        canvas.mapToGlobal(position.toPoint()),
        pixelDelta,
        angleDelta,
        Qt::NoButton,
        modifiers,
        Qt::NoScrollPhase,
        false);
    QApplication::sendEvent(&canvas, &event);

    outcome.immediate = ViewportPan(canvas) - before;
    if (angleDelta == QPoint() && pixelDelta == QPoint()) {
        outcome.dropped = true;
    }
    Pump(settleMs);
    outcome.settled = ViewportPan(canvas) - before;
    outcome.zoomAfter = canvas.Zoom();
    outcome.animated = !outcome.dropped && outcome.immediate.isNull() && !outcome.settled.isNull();
    std::printf(
        "WHEEL pixel=(%d,%d) angle=(%d,%d) immediate=%s settled=%s zoom=%.4f mode=%s\n",
        pixelDelta.x(),
        pixelDelta.y(),
        angleDelta.x(),
        angleDelta.y(),
        FormatPoint(outcome.immediate).c_str(),
        FormatPoint(outcome.settled).c_str(),
        outcome.zoomAfter,
        outcome.animated ? "animated" : "direct");
    return outcome;
}

void SendMouse(
    QWidget& widget,
    QEvent::Type type,
    const QPointF& logical,
    Qt::MouseButton button,
    Qt::MouseButtons buttons) {
    QMouseEvent event(type, logical, widget.mapToGlobal(logical.toPoint()), button, buttons, Qt::NoModifier);
    QApplication::sendEvent(&widget, &event);
}

void SendEnter(QWidget& widget) {
    const QPointF position(widget.width() / 2.0, widget.height() / 2.0);
    QEnterEvent event(position, position, widget.mapToGlobal(position.toPoint()));
    QApplication::sendEvent(&widget, &event);
}

// Device-pixel bounding box of the cursor pixmap's opaque pixels, and whether
// the four corners stay transparent (i.e. the shape is a disc, not a square).
struct CursorShape {
    int width = 0;
    int height = 0;
    int opaqueLeft = 0;
    int opaqueTop = 0;
    int opaqueRight = -1;
    int opaqueBottom = -1;
    bool cornersTransparent = false;
};

CursorShape MeasureCursorShape(const QCursor& cursor) {
    CursorShape shape;
    const QImage image = cursor.pixmap().toImage();
    if (image.isNull()) {
        return shape;
    }
    shape.width = image.width();
    shape.height = image.height();
    shape.opaqueLeft = image.width();
    shape.opaqueTop = image.height();
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            if (qAlpha(image.pixel(x, y)) < 32) {
                continue;
            }
            shape.opaqueLeft = std::min(shape.opaqueLeft, x);
            shape.opaqueTop = std::min(shape.opaqueTop, y);
            shape.opaqueRight = std::max(shape.opaqueRight, x);
            shape.opaqueBottom = std::max(shape.opaqueBottom, y);
        }
    }
    shape.cornersTransparent = qAlpha(image.pixel(0, 0)) < 32
        && qAlpha(image.pixel(image.width() - 1, 0)) < 32
        && qAlpha(image.pixel(0, image.height() - 1)) < 32
        && qAlpha(image.pixel(image.width() - 1, image.height() - 1)) < 32;
    return shape;
}

// --- defect 1: wheel/precision scrolling ------------------------------------

void PrecisionScrollIsDirectAndOneToOne(ui::CanvasWidget& canvas) {
    std::printf("-- precision pixelDelta is applied 1:1 inside its own event\n");
    canvas.ResetView();
    Pump(60);

    // A single small touchpad-like frame: the whole delta must be in the
    // viewport before the event loop runs again, and nothing may follow it.
    const WheelOutcome single = InjectWheel(canvas, QPoint(3, 4), QPoint());
    CheckNear(single.immediate.x(), 3.0, 0.01, "one pixelDelta event pans x by its whole delta immediately");
    CheckNear(single.immediate.y(), 4.0, 0.01, "one pixelDelta event pans y by its whole delta immediately");
    Check(!single.animated, "a pixelDelta event is not animated");
    CheckNear(single.settled.y(), single.immediate.y(), 0.01, "a pixelDelta pan keeps its delta after the settle window");

    // ~100 Hz stream of small frames (what a precision touchpad delivers): every
    // frame lands in the viewport as it arrives, so the accumulated distance is
    // exactly the sum of the frames - no animation tail eats it.
    canvas.ResetView();
    Pump(60);
    QPointF accumulated;
    for (int frame = 0; frame < 10; ++frame) {
        const WheelOutcome frameOutcome = InjectWheel(canvas, QPoint(2, -3), QPoint(), Qt::NoModifier, 0);
        accumulated += frameOutcome.immediate;
        CheckNear(frameOutcome.immediate.x(), 2.0, 0.01, "stream frame pans x by 2 px in its own event");
        CheckNear(frameOutcome.immediate.y(), -3.0, 0.01, "stream frame pans y by -3 px in its own event");
        QElapsedTimer gap;
        gap.start();
        while (gap.elapsed() < 10) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    CheckNear(accumulated.x(), 20.0, 0.01, "ten 2-px frames accumulate exactly 20 px of horizontal pan");
    CheckNear(accumulated.y(), -30.0, 0.01, "ten -3-px frames accumulate exactly -30 px of vertical pan");

    // Horizontal pixel deltas keep Qt's own sign in both directions.
    canvas.ResetView();
    Pump(60);
    const WheelOutcome right = InjectWheel(canvas, QPoint(7, 0), QPoint());
    CheckNear(right.immediate.x(), 7.0, 0.01, "positive horizontal pixelDelta pans the content right");
    const WheelOutcome left = InjectWheel(canvas, QPoint(-7, 0), QPoint());
    CheckNear(left.immediate.x(), -7.0, 0.01, "negative horizontal pixelDelta pans the content left");

    // Direct panning must cancel a notch animation in flight instead of letting
    // the chase overwrite it on its next tick (reference App::PanBy).
    canvas.ResetView();
    Pump(60);
    const QPointF notchBefore = ViewportPan(canvas);
    static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
    QPointF midAnimation;
    QElapsedTimer inFlight;
    inFlight.start();
    while (inFlight.elapsed() < 40 && midAnimation.isNull()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        midAnimation = ViewportPan(canvas) - notchBefore;
    }
    std::printf("NOTCH in-flight offset after %lld ms: %s\n",
        static_cast<long long>(inFlight.elapsed()), FormatPoint(midAnimation).c_str());
    Check(!midAnimation.isNull() && midAnimation.y() > 0.0 && midAnimation.y() < 54.0,
        "the notch animation is still in flight when the precision frame arrives");
    const QPointF preciseBefore = ViewportPan(canvas);
    static_cast<void>(InjectWheel(canvas, QPoint(5, 0), QPoint(), Qt::NoModifier, 0));
    const QPointF afterPrecise = ViewportPan(canvas) - preciseBefore;
    CheckNear(afterPrecise.x(), 5.0, 0.01, "a pixelDelta pan during a notch animation lands 1:1");
    Pump(200);
    CheckNear((ViewportPan(canvas) - preciseBefore).x(), 5.0, 0.01, "the cancelled notch animation does not move the viewport again");
    CheckNear((ViewportPan(canvas) - preciseBefore).y(), 0.0, 0.01, "no animation tail is left behind");
}

void WheelNotchesAccumulateAndAnimate(ui::CanvasWidget& canvas) {
    std::printf("-- ordinary notches animate 54 px each and rapid notches accumulate\n");
    canvas.ResetView();
    Pump(60);

    const WheelOutcome notch = InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 200);
    CheckNear(notch.immediate.y(), 0.0, 0.01, "a notch is not applied within its own event (it animates)");
    Check(notch.animated, "a single notch uses the smooth-scroll animation");
    CheckNear(notch.settled.y(), 54.0, 0.5, "one notch scrolls three 18-px lines (54 logical px)");

    const WheelOutcome twoBack = InjectWheel(canvas, QPoint(), QPoint(0, -240), Qt::NoModifier, 200);
    CheckNear(twoBack.settled.y(), -108.0, 0.5, "two backward notches scroll 108 px the other way");
    Check(twoBack.animated, "backward notches animate too");

    // Regression: notches arriving while an animation is still in flight must
    // add their full distance to the running target.  The old restart-per-notch
    // cubic re-anchored on the current pan and discarded the unfinished tail,
    // so a fast flick travelled less than its notches.
    canvas.ResetView();
    Pump(60);
    const QPointF flickBefore = ViewportPan(canvas);
    for (int notchIndex = 0; notchIndex < 5; ++notchIndex) {
        static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
        QElapsedTimer gap;
        gap.start();
        while (gap.elapsed() < 20) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
    }
    Pump(400);
    CheckNear((ViewportPan(canvas) - flickBefore).y(), 270.0, 1.0,
        "five notches 20 ms apart accumulate the full 270 px (no tail discarded)");

    // Qt negates WM_MOUSEHWHEEL's delta; the reference panned with the raw Win32
    // delta, so the Qt-convention equivalent keeps the native direction.
    const WheelOutcome right = InjectWheel(canvas, QPoint(), QPoint(-120, 0), Qt::NoModifier, 200);
    CheckNear(right.settled.x(), -54.0, 0.5, "a rightward horizontal notch (Qt -120) pans the content left");
    const WheelOutcome left = InjectWheel(canvas, QPoint(), QPoint(120, 0), Qt::NoModifier, 200);
    CheckNear(left.settled.x(), 54.0, 0.5, "a leftward horizontal notch (Qt +120) pans the content right");
    Check(right.settled.x() < 0.0 && left.settled.x() > 0.0,
        "the two horizontal notch directions have opposite signs");

    // Ctrl+wheel still zooms (and re-anchors the pan at the cursor, which is the
    // reference zoom behaviour) instead of scrolling.
    const float zoomBefore = canvas.Zoom();
    const WheelOutcome zoom = InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::ControlModifier, 0);
    CheckNear(zoom.zoomAfter, static_cast<double>(zoomBefore) * 1.1, 0.001, "ctrl+wheel zooms by the reference 1.1 factor");
    canvas.ResetView();
    Pump(60);
}

// --- presentation cadence ---------------------------------------------------

// Counts the canvas paints a scroll produces.
struct PaintProbe final : QObject {
    int paints = 0;
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Paint) {
            ++paints;
        }
        return false;
    }
};

// Sleeps without running the event loop, so a cadence check presents exactly
// the frames it counts.
void WaitWithoutEvents(qint64 milliseconds) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < milliseconds) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// A 500 ms scroll presented at a display cadence must do at most one paint and
// one viewport/chrome refresh per presented frame.  The frame rate the desktop
// runs at is simulated by presenting frames at the target period and counting
// everything the canvas does between presentations; the old 8 ms chase timer
// produced two to three times this work on a 60 Hz display.  QtMainWindow
// connects ViewportChanged straight to UpdateViewportChrome, so the viewport
// notification count is the chrome refresh count.
void SmoothScrollPresentsOneFrameOfWork(ui::CanvasWidget& canvas) {
    std::printf("-- a notch chase paints and refreshes chrome once per presented frame\n");
    canvas.ResetView();
    Pump(60);
    PaintProbe probe;
    canvas.installEventFilter(&probe);
    int viewportChanges = 0;
    const QMetaObject::Connection connection = QObject::connect(
        &canvas, &ui::CanvasWidget::ViewportChanged, &canvas, [&viewportChanges]() { ++viewportChanges; });

    for (const int hz : {60, 144}) {
        canvas.ResetView();
        Pump(60);
        probe.paints = 0;
        viewportChanges = 0;
        const double frameMs = 1000.0 / static_cast<double>(hz);
        QElapsedTimer wall;
        wall.start();
        int frames = 0;
        int notches = 0;
        // Five notches 100 ms apart keep the chase in flight for the whole
        // window; their 270 px target is where the scroll must settle.
        constexpr int kNotches = 5;
        InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0);
        ++notches;
        while (wall.elapsed() < 500) {
            const qint64 now = wall.elapsed();
            if (notches < kNotches && now >= notches * 100) {
                InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0);
                ++notches;
            }
            const qint64 due = static_cast<qint64>(std::llround(frames * frameMs));
            if (now < due) {
                WaitWithoutEvents(due - now);
                continue;
            }
            const int paintsBefore = probe.paints;
            const int notificationsBefore = viewportChanges;
            // Present one frame the way the timer does: run the production
            // frame step, then paint the full canvas the step queued.
            Check(QMetaObject::invokeMethod(&canvas, "UpdateSmoothScrollFrame", Qt::DirectConnection),
                "the frame step is invokable for cadence checks");
            canvas.repaint();
            ++frames;
            Check(probe.paints == paintsBefore + 1, "one canvas paint per presented frame");
            Check(viewportChanges == notificationsBefore + 1, "one viewport/chrome refresh per presented frame");
        }
        const int windowNotifications = viewportChanges;
        const int windowPaints = probe.paints;
        Check(windowNotifications == frames, "the timed window does no extra viewport/chrome refresh");
        Check(windowPaints == frames, "the timed window does no extra paint");
        // Let the queued display frames settle the chase and check the exact
        // landing distance (the same 54 px per notch as before).
        Pump(400);
        CheckNear(ViewportPan(canvas).y(), static_cast<double>(kNotches) * 54.0, 0.001,
            "the chase settles on the exact accumulated notch distance");
        Check(viewportChanges == probe.paints,
            "every viewport/chrome refresh came from one presented paint");
        std::printf(
            "CADENCE %d Hz: 500 ms window presentedFrames=%d viewportNotifications=%d chromeUpdates=%d paints=%d; "
            "settleFrames=%d totalNotifications=%d totalPaints=%d settleY=%.3f\n",
            hz, frames, windowNotifications, windowNotifications, windowPaints,
            viewportChanges - windowNotifications, viewportChanges, probe.paints, ViewportPan(canvas).y());
    }

    QObject::disconnect(connection);
    canvas.removeEventFilter(&probe);
    canvas.ResetView();
    Pump(60);
}

// The production cadence path: run the real event loop while five notches
// keep the chase in flight for 500 ms.  The clock reports the compositor's
// period on Windows and the screen's refresh interval elsewhere, so the
// expectations follow the reported period; the old fixed 8 ms timer ignored
// the display entirely.
void SmoothScrollUsesDisplayCadence(ui::CanvasWidget& canvas) {
    std::printf("-- the chase runs at display cadence, one paint and chrome refresh per frame\n");
    canvas.ResetView();
    Pump(60);
    PaintProbe probe;
    canvas.installEventFilter(&probe);
    int viewportChanges = 0;
    const QMetaObject::Connection connection = QObject::connect(
        &canvas, &ui::CanvasWidget::ViewportChanged, &canvas, [&viewportChanges]() { ++viewportChanges; });

    const int period = canvas.SmoothScrollDisplayPeriodMs();
    const int expectedFrames = std::max(1, 500 / std::max(1, period));
    const std::uint64_t framesBefore = canvas.SmoothScrollFrameCount();
    InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0);
    int notches = 1;
    QElapsedTimer wall;
    wall.start();
    while (wall.elapsed() < 500) {
        if (notches < 5 && wall.elapsed() >= notches * 100) {
            InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0);
            ++notches;
        }
        Pump(1);
    }
    const int windowPaints = probe.paints;
    const int windowNotifications = viewportChanges;
    const std::uint64_t windowFrames = canvas.SmoothScrollFrameCount() - framesBefore;
    // A frame delivered just before the window boundary may paint just after
    // it, so the two counters may straddle the window by one.
    Check(std::abs(windowNotifications - windowPaints) <= 1,
        "each chrome refresh comes from one presented paint");
    Check(std::abs(static_cast<long long>(windowFrames) - static_cast<long long>(windowPaints)) <= 1,
        "each presented display frame paints the canvas exactly once");
    Check(windowPaints <= expectedFrames + 3, "500 ms of scroll paints at most one frame per display period");
    Check(windowPaints >= std::max(8, expectedFrames / 4),
        "the display clock keeps presenting frames while the chase is active");
    Pump(400);
    CheckNear(ViewportPan(canvas).y(), 270.0, 0.001, "the display-cadence chase lands on the exact notch distance");
    Check(viewportChanges == probe.paints, "the settle frames add no chrome refresh without a paint");
    std::printf(
        "EVENT LOOP: displayPeriod=%d ms; 500 ms window frames=%llu paints=%d viewportNotifications=%d "
        "chromeUpdates=%d; totalPaints=%d totalNotifications=%d settleY=%.3f\n",
        period, static_cast<unsigned long long>(windowFrames), windowPaints, windowNotifications,
        windowNotifications, probe.paints, viewportChanges, ViewportPan(canvas).y());

    QObject::disconnect(connection);
    canvas.removeEventFilter(&probe);
    canvas.ResetView();
    Pump(60);
}

// A notch whose accumulated target is past the document edge must stop the
// chase at the clamp instead of notifying and painting forever.
void SmoothScrollStopsWhenPinned(ui::CanvasWidget& canvas) {
    std::printf("-- a chase past the document edge stops at the clamp\n");
    canvas.ResetView();
    Pump(60);
    canvas.PanBy(QPointF(0.0, 100000.0));
    Pump(100);
    const QPointF pinned = ViewportPan(canvas);

    PaintProbe probe;
    canvas.installEventFilter(&probe);
    int viewportChanges = 0;
    const QMetaObject::Connection connection = QObject::connect(
        &canvas, &ui::CanvasWidget::ViewportChanged, &canvas, [&viewportChanges]() { ++viewportChanges; });

    static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
    Pump(300);
    const int notificationsAfterSettle = viewportChanges;
    const int paintsAfterSettle = probe.paints;
    Check(ViewportPan(canvas) == pinned, "a notch past the edge stays on the pinned pan");
    Check(notificationsAfterSettle <= 1, "the pinned chase notifies at most once before stopping");
    Pump(200);
    Check(viewportChanges == notificationsAfterSettle, "the pinned chase stops notifying");
    Check(probe.paints == paintsAfterSettle, "the pinned chase stops painting");
    std::printf("PINNED CHASE: notifications=%d paints=%d pan=(%.2f,%.2f)\n",
        viewportChanges, probe.paints, ViewportPan(canvas).x(), ViewportPan(canvas).y());

    QObject::disconnect(connection);
    canvas.removeEventFilter(&probe);
    canvas.ResetView();
    Pump(60);
}

// A canvas that records whether an overlay geometry change happens while its
// own paintEvent runs.  Qt must not move or resize child widgets from a paint.
struct PaintTrackingCanvas final : ui::CanvasWidget {
    PaintTrackingCanvas(ui::CanvasController& controller, QWidget* parent = nullptr)
        : CanvasWidget(controller, parent) {}

    bool inPaint = false;
    int paints = 0;

    void paintEvent(QPaintEvent* event) override {
        ++paints;
        inPaint = true;
        CanvasWidget::paintEvent(event);
        inPaint = false;
    }
};

struct OverlayGeometryProbe final : QObject {
    explicit OverlayGeometryProbe(const PaintTrackingCanvas& canvas) : canvas(canvas) {}

    const PaintTrackingCanvas& canvas;
    int moves = 0;
    int resizes = 0;
    int duringPaint = 0;

    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Move) {
            ++moves;
        } else if (event->type() == QEvent::Resize) {
            ++resizes;
        } else {
            return false;
        }
        if (canvas.inPaint) {
            ++duringPaint;
        }
        return false;
    }
};

// Wheel-scrolling while an inline text editor is open is normal; the editor
// follows the page every frame.  Those geometry updates must run from the
// frame clock in the event loop, never from CanvasWidget::paintEvent.
void SmoothScrollMovesEditorOutsidePaint(cnote::qt::QtDocumentController& controller) {
    std::printf("-- a scroll with an inline editor moves it outside paintEvent\n");
    PaintTrackingCanvas canvas(controller);
    canvas.resize(1200, 900);
    canvas.show();
    QCoreApplication::processEvents();
    canvas.ResetView();
    Pump(60);

    canvas.CreateTextAt(0, cnote::Vec2 { 60.0f, 80.0f }, 200.0f);
    Pump(60);
    QTextEdit* editor = canvas.TextEditor();
    Check(editor != nullptr && editor->isVisible(), "the inline text editor is open");

    int moves = 0;
    int resizes = 0;
    int duringPaint = 0;
    int paints = 0;
    if (editor != nullptr) {
        OverlayGeometryProbe probe(canvas);
        editor->installEventFilter(&probe);
        static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
        static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
        Pump(400);
        editor->removeEventFilter(&probe);
        moves = probe.moves;
        resizes = probe.resizes;
        duringPaint = probe.duringPaint;
        paints = canvas.paints;
    }

    Check(moves + resizes > 0, "the scroll repositions the open editor");
    Check(paints > 0, "the scroll paints the canvas");
    Check(duringPaint == 0, "no editor move or resize arrives while the canvas paints");
    std::printf("EDITOR SCROLL: paints=%d editorMoves=%d editorResizes=%d duringPaint=%d\n",
        paints, moves, resizes, duringPaint);

    canvas.CancelActiveEdit();
    canvas.hide();
    QCoreApplication::processEvents();
}

// An opaque sibling over part of the canvas (the open pages sidebar) clips
// every canvas paint to the uncovered region, so a queued full repaint never
// arrives as a full-rect paint.  The chase must still present every frame and
// land on the notch distance instead of stalling after its first frame.
void SmoothScrollRunsUnderOpaqueSibling(cnote::qt::QtDocumentController& controller) {
    std::printf("-- the chase keeps presenting frames under an opaque sibling\n");
    QWidget host;
    host.resize(1200, 900);
    ui::CanvasWidget canvas(controller, &host);
    canvas.setGeometry(0, 0, 1200, 900);
    QWidget panel(&host);
    panel.setAttribute(Qt::WA_OpaquePaintEvent, true);
    panel.setGeometry(0, 0, 200, 900);
    panel.raise();
    host.show();
    QCoreApplication::processEvents();
    canvas.ResetView();
    Pump(60);

    const QPointF before = ViewportPan(canvas);
    for (int notch = 0; notch < 3; ++notch) {
        static_cast<void>(InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 0));
        Pump(20);
    }
    Pump(400);
    CheckNear((ViewportPan(canvas) - before).y(), 162.0, 0.5,
        "three notches under an opaque sibling scroll the full 162 px");
    host.hide();
    QCoreApplication::processEvents();
}

void NoGestureIsAppliedTwice(ui::CanvasWidget& canvas) {
    std::printf("-- one gesture, one pan: the native adapter and Qt's duplicates\n");
    // The Windows adapter is the side that consumes the pointer frames, and the
    // filter is the side that can drop what Qt synthesises from them; they have
    // to share one router or the same physical gesture pans twice.
#if defined(Q_OS_WIN)
    ui::PrecisionTouchpadQt touchpad(canvas);
    ui::PrecisionInputFilterQt filter(touchpad.Router());
    canvas.installEventFilter(&filter);
    // The adapter cannot be installed without touchpad hardware (Install() is
    // exercised by precision_touchpad_qt), so the two facts it reports after a
    // consumed frame - API availability and the consumed frame itself - are
    // driven through its public router here.
    touchpad.Router().SetNativeAdapterAvailable(true);

    canvas.ResetView();
    Pump(60);
    const QPoint localCentre(canvas.width() / 2, canvas.height() / 2);
    const QPoint globalCentre = canvas.mapToGlobal(localCentre);

    ui::TouchpadGestureSample begin;
    begin.phase = ui::TouchpadGestureSample::Phase::Begin;
    begin.screenAnchor = globalCentre;
    begin.cumulativeScale = 1.0f;
    touchpad.ApplyTouchpadSample(begin);

    const QPointF beforeNative = ViewportPan(canvas);
    ui::TouchpadGestureSample update;
    update.phase = ui::TouchpadGestureSample::Phase::Update;
    update.screenAnchor = globalCentre;
    update.translationX = 12.0f;
    update.translationY = -9.0f;
    touchpad.ApplyTouchpadSample(update);
    const QPointF nativeDelta = ViewportPan(canvas) - beforeNative;
    CheckNear(nativeDelta.x(), 12.0, 0.01, "the native adapter's frame pans x by its translation");
    CheckNear(nativeDelta.y(), -9.0, 0.01, "the native adapter's frame pans y by its translation");

    // The adapter consumed that frame; Qt's copies of it must not move the view.
    // Suppression lasts 200 ms, so the wheel settle (it is dropped and never
    // animates) stays well inside that window for the native copy checked
    // below; a 200 ms settle made the two deadlines race.
    touchpad.Router().NoteNativeFrameConsumed();
    const WheelOutcome duplicateWheel = InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 20);
    Check(duplicateWheel.isNull(), "the wheel Qt synthesises for a consumed native frame is dropped");
    CheckNear((ViewportPan(canvas) - beforeNative).x(), 12.0, 0.01, "the dropped duplicate adds no horizontal pan");
    CheckNear((ViewportPan(canvas) - beforeNative).y(), -9.0, 0.01, "the dropped duplicate adds no vertical pan");

    const QPointF beforeGestureDuplicate = ViewportPan(canvas);
    const QPointF position(localCentre);
    QNativeGestureEvent pan(
        Qt::PanNativeGesture,
        QPointingDevice::primaryPointingDevice(),
        2,
        position,
        position,
        QPointF(globalCentre),
        0.0,
        QPointF(30.0, -20.0));
    QApplication::sendEvent(&canvas, &pan);
    Check(pan.isAccepted(), "the Qt-native pan duplicate of a consumed native frame is consumed");
    Check(ViewportPan(canvas) == beforeGestureDuplicate, "the native gesture duplicate does not pan a second time");

    // Ending the gesture (the adapter's own end frame) stops suppression, so a
    // plain wheel after the touchpad gesture still scrolls normally.
    ui::TouchpadGestureSample end;
    end.phase = ui::TouchpadGestureSample::Phase::End;
    end.screenAnchor = globalCentre;
    touchpad.ApplyTouchpadSample(end);
    Check(!touchpad.Router().SuppressingDuplicates(), "the gesture end stops duplicate suppression");
    const WheelOutcome afterGesture = InjectWheel(canvas, QPoint(), QPoint(0, 120), Qt::NoModifier, 200);
    CheckNear(afterGesture.settled.y(), 54.0, 0.5, "a wheel after the touchpad gesture scrolls normally again");

    canvas.removeEventFilter(&filter);
    touchpad.Router().SetNativeAdapterAvailable(false);
#else
    std::printf("SKIP native precision-touchpad duplicate checks (not Windows)\n");
#endif
}

// --- defect 2: the configured canvas cursor ---------------------------------

void ConfiguredCursorIsShown(ui::CanvasWidget& canvas) {
    const qreal ratio = canvas.devicePixelRatioF();
    std::printf("-- configured canvas cursor at dpr %.4f\n", ratio);

    // The active palette slot the reference passes to CreateBrushCursor
    // (App::DrawCursorForCurrentSize App.cpp:7481).
    constexpr std::uint32_t kCursorColor = 0xFF3366CCU;
    constexpr std::uint32_t kOtherCursorColor = 0xFFCC3366U;

    // Default: no custom pixmap, the plain system arrow.
    canvas.SetTool(ui::Tool::Select);
    Check(canvas.cursor().shape() == Qt::ArrowCursor, "the default tool shows the system arrow");
    Check(canvas.cursor().pixmap().isNull(), "the default cursor carries no custom pixmap");

    // Dot: the reference brush disc at the configured logical diameter.
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 8.0f, kCursorColor);
    Check(canvas.cursor().shape() == Qt::ArrowCursor && canvas.cursor().pixmap().isNull(),
        "the setting change alone does not put the drawing cursor on a non-drawing tool");
    canvas.SetTool(ui::Tool::Draw);
    Check(!canvas.cursor().pixmap().isNull(), "the drawing tool shows the configured dot cursor");
    CheckNear(canvas.cursor().pixmap().devicePixelRatio(), ratio, 0.001, "the cursor pixmap carries the widget's device pixel ratio");
    CursorShape dot = MeasureCursorShape(canvas.cursor());
    std::printf("CURSOR dot logical=8.0 device=%dx%d opaque=%s\n",
        dot.width, dot.height,
        (std::to_string(dot.opaqueRight - dot.opaqueLeft + 1) + "x" + std::to_string(dot.opaqueBottom - dot.opaqueTop + 1)).c_str());
    CheckNear(static_cast<double>(dot.opaqueRight - dot.opaqueLeft + 1), 8.0 * ratio, 2.0, "the dot's drawn diameter is the configured logical size in device pixels");
    CheckNear(static_cast<double>(dot.opaqueBottom - dot.opaqueTop + 1), 8.0 * ratio, 2.0, "the dot's drawn height matches its width");
    Check(dot.cornersTransparent, "the dot cursor is a disc, not an opaque square");

    // The hotspot is a DEVICE-INDEPENDENT pixel - Qt multiplies it by the
    // pixmap's device pixel ratio when it builds the native cursor - so it must
    // be the pixmap's DIP centre, not its extent/2 device-pixel centre.  Passing
    // the device centre put the hotspot `ratio` times too far down and to the
    // right, which is why every stroke on a scaled display landed at the dot's
    // bottom-right corner.
    const QPoint hotspot = canvas.cursor().hotSpot();
    const int dipCentre = static_cast<int>(std::lround(static_cast<double>(dot.width) / (2.0 * ratio)));
    CheckNear(static_cast<double>(hotspot.x()), dipCentre, 0.5, "the draw cursor's hotspot is the pixmap's DIP centre on x");
    CheckNear(static_cast<double>(hotspot.y()), dipCentre, 0.5, "the draw cursor's hotspot is the pixmap's DIP centre on y");

    // The disc carries the active palette colour (App.cpp:7481), not the fixed
    // white the port filled it with before; the centre pixel is opaque fill.
    const QImage dotImage = canvas.cursor().pixmap().toImage();
    const QRgb dotCentre = dotImage.pixel(dotImage.width() / 2, dotImage.height() / 2);
    Check(qAlpha(dotCentre) == 255, "the dot's centre is fully opaque");
    Check((dotCentre & 0x00FFFFFFU) == (kCursorColor & 0x00FFFFFFU), "the dot is filled with the configured palette colour");
    // The reference caches on diameter *and* colour (App.cpp:7482-7484).
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 8.0f, kOtherCursorColor);
    const QRgb recoloured = canvas.cursor().pixmap().toImage().pixel(dotImage.width() / 2, dotImage.height() / 2);
    Check((recoloured & 0x00FFFFFFU) == (kOtherCursorColor & 0x00FFFFFFU), "a palette colour change rebuilds the dot cursor");

    // Size setting: applied without touching the tool.
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 20.0f, kCursorColor);
    const CursorShape bigger = MeasureCursorShape(canvas.cursor());
    CheckNear(static_cast<double>(bigger.opaqueRight - bigger.opaqueLeft + 1), 20.0 * ratio, 2.0, "the cursor size setting resizes the dot");
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 100.0f, kCursorColor);
    const CursorShape clampedLarge = MeasureCursorShape(canvas.cursor());
    CheckNear(static_cast<double>(clampedLarge.opaqueRight - clampedLarge.opaqueLeft + 1), 24.0 * ratio, 2.0, "the dot diameter clamps at 24 logical px (App.cpp:171)");
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 1.0f, kCursorColor);
    const CursorShape clampedSmall = MeasureCursorShape(canvas.cursor());
    CheckNear(static_cast<double>(clampedSmall.opaqueRight - clampedSmall.opaqueLeft + 1), 4.0 * ratio, 2.0, "the dot diameter clamps at 4 logical px (App.cpp:170)");

    // Precision crosshair: the reference uses the system cross, no pixmap.
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::PrecisionCrosshair, 8.0f, kCursorColor);
    Check(canvas.cursor().shape() == Qt::CrossCursor, "the precision crosshair uses the system crosshair");
    Check(canvas.cursor().pixmap().isNull(), "the crosshair needs no custom pixmap");
    canvas.SetDrawCursorSettings(cnote::settings::DrawCursorKind::Dot, 8.0f, kCursorColor);
    Check(!canvas.cursor().pixmap().isNull(), "switching back to the dot rebuilds the pixmap");

    // Eraser: a white disc with a black outline, diameter EraserDiameterPixels()
    // = max(3.5, eraseBrushSize * 4) * 2 logical pixels (App.cpp:7426-7432) -
    // the disc the erase hit test sweeps - instead of the system cross.  (The
    // reference App::EraserCursorForCurrentSize drew a square.)
    canvas.SetEraseBrushSize(3.0f);
    canvas.SetTool(ui::Tool::Erase);
    Check(!canvas.cursor().pixmap().isNull(), "the eraser tool shows its brush cursor");
    const QImage eraserImage = canvas.cursor().pixmap().toImage();
    const CursorShape eraser = MeasureCursorShape(canvas.cursor());
    const double eraserSide = std::max(3.5, 3.0 * 4.0) * 2.0 * ratio;
    std::printf("CURSOR eraser logical=24.0 device=%dx%d opaque=%s\n",
        eraser.width, eraser.height,
        (std::to_string(eraser.opaqueRight - eraser.opaqueLeft + 1) + "x" + std::to_string(eraser.opaqueBottom - eraser.opaqueTop + 1)).c_str());
    // The image keeps a 1px transparent margin; a disc leaves its opaque
    // bounding box's corners transparent where a square would fill them.
    Check(qAlpha(eraserImage.pixel(eraser.opaqueLeft, eraser.opaqueTop)) < 32,
        "the eraser cursor is a disc, not a square");
    CheckNear(static_cast<double>(eraser.opaqueRight - eraser.opaqueLeft + 1), eraserSide, 2.0, "the eraser disc's diameter is max(3.5, eraseBrushSize * 4) * 2 logical px (App.cpp:7430-7432)");
    CheckNear(static_cast<double>(eraser.opaqueBottom - eraser.opaqueTop + 1), eraserSide, 2.0, "the eraser disc's height matches its width");
    const QRgb eraserCentre = eraserImage.pixel(eraserImage.width() / 2, eraserImage.height() / 2);
    Check(qAlpha(eraserCentre) == 255 && qRed(eraserCentre) > 240 && qGreen(eraserCentre) > 240 && qBlue(eraserCentre) > 240,
        "the eraser disc is filled white");
    const QRgb eraserEdge = eraserImage.pixel((eraser.opaqueLeft + eraser.opaqueRight) / 2, eraser.opaqueTop);
    Check(qAlpha(eraserEdge) >= 32 && qRed(eraserEdge) < 96 && qGreen(eraserEdge) < 96 && qBlue(eraserEdge) < 96,
        "the eraser disc is outlined in black");
    // The same setter also feeds the erase hit test's radius, so a size change
    // must resize the cursor.
    canvas.SetEraseBrushSize(6.0f);
    const CursorShape biggerEraser = MeasureCursorShape(canvas.cursor());
    CheckNear(static_cast<double>(biggerEraser.opaqueRight - biggerEraser.opaqueLeft + 1), std::max(3.5, 6.0 * 4.0) * 2.0 * ratio, 2.0,
        "the erase brush size resizes the eraser disc");
    canvas.SetEraseBrushSize(3.0f);
    canvas.SetTool(ui::Tool::Draw);
    Check(!canvas.cursor().pixmap().isNull(), "the draw tool shows its disc again after erasing");

    // The interaction still wins: a pan shows the closed hand and hands the
    // drawing cursor back when it ends.
    const QPointF centre(canvas.width() / 2.0, canvas.height() / 2.0);
    SendMouse(canvas, QEvent::MouseButtonPress, centre, Qt::MiddleButton, Qt::MiddleButton);
    Check(canvas.cursor().shape() == Qt::ClosedHandCursor, "a middle-button pan shows the closed hand");
    SendMouse(canvas, QEvent::MouseButtonRelease, centre + QPointF(4.0, 4.0), Qt::MiddleButton, Qt::NoButton);
    Check(!canvas.cursor().pixmap().isNull(), "ending the pan restores the drawing tool's cursor");

    // Re-applied when the pointer enters or leaves: something else (chrome, a
    // child widget, a transient override) must not be able to leave the canvas
    // without its configured cursor.
    canvas.setCursor(Qt::ArrowCursor);
    Check(canvas.cursor().pixmap().isNull(), "the simulated override really replaced the cursor");
    SendEnter(canvas);
    Check(!canvas.cursor().pixmap().isNull(), "entering the canvas re-applies the configured cursor");
    canvas.setCursor(Qt::ArrowCursor);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&canvas, &leave);
    Check(!canvas.cursor().pixmap().isNull(), "leaving the canvas re-applies the configured cursor");

    // Default again: the arrow comes back with no custom pixmap.
    canvas.SetTool(ui::Tool::Select);
    Check(canvas.cursor().shape() == Qt::ArrowCursor, "returning to a non-drawing tool restores the system arrow");
    Check(canvas.cursor().pixmap().isNull(), "the default cursor has no pixmap again");
}

// --- selection handles show the system resize/rotate cursors -----------------

void SelectionHandlesShowSystemCursors(ui::CanvasWidget& canvas, const cnote::qt::QtDocumentController& controller) {
    std::printf("-- selection handle cursors\n");
    canvas.setMouseTracking(true);
    const auto hover = [&canvas](const QPointF& logical) {
        SendMouse(canvas, QEvent::MouseMove, logical, Qt::NoButton, Qt::NoButton);
        return canvas.cursor().shape();
    };

    // One stroke ending on the page's bottom edge (its last point clamps to
    // the page), so the bottom handles hang off the page; selected by clicking
    // it with the Select tool.  The pan puts the page bottom a fixed distance
    // below the canvas centre whatever the earlier checks left the view at.
    const QPointF centre(canvas.width() / 2.0, canvas.height() / 2.0);
    const cnote::Page& page = controller.DocumentRef().PageAt(0);
    canvas.PanBy(QPointF(0.0, centre.y() + 50.0 - canvas.PageToScreen(0, { 0.0f, page.height }).y()));
    CheckNear(canvas.PageToScreen(0, { 0.0f, page.height }).y(), centre.y() + 50.0, 0.5, "the page bottom sits 50 px below the centre");
    canvas.SetTool(ui::Tool::Draw);
    SendMouse(canvas, QEvent::MouseButtonPress, centre + QPointF(-80.0, -50.0), Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, centre, Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, centre + QPointF(80.0, 80.0), Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, centre + QPointF(80.0, 80.0), Qt::LeftButton, Qt::NoButton);
    canvas.SetTool(ui::Tool::Select);
    SendMouse(canvas, QEvent::MouseButtonPress, centre, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, centre, Qt::LeftButton, Qt::NoButton);
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
    Check(page.strokes.size() == 1U && controller.SelectionFor(0).strokes.size() == 1U
            && ui::StrokeBounds(page.strokes.front(), &minX, &minY, &maxX, &maxY),
        "a clicked stroke is selected");

    // The frame is padded 4 px outside the bounds; corner handles sit 2 px
    // past its corners and the rotate handle 18 px above it.
    const QPointF topLeft = canvas.PageToScreen(0, { minX, minY });
    const QPointF bottomRight = canvas.PageToScreen(0, { maxX, maxY });
    const qreal midX = (topLeft.x() + bottomRight.x()) / 2.0;
    const qreal midY = (topLeft.y() + bottomRight.y()) / 2.0;
    Check(hover(topLeft + QPointF(-6.0, -6.0)) == Qt::SizeFDiagCursor, "the top-left handle shows the \\ resize arrow");
    Check(hover(bottomRight + QPointF(6.0, 6.0)) == Qt::SizeFDiagCursor, "the bottom-right handle shows the \\ resize arrow");
    Check(hover(QPointF(bottomRight.x() + 6.0, topLeft.y() - 6.0)) == Qt::SizeBDiagCursor, "the top-right handle shows the / resize arrow");
    Check(hover(QPointF(topLeft.x() - 6.0, bottomRight.y() + 6.0)) == Qt::SizeBDiagCursor, "the bottom-left handle shows the / resize arrow");
    Check(hover(QPointF(midX, topLeft.y() - 4.0)) == Qt::SizeVerCursor, "the top edge shows the vertical resize arrow");
    Check(hover(QPointF(midX, bottomRight.y() + 4.0)) == Qt::SizeVerCursor, "the bottom edge shows the vertical resize arrow");
    Check(hover(QPointF(topLeft.x() - 4.0, midY)) == Qt::SizeHorCursor, "the left edge shows the horizontal resize arrow");
    Check(hover(QPointF(bottomRight.x() + 4.0, midY)) == Qt::SizeHorCursor, "the right edge shows the horizontal resize arrow");
    Check(hover(QPointF(midX, topLeft.y() - 22.0)) == Qt::OpenHandCursor, "the rotate handle shows the open hand");
    Check(hover(QPointF(midX, bottomRight.y() + 150.0)) == Qt::ArrowCursor, "away from the handles the Select tool shows the arrow");

    // A drag keeps its handle's cursor off the handle, and the hover cursor
    // comes back on release.
    const QPointF rotate(midX, topLeft.y() - 22.0);
    SendMouse(canvas, QEvent::MouseButtonPress, rotate, Qt::LeftButton, Qt::LeftButton);
    Check(canvas.cursor().shape() == Qt::ClosedHandCursor, "pressing the rotate handle closes the hand");
    SendMouse(canvas, QEvent::MouseMove, rotate + QPointF(200.0, 120.0), Qt::NoButton, Qt::LeftButton);
    Check(canvas.cursor().shape() == Qt::ClosedHandCursor, "rotating keeps the closed hand off the handle");
    SendMouse(canvas, QEvent::MouseMove, rotate, Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, rotate, Qt::LeftButton, Qt::NoButton);
    Check(canvas.cursor().shape() == Qt::OpenHandCursor, "releasing over the rotate handle opens the hand again");

    // The bottom-right handle hangs off the page, and pressing it still
    // resizes: the bottom edge follows the pointer up by 30 px.
    const QPointF offPage = bottomRight + QPointF(6.0, 6.0);
    SendMouse(canvas, QEvent::MouseButtonPress, offPage, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, offPage + QPointF(0.0, -30.0), Qt::NoButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseButtonRelease, offPage + QPointF(0.0, -30.0), Qt::LeftButton, Qt::NoButton);
    Check(ui::StrokeBounds(page.strokes.front(), &minX, &minY, &maxX, &maxY), "the resized stroke has bounds");
    CheckNear(canvas.PageToScreen(0, { maxX, maxY }).y(), bottomRight.y() - 30.0, 1.0,
        "dragging the off-page bottom-right handle resizes the selection");

    const QPointF corner = topLeft + QPointF(-6.0, -6.0);
    SendMouse(canvas, QEvent::MouseButtonPress, corner, Qt::LeftButton, Qt::LeftButton);
    SendMouse(canvas, QEvent::MouseMove, corner + QPointF(-150.0, 0.0), Qt::NoButton, Qt::LeftButton);
    Check(canvas.cursor().shape() == Qt::SizeFDiagCursor, "a corner resize keeps its arrow off the handle");
    SendMouse(canvas, QEvent::MouseButtonRelease, corner + QPointF(-150.0, 300.0), Qt::LeftButton, Qt::NoButton);
    Check(canvas.cursor().shape() == Qt::ArrowCursor, "releasing away from the handles restores the arrow");
}

// A pan or zoom that leaves the viewport exactly as it was (a zero delta, a pan
// pinned by the document edge, a repeated zoom command) must not request a
// canvas paint or notify the chrome: the notification now costs only the
// viewport chrome, but the paint itself is still a full canvas repaint
//.
void ViewportNoOpsAreSilent(ui::CanvasWidget& canvas) {
    std::printf("-- no-op pan/zoom paints and notifies nothing\n");

    struct PaintProbe final : QObject {
        int paints = 0;
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Paint) {
                ++paints;
            }
            return false;
        }
    } probe;
    canvas.installEventFilter(&probe);

    int viewportChanges = 0;
    const QMetaObject::Connection connection = QObject::connect(
        &canvas, &ui::CanvasWidget::ViewportChanged, &canvas, [&viewportChanges]() { ++viewportChanges; });

    canvas.ResetView();
    Pump(200);
    probe.paints = 0;
    viewportChanges = 0;

    canvas.SetZoom(canvas.Zoom());
    canvas.PanBy(QPointF(0.0, 0.0));
    Pump(50);
    Check(viewportChanges == 0, "a no-op zoom and pan emit no ViewportChanged");
    Check(probe.paints == 0, "a no-op zoom and pan paint nothing");
    std::printf("NOOP sameZoom+zeroPan: viewportChanges=%d paints=%d\n", viewportChanges, probe.paints);

    // A pan past the document edge still moves the view once; the same pan
    // again is pinned and must be silent.
    canvas.PanBy(QPointF(0.0, 100000.0));
    Pump(400);
    Check(viewportChanges == 1, "the pan that reaches the edge notifies once");
    Check(probe.paints > 0, "the pan that moves paints the canvas");
    std::printf("NOOP pan-to-edge: viewportChanges=%d paints=%d\n", viewportChanges, probe.paints);
    const QPointF pinned = ViewportPan(canvas);
    probe.paints = 0;
    viewportChanges = 0;
    canvas.PanBy(QPointF(0.0, 100000.0));
    Pump(50);
    Check(ViewportPan(canvas) == pinned, "the repeated pan is clamped where the first stopped");
    Check(viewportChanges == 0, "a pan the document edge pins emits no ViewportChanged");
    Check(probe.paints == 0, "a pan the document edge pins paints nothing");
    std::printf("NOOP clampedPan: viewportChanges=%d paints=%d\n", viewportChanges, probe.paints);

    QObject::disconnect(connection);
    canvas.removeEventFilter(&probe);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(Q_OS_WIN)
    // The cadence checks need Qt's 1 ms precise timers.  Windows 11 may run
    // the timers of a process with no visible window at the default 15.6 ms
    // resolution, and this offscreen test has none, so whether they got 1 ms
    // depended on whether another process had raised the system resolution.
    // Opt out so the requested resolution is always honored.  Windows builds
    // without this throttling reject the request, which changes nothing there.
    PROCESS_POWER_THROTTLING_STATE throttling {};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    throttling.StateMask = 0;
    static_cast<void>(
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling)));
#endif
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
        std::fprintf(stderr, "input feel: QApplication did not initialize within 30 s "
            "(missing Qt platform plugin? QT_PLUGIN_PATH=%s)\n",
            qgetenv("QT_PLUGIN_PATH").constData());
        std::fflush(stderr);
        std::_Exit(7);
    });
    watchdog.detach();

    QApplication app(argc, argv);
    appReady.store(true);
    std::printf("PLATFORM %s dpr=%.4f requestedDpr=%.4f\n",
        QApplication::platformName().toUtf8().constData(),
        QGuiApplication::primaryScreen() != nullptr ? QGuiApplication::primaryScreen()->devicePixelRatio() : 1.0,
        qgetenv("QT_SCALE_FACTOR").toDouble());

    cnote::AppManager manager;
    cnote::qt::QtDocumentController controller(manager);
    controller.NewBlankDocument();

    ui::CanvasWidget canvas(controller);
    canvas.resize(1200, 900);
    canvas.show();
    QCoreApplication::processEvents();

    PrecisionScrollIsDirectAndOneToOne(canvas);
    WheelNotchesAccumulateAndAnimate(canvas);
    SmoothScrollPresentsOneFrameOfWork(canvas);
    SmoothScrollUsesDisplayCadence(canvas);
    SmoothScrollStopsWhenPinned(canvas);
    NoGestureIsAppliedTwice(canvas);
    ConfiguredCursorIsShown(canvas);
    SelectionHandlesShowSystemCursors(canvas, controller);
    ViewportNoOpsAreSilent(canvas);
    SmoothScrollMovesEditorOutsidePaint(controller);
    SmoothScrollRunsUnderOpaqueSibling(controller);

    std::printf(
        "\nDESKTOP CHECKS (cannot be automated: no touchpad, and a widget grab cannot\n"
        "capture the painted cursor).  On the laptop, please confirm:\n"
        "  1. two-finger scroll is smooth and carries momentum (no 90 ms lag per\n"
        "     frame), and swiping left/right moves the page in the same direction as\n"
        "     before the Qt port (swipe right shows content that was off-screen right);\n"
        "  2. the draw tool shows the configured dot (Settings > Draw Cursor: Dot,\n"
        "     size), the crosshair option shows a crosshair, and every other tool\n"
        "     shows the normal arrow;\n"
        "  3. the dot keeps its on-screen size on the 175%% display.\n");

    if (g_failures != 0) {
        std::printf("INPUT FEEL: %d FAIL\n", g_failures);
        return 1;
    }
    std::printf("INPUT FEEL: PASS\n");
    return 0;
}
