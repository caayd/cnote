// Deterministic offscreen contract test for the Qt compact chrome widgets
// (migration plan steps 6.1/6.2/6.3).
//
// Drives the real ToolbarWidget/SidebarWidget through Qt input events and
// defends the behavior the reference chrome actually has: control rectangles and
// hit regions against cnote::appui::qt for a width matrix including compact
// widths, hover state, palette-wheel color/tool intents, popup-edge clamping,
// sidebar page count/highlight/navigation, sidebar-local wheel isolation and
// elapsed-time auto-hide/slide transitions.  Every wait is bounded, so the test
// cannot block the suite.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include <QApplication>
#include <QCursor>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFocusEvent>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPixmap>
#include <QWheelEvent>
#include <QDir>
#include <QDirIterator>
#include <QPainter>
#include <QSvgRenderer>
#include <QWidget>

#include <optional>

#include "Document.h"
#include "settings/SettingsStoreQt.h"
#include "ui/ChromeAssetsQt.h"
#include "ui/ChromeStyleQt.h"
#include "ui/LayoutQt.h"
#include "ui/SidebarWidget.h"
#include "ui/ToolbarWidget.h"

namespace {

namespace appui = cnote::appui;
namespace qt = cnote::appui::qt;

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
        std::printf("FAIL: %s (actual=%.3f expected=%.3f tol=%.3f)\n", what.c_str(), actual, expected, tolerance);
    }
}

void SendMouse(QWidget& widget, QEvent::Type type, const QPointF& position, Qt::MouseButton button, Qt::MouseButtons buttons,
    Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QMouseEvent event(type, position, widget.mapToGlobal(position.toPoint()), button, buttons, modifiers);
    QApplication::sendEvent(&widget, &event);
}

void ClickWidget(QWidget& widget, const QPointF& position) {
    SendMouse(widget, QEvent::MouseButtonPress, position, Qt::LeftButton, Qt::LeftButton);
    SendMouse(widget, QEvent::MouseButtonRelease, position, Qt::LeftButton, Qt::NoButton);
}

void SendFocusOut(QWidget& widget) {
    QFocusEvent event(QEvent::FocusOut, Qt::OtherFocusReason);
    QApplication::sendEvent(&widget, &event);
}

void SendWheel(QWidget& widget, const QPointF& position, int delta) {
    QWheelEvent event(
        position,
        widget.mapToGlobal(position.toPoint()),
        QPoint(),
        QPoint(0, delta),
        Qt::NoButton,
        Qt::NoModifier,
        Qt::NoScrollPhase,
        false);
    QApplication::sendEvent(&widget, &event);
}

bool WaitFor(const std::function<bool()>& predicate, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return predicate();
}

// The sidebar composes one visible thumbnail per event-loop tick and posts an
// item repaint for each.  A test that counts renders or watches paint regions
// must let that deferred pass finish first; otherwise a late item repaint
// (several coalesced into the full visible band) is mistaken for the commit's
// damage, and a render still queued from the first open runs after the warm
// reopen.  Wait until no render has landed for a generous quiet window while
// continuing to run the event loop the renders need.
bool WaitForThumbnailQuiet(const cnote::ui::SidebarWidget& sidebar, int quietMs = 250) {
    std::uint64_t last = sidebar.ThumbnailRenderCount();
    QElapsedTimer quiet;
    QElapsedTimer bound;
    quiet.start();
    bound.start();
    while (bound.elapsed() < 5000) {
        QApplication::processEvents(QEventLoop::AllEvents, 5);
        const std::uint64_t now = sidebar.ThumbnailRenderCount();
        if (now != last) {
            last = now;
            quiet.restart();
        } else if (quiet.elapsed() >= quietMs) {
            return true;
        }
    }
    return false;
}

class PaintRegionWatcher : public QObject {
public:
    QRect lastRegion {};

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Paint) {
            lastRegion = static_cast<QPaintEvent*>(event)->region().boundingRect();
        }
        return QObject::eventFilter(watched, event);
    }
};

cnote::Document BuildDocument(std::size_t pageCount) {
    std::vector<cnote::Page> pages;
    pages.reserve(pageCount);
    for (std::size_t index = 0; index < pageCount; ++index) {
        cnote::Page page;
        page.width = 612.0f;
        page.height = 792.0f;
        page.raster = cnote::CreateSolidRaster(page.width, page.height, 1.0f, index % 2U == 0U ? 0xFFFFFFFFU : 0xFFFFF1E0U);
        cnote::Stroke stroke;
        stroke.style.color = 0xFF204060U;
        stroke.style.width = 4.0f;
        for (int point = 0; point <= 20; ++point) {
            const float t = static_cast<float>(point) / 20.0f;
            stroke.points.push_back(cnote::Vec2 { 60.0f + (480.0f * t), 200.0f + (120.0f * std::sin(t * 3.14159265f)) });
        }
        page.strokes.push_back(std::move(stroke));
        pages.push_back(std::move(page));
    }
    return cnote::Document::CreateEditable(std::filesystem::path("chrome-test.cnote"), std::move(pages), 0, cnote::Document::PageDefaults {});
}

cnote::settings::Settings BuildSettings() {
    cnote::settings::Settings settings;
    settings.palette = cnote::settings::DefaultPalette();
    settings.colorIndex = 2;
    settings.drawBrushSize = 5.0f;
    settings.eraseBrushSize = 7.0f;
    settings.quickSizeSliderMax = 20.0f;
    settings.wheelTools = { cnote::settings::Tool::Draw, cnote::settings::Tool::Zoom };
    return settings;
}

QPointF SlicePoint(const qt::PaletteWheelLayout& layout, std::size_t index, std::size_t count) {
    constexpr double kPi = 3.14159265358979323846;
    const double fraction = (static_cast<double>(index) + 0.5) / static_cast<double>(count);
    const double angle = (fraction * 2.0 * kPi) - (kPi * 0.5);
    const double radius = (layout.innerRadius + layout.outerRadius) * 0.5;
    return QPointF(
        layout.center.x() + (std::cos(angle) * radius),
        layout.center.y() + (std::sin(angle) * radius));
}

void TestToolbarLayoutMatrix() {
    cnote::ui::ToolbarWidget toolbar;
    toolbar.SetSettings(BuildSettings());
    toolbar.SetTitle(QStringLiteral("representative.cnote"));
    toolbar.SetZoomLabel(QStringLiteral("100%"));
    toolbar.SetUndoRedoEnabled(true, true);
    toolbar.SetCaptionButtonsVisible(true);

    const std::vector<int> widths { 420, 520, 640, 700, 760, 900, 1200, 1400, 1600, 2000 };
    for (const bool maximized : { false, true }) {
        toolbar.SetMaximized(maximized);
        const qreal toolbarHeight = qt::ToolbarHeight(maximized);
        for (const int width : widths) {
            toolbar.resize(width, static_cast<int>(std::lround(toolbarHeight)));
            const qt::ToolbarLayout want = qt::BuildToolbarLayout(
                QRectF(0.0, 0.0, width, toolbarHeight), toolbar.Settings().palette.size(), maximized, static_cast<int>(toolbar.ActiveTool()), 0.0);
            const qt::ToolbarLayout got = toolbar.ComputeLayout();
            const std::string context = " (width=" + std::to_string(width) + " maximized=" + (maximized ? "1" : "0") + ")";

            Check(got.titleAreaRect == want.titleAreaRect, "titleAreaRect matches LayoutQt" + context);
            Check(got.undoRect == want.undoRect && got.redoRect == want.redoRect, "undo/redo rects match LayoutQt" + context);
            Check(got.selectToolRect == want.selectToolRect && got.textToolRect == want.textToolRect
                    && got.latexToolRect == want.latexToolRect, "select/text/latex rects match LayoutQt" + context);
            Check(got.moveToolRect == want.moveToolRect && got.eraseToolRect == want.eraseToolRect, "move/erase rects match LayoutQt" + context);
            Check(got.drawToolRect == want.drawToolRect && got.panToolRect == want.panToolRect, "draw/pan rects match LayoutQt" + context);
            Check(got.currentColorRect == want.currentColorRect, "color swatch rect matches LayoutQt" + context);
            Check(got.minimizeRect == want.minimizeRect && got.closeRect == want.closeRect, "caption rects match LayoutQt" + context);
        }
    }

    // Hit regions: each control's center resolves to that control, and one pixel
    // past its right edge does not (exclusive Win32 edges).
    toolbar.SetMaximized(false);
    toolbar.resize(1400, 34);
    const struct {
        cnote::ui::ToolbarControl control;
        const char* name;
    } controls[] = {
        { cnote::ui::ToolbarControl::Undo, "undo" },
        { cnote::ui::ToolbarControl::Redo, "redo" },
        { cnote::ui::ToolbarControl::SelectTool, "select" },
        { cnote::ui::ToolbarControl::MoveTool, "move" },
        { cnote::ui::ToolbarControl::TextTool, "text" },
        { cnote::ui::ToolbarControl::LatexTool, "latex" },
        { cnote::ui::ToolbarControl::DrawTool, "draw" },
        { cnote::ui::ToolbarControl::PanTool, "pan" },
        { cnote::ui::ToolbarControl::EraseTool, "erase" },
        { cnote::ui::ToolbarControl::CurrentColor, "color" },
        { cnote::ui::ToolbarControl::Zoom, "zoom" },
        { cnote::ui::ToolbarControl::TitleMenu, "title" },
        { cnote::ui::ToolbarControl::Minimize, "minimize" },
        { cnote::ui::ToolbarControl::Maximize, "maximize" },
        { cnote::ui::ToolbarControl::Close, "close" },
    };
    for (const auto& entry : controls) {
        const QRectF rect = toolbar.ControlRect(entry.control);
        if (!rect.isValid()) {
            std::printf("SKIP: %s control rect invalid at 1400px\n", entry.name);
            continue;
        }
        const std::string name = entry.name;
        Check(toolbar.ControlAt(rect.center()) == entry.control, std::string("hit test finds ") + name + " at its center");
        const QPointF outside(rect.right() + 0.5, rect.center().y());
        Check(toolbar.ControlAt(outside) != entry.control, std::string("hit test excludes ") + name + " right edge");
        if (rect.top() > 0.5) {
            const QPointF above(rect.center().x(), rect.top() - 0.5);
            Check(toolbar.ControlAt(above) != entry.control, std::string("hit test excludes ") + name + " top edge");
        }
    }

    // Layout equality for the resolved title/zoom rects at a non-compact width.
    const qt::ToolbarLayout layout = toolbar.ComputeLayout();
    const QFont body = cnote::ui::ChromeFont(15);
    const qt::ToolbarTitleLayout wantTitle = qt::ResolveToolbarTitleLayoutWithWidths(
        layout,
        qt::MeasureChromeTextWidth(body, toolbar.Title()),
        qt::MeasureChromeTextWidth(body, QStringLiteral("100%")));
    const qt::ToolbarTitleLayout gotTitle = toolbar.ComputeTitleLayout();
    Check(gotTitle.fileTitleRect == wantTitle.fileTitleRect, "title rect matches LayoutQt measurement");
    Check(gotTitle.zoomRect == wantTitle.zoomRect, "zoom rect matches LayoutQt measurement");
}

// Independent hit result from freshly built rects, in ControlAt's order and
// with its enable filters.  Used to detect a stale or incomplete layout cache.
cnote::ui::ToolbarControl ReferenceControlAt(const qt::ToolbarLayout& layout,
    const qt::ToolbarTitleLayout& titleLayout, const QPointF& point, bool captionButtonsVisible,
    bool canUndo, bool canRedo) {
    const struct {
        cnote::ui::ToolbarControl control;
        const QRectF* rect;
        bool enabled;
    } entries[] = {
        { cnote::ui::ToolbarControl::TitleMenu, &titleLayout.fileTitleRect, true },
        { cnote::ui::ToolbarControl::Zoom, &titleLayout.zoomRect, true },
        { cnote::ui::ToolbarControl::Minimize, &layout.minimizeRect, captionButtonsVisible },
        { cnote::ui::ToolbarControl::Maximize, &layout.maximizeRect, captionButtonsVisible },
        { cnote::ui::ToolbarControl::Close, &layout.closeRect, captionButtonsVisible },
        { cnote::ui::ToolbarControl::Undo, &layout.undoRect, canUndo },
        { cnote::ui::ToolbarControl::Redo, &layout.redoRect, canRedo },
        { cnote::ui::ToolbarControl::SelectTool, &layout.selectToolRect, true },
        { cnote::ui::ToolbarControl::MoveTool, &layout.moveToolRect, true },
        { cnote::ui::ToolbarControl::TextTool, &layout.textToolRect, true },
        { cnote::ui::ToolbarControl::LatexTool, &layout.latexToolRect, true },
        { cnote::ui::ToolbarControl::DrawTool, &layout.drawToolRect, true },
        { cnote::ui::ToolbarControl::PanTool, &layout.panToolRect, true },
        { cnote::ui::ToolbarControl::EraseTool, &layout.eraseToolRect, true },
        { cnote::ui::ToolbarControl::CurrentColor, &layout.currentColorRect, true },
    };
    for (const auto& entry : entries) {
        if (!entry.enabled) {
            continue;
        }
        const QRectF& rect = *entry.rect;
        // Exclusive right/bottom edges, matching Win32 PtInRect and ControlAt.
        if (point.x() >= rect.left() && point.x() < rect.right()
            && point.y() >= rect.top() && point.y() < rect.bottom()) {
            return entry.control;
        }
    }
    return cnote::ui::ToolbarControl::None;
}

// The layout is built on demand and reused by hover and hit tests;
// every real input change rebuilds it exactly once.
void TestToolbarLayoutCacheCounters() {
    cnote::ui::ToolbarWidget toolbar;
    toolbar.SetSettings(BuildSettings());
    toolbar.SetCaptionButtonsVisible(true);
    toolbar.SetUndoRedoEnabled(true, true);
    toolbar.resize(900, 34);

    cnote::ui::ResetToolbarLayoutBuildCount();
    const qt::ToolbarLayout first = toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 1, "the first layout query builds the layout once");
    Check(toolbar.ComputeLayout().titleAreaRect == first.titleAreaRect, "a repeated query returns the same layout");
    (void)toolbar.ComputeTitleLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 1, "the title layout is part of the same cache");

    for (const cnote::ui::ToolbarControl control : { cnote::ui::ToolbarControl::DrawTool, cnote::ui::ToolbarControl::Close }) {
        const QRectF rect = toolbar.ControlRect(control);
        Check(toolbar.ControlAt(rect.center()) == control, "hit test finds a control through the cache");
        toolbar.SetHoveredControl(toolbar.ControlAtHostPosition(
            QPointF(toolbar.x() + rect.center().x(), toolbar.y() + rect.center().y())));
        Check(toolbar.HoveredControl() == control, "host hover reaches the control through the cache");
    }
    Check(cnote::ui::ToolbarLayoutBuildCount() == 1, "hover and hit tests build no layout");

    // A setter only marks the cache stale; the next query rebuilds exactly once.
    toolbar.SetTitle(QStringLiteral("another-title.cnote"));
    Check(cnote::ui::ToolbarLayoutBuildCount() == 1, "an input change does not eagerly rebuild the layout");
    (void)toolbar.ComputeTitleLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 2, "a title change rebuilds the layout once");

    toolbar.SetZoomLabel(QStringLiteral("1250%"));
    (void)toolbar.ComputeTitleLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 3, "a zoom label change rebuilds the layout once");

    toolbar.resize(901, 34);
    (void)toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 4, "a resize rebuilds the layout once");

    toolbar.SetMaximized(true);
    toolbar.resize(901, static_cast<int>(std::lround(qt::ToolbarHeight(true))));
    (void)toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 5, "a maximized-state change rebuilds the layout once");

    toolbar.SetFrameThicknessX(8.0);
    (void)toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 6, "a frame-inset change rebuilds the layout once");

    cnote::settings::Settings resizedPalette = BuildSettings();
    resizedPalette.palette.push_back(0xFF102030U);
    toolbar.SetSettings(resizedPalette);
    (void)toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 7, "a palette-size change rebuilds the layout once");

    // State that only filters hits or paints, not the rects, keeps the cache.
    toolbar.SetCaptionButtonsVisible(false);
    toolbar.SetUndoRedoEnabled(false, false);
    (void)toolbar.ComputeLayout();
    Check(cnote::ui::ToolbarLayoutBuildCount() == 7, "hit filters and caption visibility keep the cached layout");
}

// The cached hit result must equal one derived from freshly built
// rects at every point, including the exclusive right/bottom edges.
void TestToolbarHitTestParity() {
    cnote::ui::ToolbarWidget toolbar;
    toolbar.SetSettings(BuildSettings());
    toolbar.SetCaptionButtonsVisible(true);
    toolbar.SetUndoRedoEnabled(true, true);

    QString title = QStringLiteral("parity.cnote");
    QString zoomLabel = QStringLiteral("100%");
    qreal frameThicknessX = 0.0;
    toolbar.SetTitle(title);
    toolbar.SetZoomLabel(zoomLabel);

    const auto verify = [&](const std::string& context, int expectedLayoutBuilds, bool captionButtonsVisible, bool canUndo, bool canRedo) {
        const int width = toolbar.width();
        const qreal height = qt::ToolbarHeight(toolbar.Maximized());
        const qt::ToolbarLayout wantLayout = qt::BuildToolbarLayout(
            QRectF(0.0, 0.0, static_cast<qreal>(width), height),
            toolbar.Settings().palette.size(),
            toolbar.Maximized(),
            static_cast<int>(toolbar.ActiveTool()),
            frameThicknessX);
        const QFont font = cnote::ui::ChromeFont(15);
        const qt::ToolbarTitleLayout wantTitle = qt::ResolveToolbarTitleLayoutWithWidths(
            wantLayout,
            qt::MeasureChromeTextWidth(font, title),
            qt::MeasureChromeTextWidth(font, zoomLabel));

        cnote::ui::ResetToolbarLayoutBuildCount();
        int mismatches = 0;
        const auto compare = [&](const QPointF& point) {
            const cnote::ui::ToolbarControl got = toolbar.ControlAt(point);
            const cnote::ui::ToolbarControl want = ReferenceControlAt(
                wantLayout, wantTitle, point, captionButtonsVisible, canUndo, canRedo);
            if (got != want) {
                ++mismatches;
            }
        };
        for (int y = -2; y <= static_cast<int>(height) + 2; ++y) {
            for (int x = -2; x <= width + 2; x += 2) {
                compare(QPointF(static_cast<qreal>(x), static_cast<qreal>(y)));
            }
        }
        // Rect edges are fractional where they follow measured text, so probe
        // each side explicitly to keep the exclusive right/bottom semantics.
        const QRectF referenceRects[] = {
            wantTitle.fileTitleRect, wantTitle.zoomRect, wantLayout.minimizeRect, wantLayout.maximizeRect,
            wantLayout.closeRect, wantLayout.undoRect, wantLayout.redoRect, wantLayout.selectToolRect,
            wantLayout.moveToolRect, wantLayout.textToolRect, wantLayout.latexToolRect, wantLayout.drawToolRect,
            wantLayout.panToolRect, wantLayout.eraseToolRect, wantLayout.currentColorRect,
        };
        for (const QRectF& rect : referenceRects) {
            if (!rect.isValid()) {
                continue;
            }
            const qreal xs[] = {
                rect.left() - 0.5, rect.left(), rect.left() + 0.5, rect.center().x(),
                rect.right() - 0.5, rect.right(), rect.right() + 0.5,
            };
            const qreal ys[] = {
                rect.top() - 0.5, rect.top(), rect.top() + 0.5, rect.center().y(),
                rect.bottom() - 0.5, rect.bottom(), rect.bottom() + 0.5,
            };
            for (const qreal x : xs) {
                for (const qreal y : ys) {
                    compare(QPointF(x, y));
                }
            }
        }
        Check(mismatches == 0, "cached hit tests match freshly built rects (" + context + ")");
        Check(cnote::ui::ToolbarLayoutBuildCount() == static_cast<std::uint64_t>(expectedLayoutBuilds),
            "the hit-test sweep builds the layout only for changed inputs (" + context + ")");
        Check(toolbar.ComputeLayout().titleAreaRect == wantLayout.titleAreaRect,
            "cached layout matches freshly built layout (" + context + ")");
        Check(toolbar.ComputeTitleLayout().zoomRect == wantTitle.zoomRect,
            "cached title layout matches measured layout (" + context + ")");
    };

    toolbar.resize(700, 34);
    verify("700", 1, true, true, true);

    toolbar.resize(1400, 34);
    verify("1400", 1, true, true, true);

    title = QStringLiteral("a-much-longer-parity-file-name-with-extensions.cnote");
    toolbar.SetTitle(title);
    verify("long title", 1, true, true, true);

    zoomLabel = QStringLiteral("1250%");
    toolbar.SetZoomLabel(zoomLabel);
    verify("wide zoom", 1, true, true, true);

    frameThicknessX = 8.0;
    toolbar.SetFrameThicknessX(frameThicknessX);
    toolbar.SetMaximized(true);
    toolbar.resize(900, static_cast<int>(std::lround(qt::ToolbarHeight(true))));
    verify("maximized and framed", 1, true, true, true);

    toolbar.SetCaptionButtonsVisible(false);
    toolbar.SetUndoRedoEnabled(false, false);
    verify("disabled controls", 0, false, false, false);

    cnote::settings::Settings resizedPalette = BuildSettings();
    resizedPalette.palette.pop_back();
    toolbar.SetSettings(resizedPalette);
    verify("smaller palette", 1, false, false, false);
}

// A hover change repaints only the controls whose fill changed, not
// the whole band.  Checks the actual QPaintEvent region.
void TestToolbarHoverRepaintsOnlyChangedControls() {
    QWidget host;
    host.resize(1200, 700);
    auto* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->SetUndoRedoEnabled(true, true);
    toolbar->SetCaptionButtonsVisible(true);
    toolbar->resize(1200, 34);
    host.show();
    QApplication::processEvents();

    PaintRegionWatcher watcher;
    toolbar->installEventFilter(&watcher);

    const QRect undoRect = toolbar->ControlRect(cnote::ui::ToolbarControl::Undo).toAlignedRect();
    const QRect closeRect = toolbar->ControlRect(cnote::ui::ToolbarControl::Close).toAlignedRect();

    watcher.lastRegion = QRect();
    SendMouse(*toolbar, QEvent::MouseMove, undoRect.center(), Qt::NoButton, Qt::NoButton);
    QApplication::processEvents();
    Check(!watcher.lastRegion.isNull(), "entering a control repaints it");
    const QRect entered = undoRect.adjusted(-2, -2, 2, 2);
    Check(entered.contains(watcher.lastRegion), "entering a control repaints only that control");

    watcher.lastRegion = QRect();
    SendMouse(*toolbar, QEvent::MouseMove, closeRect.center(), Qt::NoButton, Qt::NoButton);
    QApplication::processEvents();
    Check(!watcher.lastRegion.isNull(), "leaving one control for another repaints");
    const QRect moved = entered.united(closeRect.adjusted(-2, -2, 2, 2));
    Check(moved.contains(watcher.lastRegion), "a hover move repaints only the old and new controls");
    Check(watcher.lastRegion.width() < toolbar->width(), "a hover move does not repaint the whole band");

    watcher.lastRegion = QRect();
    toolbar->SetPressedControl(cnote::ui::ToolbarControl::Minimize);
    QApplication::processEvents();
    Check(!watcher.lastRegion.isNull(), "pressing a caption button repaints it");
    Check(toolbar->ControlRect(cnote::ui::ToolbarControl::Minimize).toAlignedRect().adjusted(-2, -2, 2, 2)
            .contains(watcher.lastRegion),
        "pressing a caption button repaints only that button");

    toolbar->removeEventFilter(&watcher);
}

// A cached icon returns without resolving the resource path.
void TestIconCacheSkipsPathResolution() {
    const QString name = QStringLiteral("draw.svg");
    const QSize size(27, 27);
    const QColor tint(1, 2, 3, 4);
    const QPixmap warm = cnote::ui::ChromeIconPixmap(name, size, tint, 1.0);
    Check(!warm.isNull(), "the icon cache fixture renders");
    if (warm.isNull()) {
        return;
    }

    cnote::ui::ResetChromeIconPathResolutionCount();
    const QPixmap hit = cnote::ui::ChromeIconPixmap(name, size, tint, 1.0);
    Check(!hit.isNull() && hit.cacheKey() == warm.cacheKey(), "a cached icon returns the identical pixmap");
    Check(cnote::ui::ChromeIconPathResolutionCount() == 0, "a cached icon resolves no path");

    const QPixmap miss = cnote::ui::ChromeIconPixmap(name, size, QColor(9, 8, 7), 1.0);
    Check(!miss.isNull(), "a different tint renders");
    Check(cnote::ui::ChromeIconPathResolutionCount() == 1, "a new icon key resolves its path exactly once");
}

void TestToolbarIntentsAndHover() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->SetUndoRedoEnabled(true, true);
    toolbar->SetCaptionButtonsVisible(true);
    toolbar->resize(1400, 34);
    host.show();
    QApplication::processEvents();

    int undoCount = 0;
    int redoCount = 0;
    int closeCount = 0;
    std::optional<cnote::settings::Tool> selectedTool;
    QString committedZoom;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::CommandTriggered, [&](cnote::ui::ToolbarCommand command) {
        if (command == cnote::ui::ToolbarCommand::Undo) {
            ++undoCount;
        } else if (command == cnote::ui::ToolbarCommand::Redo) {
            ++redoCount;
        } else if (command == cnote::ui::ToolbarCommand::Close) {
            ++closeCount;
        }
    });
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ToolSelected, [&](cnote::settings::Tool tool) { selectedTool = tool; });
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ZoomTextCommitted, [&](const QString& text) { committedZoom = text; });

    ClickWidget(*toolbar, toolbar->ControlRect(cnote::ui::ToolbarControl::Undo).center());
    ClickWidget(*toolbar, toolbar->ControlRect(cnote::ui::ToolbarControl::Redo).center());
    ClickWidget(*toolbar, toolbar->ControlRect(cnote::ui::ToolbarControl::Close).center());
    Check(undoCount == 1 && redoCount == 1, "undo/redo clicks emit their command intents");
    Check(closeCount == 1, "close click emits the close command intent");

    ClickWidget(*toolbar, toolbar->ControlRect(cnote::ui::ToolbarControl::DrawTool).center());
    Check(selectedTool.has_value() && *selectedTool == cnote::settings::Tool::Draw, "draw tool click emits ToolSelected(Draw)");
    Check(toolbar->ActiveTool() == cnote::settings::Tool::Draw, "draw tool click updates the widget's active tool");

    // Hover tracking.
    const QPointF drawCenter = toolbar->ControlRect(cnote::ui::ToolbarControl::DrawTool).center();
    SendMouse(*toolbar, QEvent::MouseMove, drawCenter, Qt::NoButton, Qt::NoButton);
    Check(toolbar->HoveredControl() == cnote::ui::ToolbarControl::DrawTool, "hovering the draw tool sets the hovered control");
    SendMouse(*toolbar, QEvent::MouseMove, QPointF(5.0, 5.0), Qt::NoButton, Qt::NoButton);
    Check(toolbar->HoveredControl() != cnote::ui::ToolbarControl::DrawTool, "moving off the draw tool clears the hovered control");

    // Zoom inline edit commits its text.
    toolbar->BeginZoomEdit();
    Check(toolbar->ZoomEditing(), "zoom edit begins");
    for (const auto* text : { "1", "5", "0" }) {
        QKeyEvent key(QEvent::KeyPress, Qt::Key_0, Qt::NoModifier, QString::fromLatin1(text));
        QApplication::sendEvent(toolbar, &key);
    }
    QKeyEvent commit(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(toolbar, &commit);
    Check(!toolbar->ZoomEditing(), "zoom edit commits and closes");
    Check(committedZoom == QStringLiteral("150"), "zoom edit reports the typed value");
}

// A broad chrome refresh re-applies the same text format and palette
// index on every command; those setters used to repaint the whole band for
// state that did not change.
void TestUnchangedToolbarStateDoesNotRepaint() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    struct PaintProbe final : QObject {
        int paints = 0;
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Paint) {
                ++paints;
            }
            return false;
        }
    } probe;
    toolbar->installEventFilter(&probe);
    toolbar->update();
    QApplication::processEvents();
    probe.paints = 0;

    cnote::PageTextStyle style;
    style.fontSize = 24.0f;
    style.bold = true;
    style.underline = true;
    toolbar->SetTextFormatState(style, cnote::TextAlignment::Center, 1U);
    QApplication::processEvents();
    Check(probe.paints > 0, "a changed text-format state repaints the toolbar");
    probe.paints = 0;
    toolbar->SetTextFormatState(style, cnote::TextAlignment::Center, 1U);
    QApplication::processEvents();
    Check(probe.paints == 0, "an unchanged text-format state paints nothing");
    std::printf("TOOLBAR unchanged format: paints=%d\n", probe.paints);
    toolbar->SetTextFormatState(style, cnote::TextAlignment::Right, 1U);
    QApplication::processEvents();
    Check(probe.paints > 0, "a changed alignment repaints the toolbar");

    const std::size_t first = toolbar->Settings().colorIndex;
    const std::size_t other = (first + 1U) % toolbar->Settings().palette.size();
    probe.paints = 0;
    toolbar->SetColorIndex(other);
    QApplication::processEvents();
    Check(probe.paints > 0, "a changed palette colour repaints the toolbar");
    probe.paints = 0;
    toolbar->SetColorIndex(other);
    QApplication::processEvents();
    Check(probe.paints == 0, "an unchanged palette colour paints nothing");
    std::printf("TOOLBAR unchanged colour: paints=%d\n", probe.paints);

    toolbar->removeEventFilter(&probe);
}

void TestPaletteWheelIntents() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1400, 34);
    host.show();
    QApplication::processEvents();

    std::optional<std::size_t> selectedColor;
    std::optional<cnote::settings::Tool> selectedTool;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ColorSelected, [&](std::size_t index) { selectedColor = index; });
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ToolSelected, [&](cnote::settings::Tool tool) { selectedTool = tool; });

    const std::vector<cnote::settings::Tool> displayed = toolbar->PaletteWheelDisplayedTools();
    const std::size_t entryCount = toolbar->Settings().palette.size() + displayed.size();
    Check(displayed.size() == 1U && displayed.front() == cnote::settings::Tool::Draw,
        "wheel entries exclude the zoom-only entry and keep the configured tools");
    Check(entryCount == toolbar->Settings().palette.size() + 1U && entryCount > 1U,
        "wheel entry count is the palette plus displayed tools");

    const QPointF requested(420.0, 320.0);
    const qt::PaletteWheelLayout layout = qt::BuildPaletteWheelLayout(QRectF(0.0, 0.0, 1400.0, 900.0), requested, entryCount, qt::ToolbarHeight(false));

    toolbar->TogglePaletteWheel(requested);
    Check(toolbar->PaletteWheelVisible(), "palette wheel opens");
    QWidget* wheel = host.findChild<QWidget*>(QStringLiteral("cnotePaletteWheel"));
    Check(wheel != nullptr && wheel->isVisible(), "palette wheel overlay is a visible child of the host");

    if (wheel != nullptr) {
        ClickWidget(*wheel, SlicePoint(layout, 3, entryCount));
        Check(selectedColor.has_value() && *selectedColor == 3U, "wheel color slice emits ColorSelected for that index");
        Check(!toolbar->PaletteWheelVisible(), "wheel closes after a color selection");
    }

    toolbar->TogglePaletteWheel(requested);
    wheel = host.findChild<QWidget*>(QStringLiteral("cnotePaletteWheel"));
    if (wheel != nullptr) {
        ClickWidget(*wheel, SlicePoint(layout, toolbar->Settings().palette.size(), entryCount));
        Check(selectedTool.has_value() && *selectedTool == cnote::settings::Tool::Draw, "wheel tool slice emits ToolSelected(Draw)");
        Check(!toolbar->PaletteWheelVisible(), "wheel closes after a tool selection");
    }

    // Clicking outside the wheel closes it and is consumed by the wheel overlay.
    toolbar->TogglePaletteWheel(requested);
    wheel = host.findChild<QWidget*>(QStringLiteral("cnotePaletteWheel"));
    if (wheel != nullptr) {
        const QPointF outside(layout.center.x() + layout.hitOuterRadius + 40.0, layout.center.y());
        SendMouse(*wheel, QEvent::MouseButtonPress, outside, Qt::LeftButton, Qt::LeftButton);
        SendMouse(*wheel, QEvent::MouseButtonRelease, outside, Qt::LeftButton, Qt::NoButton);
        Check(!toolbar->PaletteWheelVisible(), "wheel closes on a click outside the ring");
    }
}

// The no-argument entry resolves the reference anchor itself
// (App::TogglePaletteWheel, ToolbarState.cpp:127-159): centred on the cursor
// when it is inside the window, otherwise 72 DIPs below the toolbar's
// current-colour swatch.  QCursor::setPos is the only way to drive it, and a
// platform may clamp it, so every expectation follows the cursor position read
// back from the host instead of the requested one.
void TestPaletteWheelAnchor() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1400, 34);
    host.show();
    QApplication::processEvents();

    const std::size_t entryCount = toolbar->Settings().palette.size() + toolbar->PaletteWheelDisplayedTools().size();
    const QRectF clientRect(0.0, 0.0, static_cast<qreal>(host.width()), static_cast<qreal>(host.height()));

    // The wheel's hit test is the public way to observe where it was centred:
    // drive a pointer position through the overlay and read the slice it lands on.
    const auto hoverAfterProbe = [&](const QPointF& probe) {
        std::optional<std::size_t> hover;
        if (QWidget* wheel = host.findChild<QWidget*>(QStringLiteral("cnotePaletteWheel")); wheel != nullptr) {
            SendMouse(*wheel, QEvent::MouseMove, probe, Qt::NoButton, Qt::NoButton);
            hover = toolbar->PaletteWheelHoverIndex();
        }
        return hover;
    };

    QCursor::setPos(host.mapToGlobal(QPoint(700, 500)));
    QApplication::processEvents();
    const QPointF cursorInHost(host.mapFromGlobal(QCursor::pos()));
    const bool cursorInside = cursorInHost.x() >= 0.0 && cursorInHost.y() >= 0.0
        && cursorInHost.x() < clientRect.width() && cursorInHost.y() < clientRect.height();
    if (cursorInside) {
        toolbar->TogglePaletteWheel();
        Check(toolbar->PaletteWheelVisible(), "the wheel opens without an explicit anchor");
        const qt::PaletteWheelLayout layout = qt::BuildPaletteWheelLayout(clientRect, cursorInHost, entryCount, qt::ToolbarHeight(false));
        Check(toolbar->PaletteWheelHoverIndex() == qt::PaletteWheelIndexAtPoint(layout, cursorInHost, entryCount),
            "the opened wheel seeds the hover slice under the cursor");
        const QPointF probe(layout.center.x(), layout.center.y() + 62.0);
        const std::optional<std::size_t> expected = qt::PaletteWheelIndexAtPoint(layout, probe, entryCount);
        Check(expected.has_value() && hoverAfterProbe(probe) == expected, "the wheel is centred on the cursor");
        toolbar->HidePaletteWheel();
    }

    // Moving the window off the pointer puts the cursor outside the host client
    // rect, which switches to the reference swatch fallback anchor.
    host.move(host.pos() + QPoint(host.width() + 400, 0));
    QApplication::processEvents();
    QCursor::setPos(QPoint(10, 10));
    QApplication::processEvents();
    const QPointF cursorOutside(host.mapFromGlobal(QCursor::pos()));
    const bool fallbackAnchor = cursorOutside.x() < 0.0 || cursorOutside.y() < 0.0
        || cursorOutside.x() >= clientRect.width() || cursorOutside.y() >= clientRect.height();
    if (fallbackAnchor) {
        const QPointF hostOrigin(toolbar->mapTo(&host, QPoint(0, 0)));
        const QRectF colorRect = toolbar->ControlRect(cnote::ui::ToolbarControl::CurrentColor).translated(hostOrigin);
        const QPointF anchor(colorRect.center().x(), colorRect.bottom() + 72.0);
        toolbar->TogglePaletteWheel();
        Check(toolbar->PaletteWheelVisible(), "the wheel opens with the swatch fallback anchor");
        const qt::PaletteWheelLayout layout = qt::BuildPaletteWheelLayout(clientRect, anchor, entryCount, qt::ToolbarHeight(false));
        const QPointF probe(layout.center.x(), layout.center.y() + 62.0);
        const std::optional<std::size_t> expected = qt::PaletteWheelIndexAtPoint(layout, probe, entryCount);
        Check(expected.has_value() && hoverAfterProbe(probe) == expected, "the fallback anchor sits below the colour swatch");
        toolbar->HidePaletteWheel();
        Check(!toolbar->PaletteWheelHoverIndex().has_value(), "closing the wheel clears the hover slice");
    }
}

// The wheel overlay spans the whole host so an outside click can
// close it, but its own content is only the ring.  Reconfiguring it with the
// same rect/entries (reveal ticks, settings pushes, a repeated colour index)
// must not reposition or repaint it, and local changes (selection, hover) must
// repaint only the wheel's bounds.
void TestPaletteWheelLocalDamage() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    const cnote::settings::Settings settings = BuildSettings();
    toolbar->SetSettings(settings);
    host.show();
    QApplication::processEvents();

    const QPointF centre(700.0, 450.0);
    toolbar->TogglePaletteWheel(centre);
    Check(toolbar->PaletteWheelVisible(), "palette wheel opens for the damage test");
    QWidget* wheel = host.findChild<QWidget*>(QStringLiteral("cnotePaletteWheel"));
    Check(wheel != nullptr, "palette wheel overlay exists");
    if (wheel == nullptr) {
        return;
    }

    // Records every paint region the overlay receives.  The overlay spans the
    // whole host, so a sibling repaint under it also repaints the strip it
    // covers; that composition is not the wheel's own damage.
    struct WheelWatcher final : QObject {
        int geometryEvents = 0;
        std::vector<QRect> regionRects {};
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Paint) {
                for (const QRect& rect : static_cast<QPaintEvent*>(event)->region().rects()) {
                    regionRects.push_back(rect);
                }
            } else if (event->type() == QEvent::Move || event->type() == QEvent::Resize) {
                ++geometryEvents;
            }
            return false;
        }
        void Reset() {
            geometryEvents = 0;
            regionRects.clear();
        }
    } watcher;
    wheel->installEventFilter(&watcher);
    // Let the open animation and the seeded hover settle before counting.
    WaitFor([]() { return false; }, 500);
    watcher.Reset();

    // Same wheel configuration: unrelated settings, a repeated colour index
    // and a frame-thickness change all re-enter PositionOverlays/SetEntries.
    // The overlay itself must not dirty its full rect or set geometry.
    cnote::settings::Settings same = settings;
    same.drawBrushSize = settings.drawBrushSize + 3.0f;
    toolbar->SetSettings(same);
    toolbar->SetColorIndex(settings.colorIndex);
    toolbar->SetFrameThicknessX(2.0);
    QApplication::processEvents();

    const std::size_t entries = settings.palette.size() + toolbar->PaletteWheelDisplayedTools().size();
    const qt::PaletteWheelLayout layout = qt::BuildPaletteWheelLayout(
        QRectF(wheel->rect()), centre, entries, qt::ToolbarHeight(false));
    // The wheel plus its widest hover lift, shadow and selection tab.
    const qreal reach = layout.outerRadius + 130.0;
    const QRectF wheelBounds(layout.center.x() - reach, layout.center.y() - reach, reach * 2.0, reach * 2.0);
    const auto insideAny = [](const QRect& rect, const QRectF& first, const QRect& second) {
        return first.contains(QRectF(rect)) || second.contains(rect);
    };
    const auto fullOverlayPaints = [&]() {
        return std::count_if(watcher.regionRects.begin(), watcher.regionRects.end(),
            [wheel](const QRect& rect) { return rect == wheel->rect(); });
    };
    const QRect toolbarBand = toolbar->geometry().translated(-wheel->geometry().topLeft());
    Check(fullOverlayPaints() == 0, "unchanged wheel configuration never dirties the full overlay");
    Check(std::all_of(watcher.regionRects.begin(), watcher.regionRects.end(),
              [&](const QRect& rect) { return toolbarBand.contains(rect); }),
        "unchanged wheel configuration repaints only the band it sits over");
    Check(watcher.geometryEvents == 0, "unchanged wheel configuration sets no geometry");

    // The toolbar reveal moves the band and calls PositionOverlays every tick
    // while the wheel's own rect stays put.
    watcher.Reset();
    toolbar->SetAutoHideEnabled(true);
    toolbar->SetRevealed(true);
    Check(WaitFor([&]() { return toolbar->RevealProgress() >= 0.999; }, 2000),
        "reveal completes with the wheel open");
    QApplication::processEvents();
    Check(toolbar->PaletteWheelVisible(), "the reveal leaves the wheel open");
    Check(fullOverlayPaints() == 0, "reveal ticks never dirty the full wheel overlay");
    Check(std::all_of(watcher.regionRects.begin(), watcher.regionRects.end(),
              [&](const QRect& rect) { return toolbarBand.contains(rect); }),
        "reveal ticks repaint only the band sliding under the wheel");
    Check(watcher.geometryEvents == 0, "reveal ticks do not reposition the wheel");

    const auto bounded = [&](const char* what) {
        const bool wheelDamage = std::any_of(watcher.regionRects.begin(), watcher.regionRects.end(),
            [&](const QRect& rect) { return wheelBounds.contains(QRectF(rect)); });
        Check(wheelDamage, std::string(what) + " repaints the wheel");
        Check(fullOverlayPaints() == 0, std::string(what) + " never dirties the full overlay");
        bool attributed = !watcher.regionRects.empty();
        for (const QRect& rect : watcher.regionRects) {
            if (!insideAny(rect, wheelBounds, toolbarBand)) {
                attributed = false;
            }
        }
        Check(attributed, std::string(what) + " stays inside the wheel bounds");
    };

    // A colour selection is a wheel-local change.
    watcher.Reset();
    const std::size_t other = (settings.colorIndex + 1U) % settings.palette.size();
    toolbar->SetColorIndex(other);
    QApplication::processEvents();
    bounded("a colour selection");

    // Hover is the pre-existing local path; it must stay bounded too.
    watcher.Reset();
    SendMouse(*wheel, QEvent::MouseMove, SlicePoint(layout, 1U, entries), Qt::NoButton, Qt::NoButton);
    QApplication::processEvents();
    bounded("hover");

    // A real host resize does move and repaint the overlay.
    watcher.Reset();
    host.resize(1100, 900);
    QApplication::processEvents();
    Check(watcher.geometryEvents > 0, "a host resize repositions the wheel");
    Check(wheel->geometry() == QRect(0, 0, host.width(), host.height()),
        "the wheel follows the new host client rect");
    Check(fullOverlayPaints() > 0, "a host resize repaints the whole overlay");

    toolbar->HidePaletteWheel();
    wheel->removeEventFilter(&watcher);
}

void TestPopupPlacementAndClamping() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    const QRect hostRect(0, 0, 1000, 700);
    const QPointF anchors[] {
        QPointF(500.0, 200.0),
        QPointF(2.0, 2.0),
        QPointF(998.0, 698.0),
        QPointF(4.0, 690.0),
        QPointF(996.0, 6.0),
    };
    for (const QPointF& anchor : anchors) {
        toolbar->ShowQuickSizePopup(cnote::settings::Tool::Draw, anchor);
        Check(toolbar->QuickSizePopupVisible(), "quick-size popup opens");
        const QRect bounds = toolbar->QuickSizePopupBounds();
        Check(hostRect.contains(bounds), "quick-size popup stays inside the window");
        Check(std::abs(toolbar->QuickSizeValue() - 5.0f) < 0.001f, "quick-size popup shows the draw brush size");

        // The reference preview extent for a 5 px draw brush at page scale 1 is
        // ceil(max(1.25, 5/2.15)) + 2 == 5 logical pixels.
        const qt::QuickSizePopupLayout want = qt::BuildQuickSizePopupLayout(
            QRectF(0.0, qt::ReservedToolbarHeight(false, false), 1000.0, 700.0 - qt::ReservedToolbarHeight(false, false)),
            anchor,
            5.0);
        const QRect wantBounds = qt::QuickSizePopupBounds(want).toAlignedRect();
        Check(toolbar->QuickSizePopupBounds() == wantBounds, "quick-size popup geometry matches LayoutQt");
        Check(hostRect.contains(wantBounds), "quick-size panel (LayoutQt) stays inside the window");
        toolbar->HideQuickSizePopup();
    }

    // Text-format popup clamping, above/below the edit rect and with the font
    // menu open, using the reference canvas rectangle.
    toolbar->SetTextFormatAvailable(true);
    cnote::PageTextStyle style;
    style.fontSize = 24.0f;
    style.bold = true;
    toolbar->SetTextFormatState(style, cnote::TextAlignment::Center, 1U);
    const QRectF canvasRect(0.0, 34.0, 1000.0, 666.0);
    const QRectF editRects[] {
        QRectF(400.0, 300.0, 200.0, 80.0),
        QRectF(20.0, 60.0, 160.0, 60.0),
        QRectF(820.0, 640.0, 160.0, 60.0),
    };
    for (const QRectF& editRect : editRects) {
        toolbar->ShowTextFormatPopup(editRect);
        Check(toolbar->TextFormatPopupVisible(), "text-format popup opens");
        Check(hostRect.contains(toolbar->TextFormatPopupBounds()), "text-format popup stays inside the window");
        const qt::TextFormatPopupLayout want = qt::BuildTextFormatPopupLayout(canvasRect, editRect, false, false);
        Check(hostRect.contains(want.panelRect.toAlignedRect()), "text-format panel (LayoutQt) stays inside the window");
        Check(want.panelRect.top() - 3.0 >= canvasRect.top() - 0.001 || want.panelRect.bottom() + 3.0 <= canvasRect.bottom() + 0.001,
            "text-format panel is clamped vertically into the canvas");
        toolbar->HideTextFormatPopup();
    }
}

void TestOverlayExclusivity() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    toolbar->SetTextFormatAvailable(true);
    toolbar->ShowTextFormatPopup(QRectF(400.0, 300.0, 160.0, 50.0));
    Check(toolbar->TextFormatPopupVisible(), "text-format popup opens");
    Check(toolbar->ActiveOverlay() == cnote::ui::OverlayId::TextFormat, "text format is the active overlay");

    // Opening the brush popup must retire the text popup, not stack them.
    toolbar->ShowQuickSizePopup(cnote::settings::Tool::Draw, QPointF(400.0, 300.0));
    Check(toolbar->QuickSizePopupVisible(), "quick-size popup opens over the text popup");
    Check(!toolbar->TextFormatPopupVisible(), "opening quick-size closes the text-format popup");
    Check(toolbar->ActiveOverlay() == cnote::ui::OverlayId::QuickSize, "quick size is the only active overlay");

    toolbar->TogglePaletteMenu();
    Check(toolbar->PaletteMenuVisible() && !toolbar->QuickSizePopupVisible(), "palette menu replaces the brush popup");
    Check(toolbar->ActiveOverlay() == cnote::ui::OverlayId::PaletteMenu, "palette menu is the active overlay");

    toolbar->TogglePaletteWheel(QPointF(420.0, 320.0));
    Check(toolbar->PaletteWheelVisible() && !toolbar->PaletteMenuVisible(), "palette wheel replaces the palette menu");
    Check(toolbar->ActiveOverlay() == cnote::ui::OverlayId::PaletteWheel, "palette wheel is the active overlay");

    toolbar->TogglePaletteWheel(QPointF(420.0, 320.0));
    Check(!toolbar->AnyOverlayVisible(), "toggling the wheel again closes it");
    Check(toolbar->ActiveOverlay() == cnote::ui::OverlayId::None, "no overlay remains active");

    // Tool-owned popups do not survive a switch to a tool that cannot use them.
    toolbar->SetActiveTool(cnote::settings::Tool::Draw);
    toolbar->ShowQuickSizePopup(cnote::settings::Tool::Draw, QPointF(400.0, 300.0));
    Check(toolbar->QuickSizePopupVisible(), "quick-size opens for the draw tool");
    toolbar->SetActiveTool(cnote::settings::Tool::Select);
    Check(!toolbar->QuickSizePopupVisible(), "switching to select closes the brush popup");

    toolbar->SetActiveTool(cnote::settings::Tool::Text);
    toolbar->ShowTextFormatPopup(QRectF(400.0, 300.0, 160.0, 50.0));
    Check(toolbar->TextFormatPopupVisible(), "text format opens for the text tool");
    toolbar->SetActiveTool(cnote::settings::Tool::Latex);
    Check(!toolbar->TextFormatPopupVisible(), "switching to latex closes the text-format popup");

    // Palette overlays are global, not owned by the active tool.
    toolbar->TogglePaletteMenu();
    toolbar->SetActiveTool(cnote::settings::Tool::Draw);
    Check(toolbar->PaletteMenuVisible(), "the palette menu survives a tool switch");
    toolbar->HidePaletteMenu();
}

void TestQuickSizeHideClearsDrag() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    const QPointF anchor(400.0, 320.0);
    toolbar->ShowQuickSizePopup(cnote::settings::Tool::Draw, anchor);
    Check(toolbar->QuickSizePopupVisible(), "quick-size opens before the drag-reset check");
    QWidget* popup = host.findChild<QWidget*>(QStringLiteral("cnoteQuickSizePopup"));
    Check(popup != nullptr, "quick-size popup widget exists");
    if (popup == nullptr) {
        return;
    }

    const qt::QuickSizePopupLayout layout = qt::BuildQuickSizePopupLayout(
        toolbar->HostCanvasRect(), anchor, 5);
    const QRectF track = qt::ToolbarBrushTrackRect(layout.sliderRect).translated(-QPointF(popup->geometry().topLeft()));
    float committedSize = -1.0f;
    int commits = 0;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::BrushSizeCommitted,
        [&](cnote::settings::Tool, float size) {
            committedSize = size;
            ++commits;
        });
    SendMouse(*popup, QEvent::MouseButtonPress, track.center(), Qt::LeftButton, Qt::LeftButton);
    Check(toolbar->QuickSizeSliderDragging(), "pressing the slider starts a drag");
    const float draggedSize = toolbar->QuickSizeValue();
    Check(commits == 0, "pressing the slider writes nothing");

    // Hiding the popup mid-drag must not leave the auto-hide guard (or the
    // active-thumb paint) latched, and must persist the held live value.
    toolbar->HideQuickSizePopup();
    Check(!toolbar->QuickSizePopupVisible(), "quick-size hides mid-drag");
    Check(!toolbar->QuickSizeSliderDragging(), "hiding quick-size clears the slider drag");
    Check(commits == 1 && std::abs(committedSize - draggedSize) < 0.001f,
        "hiding mid-drag commits the held quick-size value once");
    SendMouse(*popup, QEvent::MouseButtonRelease, track.center(), Qt::LeftButton, Qt::NoButton);
    Check(commits == 1, "a release after the hide does not commit again");
}

void TestQuickSizeEditCommits() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    const QPointF anchor(400.0, 320.0);
    toolbar->ShowQuickSizePopup(cnote::settings::Tool::Draw, anchor);
    QWidget* popup = host.findChild<QWidget*>(QStringLiteral("cnoteQuickSizePopup"));
    Check(popup != nullptr, "quick-size edit: popup widget exists");
    if (popup == nullptr) {
        return;
    }
    const qt::QuickSizePopupLayout layout = qt::BuildQuickSizePopupLayout(
        toolbar->HostCanvasRect(), anchor, 5);
    const QRectF valueRect = layout.valueRect.translated(-QPointF(popup->geometry().topLeft()));
    float committedSize = -1.0f;
    int commits = 0;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::BrushSizeCommitted,
        [&](cnote::settings::Tool, float size) {
            committedSize = size;
            ++commits;
        });

    SendMouse(*popup, QEvent::MouseButtonPress, valueRect.center(), Qt::LeftButton, Qt::LeftButton);
    SendMouse(*popup, QEvent::MouseButtonRelease, valueRect.center(), Qt::LeftButton, Qt::NoButton);
    QKeyEvent digit(QEvent::KeyPress, Qt::Key_7, Qt::NoModifier, QStringLiteral("7"));
    QApplication::sendEvent(popup, &digit);
    Check(commits == 0, "typing in the quick-size value editor writes nothing");
    QKeyEvent commit(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(popup, &commit);
    Check(commits == 1 && std::abs(committedSize - 7.0f) < 0.001f,
        "ending the quick-size edit commits the typed size once");
    toolbar->HideQuickSizePopup();
    Check(commits == 1, "hiding after a committed edit does not commit again");
}

// The eraser erases a disc, so its preview above the popup is the eraser
// cursor's white disc: the centre is white, the corners of its bounding
// square are not.
void TestQuickSizeEraserPreviewIsRound() {
    QWidget host;
    host.resize(1000, 700);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1000, 34);
    host.show();
    QApplication::processEvents();

    const QPointF anchor(500.0, 400.0);
    toolbar->ShowQuickSizePopup(cnote::settings::Tool::Erase, anchor);
    QWidget* popup = host.findChild<QWidget*>(QStringLiteral("cnoteQuickSizePopup"));
    Check(popup != nullptr, "eraser preview: popup widget exists");
    if (popup == nullptr) {
        return;
    }
    const qreal diameter = 7.0 * 4.0 * 2.0;  // max(3.5, eraseBrushSize * 4) * 2
    const qt::QuickSizePopupLayout layout = qt::BuildQuickSizePopupLayout(
        toolbar->HostCanvasRect(), anchor, std::ceil(diameter) + 2.0);
    const QPointF center = layout.previewRect.center() - QPointF(popup->geometry().topLeft());
    const QImage painted = popup->grab().toImage();
    const auto pixel = [&painted](const QPointF& point) {
        return painted.pixelColor((point * painted.devicePixelRatio()).toPoint());
    };
    const qreal reach = (diameter * 0.5) - 2.0;
    Check(pixel(center) == QColor(Qt::white), "eraser preview: the disc is white");
    Check(pixel(center + QPointF(reach, reach)) != QColor(Qt::white)
            && pixel(center - QPointF(reach, reach)) != QColor(Qt::white),
        "eraser preview: the bounding square's corners stay outside the disc");
    Check(pixel(center + QPointF(reach, 0.0)) == QColor(Qt::white), "eraser preview: the disc reaches its radius");
    toolbar->HideQuickSizePopup();
}

void TestInlineEditFocusLoss() {
    QWidget host;
    host.resize(1200, 800);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->SetZoomLabel(QStringLiteral("1"));
    toolbar->resize(1200, 34);
    host.show();
    QApplication::processEvents();

    QString committedZoom;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ZoomTextCommitted,
        [&](const QString& text) { committedZoom = text; });
    toolbar->BeginZoomEdit();
    for (const auto* text : { "5", "0" }) {
        QKeyEvent key(QEvent::KeyPress, Qt::Key_0, Qt::NoModifier, QString::fromLatin1(text));
        QApplication::sendEvent(toolbar, &key);
    }
    SendFocusOut(*toolbar);
    Check(!toolbar->ZoomEditing(), "focus loss closes the zoom editor");
    Check(committedZoom == QStringLiteral("150"), "focus loss commits the typed zoom value");

    toolbar->BeginZoomEdit();
    toolbar->CloseOverlays();
    Check(!toolbar->ZoomEditing(), "closing the overlays cancels the zoom editor");
    Check(committedZoom == QStringLiteral("150"), "cancel does not emit another zoom commit");

    cnote::ui::SidebarWidget sidebar(&host);
    cnote::Document document = BuildDocument(5);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    std::optional<std::size_t> jumpedPage;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::PageJumpRequested,
        [&](std::size_t page) { jumpedPage = page; });
    sidebar.BeginPageJumpEdit();
    Check(sidebar.PageJumpEditing(), "page jump edit begins");
    {
        QKeyEvent clear(QEvent::KeyPress, Qt::Key_Backspace, Qt::NoModifier);
        QApplication::sendEvent(&sidebar, &clear);
        QKeyEvent digit(QEvent::KeyPress, Qt::Key_3, Qt::NoModifier, QStringLiteral("3"));
        QApplication::sendEvent(&sidebar, &digit);
    }
    SendFocusOut(sidebar);
    Check(!sidebar.PageJumpEditing(), "focus loss closes the page jump editor");
    Check(jumpedPage.has_value() && *jumpedPage == 2U, "focus loss commits the typed page number");

    sidebar.BeginPageJumpEdit();
    sidebar.SetOpen(false);
    Check(!sidebar.PageJumpEditing(), "closing the sidebar cancels the page jump editor");
}

void TestSidebarListAndNavigation() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    const cnote::Document document = BuildDocument(12);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();

    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar slide animation completes within the bound");
    Check(sidebar.IsOpen(), "sidebar reports open");
    Check(sidebar.PageCount() == 12U, "sidebar reports the document page count");
    Check(sidebar.geometry().width() == 176, "sidebar is 176 logical pixels wide");
    Check(sidebar.geometry().x() == 0 && sidebar.geometry().y() == 34, "open sidebar sits at the window's left edge below the toolbar");

    const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
    Check(!content.isEmpty(), "sidebar content band exists above the header");
    Check(sidebar.HeaderLayout().headerRect.toAlignedRect().bottom() <= sidebar.geometry().height(),
        "sidebar header is inside the widget");

    for (std::size_t index = 0; index < sidebar.PageCount(); ++index) {
        Check(sidebar.PageItemRect(index).has_value(), "page item rect exists for page " + std::to_string(index));
    }

    const std::size_t visibleBefore = sidebar.VisibleThumbnailCount();
    Check(visibleBefore >= 1U, "at least one thumbnail is visible");

    const QPixmap grabbed = sidebar.grab();
    Check(!grabbed.isNull(), "sidebar paints offscreen");
    Check(WaitFor([&]() { return sidebar.RenderedThumbnailCount() >= visibleBefore; }, 3000),
        "every visible page composes a thumbnail outside paint");
    Check(sidebar.HasThumbnail(0), "first page has a composed thumbnail");

    // Page navigation intent from a click on a visible item.
    std::optional<std::size_t> activated;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::PageActivated, [&](std::size_t index) { activated = index; });
    std::optional<std::size_t> firstVisible;
    for (std::size_t index = 0; index < sidebar.PageCount(); ++index) {
        const std::optional<QRect> item = sidebar.PageItemRect(index);
        if (item.has_value() && item->bottom() >= content.top() && item->top() <= content.bottom()) {
            firstVisible = index;
            break;
        }
    }
    Check(firstVisible.has_value(), "a page item is inside the content band");
    if (firstVisible.has_value()) {
        const QRect item = *sidebar.PageItemRect(*firstVisible);
        ClickWidget(sidebar, QPointF(item.center()));
        Check(activated.has_value() && *activated == *firstVisible, "clicking a page item emits PageActivated for that page");
    }

    // Header intents.
    int addCount = 0;
    int settingsCount = 0;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::AddPageRequested, [&]() { ++addCount; });
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::NewPageSettingsRequested, [&]() { ++settingsCount; });
    ClickWidget(sidebar, QPointF(sidebar.HeaderLayout().addPageRect.center()));
    ClickWidget(sidebar, QPointF(sidebar.HeaderLayout().newPageSettingsRect.center()));
    Check(addCount == 1, "add-page header click emits AddPageRequested");
    Check(settingsCount == 1, "new-page-settings header click emits NewPageSettingsRequested");

    // Current-page reveal scrolls the list so the highlighted page is visible.
    sidebar.SetScrollY(0);
    sidebar.SetCurrentPage(11);
    Check(WaitFor([&]() { return sidebar.ScrollY() > 0; }, 1000), "selecting an offscreen page scrolls the sidebar (90 ms animation)");
    const auto currentVisible = [&]() {
        const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
        const std::optional<QRect> item = sidebar.PageItemRect(11);
        return item.has_value() && item->bottom() >= content.top() && item->top() <= content.bottom();
    };
    Check(WaitFor(currentVisible, 1000), "the current page is visible after the scroll animation completes");
}

void TestSidebarWheelIsolation() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    const cnote::Document document = BuildDocument(12);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar open before wheel test");

    QWidget canvasProbe(&host);
    canvasProbe.setGeometry(176, 34, 1200, 800);
    canvasProbe.show();

    int scrollSignals = 0;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::ScrollChanged, [&](int) { ++scrollSignals; });

    // A wheel over the sidebar scrolls the sidebar locally and never reaches the
    // canvas sibling.
    class WheelCounter : public QObject {
    public:
        int count = 0;
    protected:
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Wheel) {
                ++count;
                return true;
            }
            return false;
        }
    };
    WheelCounter counter;
    canvasProbe.installEventFilter(&counter);

    const int scrollBefore = sidebar.ScrollY();
    SendWheel(sidebar, QPointF(88.0, 400.0), -120);
    Check(counter.count == 0, "a wheel over the sidebar does not reach the canvas sibling");
    Check(scrollSignals >= 1, "sidebar-local wheel emits ScrollChanged");
    Check(sidebar.ScrollY() > scrollBefore, "sidebar-local wheel scrolls the sidebar list");
    std::printf("INFO  sidebar wheel scrollY %d -> %d\n", scrollBefore, sidebar.ScrollY());

    const int scrollAfter = sidebar.ScrollY();
    SendWheel(canvasProbe, QPointF(400.0, 400.0), -120);
    Check(counter.count == 1, "a wheel over the canvas reaches the canvas");
    Check(sidebar.ScrollY() == scrollAfter, "canvas wheel does not move the sidebar list");

    // The list clamps at the bottom.
    sidebar.ScrollByPixels(100000);
    Check(sidebar.ScrollY() == sidebar.MaxScroll(), "sidebar scroll clamps at MaxScroll");
    sidebar.ScrollByPixels(-100000);
    Check(sidebar.ScrollY() == 0, "sidebar scroll clamps at zero");
}

void TestSidebarEnsureVisibleFromScrolled() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    const cnote::Document document = BuildDocument(12);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar open before ensure-visible test");
    Check(sidebar.MaxScroll() > 0, "a 12-page document scrolls");

    const auto itemFullyVisible = [&](std::size_t index) {
        const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
        const std::optional<QRect> item = sidebar.PageItemRect(index);
        return item.has_value() && item->top() >= content.top() && item->bottom() <= content.bottom();
    };

    // Scroll to the bottom, then select a page that is already fully visible.
    // The old math compared widget-space item rect against scroll-space band
    // edges and jumped back toward the top; nothing should move here.
    sidebar.SetScrollY(sidebar.MaxScroll());
    QApplication::processEvents();
    Check(itemFullyVisible(10) || itemFullyVisible(11), "bottom pages are visible at max scroll");
    const int parked = sidebar.ScrollY();
    sidebar.SetCurrentPage(10);
    // Give a wrong ensure-visible request time to animate; the correct code
    // never starts one because the page is already inside the band.
    WaitFor([&]() { return false; }, 250);
    Check(sidebar.ScrollY() == parked, "selecting an already-visible page does not move the list");
    Check(itemFullyVisible(10), "the selected page stays fully visible");

    // A page below the fold lands at the bottom edge of the content band, not
    // scrollY_ pixels short of it.
    sidebar.SetScrollY(sidebar.MaxScroll() / 2);
    QApplication::processEvents();
    const int halfScroll = sidebar.ScrollY();
    sidebar.SetCurrentPage(11);
    Check(WaitFor([&]() {
        const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
        const std::optional<QRect> item = sidebar.PageItemRect(11);
        return item.has_value() && item->bottom() <= content.bottom();
    }, 1000), "selecting a page below the fold scrolls it into view");
    Check(sidebar.ScrollY() > halfScroll, "the list scrolled down for the new page");
    {
        const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
        const std::optional<QRect> item = sidebar.PageItemRect(11);
        Check(item.has_value() && item->bottom() <= content.bottom() + 1,
              "the revealed page sits inside the band, not past it");
    }

    // Symmetric case: a page above the fold lands at the top edge.
    sidebar.SetCurrentPage(0);
    Check(WaitFor([&]() {
        const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
        const std::optional<QRect> item = sidebar.PageItemRect(0);
        return item.has_value() && item->top() >= content.top() - 1;
    }, 1000), "selecting a page above the fold scrolls it to the top edge");
}

void TestSidebarSlideState() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    cnote::Document document = BuildDocument(6);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    host.show();
    QApplication::processEvents();

    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Closed, "sidebar starts closed");
    Check(!sidebar.IsOpen() && !sidebar.SidebarVisible(), "closed sidebar reports no open intent and is invisible");

    sidebar.SetOpen(true);
    Check(sidebar.IsOpen(), "open intent is visible immediately while the slide runs");
    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Opening, "opening is the transient slide state");
    Check(std::abs(sidebar.SlideTarget() - 1.0) <= 0.001, "opening targets the fully open slide");
    Check(sidebar.SidebarVisible(), "the opening sidebar is visible while it slides in");
    Check(WaitFor([&]() { return sidebar.State() == cnote::ui::SidebarWidget::SlideState::Open; }, 3000),
        "the slide settles in the Open state");

    sidebar.SetOpen(false);
    Check(!sidebar.IsOpen(), "closing clears the open intent");
    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Closing, "closing is the transient slide state");
    Check(std::abs(sidebar.SlideTarget()) <= 0.001, "closing targets the fully closed slide");
    Check(sidebar.SidebarVisible(), "the closing sidebar stays visible while it slides out");
    Check(WaitFor([&]() { return sidebar.State() == cnote::ui::SidebarWidget::SlideState::Closed; }, 3000),
        "the slide settles in the Closed state");
    Check(!sidebar.SidebarVisible(), "the closed sidebar paints nothing");
}

void TestSidebarThumbnailCacheInvalidation(bool background) {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    sidebar.SetBackgroundRendering(background);
    cnote::Document document = BuildDocument(3);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before thumbnail test");

    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000),
        "first page thumbnail is composed outside paint");
    Check(sidebar.RenderedThumbnailCount() > 0U, "the thumbnail cache is populated");

    // Insert/remove keep the Document object (and its address) but change the
    // page slots; SetDocument and NotifyDocumentChanged must drop the cache.
    document.InsertPage(0, cnote::Page {});
    sidebar.SetDocument(&document, nullptr);
    Check(sidebar.RenderedThumbnailCount() == 0U, "SetDocument invalidates thumbnails on page-count change");
    Check(!sidebar.HasThumbnail(0), "no stale thumbnail survives a page insert");

    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the shifted page re-renders its thumbnail");

    document.RemovePage(0);
    sidebar.NotifyDocumentChanged();
    Check(sidebar.RenderedThumbnailCount() == 0U, "NotifyDocumentChanged invalidates thumbnails on page removal");
    Check(!sidebar.HasThumbnail(0), "no stale thumbnail survives a page removal");
}

void TestSidebarThumbnailRenderingIsDeferred(bool background) {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    sidebar.SetBackgroundRendering(background);
    cnote::Document document = BuildDocument(6);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    host.show();
    QApplication::processEvents();

    sidebar.SetOpen(true);
    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Opening, "opening starts on the transient slide state");
    // grab() paints synchronously without advancing the animation, so these
    // are genuine opening frames.
    bool paintedOpeningFrame = false;
    for (int frame = 0; frame < 5; ++frame) {
        const QPixmap openingFrame = sidebar.grab();
        paintedOpeningFrame = paintedOpeningFrame || !openingFrame.isNull();
        Check(sidebar.ThumbnailRenderCount() == 0U, "an opening paint frame composes no thumbnail");
    }
    Check(paintedOpeningFrame, "the opening frames painted");
    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Opening,
        "painting frames does not advance the slide");
    bool renderedWhileOpening = false;
    QElapsedTimer slideTimer;
    slideTimer.start();
    while (sidebar.State() == cnote::ui::SidebarWidget::SlideState::Opening && slideTimer.elapsed() < 3000) {
        // A render may only land once the slide has settled; if one is seen
        // while the transient state is still current, the paint gate leaked.
        if (sidebar.ThumbnailRenderCount() > 0U) {
            renderedWhileOpening = true;
            break;
        }
        static_cast<void>(sidebar.grab());  // one visible animation frame
        QApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    Check(sidebar.State() == cnote::ui::SidebarWidget::SlideState::Open, "the slide settles open");
    Check(!renderedWhileOpening, "opening animation frames compose no thumbnails");
    Check(WaitFor([&]() { return sidebar.ThumbnailRenderCount() > 0U; }, 3000),
        "visible thumbnails compose after the slide, outside paint");
    Check(WaitForThumbnailQuiet(sidebar), "the visible thumbnail pass settles before the warm reopen");
    const std::uint64_t warmCount = sidebar.ThumbnailRenderCount();

    sidebar.SetOpen(false);
    Check(WaitFor([&]() { return sidebar.State() == cnote::ui::SidebarWidget::SlideState::Closed; }, 3000),
        "the sidebar closes");
    sidebar.SetOpen(true);
    Check(WaitFor([&]() { return sidebar.State() == cnote::ui::SidebarWidget::SlideState::Open; }, 3000),
        "the sidebar opens again");
    static_cast<void>(sidebar.grab());
    QApplication::processEvents(QEventLoop::AllEvents, 20);
    Check(sidebar.ThumbnailRenderCount() == warmCount, "a warm reopen reuses cached thumbnails");
}

void TestSidebarThumbnailKeyIgnoresText(bool background) {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    sidebar.SetBackgroundRendering(background);
    cnote::Document document = BuildDocument(3);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before the thumbnail-key test");
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the first thumbnail is ready");

    const std::uint64_t before = sidebar.ThumbnailRenderCount();
    cnote::PageText text;
    text.id = 1;
    text.content = u"not painted by thumbnails";
    document.PageAt(0).texts.push_back(std::move(text));
    document.TouchPage(0);
    sidebar.NotifyDocumentChanged();
    static_cast<void>(sidebar.grab());
    Check(sidebar.HasThumbnail(0), "a text-only commit keeps the existing thumbnail");
    Check(sidebar.ThumbnailRenderCount() == before, "a text-only commit does not re-rasterize the thumbnail");

    document.PageAt(0).strokes.front().points.front().x += 5.0f;
    document.TouchPage(0);
    sidebar.NotifyDocumentChanged();
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.ThumbnailRenderCount() > before; }, 3000),
        "a stroke commit re-rasterizes the thumbnail");
}

void TestSidebarThumbnailDiscardsMidGestureRender(bool background) {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    sidebar.SetBackgroundRendering(background);
    cnote::Document document = BuildDocument(3);
    std::uint64_t transient = 0;
    sidebar.SetTransientGenerationProvider([&transient]() { return transient; });
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before the gesture test");
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the first thumbnail is ready");

    const QRect item = *sidebar.PageItemRect(0);
    const auto thumbnailImage = [&]() {
        const QImage full = sidebar.grab().toImage();
        return full.copy(QRect(item.left(), item.top(), item.width(),
            item.height() - static_cast<int>(sidebar.Metrics().labelHeight)));
    };
    const QImage reference = thumbnailImage();
    const cnote::Page before = document.PageAt(0);

    // Drop the cache without changing page 0's layout or content, then mutate
    // page 0 in place as a move gesture does: no page-epoch bump, only the
    // session transient revision moves.
    document.InsertPage(document.PageCount(), cnote::Page {});
    sidebar.SetDocument(&document, nullptr);
    for (cnote::Stroke& stroke : document.PageAt(0).strokes) {
        for (cnote::Vec2& point : stroke.points) {
            point.x += 40.0f;
        }
    }
    ++transient;
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "a mid-gesture miss composes");
    const QImage midGesture = thumbnailImage();
    Check(midGesture != reference, "the mid-gesture thumbnail depicts the in-place edit");

    // Cancel restores the page without bumping its epoch, exactly like
    // QtDocumentController::CancelPageGesture; only the transient revision
    // moves, so the epoch fast path must not serve the mid-gesture raster.
    document.PageAt(0) = before;
    ++transient;
    const std::uint64_t renders = sidebar.ThumbnailRenderCount();
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() {
        return sidebar.ThumbnailRenderCount() > renders && sidebar.HasThumbnail(0);
    }, 3000), "cancelling a gesture recomposes the restored page");
    Check(thumbnailImage() == reference, "the thumbnail matches the restored page after cancel");
}

void TestSidebarCommitRepaintsOnlyChangedItems() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    cnote::Document document = BuildDocument(8);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before the repaint test");
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the first thumbnail is ready");
    Check(WaitForThumbnailQuiet(sidebar), "the visible thumbnail pass settles before the commit");

    PaintRegionWatcher watcher;
    sidebar.installEventFilter(&watcher);
    QApplication::processEvents();  // drain any paint queued before the commit

    cnote::PageText text;
    text.id = 1;
    text.content = u"text-only commit";
    document.PageAt(0).texts.push_back(std::move(text));
    document.TouchPage(0);
    watcher.lastRegion = QRect();
    sidebar.NotifyDocumentChanged();
    QApplication::processEvents();

    const QRect changedItem = *sidebar.PageItemRect(0);
    Check(!watcher.lastRegion.isNull(), "the commit paints");
    Check(changedItem.contains(watcher.lastRegion),
        "a one-page commit repaints only that page's item (painted "
            + std::to_string(watcher.lastRegion.width()) + "x"
            + std::to_string(watcher.lastRegion.height()) + ")");
    sidebar.removeEventFilter(&watcher);
}

void TestSidebarThumbnailCacheBudget(bool background) {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    sidebar.SetBackgroundRendering(background);
    cnote::Document document = BuildDocument(80);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before the cache-budget test");

    const auto thumbnailImage = [&](std::size_t index) {
        const QRect item = *sidebar.PageItemRect(index);
        const QImage full = sidebar.grab().toImage();
        return full.copy(QRect(item.left(), item.top(), item.width(),
            item.height() - static_cast<int>(sidebar.Metrics().labelHeight)));
    };

    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the first page thumbnail is ready");
    const QImage firstImage = thumbnailImage(0);

    const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
    const int contentPadding = static_cast<int>(sidebar.Metrics().contentPadding);
    for (std::size_t index = 0; index < sidebar.PageCount(); ++index) {
        const int offset = sidebar.PageItemRect(index)->top() - content.top() - contentPadding + sidebar.ScrollY();
        sidebar.SetScrollY(offset);
        static_cast<void>(sidebar.grab());
        Check(WaitFor([&]() { return sidebar.HasThumbnail(index); }, 3000),
            "page " + std::to_string(index) + " composes its thumbnail");
    }

    Check(sidebar.ThumbnailCacheBytes() <= cnote::ui::SidebarWidget::kThumbnailCacheBudgetBytes,
        "the thumbnail cache stays inside its byte budget");
    const QRect firstItem = *sidebar.PageItemRect(0);
    const std::size_t bytesPerThumbnail = static_cast<std::size_t>(firstItem.width())
        * static_cast<std::size_t>(firstItem.height() - static_cast<int>(sidebar.Metrics().labelHeight)) * 4U;
    Check(sidebar.ThumbnailCacheBytes() == sidebar.RenderedThumbnailCount() * bytesPerThumbnail,
        "the cache accounts exactly the retained thumbnail bytes");
    Check(sidebar.RenderedThumbnailCount() < sidebar.PageCount(), "visited thumbnails are evicted, not retained forever");
    Check(sidebar.HasThumbnail(sidebar.PageCount() - 1U), "the most recently visited page stays cached");
    Check(!sidebar.HasThumbnail(0), "the least recently visited page was evicted");

    // Revisiting an evicted page recomposes the same pixels.
    sidebar.SetScrollY(0);
    static_cast<void>(sidebar.grab());
    Check(WaitFor([&]() { return sidebar.HasThumbnail(0); }, 3000), "the evicted page recomposes when visible again");
    Check(thumbnailImage(0) == firstImage, "a recomposed thumbnail is pixel-identical");
}

// Background composition (the app's mode) draws the same thumbnails as the
// GUI-thread path, and FinishPendingThumbnails (captures) leaves none pending.
void TestSidebarBackgroundThumbnailParity() {
    cnote::Document document = BuildDocument(4);
    const auto settledFrame = [&document](bool background) {
        QWidget host;
        host.resize(1400, 900);
        cnote::ui::SidebarWidget sidebar(&host);
        sidebar.SetBackgroundRendering(background);
        sidebar.SetDocument(&document, nullptr);
        sidebar.SetHostClientRect(host.rect(), 34);
        sidebar.SetOpen(true);
        host.show();
        QApplication::processEvents();
        Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before the parity test");
        static_cast<void>(sidebar.grab());
        if (background) {
            sidebar.FinishPendingThumbnails();
            Check(sidebar.PendingThumbnailJobCount() == 0U, "finishing leaves no thumbnail queued");
        }
        Check(WaitFor([&]() { return sidebar.HasThumbnail(0) && sidebar.HasThumbnail(1); }, 3000),
            "the visible thumbnails are composed");
        Check(WaitForThumbnailQuiet(sidebar), "the thumbnail pass settles");
        return sidebar.grab().toImage();
    };
    const QImage inlineFrame = settledFrame(false);
    const QImage backgroundFrame = settledFrame(true);
    Check(!inlineFrame.isNull() && backgroundFrame == inlineFrame,
        "background-composed thumbnails match GUI-composed ones");
}

void TestSidebarDragReorder() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    const cnote::Document document = BuildDocument(4);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before drag test");

    std::vector<std::pair<std::vector<std::size_t>, std::size_t>> moves;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::PagesMoveRequested,
        [&](const std::vector<std::size_t>& pages, std::size_t slot) { moves.emplace_back(pages, slot); });
    const QRect page0 = *sidebar.PageItemRect(0);
    const QRect page1 = *sidebar.PageItemRect(1);
    const QPointF start(page0.center());

    // A press that barely moves stays a click: no drag, no move.
    SendMouse(sidebar, QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    SendMouse(sidebar, QEvent::MouseMove, start + QPointF(1.0, 1.0), Qt::NoButton, Qt::LeftButton);
    Check(!sidebar.PageDragActive(), "a sub-threshold move does not start a drag");
    SendMouse(sidebar, QEvent::MouseButtonRelease, start + QPointF(1.0, 1.0), Qt::LeftButton, Qt::NoButton);
    Check(moves.empty(), "a click does not move a page");

    // Hovering the dragged page's own gaps shows no indicator.
    SendMouse(sidebar, QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
    SendMouse(sidebar, QEvent::MouseMove, QPointF(start.x(), page1.top() + 4), Qt::NoButton, Qt::LeftButton);
    Check(sidebar.PageDragActive(), "dragging past the threshold starts a drag");
    Check(!sidebar.DropSlot().has_value(), "the gap right below the dragged page is not a drop target");

    // Below page 1's centre the drop goes into the gap between pages 1 and 2,
    // and the indicator line sits inside that gap.
    const QPointF belowPage1(start.x(), page1.center().y() + 4);
    SendMouse(sidebar, QEvent::MouseMove, belowPage1, Qt::NoButton, Qt::LeftButton);
    Check(sidebar.DropSlot() == std::optional<std::size_t>(2U), "past page 1's centre the drop slot is the gap before page 2");
    const std::optional<int> lineY = sidebar.DropIndicatorY(2U);
    Check(lineY.has_value() && *lineY > page1.bottom() && *lineY < sidebar.PageItemRect(2)->top(),
        "the indicator sits between pages 1 and 2");
    if (lineY.has_value()) {
        const QImage painted = sidebar.grab().toImage();
        const QPoint probe = (QPointF(page1.center().x(), *lineY) * painted.devicePixelRatio()).toPoint();
        Check(painted.pixelColor(probe) == cnote::ui::ChromeColor(cnote::ui::Chrome().accent),
            "the indicator line is painted in the accent colour");
        // A custom accent repaints the same indicator in that colour.
        cnote::ui::SetChromeTheme(cnote::settings::Theme::Dark, 0xFF2E9A5CU);
        const QImage custom = sidebar.grab().toImage();
        Check(custom.pixelColor(probe) == QColor(0x2E, 0x9A, 0x5C), "the indicator follows a custom accent");
        cnote::ui::SetChromeTheme(cnote::settings::Theme::Dark, cnote::settings::kDefaultAccentColor);
    }
    SendMouse(sidebar, QEvent::MouseButtonRelease, belowPage1, Qt::LeftButton, Qt::NoButton);
    Check(moves.size() == 1U && moves.back().first == std::vector<std::size_t> { 0 } && moves.back().second == 2U,
        "dropping page 0 between pages 1 and 2 moves it to gap 2");
    Check(!sidebar.PageDragActive(), "the drop ends the drag");

    // Dragging upward to the first gap, then Escape: nothing moves.
    const QPointF fourth(sidebar.PageItemRect(3)->center());
    const QPointF abovePage0(fourth.x(), page0.top() + 4);
    SendMouse(sidebar, QEvent::MouseButtonPress, fourth, Qt::LeftButton, Qt::LeftButton);
    SendMouse(sidebar, QEvent::MouseMove, abovePage0, Qt::NoButton, Qt::LeftButton);
    Check(sidebar.DropSlot() == std::optional<std::size_t>(0U), "above page 0's centre the drop slot is the first gap");
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(&sidebar, &escape);
    Check(!sidebar.PageDragActive(), "Escape cancels the drag");
    SendMouse(sidebar, QEvent::MouseButtonRelease, abovePage0, Qt::LeftButton, Qt::NoButton);
    Check(moves.size() == 1U, "a cancelled drag does not move a page");
}

void TestSidebarMultiSelectDrag() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    const cnote::Document document = BuildDocument(4);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before multi-select test");

    std::vector<std::pair<std::vector<std::size_t>, std::size_t>> moves;
    QObject::connect(&sidebar, &cnote::ui::SidebarWidget::PagesMoveRequested,
        [&](const std::vector<std::size_t>& pages, std::size_t slot) { moves.emplace_back(pages, slot); });
    const auto center = [&](std::size_t index) { return QPointF(sidebar.PageItemRect(index)->center()); };
    const auto click = [&](std::size_t index, Qt::KeyboardModifiers modifiers) {
        SendMouse(sidebar, QEvent::MouseButtonPress, center(index), Qt::LeftButton, Qt::LeftButton, modifiers);
        SendMouse(sidebar, QEvent::MouseButtonRelease, center(index), Qt::LeftButton, Qt::NoButton, modifiers);
    };
    using Pages = std::vector<std::size_t>;

    click(1, Qt::NoModifier);
    Check(sidebar.SelectedPages().empty(), "a plain click selects no range");
    click(3, Qt::ShiftModifier);
    Check(sidebar.SelectedPages() == Pages { 1, 2, 3 }, "shift-click selects from the clicked page to the shift-clicked one");
    click(2, Qt::NoModifier);
    Check(sidebar.SelectedPages().empty(), "a plain click on a selected page collapses the range");
    click(3, Qt::ShiftModifier);
    Check(sidebar.SelectedPages() == Pages { 2, 3 }, "the collapsing click became the new anchor");

    // Inside the block (between its pages) nothing would move.
    const QPointF startDrag = center(2);
    SendMouse(sidebar, QEvent::MouseButtonPress, startDrag, Qt::LeftButton, Qt::LeftButton);
    SendMouse(sidebar, QEvent::MouseMove, QPointF(startDrag.x(), sidebar.PageItemRect(3)->top() + 4), Qt::NoButton, Qt::LeftButton);
    Check(sidebar.PageDragActive(), "dragging a selected page starts a drag");
    Check(!sidebar.DropSlot().has_value(), "a gap inside the contiguous block is not a drop target");
    Check(sidebar.SelectedPages() == Pages { 2, 3 }, "pressing a selected page keeps the selection for the drag");

    // Above page 0 the whole block goes to the front.
    const QPointF abovePage0(startDrag.x(), sidebar.PageItemRect(0)->top() + 4);
    SendMouse(sidebar, QEvent::MouseMove, abovePage0, Qt::NoButton, Qt::LeftButton);
    Check(sidebar.DropSlot() == std::optional<std::size_t>(0U), "above page 0 the drop slot is the first gap");
    SendMouse(sidebar, QEvent::MouseButtonRelease, abovePage0, Qt::LeftButton, Qt::NoButton);
    Check(moves.size() == 1U && moves.back().first == Pages { 2, 3 } && moves.back().second == 0U,
        "dropping moves every selected page to gap 0");

    // Dragging an unselected page drags only that page and drops the range.
    click(3, Qt::ShiftModifier);
    SendMouse(sidebar, QEvent::MouseButtonPress, center(0), Qt::LeftButton, Qt::LeftButton);
    Check(sidebar.SelectedPages().empty(), "pressing an unselected page clears the range");
    SendMouse(sidebar, QEvent::MouseMove, QPointF(center(0).x(), center(3).y() + 4), Qt::NoButton, Qt::LeftButton);
    SendMouse(sidebar, QEvent::MouseButtonRelease, QPointF(center(0).x(), center(3).y() + 4), Qt::LeftButton, Qt::NoButton);
    Check(moves.size() == 2U && moves.back().first == Pages { 0 } && moves.back().second == 4U,
        "an unselected page moves alone");

    // The host reselects a moved block; any document change clears it.
    sidebar.SelectPages(0, 2);
    Check(sidebar.SelectedPages() == Pages { 0, 1 }, "SelectPages selects the landed block");
    sidebar.NotifyDocumentChanged();
    Check(sidebar.SelectedPages().empty(), "a document change clears the selection");
}

// --- sidebar layout parity and scaling -------------------------------
//
// The page list used to sum every preceding page's height for each item.
// These tests pin the cached prefix table to the old formulas (rects, hit
// targets, drop slots, MaxScroll) and count the rows a warm query reads, so
// paint, hit tests and drags cannot regress to a per-page scan.

struct ReferenceSidebarGeometry {
    int itemWidth = 0;
    int left = 0;
    std::vector<QRect> items;
};

ReferenceSidebarGeometry ReferenceGeometry(
    const cnote::ui::SidebarWidget& sidebar, const cnote::Document& document, int scrollY) {
    const qt::SidebarMetrics metrics = sidebar.Metrics();
    const qt::SidebarHeaderLayout header = sidebar.HeaderLayout();
    ReferenceSidebarGeometry reference;
    reference.itemWidth = std::max(
        1, static_cast<int>(header.headerRect.width() - (metrics.itemInset * 2.0)));
    reference.left = ((sidebar.rect().left() + sidebar.rect().right()) - reference.itemWidth) / 2;
    int top = static_cast<int>(header.contentRect.top() + metrics.contentPadding) - scrollY;
    reference.items.reserve(document.PageCount());
    for (std::size_t index = 0; index < document.PageCount(); ++index) {
        const cnote::Page& page = document.PageAt(index);
        const qreal aspect = page.width > 0.0f ? (page.height / page.width) : (11.0f / 8.5f);
        const int thumbHeight = std::max(
            static_cast<int>(metrics.minThumbHeight),
            static_cast<int>(std::lround(static_cast<qreal>(reference.itemWidth) * aspect)));
        reference.items.emplace_back(
            reference.left, top, reference.itemWidth, thumbHeight + static_cast<int>(metrics.labelHeight));
        top += thumbHeight + static_cast<int>(metrics.labelHeight + metrics.itemGap);
    }
    return reference;
}

int ReferenceMaxScroll(const cnote::ui::SidebarWidget& sidebar, const cnote::Document& document) {
    const qt::SidebarMetrics metrics = sidebar.Metrics();
    const qt::SidebarHeaderLayout header = sidebar.HeaderLayout();
    const int itemWidth = std::max(
        1, static_cast<int>(header.headerRect.width() - (metrics.itemInset * 2.0)));
    int contentHeight = static_cast<int>(metrics.contentPadding);
    for (std::size_t index = 0; index < document.PageCount(); ++index) {
        const cnote::Page& page = document.PageAt(index);
        const qreal aspect = page.width > 0.0f ? (page.height / page.width) : (11.0f / 8.5f);
        const int thumbHeight = std::max(
            static_cast<int>(metrics.minThumbHeight),
            static_cast<int>(std::lround(static_cast<qreal>(itemWidth) * aspect)));
        contentHeight += thumbHeight + static_cast<int>(metrics.labelHeight + metrics.itemGap);
    }
    const int viewportHeight = std::max(1, header.contentRect.toAlignedRect().height());
    return std::max(0, contentHeight - viewportHeight);
}

bool ReferenceContainsPixel(const QRect& rect, const QPoint& point) {
    return rect.isValid() && point.x() >= rect.left() && point.x() < rect.right()
        && point.y() >= rect.top() && point.y() < rect.bottom();
}

std::optional<std::size_t> ReferencePageAt(
    const cnote::ui::SidebarWidget& sidebar, const ReferenceSidebarGeometry& geometry, const QPoint& position) {
    const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
    if (!content.contains(position)) {
        return std::nullopt;
    }
    for (std::size_t index = 0; index < geometry.items.size(); ++index) {
        if (ReferenceContainsPixel(geometry.items[index], position)) {
            return index;
        }
    }
    return std::nullopt;
}

std::size_t ReferenceVisibleCount(
    const cnote::ui::SidebarWidget& sidebar, const ReferenceSidebarGeometry& geometry) {
    const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
    std::size_t count = 0;
    for (const QRect& item : geometry.items) {
        if (item.bottom() >= content.top() && item.top() <= content.bottom()) {
            ++count;
        }
    }
    return count;
}

void CheckSidebarLayoutParity(
    cnote::ui::SidebarWidget& sidebar, const cnote::Document& document, const std::string& label) {
    Check(sidebar.PageCount() == document.PageCount(), label + ": sidebar reports the document page count");
    Check(sidebar.MaxScroll() == ReferenceMaxScroll(sidebar, document), label + ": MaxScroll matches the old sum");
    const int maxScroll = sidebar.MaxScroll();
    for (const int scroll : { 0, maxScroll / 2, maxScroll }) {
        sidebar.SetScrollY(scroll);
        const ReferenceSidebarGeometry reference = ReferenceGeometry(sidebar, document, scroll);
        const std::string where = label + " at scroll " + std::to_string(scroll);
        bool rectsMatch = true;
        for (std::size_t index = 0; index < document.PageCount(); ++index) {
            const std::optional<QRect> actual = sidebar.PageItemRect(index);
            rectsMatch = rectsMatch && actual.has_value() && *actual == reference.items[index];
        }
        Check(rectsMatch, where + ": every item rect matches the old formula");
        Check(sidebar.VisibleThumbnailCount() == ReferenceVisibleCount(sidebar, reference),
            where + ": visible item count matches the old band test");

        // Hit-test every item edge, centre and the gaps between rows.
        bool hitsMatch = true;
        std::vector<QPoint> probes;
        for (const QRect& item : reference.items) {
            const QPoint center = item.center();
            probes.push_back(center);
            probes.emplace_back(item.left(), item.top());
            probes.emplace_back(item.left(), item.bottom() - 1);
            probes.emplace_back(item.right() - 1, item.top());
            probes.emplace_back(item.right() - 1, item.bottom() - 1);
            probes.emplace_back(item.left() - 1, center.y());
            probes.emplace_back(item.right(), center.y());
            probes.emplace_back(center.x(), item.top() - 1);
        }
        for (const QPoint& probe : probes) {
            const std::optional<std::size_t> expected = ReferencePageAt(sidebar, reference, probe);
            const std::optional<std::size_t> actual = sidebar.PageAtWidgetPosition(probe);
            if (actual != expected) {
                hitsMatch = false;
                std::printf("FAIL: %s: hit at (%d,%d) was %d, old formula says %d\n", where.c_str(),
                    probe.x(), probe.y(), actual.has_value() ? static_cast<int>(*actual) : -1,
                    expected.has_value() ? static_cast<int>(*expected) : -1);
                break;
            }
        }
        Check(hitsMatch, where + ": every hit target matches the old scan");
    }
}

void TestSidebarLayoutParity() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    std::vector<cnote::Page> pages;
    for (std::size_t index = 0; index < 9; ++index) {
        cnote::Page page;
        switch (index % 4U) {
        case 0: page.width = 612.0f; page.height = 792.0f; break;   // portrait
        case 1: page.width = 792.0f; page.height = 612.0f; break;   // landscape
        case 2: page.width = 400.0f; page.height = 1200.0f; break;  // tall
        default: page.width = 0.0f; page.height = 0.0f; break;      // fallback aspect
        }
        pages.push_back(std::move(page));
    }
    cnote::Document document = cnote::Document::CreateEditable(
        std::filesystem::path("sidebar-layout-parity.cnote"), std::move(pages), 0,
        cnote::Document::PageDefaults {});
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000), "sidebar opens before layout parity");

    CheckSidebarLayoutParity(sidebar, document, "initial");

    // Rotation swaps the page frame and records the angle; both must refresh
    // the cached heights.
    for (int quarter = 0; quarter < 2; ++quarter) {
        cnote::Page& page = document.PageAt(2);
        std::swap(page.width, page.height);
        page.rotationDegrees += 90.0f;
    }
    sidebar.NotifyDocumentChanged();
    CheckSidebarLayoutParity(sidebar, document, "rotated page");

    // A resize that crosses the min-thumb clamp.
    document.PageAt(5).width = 900.0f;
    document.PageAt(5).height = 120.0f;
    sidebar.NotifyDocumentChanged();
    CheckSidebarLayoutParity(sidebar, document, "resized page");

    // Insert/remove/reorder keep the Document object; the prefix table must
    // follow the page slots.
    document.InsertPage(3, cnote::Page {});
    sidebar.NotifyDocumentChanged();
    CheckSidebarLayoutParity(sidebar, document, "inserted page");
    document.RemovePage(7);
    sidebar.NotifyDocumentChanged();
    CheckSidebarLayoutParity(sidebar, document, "removed page");
    std::vector<std::size_t> order(document.PageCount());
    for (std::size_t index = 0; index < order.size(); ++index) {
        order[index] = index;
    }
    std::swap(order[0], order.back());
    Check(document.ReorderPages(order), "the parity document reorders");
    sidebar.NotifyDocumentChanged();
    CheckSidebarLayoutParity(sidebar, document, "reordered pages");

    // Panel geometry: maximized changes the header/content origin, a resize
    // changes the viewport and could change the item width.
    sidebar.SetMaximized(true);
    CheckSidebarLayoutParity(sidebar, document, "maximized panel");
    sidebar.SetMaximized(false);
    host.resize(1400, 760);
    sidebar.SetHostClientRect(host.rect(), 34);
    QApplication::processEvents();
    CheckSidebarLayoutParity(sidebar, document, "resized host");

    // The drag probes need the first rows comfortably inside the band again.
    host.resize(1400, 900);
    sidebar.SetHostClientRect(host.rect(), 34);
    QApplication::processEvents();

    // Drag drop slots: the old scan picked the first page whose centre is
    // below the pointer, and Document::MovedPageOrder decided when a slot is
    // a no-op.  Compare one single-page drag and one contiguous block drag.
    const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
    const auto checkDragSlots = [&](std::size_t pressedPage, const std::vector<std::size_t>& dragged,
                                    const std::string& what) {
        sidebar.SetScrollY(0);
        const ReferenceSidebarGeometry reference = ReferenceGeometry(sidebar, document, 0);
        const QRect pressed = *sidebar.PageItemRect(pressedPage);
        SendMouse(sidebar, QEvent::MouseButtonPress, QPointF(pressed.center()), Qt::LeftButton, Qt::LeftButton);
        bool slotsMatch = true;
        const int step = std::max(1, (content.bottom() - content.top()) / 48);
        for (int y = content.top(); y <= content.bottom(); y += step) {
            SendMouse(sidebar, QEvent::MouseMove, QPointF(pressed.center().x(), y), Qt::NoButton, Qt::LeftButton);
            if (!sidebar.PageDragActive()) {
                continue;
            }
            std::size_t slot = reference.items.size();
            for (std::size_t index = 0; index < reference.items.size(); ++index) {
                if (y < reference.items[index].center().y()) {
                    slot = index;
                    break;
                }
            }
            const std::vector<std::size_t> movedOrder
                = cnote::Document::MovedPageOrder(document.PageCount(), dragged, slot);
            bool moves = false;
            for (std::size_t index = 0; index < movedOrder.size(); ++index) {
                moves = moves || movedOrder[index] != index;
            }
            const std::optional<std::size_t> expected = moves ? std::optional<std::size_t>(slot) : std::nullopt;
            if (sidebar.DropSlot() != expected) {
                slotsMatch = false;
                std::printf("FAIL: %s: drop slot at y=%d was %d, old formula says %d\n", what.c_str(), y,
                    sidebar.DropSlot().has_value() ? static_cast<int>(*sidebar.DropSlot()) : -1,
                    expected.has_value() ? static_cast<int>(*expected) : -1);
                break;
            }
        }
        SendMouse(sidebar, QEvent::MouseButtonRelease, QPointF(pressed.center().x(), content.top()), Qt::LeftButton, Qt::NoButton);
        Check(slotsMatch, what + ": every drop slot matches the old scan");
    };
    checkDragSlots(0, { 0 }, "single-page drag");
    {
        const QPointF first = QPointF(sidebar.PageItemRect(0)->center());
        const QPointF last = QPointF(sidebar.PageItemRect(1)->center());
        SendMouse(sidebar, QEvent::MouseButtonPress, first, Qt::LeftButton, Qt::LeftButton);
        SendMouse(sidebar, QEvent::MouseButtonRelease, first, Qt::LeftButton, Qt::NoButton);
        SendMouse(sidebar, QEvent::MouseButtonPress, last, Qt::LeftButton, Qt::LeftButton, Qt::ShiftModifier);
        SendMouse(sidebar, QEvent::MouseButtonRelease, last, Qt::LeftButton, Qt::NoButton, Qt::ShiftModifier);
        Check(sidebar.SelectedPages() == std::vector<std::size_t> { 0, 1 },
            "shift-click selects the block the drag comparison uses");
    }
    checkDragSlots(0, { 0, 1 }, "contiguous block drag");

    sidebar.SetScrollY(0);
    const ReferenceSidebarGeometry indicatorReference = ReferenceGeometry(sidebar, document, 0);
    for (std::size_t slot = 0; slot <= document.PageCount(); ++slot) {
        const std::optional<int> actual = sidebar.DropIndicatorY(slot);
        const int halfGap = static_cast<int>(std::lround(sidebar.Metrics().itemGap / 2.0));
        const int expected = slot < indicatorReference.items.size()
            ? indicatorReference.items[slot].top() - halfGap
            : indicatorReference.items.back().bottom() + 1 + halfGap;
        Check(actual.has_value() && *actual == expected, "drop indicator y matches the old item edges");
    }
}

void TestSidebarLayoutScaling() {
    std::vector<std::uint64_t> paintReadsByCount;
    std::vector<std::uint64_t> hitReadsByCount;
    std::vector<std::uint64_t> dragReadsByCount;
    for (const std::size_t pageCount : { 10U, 100U, 1000U }) {
        QWidget host;
        host.resize(1400, 900);
        cnote::ui::SidebarWidget sidebar(&host);
        std::vector<cnote::Page> pages(pageCount);
        cnote::Document document = cnote::Document::CreateEditable(
            std::filesystem::path("sidebar-layout-scale.cnote"), std::move(pages), 0,
            cnote::Document::PageDefaults {});
        sidebar.SetDocument(&document, nullptr);
        sidebar.SetHostClientRect(host.rect(), 34);
        sidebar.SetOpen(true);
        host.show();
        QApplication::processEvents();
        Check(WaitFor([&]() { return sidebar.SlideProgress() >= 0.999; }, 3000),
            "sidebar opens before the scaling measurement");
        Check(sidebar.MaxScroll() == ReferenceMaxScroll(sidebar, document),
            "scaled list MaxScroll matches the old sum");
        const std::uint64_t builds = sidebar.PageLayoutBuildCount();

        // Warm paint: one prefix table, no rebuilds, reads bounded by the
        // visible rows and the binary search - never by the page count.
        std::uint64_t before = sidebar.PageLayoutRowReads();
        static_cast<void>(sidebar.grab());
        const std::uint64_t paintReads = sidebar.PageLayoutRowReads() - before;
        Check(paintReads <= 64U, "a warm paint reads a bounded number of layout rows");

        // Scrolled paint and visible-count parity at both ends of the list.
        for (const int scroll : { 0, sidebar.MaxScroll() }) {
            sidebar.SetScrollY(scroll);
            const QRect content = sidebar.HeaderLayout().contentRect.toAlignedRect();
            std::size_t bruteVisible = 0;
            for (std::size_t index = 0; index < pageCount; ++index) {
                const std::optional<QRect> item = sidebar.PageItemRect(index);
                bruteVisible += item.has_value() && item->bottom() >= content.top()
                        && item->top() <= content.bottom()
                    ? 1U
                    : 0U;
            }
            Check(sidebar.VisibleThumbnailCount() == bruteVisible,
                "scaled visible count matches the full scan");
            before = sidebar.PageLayoutRowReads();
            static_cast<void>(sidebar.grab());
            Check(sidebar.PageLayoutRowReads() - before <= 64U,
                "a scrolled paint reads a bounded number of layout rows");
        }

        // Hit-testing the last page is a binary search plus one candidate.
        const QRect lastItem = *sidebar.PageItemRect(pageCount - 1U);
        before = sidebar.PageLayoutRowReads();
        const std::optional<std::size_t> hit = sidebar.PageAtWidgetPosition(lastItem.center());
        const std::uint64_t hitReads = sidebar.PageLayoutRowReads() - before;
        Check(hitReads <= 64U, "a hit test reads a bounded number of layout rows");
        Check(hit.has_value() && *hit == pageCount - 1U, "the last page hit-tests correctly");

        // One drag pointer sample: binary search + the O(1) no-op check.
        SendMouse(sidebar, QEvent::MouseButtonPress, QPointF(lastItem.center()), Qt::LeftButton, Qt::LeftButton);
        before = sidebar.PageLayoutRowReads();
        SendMouse(sidebar, QEvent::MouseMove,
            QPointF(lastItem.center().x(), lastItem.center().y() - 20), Qt::NoButton, Qt::LeftButton);
        const std::uint64_t dragReads = sidebar.PageLayoutRowReads() - before;
        Check(sidebar.PageDragActive(), "the scaling drag starts");
        Check(dragReads <= 64U, "a drag pointer sample reads a bounded number of layout rows");
        SendMouse(sidebar, QEvent::MouseButtonRelease,
            QPointF(lastItem.center().x(), lastItem.center().y() - 20), Qt::LeftButton, Qt::NoButton);

        Check(sidebar.PageLayoutBuildCount() == builds,
            "warm paint, hit tests and drags reuse the prefix table");
        paintReadsByCount.push_back(paintReads);
        hitReadsByCount.push_back(hitReads);
        dragReadsByCount.push_back(dragReads);
        std::printf("INFO  sidebar layout pages=%s paintRows=%s hitRows=%s dragRows=%s\n",
            std::to_string(pageCount).c_str(), std::to_string(paintReads).c_str(),
            std::to_string(hitReads).c_str(), std::to_string(dragReads).c_str());
    }
    // A one-page change in the query counts is the binary search's log term;
    // a per-page scan would have grown by ~100x from 10 to 1000 pages.
    const auto barelyGrows = [](const std::vector<std::uint64_t>& reads) {
        return reads.back() <= reads.front() + 24U;
    };
    Check(barelyGrows(paintReadsByCount), "paint row reads do not grow with page count");
    Check(barelyGrows(hitReadsByCount), "hit-test row reads do not grow with page count");
    Check(barelyGrows(dragReadsByCount), "drag row reads do not grow with page count");
}

void TestSidebarScrollClampsAfterPageRemoval() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::SidebarWidget sidebar(&host);
    cnote::Document document = BuildDocument(12);
    sidebar.SetDocument(&document, nullptr);
    sidebar.SetHostClientRect(host.rect(), 34);
    sidebar.SetOpen(true);
    host.show();
    QApplication::processEvents();
    sidebar.SetScrollY(sidebar.MaxScroll());
    const int scrolledToEnd = sidebar.ScrollY();
    Check(scrolledToEnd > 0, "a 12-page list scrolls");

    // Deleting several pages at once (a multi-page selection) shortens the
    // list by more than the viewport; the scroll must not point past it.
    for (int removed = 0; removed < 8; ++removed) {
        document.RemovePage(document.PageCount() - 1U);
    }
    sidebar.NotifyDocumentChanged();
    Check(sidebar.ScrollY() == sidebar.MaxScroll() && sidebar.ScrollY() < scrolledToEnd,
        "the scroll clamps to the shorter list");
}

void TestToolbarAutoHide() {
    QWidget host;
    host.resize(1400, 900);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    cnote::settings::Settings settings = BuildSettings();
    toolbar->SetSettings(settings);
    toolbar->resize(1400, 34);
    host.show();
    QApplication::processEvents();

    toolbar->SetAutoHideEnabled(true);
    Check(toolbar->AutoHideEnabled(), "auto-hide enabled");
    Check(!toolbar->Revealed(), "auto-hide starts hidden");
    CheckNear(toolbar->RevealProgress() <= 0.001, "auto-hide starts at zero progress", toolbar->RevealProgress(), 0.0, 0.001);

    const qreal toolbarHeight = qt::ToolbarHeight(false);
    Check(toolbar->ToolbarOffsetY() <= -toolbarHeight, "hidden toolbar is offset above the client area");

    // A pointer in the reference reveal band shows the toolbar.
    QElapsedTimer revealTimer;
    revealTimer.start();
    toolbar->UpdateAutoHideForCursor(QPointF(100.0, 4.0), false);
    Check(WaitFor([&]() { return toolbar->RevealProgress() >= 0.999; }, 2000), "reveal animation completes within the bound");
    const qint64 revealMs = revealTimer.elapsed();
    CheckNear(std::abs(toolbar->ToolbarOffsetY()) <= 0.5, "revealed toolbar sits at the client top", toolbar->ToolbarOffsetY(), 0.0, 0.5);
    Check(revealMs <= 900, "reveal uses an elapsed-time animation, not a blocking wait");
    std::printf("INFO  toolbar reveal observed=%lld ms (reference 120 ms)\n", static_cast<long long>(revealMs));

    // Leaving the toolbar band hides it again; an active interaction blocks it.
    toolbar->UpdateAutoHideForCursor(QPointF(100.0, 400.0), false);
    Check(WaitFor([&]() { return toolbar->RevealProgress() <= 0.001; }, 2000), "hide animation completes within the bound");
    Check(!toolbar->Revealed(), "toolbar hides after leaving the band");

    toolbar->SetRevealed(false);
    toolbar->UpdateAutoHideForCursor(QPointF(100.0, 4.0), false);
    Check(WaitFor([&]() { return toolbar->Revealed(); }, 2000), "reveal request while hidden is accepted");
    toolbar->UpdateAutoHideForCursor(QPointF(100.0, 400.0), true);
    Check(WaitFor([&]() { return toolbar->RevealProgress() >= 0.999; }, 2000), "an active interaction keeps the toolbar visible");
}

void TestOverlayDismissalConsumesPaletteMenu() {
    QWidget host;
    host.resize(1200, 800);
    cnote::ui::ToolbarWidget* toolbar = new cnote::ui::ToolbarWidget(&host);
    toolbar->SetSettings(BuildSettings());
    toolbar->resize(1200, 34);
    host.show();
    QApplication::processEvents();

    class WheelCounter : public QObject {
    public:
        int presses = 0;
    protected:
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::MouseButtonPress) {
                ++presses;
            }
            return false;
        }
    };
    QWidget probe(&host);
    probe.setGeometry(0, 400, 1200, 300);
    probe.show();
    WheelCounter counter;
    probe.installEventFilter(&counter);

    toolbar->TogglePaletteMenu();
    Check(toolbar->PaletteMenuVisible(), "palette menu opens");
    Check(host.rect().contains(toolbar->PaletteMenuBounds().toAlignedRect()), "palette menu stays inside the window");

    // A swatch click inside the open menu selects that palette index.  This
    // catches the panel being painted/hit-tested in host coordinates.
    std::optional<std::size_t> menuColor;
    QObject::connect(toolbar, &cnote::ui::ToolbarWidget::ColorSelected, [&](std::size_t index) { menuColor = index; });
    const qt::PaletteMenuLayout menuLayout = qt::BuildPaletteMenuLayout(toolbar->ComputeLayout(), toolbar->Settings().palette.size());
    if (QWidget* menu = host.findChild<QWidget*>(QStringLiteral("cnotePaletteMenu")); menu != nullptr && menu->isVisible()) {
        const QRect panel = menu->geometry();
        const QPoint swatchCenter = menuLayout.swatchRects[1].toAlignedRect().center() - panel.topLeft();
        ClickWidget(*menu, QPointF(swatchCenter));
        Check(menuColor.has_value() && *menuColor == 1U, "palette menu swatch click emits ColorSelected(1)");
    } else {
        Check(false, "palette menu overlay is a visible child of the host");
    }

    toolbar->TogglePaletteMenu();
    Check(toolbar->PaletteMenuVisible(), "palette menu reopens for the dismissal check");
    SendMouse(probe, QEvent::MouseButtonPress, QPointF(600.0, 500.0), Qt::LeftButton, Qt::LeftButton);
    Check(!toolbar->PaletteMenuVisible(), "palette menu closes on the first click outside it");
    Check(counter.presses == 0, "the closing click is consumed by the palette menu, like the reference");
}

// Every toolbar tool button draws its artwork from the compiled resource
// bundle; an icon missing from CMake's resource list silently falls back to
// a letter glyph (or to a stray filesystem copy).
void TestToolbarToolIconsAreBundled() {
    for (const char* name : { "lasso.svg", "cursor.svg", "text.svg", "latex.svg", "draw.svg", "pan.svg", "erase.svg", "zoom.svg" }) {
        const QString fileName = QString::fromLatin1(name);
        Check(cnote::ui::ChromeIconPath(fileName).startsWith(QStringLiteral(":/")),
            std::string("tool icon ") + name + " is in the compiled resources");
        Check(!cnote::ui::ChromeIconPixmap(fileName, QSize(30, 30), Qt::black).isNull(),
            std::string("tool icon ") + name + " renders");
    }
}

// Every bundled icon renders as its SVG describes: the chrome's own parser
// (no QtSvg in the app) is compared against Qt's SVG renderer at the same
// fit.  Catches styles the parser drops - e.g. fill/stroke set on the root
// <svg> instead of the <path>, which drew stroke-only icons as filled shapes.
void TestBundledIconsMatchSvgRenderer() {
    static_cast<void>(cnote::ui::ChromeIconPath(QStringLiteral("draw.svg")));  // registers the resource bundle
    const QString root = QStringLiteral(":/cnote/icons/");
    int compared = 0;
    QDirIterator icons(root, { QStringLiteral("*.svg") }, QDir::Files, QDirIterator::Subdirectories);
    while (icons.hasNext()) {
        const QString resource = icons.next();
        const QString name = resource.mid(root.size());
        constexpr int kSize = 64;
        const QImage ours = cnote::ui::ChromeIconPixmap(name, QSize(kSize, kSize), Qt::black).toImage()
            .convertToFormat(QImage::Format_ARGB32);
        QSvgRenderer renderer(resource);
        Check(!ours.isNull() && renderer.isValid(), "icon " + name.toStdString() + " loads in both renderers");
        if (ours.isNull() || !renderer.isValid()) {
            continue;
        }
        // Same fit as ChromeIconPixmap: viewBox into the size minus 8, centred.
        const QRectF box = renderer.viewBoxF();
        const qreal scale = std::min((kSize - 8.0) / box.width(), (kSize - 8.0) / box.height());
        const QRectF target((kSize - box.width() * scale) / 2.0, (kSize - box.height() * scale) / 2.0,
            box.width() * scale, box.height() * scale);
        QImage reference(kSize, kSize, QImage::Format_ARGB32);
        reference.fill(Qt::transparent);
        QPainter painter(&reference);
        painter.setRenderHint(QPainter::Antialiasing, true);
        renderer.render(&painter, target);
        painter.end();

        int referenceInk = 0;
        int mismatch = 0;
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                const bool oursInk = qAlpha(ours.pixel(x, y)) > 128;
                const bool referenceHasInk = qAlpha(reference.pixel(x, y)) > 128;
                referenceInk += referenceHasInk ? 1 : 0;
                mismatch += oursInk != referenceHasInk ? 1 : 0;
            }
        }
        // Anti-aliasing differs by a few edge pixels; a dropped style differs
        // by a large share of the ink.
        Check(mismatch <= std::max(4, referenceInk / 50), "icon " + name.toStdString() + " matches its SVG ("
            + std::to_string(mismatch) + " of " + std::to_string(referenceInk) + " ink pixels differ)");
        ++compared;
    }
    Check(compared >= 18, "every bundled icon is compared (" + std::to_string(compared) + ")");
}

// Chrome reads the active theme at paint time: switching the theme repaints
// the same toolbar in the new palette, with no setting pushed to the widget.
void TestToolbarPaintsActiveTheme() {
    namespace s = cnote::settings;
    cnote::ui::ToolbarWidget toolbar;
    toolbar.SetSettings(BuildSettings());
    toolbar.resize(900, static_cast<int>(std::lround(qt::ToolbarHeight(false))));
    for (const s::Theme theme : { s::Theme::Light, s::Theme::Oled, s::Theme::Dark }) {
        cnote::ui::SetChromeTheme(theme, s::kDefaultAccentColor);
        const QImage painted = toolbar.grab().toImage();
        const QPoint corner = (QPointF(1.0, 1.0) * painted.devicePixelRatio()).toPoint();
        Check(painted.pixelColor(corner) == cnote::ui::ChromeColor(cnote::ui::ChromePaletteFor(theme).toolbarBackground),
            "the toolbar paints the active theme's background (theme " + std::to_string(static_cast<int>(theme)) + ")");
    }
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("cnote_chrome_tests"));

    TestToolbarLayoutMatrix();
    TestToolbarLayoutCacheCounters();
    TestToolbarHitTestParity();
    TestToolbarHoverRepaintsOnlyChangedControls();
    TestIconCacheSkipsPathResolution();
    TestToolbarIntentsAndHover();
    TestUnchangedToolbarStateDoesNotRepaint();
    TestPaletteWheelIntents();
    TestPaletteWheelAnchor();
    TestPaletteWheelLocalDamage();
    TestPopupPlacementAndClamping();
    TestOverlayExclusivity();
    TestQuickSizeHideClearsDrag();
    TestQuickSizeEditCommits();
    TestQuickSizeEraserPreviewIsRound();
    TestInlineEditFocusLoss();
    TestSidebarListAndNavigation();
    TestSidebarWheelIsolation();
    TestSidebarEnsureVisibleFromScrolled();
    TestSidebarSlideState();
    TestSidebarDragReorder();
    TestSidebarMultiSelectDrag();
    TestSidebarLayoutParity();
    TestSidebarLayoutScaling();
    TestSidebarScrollClampsAfterPageRemoval();
    for (const bool background : { false, true }) {
        TestSidebarThumbnailCacheInvalidation(background);
        TestSidebarThumbnailRenderingIsDeferred(background);
        TestSidebarThumbnailKeyIgnoresText(background);
        TestSidebarThumbnailDiscardsMidGestureRender(background);
        TestSidebarThumbnailCacheBudget(background);
    }
    TestSidebarBackgroundThumbnailParity();
    TestSidebarCommitRepaintsOnlyChangedItems();
    TestToolbarAutoHide();
    TestOverlayDismissalConsumesPaletteMenu();
    TestToolbarToolIconsAreBundled();
    TestBundledIconsMatchSvgRenderer();
    TestToolbarPaintsActiveTheme();

    std::printf(g_failures == 0 ? "ALL CHROME CHECKS PASSED\n" : "%d CHROME CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
