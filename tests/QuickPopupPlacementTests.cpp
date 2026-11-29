// Deterministic offscreen contract test for the Ctrl+W quick-size popup
// placement (QtMainWindow::ToggleQuickPopup's shortcut path).
//
// The reference (App::ToggleQuickSizePopup, ToolbarState.cpp:230-260) anchors
// the popup at the cursor in client coordinates, falls back to the canvas
// centre 120 px below its top when the cursor is outside the canvas (exclusive
// right/bottom edges), and BuildQuickSizePopupLayout (Layout.cpp:228-256)
// centres the 188-wide panel on the anchor, hangs it cursorGap=14 above the
// cursor and clamps it 8 px inside the canvas.  The Qt port regressed this by
// passing a fixed (0,0) host anchor for the shortcut path, so the popup always
// landed at the canvas top-left.
//
// This test drives the real window: QCursor::setPos places the pointer (the
// offscreen platform honours setPos/pos), QTest::keyClick fires the real
// Ctrl+W shortcut through the QWindowSystemInterface -> QShortcutMap path, and
// ToolbarWidget::QuickSizePopupBounds() reports the popup's host-space rect.
// Expected rects come from the public LayoutQt entry points fed with the same
// anchor the reference resolves, so the assertion covers the whole chain:
// cursor -> anchor resolution -> layout -> widget geometry.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <QApplication>
#include <QCursor>
#include <QElapsedTimer>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QWindow>
#include <QtTest/QTest>

#include "Unicode.h"
#include "qt/QtMainWindow.h"
#include "settings/SettingsStoreQt.h"
#include "shell/AppManager.h"
#include "ui/CanvasWidget.h"
#include "ui/LayoutQt.h"
#include "ui/ToolbarWidget.h"

namespace {

namespace lq = cnote::appui::qt;

int gFailures = 0;

void Check(bool condition, const std::string& what) {
    if (condition) {
        std::printf("ok   %s\n", what.c_str());
    } else {
        std::printf("FAIL %s\n", what.c_str());
        ++gFailures;
    }
}

std::string DescribeRect(const QRect& rect) {
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), "%d,%d %dx%d", rect.x(), rect.y(), rect.width(), rect.height());
    return buffer;
}

// The reference preview extent (App::QuickSizePreviewDiameterForTool +
// ToolbarWidget.cpp PreviewExtent) for the draw tool: the popup's preview
// square is max(28, ceil(diameter) + 2) with diameter = max(1.25, size*scale/2.15).
qreal ExpectedPreviewExtent(float brushSize, qreal pageScale) {
    const qreal diameter = std::max(1.25, static_cast<qreal>(brushSize) * std::max(0.1, pageScale) / 2.15);
    return std::max(4.0, static_cast<qreal>(static_cast<int>(std::ceil(diameter)) + 2));
}

// The anchor the reference resolves for a cursor position: the cursor itself
// inside the canvas (exclusive right/bottom), otherwise the canvas centre
// 120 DIPs below its top (Qt works in device-independent pixels, so the
// offset is identical at every scale factor).
QPointF ReferenceAnchor(const QRectF& canvas, const QPointF& cursor) {
    const bool inside = cursor.x() >= canvas.left() && cursor.x() < canvas.right()
        && cursor.y() >= canvas.top() && cursor.y() < canvas.bottom();
    if (inside) {
        return cursor;
    }
    return QPointF((canvas.left() + canvas.right()) / 2.0, canvas.top() + 120.0);
}

QRect ExpectedPopupBounds(const QRectF& canvas, const QPointF& cursor, float brushSize, qreal pageScale) {
    const lq::QuickSizePopupLayout layout = lq::BuildQuickSizePopupLayout(
        canvas, ReferenceAnchor(canvas, cursor), ExpectedPreviewExtent(brushSize, pageScale));
    return lq::QuickSizePopupBounds(layout).toAlignedRect();
}


struct Harness {
    cnote::AppManager manager;
    std::unique_ptr<cnote::qt::QtMainWindow> window;
    cnote::ui::ToolbarWidget* toolbar = nullptr;
    cnote::ui::CanvasWidget* canvas = nullptr;

    explicit Harness(const QSize& size) {
        window = std::make_unique<cnote::qt::QtMainWindow>(manager);
        window->show();
        // showEvent snaps the first show to PreferredStartSize(screen); resize
        // afterwards so the requested size wins.
        window->resize(size);
        window->activateWindow();
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
        QApplication::setActiveWindow(window.get());
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
        QApplication::processEvents();
        QTest::qWait(50);
        toolbar = window->findChild<cnote::ui::ToolbarWidget*>();
        canvas = window->Canvas();
    }

    ~Harness() {
        if (window != nullptr) {
            window->hide();
        }
    }

    // The canvas rect the popup anchors/clamps against, in host coordinates.
    [[nodiscard]] QRectF CanvasRect() const { return toolbar->HostCanvasRect(); }

    // Places the cursor at a host position and fires the real Ctrl+W path.
    // Returns the cursor's actual host position (a platform may clamp setPos
    // to the screen, so expectations must follow where it really landed).
    QPointF ToggleAt(const QPointF& hostPosition) {
        QCursor::setPos(window->mapToGlobal(hostPosition.toPoint()));
        QApplication::processEvents();
        const QPointF actual = window->mapFromGlobal(QCursor::pos());
        QTest::keyClick(window->windowHandle(), Qt::Key_W, Qt::ControlModifier);
        QApplication::processEvents();
        return actual;
    }
};

void PopupFollowsCursor(const QSize& windowSize, const char* label) {
    Harness harness(windowSize);
    Check(harness.toolbar != nullptr && harness.canvas != nullptr, std::string(label) + ": chrome exists");

    const QRectF canvas = harness.CanvasRect();
    const float brushSize = harness.toolbar->Settings().drawBrushSize;
    const qreal pageScale = harness.toolbar->PageScale();

    const std::vector<std::pair<std::string, QPointF>> cases = {
        { "top-left", QPointF(canvas.left() + 120.0, canvas.top() + 60.0) },
        { "centre", canvas.center() },
        { "bottom-right", QPointF(canvas.right() - 60.0, canvas.bottom() - 40.0) },
        { "left-edge", QPointF(canvas.left() + 4.0, canvas.top() + 300.0) },
        { "right-edge", QPointF(canvas.right() - 4.0, canvas.top() + 300.0) },
        { "top-edge", QPointF(canvas.left() + 500.0, canvas.top() + 2.0) },
        { "bottom-edge", QPointF(canvas.left() + 500.0, canvas.bottom() - 2.0) },
        // Inside the window but above the canvas (on the toolbar band): the
        // reference's out-of-canvas fallback.
        { "toolbar-band", QPointF(canvas.center().x(), canvas.top() - 10.0) },
        // Fully outside the window.
        { "outside", QPointF(-400.0, -300.0) },
        // Exactly on the exclusive right/bottom edges: still the fallback.
        { "right-exclusive", QPointF(canvas.right(), canvas.center().y()) },
        { "bottom-exclusive", QPointF(canvas.center().x(), canvas.bottom()) },
    };

    for (const auto& [name, hostPosition] : cases) {
        const QPointF actual = harness.ToggleAt(hostPosition);
        const std::string what = std::string(label) + " " + name;
        Check(harness.toolbar->QuickSizePopupVisible(), what + ": popup opens");
        const QRect got = harness.toolbar->QuickSizePopupBounds();
        const QRect want = ExpectedPopupBounds(canvas, actual, brushSize, pageScale);
        Check(got == want, what + ": popup rect " + DescribeRect(got) + " == expected " + DescribeRect(want));
        Check(harness.window->rect().contains(got), what + ": popup stays inside the window");

        // Ctrl+W again toggles it off (same tool).
        harness.ToggleAt(hostPosition);
        Check(!harness.toolbar->QuickSizePopupVisible(), what + ": second Ctrl+W closes the popup");
    }
}

// The out-of-canvas fallback anchor is 120 DIPs below the canvas top at every
// scale factor (the legacy raw-device-pixel division was removed with the
// Win32 frontend).  The quick_popup_placement_dpr175_qt CTest runs this
// binary at QT_SCALE_FACTOR=1.75 to prove the offset does not shrink.
void FallbackAnchorScalesWithDpr() {
    Harness harness(QSize(1000, 700));
    const qreal dpr = harness.window->devicePixelRatioF();
    std::printf("info window dpr=%.2f\n", static_cast<double>(dpr));

    const QRectF canvas = harness.CanvasRect();
    const float brushSize = harness.toolbar->Settings().drawBrushSize;
    const qreal pageScale = harness.toolbar->PageScale();
    // On the toolbar band: inside the window, outside the canvas -> fallback.
    const QPointF band(canvas.center().x(), canvas.top() - 10.0);
    const QPointF actual = harness.ToggleAt(band);
    Check(harness.toolbar->QuickSizePopupVisible(), "dpr fallback: popup opens");
    const QRect got = harness.toolbar->QuickSizePopupBounds();
    const QRect want = ExpectedPopupBounds(canvas, actual, brushSize, pageScale);
    Check(got == want, "dpr fallback: popup rect " + DescribeRect(got) + " == expected " + DescribeRect(want));
    harness.ToggleAt(band);
}

void PopupTracksLargerBrushPreview() {
    Harness harness(QSize(1000, 700));
    // A large brush makes the preview square exceed the 28 px floor, so the
    // popup's total height (and therefore its anchor offset) grows.
    cnote::settings::Settings settings = harness.toolbar->Settings();
    settings.drawBrushSize = 60.0f;
    harness.toolbar->SetSettings(settings);

    const QRectF canvas = harness.CanvasRect();
    const QPointF centre = canvas.center();
    harness.ToggleAt(centre);
    const QRect got = harness.toolbar->QuickSizePopupBounds();
    const QRect want = ExpectedPopupBounds(canvas, centre, 60.0f, harness.toolbar->PageScale());
    Check(got == want, "large brush: popup rect " + DescribeRect(got) + " == expected " + DescribeRect(want));
    Check(got.bottom() < centre.y(), "large brush: popup still hangs above the cursor");
    harness.ToggleAt(centre);
}
// The popup's slider maps pointer x to brush size in popup-local coordinates;
// the layout rects are host coordinates, so the track must be translated by
// the popup origin before comparing.  A regression made UpdateFromPointer use
// the untranslated track, clamping every drag to the minimum size.
void SliderDragTracksPointer() {
    Harness harness(QSize(1000, 700));
    const QRectF canvas = harness.CanvasRect();
    harness.ToggleAt(canvas.center());
    Check(harness.toolbar->QuickSizePopupVisible(), "slider drag: popup opens");

    QWidget* popup = harness.window->findChild<QWidget*>(QStringLiteral("cnoteQuickSizePopup"));
    Check(popup != nullptr, "slider drag: popup widget exists");
    if (popup == nullptr) {
        return;
    }

    const float brushSize = harness.toolbar->Settings().drawBrushSize;
    const lq::QuickSizePopupLayout layout = lq::BuildQuickSizePopupLayout(
        canvas, canvas.center(), ExpectedPreviewExtent(brushSize, harness.toolbar->PageScale()));
    const QRectF track = lq::ToolbarBrushTrackRect(layout.sliderRect).translated(-QPointF(popup->geometry().topLeft()));
    Check(track.isValid() && popup->rect().contains(track.toRect()), "slider drag: track is inside the popup");

    const auto dragTo = [&](qreal fraction) {
        const QPoint point(
            static_cast<int>(track.left() + ((track.right() - track.left() - 1.0) * fraction)),
            static_cast<int>(track.center().y()));
        QTest::mousePress(popup, Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseMove(popup, point);
        QApplication::processEvents();
    };

    dragTo(1.0);
    const float atRight = harness.toolbar->QuickSizeValue();
    Check(atRight > harness.toolbar->Settings().quickSizeSliderMax * 0.9f,
        "slider drag: the right edge reaches the slider max, not the minimum");

    dragTo(0.5);
    const float atMiddle = harness.toolbar->QuickSizeValue();
    Check(atMiddle < atRight, "slider drag: moving left lowers the size");
    Check(atMiddle > 1.0f, "slider drag: the middle is above the minimum");

    QTest::mouseRelease(popup, Qt::LeftButton, Qt::NoModifier,
        QPoint(static_cast<int>(track.center().x()), static_cast<int>(track.center().y())));
    Check(!harness.toolbar->QuickSizeSliderDragging(), "slider drag: release ends the drag");
    harness.ToggleAt(canvas.center());
}


// The Ctrl+W popup is one of four transient surfaces: opening it through the
// real shortcut path must retire whichever overlay was open, never stack two.
void QuickSizeReplacesOpenOverlays() {
    Harness harness(QSize(1000, 700));
    Check(harness.toolbar != nullptr, "overlay replacement: chrome exists");
    if (harness.toolbar == nullptr) {
        return;
    }

    harness.toolbar->TogglePaletteMenu();
    Check(harness.toolbar->PaletteMenuVisible(), "overlay replacement: palette menu opens");

    const QPointF centre = harness.CanvasRect().center();
    harness.ToggleAt(centre);
    Check(harness.toolbar->QuickSizePopupVisible(), "overlay replacement: Ctrl+W opens quick-size over the menu");
    Check(!harness.toolbar->PaletteMenuVisible(), "overlay replacement: the palette menu closes");
    Check(harness.toolbar->ActiveOverlay() == cnote::ui::OverlayId::QuickSize,
        "overlay replacement: quick-size is the only active overlay");

    harness.toolbar->SetTextFormatAvailable(true);
    harness.toolbar->ShowTextFormatPopup(QRectF(centre, QSizeF(120.0, 40.0)));
    Check(harness.toolbar->TextFormatPopupVisible(), "overlay replacement: text format opens");
    Check(!harness.toolbar->QuickSizePopupVisible(), "overlay replacement: text format closes quick-size");

    harness.ToggleAt(centre);
    Check(harness.toolbar->QuickSizePopupVisible(), "overlay replacement: Ctrl+W takes the surface back");
    Check(!harness.toolbar->TextFormatPopupVisible(), "overlay replacement: the text popup closes");
    harness.ToggleAt(centre);
    Check(!harness.toolbar->AnyOverlayVisible(), "overlay replacement: the second Ctrl+W closes everything");
}

// PERF-042: a reveal frame moves the band and must run one chrome geometry
// pass, not a geometry pass plus a second one from the reveal-progress signal.
// The window counter is compared with the progress notifications the same
// animation emits (one per tick), so a duplicated dispatch doubles the passes.
void RevealRunsOneChromeGeometryPassPerTick() {
    Harness harness(QSize(1200, 800));
    cnote::ui::ToolbarWidget* toolbar = harness.toolbar;
    Check(toolbar != nullptr, "reveal: toolbar exists");
    if (toolbar == nullptr) {
        return;
    }

    toolbar->SetAutoHideEnabled(true);
    Check(toolbar->RevealProgress() <= 0.001, "reveal: enabling auto-hide parks the band");
    QApplication::processEvents();

    int progressNotifications = 0;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::RevealProgressChanged, toolbar,
        [&progressNotifications](qreal) { ++progressNotifications; });
    const std::uint64_t passesBefore = harness.window->ChromeGeometryPassCount();

    toolbar->UpdateAutoHideForCursor(QPointF(100.0, 4.0), false);
    QElapsedTimer timer;
    timer.start();
    while (toolbar->RevealProgress() < 0.999 && timer.elapsed() < 2000) {
        QTest::qWait(5);
    }
    QApplication::processEvents();
    Check(toolbar->RevealProgress() >= 0.999, "reveal: animation completes");

    const std::uint64_t passes = harness.window->ChromeGeometryPassCount() - passesBefore;
    Check(progressNotifications > 0, "reveal: the animation emitted progress updates");
    Check(passes > 0, "reveal: the window ran chrome geometry passes");
    Check(passes <= static_cast<std::uint64_t>(progressNotifications),
        "reveal: one chrome geometry pass per tick (got " + std::to_string(passes)
            + " for " + std::to_string(progressNotifications) + " ticks)");
    std::printf("INFO  chrome geometry passes during reveal: %llu for %d ticks\n",
        static_cast<unsigned long long>(passes), progressNotifications);
}

std::filesystem::path MakeTempDir(const std::string& name) {
    std::error_code error;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path(error) / cnote::Utf8ToPath("cnote-quick-popup-" + name);
    std::filesystem::remove_all(dir, error);
    std::filesystem::create_directories(dir, error);
    return dir;
}

// Points the settings store at a scratch directory before any window loads it,
// so the test never reads or writes the developer's real settings file.
void RedirectSettingsStore() {
    const std::filesystem::path scratch = MakeTempDir("settings");
    const QByteArray value(reinterpret_cast<const char*>(scratch.u8string().data()),
        static_cast<qsizetype>(scratch.u8string().size()));
#if defined(Q_OS_WIN)
    qputenv("APPDATA", value);
#else
    qputenv("XDG_CONFIG_HOME", value);
#endif
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("cnote"));
    RedirectSettingsStore();

    // Normal and compact widths; the compact case exercises the horizontal
    // clamp where the panel nearly spans the canvas.
    PopupFollowsCursor(QSize(1200, 800), "normal");
    PopupFollowsCursor(QSize(420, 500), "compact");
    PopupTracksLargerBrushPreview();
    QuickSizeReplacesOpenOverlays();
    RevealRunsOneChromeGeometryPassPerTick();
    FallbackAnchorScalesWithDpr();
    SliderDragTracksPointer();

    if (gFailures != 0) {
        std::printf("%d quick-popup placement check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("all quick-popup placement checks passed\n");
    return 0;
}
