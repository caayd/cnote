#include "ui/CanvasWidget.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <QColor>
#include <QCursor>
#include <QEnterEvent>
#include <QImage>
#include <QKeyEvent>
#include <QListView>
#include <QModelIndex>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QScreen>
#include <QPen>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStringListModel>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextEdit>
#include <QTabletEvent>
#include <QTimer>
#include <QWheelEvent>
#include <QGraphicsEffect>

#if defined(Q_OS_WIN)
#include <dwmapi.h>
// windows.h (pulled in by dwmapi.h) defines the legacy `near` macro, which
// would rename this file's `near` lambda and its uses.
#ifdef near
#undef near
#endif
#endif

#include "latex/LatexEngine.h"
#include "ui/ChromeStyleQt.h"
#include "ui/SelectionMath.h"
#include "text/TextEditingQt.h"
#include "text/TextLayoutQt.h"

namespace cnote::ui {

using render::ObjectBounds;
using render::PageObjectBounds;

namespace {

// Reference App::ClampViewportPan slack.
constexpr float kSlackRatio = 0.2f;
constexpr float kHorizontalSlackMin = 96.0f;
constexpr float kHorizontalSlackMax = 260.0f;
constexpr float kVerticalSlackMin = 96.0f;
constexpr float kVerticalSlackMax = 320.0f;

constexpr float kMinimumPageScale = 0.1f;

// Page units of extra repaint margin around a live stroke segment.
constexpr float kStrokeDirtyMarginPixels = 12.0f;

// Reference App.cpp:170-171: the drawing cursor's diameter bounds in logical
// pixels (SettingsStoreQt clamps the persisted value to the same 4..24 range).
constexpr float kMinDrawCursorDiameter = 4.0f;
constexpr float kMaxDrawCursorDiameter = 24.0f;

// Reference App.cpp:168-169: eraser geometry in logical pixels.  The minimum
// radius floors the brush size (App::EraserRadiusPixels, App.cpp:7426-7428) and
// the outline width is the ring the erase cursor is drawn with.
constexpr float kEraserMinRadiusPixels = 3.5f;
constexpr qreal kEraserOutlinePixels = 0.75f;

// Eraser trail look (Excalidraw's EraserTrail): 20% black, 20% white with
// dark pages on, repainted every frame (~60 Hz) while it decays; arcs
// flattened to a quarter logical pixel.
constexpr int kEraserTrailAlpha = 51;
constexpr int kEraserTrailFrameMs = 16;
constexpr float kEraserTrailTolerance = 0.25f;

// Hold-to-snap: how long the pointer must rest mid-stroke, and how far (in
// logical pixels) it may drift while resting, to snap the stroke to a shape.
constexpr int kShapeHoldMs = 500;
constexpr qreal kShapeHoldTolerancePixels = 3.0;

// The snapped stroke's freehand original: its opacity under the shape while
// the pointer is down, and how long it takes to fade out after the release.
constexpr float kSnapGhostOpacity = 0.3f;
constexpr int kSnapGhostFadeMs = 250;
constexpr int kSnapGhostFrameMs = 16;

// LaTeX source box and completion popup metrics (logical pixels).
constexpr int kLatexSourceBoxHeight = 120;
constexpr int kLatexSourceBoxGap = 6;
constexpr int kLatexPopupWidth = 260;
constexpr int kLatexPopupHeight = 140;
constexpr int kLatexPopupPageStep = 8;

// Selection chrome after Excalidraw's interactive scene (renderSelectionBorder,
// renderTransformHandles, getTransformHandlesFromCoords), in logical pixels:
// a 1 px frame 4 px outside the selection, 8 px round-cornered corner handles
// 2 px past the frame corners, and a round rotate handle 18 px above the frame.
// Sides have no visible handle; a band along each frame edge resizes instead.
constexpr qreal kSelectionFramePadding = 4.0;
constexpr qreal kSelectionHandleSize = 8.0;
constexpr qreal kSelectionHandleCornerRadius = 2.0;
constexpr qreal kSelectionHandleOutset = 2.0;
constexpr qreal kSelectionRotateGap = 18.0;
constexpr qreal kSelectionEdgeGrip = 5.0;

// Logical-pixel outline of one selected object, padded outward along its own
// (possibly rotated) axes like Excalidraw's per-element selection border.
QPolygonF PaddedObjectOutline(const CanvasPageView& view, const std::array<Vec2, 4>& corners, qreal padding) {
    std::array<QPointF, 4> points;
    for (std::size_t index = 0; index < corners.size(); ++index) {
        points[index] = QPointF(
            view.rect.left() + (static_cast<qreal>(corners[index].x) * view.scale),
            view.rect.top() + (static_cast<qreal>(corners[index].y) * view.scale));
    }
    // A straight stroke has a zero-length side; pad it along the other side's
    // normal so the outline still has an area.
    QPointF across = points[1] - points[0];
    const qreal acrossLength = std::hypot(across.x(), across.y());
    across = acrossLength > 1e-3 ? across / acrossLength : QPointF(1.0, 0.0);
    QPointF down = points[3] - points[0];
    const qreal downLength = std::hypot(down.x(), down.y());
    down = downLength > 1e-3 ? down / downLength : QPointF(-across.y(), across.x());
    across *= padding;
    down *= padding;
    return QPolygonF({
        points[0] - across - down,
        points[1] + across - down,
        points[2] + across + down,
        points[3] - across + down,
    });
}

QString FromUtf16(const std::u16string& value) {
    return QString::fromUtf16(value.data(), static_cast<qsizetype>(value.size()));
}

std::u16string ToUtf16(const QString& value) {
    return value.toStdU16String();
}

Qt::Alignment TextAlignmentFor(TextAlignment alignment) {
    switch (alignment) {
    case TextAlignment::Center:
        return Qt::AlignHCenter;
    case TextAlignment::Right:
        return Qt::AlignRight;
    case TextAlignment::Left:
    default:
        return Qt::AlignLeft;
    }
}

// Paints the inline text editor's stored colours the way dark pages paint
// committed text, so editing does not flip the text back to its light colours.
// The editor keeps the stored colours in its document (it commits them).
class PageRecolorEffect final : public QGraphicsEffect {
public:
    PageRecolorEffect(std::shared_ptr<const render::DarkPages> darkPages, QObject* parent)
        : QGraphicsEffect(parent), darkPages_(std::move(darkPages)) {}

protected:
    void draw(QPainter* painter) override {
        QPoint offset;
        const QPixmap source = sourcePixmap(Qt::DeviceCoordinates, &offset, QGraphicsEffect::NoPad);
        if (source.isNull()) {
            return;
        }
        QImage image = source.toImage().convertToFormat(QImage::Format_ARGB32);
        darkPages_->Recolor().Apply(image.bits(), image.width(), image.height(),
            static_cast<int>(image.bytesPerLine()));
        const QTransform restore = painter->worldTransform();
        painter->setWorldTransform(QTransform());
        painter->drawImage(offset, image);
        painter->setWorldTransform(restore);
    }

private:
    std::shared_ptr<const render::DarkPages> darkPages_;
};

}  // namespace

CanvasWidget::CanvasWidget(CanvasController& controller, QWidget* parent)
    : QWidget(parent),
      controller_(controller) {
    // The whole widget is repainted by us; Qt need not clear it first.
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setFocusPolicy(Qt::StrongFocus);

    router_ = std::make_unique<InteractionRouter>(*this, InteractionTuning {});

    // Bind the transient caches to the controller's current document now; a
    // later AttachSession replaces it and NotifyDocumentChanged releases the
    // old session's pending/gesture rasters.
    sessionDocument_ = &controller_.DocumentRef();

    zoomSettleTimer_ = new QTimer(this);
    zoomSettleTimer_->setSingleShot(true);
    zoomSettleTimer_->setInterval(kZoomSessionDelayMs);
    connect(zoomSettleTimer_, &QTimer::timeout, this, [this]() { EndZoomSession(); });

    eraserTrailClock_.start();
    eraserTrailTimer_ = new QTimer(this);
    eraserTrailTimer_->setInterval(kEraserTrailFrameMs);
    connect(eraserTrailTimer_, &QTimer::timeout, this, [this]() { RefreshEraserTrail(); });

    shapeHoldTimer_ = new QTimer(this);
    shapeHoldTimer_->setSingleShot(true);
    shapeHoldTimer_->setInterval(kShapeHoldMs);
    connect(shapeHoldTimer_, &QTimer::timeout, this, [this]() { SnapHeldStroke(); });

    // Wheel-notch chase frame clock.  The timer only schedules a paint at the
    // display interval; the paint itself advances the chase, so a frame that
    // coalesces with other damage still presents one frame of work.
    scrollFrameTimer_ = new QTimer(this);
    scrollFrameTimer_->setSingleShot(true);
    scrollFrameTimer_->setTimerType(Qt::PreciseTimer);
    connect(scrollFrameTimer_, &QTimer::timeout, this, &CanvasWidget::UpdateSmoothScrollFrame);

    snapGhostClock_.start();
    snapGhostTimer_ = new QTimer(this);
    snapGhostTimer_->setInterval(kSnapGhostFrameMs);
    connect(snapGhostTimer_, &QTimer::timeout, this, [this]() { RefreshSnapGhost(); });
}

CanvasWidget::~CanvasWidget() = default;

// --- view state ------------------------------------------------------------

void CanvasWidget::SetZoom(float zoom, std::optional<QPointF> anchor) {
    // Reference App::SetZoom/App::ZoomAt (Viewport.cpp:382/676) end an in-flight
    // smooth scroll before changing the scale: the animation carries pan targets
    // computed at the old scale and would overwrite the anchored pan below.
    StopSmoothScroll();
    const float clamped = std::clamp(zoom, kMinZoom, kMaxZoom);
    if (std::abs(clamped - zoom_) < 0.001f) {
        // The requested scale is the displayed scale: no zoom session, pan
        // adjustment, repaint or chrome notification is owed.
        return;
    }

    const QPointF focus = anchor.has_value() ? *anchor : VisibleCanvasRect().center();
    BeginZoomSession(focus);
    zoom_ = clamped;

    if (zoomSession_.has_value() && zoomSession_->anchorValid) {
        const QPointF anchored = PageToScreen(zoomSession_->anchorPageIndex, zoomSession_->anchorPage);
        panX_ += static_cast<float>(zoomSession_->anchorCursor.x() - anchored.x());
        panY_ += static_cast<float>(zoomSession_->anchorCursor.y() - anchored.y());
    }
    ClampViewportPan();
    NotifyViewportChanged();
}

void CanvasWidget::ZoomBySteps(int steps, const QPointF& anchor) {
    if (steps == 0) {
        return;
    }
    float factor = 1.0f;
    if (steps > 0) {
        for (int step = 0; step < steps; ++step) {
            factor *= kWheelZoomInFactor;
        }
    } else {
        for (int step = 0; step < -steps; ++step) {
            factor *= kWheelZoomOutFactor;
        }
    }
    SetZoom(zoom_ * factor, anchor);
}

void CanvasWidget::FitToWindow() {
    SetZoom(1.0f);
}

void CanvasWidget::ResetView() {
    // Reference App::ResetView (Viewport.cpp:62-64) stops the smooth scroll
    // before zeroing the pan; a running animation would restore it on its next
    // tick.
    StopSmoothScroll();
    zoomSettleTimer_->stop();
    zoomSession_.reset();
    zoom_ = 1.0f;
    panX_ = 0.0f;
    panY_ = 0.0f;
    NotifyViewportChanged();
}

void CanvasWidget::BeginZoomSession(const QPointF& anchor) {
    zoomSession_ = ZoomSession {};
    // Reference App::ResolveZoomAnchorPage (Viewport.cpp:437-458): the anchor
    // page is the *nearest* page, not only a direct hit, so a cursor in the
    // margin or an open wheel's centre still anchors the zoom.
    std::optional<CanvasPageView> best;
    float bestDistance = 0.0f;
    const PageLayout& layout = EnsurePageLayout();
    for (std::size_t index = 0; index < layout.entries.size(); ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        if (!view.valid) {
            continue;
        }
        const qreal dx = std::max({ view.rect.left() - anchor.x(), 0.0, anchor.x() - view.rect.right() });
        const qreal dy = std::max({ view.rect.top() - anchor.y(), 0.0, anchor.y() - view.rect.bottom() });
        const float distance = static_cast<float>((dx * dx) + (dy * dy));
        if (!best.has_value() || distance < bestDistance) {
            best = view;
            bestDistance = distance;
            if (distance <= 0.0f) {
                break;
            }
        }
    }
    if (best.has_value()) {
        zoomSession_->anchorValid = true;
        zoomSession_->anchorPageIndex = best->pageIndex;
        zoomSession_->anchorPage = ScreenToPage(*best, anchor, false);
        zoomSession_->anchorCursor = anchor;
    }
    zoomSettleTimer_->start();
}

void CanvasWidget::EndZoomSession() {
    if (!zoomSession_.has_value()) {
        return;
    }
    zoomSession_.reset();
    update();
}

// --- panning ---------------------------------------------------------------

void CanvasWidget::PanBy(const QPointF& delta) {
    // Reference App::PanBy (Viewport.cpp:116-119) cancels an in-flight smooth
    // scroll before applying the delta: a precision pan (native touchpad frame
    // or a pixelDelta event) must land 1:1 and must not fight the notch chase
    // of an earlier wheel notch for the same viewport.
    StopSmoothScroll();
    const float beforeX = panX_;
    const float beforeY = panY_;
    panX_ += static_cast<float>(delta.x());
    panY_ += static_cast<float>(delta.y());
    ClampViewportPan();
    if (panX_ == beforeX && panY_ == beforeY) {
        // A zero frame or a pan the document edge clamps pins the viewport
        // where it was: nothing to paint and no chrome to refresh.
        return;
    }
    NotifyViewportChanged();
}

void CanvasWidget::CenterOnPage(std::size_t pageIndex) {
    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount()) {
        return;
    }

    const CanvasPageView view = CalculatePageView(pageIndex);
    if (!view.valid) {
        update();
        return;
    }

    // Reference App::FocusPage (Viewport.cpp:94-95).
    StopSmoothScroll();
    const QRectF canvasRect = VisibleCanvasRect();
    const qreal pageCenterY = view.rect.top() + (view.rect.height() / 2.0);
    const qreal desiredCenterY = canvasRect.top() + (canvasRect.height() / 2.0);
    panY_ += static_cast<float>(desiredCenterY - pageCenterY);
    ClampViewportPan();
    NotifyViewportChanged();
}

float CanvasWidget::ZoomReferenceCanvasWidth() const {
    // Plan step 3.2 keeps fit-to-monitor: the reference uses
    // MaximizedCanvasWidthForZoom(window, canvasWidth, sidebarWidth=0, dpi)
    // = work-area width - 2 * ScaleForDpi(8, dpi); the sidebar is a sibling
    // widget here, so it does not narrow the canvas widget's reference band.
    const QScreen* widgetScreen = screen();
    if (widgetScreen != nullptr) {
        const QRect available = widgetScreen->availableGeometry();
        if (available.width() > 0) {
            return std::max(1.0f, static_cast<float>(available.width()) - 16.0f);
        }
    }
    return std::max(1.0f, static_cast<float>(width()));
}

QRectF CanvasWidget::VisibleCanvasRect() const {
    // The Qt canvas is its own widget, so the reference frontend's reserved
    // toolbar height and maximized-frame insets do not apply here.
    return QRectF(rect());
}

void CanvasWidget::ClampViewportPan() {
    const Document& document = controller_.DocumentRef();
    const std::size_t pageCount = document.PageCount();
    if (pageCount == 0U) {
        return;
    }

    const QRectF canvasRect = VisibleCanvasRect();
    const float canvasWidth = std::max(1.0f, static_cast<float>(canvasRect.width()));
    const float canvasHeight = std::max(1.0f, static_cast<float>(canvasRect.height()));

    // The widest page and the document height are part of the cached page
    // layout, so a scroll frame no longer walks every page.
    const PageLayout& layout = EnsurePageLayout();
    const float scaledDocumentWidth = layout.widestPage * layout.scale;
    const float scaledDocumentHeight = (layout.totalPageHeight * layout.scale)
        + static_cast<float>(std::max<std::size_t>(pageCount - 1U, 0U) * kPageGap);
    const float canvasCenterX = static_cast<float>(canvasRect.left()) + (canvasWidth / 2.0f);
    const float documentLeft = canvasCenterX - (scaledDocumentWidth * 0.5f);
    const float documentTop = static_cast<float>(canvasRect.top()) + static_cast<float>(kTopInset);
    const float documentRight = canvasCenterX + (scaledDocumentWidth * 0.5f);
    const float documentBottom = documentTop + scaledDocumentHeight;

    const float horizontalSlack = std::clamp(
        canvasWidth * kSlackRatio, kHorizontalSlackMin, kHorizontalSlackMax);
    const float verticalSlack = std::clamp(
        canvasHeight * kSlackRatio, kVerticalSlackMin, kVerticalSlackMax);

    const float minPanX = (static_cast<float>(canvasRect.left()) - horizontalSlack) - documentRight;
    const float maxPanX = (static_cast<float>(canvasRect.right()) + horizontalSlack) - documentLeft;
    const float minPanY = (static_cast<float>(canvasRect.top()) - verticalSlack) - documentBottom;
    const float maxPanY = (static_cast<float>(canvasRect.bottom()) + verticalSlack) - documentTop;

    panX_ = std::clamp(panX_, minPanX, maxPanX);
    panY_ = std::clamp(panY_, minPanY, maxPanY);
}

void CanvasWidget::NotifyViewportChanged() {
    SyncFocusedPage();
    PositionOverlays();
    update();
    emit ViewportChanged();
}

void CanvasWidget::SyncFocusedPage() {
    const QRectF canvasRect = VisibleCanvasRect();
    const qreal canvasCenterY = canvasRect.center().y();
    std::optional<std::size_t> best;
    qreal bestArea = 0.0;
    qreal bestDistance = 0.0;
    const PageLayout& layout = EnsurePageLayout();
    const PageIndexRange range = PageRangeForVertical(canvasRect.top(), canvasRect.bottom());
    for (std::size_t index = range.begin; index < range.end; ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        const QRectF visible = view.rect.intersected(canvasRect);
        const qreal area = visible.width() * visible.height();
        if (!view.valid || area <= 0.0) {
            continue;
        }
        const qreal distance = std::abs(view.rect.center().y() - canvasCenterY);
        if (!best.has_value() || area > bestArea || (area == bestArea && distance < bestDistance)) {
            best = view.pageIndex;
            bestArea = area;
            bestDistance = distance;
        }
    }
    if (best.has_value()) {
        controller_.SetCurrentPageIndex(*best);
    }
}

// --- geometry --------------------------------------------------------------

const CanvasWidget::PageLayout& CanvasWidget::EnsurePageLayout() const {
    const Document& document = controller_.DocumentRef();
    const QRectF canvasRect = VisibleCanvasRect();
    const float referenceWidth = ZoomReferenceCanvasWidth();
    PageLayout& layout = pageLayout_;
    if (layout.valid
        && layout.zoom == zoom_
        && layout.canvasLeft == canvasRect.left()
        && layout.canvasTop == canvasRect.top()
        && layout.canvasWidth == canvasRect.width()
        && layout.referenceWidth == referenceWidth
        && layout.entries.size() == document.PageCount()) {
        return layout;
    }

    // Placement only: everything here is independent of the pan, which a view
    // applies later.  Rounding stays exactly the old CalculatePageViews
    // arithmetic: the page sizes are rounded once, the left offset is the
    // same float subexpression, and the tops are the same float prefix.
    const std::size_t pageCount = document.PageCount();
    layout.valid = true;
    layout.zoom = zoom_;
    layout.canvasLeft = canvasRect.left();
    layout.canvasTop = canvasRect.top();
    layout.canvasWidth = canvasRect.width();
    layout.referenceWidth = referenceWidth;
    layout.widestPage = 1.0f;
    layout.totalPageHeight = 0.0f;
    for (std::size_t index = 0; index < pageCount; ++index) {
        const Page& page = document.PageAt(index);
        layout.widestPage = std::max(layout.widestPage, page.width);
        layout.totalPageHeight += page.height;
        ++pageLayoutWork_;
    }
    const float fitScale = (referenceWidth - static_cast<float>(kZoomReferenceInset)) / layout.widestPage;
    layout.scale = std::max(kMinimumPageScale, fitScale * zoom_);

    const float canvasWidth = std::max(1.0f, static_cast<float>(canvasRect.width()));
    const float canvasCenterX = static_cast<float>(canvasRect.left()) + (canvasWidth / 2.0f);
    float top = static_cast<float>(canvasRect.top()) + static_cast<float>(kTopInset);
    layout.entries.resize(pageCount);
    for (std::size_t index = 0; index < pageCount; ++index) {
        const Page& page = document.PageAt(index);
        const int pageWidth = static_cast<int>(std::lround(page.width * layout.scale));
        const int pageHeight = static_cast<int>(std::lround(page.height * layout.scale));
        PageLayoutEntry& entry = layout.entries[index];
        entry.left = canvasCenterX - (static_cast<float>(pageWidth) / 2.0f);
        entry.top = top;
        entry.bottom = top + static_cast<float>(pageHeight);
        entry.width = pageWidth;
        entry.height = pageHeight;
        entry.valid = pageWidth > 0 && pageHeight > 0;
        top += static_cast<float>(pageHeight + kPageGap);
        ++pageLayoutWork_;
    }
    ++pageLayoutBuilds_;
    return layout;
}

void CanvasWidget::InvalidatePageLayout() {
    pageLayout_.valid = false;
}

CanvasPageView CanvasWidget::PageViewAt(const PageLayout& layout, std::size_t index) const {
    const PageLayoutEntry& entry = layout.entries[index];
    ++pageLayoutWork_;
    // The rounded pan shifts every page; left keeps the old float expression
    // (cached center minus half width, plus the pan) so the integer is
    // identical, tops add the same rounded pan to the cached prefix.
    return CanvasPageView {
        index,
        QRectF(
            static_cast<qreal>(std::lround(entry.left + panX_)),
            static_cast<qreal>(entry.top) + static_cast<qreal>(std::lround(panY_)),
            static_cast<qreal>(entry.width),
            static_cast<qreal>(entry.height)),
        layout.scale,
        entry.valid,
    };
}

CanvasWidget::PageIndexRange CanvasWidget::PageRangeForVertical(qreal top, qreal bottom) const {
    const PageLayout& layout = EnsurePageLayout();
    const qreal pan = static_cast<qreal>(std::lround(panY_));
    PageIndexRange range;
    // The cached spans are strictly increasing (every page adds its height
    // plus the gap), so an inclusive lower bound finds the first candidate.
    std::size_t low = 0;
    std::size_t high = layout.entries.size();
    while (low < high) {
        const std::size_t mid = low + ((high - low) / 2);
        ++pageLayoutWork_;
        if ((static_cast<qreal>(layout.entries[mid].bottom) + pan) < top) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    range.begin = low;
    high = layout.entries.size();
    while (low < high) {
        const std::size_t mid = low + ((high - low) / 2);
        ++pageLayoutWork_;
        if ((static_cast<qreal>(layout.entries[mid].top) + pan) <= bottom) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    range.end = low;
    return range;
}

std::vector<CanvasPageView> CanvasWidget::CalculatePageViews() const {
    const PageLayout& layout = EnsurePageLayout();
    std::vector<CanvasPageView> views;
    views.reserve(layout.entries.size());
    for (std::size_t index = 0; index < layout.entries.size(); ++index) {
        views.push_back(PageViewAt(layout, index));
    }
    return views;
}

CanvasPageView CanvasWidget::CalculatePageView(std::size_t pageIndex) const {
    const PageLayout& layout = EnsurePageLayout();
    if (pageIndex >= layout.entries.size()) {
        return {};
    }
    return PageViewAt(layout, pageIndex);
}

std::optional<CanvasPageView> CanvasWidget::HitTestPageView(const QPointF& logical) const {
    // Pages stack top to bottom without overlapping, so the page under the
    // pointer is in the binary-searched vertical range; the x test follows.
    const PageLayout& layout = EnsurePageLayout();
    const PageIndexRange range = PageRangeForVertical(logical.y(), logical.y());
    for (std::size_t index = range.begin; index < range.end; ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        if (view.valid && view.rect.contains(logical)) {
            return view;
        }
    }
    return std::nullopt;
}

Vec2 CanvasWidget::ScreenToPage(const CanvasPageView& view, const QPointF& logical, bool clampToPage) const {
    const Document& document = controller_.DocumentRef();
    if (!view.valid || view.pageIndex >= document.PageCount() || view.scale <= 0.0f) {
        return {};
    }

    const Page& page = document.PageAt(view.pageIndex);
    const float pageX = static_cast<float>(logical.x() - view.rect.left()) / view.scale;
    const float pageY = static_cast<float>(logical.y() - view.rect.top()) / view.scale;
    if (!clampToPage) {
        return { pageX, pageY };
    }
    return {
        std::clamp(pageX, 0.0f, page.width),
        std::clamp(pageY, 0.0f, page.height),
    };
}

QPointF CanvasWidget::PageToScreen(std::size_t pageIndex, Vec2 point) const {
    const CanvasPageView view = CalculatePageView(pageIndex);
    return QPointF(
        view.rect.left() + static_cast<qreal>(std::lround(point.x * view.scale)),
        view.rect.top() + static_cast<qreal>(std::lround(point.y * view.scale)));
}

// --- caches ----------------------------------------------------------------

render::PageRenderParams CanvasWidget::RenderParamsFor(const CanvasPageView& view) const {
    render::PageRenderParams params;
    params.scale = view.scale;
    params.devicePixelRatio = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
    // Committed text lays out at the logical zoom and paints 1:1 in logical
    // pixels, exactly like the live editor, so committing does not shift glyphs.
    params.textPixelRatio = 1.0f;
    // Per-page content epoch: a commit on one page invalidates only its own
    // cached surface.  The old session-global revision re-rendered every
    // visible page on the first paint after each stroke commit (a dense
    // neighbour ~1 s on the GUI thread), which compressed queued pointer
    // samples into sharp jumps at the next stroke's start.
    params.contentRevision = controller_.DocumentRef().PageEpoch(view.pageIndex);
    // In-place gesture edits on THIS page bump only the session transient
    // generation; page-scoping it keeps another page's surface cached while
    // a gesture runs elsewhere in the document.
    params.transientGeneration = controller_.PageTransientGeneration(view.pageIndex);
    params.strokeSmoothing = controller_.InputSettings().strokeSmoothing;
    params.dashLength = controller_.InputSettings().dashLength;
    params.dashGap = controller_.InputSettings().dashGap;
    // Lazy PDF page backgrounds for pages that have a PDF source and no stored
    // raster; PageRenderer asks the provider at the current raster scale.
    params.pdfBackground = pdfBackground_;
    // Dark pages: this page's background and annotation display colours.
    params.colors = DisplayColorsFor(view.pageIndex);
    // Objects being edited stay out of the committed raster cache.
    if (controller_.EditingPageIndex() == view.pageIndex) {
        if (const std::optional<std::size_t> index = controller_.EditingTextIndex(); index.has_value()) {
            params.excluded.texts.push_back(*index);
        }
        if (const std::optional<std::size_t> index = controller_.EditingLatexIndex(); index.has_value()) {
            params.excluded.latexes.push_back(*index);
        }
    }
    return params;
}

render::PageRenderParams CanvasWidget::RenderParamsForRegion(const CanvasPageView& view) const {
    render::PageRenderParams params = RenderParamsFor(view);
    // Conservative per-object bounds for the cullRect path, from the same
    // cache the eraser and selection gestures use.  The entry is keyed on the
    // page epoch plus the session transient generation, so a committed edit
    // or an in-place gesture in any view invalidates it; a warm paint over
    // existing tiles never measures the page again.
    params.objectBounds = &objectBoundsCache_.ForPage(
        controller_.DocumentRef(), view.pageIndex, controller_.TransientGeneration());
    return params;
}

render::PageDisplayColors CanvasWidget::DisplayColorsFor(std::size_t pageIndex) const {
    const Document& document = controller_.DocumentRef();
    if (darkPages_ == nullptr || pageIndex >= document.PageCount()) {
        return {};
    }
    return render::PageDisplayColors::For(darkPages_, document.PageAt(pageIndex));
}

CanvasWidget::SurfaceEntry* CanvasWidget::FindSurfaceEntry(
    std::size_t pageIndex, float scale, float devicePixelRatio) {
    const auto page = surfaces_.find(pageIndex);
    if (page == surfaces_.end()) {
        return nullptr;
    }
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(pageIndex);
    for (SurfaceEntry& entry : page->second.entries) {
        if (!entry.stale && entry.pageEpoch == epoch
            && entry.scale == scale && entry.devicePixelRatio == devicePixelRatio
            && (entry.cache.valid || entry.tiled)) {
            return &entry;
        }
    }
    return nullptr;
}

CanvasWidget::SurfaceEntry* CanvasWidget::BestFullSurfaceEntry(std::size_t pageIndex) {
    const auto page = surfaces_.find(pageIndex);
    if (page == surfaces_.end()) {
        return nullptr;
    }
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(pageIndex);
    SurfaceEntry* best = nullptr;
    for (SurfaceEntry& entry : page->second.entries) {
        if (!entry.stale && entry.pageEpoch == epoch && !entry.cache.image.isNull()
            && (best == nullptr || entry.scale > best->scale)) {
            best = &entry;
        }
    }
    return best;
}

bool CanvasWidget::EnsureTiledBackdrop(const CanvasPageView& view, const Page& page,
    std::size_t& renderBudget, bool& deferred) {
    render::PageRenderParams params = RenderParamsFor(view);
    const QSize viewSize = render::PageSurfacePixelSize(page, params);
    const double viewBytes = static_cast<double>(render::RasterBytes(viewSize.width(), viewSize.height()));
    if (!(viewBytes > 0.0)) {
        return false;
    }
    // Bytes grow with the square of the scale: start from that estimate and
    // step down until the rounded size and the edge cap agree.
    constexpr render::RasterBudget kBackdropBudget { render::kMaxRasterDimension, render::kTiledBackdropBytes };
    params.scale = view.scale
        * static_cast<float>(std::sqrt(static_cast<double>(render::kTiledBackdropBytes) / viewBytes));
    QSize size = render::PageSurfacePixelSize(page, params);
    for (int attempt = 0; attempt < 64 && !render::RasterFitsBudget(size.width(), size.height(), kBackdropBudget);
         ++attempt) {
        params.scale *= 0.95f;
        size = render::PageSurfacePixelSize(page, params);
    }
    if (!render::RasterFitsBudget(size.width(), size.height(), kBackdropBudget)) {
        return false;
    }
    // A full raster kept from a lower zoom serves when it is at least this
    // sharp; a coarser one (from a far lower zoom) would stretch visibly.
    if (const SurfaceEntry* full = BestFullSurfaceEntry(view.pageIndex);
        full != nullptr && full->scale >= params.scale * 0.95f) {
        return false;
    }
    if (const PageSnapshot* snapshot = BackgroundSnapshot(view.pageIndex); snapshot != nullptr) {
        const std::uint64_t signature = render::PageSurfaceSignature(page, params);
        if (RenderPending(view.pageIndex, PageRenderKind::Backdrop, signature)
            || QueueRender(PageRenderKind::Backdrop, 1, view, *snapshot, params, signature)) {
            return false;
        }
    }
    const std::size_t bytes = render::RasterBytes(size.width(), size.height());
    if (bytes > renderBudget) {
        deferred = true;
        return false;
    }
    renderBudget -= bytes;
    lastPaintSurfaceBytes_ += bytes;
    SurfaceEntry backdrop {
        controller_.DocumentRef().PageEpoch(view.pageIndex), params.scale, params.devicePixelRatio, {}, 0, false, {},
        false };
    render::EnsurePageSurface(backdrop.cache, page, params);
    ++surfaceRenders_;
    if (backdrop.cache.image.isNull()) {
        return false;
    }
    backdrop.cache.image.setDevicePixelRatio(params.devicePixelRatio);
    PageSurfaces& perPage = surfaces_[view.pageIndex];
    perPage.entries.push_back(std::move(backdrop));
    CapPageEntries(view.pageIndex, perPage);
    return true;
}

void CanvasWidget::CapPageEntries(std::size_t pageIndex, PageSurfaces& perPage) {
    std::vector<SurfaceEntry>& entries = perPage.entries;
    while (entries.size() > kScalesPerPage) {
        const SurfaceEntry* full = BestFullSurfaceEntry(pageIndex);
        auto victim = std::prev(entries.end());
        if (&*victim == full) {
            victim = std::prev(victim);
        }
        entries.erase(victim);
    }
}

bool CanvasWidget::PaintUnderlay(QPainter& painter, const CanvasPageView& view, const SurfaceEntry* current) {
    const auto page = surfaces_.find(view.pageIndex);
    if (page == surfaces_.end()) {
        return false;
    }
    const Page& content = controller_.DocumentRef().PageAt(view.pageIndex);
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(view.pageIndex);
    const std::vector<SurfaceEntry>& entries = page->second.entries;
    const auto usable = [&](const SurfaceEntry& entry, bool stale) {
        return &entry != current && entry.stale == stale && entry.pageEpoch == epoch
            && entry.devicePixelRatio == cachedDevicePixelRatio_;
    };
    bool drew = false;
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const auto paintLayer = [&](bool stale) {
        // Full rasters, coarsest first, so each sharper one lands on top.
        float drawnScale = -1.0f;
        for (;;) {
            const SurfaceEntry* next = nullptr;
            for (const SurfaceEntry& entry : entries) {
                if (usable(entry, stale) && !entry.tiled && !entry.cache.image.isNull() && entry.scale > drawnScale
                    && (next == nullptr || entry.scale < next->scale)) {
                    next = &entry;
                }
            }
            if (next == nullptr) {
                break;
            }
            painter.drawImage(view.rect, next->cache.image);
            drawnScale = next->scale;
            drew = true;
        }
        // Then cached tiles, which are sharper wherever they exist; the newest
        // entry lands on top.  The entry's full-page device size maps onto
        // view.rect, the same stretch as a full raster.
        for (auto entry = entries.rbegin(); entry != entries.rend(); ++entry) {
            if (!usable(*entry, stale) || !entry->tiled || entry->tiles.empty()) {
                continue;
            }
            CanvasPageView entryView = view;
            entryView.scale = entry->scale;
            const QSize entrySize = render::PageSurfacePixelSize(content, RenderParamsFor(entryView));
            const qreal scaleX = view.rect.width() / std::max(1, entrySize.width());
            const qreal scaleY = view.rect.height() / std::max(1, entrySize.height());
            for (const SurfaceEntry::Tile& tile : entry->tiles) {
                if (tile.image.isNull()) {
                    continue;
                }
                painter.drawImage(
                    QRectF(
                        view.rect.left() + (tile.deviceRect.x() * scaleX),
                        view.rect.top() + (tile.deviceRect.y() * scaleY),
                        tile.deviceRect.width() * scaleX,
                        tile.deviceRect.height() * scaleY),
                    tile.image);
                drew = true;
            }
        }
    };
    // Earlier-epoch pixels go first: any fresh raster covers them, so they
    // only show where nothing current exists yet.
    paintLayer(true);
    paintLayer(false);
    return drew;
}

bool CanvasWidget::EntryCovers(
    const SurfaceEntry& entry, const CanvasPageView& view, const Page& page, const QRect& clip) const {
    if (!entry.tiled) {
        return !entry.cache.image.isNull();
    }
    const std::optional<QRect> visible = VisiblePageDeviceRect(view, page, clip);
    if (!visible.has_value()) {
        return true;
    }
    const QSize pageSize = render::PageSurfacePixelSize(page, RenderParamsFor(view));
    const int tileSize = SurfaceTileSize(view);
    const int firstColumn = visible->left() / tileSize;
    const int lastColumn = visible->right() / tileSize;
    const int firstRow = visible->top() / tileSize;
    const int lastRow = visible->bottom() / tileSize;
    for (int row = firstRow; row <= lastRow; ++row) {
        for (int column = firstColumn; column <= lastColumn; ++column) {
            const QRect tileRect(
                column * tileSize, row * tileSize,
                std::min(tileSize, pageSize.width() - (column * tileSize)),
                std::min(tileSize, pageSize.height() - (row * tileSize)));
            const auto tile = std::find_if(entry.tiles.begin(), entry.tiles.end(),
                [&tileRect](const SurfaceEntry::Tile& candidate) { return candidate.deviceRect == tileRect; });
            if (tile == entry.tiles.end() || tile->image.isNull()) {
                return false;
            }
        }
    }
    return true;
}

void CanvasWidget::MarkPageStale(std::size_t pageIndex, std::uint64_t epochBefore, std::uint64_t epochAfter) {
    const auto page = surfaces_.find(pageIndex);
    if (page == surfaces_.end()) {
        return;
    }
    for (SurfaceEntry& entry : page->second.entries) {
        if (entry.pageEpoch == epochBefore) {
            entry.stale = true;
            entry.pageEpoch = epochAfter;
        }
    }
}

void CanvasWidget::PatchPageRasters(std::size_t pageIndex, std::uint64_t epochBefore, const QRectF& region) {
    const auto page = surfaces_.find(pageIndex);
    const Document& document = controller_.DocumentRef();
    if (page == surfaces_.end() || pageIndex >= document.PageCount() || region.isEmpty()) {
        return;
    }
    const Page& content = document.PageAt(pageIndex);
    const std::uint64_t epochAfter = document.PageEpoch(pageIndex);
    const CanvasPageView view = CalculatePageView(pageIndex);
    for (SurfaceEntry& entry : page->second.entries) {
        if (entry.stale || entry.pageEpoch != epochBefore) {
            continue;
        }
        CanvasPageView entryView = view;
        entryView.scale = entry.scale;
        const render::PageRenderParams params = RenderParamsForRegion(entryView);
        if (entry.devicePixelRatio != params.devicePixelRatio) {
            continue;
        }
        // Device pixels of the region, rounded out to the glyph alignment
        // quantum so the patch's text lands on the same subpixel phase as the
        // raster around it (the tile rule).
        const QSize pageSize = render::PageSurfacePixelSize(content, params);
        const double deviceScale = static_cast<double>(entry.scale) * static_cast<double>(params.devicePixelRatio);
        const int alignment = render::RegionAlignment(params);
        const QRect rounded = QRectF(region.x() * deviceScale, region.y() * deviceScale,
            region.width() * deviceScale, region.height() * deviceScale).toAlignedRect();
        const int left = (std::max(0, rounded.left()) / alignment) * alignment;
        const int top = (std::max(0, rounded.top()) / alignment) * alignment;
        const int right = ((rounded.left() + rounded.width() + alignment - 1) / alignment) * alignment;
        const int bottom = ((rounded.top() + rounded.height() + alignment - 1) / alignment) * alignment;
        const QRect device = QRect(left, top, right - left, bottom - top).intersected(QRect(QPoint(0, 0), pageSize));
        const std::uint64_t signature = render::PageSurfaceSignature(content, RenderParamsFor(entryView));
        bool patched = true;
        if (!entry.tiled) {
            QImage& image = entry.cache.image;
            patched = !image.isNull() && image.size() == pageSize;
            if (patched && !device.isEmpty()) {
                const QImage patch = render::RenderPageSurfaceRegionPixels(content, params, device);
                patched = !patch.isNull();
                if (patched) {
                    // Device-pixel placement: the raster carries the DPR, so
                    // paint it at 1 for the copy.
                    const qreal rasterDpr = image.devicePixelRatio();
                    image.setDevicePixelRatio(1.0);
                    QPainter painter(&image);
                    painter.setCompositionMode(QPainter::CompositionMode_Source);
                    painter.drawImage(device.topLeft(), patch);
                    painter.end();
                    image.setDevicePixelRatio(rasterDpr);
                    ++surfacePatches_;
                }
            }
            if (patched) {
                entry.cache.signature = signature;
            }
        } else {
            for (SurfaceEntry::Tile& tile : entry.tiles) {
                const QRect part = device.intersected(tile.deviceRect);
                if (tile.image.isNull() || part.isEmpty()) {
                    continue;
                }
                const QImage patch = render::RenderPageSurfaceRegionPixels(content, params, part);
                if (patch.isNull() || tile.image.size() != tile.deviceRect.size()) {
                    patched = false;
                    break;
                }
                // Device-pixel placement: tiles carry the DPR, so paint at 1.
                const qreal tileDpr = tile.image.devicePixelRatio();
                tile.image.setDevicePixelRatio(1.0);
                QPainter painter(&tile.image);
                painter.setCompositionMode(QPainter::CompositionMode_Source);
                painter.drawImage(part.topLeft() - tile.deviceRect.topLeft(), patch);
                painter.end();
                tile.image.setDevicePixelRatio(tileDpr);
                ++surfacePatches_;
            }
            if (patched) {
                entry.tileSignature = signature;
            }
        }
        if (patched) {
            entry.pageEpoch = epochAfter;
        }
    }
}

std::optional<CanvasWidget::EditTarget> CanvasWidget::CurrentEditTarget() const {
    if (const PageText* text = controller_.EditingTextObject(); text != nullptr) {
        return EditTarget { false, text->id };
    }
    if (const PageLatex* latex = controller_.EditingLatexObject(); latex != nullptr) {
        return EditTarget { true, latex->id };
    }
    return std::nullopt;
}

QRectF CanvasWidget::EditTargetRegion(std::size_t pageIndex, const EditTarget& target) const {
    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount()) {
        return {};
    }
    const Page& page = document.PageAt(pageIndex);
    const auto find = [&target](const auto& objects) -> std::optional<std::size_t> {
        for (std::size_t index = 0; index < objects.size(); ++index) {
            if (objects[index].id == target.id) {
                return index;
            }
        }
        return std::nullopt;
    };
    const std::optional<std::size_t> index = target.latex ? find(page.latexes) : find(page.texts);
    if (!index.has_value()) {
        return {};
    }
    const std::optional<QRectF> bounds = PendingEraseObjectBounds(
        pageIndex, ObjectRef { pageIndex, target.latex ? ObjectKind::Latex : ObjectKind::Text, *index });
    // Same slack as the erase patch: glyph overhang can pass the measured box.
    return bounds.has_value() ? bounds->adjusted(-4.0, -4.0, 4.0, 4.0) : QRectF();
}

template <typename Transition>
void CanvasWidget::RunEditTransition(std::size_t pageIndex, Transition&& transition) {
    // Beginning an edit takes the object out of the page's rasters (its editor
    // draws it), and ending one puts it back; creating and ending also bump
    // the page epoch.  Left to the paint path, the epoch bump dropped every
    // raster of the page and showed it blank until the worker re-rendered it,
    // and the exclusion change re-rendered the whole page inline.  Only the
    // object's bounds change, so patch those, as CommitErase does.  The
    // transition may also settle an edit open on another page first.
    const Document& document = controller_.DocumentRef();
    const std::optional<EditTarget> before = CurrentEditTarget();
    const std::size_t beforePage = controller_.EditingPageIndex();
    const std::array<std::size_t, 2> pages { pageIndex, beforePage };
    const std::size_t pageCount = before.has_value() && beforePage != pageIndex ? 2U : 1U;
    std::array<std::uint64_t, 2> epochsBefore {};
    for (std::size_t slot = 0; slot < pageCount; ++slot) {
        epochsBefore[slot] = pages[slot] < document.PageCount() ? document.PageEpoch(pages[slot]) : 0U;
    }
    // NotifyDocumentChanged (a commit's SessionChanged) leaves these pages'
    // rasters and damage to this function.
    std::vector<std::size_t> outerCommitting = std::exchange(committingPages_,
        std::vector<std::size_t>(pages.begin(), pages.begin() + static_cast<std::ptrdiff_t>(pageCount)));
    std::forward<Transition>(transition)();
    committingPages_ = std::move(outerCommitting);

    const std::optional<EditTarget> after = CurrentEditTarget();
    const std::size_t afterPage = controller_.EditingPageIndex();
    const Document& current = controller_.DocumentRef();
    for (std::size_t slot = 0; slot < pageCount; ++slot) {
        const std::size_t page = pages[slot];
        if (page >= current.PageCount()) {
            continue;
        }
        QRectF region;
        if (before.has_value() && beforePage == page) {
            region |= EditTargetRegion(page, *before);
        }
        if (after.has_value() && afterPage == page) {
            region |= EditTargetRegion(page, *after);
        }
        const std::uint64_t epochAfter = current.PageEpoch(page);
        PatchPageRasters(page, epochsBefore[slot], region);
        if (epochAfter != epochsBefore[slot]) {
            // Rasters that could not take the patch stay as underlay.
            MarkPageStale(page, epochsBefore[slot], epochAfter);
        }
        if (page < knownPageEpochs_.size()) {
            knownPageEpochs_[page] = epochAfter;
        }
        const CanvasPageView view = CalculatePageView(page);
        if (view.valid && FindSurfaceEntry(page, view.scale, cachedDevicePixelRatio_) == nullptr) {
            update(view.rect.toAlignedRect().intersected(rect()));
        } else if (!region.isEmpty()) {
            update(PageRegionDirtyRect(page, region));
        }
    }
}

// --- background rendering --------------------------------------------------

void CanvasWidget::SetBackgroundRendering(bool enabled) {
    if (enabled == (renderQueue_ != nullptr)) {
        return;
    }
    if (enabled) {
        // The worker only posts a wake-up; results are applied on this thread.
        renderQueue_ = std::make_unique<PageRenderQueue>([this]() {
            QMetaObject::invokeMethod(this, [this]() { ApplyRenderResults(); }, Qt::QueuedConnection);
        });
    } else {
        renderQueue_.reset();
        pendingRenders_.clear();
        pageSnapshots_.clear();
        committedInk_.clear();
    }
    update();
}

void CanvasWidget::FinishPendingRenders() {
    if (renderQueue_ == nullptr) {
        return;
    }
    renderQueue_->WaitIdle();
    ApplyRenderResults();
}

const CanvasWidget::PageSnapshot* CanvasWidget::BackgroundSnapshot(std::size_t pageIndex) {
    const Document& document = controller_.DocumentRef();
    if (renderQueue_ == nullptr || pageIndex >= document.PageCount()) {
        return nullptr;
    }
    // Right after an in-place edit (stale rasters still underneath) and while
    // a text or formula is being edited, the page renders inline as before:
    // the underlay shows the previous content, so waiting a few frames for
    // the worker would show an undone or moved object at its old place, or
    // the edited text twice.
    // EditingPageIndex() is the current page when nothing is being edited.
    if ((controller_.EditingTextIndex().has_value() || controller_.EditingLatexIndex().has_value())
        && controller_.EditingPageIndex() == pageIndex) {
        return nullptr;
    }
    if (const auto page = surfaces_.find(pageIndex); page != surfaces_.end()
        && std::any_of(page->second.entries.begin(), page->second.entries.end(),
            [](const SurfaceEntry& entry) { return entry.stale; })) {
        return nullptr;
    }
    const std::uint64_t epoch = document.PageEpoch(pageIndex);
    const std::uint64_t transient = controller_.PageTransientGeneration(pageIndex);
    for (const PageSnapshot& snapshot : pageSnapshots_) {
        if (snapshot.pageIndex == pageIndex && snapshot.epoch == epoch && snapshot.transient == transient) {
            return snapshot.page != nullptr ? &snapshot : nullptr;
        }
    }
    std::erase_if(pageSnapshots_, [pageIndex](const PageSnapshot& snapshot) { return snapshot.pageIndex == pageIndex; });
    // Visible pages plus the prefetch margin; anything older is cheap to retake.
    constexpr std::size_t kMaxPageSnapshots = 16;
    if (pageSnapshots_.size() >= kMaxPageSnapshots) {
        pageSnapshots_.erase(pageSnapshots_.begin());
    }
    const Page& page = document.PageAt(pageIndex);
    PageSnapshot snapshot { pageIndex, epoch, transient, {}, {} };
    // Formulas (display or inline) render on the worker too: MicroTeX runs
    // under its engine lock (latex::detail::EngineMutex).
    bool offThread = true;
    if (pdfBackground_ != nullptr && page.raster.pixels.empty()
        && page.sourcePdfSourceIndex >= 0 && page.sourcePdfPageIndex >= 0) {
        offThread = pdfBackground_->ThreadSource(page.sourcePdfSourceIndex, page.sourcePdfPageIndex, 1.0f) != nullptr;
    }
    if (offThread) {
        if (!page.texts.empty()) {
            // The bundled text fonts register on this thread, before a worker
            // lays out the page's text.
            text::WarmTextFonts();
        }
        snapshot.page = std::make_shared<const Page>(page);
        snapshot.bounds = std::make_shared<const render::PageObjectBounds>(
            objectBoundsCache_.ForPage(document, pageIndex, controller_.TransientGeneration()));
    }
    pageSnapshots_.push_back(std::move(snapshot));
    return pageSnapshots_.back().page != nullptr ? &pageSnapshots_.back() : nullptr;
}

bool CanvasWidget::RenderPending(
    std::size_t pageIndex, PageRenderKind kind, std::uint64_t signature, const QRect& tile) const {
    return std::any_of(pendingRenders_.begin(), pendingRenders_.end(), [&](const PendingRender& pending) {
        return pending.pageIndex == pageIndex && pending.kind == kind && pending.signature == signature
            && pending.tile == tile;
    });
}

bool CanvasWidget::AnyRenderPending(std::size_t pageIndex) const {
    return std::any_of(pendingRenders_.begin(), pendingRenders_.end(),
        [pageIndex](const PendingRender& pending) { return pending.pageIndex == pageIndex; });
}

bool CanvasWidget::QueueRender(PageRenderKind kind, int priority, const CanvasPageView& view,
    const PageSnapshot& snapshot, render::PageRenderParams params, std::uint64_t signature,
    std::vector<QRect> tiles, const QRect& pdfRegion) {
    PageRenderJob job;
    job.kind = kind;
    job.priority = priority;
    job.pageIndex = view.pageIndex;
    job.pageEpoch = snapshot.epoch;
    job.signature = signature;
    job.scale = params.scale;
    job.devicePixelRatio = params.devicePixelRatio;
    job.page = snapshot.page;
    job.bounds = snapshot.bounds;
    const Page& page = *snapshot.page;
    if (params.pdfBackground != nullptr && page.raster.pixels.empty()
        && page.sourcePdfSourceIndex >= 0 && page.sourcePdfPageIndex >= 0) {
        // PaintPageBackground asks for the background at the device scale.
        job.pdf = params.pdfBackground->ThreadSource(page.sourcePdfSourceIndex, page.sourcePdfPageIndex,
            std::max(0.01f, params.scale * params.devicePixelRatio));
        if (job.pdf == nullptr) {
            return false;
        }
        job.pdfOwner = params.pdfBackground;
    }
    params.pdfBackground = nullptr;
    params.objectBounds = nullptr;
    params.pdfBackgroundRegion.reset();
    job.params = std::move(params);
    job.pdfRegion = pdfRegion;
    std::vector<QRect> pendingTiles = kind == PageRenderKind::Tiles ? tiles : std::vector<QRect> { QRect() };
    job.tiles = std::move(tiles);
    const std::uint64_t id = renderQueue_->Enqueue(std::move(job));
    for (const QRect& tile : pendingTiles) {
        pendingRenders_.push_back(PendingRender { id, view.pageIndex, kind, signature, tile });
    }
    return true;
}

void CanvasWidget::CancelStaleRenders(std::size_t nearbyBegin, std::size_t nearbyEnd, float scale) {
    if (renderQueue_ == nullptr) {
        return;
    }
    const Document& document = controller_.DocumentRef();
    const std::vector<PageRenderJob> cancelled = renderQueue_->CancelIf([&](const PageRenderJob& job) {
        return job.pageIndex < nearbyBegin || job.pageIndex >= nearbyEnd || job.pageIndex >= document.PageCount()
            || job.pageEpoch != document.PageEpoch(job.pageIndex)
            || (job.kind != PageRenderKind::Backdrop && job.scale != scale);
    });
    for (const PageRenderJob& job : cancelled) {
        std::erase_if(pendingRenders_, [&job](const PendingRender& pending) { return pending.id == job.id; });
    }
}

void CanvasWidget::PrefetchNearbyPages(
    std::size_t nearbyBegin, std::size_t nearbyEnd, std::size_t visibleBegin, std::size_t visibleEnd) {
    if (renderQueue_ == nullptr || zoomSession_.has_value()) {
        return;
    }
    const Document& document = controller_.DocumentRef();
    const PageLayout& layout = EnsurePageLayout();
    for (std::size_t index = nearbyBegin; index < nearbyEnd && index < document.PageCount(); ++index) {
        if (index >= visibleBegin && index < visibleEnd) {
            continue;
        }
        const CanvasPageView view = PageViewAt(layout, index);
        const Page& page = document.PageAt(index);
        // Tiled pages fill their tiles once they are in view.
        if (!view.valid || !PageSurfaceFits(view, page)) {
            continue;
        }
        const render::PageRenderParams params = RenderParamsFor(view);
        const std::uint64_t signature = render::PageSurfaceSignature(page, params);
        if (const SurfaceEntry* entry = FindSurfaceEntry(index, view.scale, params.devicePixelRatio);
            entry != nullptr && !entry->tiled && entry->cache.signature == signature && !entry->cache.image.isNull()) {
            continue;
        }
        if (RenderPending(index, PageRenderKind::Surface, signature)) {
            continue;
        }
        if (const PageSnapshot* snapshot = BackgroundSnapshot(index); snapshot != nullptr) {
            QueueRender(PageRenderKind::Surface, 3, view, *snapshot, params, signature);
        }
    }
}

void CanvasWidget::ApplyRenderResults() {
    if (renderQueue_ == nullptr) {
        return;
    }
    std::vector<PageRenderResult> results = renderQueue_->TakeResults();
    if (results.empty()) {
        return;
    }
    const Document& document = controller_.DocumentRef();
    QRegion dirty;
    for (PageRenderResult& result : results) {
        PageRenderJob& job = result.job;
        std::erase_if(pendingRenders_, [&job](const PendingRender& pending) { return pending.id == job.id; });
        if (job.pdf != nullptr && pdfBackground_ != nullptr && pdfBackground_ == job.pdfOwner) {
            // Later GUI-side patches crop the same PDF pixels these tiles used.
            pdfBackground_->AdoptRendered(*job.pdf);
        }
        if (job.pageIndex >= document.PageCount() || document.PageEpoch(job.pageIndex) != job.pageEpoch
            || job.devicePixelRatio != cachedDevicePixelRatio_) {
            continue;
        }
        // A result renders the content it was queued for; drop it when the
        // page's raster inputs (an edit, a setting, the editing exclusion)
        // have moved on since.
        const CanvasPageView view = CalculatePageView(job.pageIndex);
        if (!view.valid) {
            continue;
        }
        CanvasPageView jobView = view;
        jobView.scale = job.scale;
        const Page& page = document.PageAt(job.pageIndex);
        if (render::PageSurfaceSignature(page, RenderParamsFor(jobView)) != job.signature) {
            continue;
        }
        PageSurfaces& perPage = surfaces_[job.pageIndex];
        const auto fresh = [&job](const SurfaceEntry& entry) {
            return !entry.stale && entry.pageEpoch == job.pageEpoch && entry.scale == job.scale
                && entry.devicePixelRatio == job.devicePixelRatio;
        };
        switch (job.kind) {
        case PageRenderKind::Tiles: {
            const auto entry = std::find_if(perPage.entries.begin(), perPage.entries.end(),
                [&](const SurfaceEntry& candidate) {
                    return fresh(candidate) && candidate.tiled && candidate.tileSignature == job.signature;
                });
            if (entry == perPage.entries.end()) {
                break;
            }
            for (std::size_t index = 0; index < job.tiles.size() && index < result.tiles.size(); ++index) {
                const QRect& tileRect = job.tiles[index];
                const bool present = std::any_of(entry->tiles.begin(), entry->tiles.end(),
                    [&tileRect](const SurfaceEntry::Tile& tile) { return tile.deviceRect == tileRect; });
                if (!present) {
                    entry->tiles.push_back(SurfaceEntry::Tile { tileRect, std::move(result.tiles[index]) });
                    ++surfaceRenders_;
                    // Only the tile's own pixels change (ring tiles off screen
                    // change none); a pixel of margin covers rounding.
                    const qreal dpr = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
                    dirty += QRectF(view.rect.left() + (tileRect.x() / dpr), view.rect.top() + (tileRect.y() / dpr),
                        tileRect.width() / dpr, tileRect.height() / dpr)
                                 .toAlignedRect()
                                 .adjusted(-1, -1, 1, 1)
                                 .intersected(view.rect.toAlignedRect())
                                 .intersected(rect());
                }
            }
            continue;
        }
        case PageRenderKind::Surface: {
            auto entry = std::find_if(perPage.entries.begin(), perPage.entries.end(),
                [&](const SurfaceEntry& candidate) { return fresh(candidate) && !candidate.tiled; });
            if (entry == perPage.entries.end()) {
                ++surfaceScaleMisses_;
                perPage.entries.insert(perPage.entries.begin(),
                    SurfaceEntry { job.pageEpoch, job.scale, job.devicePixelRatio, {}, 0, false, {}, false });
                CapPageEntries(job.pageIndex, perPage);
                entry = perPage.entries.begin();
            }
            render::PageSurfaceCache& cache = entry->cache;
            if (result.surface.isNull()) {
                cache.failed = true;
                cache.failedSignature = job.signature;
            } else {
                cache.image = std::move(result.surface);
                cache.signature = job.signature;
                cache.valid = true;
                cache.failed = false;
                cache.failedSignature = 0;
            }
            ++surfaceRenders_;
            break;
        }
        case PageRenderKind::Backdrop: {
            const SurfaceEntry* best = BestFullSurfaceEntry(job.pageIndex);
            if (result.surface.isNull() || (best != nullptr && best->scale >= job.scale * 0.95f)) {
                break;
            }
            render::PageSurfaceCache cache;
            cache.image = std::move(result.surface);
            cache.signature = job.signature;
            cache.valid = true;
            perPage.entries.push_back(
                SurfaceEntry { job.pageEpoch, job.scale, job.devicePixelRatio, std::move(cache), 0, false, {}, false });
            CapPageEntries(job.pageIndex, perPage);
            ++surfaceRenders_;
            break;
        }
        case PageRenderKind::Thumbnail:
            break;  // sidebar jobs; the canvas never queues them
        }
        dirty += view.rect.toAlignedRect().intersected(rect());
    }
    if (!dirty.isEmpty()) {
        update(dirty);
    }
}

bool CanvasWidget::PageSurfaceFits(const CanvasPageView& view, const Page& page) const {
    const QSize size = render::PageSurfacePixelSize(page, RenderParamsFor(view));
    return render::RasterFitsBudget(size.width(), size.height());
}

std::optional<QRect> CanvasWidget::VisiblePageDeviceRect(
    const CanvasPageView& view, const Page& page, const QRect& clip) const {
    if (!view.valid || view.rect.isEmpty()) {
        return std::nullopt;
    }
    const QRectF visible = view.rect.intersected(QRectF(clip));
    if (visible.isEmpty()) {
        return std::nullopt;
    }
    // Full-page device size and view size can differ by one pixel because each
    // rounds independently; scale the logical offsets by their ratio so the
    // visible region lands on the same pixels the full surface covers.
    const QSize pageSize = render::PageSurfacePixelSize(page, RenderParamsFor(view));
    const double scaleX = static_cast<double>(pageSize.width()) / std::max(1.0, view.rect.width());
    const double scaleY = static_cast<double>(pageSize.height()) / std::max(1.0, view.rect.height());
    const QRect device(
        static_cast<int>(std::floor((visible.left() - view.rect.left()) * scaleX)),
        static_cast<int>(std::floor((visible.top() - view.rect.top()) * scaleY)),
        static_cast<int>(std::ceil((visible.right() - visible.left()) * scaleX)),
        static_cast<int>(std::ceil((visible.bottom() - visible.top()) * scaleY)));
    const QRect clamped = device.intersected(QRect(QPoint(0, 0), pageSize));
    if (clamped.isEmpty()) {
        return std::nullopt;
    }
    return clamped;
}

int CanvasWidget::SurfaceTileSize(const CanvasPageView& view) const {
    return render::PageTileSize(RenderParamsFor(view));
}

void CanvasWidget::EnsureVisibleTiles(SurfaceEntry& entry, const CanvasPageView& view, const Page& page,
    const QRect& visibleDeviceRect, std::uint64_t signature, std::size_t& renderBudget, bool& deferred) {
    // Tiles of the same content epoch under another signature: a render input
    // changed in place (an edit exclusion toggled, a stroke setting).  Those
    // replace what is on screen right now, so they render inline as before;
    // only tiles for new areas and scales go to the worker.
    const bool inputsChanged = entry.tileSignature != signature && !entry.tiles.empty();
    if (entry.tileSignature != signature) {
        // A committed change (or any signature input) invalidates every tile of
        // the page; they are excerpts of the same content.
        entry.tiles.clear();
        entry.tileSignature = signature;
    }
    const QSize pageSize = render::PageSurfacePixelSize(page, RenderParamsFor(view));
    const QRect visible = visibleDeviceRect.intersected(QRect(QPoint(0, 0), pageSize));
    if (visible.isEmpty()) {
        return;
    }
    const int tileSize = SurfaceTileSize(view);
    const int firstColumn = visible.left() / tileSize;
    const int lastColumn = visible.right() / tileSize;
    const int firstRow = visible.top() / tileSize;
    const int lastRow = visible.bottom() / tileSize;
    if (const PageSnapshot* snapshot = inputsChanged ? nullptr : BackgroundSnapshot(view.pageIndex);
        snapshot != nullptr) {
        // Off the GUI thread: queue the missing visible tiles, then the ring
        // of tiles around them (one job per side, so each PDF background
        // region stays a strip) so a pan finds its next tiles ready.  Nothing
        // here waits; the paint draws the page's other rasters under the gaps.
        const int lastGridColumn = (pageSize.width() - 1) / tileSize;
        const int lastGridRow = (pageSize.height() - 1) / tileSize;
        // 0 = in view, then top, bottom, left and right of it.
        std::array<std::vector<QRect>, 5> groups;
        std::array<QRect, 5> bounds;
        for (int row = std::max(0, firstRow - 1); row <= std::min(lastGridRow, lastRow + 1); ++row) {
            for (int column = std::max(0, firstColumn - 1); column <= std::min(lastGridColumn, lastColumn + 1);
                 ++column) {
                const QRect tileRect(
                    column * tileSize, row * tileSize,
                    std::min(tileSize, pageSize.width() - (column * tileSize)),
                    std::min(tileSize, pageSize.height() - (row * tileSize)));
                if (tileRect.isEmpty()
                    || std::any_of(entry.tiles.begin(), entry.tiles.end(),
                        [&tileRect](const SurfaceEntry::Tile& tile) { return tile.deviceRect == tileRect; })
                    || RenderPending(view.pageIndex, PageRenderKind::Tiles, signature, tileRect)) {
                    continue;
                }
                const std::size_t group = row < firstRow ? 1U
                    : row > lastRow                      ? 2U
                    : column < firstColumn               ? 3U
                    : column > lastColumn                ? 4U
                                                         : 0U;
                groups[group].push_back(tileRect);
                bounds[group] |= tileRect;
            }
        }
        const render::PageRenderParams params = RenderParamsFor(view);
        bool queued = true;
        for (std::size_t group = 0; group < groups.size() && queued; ++group) {
            if (!groups[group].empty()) {
                queued = QueueRender(PageRenderKind::Tiles, group == 0U ? 0 : 2, view, *snapshot, params, signature,
                    std::move(groups[group]), bounds[group]);
            }
        }
        if (queued) {
            TrimEntryTiles(entry, visible);
            return;
        }
    }
    // Pick the missing tiles this paint can afford first, so the PDF
    // background below is rendered for exactly their bounds.
    std::vector<QRect> wanted;
    QRect wantedBounds;
    for (int row = firstRow; row <= lastRow; ++row) {
        for (int column = firstColumn; column <= lastColumn; ++column) {
            const QRect tileRect(
                column * tileSize, row * tileSize,
                std::min(tileSize, pageSize.width() - (column * tileSize)),
                std::min(tileSize, pageSize.height() - (row * tileSize)));
            if (tileRect.isEmpty()) {
                continue;
            }
            const auto existing = std::find_if(entry.tiles.begin(), entry.tiles.end(),
                [&tileRect](const SurfaceEntry::Tile& tile) { return tile.deviceRect == tileRect; });
            if (existing != entry.tiles.end()) {
                // Present tiles are current; a null image records a refused or
                // failed render so it is not retried every paint.
                continue;
            }
            const std::size_t bytes = render::RasterBytes(tileRect.width(), tileRect.height());
            if (bytes > renderBudget) {
                deferred = true;
                continue;
            }
            renderBudget -= bytes;
            lastPaintSurfaceBytes_ += bytes;
            wanted.push_back(tileRect);
            wantedBounds |= tileRect;
        }
    }
    if (!wanted.empty()) {
        render::PageRenderParams params = RenderParamsForRegion(view);
        if (params.pdfBackground != nullptr) {
            // One PDFium render feeds every new tile, so a glyph split by a
            // tile boundary is never re-rasterized with a different subpixel
            // phase.  It covers the whole tiles, not only the visible part:
            // a tile is cached complete, and a pan later shows the rest of it.
            params.pdfBackgroundRegion = wantedBounds;
        }
        for (const QRect& tileRect : wanted) {
            QImage image = render::RenderPageSurfaceRegionPixels(page, params, tileRect);
            ++surfaceRenders_;
            if (!image.isNull()) {
                // Tagged like the full surface so BlitSurface copies it 1:1.
                image.setDevicePixelRatio(params.devicePixelRatio);
            }
            entry.tiles.push_back(SurfaceEntry::Tile { tileRect, std::move(image) });
        }
    }
    TrimEntryTiles(entry, visible);
}

void CanvasWidget::TrimEntryTiles(SurfaceEntry& entry, const QRect& visibleDeviceRect) {
    // Keep the visible tiles (the viewport must stay covered) and only drop
    // excerpts the user has panned away from when this page alone exceeds its
    // share of the canvas budget.
    std::size_t bytes = 0;
    for (const SurfaceEntry::Tile& tile : entry.tiles) {
        if (!tile.image.isNull()) {
            bytes += static_cast<std::size_t>(tile.image.sizeInBytes());
        }
    }
    const std::size_t pageTileBudget = render::kCanvasSurfaceCacheBytes * 3U / 4U;
    while (bytes > pageTileBudget) {
        auto farthest = entry.tiles.end();
        double farthestDistance = -1.0;
        for (auto tile = entry.tiles.begin(); tile != entry.tiles.end(); ++tile) {
            if (tile->image.isNull() || tile->deviceRect.intersects(visibleDeviceRect)) {
                continue;
            }
            const QPoint tileCenter = tile->deviceRect.center();
            const QPoint visibleCenter = visibleDeviceRect.center();
            const double dx = tileCenter.x() - visibleCenter.x();
            const double dy = tileCenter.y() - visibleCenter.y();
            const double distance = (dx * dx) + (dy * dy);
            if (distance > farthestDistance) {
                farthestDistance = distance;
                farthest = tile;
            }
        }
        if (farthest == entry.tiles.end()) {
            break;
        }
        bytes -= static_cast<std::size_t>(farthest->image.sizeInBytes());
        entry.tiles.erase(farthest);
    }
}

// Blit rules (cached page rasters are 1:1 device-pixel copies, never resamples):
//  - A full-page surface is sized scale * DPR device pixels and tagged with the
//    DPR. When its tagged size equals the view's, it is drawn with the point
//    overload at view.rect.topLeft() and SmoothPixmapTransform off, so the
//    painter copies pixels 1:1. Drawing it into the target rect instead would
//    resample the whole (up to ~8 MP) image every frame.
//  - When the raster is not at this view's scale (a zoom-session snapshot, or a
//    deferred replacement) it is drawn into view.rect and resampled: the DPR
//    alone does not prove the raster's scale.
//  - A tiled surface holds raw device-pixel excerpts whose origin is an integer
//    pixel of the full-page raster. Each tile is drawn with an explicit logical
//    rect of device size / DPR, keeping the copy 1:1; the tile origin adds to
//    the same device-pixel fraction the full surface would have. If some tiles
//    are still pending (deferred by the render budget), every other cached
//    raster of the page is painted underneath (PaintUnderlay) so no hole shows
//    while they fill in.
bool CanvasWidget::BlitSurface(QPainter& painter, const CanvasPageView& view, const SurfaceEntry& entry,
    const QRect& clip) {
    const qreal dpr = cachedDevicePixelRatio_ > 0.0 ? cachedDevicePixelRatio_ : 1.0;
    if (!entry.cache.image.isNull()) {
        const qreal rasterDpr = entry.cache.image.devicePixelRatio() > 0.0
            ? entry.cache.image.devicePixelRatio()
            : 1.0;
        const bool rasterMatchesView = std::abs(rasterDpr - dpr) < 0.001
            && std::abs((entry.cache.image.width() / rasterDpr) - view.rect.width()) < 1.0
            && std::abs((entry.cache.image.height() / rasterDpr) - view.rect.height()) < 1.0;
        if (rasterMatchesView) {
            painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
            painter.drawImage(view.rect.topLeft(), entry.cache.image);
        } else {
            painter.drawImage(view.rect, entry.cache.image);
        }
        return true;
    }
    if (entry.tiles.empty()) {
        return false;
    }

    // Pending tiles: the page's other rasters underneath, stretched into place.
    if (!EntryCovers(entry, view, controller_.DocumentRef().PageAt(view.pageIndex), clip)) {
        PaintUnderlay(painter, view, &entry);
    }

    // Tile edges are integer device pixels of the page raster, and the raster
    // engine rounds a scaled image's target origin half away from zero.  With
    // a fractional DPR the page origin (plus the widget's own offset in the
    // window) can land on half a device pixel, so a tile left of the zero
    // crossing rounded one way and its right neighbour the other, leaving one
    // device column or row of canvas between them.  Snap the page origin to a
    // device pixel in the painter's full device mapping and place every tile
    // at an exact device offset from it; tiles carry the DPR, so each copies
    // 1:1 into exactly its own pixels.
    const QTransform toDevice = painter.deviceTransform();
    const qreal scaleX = toDevice.m11() > 0.0 ? toDevice.m11() : dpr;
    const qreal scaleY = toDevice.m22() > 0.0 ? toDevice.m22() : dpr;
    const qreal deviceLeft = std::floor((view.rect.left() * scaleX) + toDevice.dx() + 0.5);
    const qreal deviceTop = std::floor((view.rect.top() * scaleY) + toDevice.dy() + 0.5);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    for (const SurfaceEntry::Tile& tile : entry.tiles) {
        if (!tile.image.isNull()) {
            painter.drawImage(
                QPointF((deviceLeft + tile.deviceRect.x() - toDevice.dx()) / scaleX,
                    (deviceTop + tile.deviceRect.y() - toDevice.dy()) / scaleY),
                tile.image);
        }
    }
    return true;
}

void CanvasWidget::PaintCommittedInk(QPainter& painter, const CanvasPageView& view, const Page& page) {
    const auto found = committedInk_.find(view.pageIndex);
    if (found == committedInk_.end()) {
        return;
    }
    std::vector<Stroke>& strokes = found->second;
    const float dpr = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
    const float deviceScale = view.scale * dpr;
    const QSize pageSize = render::PageSurfacePixelSize(page, RenderParamsFor(view));
    // Device rect of the stroke on this page's current raster (the margin
    // CommitStroke composites with).
    const auto deviceBounds = [&](const Stroke& stroke) -> std::optional<QRect> {
        float minX = 0.0f;
        float minY = 0.0f;
        float maxX = 0.0f;
        float maxY = 0.0f;
        if (!StrokeBounds(stroke, &minX, &minY, &maxX, &maxY)) {
            return std::nullopt;
        }
        const float margin = stroke.style.width * 0.5f + 4.0f;
        return QRectF(static_cast<qreal>((minX - margin) * deviceScale), static_cast<qreal>((minY - margin) * deviceScale),
            static_cast<qreal>((maxX - minX + (margin * 2.0f)) * deviceScale),
            static_cast<qreal>((maxY - minY + (margin * 2.0f)) * deviceScale))
            .toAlignedRect()
            .intersected(QRect(QPoint(0, 0), pageSize));
    };
    const auto onPage = [&page](const Stroke& stroke) {
        // Newest strokes sit at the back.  An undo, erase or move leaves no
        // identical stroke, and the ink must go with it.
        return std::any_of(page.strokes.rbegin(), page.strokes.rend(), [&stroke](const Stroke& candidate) {
            return candidate.points.size() == stroke.points.size() && candidate.style.color == stroke.style.color
                && candidate.style.width == stroke.style.width && candidate.pressures == stroke.pressures
                && std::equal(candidate.points.begin(), candidate.points.end(), stroke.points.begin(),
                    [](const Vec2& a, const Vec2& b) { return a.x == b.x && a.y == b.y; });
        });
    };
    // Rasters stamped with the page's current content: the commit composited
    // the stroke into them, or they rendered after it.
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(view.pageIndex);
    std::vector<const SurfaceEntry*> fresh;
    if (const auto pageSurfaces = surfaces_.find(view.pageIndex); pageSurfaces != surfaces_.end()) {
        for (const SurfaceEntry& entry : pageSurfaces->second.entries) {
            if (!entry.stale && entry.pageEpoch == epoch && entry.devicePixelRatio == cachedDevicePixelRatio_) {
                fresh.push_back(&entry);
            }
        }
    }
    // A full raster (the tiled backdrop, another scale) covers the whole
    // page, and the underlay paints it wherever tiles are missing.
    const bool freshFull = std::any_of(fresh.begin(), fresh.end(),
        [](const SurfaceEntry* entry) { return !entry->tiled && !entry->cache.image.isNull(); });
    const auto covered = [&](const Stroke& stroke) {
        if (freshFull) {
            return true;
        }
        const std::optional<QRect> bounds = deviceBounds(stroke);
        if (!bounds.has_value() || bounds->isEmpty()) {
            return true;
        }
        const int tileSize = SurfaceTileSize(view);
        return std::any_of(fresh.begin(), fresh.end(), [&](const SurfaceEntry* entry) {
            if (!entry->tiled || entry->scale != view.scale) {
                return false;
            }
            for (int row = bounds->top() / tileSize; row <= bounds->bottom() / tileSize; ++row) {
                for (int column = bounds->left() / tileSize; column <= bounds->right() / tileSize; ++column) {
                    const QPoint origin(column * tileSize, row * tileSize);
                    if (std::none_of(entry->tiles.begin(), entry->tiles.end(), [&origin](const SurfaceEntry::Tile& tile) {
                            return tile.deviceRect.topLeft() == origin && !tile.image.isNull();
                        })) {
                        return false;
                    }
                }
            }
            return true;
        });
    };
    strokes.erase(std::remove_if(strokes.begin(), strokes.end(),
                      [&](const Stroke& stroke) { return !onPage(stroke) || covered(stroke); }),
        strokes.end());
    if (strokes.empty()) {
        committedInk_.erase(found);
        return;
    }
    // Only where no fresh tile is painted: those carry the stroke already, and
    // drawing it twice would darken its antialiased edges.  Tiles map onto
    // the page the way PaintUnderlay stretches them.
    QRegion uncovered(view.rect.toAlignedRect());
    for (const SurfaceEntry* entry : fresh) {
        if (!entry->tiled) {
            continue;
        }
        CanvasPageView entryView = view;
        entryView.scale = entry->scale;
        const QSize entrySize = render::PageSurfacePixelSize(page, RenderParamsFor(entryView));
        const qreal scaleX = view.rect.width() / std::max(1, entrySize.width());
        const qreal scaleY = view.rect.height() / std::max(1, entrySize.height());
        for (const SurfaceEntry::Tile& tile : entry->tiles) {
            if (!tile.image.isNull()) {
                uncovered -= QRectF(view.rect.left() + (tile.deviceRect.x() * scaleX),
                    view.rect.top() + (tile.deviceRect.y() * scaleY),
                    tile.deviceRect.width() * scaleX, tile.deviceRect.height() * scaleY)
                                 .toAlignedRect();
            }
        }
    }
    painter.save();
    painter.setClipRegion(uncovered, Qt::IntersectClip);
    painter.translate(view.rect.topLeft());
    const render::PageRenderParams params = RenderParamsFor(view);
    for (const Stroke& stroke : strokes) {
        render::PaintStrokePreview(painter, stroke, params, 1.0f);
    }
    painter.restore();
}

void CanvasWidget::EnsureGestureFallback(const CanvasPageView& view, const Page& page, const QRect& clip) {
    const std::optional<QRect> visible = VisiblePageDeviceRect(view, page, clip);
    if (!visible.has_value()) {
        return;
    }
    const float dpr = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
    if (!gesture_.fallback.image.isNull()
        && gesture_.fallbackScale == view.scale
        && gesture_.fallbackDevicePixelRatio == dpr
        && gesture_.fallbackRegion == *visible) {
        return;
    }
    render::PageRenderParams params = RenderParamsForRegion(view);
    params.excluded = gesture_.excluded;
    gesture_.fallbackRegion = *visible;
    gesture_.fallbackScale = view.scale;
    gesture_.fallbackDevicePixelRatio = dpr;
    gesture_.fallback.image = render::RenderPageSurfaceRegionPixels(page, params, *visible);
    gesture_.fallback.valid = !gesture_.fallback.image.isNull();
    gesture_.fallback.signature = render::PageSurfaceSignature(page, params);
    if (!gesture_.fallback.image.isNull()) {
        // Raw device pixels: the paint path blits it in a logical rect of
        // device size / DPR, like a tile.
        gesture_.fallback.image.setDevicePixelRatio(1.0);
    }
    ++surfaceRenders_;
}

CanvasWidget::SurfaceEntry* CanvasWidget::EnsureSurfaceEntry(const CanvasPageView& view, const Page& page,
    const QRect& clip, std::size_t& renderBudget, bool& deferred) {
    PageSurfaces& perPage = surfaces_[view.pageIndex];
    const render::PageRenderParams params = RenderParamsFor(view);
    const float devicePixelRatio = params.devicePixelRatio;
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(view.pageIndex);
    const bool fits = PageSurfaceFits(view, page);
    const std::uint64_t signature = render::PageSurfaceSignature(page, params);

    const auto prepareTiles = [&](SurfaceEntry& entry) {
        if (!entry.tiled) {
            // The page outgrew (or never fit) the full-surface budget: drop a
            // stale full raster and tile instead.
            entry.cache = render::PageSurfaceCache {};
            entry.tiled = true;
            entry.tiles.clear();
            entry.tileSignature = 0;
        }
        const std::optional<QRect> visible = VisiblePageDeviceRect(view, page, clip);
        if (!visible.has_value()) {
            return;
        }
        EnsureVisibleTiles(entry, view, page, *visible, signature, renderBudget, deferred);
    };

    // Rasters of another epoch belong to a different page (an insert, remove
    // or reorder moved it to this index): drop them.  An in-place edit
    // re-stamps its page's rasters as stale underlay (MarkPageStale), so those
    // carry the current epoch and survive until fresh rasters cover the page.
    std::erase_if(perPage.entries, [epoch](const SurfaceEntry& entry) { return entry.pageEpoch != epoch; });
    for (SurfaceEntry& entry : perPage.entries) {
        if (entry.stale || entry.scale != view.scale || entry.devicePixelRatio != devicePixelRatio) {
            continue;
        }
        if (!fits) {
            prepareTiles(entry);
            return &entry;
        }
        if (!entry.tiled && entry.cache.valid && entry.cache.signature == signature
            && !entry.cache.image.isNull()) {
            return &entry;
        }
        if (entry.cache.failed && entry.cache.failedSignature == signature) {
            // Same inputs, known-impossible allocation: keep the usable prior
            // raster (if any) instead of trying again on every paint.
            return &entry;
        }
        // A raster under another signature is the page on screen with a
        // render input changed in place (see EnsureVisibleTiles): inline.
        const bool inputsChanged = entry.cache.valid && !entry.cache.image.isNull();
        if (const PageSnapshot* snapshot = inputsChanged ? nullptr : BackgroundSnapshot(view.pageIndex);
            snapshot != nullptr) {
            // The previous raster (if any) keeps painting until the new one
            // arrives from the worker.
            if (entry.tiled) {
                entry.tiled = false;
                entry.tiles.clear();
            }
            if (RenderPending(view.pageIndex, PageRenderKind::Surface, signature)
                || QueueRender(PageRenderKind::Surface, 0, view, *snapshot, params, signature)) {
                return &entry;
            }
        }
        const QSize size = render::PageSurfacePixelSize(page, params);
        const std::size_t bytes = render::RasterBytes(size.width(), size.height());
        if (bytes > renderBudget) {
            deferred = true;
            return &entry;
        }
        renderBudget -= bytes;
        lastPaintSurfaceBytes_ += bytes;
        if (entry.tiled) {
            entry.tiled = false;
            entry.tiles.clear();
        }
        const std::uint64_t before = entry.cache.signature;
        render::EnsurePageSurface(entry.cache, page, params);
        if (entry.cache.signature != before) {
            ++surfaceRenders_;
        }
        // The surface is rendered at scale * DPR pixels; stamping the DPR
        // lets the paint path blit it 1:1 in device pixels.
        if (!entry.cache.image.isNull()) {
            entry.cache.image.setDevicePixelRatio(devicePixelRatio);
        }
        return &entry;
    }

    // New scale/DPR entry.  Rendered off the GUI thread, a full surface is
    // queued (its entry is made when it arrives) and a tiled entry is made now
    // to receive its tiles.  Rendered inline, the page is above the
    // per-surface budget: tile the visible region, and a tiled entry needs at
    // least one tile of render budget before it is worth creating.
    const bool offThread = BackgroundSnapshot(view.pageIndex) != nullptr;
    if (fits && offThread) {
        const PageSnapshot* snapshot = BackgroundSnapshot(view.pageIndex);
        if (RenderPending(view.pageIndex, PageRenderKind::Surface, signature)
            || QueueRender(PageRenderKind::Surface, 0, view, *snapshot, params, signature)) {
            return nullptr;
        }
    }
    if (!fits && !offThread) {
        const std::optional<QRect> visible = VisiblePageDeviceRect(view, page, clip);
        if (!visible.has_value()) {
            return nullptr;
        }
        const int tileSize = SurfaceTileSize(view);
        const std::size_t tileBytes = render::RasterBytes(
            std::min(tileSize, visible->width()),
            std::min(tileSize, visible->height()));
        if (tileBytes > renderBudget) {
            deferred = true;
            return nullptr;
        }
    } else if (fits) {
        const QSize size = render::PageSurfacePixelSize(page, params);
        if (render::RasterBytes(size.width(), size.height()) > renderBudget) {
            deferred = true;
            return nullptr;
        }
    }

    ++surfaceScaleMisses_;
    perPage.entries.insert(perPage.entries.begin(),
        SurfaceEntry { epoch, view.scale, devicePixelRatio, {}, 0, false, {} });
    CapPageEntries(view.pageIndex, perPage);
    SurfaceEntry& entry = perPage.entries.front();
    if (!fits) {
        prepareTiles(entry);
        return &entry;
    }
    const QSize size = render::PageSurfacePixelSize(page, params);
    const std::size_t bytes = std::min(renderBudget, render::RasterBytes(size.width(), size.height()));
    renderBudget -= bytes;
    lastPaintSurfaceBytes_ += bytes;
    render::EnsurePageSurface(entry.cache, page, params);
    ++surfaceRenders_;
    if (!entry.cache.image.isNull()) {
        entry.cache.image.setDevicePixelRatio(devicePixelRatio);
    }
    // If the allocation was refused (or failed) and no image exists, report
    // nothing so the caller paints live instead of blitting an empty page.
    if (entry.cache.image.isNull()) {
        return nullptr;
    }
    return &entry;
}

void CanvasWidget::ResetStrokeLayer() {
    strokeLayer_ = LiveStrokeLayer {};
}

bool CanvasWidget::SyncStrokeLayer(const Stroke& stroke, const InkPath& path, const CanvasPageView& view) {
    const float devicePixelRatio = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
    const CanvasInputSettings input = controller_.InputSettings();
    const float smoothing = StrokeRenderSmoothing(stroke, input.strokeSmoothing);
    // QPen's custom dash pattern is in pen-width units; a segment batch
    // continues the pattern by setting that phase as the pen's dash offset.
    const float dashLength = std::max(0.5f, input.dashLength);
    const float dashGap = std::max(0.5f, input.dashGap);
    const std::vector<Vec2>& points = path.points;
    const std::size_t count = points.size();
    // Pressure ink composites filled outlines instead of pen segments.
    const bool pressure = StrokeHasPressure(stroke) && path.pressures.size() == count;
    const auto pressureAt = [&path, pressure](std::size_t index) {
        return pressure ? path.pressures[index] : 0.0f;
    };
    LiveStrokeLayer& layer = strokeLayer_;

    // The layer continues only for a pure append: same page, view scale,
    // style and a point list whose already-consumed prefix is unchanged.
    // A replaced list (line/oval modes rewrite all points) rebuilds it.
    const bool appendContinues = layer.valid
        && layer.pageIndex == view.pageIndex
        && std::abs(layer.scale - view.scale) < 0.0001f
        && std::abs(layer.devicePixelRatio - devicePixelRatio) < 0.0001f
        && layer.style.color == stroke.style.color
        && layer.style.dotted == stroke.style.dotted
        && std::abs(layer.style.width - stroke.style.width) < 0.0001f
        && std::abs(layer.smoothing - smoothing) < 0.0001f
        && std::abs(layer.dashLength - dashLength) < 0.0001f
        && std::abs(layer.dashGap - dashGap) < 0.0001f
        && layer.pressure == pressure
        && count >= layer.consumedRaw
        && Vec2Equal(points.front(), layer.firstPoint)
        && Vec2Equal(points[layer.consumedRaw - 1U], layer.consumedLast);
    if (!appendContinues) {
        layer = LiveStrokeLayer {};
        if (count == 0U) {
            return false;
        }
        layer.valid = true;
        layer.pageIndex = view.pageIndex;
        layer.scale = view.scale;
        layer.devicePixelRatio = devicePixelRatio;
        layer.style = stroke.style;
        layer.smoothing = smoothing;
        layer.dashLength = dashLength;
        layer.dashGap = dashGap;
        layer.pressure = pressure;
        layer.smoother.Reset(smoothing);
        layer.smoothed.push_back(points.front());
        layer.smoothedPressures.push_back(pressureAt(0));
        layer.firstPoint = points.front();
        layer.rawLast = points.front();
        layer.lastEnd = points.front();
        layer.lastEndPressure = pressureAt(0);
        layer.consumedRaw = 1;
        layer.consumedLast = points.front();
        Vec2 ignored;
        static_cast<void>(layer.smoother.Feed(points.front(), pressureAt(0), &ignored, nullptr));
    }
    const std::size_t consumedBefore = layer.consumedRaw;

    const float deviceScale = layer.scale * layer.devicePixelRatio;
    const float penWidth = render::StrokeRenderPenWidth(stroke, layer.scale) * layer.devicePixelRatio;
    const auto inkRadius = [&stroke, &layer](float value) {
        return 0.5f * render::StrokeRenderInkDiameter(stroke, layer.scale, value) * layer.devicePixelRatio;
    };
    const float margin = layer.style.width * 0.5f + 2.0f;    // page units; covers 1.6x pressure ink too
    const QColor color = QColor::fromRgba(DisplayColorsFor(view.pageIndex).Annotation(layer.style.color));

    // Ensures the image covers `rect` (page units, snapped to device pixels).
    // Snapping keeps the paint-time blit at integer device coordinates, so it
    // is a 1:1 copy like the page surface rather than a resample.
    const auto ensureCover = [this, &layer, deviceScale](const QRectF& needed) {
        if (!layer.image.isNull() && layer.pageRect.contains(needed)) {
            return;
        }
        // Grow with slack on every side.  A wandering stroke otherwise
        // re-allocates and re-copies the whole raster nearly every sample
        // (each segment tips the union's edge a few pixels further), which
        // is O(points) copies over the gesture.  Padding the grown rect by
        // a fixed device-pixel band makes re-growth amortized over ~band
        // px of travel instead.
        constexpr int kGrowthSlackPixels = 96;
        const float slack = static_cast<float>(kGrowthSlackPixels) / deviceScale;
        const QRectF grown = (layer.image.isNull()
                ? needed
                : layer.pageRect.united(needed))
            .adjusted(-slack, -slack, slack, slack);
        if (!std::isfinite(grown.left()) || !std::isfinite(grown.top())
            || !std::isfinite(grown.right()) || !std::isfinite(grown.bottom())) {
            layer = LiveStrokeLayer {};
            return;
        }
        const double leftPx = std::floor(static_cast<double>(grown.left()) * deviceScale);
        const double topPx = std::floor(static_cast<double>(grown.top()) * deviceScale);
        const double rightPx = std::ceil(static_cast<double>(grown.right()) * deviceScale);
        const double bottomPx = std::ceil(static_cast<double>(grown.bottom()) * deviceScale);
        const double width = rightPx - leftPx;
        const double height = bottomPx - topPx;
        const render::RasterBudget budget;
        // A stroke larger than one raster (very high zoom/DPR) must not ask
        // QImage for an unbounded surface; the caller then paints
        // the whole preview instead.
        if (!(width > 0.0) || !(height > 0.0)
            || width > budget.maxDimension || height > budget.maxDimension
            || width * height * 4.0 > static_cast<double>(budget.maxSurfaceBytes)) {
            layer = LiveStrokeLayer {};
            return;
        }
        const int left = static_cast<int>(leftPx);
        const int top = static_cast<int>(topPx);
        const int right = static_cast<int>(rightPx);
        const int bottom = static_cast<int>(bottomPx);
        QImage image(right - left, bottom - top, QImage::Format_ARGB32_Premultiplied);
        if (image.isNull()) {
            return;
        }
        image.fill(Qt::transparent);
        if (!layer.image.isNull()) {
            // Evidence: every reallocation copies the accumulated
            // surface.  The 96 px slack amortizes this over ~96 px of travel.
            ++strokeLayerGrowths_;
            strokeLayerCopyBytes_ += static_cast<std::uint64_t>(layer.image.sizeInBytes());
            QPainter copy(&image);
            const int offsetX = static_cast<int>(std::lround(layer.pageRect.x() * deviceScale)) - left;
            const int offsetY = static_cast<int>(std::lround(layer.pageRect.y() * deviceScale)) - top;
            copy.drawImage(QRect(offsetX, offsetY, layer.image.width(), layer.image.height()),
                layer.image);
            copy.end();
        }
        layer.pageRect = QRectF(
            static_cast<qreal>(left) / deviceScale,
            static_cast<qreal>(top) / deviceScale,
            static_cast<qreal>(right - left) / deviceScale,
            static_cast<qreal>(bottom - top) / deviceScale);
        // The layer stays untagged (devicePixelRatio 1): QPainter on a dpr-
        // tagged QImage scales every coordinate by the dpr, which would push
        // composited segments x dpr off their device-pixel targets.  The
        // canvas blit passes an explicit logical-size rect instead.
        layer.image = std::move(image);
    };

    const auto toDevice = [&layer, deviceScale](Vec2 point) {
        return QPointF(
            static_cast<qreal>((point.x - layer.pageRect.x()) * deviceScale),
            static_cast<qreal>((point.y - layer.pageRect.y()) * deviceScale));
    };

    // Newly stable smoothed points composite as the quad chain
    // quadTo(s_{k-1}, mid(s_{k-1}, s_k)) that PaintStrokePreview's whole-path
    // build emits.  Batching them into one path keeps the joins interior
    // (round joins, no caps; one nonzero-filled outline for pressure ink)
    // instead of drawing a seam per point.
    std::vector<Vec2> pendingControls;
    std::vector<Vec2> pendingEnds;
    std::vector<float> pendingControlPressures;
    std::vector<float> pendingEndPressures;
    Vec2 batchStart {};              // lastEnd when the first pending segment was queued
    float batchStartPressure = 0.0f;
    const auto flush = [&]() {
        if (pendingControls.empty() || layer.image.isNull()) {
            pendingControls.clear();
            pendingEnds.clear();
            pendingControlPressures.clear();
            pendingEndPressures.clear();
            return;
        }
        QPainter ink(&layer.image);
        ink.setRenderHint(QPainter::Antialiasing, true);
        if (layer.pressure) {
            constexpr float kDeviceInkTolerance = 0.25f;
            const auto device = [&toDevice](Vec2 point) {
                const QPointF mapped = toDevice(point);
                return Vec2 { static_cast<float>(mapped.x()), static_cast<float>(mapped.y()) };
            };
            InkCenterline centerline;
            Vec2 start = batchStart;
            float startPressure = batchStartPressure;
            for (std::size_t i = 0; i < pendingControls.size(); ++i) {
                AppendInkQuadratic(centerline, device(start), inkRadius(startPressure),
                    device(pendingControls[i]), inkRadius(pendingControlPressures[i]),
                    device(pendingEnds[i]), inkRadius(pendingEndPressures[i]), kDeviceInkTolerance);
                start = pendingEnds[i];
                startPressure = pendingEndPressures[i];
            }
            InkOutline outline;
            AppendInkOutline(outline, centerline, kDeviceInkTolerance);
            ink.setPen(Qt::NoPen);
            ink.fillPath(render::InkOutlinePath(outline), color);
        } else {
            QPainterPath path;
            path.moveTo(toDevice(batchStart));
            for (std::size_t i = 0; i < pendingControls.size(); ++i) {
                path.quadTo(toDevice(pendingControls[i]), toDevice(pendingEnds[i]));
            }
            ink.setBrush(Qt::NoBrush);
            if (layer.style.dotted) {
                // Cut the pattern along the same flattened polyline Qt's
                // QDashStroker walks, but draw each completed dash once even
                // when it spans several append batches.  Splitting a dash at a
                // batch boundary (a fresh subpath) would cap both halves and
                // darken the seam's antialiased edges.
                const QList<QPolygonF> flattened = path.toSubpathPolygons();
                const float dashLength = std::max(0.5f, layer.dashLength);
                const float dashGap = std::max(0.5f, layer.dashGap);
                const double penWidthDevice = static_cast<double>(penWidth);
                const auto pageFromDevice = [&layer, deviceScale](const QPointF& point) {
                    return Vec2 {
                        static_cast<float>(point.x() / deviceScale + layer.pageRect.x()),
                        static_cast<float>(point.y() / deviceScale + layer.pageRect.y()),
                    };
                };
                const auto flushOpenDash = [&layer, &ink, &toDevice, &color, penWidth]() {
                    if (layer.openDash.empty()) {
                        return;
                    }
                    ink.setBrush(Qt::NoBrush);
                    ink.setPen(QPen(color, static_cast<qreal>(penWidth), Qt::SolidLine,
                        Qt::RoundCap, Qt::RoundJoin));
                    if (layer.openDash.size() == 1U) {
                        // A zero-length on-dash is a round dot.
                        ink.setPen(Qt::NoPen);
                        ink.setBrush(color);
                        const qreal radius = static_cast<qreal>(penWidth) * 0.5;
                        ink.drawEllipse(toDevice(layer.openDash.front()), radius, radius);
                    } else {
                        QPainterPath dash;
                        dash.moveTo(toDevice(layer.openDash.front()));
                        for (std::size_t index = 1; index < layer.openDash.size(); ++index) {
                            dash.lineTo(toDevice(layer.openDash[index]));
                        }
                        ink.drawPath(dash);
                    }
                    layer.openDash.clear();
                };
                if (!layer.dashStarted) {
                    layer.dashStarted = true;
                    layer.dashOn = true;
                    layer.dashRemaining = static_cast<double>(dashLength) * penWidthDevice;
                }
                double batchLength = 0.0;
                for (const QPolygonF& polyline : flattened) {
                    for (int index = 1; index < polyline.size(); ++index) {
                        const QPointF from = polyline[index - 1];
                        const QPointF to = polyline[index];
                        const double dx = to.x() - from.x();
                        const double dy = to.y() - from.y();
                        const double length = std::hypot(dx, dy);
                        if (!(length > 0.0)) {
                            continue;
                        }
                        batchLength += length;
                        double position = 0.0;
                        while (position < length) {
                            if (layer.dashRemaining <= 0.0) {
                                if (layer.dashOn) {
                                    flushOpenDash();
                                }
                                layer.dashOn = !layer.dashOn;
                                layer.dashRemaining = static_cast<double>(
                                    layer.dashOn ? dashLength : dashGap) * penWidthDevice;
                            }
                            const double step = std::min(length - position, layer.dashRemaining);
                            const double t0 = position / length;
                            const double t1 = (position + step) / length;
                            const auto at = [&from, dx, dy](double t) {
                                return QPointF(from.x() + dx * t, from.y() + dy * t);
                            };
                            if (layer.dashOn) {
                                if (layer.openDash.empty()) {
                                    layer.openDash.push_back(pageFromDevice(at(t0)));
                                }
                                layer.openDash.push_back(pageFromDevice(at(t1)));
                            }
                            position += step;
                            layer.dashRemaining -= step;
                            if (layer.dashRemaining <= 0.0) {
                                if (layer.dashOn) {
                                    flushOpenDash();
                                }
                                layer.dashOn = !layer.dashOn;
                                layer.dashRemaining = static_cast<double>(
                                    layer.dashOn ? dashLength : dashGap) * penWidthDevice;
                            }
                        }
                    }
                }
                // Qt measures dashes along its flattened polyline; advance the
                // tail's pattern phase by that same length in pen-width units.
                if (penWidth > 0.0f) {
                    layer.dashPhase += static_cast<float>(batchLength / penWidthDevice);
                }
            } else {
                ink.setPen(QPen(color, static_cast<qreal>(penWidth), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                ink.drawPath(path);
            }
        }
        ink.end();
        pendingControls.clear();
        pendingEnds.clear();
        pendingControlPressures.clear();
        pendingEndPressures.clear();
    };

    while (layer.consumedRaw < count) {
        const Vec2 raw = points[layer.consumedRaw];
        Vec2 candidate;
        float candidatePressure = 0.0f;
        if (layer.smoother.Feed(raw, pressureAt(layer.consumedRaw), &candidate, &candidatePressure)
            && DistanceSquared(candidate, layer.smoothed.back()) >= 0.05f) {
            const Vec2 control = layer.smoothed.back();
            const float controlPressure = layer.smoothedPressures.back();
            const Vec2 end {
                (control.x + candidate.x) * 0.5f,
                (control.y + candidate.y) * 0.5f,
            };
            const float endPressure = (controlPressure + candidatePressure) * 0.5f;
            const QRectF needed = QRectF(
                QPointF(std::min({ layer.lastEnd.x, control.x, candidate.x }) - margin,
                    std::min({ layer.lastEnd.y, control.y, candidate.y }) - margin),
                QPointF(std::max({ layer.lastEnd.x, control.x, candidate.x }) + margin,
                    std::max({ layer.lastEnd.y, control.y, candidate.y }) + margin));
            ensureCover(needed);
            if (layer.image.isNull()) {
                // Allocation failure: keep painting live instead of dropping ink.
                layer = LiveStrokeLayer {};
                return false;
            }
            if (pendingControls.empty()) {
                batchStart = layer.lastEnd;
                batchStartPressure = layer.lastEndPressure;
            }
            pendingControls.push_back(control);
            pendingEnds.push_back(end);
            pendingControlPressures.push_back(controlPressure);
            pendingEndPressures.push_back(endPressure);
            layer.smoothed.push_back(candidate);
            layer.smoothedPressures.push_back(candidatePressure);
            layer.lastEnd = end;
            layer.lastEndPressure = endPressure;
        }
        layer.rawLast = raw;
        layer.consumedLast = raw;
        ++layer.consumedRaw;
    }
    layer.lastSyncRawPoints = layer.consumedRaw - consumedBefore;
    flush();
    return true;
}

std::size_t CanvasWidget::PaintStrokeTail(QPainter& painter, const Stroke& stroke, const InkPath& path,
    const CanvasPageView& view) {
    const LiveStrokeLayer& layer = strokeLayer_;
    const float scale = view.scale;
    const float penWidth = render::StrokeRenderPenWidth(stroke, scale);
    const QColor color = QColor::fromRgba(DisplayColorsFor(view.pageIndex).Annotation(stroke.style.color));
    const std::vector<Vec2>& points = path.points;

    // The provisional tail mirrors PaintStrokePreview's path over
    // smoothed[m-1..] plus the raw tail point (emitted or not by the same
    // 0.01 squared-distance clamp BuildSmoothedPath uses).
    Vec2 tail {};
    const bool hasTail = !points.empty()
        && layer.smoother.TailPoint(points.back(), layer.smoothed.back(), &tail);
    const std::size_t k = layer.smoothed.size() + (hasTail ? 1U : 0U);
    const Vec2 end = hasTail ? tail : layer.smoothed.back();

    if (layer.pressure) {
        // The same pieces as a filled outline, radii from the smoothed
        // pressures and the raw tail's.
        constexpr float kInkTolerance = 0.2f;
        const auto at = [scale](Vec2 point) { return Vec2 { point.x * scale, point.y * scale }; };
        const auto radius = [&stroke, scale](float value) {
            return 0.5f * render::StrokeRenderInkDiameter(stroke, scale, value);
        };
        const float tailPressure = path.pressures.empty() ? 0.0f : path.pressures.back();
        const float endPressure = hasTail ? tailPressure : layer.smoothedPressures.back();
        InkCenterline centerline;
        if (k <= 1U) {
            centerline.Add(at(layer.smoothed.front()), radius(layer.smoothedPressures.front()));
        } else if (k == 2U || !hasTail) {
            centerline.Add(at(layer.lastEnd), radius(layer.lastEndPressure));
            centerline.Add(at(end), radius(endPressure));
        } else {
            const Vec2 control = layer.smoothed.back();
            const float controlPressure = layer.smoothedPressures.back();
            const Vec2 middle { (control.x + tail.x) * 0.5f, (control.y + tail.y) * 0.5f };
            AppendInkQuadratic(centerline, at(layer.lastEnd), radius(layer.lastEndPressure), at(control),
                radius(controlPressure), at(middle), radius((controlPressure + tailPressure) * 0.5f), kInkTolerance);
            centerline.Add(at(tail), radius(tailPressure));
        }
        InkOutline outline;
        AppendInkOutline(outline, centerline, kInkTolerance);
        painter.setPen(Qt::NoPen);
        painter.fillPath(render::InkOutlinePath(outline), color);
        return k <= 1U ? 1U : 3U;
    }

    painter.setBrush(Qt::NoBrush);
    if (k <= 1U) {
        // Single-point dot: same filled-ellipse rule as PaintStrokePreview.
        painter.setPen(Qt::NoPen);
        painter.setBrush(color);
        const qreal radius = static_cast<qreal>(penWidth * 0.5f);
        painter.drawEllipse(
            QPointF(static_cast<qreal>(layer.smoothed.front().x * scale),
                static_cast<qreal>(layer.smoothed.front().y * scale)),
            radius, radius);
        return 1U;
    }

    if (layer.style.dotted && !layer.openDash.empty()) {
        // The layer withholds an on-dash until it is complete (so it is drawn
        // once, with no seam at an append boundary).  Paint the consumed part
        // of that dash provisionally; the dashed tail below continues it.
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(color, static_cast<qreal>(penWidth), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        if (layer.openDash.size() == 1U) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(color);
            const qreal radius = static_cast<qreal>(penWidth) * 0.5;
            painter.drawEllipse(
                QPointF(static_cast<qreal>(layer.openDash.front().x * scale),
                    static_cast<qreal>(layer.openDash.front().y * scale)),
                radius, radius);
        } else {
            QPainterPath openDash;
            openDash.moveTo(
                QPointF(static_cast<qreal>(layer.openDash.front().x * scale),
                    static_cast<qreal>(layer.openDash.front().y * scale)));
            for (std::size_t index = 1; index < layer.openDash.size(); ++index) {
                openDash.lineTo(
                    QPointF(static_cast<qreal>(layer.openDash[index].x * scale),
                        static_cast<qreal>(layer.openDash[index].y * scale)));
            }
            painter.drawPath(openDash);
        }
    }

    QPen pen(color, static_cast<qreal>(penWidth), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    if (layer.style.dotted) {
        // The tail continues the layer's dash phase; its geometry starts where
        // the composited prefix ended.
        pen.setStyle(Qt::CustomDashLine);
        pen.setDashPattern({
            static_cast<qreal>(std::max(0.5f, layer.dashLength)),
            static_cast<qreal>(std::max(0.5f, layer.dashGap)),
        });
        pen.setCapStyle(Qt::RoundCap);
        pen.setDashOffset(static_cast<qreal>(layer.dashPhase));
    }
    painter.setPen(pen);
    const QPointF from(static_cast<qreal>(layer.lastEnd.x * scale),
        static_cast<qreal>(layer.lastEnd.y * scale));
    const QPointF to(static_cast<qreal>(end.x * scale), static_cast<qreal>(end.y * scale));
    if (k == 2U) {
        painter.drawLine(from, to);
        return 2U + layer.openDash.size();
    }
    QPainterPath line;
    line.moveTo(from);
    if (hasTail) {
        const Vec2 control = layer.smoothed.back();
        line.quadTo(
            QPointF(static_cast<qreal>(control.x * scale), static_cast<qreal>(control.y * scale)),
            QPointF(static_cast<qreal>((control.x + tail.x) * 0.5f * scale),
                static_cast<qreal>((control.y + tail.y) * 0.5f * scale)));
    }
    line.lineTo(to);
    painter.drawPath(line);
    return (hasTail ? 3U : 2U) + layer.openDash.size();
}

void CanvasWidget::BeginGestureOverlay(std::size_t pageIndex, bool transform) {
    const PageSelection& selection = controller_.SelectionFor(pageIndex);
    gesture_ = GestureSurface {};
    gesture_.pageIndex = pageIndex;
    gesture_.transform = transform;
    gesture_.only.strokes = selection.strokes;
    gesture_.only.images = selection.images;
    gesture_.only.texts = selection.texts;
    gesture_.only.latexes = selection.latexes;
    const auto sorted = [](std::vector<std::size_t>& list) {
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
    };
    sorted(gesture_.only.strokes);
    sorted(gesture_.only.images);
    sorted(gesture_.only.texts);
    sorted(gesture_.only.latexes);
    // The patch excludes the dragged selection plus whatever the edit overlays
    // already exclude (the editor paints that object itself).
    gesture_.excluded = gesture_.only;
    if (controller_.EditingPageIndex() == pageIndex) {
        if (const std::optional<std::size_t> index = controller_.EditingTextIndex(); index.has_value()) {
            gesture_.excluded.texts.push_back(*index);
            sorted(gesture_.excluded.texts);
        }
        if (const std::optional<std::size_t> index = controller_.EditingLatexIndex(); index.has_value()) {
            gesture_.excluded.latexes.push_back(*index);
            sorted(gesture_.excluded.latexes);
        }
    }
    // The vacated region: the selection's raster footprint at gesture begin.
    gesture_.patchRegion = GestureRasterRegion(pageIndex, gesture_.only.strokes);
    // Move gestures blit one cached raster per object.  Only the kind and
    // index are captured here: the raster's bounds and track point are
    // measured when it is rendered (first gesture paint), so a move that
    // already landed before the first paint is not applied twice.
    if (transform || gesture_.patchRegion.isEmpty()) {
        return;
    }
    const auto addItem = [this](ObjectKind kind, std::size_t index) {
        GestureItem item;
        item.kind = kind;
        item.index = index;
        gesture_.items.push_back(item);
    };
    for (const std::size_t index : gesture_.only.strokes) {
        addItem(ObjectKind::Stroke, index);
    }
    for (const std::size_t index : gesture_.only.images) {
        addItem(ObjectKind::Image, index);
    }
    for (const std::size_t index : gesture_.only.texts) {
        addItem(ObjectKind::Text, index);
    }
    for (const std::size_t index : gesture_.only.latexes) {
        addItem(ObjectKind::Latex, index);
    }
}

QRectF CanvasWidget::GestureRasterRegion(std::size_t pageIndex, const std::vector<std::size_t>& strokes) const {
    const std::optional<SelectionBounds> bounds = SelectionBoundsForPage(pageIndex);
    const Document& document = controller_.DocumentRef();
    if (!bounds.has_value() || pageIndex >= document.PageCount()) {
        return {};
    }
    // The selection bounds inflated by the widest selected stroke's half
    // width plus CommitErase's slack (stroke caps and smoothing, glyph
    // overhang), clamped to the page so the blit origin matches the
    // renderer's clipped region.
    const Page& page = document.PageAt(pageIndex);
    float margin = 4.0f;
    for (const std::size_t index : strokes) {
        if (index < page.strokes.size()) {
            margin = std::max(margin, page.strokes[index].style.width * 0.5f + 4.0f);
        }
    }
    return QRectF(
        bounds->left - margin, bounds->top - margin,
        (bounds->right - bounds->left) + margin * 2.0,
        (bounds->bottom - bounds->top) + margin * 2.0)
        .intersected(QRectF(0.0, 0.0, page.width, page.height));
}

void CanvasWidget::EndGestureOverlay() {
    gesture_ = GestureSurface {};
    gestureSelectionBounds_.reset();
}

QRect CanvasWidget::SelectionDirtyRect(std::size_t pageIndex) const {
    const std::optional<SelectionBounds> bounds = SelectionBoundsForPage(pageIndex);
    if (!bounds.has_value()) {
        return rect();
    }
    return SelectionDirtyRect(*bounds, pageIndex);
}

QRect CanvasWidget::SelectionOverlayDirtyRect(std::size_t pageIndex) const {
    const PageSelection& selection = controller_.SelectionFor(pageIndex);
    if (selection.Empty()) {
        return {};
    }
    const CanvasPageView view = CalculatePageView(pageIndex);
    QRect dirty;
    if (const std::optional<SelectionBounds> bounds = SelectionBoundsForPage(pageIndex);
        bounds.has_value()) {
        dirty = SelectionDirtyRect(*bounds, pageIndex);
    }
    if (!selection.pdfText.empty()) {
        // PDF text has no object bounds; its translucent highlight stays
        // inside the page, so the page rect is the bounded superset.
        const QRect pageRect = view.valid ? view.rect.toAlignedRect().intersected(rect()) : rect();
        dirty = dirty.isNull() ? pageRect : dirty.united(pageRect);
    }
    if (dirty.isNull()) {
        return view.valid ? view.rect.toAlignedRect().intersected(rect()) : rect();
    }
    return dirty;
}

QRect CanvasWidget::SelectionDirtyRect(const SelectionBounds& bounds, std::size_t pageIndex) const {
    const CanvasPageView view = CalculatePageView(pageIndex);
    if (!view.valid) {
        return rect();
    }
    // The padded frame's handles reach the rotate handle's top above it, and
    // less on the other sides; one margin covers them plus antialiasing.
    const qreal margin = kSelectionRotateGap + kSelectionHandleSize + 2.0;
    return SelectionFrameRect(view, bounds)
        .adjusted(-margin, -margin, margin, margin)
        .toAlignedRect()
        .intersected(rect());
}

void CanvasWidget::TrimSurfaceCache(const std::vector<std::size_t>& visiblePages) {
    // A page that left the viewport stays cached until the aggregate raster
    // bytes pass the budget, so scrolling back to a nearby page blits instead
    // of re-rendering.  A visible page keeps every raster it has until its
    // fresh current-scale raster covers the viewport: the other ones are what
    // pending tiles and a deferred render paint from, so dropping them early
    // would turn a sharp region blurry (or blank) for the frames in between.
    // Once covered it keeps that raster plus, when tiled, its best full raster
    // (snapshot and backdrop).  A zoom session keeps everything.
    const Document& document = controller_.DocumentRef();
    if (!zoomSession_.has_value()) {
        for (const std::size_t pageIndex : visiblePages) {
            const auto page = surfaces_.find(pageIndex);
            if (page == surfaces_.end()) {
                continue;
            }
            const CanvasPageView view = CalculatePageView(pageIndex);
            const SurfaceEntry* current = FindSurfaceEntry(pageIndex, view.scale, cachedDevicePixelRatio_);
            if (current == nullptr || !EntryCovers(*current, view, document.PageAt(pageIndex), rect())) {
                continue;
            }
            const SurfaceEntry* backdrop = current->tiled ? BestFullSurfaceEntry(pageIndex) : nullptr;
            // remove_if tests each element in its original slot, so the kept
            // entries' addresses identify them.
            std::vector<SurfaceEntry>& entries = page->second.entries;
            entries.erase(std::remove_if(entries.begin(), entries.end(),
                [current, backdrop](const SurfaceEntry& entry) {
                    return &entry != current && &entry != backdrop;
                }), entries.end());
        }
    }
    // Stale underlay only serves a visible page.
    for (auto& [pageIndex, page] : surfaces_) {
        if (std::find(visiblePages.begin(), visiblePages.end(), pageIndex) == visiblePages.end()) {
            std::erase_if(page.entries, [](const SurfaceEntry& entry) { return entry.stale; });
        }
    }

    const auto pageBytes = [](const PageSurfaces& page) {
        std::size_t bytes = 0;
        for (const SurfaceEntry& entry : page.entries) {
            if (!entry.cache.image.isNull()) {
                bytes += static_cast<std::size_t>(entry.cache.image.sizeInBytes());
            }
            for (const SurfaceEntry::Tile& tile : entry.tiles) {
                if (!tile.image.isNull()) {
                    bytes += static_cast<std::size_t>(tile.image.sizeInBytes());
                }
            }
        }
        return bytes;
    };
    const auto distanceToVisible = [&visiblePages](std::size_t pageIndex) {
        std::size_t distance = std::numeric_limits<std::size_t>::max();
        for (const std::size_t visible : visiblePages) {
            distance = std::min(distance, pageIndex > visible ? pageIndex - visible : visible - pageIndex);
        }
        return distance;
    };

    std::size_t totalBytes = 0;
    for (const auto& page : surfaces_) {
        totalBytes += pageBytes(page.second);
    }
    while (totalBytes > render::kCanvasSurfaceCacheBytes) {
        auto victim = surfaces_.end();
        std::size_t victimDistance = 0;
        for (auto page = surfaces_.begin(); page != surfaces_.end(); ++page) {
            if (std::find(visiblePages.begin(), visiblePages.end(), page->first) != visiblePages.end()) {
                continue;
            }
            const std::size_t distance = distanceToVisible(page->first);
            if (victim == surfaces_.end() || distance > victimDistance) {
                victim = page;
                victimDistance = distance;
            }
        }
        if (victim == surfaces_.end()) {
            break;  // only visible pages remain; they must stay rendered
        }
        totalBytes -= pageBytes(victim->second);
        surfaces_.erase(victim);
    }
    peakSurfaceBytes_ = std::max(peakSurfaceBytes_, CachedSurfaceBytes());
}

void CanvasWidget::NotifyDocumentChanged() {
    // Repaint request, not a cache drop: every committed change is covered by
    // the per-page signature (content hash) the renderer checks on the next
    // paint, and CommitStroke already composites its stroke into the cached
    // raster. Clearing here re-rendered a dense page (~1 s) on the paint after
    // each commit, which delayed the first frame of the next stroke by ~10
    // refresh intervals (measured on dense-1000x100 at a 0.8 s cadence).
    // Inserted, removed or resized pages move the layout under the viewport.
    const Document* document = &controller_.DocumentRef();
    bool sessionChanged = false;
    QRegion overlayDirty;
    if (document != sessionDocument_) {
        // A different session (AttachSession swaps the document under the same
        // controller): pending-erase refs, fade tiles and gesture rasters all
        // describe the old document, so abandon them instead of carrying the
        // buffers into the new one.
        sessionDocument_ = document;
        router_->CancelInteraction();
        ReleasePendingErase();
        gesture_ = GestureSurface {};
        EndGestureOverlay();
        ResetStrokeLayer();
        liveStroke_ = InkPath {};
        transformSession_.reset();
        transientDirty_ = QRegion();
        sessionChanged = true;
    }
    // Transient overlays the old blanket repaint used to erase implicitly: a
    // commit from another view aborts this view's pending stroke and page
    // gesture in the controller, and their pixels can sit outside every page
    // the commit changed.  This view's own commit path reports its stroke
    // itself (committingPages_), so only an aborted preview is erased here.
    if (committingPages_.empty()
        && controller_.PendingStroke() == nullptr && !liveStroke_.points.empty()) {
        overlayDirty += StrokeDirtyRect(liveStrokePage_, liveStroke_.points, liveStrokeWidth_);
        ResetStrokeLayer();
        liveStroke_ = InkPath {};
    }
    // The gesture overlay and the transform session cache selection index
    // lists and bounds captured at gesture begin.  A commit from another view
    // aborts this view's gesture in the controller (and has already changed the
    // page under it), so with no controller gesture left those indices can name
    // different objects; drop the geometry instead of painting from it.
    if (!controller_.GesturePageIndex().has_value()) {
        if (!gesture_.only.Empty() || !gesture_.excluded.Empty() || transformSession_.has_value()) {
            // Handles and the rotate grip reach past the page; erase the frame
            // at its last painted bounds, plus the vacated region the overlay
            // patched (the selection bounds at gesture begin).
            overlayDirty += gestureSelectionBounds_.has_value()
                ? SelectionDirtyRect(*gestureSelectionBounds_, gesture_.pageIndex)
                : SelectionDirtyRect(gesture_.pageIndex);
            if (!gesture_.patchRegion.isNull()) {
                overlayDirty += PageRegionDirtyRect(gesture_.pageIndex, gesture_.patchRegion);
            }
        }
        EndGestureOverlay();
        transformSession_.reset();
    }
    // Damage only what the commit can have changed.  A page count or page-size
    // change moves every page below it, and a session swap invalidates the
    // cached placement: repaint the whole widget.  Otherwise the page rasters
    // are content-keyed, so a page whose cached surface is still stamped with
    // the page's current epoch is pixel-identical (the commit composite
    // re-stamps its entry) and needs no damage; a stale page is damaged at its
    // own rect.
    //
    // Detect the layout change before SyncFocusedPage so the page-layout
    // cache is invalidated first: its views must describe the new pages.
    const std::size_t pageCount = document->PageCount();
    bool layoutChanged = sessionChanged || pageCount != knownPageCount_
        || knownPageSizes_.size() != pageCount;
    if (!layoutChanged) {
        for (std::size_t index = 0; index < pageCount; ++index) {
            const Page& page = document->PageAt(index);
            if (page.width != knownPageSizes_[index].first
                || page.height != knownPageSizes_[index].second) {
                layoutChanged = true;
                break;
            }
        }
    }
    knownPageCount_ = pageCount;
    knownPageSizes_.resize(pageCount);
    for (std::size_t index = 0; index < pageCount; ++index) {
        const Page& page = document->PageAt(index);
        knownPageSizes_[index] = { page.width, page.height };
    }
    // A page edited in place (same slot, new epoch, its old epoch gone from
    // the document) keeps its rasters as stale underlay until fresh ones cover
    // it.  A reorder moves epochs between slots, and an insert/remove changes
    // the layout; those rasters describe another page and are dropped on the
    // next paint.  Pages this view is committing itself re-stamp their own.
    std::vector<std::uint64_t> epochs(pageCount);
    for (std::size_t index = 0; index < pageCount; ++index) {
        epochs[index] = document->PageEpoch(index);
    }
    if (!layoutChanged && knownPageEpochs_.size() == pageCount) {
        for (std::size_t index = 0; index < pageCount; ++index) {
            const std::uint64_t before = knownPageEpochs_[index];
            if (epochs[index] != before
                && std::find(committingPages_.begin(), committingPages_.end(), index) == committingPages_.end()
                && std::find(epochs.begin(), epochs.end(), before) == epochs.end()) {
                MarkPageStale(index, before, epochs[index]);
            }
        }
    }
    knownPageEpochs_ = std::move(epochs);
    if (layoutChanged) {
        InvalidatePageLayout();
        // Page slots moved: the ink's page index may name another page.
        committedInk_.clear();
    }
    SyncFocusedPage();
    if (layoutChanged) {
        update();
        return;
    }
    // A commit can remap or clear the selection without changing the page
    // raster it landed on (a remote action shifts indices, or mapping fails
    // and clears a selection living on another page).  Damage the union of
    // where the chrome was last painted and where it belongs now; the handles
    // reach past the page, so a changed page's rect alone does not cover them.
    QRegion selectionDirty;
    for (std::size_t index = 0; index < pageCount; ++index) {
        selectionDirty += SelectionOverlayDirtyRect(index);
    }
    if (selectionDirty != paintedSelectionDirty_) {
        overlayDirty += selectionDirty;
        overlayDirty += paintedSelectionDirty_;
    }

    const float devicePixelRatio = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;
    QRegion dirty = overlayDirty;
    const QRectF widgetRect = QRectF(rect());
    const PageLayout& layout = EnsurePageLayout();
    const PageIndexRange visibleRange = PageRangeForVertical(widgetRect.top(), widgetRect.bottom());
    for (std::size_t index = visibleRange.begin; index < visibleRange.end; ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        if (!view.valid || view.pageIndex >= pageCount
            || !view.rect.intersects(widgetRect)) {
            continue;
        }
        if (std::find(committingPages_.begin(), committingPages_.end(), view.pageIndex) != committingPages_.end()) {
            // This view's own commit reports the pixels it changed.
            continue;
        }
        if (FindSurfaceEntry(view.pageIndex, view.scale, devicePixelRatio) != nullptr) {
            continue;
        }
        dirty += view.rect.toAlignedRect().intersected(rect());
    }
    if (!dirty.isEmpty()) {
        update(dirty);
    }
}

void CanvasWidget::SetPdfBackgroundProvider(render::PdfBackgroundProvider* provider) {
    if (pdfBackground_ == provider) {
        return;
    }
    pdfBackground_ = provider;
    surfaces_.clear();
    update();
}

void CanvasWidget::SetDarkPages(std::shared_ptr<const render::DarkPages> darkPages) {
    if (darkPages_ == darkPages) {
        return;
    }
    darkPages_ = std::move(darkPages);
    // Every surface, tile and live layer holds the previous colours.
    surfaces_.clear();
    strokeLayer_ = LiveStrokeLayer {};
    ApplyTextEditorColors();
    update();
}

std::size_t CanvasWidget::CachedSurfaceCount() const {
    std::size_t count = 0;
    for (const auto& page : surfaces_) {
        count += page.second.entries.size();
    }
    return count;
}

std::size_t CanvasWidget::CachedSurfaceBytes() const {
    std::size_t bytes = 0;
    for (const auto& page : surfaces_) {
        for (const SurfaceEntry& entry : page.second.entries) {
            if (!entry.cache.image.isNull()) {
                bytes += static_cast<std::size_t>(entry.cache.image.sizeInBytes());
            }
            for (const SurfaceEntry::Tile& tile : entry.tiles) {
                if (!tile.image.isNull()) {
                    bytes += static_cast<std::size_t>(tile.image.sizeInBytes());
                }
            }
        }
    }
    return bytes;
}

std::size_t CanvasWidget::CachedTileCount() const {
    std::size_t count = 0;
    for (const auto& page : surfaces_) {
        for (const SurfaceEntry& entry : page.second.entries) {
            count += entry.tiles.size();
        }
    }
    return count;
}

// --- painting --------------------------------------------------------------

void CanvasWidget::SetLoadingLabel(const QString& label) {
    if (loadingLabel_ == label) {
        return;
    }
    loadingLabel_ = label;
    update();
}

void CanvasWidget::paintEvent(QPaintEvent* event) {
    lastPaintSurfaceBytes_ = 0;
    lastLiveStrokePaintPoints_ = 0;
    lastPaintRegion_ = event->region();
    const float devicePixelRatio = static_cast<float>(devicePixelRatioF());
    if (cachedDevicePixelRatio_ != devicePixelRatio) {
        // Display/DPR change: raster caches are keyed by their effective scale.
        cachedDevicePixelRatio_ = devicePixelRatio;
        surfaces_.clear();
    }

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    // Source replaces what the backing store holds, so a translucent fill
    // leaves the window's backdrop (ui::ApplyWindowBackdrop) under it.
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.fillRect(event->rect(), QColor::fromRgba(backdropFill_));
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    if (!loadingLabel_.isEmpty()) {
        // A document is opening in the background: no page of the one it
        // replaces, and no blank page that would flash before it.
        painter.setFont(ChromeFont(14));
        painter.setPen(ChromeColor(Chrome().textMuted));
        painter.drawText(rect(), Qt::AlignCenter, loadingLabel_);
        return;
    }

    const Document& document = controller_.DocumentRef();
    const QRectF clip = QRectF(event->rect());
    // Sparse transient damage: test pages against the actual paint region, not
    // its bounding rect, so a mark on page 1 and another on page 5 do not
    // compose the pages between them.
    const QRegion paintRegion = event->region();
    // Only pages in the widget can be painted, so the cached layout's binary
    // search supplies the index range instead of materializing every page view
    //.
    const PageLayout& layout = EnsurePageLayout();
    const QRectF widgetRect = QRectF(rect());
    const PageIndexRange visibleRange = PageRangeForVertical(widgetRect.top(), widgetRect.bottom());
    // Caches are keyed to pages the user can see, not to this paint's clip: a
    // clipped repaint (live stroke segment, partial update) must never evict the
    // page raster it just drew from, or the next full paint re-renders it.
    std::vector<std::size_t> visiblePages;
    for (std::size_t index = visibleRange.begin; index < visibleRange.end; ++index) {
        const CanvasPageView candidate = PageViewAt(layout, index);
        if (candidate.valid && candidate.rect.intersects(widgetRect)) {
            visiblePages.push_back(candidate.pageIndex);
        }
    }
    std::size_t paintedPages = 0;

    // Prepare the page rasters this paint blits, visible pages first (the
    // current page, then the largest visible area) and inside one paint's
    // raster-byte budget.  A zoom settle therefore replaces the visible pages
    // across frames instead of re-rendering every one inside a single paint;
    // a deferred page paints from its newest snapshot (or vector-live) and its
    // rect is repainted on the next frame.
    struct PendingSurface {
        CanvasPageView view {};
        qreal visibleArea = 0.0;
    };
    std::vector<PendingSurface> pendingSurfaces;
    std::unordered_map<std::size_t, SurfaceEntry*> paintSurfaces;
    const std::size_t currentPage = document.CurrentPageIndex();
    for (std::size_t index = visibleRange.begin; index < visibleRange.end; ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        if (!view.valid || view.pageIndex >= document.PageCount()) {
            continue;
        }
        const qreal padding = zoomSession_.has_value() ? 0.0 : 20.0;
        if (view.rect.bottom() < clip.top() - padding || view.rect.top() > clip.bottom() + padding) {
            continue;
        }
        if (!view.rect.intersects(clip)) {
            continue;
        }
        if (!paintRegion.intersects(view.rect.toAlignedRect())) {
            continue;
        }
        // A move/transform gesture mutates its selected objects in place
        // (translation/transform), which the committed-raster signature would
        // see as changes; the gesture path blits the pre-gesture raster and
        // paints the moved selection itself, so it must not re-render here.
        const bool gestureOnPage = controller_.GesturePageIndex() == view.pageIndex
            && gesture_.pageIndex == view.pageIndex
            && !gesture_.only.Empty();
        if (gestureOnPage) {
            continue;
        }
        // Zoom sessions keep the previous scale's snapshot: rendering a new
        // exact surface mid-gesture is what made a zoom step stall.
        // PendingStrokePage() is 0 without a stroke, so test the stroke too.
        const bool liveStrokeOnPage = controller_.PendingStroke() != nullptr
            && controller_.PendingStrokePage() == view.pageIndex;
        if (zoomSession_.has_value() && !liveStrokeOnPage && BestFullSurfaceEntry(view.pageIndex) != nullptr) {
            continue;
        }
        const QRectF visible = view.rect.intersected(clip);
        pendingSurfaces.push_back(PendingSurface { view, visible.width() * visible.height() });
    }
    std::sort(pendingSurfaces.begin(), pendingSurfaces.end(),
        [currentPage](const PendingSurface& a, const PendingSurface& b) {
            const bool aCurrent = a.view.pageIndex == currentPage;
            const bool bCurrent = b.view.pageIndex == currentPage;
            if (aCurrent != bCurrent) {
                return aCurrent;
            }
            return a.visibleArea > b.visibleArea;
        });
    // Background renders: drop queued jobs this view no longer needs, and let
    // pages one viewport above and below render ahead of a scroll.
    const PageIndexRange nearbyRange = PageRangeForVertical(
        widgetRect.top() - widgetRect.height(), widgetRect.bottom() + widgetRect.height());
    CancelStaleRenders(nearbyRange.begin, nearbyRange.end, layout.scale);
    std::size_t renderBudget = render::kSurfaceRenderBytesPerPaint;
    std::vector<QRect> deferredSurfaceRects;
    for (const PendingSurface& pending : pendingSurfaces) {
        const Page& page = document.PageAt(pending.view.pageIndex);
        bool deferred = false;
        SurfaceEntry* entry = EnsureSurfaceEntry(pending.view, page, event->rect(), renderBudget, deferred);
        if (entry != nullptr) {
            paintSurfaces[pending.view.pageIndex] = entry;
        }
        if (deferred) {
            deferredSurfaceRects.push_back(pending.view.rect.toAlignedRect().intersected(rect()));
        }
        peakSurfaceBytes_ = std::max(peakSurfaceBytes_, CachedSurfaceBytes());
    }
    // Tiled pages also keep a full-page backdrop (zoom snapshot, pending-tile
    // underlay).  It spends what the visible tiles left of the budget.
    for (const PendingSurface& pending : pendingSurfaces) {
        const auto prepared = paintSurfaces.find(pending.view.pageIndex);
        if (prepared == paintSurfaces.end() || !prepared->second->tiled) {
            continue;
        }
        bool deferred = false;
        if (EnsureTiledBackdrop(pending.view, document.PageAt(pending.view.pageIndex), renderBudget, deferred)) {
            // The append may have moved the tiled entry.
            prepared->second = FindSurfaceEntry(pending.view.pageIndex, pending.view.scale, cachedDevicePixelRatio_);
        }
        if (deferred) {
            deferredSurfaceRects.push_back(pending.view.rect.toAlignedRect().intersected(rect()));
        }
    }
    PrefetchNearbyPages(nearbyRange.begin, nearbyRange.end, visibleRange.begin, visibleRange.end);

    for (std::size_t index = visibleRange.begin; index < visibleRange.end; ++index) {
        const CanvasPageView view = PageViewAt(layout, index);
        if (!view.valid || view.pageIndex >= document.PageCount()) {
            continue;
        }

        // Reference culling: a page is considered when it is within the paint
        // bounds plus 20 px (0 while a zoom session previews a snapshot).
        const qreal padding = zoomSession_.has_value() ? 0.0 : 20.0;
        if (view.rect.bottom() < clip.top() - padding || view.rect.top() > clip.bottom() + padding) {
            continue;
        }
        if (!view.rect.intersects(clip)) {
            continue;
        }
        if (!paintRegion.intersects(view.rect.toAlignedRect())) {
            continue;
        }

        const Page& page = document.PageAt(view.pageIndex);
        const bool liveStrokeOnPage = controller_.PendingStroke() != nullptr
            && controller_.PendingStrokePage() == view.pageIndex;
        // Reference App::PaintPage (App.cpp:9453-9472): a page with pending-erase
        // objects skips the surface cache and repaints live so the marked
        // objects can draw at kPendingEraseObjectOpacity.
        const render::PendingEraseIndices pendingErase = PendingEraseFor(view.pageIndex);
        const bool pageHasPendingErase = !pendingErase.Empty();
        // A move/transform gesture on this page blits the committed raster,
        // covers the vacated region with a once-per-gesture patch and paints
        // the dragged selection live on top — no per-sample re-render.
        const bool gestureOnPage = controller_.GesturePageIndex() == view.pageIndex
            && gesture_.pageIndex == view.pageIndex
            && !gesture_.only.Empty();
        // The pre-pass prepared this page's raster (a full surface or visible
        // tiles); a page whose raster was deferred is repainted next frame.
        SurfaceEntry* entry = nullptr;
        if (const auto prepared = paintSurfaces.find(view.pageIndex); prepared != paintSurfaces.end()) {
            entry = prepared->second;
        }
        bool gestureFallback = false;
        if (gestureOnPage && !pageHasPendingErase) {
            if (entry == nullptr) {
                entry = FindSurfaceEntry(view.pageIndex, view.scale, cachedDevicePixelRatio_);
            }
            if (gesture_.patch.isNull()
                || gesture_.scale != view.scale
                || gesture_.devicePixelRatio != cachedDevicePixelRatio_) {
                render::PageRenderParams params = RenderParamsForRegion(view);
                params.excluded = gesture_.excluded;
                // Refused above the raster budget: the bounded fallback below
                // covers the vacated region instead.
                gesture_.patch = render::RenderPageSurfaceRegion(page, params, gesture_.patchRegion);
                gesture_.scale = view.scale;
                gesture_.devicePixelRatio = cachedDevicePixelRatio_;
                if (!gesture_.patch.isNull()) {
                    gesture_.patch.setDevicePixelRatio(cachedDevicePixelRatio_);
                }
                ++surfaceRenders_;
            }
            if (entry == nullptr || gesture_.patch.isNull()) {
                // No committed raster (or no patch inside the budget) to
                // reuse: render the visible region once with the selection
                // excluded so later moves cannot ghost.
                gestureFallback = true;
                gesture_.patch = QImage();
                EnsureGestureFallback(view, page, event->rect());
            }
        } else if (pageHasPendingErase) {
            // The committed raster is still valid during an erase drag (marks
            // only fade; nothing is deleted yet).  Blit it and overlay the
            // re-rendered patch that carries the faded objects, instead of
            // re-painting the whole page vector-live every sample.
            if (entry == nullptr) {
                entry = FindSurfaceEntry(view.pageIndex, view.scale, cachedDevicePixelRatio_);
            }
            if (entry == nullptr) {
                entry = BestFullSurfaceEntry(view.pageIndex);
            }
        } else if (zoomSession_.has_value() && !liveStrokeOnPage) {
            // Zoom snapshot: reuse the newest raster (drawn scaled) until the
            // session settles, instead of re-rendering the page mid-gesture.
            if (entry == nullptr) {
                entry = FindSurfaceEntry(view.pageIndex, view.scale, cachedDevicePixelRatio_);
            }
        }

        painter.save();
        painter.setClipRect(view.rect);
        if (gestureOnPage && !pageHasPendingErase) {
            const qreal dpr = cachedDevicePixelRatio_ > 0.0 ? cachedDevicePixelRatio_ : 1.0;
            if (gestureFallback) {
                if (!gesture_.fallback.image.isNull()) {
                    // Raw device pixels: blit in a logical rect of device size /
                    // DPR (the tile rule above), 1:1.
                    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
                    painter.drawImage(
                        QRectF(
                            view.rect.left() + (gesture_.fallbackRegion.x() / dpr),
                            view.rect.top() + (gesture_.fallbackRegion.y() / dpr),
                            gesture_.fallback.image.width() / dpr,
                            gesture_.fallback.image.height() / dpr),
                        gesture_.fallback.image);
                } else {
                    render::PageRenderParams params = RenderParamsFor(view);
                    params.excluded = gesture_.excluded;
                    render::PaintPage(painter, page, view.rect.topLeft(), params);
                }
            } else if (entry != nullptr && BlitSurface(painter, view, *entry, event->rect())) {
                if (!gesture_.patch.isNull()) {
                    // Cover the region the selection vacated: the committed
                    // raster still shows it at its original position.  The
                    // patch is rendered at scale * DPR in device pixels, so it
                    // blits 1:1 at its region's top-left.
                    painter.drawImage(
                        QPointF(view.rect.left() + gesture_.patchRegion.x() * view.scale,
                            view.rect.top() + gesture_.patchRegion.y() * view.scale),
                        gesture_.patch);
                }
            } else {
                render::PageRenderParams params = RenderParamsFor(view);
                params.excluded = gesture_.excluded;
                render::PaintPage(painter, page, view.rect.topLeft(), params);
            }
        } else if (pageHasPendingErase) {
            // The committed raster is still valid during an erase drag (marks
            // only fade; nothing is deleted yet).  Blit it and overlay the
            // per-object fade tiles the membership diff queued, instead of
            // re-painting the whole page or the growing mark union.
            bool erasePatchReady = false;
            if (entry != nullptr && BlitSurface(painter, view, *entry, event->rect())) {
                erasePatchReady = PaintPendingErase(painter, view, page, event->rect());
            }
            if (!erasePatchReady) {
                // No reusable raster, or the fade tiles exceeded the raster
                // budget: repaint the page vector-live with the fade.
                render::PageRenderParams params = RenderParamsFor(view);
                params.pendingErase = pendingErase;
                render::PaintPage(painter, page, view.rect.topLeft(), params);
            }
        } else if (entry != nullptr && BlitSurface(painter, view, *entry, event->rect())) {
            // Cached raster blitted 1:1 (full surface or visible tiles).
            PaintCommittedInk(painter, view, page);
        } else if (PaintUnderlay(painter, view, nullptr)) {
            // No fresh raster at this scale yet (deferred replacement, a zoom
            // session, or an edit whose re-render is pending): the page's other
            // rasters, resampled, with the sharpest on top.
            PaintCommittedInk(painter, view, page);
        } else if (AnyRenderPending(view.pageIndex)) {
            // Its raster is on the way from the render worker: a blank page
            // for these frames, instead of painting it vector-live here (a
            // PDF background or dense ink would stall this paint).
            painter.fillRect(view.rect, QColor::fromRgba(DisplayColorsFor(view.pageIndex).Background(0xFFFFFFFFU)));
            PaintCommittedInk(painter, view, page);
        } else {
            // Nothing cached at any scale: paint the page vector-live.  This is
            // bounded memory; the pre-pass's deferred render replaces it.
            render::PaintPage(painter, page, view.rect.topLeft(), RenderParamsFor(view));
        }

        if (gestureOnPage && !pageHasPendingErase) {
            if (!gesture_.transform && !gesture_.items.empty()) {
                // Move: blit each object's cached raster at its live offset.
                // The rasters are rendered once per gesture at scale * DPR.
                if (gesture_.itemsScale != view.scale
                    || gesture_.itemsDevicePixelRatio != cachedDevicePixelRatio_) {
                    const float deviceScale = view.scale * cachedDevicePixelRatio_;
                    for (GestureItem& item : gesture_.items) {
                        float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
                        float margin = 2.0f;
                        render::ExcludedIndices one;
                        std::vector<std::size_t>* list = nullptr;
                        bool valid = true;
                        switch (item.kind) {
                        case ObjectKind::Stroke:
                            list = &one.strokes;
                            if (item.index >= page.strokes.size()
                                || !StrokeBounds(page.strokes[item.index], &minX, &minY, &maxX, &maxY)) {
                                valid = false;
                                break;
                            }
                            margin = page.strokes[item.index].style.width * 0.5f + 2.0f;
                            item.trackX = page.strokes[item.index].points.front().x;
                            item.trackY = page.strokes[item.index].points.front().y;
                            break;
                        case ObjectKind::Image:
                            list = &one.images;
                            if (item.index >= page.images.size()) {
                                valid = false;
                                break;
                            }
                            minX = page.width;
                            minY = page.height;
                            for (const Vec2& corner : ImageCorners(page.images[item.index])) {
                                minX = std::min(minX, corner.x);
                                minY = std::min(minY, corner.y);
                                maxX = std::max(maxX, corner.x);
                                maxY = std::max(maxY, corner.y);
                            }
                            item.trackX = page.images[item.index].x;
                            item.trackY = page.images[item.index].y;
                            break;
                        case ObjectKind::Text:
                            list = &one.texts;
                            if (item.index >= page.texts.size()) {
                                valid = false;
                                break;
                            }
                            {
                                const text::QtTextBounds textBounds =
                                    text::MeasurePageTextBoundsQt(page.texts[item.index], page.width);
                                minX = page.width;
                                minY = page.height;
                                maxX = 0.0f;
                                maxY = 0.0f;
                                for (const Vec2& corner : RotatedRectCorners(
                                        textBounds.left, textBounds.top, textBounds.right, textBounds.bottom,
                                        page.texts[item.index].rotationDegrees)) {
                                    minX = std::min(minX, corner.x);
                                    minY = std::min(minY, corner.y);
                                    maxX = std::max(maxX, corner.x);
                                    maxY = std::max(maxY, corner.y);
                                }
                            }
                            item.trackX = page.texts[item.index].x;
                            item.trackY = page.texts[item.index].y;
                            break;
                        case ObjectKind::Latex:
                            list = &one.latexes;
                            if (item.index >= page.latexes.size()) {
                                valid = false;
                                break;
                            }
                            {
                                const LatexBounds latexBounds =
                                    MeasurePageLatexBounds(page.latexes[item.index], page.width);
                                minX = page.width;
                                minY = page.height;
                                maxX = 0.0f;
                                maxY = 0.0f;
                                for (const Vec2& corner : RotatedRectCorners(
                                        latexBounds.left, latexBounds.top, latexBounds.right, latexBounds.bottom,
                                        page.latexes[item.index].rotationDegrees)) {
                                    minX = std::min(minX, corner.x);
                                    minY = std::min(minY, corner.y);
                                    maxX = std::max(maxX, corner.x);
                                    maxY = std::max(maxY, corner.y);
                                }
                            }
                            item.trackX = page.latexes[item.index].x;
                            item.trackY = page.latexes[item.index].y;
                            break;
                        }
                        if (!valid) {
                            item.image = QImage();
                            item.live = false;
                            continue;
                        }
                        item.originX = minX - margin;
                        item.originY = minY - margin;
                        item.width = (maxX - minX) + margin * 2.0f;
                        item.height = (maxY - minY) + margin * 2.0f;
                        list->push_back(item.index);
                        // Check the raster size before allocating: an object
                        // spanning the page at max zoom/DPR would otherwise ask
                        // for an impossible image every gesture.
                        const std::optional<QSize> rasterSize = render::CheckedRasterSize(
                            static_cast<double>(item.width) * deviceScale,
                            static_cast<double>(item.height) * deviceScale);
                        if (!rasterSize.has_value()) {
                            item.image = QImage();
                            item.live = true;
                            continue;
                        }
                        item.live = false;
                        render::PageRenderParams params = RenderParamsFor(view);
                        params.scale = deviceScale;
                        params.devicePixelRatio = 1.0f;
                        params.textPixelRatio = cachedDevicePixelRatio_;
                        item.image = QImage(*rasterSize, QImage::Format_ARGB32_Premultiplied);
                        item.image.fill(Qt::transparent);
                        QPainter itemPainter(&item.image);
                        render::PaintPageSubset(itemPainter, page,
                            QPointF(-item.originX * deviceScale, -item.originY * deviceScale),
                            params, one);
                        itemPainter.end();
                        item.image.setDevicePixelRatio(cachedDevicePixelRatio_);
                    }
                    gesture_.itemsScale = view.scale;
                    gesture_.itemsDevicePixelRatio = cachedDevicePixelRatio_;
                    ++surfaceRenders_;
                }
                for (const GestureItem& item : gesture_.items) {
                    if (item.live) {
                        // Above the raster budget: paint just this object live
                        // on top (bounded memory, exact vector output).
                        render::ExcludedIndices one;
                        switch (item.kind) {
                        case ObjectKind::Stroke:
                            one.strokes.push_back(item.index);
                            break;
                        case ObjectKind::Image:
                            one.images.push_back(item.index);
                            break;
                        case ObjectKind::Text:
                            one.texts.push_back(item.index);
                            break;
                        case ObjectKind::Latex:
                            one.latexes.push_back(item.index);
                            break;
                        }
                        render::PaintPageSubset(painter, page, view.rect.topLeft(), RenderParamsFor(view), one);
                        continue;
                    }
                    if (item.image.isNull()) {
                        continue;
                    }
                    float currentX = item.trackX;
                    float currentY = item.trackY;
                    switch (item.kind) {
                    case ObjectKind::Stroke:
                        if (item.index < page.strokes.size() && !page.strokes[item.index].points.empty()) {
                            currentX = page.strokes[item.index].points.front().x;
                            currentY = page.strokes[item.index].points.front().y;
                        }
                        break;
                    case ObjectKind::Image:
                        if (item.index < page.images.size()) {
                            currentX = page.images[item.index].x;
                            currentY = page.images[item.index].y;
                        }
                        break;
                    case ObjectKind::Text:
                        if (item.index < page.texts.size()) {
                            currentX = page.texts[item.index].x;
                            currentY = page.texts[item.index].y;
                        }
                        break;
                    case ObjectKind::Latex:
                        if (item.index < page.latexes.size()) {
                            currentX = page.latexes[item.index].x;
                            currentY = page.latexes[item.index].y;
                        }
                        break;
                    }
                    painter.drawImage(
                        QPointF(view.rect.left() + (item.originX + currentX - item.trackX) * view.scale,
                            view.rect.top() + (item.originY + currentY - item.trackY) * view.scale),
                        item.image);
                }
            } else {
                // Transform: the dragged selection paints live on top of the
                // patched raster (scaling/rotation change stroke widths and
                // text layout, so cached rasters do not apply).
                render::PaintPageSubset(painter, page, view.rect.topLeft(), RenderParamsFor(view), gesture_.only);
            }
        }

        // A snapped stroke's freehand original, faded under the shape.  The
        // fixed geometry is rasterized once per view scale/DPR; fade ticks
        // only blit it at the current opacity.
        if (snapGhost_.has_value() && snapGhost_->pageIndex == view.pageIndex) {
            painter.save();
            painter.translate(view.rect.topLeft());
            const render::PageRenderParams ghostParams = RenderParamsFor(view);
            if (EnsureSnapGhostRaster(view)) {
                render::PaintStrokePreviewRaster(painter, snapGhost_->raster, ghostParams, SnapGhostOpacity());
                ++snapGhostRasterPaints_;
            } else {
                // Over the raster budget (or allocation failure): the vector
                // is the previous, always-correct fallback.
                render::PaintStrokePreview(painter, snapGhost_->stroke, ghostParams, SnapGhostOpacity());
                ++snapGhostVectorPaints_;
            }
            painter.restore();
        }

        if (liveStrokeOnPage) {
            if (const Stroke* pending = controller_.PendingStroke(); pending != nullptr) {
                painter.save();
                painter.translate(view.rect.topLeft());
                if (SyncStrokeLayer(*pending, liveStroke_, view)) {
                    // Stabilized ink is composited in the layer raster; only
                    // the provisional tail (two segments at most) is drawn
                    // live, so a paint no longer costs O(stroke points).
                    // The image is untagged device pixels, so the blit passes
                    // an explicit logical-size rect (device px / dpr) at
                    // pageRect's device-snapped origin — the point overload
                    // would stretch the raster dpr-fold.
                    const float dpr = strokeLayer_.devicePixelRatio > 0.0f
                        ? strokeLayer_.devicePixelRatio : 1.0f;
                    painter.drawImage(QRectF(
                            static_cast<qreal>(strokeLayer_.pageRect.x() * view.scale),
                            static_cast<qreal>(strokeLayer_.pageRect.y() * view.scale),
                            static_cast<qreal>(strokeLayer_.image.width() / dpr),
                            static_cast<qreal>(strokeLayer_.image.height() / dpr)),
                        strokeLayer_.image);
                    strokeLayerBlitBytes_ += static_cast<std::uint64_t>(strokeLayer_.image.sizeInBytes());
                    const std::size_t tailPoints = PaintStrokeTail(painter, *pending, liveStroke_, view);
                    lastLiveStrokePaintPoints_ = static_cast<std::uint64_t>(
                        strokeLayer_.lastSyncRawPoints + tailPoints);
                } else {
                    render::PaintStrokePreview(painter, *pending, RenderParamsFor(view), 1.0f);
                    lastLiveStrokePaintPoints_ = static_cast<std::uint64_t>(liveStroke_.points.size());
                }
                painter.restore();
            }
        }

        // Live LaTeX preview while the source box is open.  The formula is
        // parsed once when the source/style changes (RefreshLatexPreview);
        // painting only draws it.
        if (latexEditor_ != nullptr && latexEditor_->isVisible()
            && editOverlay_.has_value() && editOverlay_->page == view.pageIndex
            && editOverlay_->kind == EditOverlayKey::Kind::Latex) {
            if (const PageLatex* object = controller_.EditingLatexObject();
                object != nullptr && latexPreviewFormula_ != nullptr) {
                painter.save();
                painter.translate(view.rect.topLeft());
                latex::Draw(latexPreviewFormula_, painter, object->x * view.scale, object->y * view.scale, view.scale,
                    DisplayColorsFor(view.pageIndex).Annotation(object->color));
                painter.restore();
            }
        }
        painter.restore();

        // Page border, drawn on top of the page edge like the reference.
        painter.save();
        painter.setPen(QPen(ChromeColor(Chrome().pageBorder), 1.0));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(view.rect.adjusted(0.5, 0.5, -0.5, -0.5));
        painter.restore();

        ++paintedPages;
    }

    lastPaintPageCount_ = paintedPages;
    peakPaintSurfaceBytes_ = std::max(peakPaintSurfaceBytes_, lastPaintSurfaceBytes_);
    // The accumulated transient region was just consumed by this paint; the
    // next gesture samples start a fresh region.
    transientDirty_ = QRegion();
    TrimSurfaceCache(visiblePages);
    for (const QRect& deferred : deferredSurfaceRects) {
        // Spread zoom-settle (and above-budget tile) replacements across
        // frames: repaint only the pages that still owe a raster.
        update(deferred);
    }
    // The erase drag's fading trail floats above the pages like the
    // selection chrome (Excalidraw: rgba(0, 0, 0, 0.2) on the light theme,
    // rgba(255, 255, 255, 0.2) on the dark one).
    if (const std::int64_t now = eraserTrailClock_.elapsed(); eraserTrail_.Visible(now)) {
        eraserTrailOutline_.vertices.clear();
        eraserTrailOutline_.polygonEnds.clear();
        const std::size_t vertexCapacity = eraserTrailOutline_.vertices.capacity();
        const std::size_t polygonCapacity = eraserTrailOutline_.polygonEnds.capacity();
        eraserTrail_.AppendOutline(now, kEraserTrailTolerance, eraserTrailOutline_);
        if (eraserTrailOutline_.vertices.capacity() != vertexCapacity
            || eraserTrailOutline_.polygonEnds.capacity() != polygonCapacity) {
            ++eraserTrailOutlineGrowths_;
        }
        const int pathCapacity = eraserTrailPath_.capacity();
        render::BuildInkOutlinePath(eraserTrailOutline_, eraserTrailPath_);
        if (eraserTrailPath_.capacity() != pathCapacity) {
            ++eraserTrailPathGrowths_;
        }
        painter.save();
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(Qt::NoPen);
        const int shade = darkPages_ != nullptr ? 255 : 0;
        painter.fillPath(eraserTrailPath_, QColor(shade, shade, shade, kEraserTrailAlpha));
        painter.restore();
    }
    PaintTextCreatePreview(painter);
    PaintSelectionOverlay(painter);
    // Overlay placement follows geometry/source changes, not paint: a repaint
    // must not re-parse the live preview or reapply mask/geometry.
    painter.end();
    if (smoothScrollPaintPending_ && (visibleRegion() - event->region()).isEmpty()) {
        // The display-cadence frame queued by UpdateSmoothScrollFrame is now
        // presented.  Only a paint of everything visible counts: the queued
        // update is a full repaint, so a local damage paint must not release
        // the frame clock early.  Qt clips that full repaint by opaque
        // siblings and children (the open pages sidebar is one), so it
        // arrives as the visible region, not as rect().  Re-arm only
        // after the paint, keeping at most one frame in flight.
        smoothScrollPaintPending_ = false;
        smoothScrollFramePending_ = false;
        if (smoothScroll_.has_value()) {
            RequestSmoothScrollFrame();
        }
    }
}

void CanvasWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    // The fit scale depends on the canvas width, so the page layout changes with
    // the widget; the reference frontend re-derives it on every paint as well.
    NotifyViewportChanged();
}

// --- interaction -----------------------------------------------------------

void CanvasWidget::BeginStrokeAt(const QPointF& logical) {
    PointerSample sample;
    sample.position = logical;
    sample.button = Qt::LeftButton;
    sample.buttons = Qt::LeftButton;
    sample.timestamp = 0;
    HandlePointerPress(sample);
}

bool CanvasWidget::ExtendStrokeTo(const QPointF& logical) {
    PointerSample sample;
    sample.position = logical;
    sample.buttons = Qt::LeftButton;
    HandlePointerMove(sample);
    return true;
}

void CanvasWidget::EndStroke() {
    PointerSample sample;
    sample.position = lastPointerPosition_;
    HandlePointerRelease(sample);
}

void CanvasWidget::CancelStroke() {
    HandlePointerCancel(CancelReason::Escape);
}

// --- editing overlay -------------------------------------------------------

bool CanvasWidget::EditOverlayActive() const {
    // The controller owns edit state; the cached key is only a placement hint,
    // so it must never decide whether an edit is live.
    return controller_.EditingTextIndex().has_value() || controller_.EditingLatexIndex().has_value();
}

bool CanvasWidget::BeginEditAt(const QPointF& logical) {
    const std::optional<CanvasPageView> hit = HitTestPageView(logical);
    if (!hit.has_value()) {
        return false;
    }
    const Document& document = controller_.DocumentRef();
    const Page& page = document.PageAt(hit->pageIndex);
    const Vec2 pagePoint = ScreenToPage(*hit, logical, false);

    // Topmost first: LaTeX renders above text, which renders above strokes.
    for (std::size_t index = page.latexes.size(); index-- > 0U;) {
        const PageLatex& object = page.latexes[index];
        const latex::FormulaMetrics metrics = latex::Measure(latex::Parse(object));
        if (pagePoint.x >= object.x && pagePoint.x <= object.x + metrics.width
            && pagePoint.y >= object.y && pagePoint.y <= object.y + metrics.height) {
            bool begun = false;
            RunEditTransition(hit->pageIndex, [&]() { begun = controller_.BeginLatexEdit(hit->pageIndex, index); });
            if (begun) {
                SyncEditOverlay();
                return true;
            }
        }
    }
    for (std::size_t index = page.texts.size(); index-- > 0U;) {
        const PageText& object = page.texts[index];
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(object, page.width);
        if (pagePoint.x >= bounds.left && pagePoint.x <= bounds.right
            && pagePoint.y >= bounds.top && pagePoint.y <= bounds.bottom) {
            bool begun = false;
            RunEditTransition(hit->pageIndex, [&]() { begun = controller_.BeginTextEdit(hit->pageIndex, index); });
            if (begun) {
                SyncEditOverlay();
                return true;
            }
        }
    }
    return false;
}

bool CanvasWidget::EditOverlayOwnsPoint(const QPointF& logical) const {
    if (textEditor_ != nullptr && textEditor_->isVisible() && textEditor_->geometry().contains(logical.toPoint())) {
        return true;
    }
    if (latexEditor_ != nullptr && latexEditor_->isVisible() && latexEditor_->geometry().contains(logical.toPoint())) {
        return true;
    }
    return false;
}

void CanvasWidget::SyncEditOverlay() {
    if (controller_.EditingTextIndex().has_value() && controller_.EditingTextObject() != nullptr) {
        const EditOverlayKey key {
            EditOverlayKey::Kind::Text,
            controller_.EditingPageIndex(),
            *controller_.EditingTextIndex(),
        };
        if (editOverlay_.has_value() && *editOverlay_ == key
            && textEditor_ != nullptr && textEditor_->isVisible()) {
            return;
        }
        editOverlay_ = key;
        ShowTextOverlay(*controller_.EditingTextObject());
        return;
    }
    if (controller_.EditingLatexIndex().has_value() && controller_.EditingLatexObject() != nullptr) {
        const EditOverlayKey key {
            EditOverlayKey::Kind::Latex,
            controller_.EditingPageIndex(),
            *controller_.EditingLatexIndex(),
        };
        if (editOverlay_.has_value() && *editOverlay_ == key
            && latexEditor_ != nullptr && latexEditor_->isVisible()) {
            return;
        }
        editOverlay_ = key;
        ShowLatexOverlay(*controller_.EditingLatexObject());
        return;
    }
    HideOverlays();
}

void CanvasWidget::CommitActiveEdit() {
    const bool committingText = textEditor_ != nullptr && controller_.EditingTextIndex().has_value();
    const bool committingLatex = !committingText && latexEditor_ != nullptr && controller_.EditingLatexIndex().has_value();
    PageText edited {};
    QString latexSource;
    if (committingText) {
        edited = CaptureEditedText();
    } else if (committingLatex) {
        latexSource = latexEditor_->toPlainText();
    }
    // Drop the overlay state before notifying the controller: EditStateChanged is
    // delivered synchronously, and a consumer that gates on whether an editor owns
    // the keyboard must never observe an overlay that is already being closed.
    HideOverlays();
    RunEditTransition(controller_.EditingPageIndex(), [&]() {
        if (committingText) {
            controller_.CommitTextEdit(std::move(edited));
        } else if (committingLatex) {
            controller_.CommitLatexEdit(latexSource);
        }
    });
    update();
}

void CanvasWidget::CommitActiveEditFromKeyboard() {
    // Excalidraw selects a text submitted from the keyboard (Escape,
    // Ctrl+Enter), so it can be moved, resized or deleted next.  The object
    // is found again by id: the commit may reorder or (emptied) remove it.
    const std::size_t pageIndex = controller_.EditingPageIndex();
    std::optional<std::uint64_t> textId;
    std::optional<std::uint64_t> latexId;
    if (const PageText* text = controller_.EditingTextObject(); text != nullptr && controller_.EditingTextIndex().has_value()) {
        textId = text->id;
    } else if (const PageLatex* latex = controller_.EditingLatexObject();
               latex != nullptr && controller_.EditingLatexIndex().has_value()) {
        latexId = latex->id;
    }
    CommitActiveEdit();

    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount() || (!textId.has_value() && !latexId.has_value())) {
        return;
    }
    const Page& page = document.PageAt(pageIndex);
    PageSelection selection;
    for (std::size_t index = 0; textId.has_value() && index < page.texts.size(); ++index) {
        if (page.texts[index].id == *textId) {
            selection.texts.push_back(index);
        }
    }
    for (std::size_t index = 0; latexId.has_value() && index < page.latexes.size(); ++index) {
        if (page.latexes[index].id == *latexId) {
            selection.latexes.push_back(index);
        }
    }
    if (!selection.Empty()) {
        controller_.SelectObjects(pageIndex, std::move(selection));
        update();
        emit KeyboardCommitSelected();
    }
}

void CanvasWidget::CancelActiveEdit() {
    const bool cancellingText = controller_.EditingTextIndex().has_value();
    const bool cancellingLatex = controller_.EditingLatexIndex().has_value();
    // Same ordering as CommitActiveEdit: the overlay goes away before the
    // controller notifies its EditStateChanged consumers.
    HideOverlays();
    RunEditTransition(controller_.EditingPageIndex(), [&]() {
        if (cancellingText) {
            controller_.CancelTextEdit();
        }
        if (cancellingLatex) {
            controller_.CancelLatexEdit();
        }
    });
    update();
}

void CanvasWidget::EnsureTextEditor() {
    if (textEditor_ != nullptr) {
        return;
    }
    textEditor_ = new InlineMathTextEdit(this);
    textEditor_->setAcceptRichText(false);
    // The editor IS the live preview: frameless and transparent so the styled
    // text sits directly on the page (the committed object is excluded from
    // the cached surface while it is being edited).
    textEditor_->setFrameShape(QFrame::NoFrame);
    textEditor_->setStyleSheet(QStringLiteral("QTextEdit { background: transparent; border: none; }"));
    textEditor_->setAutoFillBackground(false);
    textEditor_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    textEditor_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    textEditor_->installEventFilter(this);
    textEditor_->hide();
    // Only real user edits refit the box; the editor's internal placeholder
    // swaps also emit QTextEdit::textChanged but must not.
    connect(textEditor_, &InlineMathTextEdit::ContentEdited, this, [this]() { FitTextEditor(); });
    // A caret-driven formula expansion/collapse changes the editor's laid-out
    // size but not the model; resize/place without refitting the box.
    connect(textEditor_, &InlineMathTextEdit::FormulaLayoutChanged, this, [this]() { PositionOverlays(); });
}

void CanvasWidget::EnsureLatexEditor() {
    if (latexEditor_ == nullptr) {
        latexEditor_ = new QPlainTextEdit(this);
        latexEditor_->setFrameShape(QFrame::Box);
        latexEditor_->installEventFilter(this);
        latexEditor_->hide();
        connect(latexEditor_, &QPlainTextEdit::textChanged, this, [this]() {
            // The source changed: re-parse the live preview once, then queue
            // one completion refresh (a keystroke also moves the cursor).
            RefreshLatexPreview();
            ScheduleLatexPopupRefresh();
            update();
        });
        connect(latexEditor_, &QPlainTextEdit::cursorPositionChanged, this, [this]() { ScheduleLatexPopupRefresh(); });
    }
    if (latexPopup_ == nullptr) {
        latexPopup_ = new QListView(this);
        latexPopupModel_ = new QStringListModel(latexPopup_);
        latexPopup_->setModel(latexPopupModel_);
        latexPopup_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        latexPopup_->setUniformItemSizes(true);
        latexPopup_->hide();
    }
}

void CanvasWidget::ShowTextOverlay(const PageText& text) {
    EnsureTextEditor();
    const CanvasPageView view = editOverlay_.has_value()
        ? CalculatePageView(editOverlay_->page)
        : CanvasPageView {};
    textEditScale_ = view.valid ? view.scale : 1.0f;
    textEditor_->document()->setDocumentMargin(0.0);
    ApplyTextEditorWrap(text);
    {
        // Typing continues the style of the text before the caret (the end of
        // the object), like any editor; an empty object types in its own
        // style through the block char format LoadPageText applies.
        QSignalBlocker blocker(textEditor_);
        textEditor_->LoadPageText(text, textEditScale_);
    }
    ApplyTextEditorColors();
    textEditor_->show();
    textEditor_->raise();
    textEditor_->setFocus(Qt::OtherFocusReason);
    PositionOverlays();
    update();
}

void CanvasWidget::ApplyTextEditorColors() {
    if (textEditor_ == nullptr) {
        return;
    }
    const bool dark = editOverlay_.has_value() && editOverlay_->kind == EditOverlayKey::Kind::Text
        && DisplayColorsFor(editOverlay_->page).Active();
    if (dark == (textEditor_->graphicsEffect() != nullptr)) {
        return;
    }
    // The editor owns (and deletes) the effect it is given or replaces.
    textEditor_->setGraphicsEffect(dark ? new PageRecolorEffect(darkPages_, textEditor_) : nullptr);
}

void CanvasWidget::ApplyTextEditorWrap(const PageText& text) {
    // Match the canvas renderer's text option (TextLayoutQt BuildDocument):
    // same wrap mode and paragraph alignment so the live preview wraps and
    // aligns exactly like the committed object.  Preserve the existing option
    // so the font-size-relative tabStopDistance survives wrap/alignment updates.
    QTextOption option = textEditor_->document()->defaultTextOption();
    option.setWrapMode(text.width > 0.0f
        ? QTextOption::WrapAtWordBoundaryOrAnywhere
        : QTextOption::NoWrap);
    option.setAlignment(TextAlignmentFor(text.alignment));
    textEditor_->document()->setDefaultTextOption(option);
    textEditor_->setLineWrapMode(text.width > 0.0f
        ? QTextEdit::FixedPixelWidth
        : QTextEdit::NoWrap);
    // FixedPixelWidth wraps at lineWrapColumnOrWidth, which defaults to 0 and
    // stays 0 without this call - that wrapped every character onto its own
    // line the moment a resized (fixed-width) text object reopened. The wrap
    // width is the object's page width at the view scale, same as the
    // committed layout; PositionOverlays keeps it in sync on zoom.
    if (text.width > 0.0f) {
        textEditor_->setLineWrapColumnOrWidth(text::TextWrapWidthPx(text, textEditScale_));
    } else {
        // A non-wrapping QTextEdit aligns within its viewport only after one
        // of its own relayouts (a resize or a wrap-mode change) has seen
        // aligned content; an alignment change is neither, so give the
        // document the width it aligns in now.
        textEditor_->document()->setPageSize(QSizeF(textEditor_->viewport()->width(), -1.0));
    }
}

void CanvasWidget::FitTextEditor() {
    const PageText* object = controller_.EditingTextObject();
    if (textEditor_ == nullptr || object == nullptr || !editOverlay_.has_value()) {
        return;
    }
    const float widthBefore = object->width;
    controller_.FitEditingText(textEditor_->CapturePageText(), MaxAutoTextWidth(editOverlay_->page));
    // Excalidraw's autoResize flip: the text stopped growing and wraps from
    // here on, in the editor as on the page, and is scrolled into view.
    if (const PageText* fitted = controller_.EditingTextObject(); fitted != nullptr && fitted->width != widthBefore) {
        ApplyTextEditorWrap(*fitted);
        RevealEditedText(*fitted);
    }
    PositionOverlays();
}

void CanvasWidget::RevealEditedText(const PageText& text) {
    // scrollBoundsIntoView(tooLarge: "leave"): pans the box between the
    // padded canvas edges, on each axis only if it fits there.
    const CanvasPageView view = CalculatePageView(editOverlay_->page);
    if (!view.valid) {
        return;
    }
    const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, 0.0f);
    const qreal scale = static_cast<qreal>(view.scale);
    const QRectF box(
        view.rect.left() + (static_cast<qreal>(bounds.left) * scale),
        view.rect.top() + (static_cast<qreal>(bounds.top) * scale),
        static_cast<qreal>(bounds.right - bounds.left) * scale,
        static_cast<qreal>(bounds.bottom - bounds.top) * scale);
    const qreal padding = static_cast<qreal>(text::kTextViewportPaddingPx);
    const QRectF room = VisibleCanvasRect().adjusted(padding, padding, -padding, -padding);
    // A text that just started wrapping is exactly as wide as the room (both
    // come from the same view width), give or take float rounding.
    const auto shift = [](qreal low, qreal high, qreal roomLow, qreal roomHigh) -> qreal {
        if (high - low > roomHigh - roomLow + 1.0) {
            return 0.0;
        }
        if (low < roomLow) {
            return roomLow - low;
        }
        return high > roomHigh ? roomHigh - high : 0.0;
    };
    const QPointF delta(
        shift(box.left(), box.right(), room.left(), room.right()),
        shift(box.top(), box.bottom(), room.top(), room.bottom()));
    if (!delta.isNull()) {
        PanBy(delta);
    }
}

float CanvasWidget::MaxAutoTextWidth(std::size_t pageIndex) const {
    const CanvasPageView view = CalculatePageView(pageIndex);
    return text::MaxAutoTextWidth(static_cast<float>(VisibleCanvasRect().width()), view.valid ? view.scale : 1.0f);
}

void CanvasWidget::SetTextEditAlignment(TextAlignment alignment) {
    controller_.SetEditingTextAlignment(alignment);
    const PageText* object = controller_.EditingTextObject();
    if (textEditor_ == nullptr || object == nullptr) {
        return;
    }
    // The editor aligns every paragraph through its document's default
    // option, the same one the committed layout uses.
    ApplyTextEditorWrap(*object);
    PositionOverlays();
    update();
}

void CanvasWidget::ShowLatexOverlay(const PageLatex& object) {
    EnsureLatexEditor();
    {
        QSignalBlocker blocker(latexEditor_);
        latexEditor_->setPlainText(FromUtf16(object.content));
        QTextCursor cursor = latexEditor_->textCursor();
        cursor.setPosition(static_cast<int>(object.content.size()));
        latexEditor_->setTextCursor(cursor);
    }
    latexEditor_->show();
    latexEditor_->raise();
    latexEditor_->setFocus(Qt::OtherFocusReason);
    RefreshLatexPreview();
    RefreshLatexPopup();
    update();
}

void CanvasWidget::RefreshLatexPreview() {
    const PageLatex* object = controller_.EditingLatexObject();
    if (latexEditor_ == nullptr || object == nullptr) {
        latexPreviewFormula_ = nullptr;
        latexPreviewMetrics_ = latex::FormulaMetrics {};
        return;
    }
    const PageLatex preview = LiveLatexPreview(*object);
    ++latexPreviewParses_;
    const latex::FormulaHandle formula = latex::Parse(preview);
    latexPreviewFormula_ = formula;
    if (formula != nullptr) {
        latexPreviewMetrics_ = latex::Measure(formula);
    }
    // The source box and popup sit around the parsed formula.
    PositionOverlays();
}

void CanvasWidget::ScheduleLatexPopupRefresh() {
    if (latexPopupRefreshScheduled_) {
        return;
    }
    latexPopupRefreshScheduled_ = true;
    QTimer::singleShot(0, this, [this]() {
        latexPopupRefreshScheduled_ = false;
        RefreshLatexPopup();
    });
}

void CanvasWidget::HideOverlays() {
    editOverlay_.reset();
    textEditScale_ = 1.0f;
    latexPreviewFormula_ = nullptr;
    latexPreviewMetrics_ = latex::FormulaMetrics {};
    latexSuggestions_.clear();
    if (latexPopupModel_ != nullptr) {
        latexPopupModel_->setStringList({});
    }
    if (latexPopup_ != nullptr) {
        latexPopup_->setCurrentIndex(QModelIndex());
        latexPopup_->hide();
    }
    if (textEditor_ != nullptr) {
        textEditor_->hide();
    }
    if (latexEditor_ != nullptr) {
        latexEditor_->hide();
    }
    setFocus(Qt::OtherFocusReason);
}

void CanvasWidget::PositionOverlays() {
    if (!editOverlay_.has_value()) {
        return;
    }
    const Document& document = controller_.DocumentRef();
    if (editOverlay_->page >= document.PageCount()) {
        return;
    }
    const CanvasPageView view = CalculatePageView(editOverlay_->page);
    if (!view.valid || view.scale <= 0.0f) {
        return;
    }
    ++overlayPlacements_;

    if (textEditor_ != nullptr && textEditor_->isVisible() && controller_.EditingTextObject() != nullptr) {
        const PageText& object = *controller_.EditingTextObject();
        // The editor is the live preview: fonts are formatted at the view
        // scale, so a zoom change mid-edit re-formats at the new scale (the
        // editor round-trips content, caret and undo history).
        if (std::abs(view.scale - textEditScale_) > 0.0001f) {
            textEditScale_ = view.scale;
            QSignalBlocker blocker(textEditor_);
            textEditor_->SetDisplayScale(view.scale);
        }
        // The editor sits on the box the committed text lays out in.  A
        // growing text's editor does not wrap, and QTextEdit then aligns its
        // lines within the whole viewport: the caret room is added on the side
        // the alignment leaves free, so the lines land where the committed
        // render puts them.  A wrapping editor aligns within its wrap width.
        // Trailing blanks count in the editor but not in the box; the editor
        // still makes room for them so it never scrolls its own content.
        constexpr qreal kCaretRoom = 4.0;
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(object, 0.0f);
        const bool grows = object.width <= 0.0f;
        const qreal alignmentShare = !grows ? 0.0
            : (object.alignment == TextAlignment::Center ? 0.5 : (object.alignment == TextAlignment::Right ? 1.0 : 0.0));
        const qreal boxWidth = static_cast<qreal>(bounds.right - bounds.left) * view.scale;
        const qreal left = view.rect.left() + (static_cast<qreal>(object.x) * view.scale) - (kCaretRoom * alignmentShare);
        const qreal top = view.rect.top() + (static_cast<qreal>(object.y) * view.scale);
        const qreal width = (grows ? std::max(boxWidth, textEditor_->document()->idealWidth()) : boxWidth) + kCaretRoom;
        const qreal height = std::max<qreal>(8.0, textEditor_->document()->size().height() + 4.0);
        const QRect geometry(QPoint(static_cast<int>(std::lround(left)), static_cast<int>(std::lround(top))),
                             QSize(static_cast<int>(std::lround(width)), static_cast<int>(std::lround(height))));
        if (textEditor_->geometry() != geometry) {
            textEditor_->setGeometry(geometry);
        }
        // Committed text is clipped to the page rect; mask the editor the same
        // way so the live preview cannot draw past the page edge.
        const QRect clip = geometry.intersected(view.rect.toAlignedRect()).translated(-geometry.topLeft());
        if (object.width > 0.0f) {
            const int wrapWidth = text::TextWrapWidthPx(object, view.scale);
            if (textEditor_->lineWrapColumnOrWidth() != wrapWidth) {
                textEditor_->setLineWrapColumnOrWidth(wrapWidth);
            }
        }
        const QRegion mask(clip);
        if (textEditor_->mask() != mask) {
            textEditor_->setMask(mask);
        }
    }
    if (const PageLatex* editing = controller_.EditingLatexObject();
        latexEditor_ != nullptr && latexEditor_->isVisible() && editing != nullptr) {
        // Placement only: the live formula and its metrics were produced by
        // RefreshLatexPreview when the source/style changed.
        const PageLatex& object = *editing;
        const latex::FormulaMetrics& metrics = latexPreviewMetrics_;
        const qreal objectLeft = view.rect.left() + (static_cast<qreal>(object.x) * view.scale);
        const qreal objectTop = view.rect.top() + (static_cast<qreal>(object.y) * view.scale);
        const qreal objectHeight = std::max<qreal>(8.0, static_cast<qreal>(metrics.height) * view.scale);
        const qreal width = std::max<qreal>(kTextEditorMinWidth, static_cast<qreal>(metrics.width) * view.scale);

        // Source box below the equation, or above it when there is no room.
        const int belowTop = static_cast<int>(std::lround(objectTop + objectHeight + kLatexSourceBoxGap));
        const bool placeBelow = belowTop + kLatexSourceBoxHeight <= height();
        const int top = placeBelow
            ? belowTop
            : static_cast<int>(std::lround(objectTop)) - kLatexSourceBoxHeight - kLatexSourceBoxGap;
        const QRect geometry(QPoint(static_cast<int>(std::lround(objectLeft)), top),
                             QSize(static_cast<int>(std::lround(width)), kLatexSourceBoxHeight));
        if (latexEditor_->geometry() != geometry) {
            latexEditor_->setGeometry(geometry);
        }

        if (latexPopup_ != nullptr && latexPopup_->isVisible()) {
            const int popupTop = placeBelow ? geometry.bottom() + 2 : geometry.top() - kLatexPopupHeight - 2;
            latexPopup_->setGeometry(QRect(geometry.left(), popupTop, kLatexPopupWidth, kLatexPopupHeight));
            latexPopup_->raise();
        }
    }
}

PageLatex CanvasWidget::LiveLatexPreview(const PageLatex& object) const {
    PageLatex preview = object;
    if (latexEditor_ != nullptr) {
        preview.content = ToUtf16(latexEditor_->toPlainText());
    }
    return preview;
}

void CanvasWidget::ApplyTextFormat(const QTextCharFormat& modifier) {
    if (textEditor_ == nullptr) {
        return;
    }
    textEditor_->ApplyCharFormat(modifier);
}

void CanvasWidget::ApplyTextFormatToSelection(const PageTextStyle& style) {
    if (textEditor_ == nullptr) {
        return;
    }
    QTextCursor cursor = textEditor_->textCursor();
    if (!cursor.hasSelection()) {
        return;
    }
    const QTextCharFormat format = text::CharFormatForStyle(style, textEditScale_);
    cursor.mergeCharFormat(format);
    textEditor_->mergeCurrentCharFormat(format);
    PositionOverlays();
}

PageText CanvasWidget::CaptureEditedText() const {
    PageText edited = controller_.EditingTextObject() != nullptr ? *controller_.EditingTextObject() : PageText {};
    if (textEditor_ != nullptr) {
        const PageText captured = textEditor_->CapturePageText();
        edited.content = captured.content;
        edited.styleSpans = captured.styleSpans;
        edited.fontSize = captured.fontSize;
        edited.color = captured.color;
        edited.fontFamily = captured.fontFamily;
        edited.bold = captured.bold;
        edited.italic = captured.italic;
        edited.underline = captured.underline;
    }
    return edited;
}

QString CanvasWidget::CaptureEditedLatexSource() const {
    return latexEditor_ != nullptr ? latexEditor_->toPlainText() : QString();
}

void CanvasWidget::SetLatexSource(const QString& source, int cursorPosition) {
    if (latexEditor_ == nullptr) {
        return;
    }
    QSignalBlocker blocker(latexEditor_);
    latexEditor_->setPlainText(source);
    QTextCursor cursor = latexEditor_->textCursor();
    cursor.setPosition(std::min(cursorPosition, static_cast<int>(source.size())));
    latexEditor_->setTextCursor(cursor);
    RefreshLatexPreview();
    RefreshLatexPopup();
    update();
}

QString CanvasWidget::LatexSource() const {
    return latexEditor_ != nullptr ? latexEditor_->toPlainText() : QString();
}

bool CanvasWidget::LatexPopupVisible() const {
    return latexPopup_ != nullptr && latexPopup_->isVisible();
}

QStringList CanvasWidget::LatexPopupItems() const {
    return latexPopupModel_ != nullptr ? latexPopupModel_->stringList() : QStringList();
}

int CanvasWidget::LatexPopupRow() const {
    return latexPopup_ != nullptr ? latexPopup_->currentIndex().row() : -1;
}

void CanvasWidget::SetLatexPopupRow(int row) {
    if (latexPopup_ == nullptr || latexPopupModel_ == nullptr || latexPopupModel_->rowCount() == 0) {
        return;
    }
    const int wrapped = ((row % latexPopupModel_->rowCount()) + latexPopupModel_->rowCount()) % latexPopupModel_->rowCount();
    const QModelIndex index = latexPopupModel_->index(wrapped, 0);
    latexPopup_->setCurrentIndex(index);
    latexPopup_->scrollTo(index);
}

void CanvasWidget::RefreshLatexPopup() {
    if (latexEditor_ == nullptr || latexPopup_ == nullptr || !latexEditor_->isVisible()) {
        return;
    }
    ++latexPopupRefreshes_;

    const std::u16string content = ToUtf16(latexEditor_->toPlainText());
    const std::size_t cursor = static_cast<std::size_t>(latexEditor_->textCursor().position());
    const text::LatexCompletionDecision decision = text::LatexCompletionFor(content, cursor);
    latexSuggestions_ = decision.suggestions;

    if (!decision.show || latexSuggestions_.empty()) {
        latexPopup_->hide();
        return;
    }

    QStringList items;
    items.reserve(static_cast<qsizetype>(latexSuggestions_.size()));
    for (const latex::CompletionItem& item : latexSuggestions_) {
        items.append(FromUtf16(item.command));
    }
    latexPopupModel_->setStringList(items);
    SetLatexPopupRow(0);
    latexPopup_->show();
    PositionOverlays();
    latexPopup_->raise();
}

bool CanvasWidget::AcceptLatexSuggestion() {
    if (!LatexPopupVisible() || latexEditor_ == nullptr) {
        return false;
    }
    const int row = LatexPopupRow();
    if (row < 0 || static_cast<std::size_t>(row) >= latexSuggestions_.size()) {
        return false;
    }

    const std::u16string content = ToUtf16(latexEditor_->toPlainText());
    const std::size_t cursor = static_cast<std::size_t>(latexEditor_->textCursor().position());
    const std::optional<text::LatexEditResult> result =
        text::ApplyLatexCompletion(content, cursor, latexSuggestions_[static_cast<std::size_t>(row)]);
    if (!result.has_value()) {
        return false;
    }

    // SetLatexSource refreshes the preview and the completion list.
    SetLatexSource(FromUtf16(result->content), static_cast<int>(result->cursor));
    return true;
}

// --- editor events ---------------------------------------------------------

bool CanvasWidget::HandleLatexPairKey(QPlainTextEdit& editor, const QString& text) {
    if (text.size() != 1) {
        return false;
    }
    const char16_t typed = static_cast<char16_t>(text.at(0).unicode());
    if (typed > 0x7FU) {
        return false;
    }

    const std::u16string content = ToUtf16(editor.toPlainText());
    const QTextCursor cursor = editor.textCursor();
    const std::optional<text::LatexEditResult> result = text::ApplyLatexAutoPair(
        content,
        static_cast<std::uint32_t>(cursor.selectionStart()),
        static_cast<std::uint32_t>(cursor.selectionEnd()),
        typed);
    if (!result.has_value()) {
        return false;
    }

    SetLatexSource(FromUtf16(result->content), static_cast<int>(result->cursor));
    return true;
}

bool CanvasWidget::HandleEditorKey(QObject* watched, QKeyEvent* event) {
    if (watched != textEditor_ && watched != latexEditor_) {
        return false;
    }
    const bool latex = watched == latexEditor_;

    // Pair characters arrive with Shift on most layouts ("{", "(", "$"), so
    // only the modifiers that mean "not a plain insertion" are excluded.
    const Qt::KeyboardModifiers chord = event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    if (latex && latexEditor_ != nullptr
        && !event->text().isEmpty()
        && chord == Qt::NoModifier) {
        // Pair characters take precedence over the popup: "{" still wraps.
        if (HandleLatexPairKey(*latexEditor_, event->text())) {
            return true;
        }
    }

    if (latex && LatexPopupVisible()) {
        switch (text::LatexSuggestionActionForKey(static_cast<Qt::Key>(event->key()))) {
        case text::LatexSuggestionKeyAction::Accept:
            if (AcceptLatexSuggestion()) {
                return true;
            }
            break;
        case text::LatexSuggestionKeyAction::SelectPrevious:
            SetLatexPopupRow(LatexPopupRow() - 1);
            return true;
        case text::LatexSuggestionKeyAction::SelectNext:
            SetLatexPopupRow(LatexPopupRow() + 1);
            return true;
        case text::LatexSuggestionKeyAction::PageUp:
            SetLatexPopupRow(LatexPopupRow() - kLatexPopupPageStep);
            return true;
        case text::LatexSuggestionKeyAction::PageDown:
            SetLatexPopupRow(LatexPopupRow() + kLatexPopupPageStep);
            return true;
        case text::LatexSuggestionKeyAction::Dismiss:
            latexPopup_->hide();
            return true;
        case text::LatexSuggestionKeyAction::None:
            break;
        }
    }

    // Ctrl+Enter and Escape both finish the edit and keep what was typed
    // (Excalidraw's textWysiwyg submits on Escape); an emptied text is
    // removed by the commit itself.
    const bool commitChord = (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
        && event->modifiers().testFlag(Qt::ControlModifier);
    if (commitChord || event->key() == Qt::Key_Escape) {
        CommitActiveEditFromKeyboard();
        return true;
    }

    if (event->key() == Qt::Key_Backspace && event->modifiers().testFlag(Qt::ControlModifier)) {
        auto* editor = latex ? static_cast<QPlainTextEdit*>(latexEditor_) : static_cast<QPlainTextEdit*>(nullptr);
        QTextCursor cursor = latex ? editor->textCursor() : textEditor_->textCursor();
        const std::u16string content = latex
            ? ToUtf16(editor->toPlainText())
            : ToUtf16(textEditor_->toPlainText());
        const text::TextRange range = text::WordDeletionRange(content, static_cast<std::uint32_t>(cursor.position()));
        if (range.end > range.start) {
            cursor.setPosition(static_cast<int>(range.start));
            cursor.setPosition(static_cast<int>(range.end), QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
            return true;
        }
        // Nothing before the caret to delete: swallow the chord.  Passing it
        // on ran QTextEdit's own word deletion, which on an emptied editor
        // reset the typing format to an unstyled one (invisible new text).
        if (!cursor.hasSelection()) {
            return true;
        }
    }
    return false;
}

bool CanvasWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == textEditor_ || watched == latexEditor_) {
        // Ctrl+B inside an editor never reaches the window (its sidebar
        // binding): claiming the ShortcutOverride keeps the key with the
        // editor.  The text editor's press is its bold command; the LaTeX
        // source box gets the press itself (QPlainTextEdit leaves it inert),
        // like the reference's edit control.
        if (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            if (key->key() == Qt::Key_B && key->modifiers() == Qt::ControlModifier) {
                if (event->type() == QEvent::ShortcutOverride) {
                    event->accept();
                    return true;
                }
                if (watched == textEditor_) {
                    emit TextBoldShortcutPressed();
                    return true;
                }
                return false;
            }
        }
        if (event->type() == QEvent::KeyPress) {
            if (HandleEditorKey(watched, static_cast<QKeyEvent*>(event))) {
                return true;
            }
        }
        if (event->type() == QEvent::Wheel) {
            // Ctrl-wheel belongs to the editor (font zoom) and must not reach the
            // canvas as a page zoom (plan step 5.3).
            auto* wheel = static_cast<QWheelEvent*>(event);
            if (wheel->modifiers().testFlag(Qt::ControlModifier)) {
                wheel->accept();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

PointerSample CanvasWidget::SampleFromEvent(const QMouseEvent& event) {
    PointerSample sample;
    sample.position = event.position();
    sample.button = event.button();
    sample.buttons = event.buttons();
    sample.modifiers = event.modifiers();
    sample.timestamp = static_cast<quint64>(event.timestamp());
    return sample;
}

void CanvasWidget::mousePressEvent(QMouseEvent* event) {
    setFocus(Qt::MouseFocusReason);
    // No chrome bands live inside this widget (the toolbar/sidebar are separate
    // widgets), so the event goes straight to the router (MessageLoop.cpp:189-211
    // offers bands first in the legacy window; here the widget boundary does).
    lastPointerPosition_ = event->position();
    HandlePointerPress(SampleFromEvent(*event));
    event->accept();
}

void CanvasWidget::mouseMoveEvent(QMouseEvent* event) {
    lastPointerPosition_ = event->position();
    HandlePointerMove(SampleFromEvent(*event));
    // One cursor source: the live interaction/tool plus the PDF-text hover at
    // the position just sampled (MessageLoop.cpp:665-680).
    RefreshCursor();
    event->accept();
}

void CanvasWidget::mouseReleaseEvent(QMouseEvent* event) {
    lastPointerPosition_ = event->position();
    HandlePointerRelease(SampleFromEvent(*event));
    event->accept();
}

void CanvasWidget::tabletEvent(QTabletEvent* event) {
    PointerSample sample;
    sample.position = event->position();
    sample.button = event->button();
    sample.buttons = event->buttons();
    sample.modifiers = event->modifiers();
    sample.timestamp = static_cast<quint64>(event->timestamp());
    sample.pressure = static_cast<float>(event->pressure());
    switch (event->type()) {
    case QEvent::TabletPress:
        setFocus(Qt::MouseFocusReason);
        lastPointerPosition_ = event->position();
        HandlePointerPress(sample);
        break;
    case QEvent::TabletMove:
        lastPointerPosition_ = event->position();
        HandlePointerMove(sample);
        RefreshCursor();
        break;
    case QEvent::TabletRelease:
        lastPointerPosition_ = event->position();
        HandlePointerRelease(sample);
        break;
    default:
        // Proximity and other tablet events fall through to Qt's defaults.
        event->ignore();
        return;
    }
    event->accept();
}

void CanvasWidget::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        CommitActiveEditFromKeyboard();
        HandlePointerCancel(CancelReason::Escape);
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Delete) {
        // Deleting the selection is a document mutation, so it goes through the
        // controller like the cut path (QtMainWindow::CutSelection).  A
        // pdf-text-only clear emits SelectionChanged, not SessionChanged, so
        // the repaint cannot rely on the session broadcast.
        if (controller_.RemoveSelection()) {
            update();
            event->accept();
            return;
        }
    }
    InteractionModifiers modifiers = router_->Modifiers();
    if (event->key() == Qt::Key_A) {
        modifiers.straightLine = true;
    } else if (event->key() == Qt::Key_Space) {
        modifiers.dotted = true;
    }
    modifiers.snapLine = event->modifiers().testFlag(Qt::ShiftModifier);
    modifiers.oval = event->modifiers().testFlag(Qt::ControlModifier);
    SetInteractionModifiers(modifiers);
    QWidget::keyPressEvent(event);
}

void CanvasWidget::keyReleaseEvent(QKeyEvent* event) {
    InteractionModifiers modifiers = router_->Modifiers();
    if (event->key() == Qt::Key_A) {
        modifiers.straightLine = false;
    } else if (event->key() == Qt::Key_Space) {
        modifiers.dotted = false;
    }
    modifiers.snapLine = event->modifiers().testFlag(Qt::ShiftModifier);
    modifiers.oval = event->modifiers().testFlag(Qt::ControlModifier);
    SetInteractionModifiers(modifiers);
    QWidget::keyReleaseEvent(event);
}

void CanvasWidget::focusOutEvent(QFocusEvent* event) {
    // Legacy focus-loss/lost-grab finishing (Session.cpp:95): commit the partial
    // interaction once and release capture. Idempotent in the router.
    HandlePointerCancel(CancelReason::FocusLost);
    QWidget::focusOutEvent(event);
}

void CanvasWidget::wheelEvent(QWheelEvent* event) {
    WheelSample sample;
    sample.position = event->position();
    sample.angleDeltaY = event->angleDelta().y();
    sample.angleDeltaX = event->angleDelta().x();
    sample.pixelDelta = event->pixelDelta();
    sample.modifiers = event->modifiers();
    if (router_->HandleWheel(sample)) {
        event->accept();
        return;
    }
    event->accept();
}

// --- pointer entry points and InteractionHost -------------------------------


void CanvasWidget::HandlePointerPress(const PointerSample& sample) {
    // Pressing outside the editor overlay commits the active edit (the overlay
    // owns clicks inside itself because it is a child widget).
    if (EditOverlayActive() && !EditOverlayOwnsPoint(sample.position)) {
        CommitActiveEdit();
    }
    router_->HandlePointerPress(sample);
    TrackEraserTrail(sample.position);
    TrackShapeHold(sample.position);
    // A handle press turns the hover cursor into the drag's (the rotate hand
    // closes).
    RefreshCursor();
    // No blanket repaint: every interaction reports the pixels it changes
    // through MarkTransientDirty (and viewport moves through
    // NotifyViewportChanged), so a press that changes nothing paints nothing.
}

void CanvasWidget::HandlePointerMove(const PointerSample& sample) {
    router_->HandlePointerMove(sample);
    TrackEraserTrail(sample.position);
    TrackShapeHold(sample.position);
}

void CanvasWidget::HandlePointerRelease(const PointerSample& sample) {
    router_->HandlePointerRelease(sample);
    TrackEraserTrail(sample.position);
    TrackShapeHold(std::nullopt);
    EndSnapGhost(true);
    // The drag's cursor gives way to whatever the pointer now hovers.
    RefreshCursor();
    // The finished interaction's own commit/discard path reports its damage.
}

void CanvasWidget::HandlePointerCancel(CancelReason reason) {
    // Idempotent: the router abandons the live *pointer* interaction without
    // committing it (Escape / lost grab) and releases capture.  Active
    // text/LaTeX edits are not cancelled here: they own their own focus, and a
    // canvas focus change must not discard typed content (Escape commits).
    static_cast<void>(reason);
    router_->CancelInteraction();
    TrackEraserTrail(std::nullopt);
    TrackShapeHold(std::nullopt);
    EndSnapGhost(false);
    RefreshCursor();
    // The cancelled interaction discards its own transient pixels.
}

void CanvasWidget::TrackShapeHold(std::optional<QPointF> position) {
    if (!position.has_value() || router_->ActiveInteraction() != InteractionKind::Stroke) {
        shapeHoldTimer_->stop();
        return;
    }
    const QPointF drift = *position - shapeHoldAnchor_;
    if (!shapeHoldTimer_->isActive() || std::hypot(drift.x(), drift.y()) > kShapeHoldTolerancePixels) {
        shapeHoldAnchor_ = *position;
        shapeHoldTimer_->start();
    }
}

void CanvasWidget::SnapHeldStroke() {
    const Stroke* pending = controller_.PendingStroke();
    if (pending == nullptr) {
        return;
    }
    SnapGhost ghost;
    ghost.pageIndex = controller_.PendingStrokePage();
    ghost.stroke = *pending;
    if (!router_->SnapStrokeToShape()) {
        return;
    }
    // A previous ghost still fading gives way to the new one.
    RepaintSnapGhost();
    snapGhostTimer_->stop();
    snapGhost_ = std::move(ghost);
    RepaintSnapGhost();
}

float CanvasWidget::SnapGhostOpacity() const {
    if (!snapGhost_.has_value()) {
        return 0.0f;
    }
    if (!snapGhost_->releasedAt.has_value()) {
        return kSnapGhostOpacity;
    }
    const auto faded = static_cast<float>(snapGhostClock_.elapsed() - *snapGhost_->releasedAt);
    return kSnapGhostOpacity * std::max(0.0f, 1.0f - (faded / static_cast<float>(kSnapGhostFadeMs)));
}

void CanvasWidget::RepaintSnapGhost() {
    if (!snapGhost_.has_value()) {
        return;
    }
    SnapGhost& ghost = *snapGhost_;
    if (!ghost.boundsValid) {
        // One scan per ghost, not one per 16 ms fade tick.
        float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
        if (!StrokeBounds(ghost.stroke, &minX, &minY, &maxX, &maxY)) {
            return;
        }
        const float margin = ghost.stroke.style.width + kStrokeDirtyMarginPixels;
        ghost.pageBounds = QRectF(
            static_cast<qreal>(minX - margin), static_cast<qreal>(minY - margin),
            static_cast<qreal>((maxX - minX) + margin * 2.0f),
            static_cast<qreal>((maxY - minY) + margin * 2.0f));
        ghost.boundsValid = true;
    }
    update(PageRegionDirtyRect(ghost.pageIndex, ghost.pageBounds));
}

bool CanvasWidget::EnsureSnapGhostRaster(const CanvasPageView& view) {
    if (!snapGhost_.has_value()) {
        return false;
    }
    SnapGhost& ghost = *snapGhost_;
    const render::PageRenderParams params = RenderParamsFor(view);
    const float scale = view.scale;
    const float devicePixelRatio = params.devicePixelRatio;
    const bool sameKey = std::abs(ghost.rasterKeyScale - scale) < 0.0001f
        && std::abs(ghost.rasterKeyDevicePixelRatio - devicePixelRatio) < 0.0001f
        && std::abs(ghost.rasterKeySmoothing - params.strokeSmoothing) < 0.0001f
        && std::abs(ghost.rasterKeyDashLength - params.dashLength) < 0.0001f
        && std::abs(ghost.rasterKeyDashGap - params.dashGap) < 0.0001f;
    if (sameKey) {
        if (!ghost.raster.image.isNull()) {
            return true;
        }
        if (ghost.rasterFailed) {
            return false;
        }
    }
    ghost.rasterKeyScale = scale;
    ghost.rasterKeyDevicePixelRatio = devicePixelRatio;
    ghost.rasterKeySmoothing = params.strokeSmoothing;
    ghost.rasterKeyDashLength = params.dashLength;
    ghost.rasterKeyDashGap = params.dashGap;
    const std::optional<render::StrokePreviewRaster> raster =
        render::RenderStrokePreviewRaster(ghost.stroke, params);
    if (!raster.has_value()) {
        // Over the raster budget or allocation failure: remember it
        // for this key so the fade does not retry every frame.
        ghost.raster = {};
        ghost.rasterFailed = true;
        return false;
    }
    ghost.raster = *raster;
    ghost.rasterFailed = false;
    return true;
}

void CanvasWidget::EndSnapGhost(bool fade) {
    if (!snapGhost_.has_value() || snapGhost_->releasedAt.has_value()) {
        return;
    }
    RepaintSnapGhost();
    if (!fade) {
        snapGhost_.reset();
        return;
    }
    snapGhost_->releasedAt = snapGhostClock_.elapsed();
    snapGhostTimer_->start();
}

void CanvasWidget::RefreshSnapGhost() {
    RepaintSnapGhost();
    if (SnapGhostOpacity() <= 0.0f) {
        snapGhost_.reset();
        snapGhostTimer_->stop();
    }
}

void CanvasWidget::TrackEraserTrail(std::optional<QPointF> position) {
    const bool erasing = router_->ActiveInteraction() == InteractionKind::Erase && position.has_value();
    if (!erasing && !eraserTrail_.Active()) {
        return;
    }
    if (erasing) {
        const std::int64_t now = eraserTrailClock_.elapsed();
        const Vec2 point { static_cast<float>(position->x()), static_cast<float>(position->y()) };
        if (eraserTrail_.Active()) {
            eraserTrail_.Add(point, now);
        } else {
            // The swept width is the eraser's own hit radius (EraseTargetsAt).
            eraserTrail_.Begin(point, now, std::max(kEraserMinRadiusPixels, eraseBrushSize_ * 4.0f));
        }
    } else {
        eraserTrail_.End();
    }
    RefreshEraserTrail();
}

void CanvasWidget::RefreshEraserTrail() {
    const std::int64_t now = eraserTrailClock_.elapsed();
    QRect next;
    float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
    if (eraserTrail_.Bounds(now, &left, &top, &right, &bottom)) {
        next = QRectF(QPointF(left, top), QPointF(right, bottom)).toAlignedRect().adjusted(-2, -2, 2, 2);
    }
    // QRect::united treats an empty rect as a point at the origin.
    const QRect dirty = eraserTrailRect_.isEmpty() ? next : (next.isEmpty() ? eraserTrailRect_ : eraserTrailRect_.united(next));
    if (!dirty.isEmpty()) {
        update(dirty);
    }
    eraserTrailRect_ = next;
    if (!eraserTrail_.Visible(now)) {
        eraserTrailTimer_->stop();
    } else if (!eraserTrailTimer_->isActive()) {
        eraserTrailTimer_->start();
    }
}

std::optional<PageHit> CanvasWidget::HitTestPage(const QPointF& logical) const {
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value()) {
        return std::nullopt;
    }
    return PageHit { view->pageIndex, view->scale };
}

Vec2 CanvasWidget::ScreenToPage(const QPointF& logical, bool clampToPage) const {
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value()) {
        return {};
    }
    return ScreenToPage(*view, logical, clampToPage);
}

Vec2 CanvasWidget::ScreenToPageOnPage(std::size_t pageIndex, const QPointF& logical, bool clampToPage) const {
    const CanvasPageView view = CalculatePageView(pageIndex);
    if (!view.valid) {
        return {};
    }
    return ScreenToPage(view, logical, clampToPage);
}

bool CanvasWidget::IsPointInCanvas(const QPointF& logical) const {
    return VisibleCanvasRect().contains(logical);
}

bool CanvasWidget::HasSelection() const {
    return controller_.HasSelection();
}

bool CanvasWidget::CursorInteractsWithSelection(const QPointF& logical) const {
    // The handles sit outside the frame, possibly off the page, and a
    // Select-tool press there must reach the transform probe instead of
    // clearing the selection; the router only calls BeginMoveSelection when
    // this returns true.
    if (HitTestSelectionHandle(logical).has_value()) {
        return true;
    }
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value()) {
        return false;
    }
    const std::optional<SelectionBounds> bounds = SelectionBoundsForPage(view->pageIndex);
    if (!bounds.has_value()) {
        return false;
    }

    // Legacy App::CursorHitsSelectionMoveGrip (Selection.cpp:711): the grip is
    // the frame's centre square; selected objects also count (Selection.cpp:823).
    const Vec2 pagePoint = ScreenToPage(*view, logical, false);
    const float gripRadius = SelectionHandleHitRadiusPixels(96) / std::max(0.1f, view->scale);
    const Vec2 center {
        (bounds->left + bounds->right) * 0.5f,
        (bounds->top + bounds->bottom) * 0.5f,
    };
    if (pagePoint.x >= center.x - gripRadius && pagePoint.x <= center.x + gripRadius
        && pagePoint.y >= center.y - gripRadius && pagePoint.y <= center.y + gripRadius) {
        return true;
    }
    if (pagePoint.x >= bounds->left - gripRadius && pagePoint.x <= bounds->right + gripRadius
        && pagePoint.y >= bounds->top - gripRadius && pagePoint.y <= bounds->bottom + gripRadius) {
        return true;
    }
    return false;
}

std::optional<ObjectRef> CanvasWidget::TopmostObjectAt(const QPointF& logical, bool includeStrokes) const {
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value()) {
        return std::nullopt;
    }
    const Document& document = controller_.DocumentRef();
    const Page& page = document.PageAt(view->pageIndex);
    const Vec2 pagePoint = ScreenToPage(*view, logical, false);

    // Topmost first: LaTeX, text, images, strokes (reference layer order).
    for (std::size_t index = page.latexes.size(); index-- > 0U;) {
        if (LatexHitsPoint(page.latexes[index], page.width, pagePoint)) {
            return ObjectRef { view->pageIndex, ObjectKind::Latex, index };
        }
    }
    for (std::size_t index = page.texts.size(); index-- > 0U;) {
        const PageText& text = page.texts[index];
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, page.width);
        if (PointInRotatedRect(pagePoint, bounds.left, bounds.top, bounds.right, bounds.bottom, text.rotationDegrees)) {
            return ObjectRef { view->pageIndex, ObjectKind::Text, index };
        }
    }
    for (std::size_t index = page.images.size(); index-- > 0U;) {
        if (ImageHitsPoint(page.images[index], pagePoint)) {
            return ObjectRef { view->pageIndex, ObjectKind::Image, index };
        }
    }
    if (includeStrokes) {
        const float radius = 6.0f / std::max(0.1f, view->scale);
        for (std::size_t index = page.strokes.size(); index-- > 0U;) {
            if (StrokeHitsPoint(page.strokes[index], pagePoint, radius, controller_.InputSettings().strokeSmoothing)) {
                return ObjectRef { view->pageIndex, ObjectKind::Stroke, index };
            }
        }
    }
    return std::nullopt;
}

std::optional<std::pair<std::size_t, std::size_t>> CanvasWidget::HitTestText(const QPointF& logical) const {
    const std::optional<ObjectRef> object = TopmostObjectAt(logical, false);
    if (!object.has_value() || object->kind != ObjectKind::Text) {
        return std::nullopt;
    }
    return std::make_pair(object->pageIndex, object->objectIndex);
}

std::optional<std::pair<std::size_t, std::size_t>> CanvasWidget::HitTestLatex(const QPointF& logical) const {
    const std::optional<ObjectRef> object = TopmostObjectAt(logical, false);
    if (!object.has_value() || object->kind != ObjectKind::Latex) {
        return std::nullopt;
    }
    return std::make_pair(object->pageIndex, object->objectIndex);
}

std::optional<std::size_t> CanvasWidget::PageWithPdfTextAt(const QPointF& logical) const {
    return ProbePdfText(logical, true);
}

std::optional<std::size_t> CanvasWidget::ProbePdfText(const QPointF& logical, bool waitForText) const {
    // App::CursorHitsPdfText (Selection.cpp:680-710): the page under the cursor
    // counts only when one of its PDF character boxes contains the point.
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value() || !view->valid) {
        pdfTextProbe_.valid = false;
        return std::nullopt;
    }
    // A press waits for the page's text; the hover cursor takes what is
    // extracted and lets the rest extract in the background (NotifyPdfTextReady).
    const std::vector<PdfTextCharBox>* boxes = waitForText
        ? controller_.PdfTextCharBoxesFor(view->pageIndex)
        : controller_.PdfTextCharBoxesIfReady(view->pageIndex);
    const Vec2 pagePoint = ScreenToPage(*view, logical, false);
    const std::uint64_t pageEpoch = controller_.DocumentRef().PageEpoch(view->pageIndex);
    if (pdfTextProbe_.valid
        && pdfTextProbe_.pageIndex == view->pageIndex
        && pdfTextProbe_.pageEpoch == pageEpoch
        && pdfTextProbe_.boxes == boxes
        && pdfTextProbe_.pagePoint.x == pagePoint.x
        && pdfTextProbe_.pagePoint.y == pagePoint.y) {
        return pdfTextProbe_.hit ? std::optional<std::size_t>(view->pageIndex) : std::nullopt;
    }
    bool hit = false;
    if (boxes != nullptr) {
        ++pdfTextProbeScans_;
        for (const PdfTextCharBox& box : *boxes) {
            if (pagePoint.x >= box.left
                && pagePoint.x <= box.right
                && pagePoint.y >= box.top
                && pagePoint.y <= box.bottom) {
                hit = true;
                break;
            }
        }
    }
    pdfTextProbe_ = PdfTextProbeResult { view->pageIndex, pageEpoch, boxes, pagePoint, hit, true };
    return hit ? std::optional<std::size_t>(view->pageIndex) : std::nullopt;
}

namespace {

// Selection.cpp:1399-1424 nearestBoxIndex: the box containing the point, or the
// one whose centre is closest. Assumes `boxes` is non-empty.
std::size_t NearestPdfTextIndex(const std::vector<PdfTextCharBox>& boxes, Vec2 point) {
    std::size_t nearest = 0;
    float nearestDistance = std::numeric_limits<float>::max();
    for (std::size_t index = 0; index < boxes.size(); ++index) {
        const PdfTextCharBox& box = boxes[index];
        if (point.x >= box.left && point.x <= box.right
            && point.y >= box.top && point.y <= box.bottom) {
            return index;
        }
        const float cx = (box.left + box.right) * 0.5f;
        const float cy = (box.top + box.bottom) * 0.5f;
        const float dx = cx - point.x;
        const float dy = cy - point.y;
        const float distance = (dx * dx) + (dy * dy);
        if (distance < nearestDistance) {
            nearestDistance = distance;
            nearest = index;
        }
    }
    return nearest;
}

}  // namespace

std::size_t CanvasWidget::NearestPdfTextBoxIndex(
    const std::vector<PdfTextCharBox>& boxes, Vec2 point) const {
    ++pdfTextNearestScans_;
    return NearestPdfTextIndex(boxes, point);
}

CanvasWidget::PdfTextRange CanvasWidget::PdfTextRangeOf(const SelectionGesture& gesture) {
    // A range only exists while the drag's current point is on the anchor page;
    // SyncPdfTextDragRange clears it when the pointer leaves.
    if (gesture.mode != SelectionGesture::Mode::PdfText
        || !gesture.pdfPage.has_value() || !gesture.pdfRangeValid
        || gesture.pdfBoxes == nullptr) {
        return {};
    }
    return PdfTextRange {
        *gesture.pdfPage, gesture.pdfBoxes, gesture.pdfFirstIndex, gesture.pdfLastIndex, true };
}

QRegion CanvasWidget::PdfTextRangeRegion(const PdfTextRange& range) const {
    if (!range.valid || range.boxes == nullptr || range.last < range.first) {
        return {};
    }
    const Document& document = controller_.DocumentRef();
    if (range.pageIndex >= document.PageCount()) {
        return {};
    }
    const CanvasPageView view = CalculatePageView(range.pageIndex);
    if (controller_.PdfTextCharBoxesFor(range.pageIndex) != range.boxes) {
        // The controller evicted or replaced the vector this range indexes;
        // the cached pointer may be dangling, so repaint the page instead.
        return view.valid ? QRegion(view.rect.toAlignedRect().intersected(rect())) : QRegion();
    }
    QRegion region;
    AddPdfGlyphRegion(view, document.PageAt(range.pageIndex), *range.boxes,
        range.first, range.last, region);
    return region;
}

QRectF CanvasWidget::PdfTextGlyphRect(
    const CanvasPageView& view, const Page& page, const PdfTextCharBox& box) {
    if (!view.valid || view.scale <= 0.0f) {
        return {};
    }
    // The cell is laid out in page points (PdfiumBackend::ExtractTextCharBoxes),
    // clamped to the page.
    const float left = std::max(0.0f, box.highlightLeft);
    const float top = std::max(0.0f, box.highlightTop);
    const float right = std::min(page.width, box.highlightRight);
    const float bottom = std::min(page.height, box.highlightBottom);
    if (right <= left || bottom <= top) {
        return {};
    }
    return QRectF(
        view.rect.left() + (static_cast<qreal>(left) * view.scale),
        view.rect.top() + (static_cast<qreal>(top) * view.scale),
        static_cast<qreal>(right - left) * view.scale,
        static_cast<qreal>(bottom - top) * view.scale);
}

void CanvasWidget::AddPdfGlyphRegion(const CanvasPageView& view, const Page& page,
    const std::vector<PdfTextCharBox>& boxes, std::size_t first, std::size_t last,
    QRegion& region) const {
    if (!view.valid || view.scale <= 0.0f || boxes.empty() || last < first) {
        return;
    }
    const std::size_t end = std::min(last, boxes.size() - 1U);
    for (std::size_t index = first; index <= end; ++index) {
        const QRectF glyph = PdfTextGlyphRect(view, page, boxes[index]);
        if (glyph.isEmpty()) {
            continue;
        }
        // One pixel of margin covers the antialiased fill edge.
        const QRect covered = glyph.toAlignedRect().adjusted(-1, -1, 1, 1).intersected(rect());
        if (!covered.isEmpty()) {
            region += covered;
        }
    }
}

QRegion CanvasWidget::PdfTextRangeChangeRegion(
    const PdfTextRange& before, const PdfTextRange& after, const CanvasPageView* knownView) const {
    // Both ranges normally index the same page's box vector during a drag.  A
    // different vector or page (source replacement, eviction, or a new gesture
    // before the old highlight was committed) falls back to repainting those
    // pages, because the old indices cannot be mapped safely.
    const Document& document = controller_.DocumentRef();
    const auto stillLive = [this, &document](const PdfTextRange& range) {
        return range.valid && range.boxes != nullptr && range.pageIndex < document.PageCount()
            && controller_.PdfTextCharBoxesFor(range.pageIndex) == range.boxes;
    };
    const bool beforeLive = stillLive(before);
    const bool afterLive = stillLive(after);
    const auto addPageRect = [this, &document](std::size_t pageIndex, QRegion& region) {
        if (pageIndex >= document.PageCount()) {
            return;
        }
        const CanvasPageView view = CalculatePageView(pageIndex);
        if (view.valid) {
            region += view.rect.toAlignedRect().intersected(rect());
        }
    };
    QRegion region;
    if (before.valid && !beforeLive) {
        addPageRect(before.pageIndex, region);
    }
    if (after.valid && !afterLive) {
        addPageRect(after.pageIndex, region);
    }
    const PdfTextRange* live = afterLive ? &after : (beforeLive ? &before : nullptr);
    if (live == nullptr) {
        return region;
    }
    const CanvasPageView view = knownView != nullptr && knownView->valid
            && knownView->pageIndex == live->pageIndex
        ? *knownView
        : CalculatePageView(live->pageIndex);
    const Page& page = document.PageAt(live->pageIndex);
    if (beforeLive && afterLive && before.boxes == after.boxes
        && before.pageIndex == after.pageIndex) {
        // Only glyphs whose highlight changes: old-only and new-only prefixes
        // and suffixes of the two contiguous ranges.
        if (before.first < after.first) {
            AddPdfGlyphRegion(view, page, *live->boxes, before.first,
                std::min(before.last, after.first - 1U), region);
        }
        if (after.first < before.first) {
            AddPdfGlyphRegion(view, page, *live->boxes, after.first,
                std::min(after.last, before.first - 1U), region);
        }
        if (before.last > after.last) {
            AddPdfGlyphRegion(view, page, *live->boxes, std::max(before.first, after.last + 1U),
                before.last, region);
        }
        if (after.last > before.last) {
            AddPdfGlyphRegion(view, page, *live->boxes, std::max(after.first, before.last + 1U),
                after.last, region);
        }
        return region;
    }
    if (beforeLive && afterLive && before.boxes != after.boxes) {
        addPageRect(before.pageIndex, region);
        addPageRect(after.pageIndex, region);
        return region;
    }
    if (beforeLive) {
        AddPdfGlyphRegion(view, page, *live->boxes, before.first, before.last, region);
    }
    if (afterLive) {
        AddPdfGlyphRegion(view, page, *live->boxes, after.first, after.last, region);
    }
    return region;
}

void CanvasWidget::SyncPdfTextDragRange(
    SelectionGesture& gesture, const CanvasPageView* knownView) const {
    gesture.pdfRangeValid = false;
    if (gesture.mode != SelectionGesture::Mode::PdfText || !gesture.pdfPage.has_value()) {
        gesture.pdfAnchorValid = false;
        gesture.pdfCurrentValid = false;
        return;
    }
    const std::size_t pageIndex = *gesture.pdfPage;
    const std::vector<PdfTextCharBox>* boxes = controller_.PdfTextCharBoxesFor(pageIndex);
    if (boxes == nullptr || boxes->empty()) {
        gesture.pdfAnchorValid = false;
        gesture.pdfCurrentValid = false;
        return;
    }
    const CanvasPageView view = knownView != nullptr ? *knownView : CalculatePageView(pageIndex);
    if (!view.valid || view.scale <= 0.0f) {
        gesture.pdfAnchorValid = false;
        gesture.pdfCurrentValid = false;
        return;
    }
    const std::uint64_t epoch = controller_.DocumentRef().PageEpoch(pageIndex);
    if (gesture.pdfBoxes != boxes || gesture.pdfEpoch != epoch) {
        // The controller's cache entry (or the page's rotation) changed: the
        // cached indices name a different vector.
        gesture.pdfBoxes = boxes;
        gesture.pdfEpoch = epoch;
        gesture.pdfAnchorValid = false;
        gesture.pdfCurrentValid = false;
    }
    const Vec2 anchorPage = ScreenToPage(view, gesture.anchor, false);
    if (!gesture.pdfAnchorValid
        || gesture.pdfAnchorPage.x != anchorPage.x
        || gesture.pdfAnchorPage.y != anchorPage.y) {
        gesture.pdfAnchorIndex = NearestPdfTextBoxIndex(*boxes, anchorPage);
        gesture.pdfAnchorPage = anchorPage;
        gesture.pdfAnchorValid = true;
    }
    // The highlight only exists while the moving endpoint is on the anchor
    // page (paint and the reference both suppress it otherwise).  Page views
    // never overlap, so containment on the anchor page's view is the same
    // test as HitTestPageView without rebuilding every page view.
    if (!view.rect.contains(gesture.current)) {
        gesture.pdfCurrentValid = false;
        return;
    }
    const Vec2 currentPage = ScreenToPage(view, gesture.current, false);
    if (!gesture.pdfCurrentValid
        || gesture.pdfCurrentPage.x != currentPage.x
        || gesture.pdfCurrentPage.y != currentPage.y) {
        gesture.pdfCurrentIndex = (gesture.pdfAnchorValid && currentPage.x == anchorPage.x
                                      && currentPage.y == anchorPage.y)
            ? gesture.pdfAnchorIndex
            : NearestPdfTextBoxIndex(*boxes, currentPage);
        gesture.pdfCurrentPage = currentPage;
        gesture.pdfCurrentValid = true;
    }
    gesture.pdfFirstIndex = std::min(gesture.pdfAnchorIndex, gesture.pdfCurrentIndex);
    gesture.pdfLastIndex = std::max(gesture.pdfAnchorIndex, gesture.pdfCurrentIndex);
    if (gesture.pdfLastIndex < boxes->size()) {
        gesture.pdfRangeValid = true;
    }
}

std::optional<SelectionHit> CanvasWidget::HitTestSelectionObject(const QPointF& logical, std::size_t pageIndex) const {
    const std::optional<CanvasPageView> view = HitTestPageView(logical);
    if (!view.has_value() || view->pageIndex != pageIndex) {
        return std::nullopt;
    }
    const std::optional<ObjectRef> object = TopmostObjectAt(logical, true);
    if (!object.has_value()) {
        return std::nullopt;
    }

    const PageSelection& selection = controller_.SelectionFor(pageIndex);
    bool selected = false;
    switch (object->kind) {
    case ObjectKind::Stroke:
        selected = std::find(selection.strokes.begin(), selection.strokes.end(), object->objectIndex) != selection.strokes.end();
        break;
    case ObjectKind::Image:
        selected = std::find(selection.images.begin(), selection.images.end(), object->objectIndex) != selection.images.end();
        break;
    case ObjectKind::Text:
        selected = std::find(selection.texts.begin(), selection.texts.end(), object->objectIndex) != selection.texts.end();
        break;
    case ObjectKind::Latex:
        selected = std::find(selection.latexes.begin(), selection.latexes.end(), object->objectIndex) != selection.latexes.end();
        break;
    }

    SelectionHit hit;
    hit.kind = object->kind;
    hit.objectIndex = object->objectIndex;
    hit.selected = selected;
    hit.moveGrip = CursorInteractsWithSelection(logical);
    return hit;
}

std::optional<TransformRequest> CanvasWidget::HitTestSelectionHandle(const QPointF& logical) const {
    // Every page's selection, not only the page under the pointer: the handles
    // hang outside the selection bounds, so they can lie off the page when the
    // selection runs along a page edge, and an auto-height text box can
    // overhang the page itself.  Selections are few, so walk the controller's
    // selected pages and reject each by its cached bounds (clipped to the
    // widget) instead of by the page rect or by laying out every page
    //.
    const auto& selections = controller_.Selections();
    if (selections.empty()) {
        return std::nullopt;
    }
    const PageLayout& layout = EnsurePageLayout();
    for (const auto& entry : selections) {
        const std::size_t pageIndex = entry.first;
        if (pageIndex >= layout.entries.size()) {
            continue;
        }
        const std::optional<SelectionBounds> bounds = SelectionBoundsForPage(pageIndex);
        if (!bounds.has_value() || SelectionDirtyRect(*bounds, pageIndex).isEmpty()) {
            continue;
        }
        const CanvasPageView view = PageViewAt(layout, pageIndex);
        if (!view.valid) {
            continue;
        }
        if (const std::optional<TransformHandle> handle = SelectionHandleAt(SelectionFrameRect(view, *bounds), logical);
            handle.has_value()) {
            // The transform spans the whole selection on the page, so `target`
            // and `objectIndex` keep their Stroke/0 defaults and are ignored.
            TransformRequest request;
            request.pageIndex = pageIndex;
            request.handle = *handle;
            return request;
        }
    }
    return std::nullopt;
}

std::optional<TransformHandle> CanvasWidget::SelectionHandleAt(const QRectF& frame, const QPointF& logical) {
    const qreal hitRadius = static_cast<qreal>(SelectionHandleHitRadiusPixels(96));
    const qreal hitRadiusSquared = hitRadius * hitRadius;
    const auto hits = [&logical, hitRadiusSquared](const QPointF& position) {
        const qreal dx = logical.x() - position.x();
        const qreal dy = logical.y() - position.y();
        return ((dx * dx) + (dy * dy)) <= hitRadiusSquared;
    };

    // On a short selection the rotate handle's radius overlaps the top
    // corners' and the top edge, so it is checked first and wins a tie.
    if (hits(SelectionRotateHandlePosition(frame))) {
        return TransformHandle::Rotate;
    }

    const std::array<QPointF, 4> corners = SelectionHandlePositions(frame);
    constexpr std::array<TransformHandle, 4> kCornerHandles {{
        TransformHandle::TopLeft,
        TransformHandle::TopRight,
        TransformHandle::BottomRight,
        TransformHandle::BottomLeft,
    }};
    for (std::size_t index = 0; index < corners.size(); ++index) {
        if (hits(corners[index])) {
            return kCornerHandles[index];
        }
    }

    // Side resizing grips the frame edges themselves (no visible handle): a
    // band from just outside the frame in to the selection bounds, so a press
    // on an object lying along the bounds still reaches the object.
    const qreal reach = kSelectionEdgeGrip;
    const qreal inset = kSelectionFramePadding;
    const bool alongWidth = logical.x() >= frame.left() && logical.x() <= frame.right();
    const bool alongHeight = logical.y() >= frame.top() && logical.y() <= frame.bottom();
    if (alongWidth && logical.y() >= frame.top() - reach && logical.y() < frame.top() + inset) {
        return TransformHandle::Top;
    }
    if (alongWidth && logical.y() <= frame.bottom() + reach && logical.y() > frame.bottom() - inset) {
        return TransformHandle::Bottom;
    }
    if (alongHeight && logical.x() >= frame.left() - reach && logical.x() < frame.left() + inset) {
        return TransformHandle::Left;
    }
    if (alongHeight && logical.x() <= frame.right() + reach && logical.x() > frame.right() - inset) {
        return TransformHandle::Right;
    }
    return std::nullopt;
}

std::vector<ObjectRef> CanvasWidget::EraseTargetsAt(std::size_t pageIndex, Vec2 start, Vec2 end) const {
    std::vector<ObjectRef> targets;
    const CanvasPageView view = CalculatePageView(pageIndex);
    if (!view.valid) {
        return targets;
    }
    const Document& document = controller_.DocumentRef();
    const Page& page = document.PageAt(pageIndex);
    // Conservative page-space bounds cached by page epoch and the session's
    // transient generation: a distant object is rejected by a four-float box
    // test before its text/LaTeX is measured or its stroke is smoothed.
    const PageObjectBounds& bounds =
        objectBoundsCache_.ForPage(document, pageIndex, controller_.TransientGeneration());

    // Reference App::EraseAt (App.cpp:5713-5799): the eraser radius is
    // max(3.5, eraseBrushSize * 4) logical pixels (App::EraserRadiusPixels,
    // App.cpp:7426-7428) scaled into page units, swept along the segment from
    // the previous sample to this one.
    const float radiusPage = std::max(kEraserMinRadiusPixels, eraseBrushSize_ * 4.0f) / std::max(0.1f, view.scale);
    const auto near = [start, end, radiusPage](const ObjectBounds& object) {
        return object.valid
            && SegmentHitsRect(object.left, object.top, object.right, object.bottom, start, end, radiusPage);
    };

    for (std::size_t index = 0; index < page.images.size(); ++index) {
        if (near(bounds.images[index]) && ImageHitsSegment(page.images[index], start, end, radiusPage)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Image, index });
        }
    }
    for (std::size_t index = 0; index < page.texts.size(); ++index) {
        if (!near(bounds.texts[index])) {
            continue;
        }
        const PageText& text = page.texts[index];
        const text::QtTextBounds textBounds = text::MeasurePageTextBoundsQt(text, page.width);
        if (RotatedRectHitsSegment(textBounds.left, textBounds.top, textBounds.right, textBounds.bottom,
                text.rotationDegrees, start, end, radiusPage)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Text, index });
        }
    }
    for (std::size_t index = 0; index < page.latexes.size(); ++index) {
        if (!near(bounds.latexes[index])) {
            continue;
        }
        const PageLatex& latex = page.latexes[index];
        const LatexBounds latexBounds = MeasurePageLatexBounds(latex, page.width);
        if (RotatedRectHitsSegment(latexBounds.left, latexBounds.top, latexBounds.right, latexBounds.bottom,
                latex.rotationDegrees, start, end, radiusPage)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Latex, index });
        }
    }
    for (std::size_t index = 0; index < page.strokes.size(); ++index) {
        // The cached stroke bounds hold the raw points' convex hull plus the
        // pen half-width; the smoothed centreline never leaves that hull, so
        // this rejects distant strokes before their render path is built or
        // reused from the cache.
        if (!near(bounds.strokes[index])) {
            continue;
        }
        if (StrokeHitsSegment(page.strokes[index], start, end, radiusPage,
                controller_.InputSettings().strokeSmoothing)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Stroke, index });
        }
    }
    return targets;
}

std::vector<ObjectRef> CanvasWidget::ScratchOutTargets(std::size_t pageIndex, const ScratchOut& scratch) const {
    std::vector<ObjectRef> targets;
    const Stroke* pending = controller_.PendingStroke();
    if (scratch.hull.empty() || pending == nullptr) {
        return targets;
    }
    const Document& document = controller_.DocumentRef();
    const Page& page = document.PageAt(pageIndex);
    const PageObjectBounds& bounds =
        objectBoundsCache_.ForPage(document, pageIndex, controller_.TransientGeneration());
    // The scratch's ink reaches half its width past the points it was drawn with.
    const float margin = pending->style.width * 0.5f;
    // A negative margin can only cover points inside the hull, so bounds
    // rejection uses zero reach: outside the hull box it cannot be covered.
    const float reach = std::max(0.0f, margin);

    float hullLeft = scratch.hull.front().x, hullTop = scratch.hull.front().y;
    float hullRight = hullLeft, hullBottom = hullTop;
    for (const Vec2 point : scratch.hull) {
        hullLeft = std::min(hullLeft, point.x);
        hullTop = std::min(hullTop, point.y);
        hullRight = std::max(hullRight, point.x);
        hullBottom = std::max(hullBottom, point.y);
    }
    // Conservative reject before CoversArea measures or CoversPath smooths:
    // an object whose bounds do not reach the scratch's hull box cannot be
    // half under it.
    const auto near = [&](const ObjectBounds& object) {
        return object.valid
            && object.right + reach >= hullLeft && object.left - reach <= hullRight
            && object.bottom + reach >= hullTop && object.top - reach <= hullBottom;
    };

    for (std::size_t index = 0; index < page.images.size(); ++index) {
        if (!near(bounds.images[index])) {
            continue;
        }
        const PageImage& image = page.images[index];
        if (scratch.CoversArea(RotatedRectCorners(image.x, image.y, image.x + image.width, image.y + image.height,
                image.rotationDegrees), margin)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Image, index });
        }
    }
    for (std::size_t index = 0; index < page.texts.size(); ++index) {
        if (!near(bounds.texts[index])) {
            continue;
        }
        const PageText& text = page.texts[index];
        const text::QtTextBounds textBounds = text::MeasurePageTextBoundsQt(text, page.width);
        if (scratch.CoversArea(RotatedRectCorners(textBounds.left, textBounds.top, textBounds.right, textBounds.bottom,
                text.rotationDegrees), margin)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Text, index });
        }
    }
    for (std::size_t index = 0; index < page.latexes.size(); ++index) {
        if (!near(bounds.latexes[index])) {
            continue;
        }
        const PageLatex& latex = page.latexes[index];
        const LatexBounds latexBounds = MeasurePageLatexBounds(latex, page.width);
        if (scratch.CoversArea(RotatedRectCorners(latexBounds.left, latexBounds.top, latexBounds.right, latexBounds.bottom,
                latex.rotationDegrees), margin)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Latex, index });
        }
    }
    for (std::size_t index = 0; index < page.strokes.size(); ++index) {
        const Stroke& stroke = page.strokes[index];
        if (!near(bounds.strokes[index])) {
            continue;
        }
        const std::shared_ptr<const InkPath> ink =
            CachedStrokeRenderPath(stroke, controller_.InputSettings().strokeSmoothing, false);
        if (scratch.CoversPath(ink->points, margin)) {
            targets.push_back(ObjectRef { pageIndex, ObjectKind::Stroke, index });
        }
    }
    return targets;
}

void CanvasWidget::ZoomByWheelSteps(int steps, const QPointF& anchor) {
    ZoomBySteps(steps, anchor);
}

void CanvasWidget::ScrollBy(const QPointF& logicalDelta) {
    // Wheel notches animate through the accumulating chase (StartSmoothScroll).
    StartSmoothScroll(logicalDelta);
}

void CanvasWidget::SetCursor(CursorKind cursor) {
    cursorKind_ = cursor;
    ApplyCursor();
}

void CanvasWidget::SetTool(Tool tool) {
    tool_ = tool;
    router_->SetTool(tool);
    RefreshCursor();
}

void CanvasWidget::SetDrawCursorSettings(settings::DrawCursorKind kind, float logicalPixels, std::uint32_t argbColor) {
    // SettingsStoreQt already clamps the persisted value; clamp again so a
    // programmatic set cannot build a degenerate pixmap.
    const float clamped = std::clamp(logicalPixels, kMinDrawCursorDiameter, kMaxDrawCursorDiameter);
    if (kind == drawCursorKind_ && std::abs(clamped - drawCursorSize_) < 0.001f && argbColor == drawCursorColor_) {
        return;
    }
    drawCursorKind_ = kind;
    drawCursorSize_ = clamped;
    drawCursorColor_ = argbColor;
    // The cached pixmap encodes the old appearance; the next apply rebuilds it.
    drawCursor_.reset();
    drawCursorDevicePixelRatio_ = 0.0;
    if (cursorKind_ == CursorKind::Draw) {
        ApplyCursor();
    }
}

void CanvasWidget::SetEraseBrushSize(float brushSize) {
    // No clamp: App::EraserRadiusPixels floors the value at the minimum radius
    // (App.cpp:7426-7428), so a degenerate brush size cannot build a degenerate
    // pixmap.
    if (std::abs(brushSize - eraseBrushSize_) < 0.001f) {
        return;
    }
    eraseBrushSize_ = brushSize;
    // The cached pixmap encodes the old diameter; the next apply rebuilds it.
    eraserCursor_.reset();
    eraserCursorDevicePixelRatio_ = 0.0;
    if (cursorKind_ == CursorKind::Eraser) {
        ApplyCursor();
    }
}

void CanvasWidget::SetBackdropFill(std::uint32_t argb) {
    if (argb == backdropFill_) {
        return;
    }
    backdropFill_ = argb;
    // A translucent backdrop no longer covers the widget.
    setAttribute(Qt::WA_OpaquePaintEvent, (argb >> 24U) == 0xFFU);
    update();
}

QCursor CanvasWidget::BuildDrawCursor() const {
    // Reference App::CreateBrushCursor (App.cpp:468-577): a disc of the active
    // palette colour - App::DrawCursorForCurrentSize (App.cpp:7471-7489) passes
    // the palette slot, or opaque black for an empty palette - whose outer edge
    // is the configured diameter with an inset black ring and the hotspot at its
    // centre.  The black ring keeps the disc visible whatever colour the palette
    // slot carries.  The image must be painted with an alpha channel: a default
    // QPixmap is opaque, and an opaque cursor would show the drawing tool as a
    // black square.
    constexpr int kMarginPixels = 1;          // antialiasing bleed room, device px
    const qreal ratio = devicePixelRatioF();
    const qreal deviceDiameter = std::max<qreal>(1.0, static_cast<qreal>(drawCursorSize_) * ratio);
    const int extent = static_cast<int>(std::lround(deviceDiameter)) + (kMarginPixels * 2);

    QImage image(extent, extent, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const qreal penWidth = std::max<qreal>(1.0, kEraserOutlinePixels * ratio);
        const QRectF outer(
            static_cast<qreal>(kMarginPixels),
            static_cast<qreal>(kMarginPixels),
            deviceDiameter,
            deviceDiameter);
        painter.setBrush(QColor::fromRgba(drawCursorColor_));
        painter.setPen(QPen(Qt::black, penWidth));
        // The pen is centred on the path, so insetting the path by half the pen
        // width puts the stroke's outer edge exactly on the configured diameter.
        painter.drawEllipse(outer.adjusted(penWidth * 0.5, penWidth * 0.5, -penWidth * 0.5, -penWidth * 0.5));
        painter.end();
    }

    QPixmap pixmap = QPixmap::fromImage(image);
    pixmap.setDevicePixelRatio(ratio);

    // QCursor's hotspot is in DEVICE-INDEPENDENT pixels: Qt multiplies it by the
    // pixmap's device pixel ratio when it builds the native cursor.  The centre
    // of an `extent`-device-pixel pixmap is therefore extent / (2 * ratio), not
    // extent / 2 (which would place the hotspot beyond the bottom-right corner).
    const int hotspot = static_cast<int>(std::lround(extent / (2.0 * ratio)));
    return QCursor(pixmap, hotspot, hotspot);
}

QCursor CanvasWidget::BuildEraserCursor() const {
    // A white-filled disc with an inset black kEraserOutlinePixels outline and
    // a centred hotspot, the diameter of the erase hit test (EraseTargetsAt
    // sweeps a disc) and of the eraser trail's head: max(3.5, eraseBrushSize
    // * 4) * 2 logical pixels (App::EraserDiameterPixels, App.cpp:7430-7432).
    // The reference drew a square (CreateSquareBrushCursor, App.cpp:579-691),
    // whose corners promised erasing the disc never does.
    constexpr int kMarginPixels = 1;          // antialiasing bleed room, device px
    const qreal ratio = devicePixelRatioF();
    const qreal logicalSide =
        std::max<qreal>(kEraserMinRadiusPixels, static_cast<qreal>(eraseBrushSize_) * 4.0) * 2.0;
    const qreal deviceSide = std::max<qreal>(1.0, logicalSide * ratio);
    const int extent = static_cast<int>(std::lround(deviceSide)) + (kMarginPixels * 2);

    QImage image(extent, extent, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const qreal penWidth = std::max<qreal>(1.0, kEraserOutlinePixels * ratio);
        const QRectF outer(
            static_cast<qreal>(kMarginPixels),
            static_cast<qreal>(kMarginPixels),
            deviceSide,
            deviceSide);
        painter.setBrush(Qt::white);
        painter.setPen(QPen(Qt::black, penWidth));
        // Same half-pen inset as the brush disc: the outline's outer edge lands
        // exactly on the eraser diameter.
        painter.drawEllipse(outer.adjusted(penWidth * 0.5, penWidth * 0.5, -penWidth * 0.5, -penWidth * 0.5));
        painter.end();
    }

    QPixmap pixmap = QPixmap::fromImage(image);
    pixmap.setDevicePixelRatio(ratio);

    // Device-independent hotspot, same rule as BuildDrawCursor.
    const int hotspot = static_cast<int>(std::lround(extent / (2.0 * ratio)));
    return QCursor(pixmap, hotspot, hotspot);
}

void CanvasWidget::ApplyCursor() {
    switch (cursorKind_) {
    case CursorKind::Arrow:
        // The configured default: the plain system arrow, never a custom pixmap.
        setCursor(Qt::ArrowCursor);
        return;
    case CursorKind::Cross:
        setCursor(Qt::CrossCursor);
        return;
    case CursorKind::OpenHand:
        setCursor(Qt::OpenHandCursor);
        return;
    case CursorKind::ClosedHand:
        setCursor(Qt::ClosedHandCursor);
        return;
    case CursorKind::Text:
        setCursor(Qt::IBeamCursor);
        return;
    case CursorKind::Move:
        setCursor(Qt::SizeAllCursor);
        return;
    case CursorKind::ResizeVertical:
        setCursor(Qt::SizeVerCursor);
        return;
    case CursorKind::ResizeHorizontal:
        setCursor(Qt::SizeHorCursor);
        return;
    case CursorKind::ResizeDiagonal:
        setCursor(Qt::SizeFDiagCursor);
        return;
    case CursorKind::ResizeAntiDiagonal:
        setCursor(Qt::SizeBDiagCursor);
        return;
    case CursorKind::Eraser: {
        // The erase tool shows the brush-sized white disc rather than a
        // system cursor, so the user can see what the erase radius will hit
        // (App::EraserCursorForCurrentSize, App.cpp:7459-7468, drew a square).
        const qreal ratio = devicePixelRatioF();
        if (!eraserCursor_.has_value() || eraserCursorDevicePixelRatio_ != ratio) {
            eraserCursor_ = BuildEraserCursor();
            eraserCursorDevicePixelRatio_ = ratio;
        }
        setCursor(eraserCursor_.has_value() ? *eraserCursor_ : QCursor(Qt::CrossCursor));
        return;
    }
    case CursorKind::Draw:
        break;
    }

    // Reference App::DrawCursorForCurrentSize (App.cpp:7465-7485): the precision
    // crosshair is the system cross, otherwise the configured brush disc.
    if (drawCursorKind_ == settings::DrawCursorKind::PrecisionCrosshair) {
        setCursor(Qt::CrossCursor);
        return;
    }
    const qreal ratio = devicePixelRatioF();
    if (!drawCursor_.has_value() || drawCursorDevicePixelRatio_ != ratio) {
        drawCursor_ = BuildDrawCursor();
        drawCursorDevicePixelRatio_ = ratio;
    }
    setCursor(drawCursor_.has_value() ? *drawCursor_ : QCursor(Qt::CrossCursor));
}

void CanvasWidget::NotifyPdfTextReady() {
    if (underMouse()) {
        RefreshCursor();
    }
}

void CanvasWidget::RefreshCursor() {
    const InteractionKind interaction = ActiveInteraction();
    const bool selectTool = tool_ == Tool::Move || tool_ == Tool::Select;
    if (interaction == InteractionKind::Pan) {
        // An in-flight pan owns the cursor even if the pointer left the page.
        cursorKind_ = CursorKind::ClosedHand;
    } else if (interaction == InteractionKind::Transform && transformSession_.has_value()) {
        // A handle drag keeps its handle's cursor wherever the pointer goes.
        cursorKind_ = InteractionRouter::CursorForHandle(transformSession_->handle, true);
    } else if (interaction != InteractionKind::None || !selectTool) {
        // Any other live drag keeps its tool's cursor.
        cursorKind_ = InteractionRouter::CursorForTool(tool_);
    } else if (tool_ == Tool::Move && ProbePdfText(lastPointerPosition_, false).has_value()) {
        // MessageLoop.cpp:665-680: an I-beam over PDF text.  A Move-tool press
        // there selects text before it probes the selection handles.
        cursorKind_ = CursorKind::Text;
    } else if (const std::optional<TransformRequest> handle = HitTestSelectionHandle(lastPointerPosition_);
               handle.has_value()) {
        cursorKind_ = InteractionRouter::CursorForHandle(handle->handle, false);
    } else if (ProbePdfText(lastPointerPosition_, false).has_value()) {
        cursorKind_ = CursorKind::Text;
    } else {
        cursorKind_ = InteractionRouter::CursorForTool(tool_);
    }
    ApplyCursor();
}

void CanvasWidget::enterEvent(QEnterEvent* event) {
    RefreshCursor();
    QWidget::enterEvent(event);
}

void CanvasWidget::leaveEvent(QEvent* event) {
    // The pointer is gone, so the PDF-text hover cannot apply until the next
    // move re-samples it.
    lastPointerPosition_ = QPointF(-1.0e9, -1.0e9);
    RefreshCursor();
    QWidget::leaveEvent(event);
}

void CanvasWidget::InvalidateCanvas() {
    // Repaint request, not a cache drop. The page rasters are keyed and
    // signature-checked by the renderer, so a content change re-renders on its
    // own; the interaction router calls this for every pointer sample, and
    // clearing the rasters here re-rendered a dense page (~1 s) per sample.
    // The transient state only ever dirties the regions it reported through
    // MarkTransientDirty; repaint that accumulated region instead of the
    // whole widget.
    update(transientDirty_.isEmpty() ? QRegion(rect()) : transientDirty_);
}

void CanvasWidget::SetPointerCapture(bool captured) {
    if (captured == pointerCaptured_) {
        return;
    }
    pointerCaptured_ = captured;
    if (!isVisible()) {
        return;
    }
    if (captured) {
        grabMouse();
    } else {
        releaseMouse();
    }
}

void CanvasWidget::BeginStroke(std::size_t pageIndex, Vec2 pagePoint, bool dotted, StrokeSampling sampling,
    std::optional<float> pressure) {
    ResetStrokeLayer();
    controller_.BeginStroke(pageIndex, pagePoint, sampling, pressure);
    controller_.SetPendingStrokeDotted(dotted);
    // The live path replays the controller's stored (clamped) pressures.
    const Stroke* stored = controller_.PendingStroke();
    const bool storesPressure = stored != nullptr && !stored->pressures.empty();
    liveStabilizer_.Reset(sampling, storesPressure);
    liveStroke_ = InkPath {};
    liveStabilizer_.Feed(pagePoint, storesPressure ? stored->pressures.back() : 0.0f, liveStroke_);
    // The press only inks the initial dot: repaint its bounds inflated by the
    // pen half-width and the smoothing lookahead margin.
    const Stroke* begun = controller_.PendingStroke();
    const float width = begun != nullptr ? begun->style.width : 3.0f;
    liveStrokePage_ = pageIndex;
    liveStrokeWidth_ = width;
    const float margin = width * 0.5f + kStrokeDirtyMarginPixels;
    MarkTransientDirty(PageRegionDirtyRect(pageIndex, QRectF(
        static_cast<qreal>(pagePoint.x - margin), static_cast<qreal>(pagePoint.y - margin),
        static_cast<qreal>(margin * 2.0f), static_cast<qreal>(margin * 2.0f))));
}

void CanvasWidget::SetStrokeDotted(bool dotted) {
    controller_.SetPendingStrokeDotted(dotted);
    // The dash pattern is path-global, so toggling dotted invalidates the
    // composited prefix.
    ResetStrokeLayer();
    const Stroke* pending = controller_.PendingStroke();
    float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
    if (pending != nullptr && StrokeBounds(*pending, &minX, &minY, &maxX, &maxY)) {
        const float margin = pending->style.width * 0.5f + kStrokeDirtyMarginPixels;
        MarkTransientDirty(PageRegionDirtyRect(controller_.PendingStrokePage(), QRectF(
            static_cast<qreal>(minX - margin), static_cast<qreal>(minY - margin),
            static_cast<qreal>((maxX - minX) + margin * 2.0f),
            static_cast<qreal>((maxY - minY) + margin * 2.0f))));
        return;
    }
    update();
}

void CanvasWidget::AppendStrokePoint(Vec2 pagePoint, bool dotted, std::optional<float> pressure) {
    const std::size_t pageIndex = controller_.PendingStrokePage();
    controller_.ExtendStroke(pagePoint, pressure);
    controller_.SetPendingStrokeDotted(dotted);
    const Stroke* stored = controller_.PendingStroke();
    const float storedPressure = stored != nullptr && !stored->pressures.empty() ? stored->pressures.back() : 0.0f;
    const std::vector<Vec2>& live = liveStroke_.points;
    const std::size_t before = live.size();
    liveStabilizer_.Feed(pagePoint, storedPressure, liveStroke_);
    if (live.size() == before || before == 0U) {
        // A sample the stabilization dropped changes no ink.
        return;
    }
    // Dirty region = the newly stabilized points' bounds, extended back over
    // the smoothing lookahead: the provisional tail (PaintStrokeTail) repaints
    // from the composited chain's end — up to two stabilized points behind the
    // newest one.  Without the lookahead, last frame's tail pixels outside the
    // new segment's bounds stay stale on screen (fragmented ghost ink).
    // QRectF(point, 0x0) is empty and united() drops empty operands, so the
    // span must accumulate explicit min/max rather than union point rects.
    const std::size_t first = before >= 3U ? before - 3U : 0U;
    float minX = live[first].x, minY = live[first].y;
    float maxX = minX, maxY = minY;
    for (std::size_t index = first + 1U; index < live.size(); ++index) {
        const Vec2 p = live[index];
        minX = std::min(minX, p.x);
        minY = std::min(minY, p.y);
        maxX = std::max(maxX, p.x);
        maxY = std::max(maxY, p.y);
    }
    // style.width / 2 page units also covers pressure ink at 1.6x
    // (StrokeRenderInkDiameter is width / 2.15 times the factor).
    const float penWidth = stored != nullptr ? stored->style.width : 3.0f;
    const float margin = penWidth * 0.5f + kStrokeDirtyMarginPixels;
    MarkTransientDirty(PageRegionDirtyRect(pageIndex,
        QRectF(minX, minY, maxX - minX, maxY - minY)
            .adjusted(-margin, -margin, margin, margin)));
}

void CanvasWidget::ReplaceStrokePoints(const std::vector<Vec2>& points, bool dotted) {
    const std::size_t pageIndex = controller_.PendingStrokePage();
    // The replacement erases the previous preview as well as drawing the new
    // geometry: dirty both strokes, not the page under them.
    QRect dirty;
    if (const Stroke* previous = controller_.PendingStroke(); previous != nullptr) {
        dirty = StrokeDirtyRect(pageIndex, previous->points, previous->style.width);
    }
    ResetStrokeLayer();
    controller_.ReplacePendingStrokePoints(points, dotted);
    // Exact line/oval geometry renders with the identity sampling at
    // constant width.
    liveStabilizer_.Reset({}, false);
    liveStroke_ = InkPath { points, {} };
    const Stroke* replaced = controller_.PendingStroke();
    liveStrokePage_ = pageIndex;
    liveStrokeWidth_ = replaced != nullptr ? replaced->style.width : 3.0f;
    const QRect next = StrokeDirtyRect(pageIndex, points, liveStrokeWidth_);
    MarkTransientDirty(dirty.isNull() ? next : dirty.united(next));
}

void CanvasWidget::CommitStroke() {
    const std::size_t pageIndex = controller_.PendingStrokePage();
    const Stroke* pending = controller_.PendingStroke();
    const Document& document = controller_.DocumentRef();
    const Page* pendingPage = pageIndex < document.PageCount() ? &document.PageAt(pageIndex) : nullptr;
    const bool hasPending = pending != nullptr && pendingPage != nullptr;
    Stroke committed;
    if (hasPending) {
        committed = *pending;
    }
    // The surface lookup must use the pre-commit epoch: EndStroke mutates the
    // page and bumps it.  The captured epoch both validates that the entry's
    // raster is the page's own (indices shift on insert/remove) and keys the
    // composite fast path.
    const std::uint64_t epochBeforeCommit = document.PageEpoch(pageIndex);
    // EndStroke emits SessionChanged synchronously, before the composite below
    // re-stamps the page's surface.  This view knows its own commit only
    // changes the stroke's pixels, so NotifyDocumentChanged must leave this
    // page to the stroke damage; every other view still sees the stale epoch
    // and damages its page rect.
    committingPages_.assign(1, pageIndex);
    controller_.EndStroke();
    committingPages_.clear();
    ResetStrokeLayer();
    liveStroke_ = InkPath {};
    const CanvasPageView view = CalculatePageView(pageIndex);
    // The live preview and the committed stroke cover the same geometry, and
    // the raster composite below lands in those same pixels: damage the
    // stroke's own bounds instead of the page (the ghost/tail margins cover
    // both the preview's provisional tail and the committed path).
    const QRect strokeDirty = hasPending
        ? StrokeDirtyRect(pageIndex, committed.points, committed.style.width)
        : QRect();
    const float devicePixelRatio = cachedDevicePixelRatio_ > 0.0f ? cachedDevicePixelRatio_ : 1.0f;

    // Composite the finished stroke into the cached page rasters instead of
    // dropping them: a dense page costs about a second to re-render from
    // scratch, while the reference keeps drawing at refresh rate on the same
    // fixture (its incremental stroke commit).  Every raster of the page takes
    // the composite at its own scale, so a commit on a tiled page also keeps
    // the backdrop that zooming and panning fall back to.
    //
    // The cached raster is keyed by (logical scale, devicePixelRatio) and the
    // QImage carries that device pixel ratio, so QPainter maps the painter's
    // logical coordinates to device pixels itself.  The stroke must therefore
    // be drawn with the *logical* render params, exactly like the transient
    // preview on the widget; passing the device-space scale here applied the
    // DPR a second time and displaced/scaled the committed stroke (reported:
    // committed stroke lands away from the live preview at non-1 DPR, growing
    // with zoom).
    const auto composite = [&](SurfaceEntry& entry) {
        CanvasPageView entryView = view;
        entryView.scale = entry.scale;
        const render::PageRenderParams logicalParams = RenderParamsFor(entryView);
        // Same raster-resolution arithmetic as render::RenderPageSurface
        // (deviceScale = params.scale * params.devicePixelRatio, then page
        // width * deviceScale); a different float association rounds to 1124
        // vs 1123 on a 612 pt page at zoom 2 / dpr 1.75 and dropped this path.
        const float deviceScale = entry.scale * devicePixelRatio;
        const std::uint64_t postCommitSignature =
            render::PageSurfaceSignature(*pendingPage, logicalParams);
        if (renderQueue_ != nullptr && (entry.tiled ? entry.tiles.empty() : entry.cache.image.isNull())) {
            // Its raster is still on the render worker: nothing to composite
            // into.  Re-stamped, it re-queues with the stroke instead of
            // turning stale (which renders the page inline); the stroke shows
            // as committed ink until the raster lands (PaintCommittedInk).
            if (entry.tiled) {
                entry.tileSignature = postCommitSignature;
            } else {
                entry.cache.signature = postCommitSignature;
            }
            return true;
        }
        if (!entry.tiled && !entry.cache.image.isNull()
            && entry.cache.image.size() == QSize(
                std::max(1, static_cast<int>(std::lround(pendingPage->width * deviceScale))),
                std::max(1, static_cast<int>(std::lround(pendingPage->height * deviceScale))))) {
            QPainter painter(&entry.cache.image);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            render::PaintStrokePreview(painter, committed, logicalParams, 1.0f);
            painter.end();
            entry.cache.signature = postCommitSignature;
            return true;
        }

        // A tiled page (above the per-surface budget, so common at high zoom
        // on HiDPI) composites into every cached tile the stroke's bounds
        // touch, with the tile's integer device origin and the same
        // device-space params its own render used.  Tiles the stroke misses
        // stay valid.
        float minX = 0.0f;
        float minY = 0.0f;
        float maxX = 0.0f;
        float maxY = 0.0f;
        if (!entry.tiled || entry.tiles.empty() || !StrokeBounds(committed, &minX, &minY, &maxX, &maxY)) {
            return false;
        }
        // Smoothing can bow the rendered path slightly outside the raw
        // bounds; over-including a tile only costs one composite.
        const float margin = committed.style.width * 0.5f + 4.0f;
        const QRectF deviceBounds(
            static_cast<qreal>((minX - margin) * deviceScale),
            static_cast<qreal>((minY - margin) * deviceScale),
            static_cast<qreal>((maxX - minX + (margin * 2.0f)) * deviceScale),
            static_cast<qreal>((maxY - minY + (margin * 2.0f)) * deviceScale));
        render::PageRenderParams deviceParams = logicalParams;
        deviceParams.scale = deviceScale;
        deviceParams.devicePixelRatio = 1.0f;
        if (logicalParams.textPixelRatio.has_value()) {
            deviceParams.textPixelRatio = *logicalParams.textPixelRatio * devicePixelRatio;
        }
        for (SurfaceEntry::Tile& tile : entry.tiles) {
            if (tile.image.isNull() || !QRectF(tile.deviceRect).intersects(deviceBounds)) {
                continue;
            }
            if (tile.image.size() != tile.deviceRect.size()) {
                return false;
            }
            // Device-pixel placement: tiles carry the DPR, so paint at 1.
            const qreal tileDpr = tile.image.devicePixelRatio();
            tile.image.setDevicePixelRatio(1.0);
            QPainter tilePainter(&tile.image);
            tilePainter.setRenderHint(QPainter::Antialiasing, true);
            tilePainter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            tilePainter.translate(-tile.deviceRect.x(), -tile.deviceRect.y());
            render::PaintStrokePreview(tilePainter, committed, deviceParams, 1.0f);
            tilePainter.end();
            tile.image.setDevicePixelRatio(tileDpr);
        }
        entry.tileSignature = postCommitSignature;
        return true;
    };
    if (hasPending && view.valid) {
        if (const auto pageSurfaces = surfaces_.find(pageIndex); pageSurfaces != surfaces_.end()) {
            for (SurfaceEntry& candidate : pageSurfaces->second.entries) {
                if (candidate.stale || candidate.pageEpoch != epochBeforeCommit
                    || candidate.devicePixelRatio != devicePixelRatio
                    || !(candidate.cache.valid || candidate.tiled || renderQueue_ != nullptr)) {
                    continue;
                }
                if (composite(candidate)) {
                    // EndStroke bumped the page epoch; re-stamp so the
                    // composited raster stays the entry for this page instead
                    // of being dropped on the next paint (a full re-render of
                    // a dense page would stall the stroke the user is already
                    // drawing).
                    candidate.pageEpoch = document.PageEpoch(pageIndex);
                }
            }
        }
    }
    // A raster that could not take the composite stays as stale underlay
    // while its replacement renders.
    if (const std::uint64_t epochAfter = document.PageEpoch(pageIndex); epochAfter != epochBeforeCommit) {
        MarkPageStale(pageIndex, epochBeforeCommit, epochAfter);
    }
    if (hasPending && renderQueue_ != nullptr) {
        // Rasters of this page may still be on the render worker, rendered
        // without the stroke; paint keeps it on screen until they land.
        committedInk_[pageIndex].push_back(std::move(committed));
    }
    // Only the stroke's pixels changed.
    MarkTransientDirty(strokeDirty);
}

void CanvasWidget::DiscardStroke() {
    const std::size_t pageIndex = controller_.PendingStrokePage();
    // Only the cancelled preview's pixels change: no page ink moves.
    QRect dirty;
    if (const Stroke* pending = controller_.PendingStroke(); pending != nullptr) {
        dirty = StrokeDirtyRect(pageIndex, pending->points, pending->style.width);
    }
    controller_.CancelStroke();
    ResetStrokeLayer();
    liveStroke_ = InkPath {};
    if (dirty.isNull()) {
        // No pending stroke means nothing was previewed.
        return;
    }
    MarkTransientDirty(dirty);
}

void CanvasWidget::ClearSelection() {
    // The frame disappears; repaint exactly where it was (handles included).
    const Document& document = controller_.DocumentRef();
    for (std::size_t pageIndex = 0; pageIndex < document.PageCount(); ++pageIndex) {
        if (!controller_.SelectionFor(pageIndex).Empty()) {
            MarkTransientDirty(SelectionDirtyRect(pageIndex));
        }
    }
    controller_.ClearSelection();
}

void CanvasWidget::UpdateSelectionOverlay(
    const QPointF& anchor, const QPointF& current, bool lasso, const std::vector<QPointF>& lassoPoints) {
    // Repaint where the marquee was plus where it is now.  A PDF text drag
    // repaints only the glyphs whose highlight changes: the old and the new
    // range differ by the character samples that entered or left it.
    const bool wasPdf = selection_.mode == SelectionGesture::Mode::PdfText
        && selection_.pdfPage.has_value();
    const QRect beforeRect = wasPdf ? QRect() : OverlayDirtyRect();
    const PdfTextRange beforePdf = PdfTextRangeOf(selection_);
    // A lasso anchored on PDF text drags a text selection instead of a marquee
    // (Selection.cpp:7237-7241 suppresses the overlay and App paints the
    // covered characters). The probe runs once: the anchor never moves.
    if (lasso) {
        if (!selection_.pdfPage.has_value() && selection_.mode != SelectionGesture::Mode::PdfText) {
            selection_.pdfPage = PageWithPdfTextAt(anchor);
        }
        selection_.mode = selection_.pdfPage.has_value()
            ? SelectionGesture::Mode::PdfText
            : SelectionGesture::Mode::Lasso;
    } else {
        selection_.pdfPage.reset();
        selection_.mode = SelectionGesture::Mode::Box;
    }
    if (selection_.mode != SelectionGesture::Mode::PdfText) {
        selection_.pdfAnchorValid = false;
        selection_.pdfCurrentValid = false;
        selection_.pdfRangeValid = false;
    }
    selection_.anchor = anchor;
    selection_.current = current;
    // The complete path is published only when the gesture starts (one point);
    // later samples append through AppendSelectionLassoPoint, so a drag never
    // copies its growing path.
    selection_.lassoPoints.clear();
    selection_.lassoBoundsValid = false;
    for (const QPointF& point : lassoPoints) {
        AppendSelectionLassoPoint(point);
    }
    const CanvasPageView pdfView = selection_.mode == SelectionGesture::Mode::PdfText
            && selection_.pdfPage.has_value()
        ? CalculatePageView(*selection_.pdfPage)
        : CanvasPageView {};
    if (selection_.mode == SelectionGesture::Mode::PdfText) {
        SyncPdfTextDragRange(selection_, pdfView.valid ? &pdfView : nullptr);
    }
    const bool isPdf = selection_.mode == SelectionGesture::Mode::PdfText
        && selection_.pdfPage.has_value();
    const QRect afterRect = isPdf ? QRect() : OverlayDirtyRect();
    QRegion dirty = PdfTextRangeChangeRegion(beforePdf, PdfTextRangeOf(selection_),
        pdfView.valid ? &pdfView : nullptr);
    if (!beforeRect.isEmpty()) {
        dirty += beforeRect;
    }
    if (!afterRect.isEmpty()) {
        dirty += afterRect;
    }
    MarkTransientDirty(dirty);
}

void CanvasWidget::UpdateSelectionOverlayProgress(const QPointF& anchor, const QPointF& current, bool lasso) {
    const bool wasPdf = selection_.mode == SelectionGesture::Mode::PdfText
        && selection_.pdfPage.has_value();
    const QRect beforeRect = wasPdf ? QRect() : OverlayDirtyRect();
    const PdfTextRange beforePdf = PdfTextRangeOf(selection_);
    if (lasso) {
        selection_.mode = selection_.pdfPage.has_value()
            ? SelectionGesture::Mode::PdfText
            : SelectionGesture::Mode::Lasso;
    } else {
        selection_.pdfPage.reset();
        selection_.mode = SelectionGesture::Mode::Box;
    }
    if (selection_.mode != SelectionGesture::Mode::PdfText) {
        selection_.pdfAnchorValid = false;
        selection_.pdfCurrentValid = false;
        selection_.pdfRangeValid = false;
    }
    selection_.anchor = anchor;
    selection_.current = current;
    const CanvasPageView pdfView = selection_.mode == SelectionGesture::Mode::PdfText
            && selection_.pdfPage.has_value()
        ? CalculatePageView(*selection_.pdfPage)
        : CanvasPageView {};
    if (selection_.mode == SelectionGesture::Mode::PdfText) {
        // The moving endpoint is resolved here, once per pointer sample; the
        // next paint reuses it instead of scanning again.
        SyncPdfTextDragRange(selection_, pdfView.valid ? &pdfView : nullptr);
    }
    const bool isPdf = selection_.mode == SelectionGesture::Mode::PdfText
        && selection_.pdfPage.has_value();
    const QRect afterRect = isPdf ? QRect() : OverlayDirtyRect();
    QRegion dirty = PdfTextRangeChangeRegion(beforePdf, PdfTextRangeOf(selection_),
        pdfView.valid ? &pdfView : nullptr);
    if (!beforeRect.isEmpty()) {
        dirty += beforeRect;
    }
    if (!afterRect.isEmpty()) {
        dirty += afterRect;
    }
    const Document& document = controller_.DocumentRef();
    if (isPdf && dirty.isEmpty() && selection_.pdfRangeValid && pdfView.valid
        && selection_.pdfBoxes != nullptr && *selection_.pdfPage < document.PageCount()) {
        // The pointer moved within one glyph: no highlight pixel changes, but
        // the router still asks for a repaint.  Queue that glyph so the canvas
        // repaints a bounded region instead of falling back to the whole
        // widget.
        AddPdfGlyphRegion(pdfView, document.PageAt(*selection_.pdfPage), *selection_.pdfBoxes,
            selection_.pdfCurrentIndex, selection_.pdfCurrentIndex, dirty);
    }
    MarkTransientDirty(dirty);
}

void CanvasWidget::AppendSelectionLassoPoint(const QPointF& point) {
    if (selection_.mode == SelectionGesture::Mode::None) {
        return;
    }
    selection_.lassoPoints.push_back(point);
    if (!selection_.lassoBoundsValid) {
        selection_.lassoMin = point;
        selection_.lassoMax = point;
        selection_.lassoBoundsValid = true;
        return;
    }
    selection_.lassoMin.setX(std::min(selection_.lassoMin.x(), point.x()));
    selection_.lassoMin.setY(std::min(selection_.lassoMin.y(), point.y()));
    selection_.lassoMax.setX(std::max(selection_.lassoMax.x(), point.x()));
    selection_.lassoMax.setY(std::max(selection_.lassoMax.y(), point.y()));
}

void CanvasWidget::CancelSelectionOverlay() {
    // Drop the live marquee/lasso/pdf drag without committing it, clearing
    // exactly the pixels it painted.
    QRegion dirty;
    if (selection_.mode == SelectionGesture::Mode::PdfText && selection_.pdfPage.has_value()) {
        dirty = PdfTextRangeRegion(PdfTextRangeOf(selection_));
    } else {
        dirty = QRegion(OverlayDirtyRect());
    }
    selection_ = SelectionGesture {};
    MarkTransientDirty(dirty);
}

void CanvasWidget::CommitSelection(
    const QPointF& anchor, const QPointF& current, bool lasso, bool boxOverride, bool click, bool additive) {
    // Repaint where the marquee/overlay was; the new selection frame's region
    // is painted through update() below.
    MarkTransientDirty(OverlayDirtyRect());
    // The gesture is the single source of truth: committing consumes it.
    SelectionGesture gesture = std::move(selection_);
    selection_ = SelectionGesture {};
    // Direct callers that did not publish an overlay fall back to the hook
    // arguments; the router always goes through UpdateSelectionOverlay.
    const QPointF commitAnchor = gesture.Active() ? gesture.anchor : anchor;
    const QPointF commitCurrent = gesture.Active() ? gesture.current : current;
    const bool commitLasso = gesture.Active()
        ? gesture.mode == SelectionGesture::Mode::Lasso || gesture.mode == SelectionGesture::Mode::PdfText
        : lasso;
    const std::optional<std::size_t> pdfDragPage = gesture.pdfPage;

    const std::optional<CanvasPageView> view = HitTestPageView(commitAnchor);
    if (!view.has_value()) {
        if (!additive) {
            controller_.ClearSelection();
        }
        update();
        return;
    }

    const Document& document = controller_.DocumentRef();
    const Page& page = document.PageAt(view->pageIndex);
    const Vec2 anchorPage = ScreenToPage(*view, commitAnchor, false);
    const Vec2 currentPage = ScreenToPage(*view, commitCurrent, false);

    // Selection.cpp:1373-1431: a lasso (or click) anchored on PDF text selects
    // the character range spanned by the drag instead of hitting objects; the
    // range runs from the nearest box to the anchor to the nearest box at the
    // current point.
    if (pdfDragPage.has_value() && *pdfDragPage == view->pageIndex) {
        if (const std::vector<PdfTextCharBox>* boxes = controller_.PdfTextCharBoxesFor(*pdfDragPage);
            boxes != nullptr && !boxes->empty()) {
            // The drag resolved both endpoints already: the anchor once at
            // press, the moving endpoint at its last sample.  Reuse them when
            // they still name this view; an off-page release or a direct
            // caller with different arguments falls back to the same nearest
            // scan the uncached path ran.
            SyncPdfTextDragRange(gesture, &*view);
            const bool sameBoxes = gesture.pdfBoxes == boxes;
            const std::size_t anchorIndex = sameBoxes && gesture.pdfAnchorValid
                    && gesture.pdfAnchorPage.x == anchorPage.x
                    && gesture.pdfAnchorPage.y == anchorPage.y
                ? gesture.pdfAnchorIndex
                : NearestPdfTextBoxIndex(*boxes, anchorPage);
            const std::size_t currentIndex = sameBoxes && gesture.pdfCurrentValid
                    && gesture.pdfCurrentPage.x == currentPage.x
                    && gesture.pdfCurrentPage.y == currentPage.y
                ? gesture.pdfCurrentIndex
                : NearestPdfTextBoxIndex(*boxes, currentPage);
            PageSelection selection;
            const std::size_t firstIndex = std::min(anchorIndex, currentIndex);
            const std::size_t lastIndex = std::max(anchorIndex, currentIndex);
            selection.pdfText.assign(boxes->begin() + static_cast<std::ptrdiff_t>(firstIndex),
                boxes->begin() + static_cast<std::ptrdiff_t>(lastIndex + 1U));
            // The reference clears every other selection vector when pdf text
            // commits, so the new pdf selection replaces any prior object
            // selection outright.
            controller_.ClearSelection();
            controller_.SelectObjects(view->pageIndex, std::move(selection));
            update();
            return;
        }
    }

    PageSelection selection;
    if (click) {
        // 18 logical px click radius (Selection.cpp:1269).
        constexpr float kSelectionClickRadiusPixels = 18.0f;
        const float radiusPage = kSelectionClickRadiusPixels / std::max(0.1f, view->scale);
        const Vec2 a { anchorPage.x - radiusPage, anchorPage.y - radiusPage };
        const Vec2 b { anchorPage.x + radiusPage, anchorPage.y + radiusPage };
        for (std::size_t index = 0; index < page.strokes.size(); ++index) {
            if (StrokeIntersectsRectSelection(page.strokes[index], a, b, controller_.InputSettings().strokeSmoothing)) {
                selection.strokes.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.images.size(); ++index) {
            if (ImageIntersectsRectSelection(page.images[index], a, b)) {
                selection.images.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.texts.size(); ++index) {
            const PageText& text = page.texts[index];
            const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, page.width);
            if (RotatedRectIntersectsRect(bounds.left, bounds.top, bounds.right, bounds.bottom,
                    text.rotationDegrees, a, b)) {
                selection.texts.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.latexes.size(); ++index) {
            if (LatexIntersectsRectSelection(page.latexes[index], page.width, a, b)) {
                selection.latexes.push_back(index);
            }
        }
    } else if (commitLasso && !boxOverride) {
        std::vector<Vec2> polygon;
        polygon.reserve(gesture.lassoPoints.size());
        ObjectBounds lassoBounds;
        for (const QPointF& point : gesture.lassoPoints) {
            const Vec2 pagePoint = ScreenToPage(*view, point, false);
            if (!lassoBounds.valid) {
                lassoBounds = ObjectBounds { pagePoint.x, pagePoint.y, pagePoint.x, pagePoint.y, true };
            } else {
                lassoBounds.left = std::min(lassoBounds.left, pagePoint.x);
                lassoBounds.top = std::min(lassoBounds.top, pagePoint.y);
                lassoBounds.right = std::max(lassoBounds.right, pagePoint.x);
                lassoBounds.bottom = std::max(lassoBounds.bottom, pagePoint.y);
            }
            polygon.push_back(pagePoint);
        }
        if (polygon.size() >= 3U) {
            // The polygon's conservative page-space bounds reject every object
            // they cannot reach before the exact test measures text/LaTeX or
            // smooths a stroke.  The canvas keeps concave and self-intersecting
            // lasso semantics: this only skips objects whose bounds are
            // disjoint from the polygon's, which no edge or interior point can
            // touch.
            const PageObjectBounds& objectBounds =
                objectBoundsCache_.ForPage(document, view->pageIndex, controller_.TransientGeneration());
            const auto nearLasso = [&lassoBounds](const ObjectBounds& object) {
                return object.valid
                    && object.left <= lassoBounds.right && object.right >= lassoBounds.left
                    && object.top <= lassoBounds.bottom && object.bottom >= lassoBounds.top;
            };
            for (std::size_t index = 0; index < page.strokes.size(); ++index) {
                if (!nearLasso(objectBounds.strokes[index])) {
                    continue;
                }
                ++lassoObjectTests_;
                if (StrokeIntersectsPolygonSelection(page.strokes[index], polygon, controller_.InputSettings().strokeSmoothing)) {
                    selection.strokes.push_back(index);
                }
            }
            for (std::size_t index = 0; index < page.images.size(); ++index) {
                if (!nearLasso(objectBounds.images[index])) {
                    continue;
                }
                ++lassoObjectTests_;
                if (ImageIntersectsPolygonSelection(page.images[index], polygon)) {
                    selection.images.push_back(index);
                }
            }
            for (std::size_t index = 0; index < page.texts.size(); ++index) {
                if (!nearLasso(objectBounds.texts[index])) {
                    continue;
                }
                ++lassoObjectTests_;
                const PageText& text = page.texts[index];
                const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, page.width);
                if (RotatedRectIntersectsPolygon(bounds.left, bounds.top, bounds.right, bounds.bottom,
                        text.rotationDegrees, polygon)) {
                    selection.texts.push_back(index);
                }
            }
            for (std::size_t index = 0; index < page.latexes.size(); ++index) {
                if (!nearLasso(objectBounds.latexes[index])) {
                    continue;
                }
                ++lassoObjectTests_;
                if (LatexIntersectsPolygonSelection(page.latexes[index], page.width, polygon)) {
                    selection.latexes.push_back(index);
                }
            }
        }
    } else {
        const float left = std::min(anchorPage.x, currentPage.x);
        const float top = std::min(anchorPage.y, currentPage.y);
        const float right = std::max(anchorPage.x, currentPage.x);
        const float bottom = std::max(anchorPage.y, currentPage.y);
        const Vec2 a { left, top };
        const Vec2 b { right, bottom };
        for (std::size_t index = 0; index < page.strokes.size(); ++index) {
            if (StrokeIntersectsRectSelection(page.strokes[index], a, b, controller_.InputSettings().strokeSmoothing)) {
                selection.strokes.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.images.size(); ++index) {
            if (ImageIntersectsRectSelection(page.images[index], a, b)) {
                selection.images.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.texts.size(); ++index) {
            const PageText& text = page.texts[index];
            const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, page.width);
            if (RotatedRectIntersectsRect(bounds.left, bounds.top, bounds.right, bounds.bottom,
                    text.rotationDegrees, a, b)) {
                selection.texts.push_back(index);
            }
        }
        for (std::size_t index = 0; index < page.latexes.size(); ++index) {
            if (LatexIntersectsRectSelection(page.latexes[index], page.width, a, b)) {
                selection.latexes.push_back(index);
            }
        }
    }

    if (additive) {
        controller_.AddToSelection(view->pageIndex, std::move(selection));
    } else {
        controller_.SelectObjects(view->pageIndex, std::move(selection));
    }
    update();
}

void CanvasWidget::AddObjectToSelection(ObjectRef object) {
    controller_.AddObjectToSelection(object);
    update();
}

void CanvasWidget::ToggleObjectInSelection(ObjectRef object) {
    controller_.ToggleObjectInSelection(object);
    update();
}

void CanvasWidget::BeginMoveSelection(std::size_t pageIndex) {
    controller_.BeginPageGesture(pageIndex);
    BeginGestureOverlay(pageIndex, false);
    // Measure the starting frame once; later samples repaint from these
    // page-space bounds and the ones measured after their mutation.
    gestureSelectionBounds_ = SelectionBoundsForPage(pageIndex);
}

void CanvasWidget::BeginCloneMoveSelection(std::size_t pageIndex) {
    // Alt-drag: open the move gesture, duplicate the selection inside it, then
    // lift the clones into the drag overlay so the originals stay painted.
    controller_.BeginPageGesture(pageIndex);
    static_cast<void>(controller_.CloneSelection(pageIndex));
    BeginGestureOverlay(pageIndex, false);
    gestureSelectionBounds_ = SelectionBoundsForPage(pageIndex);
}


void CanvasWidget::UpdateMoveSelection(const QPointF& logicalDelta) {
    const std::optional<std::size_t> pageIndex = controller_.GesturePageIndex();
    if (!pageIndex.has_value()) {
        return;
    }
    const CanvasPageView view = CalculatePageView(*pageIndex);
    if (!view.valid || view.scale <= 0.0f) {
        return;
    }
    // The repaint region is the union of the frame before and after the move.
    // The before bounds were measured by the previous sample (or the gesture
    // begin), so a sample measures the selection geometry at most once: after
    // the mutation, and the overlay paint and hover then reuse that entry.
    const QRect dirtyBefore = gestureSelectionBounds_.has_value()
        ? SelectionDirtyRect(*gestureSelectionBounds_, *pageIndex)
        : rect();
    controller_.MoveSelectionBy(
        *pageIndex,
        Vec2 { static_cast<float>(logicalDelta.x()) / view.scale, static_cast<float>(logicalDelta.y()) / view.scale });
    gestureSelectionBounds_ = SelectionBoundsForPage(*pageIndex);
    const QRect dirtyAfter = gestureSelectionBounds_.has_value()
        ? SelectionDirtyRect(*gestureSelectionBounds_, *pageIndex)
        : rect();
    MarkTransientDirty(dirtyBefore.united(dirtyAfter));
}

void CanvasWidget::CommitMoveSelection() {
    CommitGesture();
}

void CanvasWidget::CommitGesture() {
    // The gesture changed its objects in place over the pre-gesture raster;
    // the commit bumps the page epoch.  Left to NotifyDocumentChanged, the
    // page's rasters became stale underlay and the page re-rendered under the
    // per-paint budget, so wherever that render was deferred the release
    // frame showed the objects back at their start: a flash.  Patch the
    // vacated and the landed regions into the rasters instead (CommitErase).
    const Document& document = controller_.DocumentRef();
    const std::optional<std::size_t> gesturePage = controller_.GesturePageIndex();
    if (gesturePage.has_value() && *gesturePage < document.PageCount()) {
        const std::size_t pageIndex = *gesturePage;
        const std::uint64_t epochBefore = document.PageEpoch(pageIndex);
        // The commit's NotifyDocumentChanged ends the overlay: keep what the
        // patch needs from it.
        const QRectF vacated = gesture_.pageIndex == pageIndex ? gesture_.patchRegion : QRectF();
        const std::vector<std::size_t> strokes = gesture_.only.strokes;
        committingPages_ = { pageIndex };
        controller_.CommitPageGesture();
        committingPages_.clear();
        if (const std::uint64_t epochAfter = document.PageEpoch(pageIndex); epochAfter != epochBefore) {
            PatchPageRasters(pageIndex, epochBefore, vacated | GestureRasterRegion(pageIndex, strokes));
            // Rasters that could not take the patch stay as underlay.
            MarkPageStale(pageIndex, epochBefore, epochAfter);
        }
    } else {
        controller_.CommitPageGesture();
    }
    EndGestureOverlay();
    update();
}


void CanvasWidget::CancelMoveSelection() {
    if (controller_.GesturePageIndex().has_value()) {
        controller_.CancelPageGesture();
    }
    EndGestureOverlay();
    update();
}

bool CanvasWidget::BeginTransform(const TransformRequest& request) {
    if (transformSession_.has_value()) {
        return false;
    }
    const std::optional<SelectionBounds> from = SelectionBoundsForPage(request.pageIndex);
    if (!from.has_value()) {
        return false;
    }
    transformSession_ = TransformSession { request.handle, *from, request.pressLogical };
    // Same one-transaction-per-gesture machinery as the selection move: the
    // controller captures the affected objects and CommitTransform records one
    // object-delta history action.
    controller_.BeginPageGesture(request.pageIndex);
    BeginGestureOverlay(request.pageIndex, true);
    gestureSelectionBounds_ = SelectionBoundsForPage(request.pageIndex);
    return true;
}

void CanvasWidget::UpdateTransform(const QPointF& logical, Qt::KeyboardModifiers modifiers) {
    const std::optional<std::size_t> pageIndex = controller_.GesturePageIndex();
    if (!pageIndex.has_value() || !transformSession_.has_value()) {
        return;
    }
    const CanvasPageView view = CalculatePageView(*pageIndex);
    if (!view.valid || view.scale <= 0.0f) {
        return;
    }
    const TransformSession& session = *transformSession_;
    const TransformHandle handle = session.handle;
    if (handle == TransformHandle::Move) {
        // Moving is its own interaction (BeginMoveSelection).
        return;
    }

    const Vec2 pagePoint = ScreenToPage(view, logical, false);
    SelectionTransform transform;
    transform.from = session.from;
    transform.to = session.from;

    const bool shiftPressed = modifiers.testFlag(Qt::ShiftModifier);
    transform.scaleTextFont = shiftPressed;
    if (handle == TransformHandle::Rotate) {
        const Vec2 center {
            (session.from.left + session.from.right) * 0.5f,
            (session.from.top + session.from.bottom) * 0.5f,
        };
        const Vec2 press = ScreenToPage(view, session.pressLogical, false);
        const float pointerAngle = std::atan2(pagePoint.y - center.y, pagePoint.x - center.x);
        const float pressAngle = std::atan2(press.y - center.y, press.x - center.x);
        transform.rotateDegrees = (pointerAngle - pressAngle) * (180.0f / kPi);
        if (shiftPressed) {
            // Reference App.cpp:8997-8999: Shift snaps rotation to 15 degrees.
            transform.rotateDegrees = std::round(transform.rotateDegrees / 15.0f) * 15.0f;
        }
    } else {
        // Resize: each dragged side moves with the pointer while the opposite
        // side stays fixed, so the selection scales about the opposite
        // edge/corner.  The handles sit outside the bounds, so the side follows
        // the pointer's travel since the press rather than jumping to it.
        const bool movesLeft = handle == TransformHandle::Left
            || handle == TransformHandle::TopLeft || handle == TransformHandle::BottomLeft;
        const bool movesRight = handle == TransformHandle::Right
            || handle == TransformHandle::TopRight || handle == TransformHandle::BottomRight;
        const bool movesTop = handle == TransformHandle::Top
            || handle == TransformHandle::TopLeft || handle == TransformHandle::TopRight;
        const bool movesBottom = handle == TransformHandle::Bottom
            || handle == TransformHandle::BottomLeft || handle == TransformHandle::BottomRight;
        const Vec2 press = ScreenToPage(view, session.pressLogical, false);
        const Vec2 travel { pagePoint.x - press.x, pagePoint.y - press.y };
        if (movesLeft) {
            transform.to.left = session.from.left + travel.x;
        }
        if (movesRight) {
            transform.to.right = session.from.right + travel.x;
        }
        if (movesTop) {
            transform.to.top = session.from.top + travel.y;
        }
        if (movesBottom) {
            transform.to.bottom = session.from.bottom + travel.y;
        }

        // Keep both extents positive (never mirrored), clamped to the fixed
        // opposite side.
        constexpr float kMinSelectionExtent = 1.0f;
        if (movesLeft && (transform.to.right - transform.to.left) < kMinSelectionExtent) {
            transform.to.left = transform.to.right - kMinSelectionExtent;
        }
        if (movesRight && (transform.to.right - transform.to.left) < kMinSelectionExtent) {
            transform.to.right = transform.to.left + kMinSelectionExtent;
        }
        if (movesTop && (transform.to.bottom - transform.to.top) < kMinSelectionExtent) {
            transform.to.top = transform.to.bottom - kMinSelectionExtent;
        }
        if (movesBottom && (transform.to.bottom - transform.to.top) < kMinSelectionExtent) {
            transform.to.bottom = transform.to.top + kMinSelectionExtent;
        }

        if (shiftPressed) {
            // Reference App.cpp:9044-9095: Shift locks the aspect ratio.
            // Corner handles scale uniformly about the opposite corner; edge
            // handles derive the perpendicular extent from the dragged one,
            // centered on the original frame.
            const float initialWidth = std::max(kMinSelectionExtent,
                session.from.right - session.from.left);
            const float initialHeight = std::max(kMinSelectionExtent,
                session.from.bottom - session.from.top);
            const float aspect = initialWidth / initialHeight;
            const bool corner = (movesLeft || movesRight) && (movesTop || movesBottom);
            if (corner) {
                const float widthScale = (transform.to.right - transform.to.left) / initialWidth;
                const float heightScale = (transform.to.bottom - transform.to.top) / initialHeight;
                const float scale = std::max(widthScale, heightScale);
                const float newWidth = std::max(kMinSelectionExtent, initialWidth * scale);
                const float newHeight = std::max(kMinSelectionExtent, initialHeight * scale);
                if (movesLeft) {
                    transform.to.left = transform.to.right - newWidth;
                } else {
                    transform.to.right = transform.to.left + newWidth;
                }
                if (movesTop) {
                    transform.to.top = transform.to.bottom - newHeight;
                } else {
                    transform.to.bottom = transform.to.top + newHeight;
                }
            } else if (movesLeft || movesRight) {
                const float newWidth = std::max(kMinSelectionExtent,
                    transform.to.right - transform.to.left);
                const float newHeight = std::max(kMinSelectionExtent, newWidth / aspect);
                if (movesLeft) {
                    transform.to.left = transform.to.right - newWidth;
                } else {
                    transform.to.right = transform.to.left + newWidth;
                }
                const float centerY = (session.from.top + session.from.bottom) * 0.5f;
                transform.to.top = centerY - (newHeight * 0.5f);
                transform.to.bottom = centerY + (newHeight * 0.5f);
            } else {
                const float newHeight = std::max(kMinSelectionExtent,
                    transform.to.bottom - transform.to.top);
                const float newWidth = std::max(kMinSelectionExtent, newHeight * aspect);
                if (movesTop) {
                    transform.to.top = transform.to.bottom - newHeight;
                } else {
                    transform.to.bottom = transform.to.top + newHeight;
                }
                const float centerX = (session.from.left + session.from.right) * 0.5f;
                transform.to.left = centerX - (newWidth * 0.5f);
                transform.to.right = centerX + (newWidth * 0.5f);
            }
        }
    }

    // The repaint region is the union of the frame before and after the
    // transform.  The before bounds come from the previous sample (or the
    // gesture begin), so the transform sample measures the selection geometry
    // at most once; paint and hover reuse that entry.
    const QRect dirtyBefore = gestureSelectionBounds_.has_value()
        ? SelectionDirtyRect(*gestureSelectionBounds_, *pageIndex)
        : rect();
    controller_.TransformSelection(*pageIndex, transform);
    gestureSelectionBounds_ = SelectionBoundsForPage(*pageIndex);
    const QRect dirtyAfter = gestureSelectionBounds_.has_value()
        ? SelectionDirtyRect(*gestureSelectionBounds_, *pageIndex)
        : rect();
    MarkTransientDirty(dirtyBefore.united(dirtyAfter));
}

void CanvasWidget::CommitTransform() {
    if (!transformSession_.has_value()) {
        // Nothing was started; committing must not commit an unrelated page
        // gesture.
        return;
    }
    CommitGesture();
    transformSession_.reset();
}

void CanvasWidget::CancelTransform() {
    if (controller_.GesturePageIndex().has_value()) {
        controller_.CancelPageGesture();
    }
    EndGestureOverlay();
    transformSession_.reset();
    update();
}

namespace {

std::vector<std::size_t>* PendingEraseList(render::PendingEraseIndices& indices, ObjectKind kind) {
    switch (kind) {
    case ObjectKind::Stroke:
        return &indices.strokes;
    case ObjectKind::Image:
        return &indices.images;
    case ObjectKind::Text:
        return &indices.texts;
    case ObjectKind::Latex:
        return &indices.latexes;
    }
    return nullptr;
}

// Inserts into the sorted per-kind index list the renderer binary-searches.
bool AddPendingEraseIndex(render::PendingEraseIndices& indices, ObjectKind kind, std::size_t index) {
    std::vector<std::size_t>* list = PendingEraseList(indices, kind);
    if (list == nullptr) {
        return false;
    }
    const auto at = std::lower_bound(list->begin(), list->end(), index);
    if (at != list->end() && *at == index) {
        return false;
    }
    list->insert(at, index);
    return true;
}

bool RemovePendingEraseIndex(render::PendingEraseIndices& indices, ObjectKind kind, std::size_t index) {
    std::vector<std::size_t>* list = PendingEraseList(indices, kind);
    if (list == nullptr) {
        return false;
    }
    const auto at = std::lower_bound(list->begin(), list->end(), index);
    if (at == list->end() || *at != index) {
        return false;
    }
    list->erase(at);
    return true;
}

std::size_t PendingEraseIndexCount(const render::PendingEraseIndices& indices) {
    return indices.images.size() + indices.texts.size() + indices.latexes.size()
        + indices.strokes.size();
}

}  // namespace

void CanvasWidget::UpdatePendingErase(const std::vector<ObjectRef>& added,
    const std::vector<ObjectRef>& removed) {
    const Document& document = controller_.DocumentRef();
    QRegion dirty;
    // Additions first: each marked object's own bounds (and any patch tile it
    // overlaps) are the only pixels that change, so a sample costs work
    // proportional to the objects it newly hit, not the drag's accumulated
    // union.
    for (const ObjectRef& object : added) {
        if (object.pageIndex >= document.PageCount()) {
            continue;
        }
        PendingErasePage& state = pendingErase_[object.pageIndex];
        if (!AddPendingEraseIndex(state.indices, object.kind, object.objectIndex)) {
            continue;
        }
        const CanvasPageView view = CalculatePageView(object.pageIndex);
        if (!view.valid) {
            continue;
        }
        SyncPendingEraseKey(object.pageIndex, state, view);
        const std::optional<QRectF> bounds = PendingEraseObjectBounds(object.pageIndex, object);
        if (!bounds.has_value()) {
            continue;
        }
        const QRect device = PendingEraseDeviceRect(view, document.PageAt(object.pageIndex), *bounds);
        if (device.isEmpty()) {
            continue;
        }
        dirty += PendingEraseWidgetRect(view, device);
        if (state.failed) {
            continue;
        }
        InvalidatePendingEraseTiles(state, device);
        state.dirty += device;
    }
    for (const ObjectRef& object : removed) {
        if (object.pageIndex >= document.PageCount()) {
            continue;
        }
        const auto found = pendingErase_.find(object.pageIndex);
        if (found == pendingErase_.end()) {
            continue;
        }
        PendingErasePage& state = found->second;
        if (!RemovePendingEraseIndex(state.indices, object.kind, object.objectIndex)) {
            continue;
        }
        const CanvasPageView view = CalculatePageView(object.pageIndex);
        if (!view.valid) {
            continue;
        }
        const std::optional<QRectF> bounds = PendingEraseObjectBounds(object.pageIndex, object);
        if (!bounds.has_value()) {
            continue;
        }
        const QRect device = PendingEraseDeviceRect(view, document.PageAt(object.pageIndex), *bounds);
        if (device.isEmpty()) {
            continue;
        }
        // The removed object returns to full opacity: the committed raster
        // underneath already has it, so only tiles overlapping its bounds need
        // re-rendering (their pixels included the faded object).
        dirty += PendingEraseWidgetRect(view, device);
        if (!state.failed) {
            InvalidatePendingEraseTiles(state, device);
        }
    }
    for (auto page = pendingErase_.begin(); page != pendingErase_.end();) {
        if (page->second.indices.Empty()) {
            page = pendingErase_.erase(page);
        } else {
            ++page;
        }
    }
    MarkTransientDirty(dirty);
}

void CanvasWidget::CommitErase(const std::vector<ObjectRef>& pending) {
    // The marked objects vanish with the commit, so repaint exactly their
    // bounds; the fade patch describes the previous page content and must not
    // outlive the gesture.
    QRegion dirty;
    const Document& document = controller_.DocumentRef();
    // Per touched page: its epoch before the commit and the page-space union
    // of the erased objects, measured while they still exist.
    struct ErasedPage {
        std::size_t pageIndex = 0;
        std::uint64_t epochBefore = 0;
        QRectF region;
    };
    std::vector<ErasedPage> erased;
    for (const ObjectRef& object : pending) {
        if (object.pageIndex >= document.PageCount()) {
            continue;
        }
        auto page = std::find_if(erased.begin(), erased.end(),
            [&object](const ErasedPage& candidate) { return candidate.pageIndex == object.pageIndex; });
        if (page == erased.end()) {
            erased.push_back(ErasedPage { object.pageIndex, document.PageEpoch(object.pageIndex), QRectF() });
            page = std::prev(erased.end());
        }
        const std::optional<QRectF> bounds = PendingEraseObjectBounds(object.pageIndex, object);
        if (!bounds.has_value()) {
            continue;
        }
        // The bounds include the pen half-width; smoothing can bow a path
        // slightly past them, as in CommitStroke.
        page->region |= bounds->adjusted(-4.0, -4.0, 4.0, 4.0);
        const CanvasPageView view = CalculatePageView(object.pageIndex);
        if (!view.valid) {
            continue;
        }
        const QRect device = PendingEraseDeviceRect(view, document.PageAt(object.pageIndex), *bounds);
        if (!device.isEmpty()) {
            dirty += PendingEraseWidgetRect(view, device);
        }
    }
    // The controller records the whole drag, including pages other than the
    // one under the pointer, as one history action.  This view re-renders the
    // erased region into each touched page's cached rasters instead of
    // dropping them: dropping re-rendered every visible tile of the page under
    // the per-paint budget and showed holes while the rest were deferred.
    if (!pending.empty()) {
        committingPages_.clear();
        for (const ErasedPage& page : erased) {
            committingPages_.push_back(page.pageIndex);
        }
        controller_.CommitErase(pending);
        committingPages_.clear();
    }
    for (const ErasedPage& page : erased) {
        const std::uint64_t epochAfter = document.PageEpoch(page.pageIndex);
        if (epochAfter == page.epochBefore) {
            continue;
        }
        PatchPageRasters(page.pageIndex, page.epochBefore, page.region);
        MarkPageStale(page.pageIndex, page.epochBefore, epochAfter);
        if (const CanvasPageView view = CalculatePageView(page.pageIndex);
            view.valid && FindSurfaceEntry(page.pageIndex, view.scale, cachedDevicePixelRatio_) == nullptr) {
            // No raster at this scale took the patch: the page re-renders.
            dirty += view.rect.toAlignedRect().intersected(rect());
        }
    }
    ReleasePendingErase();
    if (dirty.isEmpty()) {
        update();
    } else {
        MarkTransientDirty(dirty);
    }
}

void CanvasWidget::CommitScratchOut(const std::vector<ObjectRef>& targets) {
    // The scratch's ink fades out over what it erased rather than vanishing.
    if (const Stroke* pending = controller_.PendingStroke(); pending != nullptr) {
        RepaintSnapGhost();
        SnapGhost ghost;
        ghost.pageIndex = controller_.PendingStrokePage();
        ghost.stroke = *pending;
        ghost.releasedAt = snapGhostClock_.elapsed();
        snapGhost_ = std::move(ghost);
        snapGhostTimer_->start();
        RepaintSnapGhost();
    }
    DiscardStroke();
    CommitErase(targets);
}

void CanvasWidget::BeginTextEdit(std::size_t pageIndex, std::size_t textIndex) {
    bool begun = false;
    RunEditTransition(pageIndex, [&]() { begun = controller_.BeginTextEdit(pageIndex, textIndex); });
    if (begun) {
        SyncEditOverlay();
    }
}

void CanvasWidget::CreateTextAt(std::size_t pageIndex, Vec2 pagePoint, float width) {
    // Static text size: the selected small/medium/large preset is stored in
    // page units, so the new text scales with the page at any zoom.
    const ui::CanvasInputSettings input = controller_.InputSettings();
    RunEditTransition(pageIndex, [&]() {
        controller_.AddTextObject(pageIndex, pagePoint, std::max(1.0f, input.textFontSize), width);
    });
    SyncEditOverlay();
    if (controller_.EditingTextIndex().has_value()) {
        emit TextCreated();
    }
}

void CanvasWidget::UpdateTextCreatePreview(std::optional<TextBoxPreview> preview) {
    const QRect before = TextCreatePreviewRect().toAlignedRect();
    if (preview.has_value() && !textCreatePreview_.has_value()) {
        // One empty line in the pending style: what the created text opens as.
        const ui::CanvasInputSettings input = controller_.InputSettings();
        PageText line;
        line.fontSize = std::max(1.0f, input.textFontSize);
        line.fontFamily = input.textFontFamily;
        line.bold = input.textBold;
        line.italic = input.textItalic;
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(line, 0.0f);
        textCreatePreviewHeight_ = bounds.bottom - bounds.top;
    }
    textCreatePreview_ = preview;
    const QRect after = TextCreatePreviewRect().toAlignedRect();
    MarkTransientDirty(before.isEmpty() ? after : (after.isEmpty() ? before : before.united(after)));
}

void CanvasWidget::BeginLatexEdit(std::size_t pageIndex, std::size_t latexIndex) {
    bool begun = false;
    RunEditTransition(pageIndex, [&]() { begun = controller_.BeginLatexEdit(pageIndex, latexIndex); });
    if (begun) {
        SyncEditOverlay();
    }
}

void CanvasWidget::CreateLatexAt(std::size_t pageIndex, Vec2 pagePoint) {
    RunEditTransition(pageIndex, [&]() { controller_.AddLatexObject(pageIndex, pagePoint, 28.0f); });
    SyncEditOverlay();
}

// --- ui::PrecisionInputSink -------------------------------------------------

PrecisionInputRoute CanvasWidget::RoutePrecisionInput(const QPoint& globalPosition) const {
    const QPointF logical = mapFromGlobal(globalPosition);
    if (!VisibleCanvasRect().contains(logical)) {
        return PrecisionInputRoute::PassThrough;
    }
    // The Win32 pointer-frame hook consumes touchpad input at the window
    // level, so its gestures cover the sidebar, toolbar and editors overlaid
    // on the canvas just as much as the canvas itself.  Walk the window's
    // widget tree the way a wheel event would dispatch: when the deepest
    // widget under the cursor is some other chrome, the gesture belongs to
    // it and the platform must keep synthesising the wheel it scrolls with.
    QWidget* under = window();
    QPoint point = under->mapFromGlobal(globalPosition);
    while (QWidget* child = under->childAt(point)) {
        point = child->mapFrom(under, point);
        under = child;
    }
    return under == this ? PrecisionInputRoute::Canvas : PrecisionInputRoute::PassThrough;
}

void CanvasWidget::BeginPrecisionGesture() {
    precisionStartZoom_ = zoom_;
}


void CanvasWidget::ZoomAtAnchor(qreal cumulativeScale, const QPoint& globalAnchor) {
    const QPointF logical = mapFromGlobal(globalAnchor);
    SetZoom(static_cast<float>(precisionStartZoom_ * cumulativeScale), logical);
}

void CanvasWidget::PanBy(qreal deltaX, qreal deltaY) {
    PanBy(QPointF(deltaX, deltaY));
}

void CanvasWidget::EndPrecisionGesture() {
}

// --- smooth scroll, selection helpers and transient painting ----------------

void CanvasWidget::StartSmoothScroll(const QPointF& delta) {
    // Notches accumulate onto the running target instead of restarting a
    // fixed-duration animation from the current pan: the old cubic re-anchored
    // scrollStart_ on every notch, so each new notch discarded the unfinished
    // tail of the in-flight animation (a fast flick lost distance and the
    // velocity restarted from zero every notch, which read as stutter).
    if (!smoothScroll_.has_value()) {
        smoothScroll_.emplace();
        smoothScroll_->target = QPointF(panX_, panY_);
        smoothScroll_->clock.start();
    }
    smoothScroll_->target += delta;
    RequestSmoothScrollFrame();
}

void CanvasWidget::StopSmoothScroll() {
    smoothScroll_.reset();
    smoothScrollFramePending_ = false;
    smoothScrollPaintPending_ = false;
    if (scrollFrameTimer_ != nullptr) {
        scrollFrameTimer_->stop();
    }
}

int CanvasWidget::SmoothScrollDisplayPeriodMs() const {
#if defined(Q_OS_WIN)
    DWM_TIMING_INFO timing {};
    timing.cbSize = sizeof(timing);
    LARGE_INTEGER frequency {};
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) && timing.qpcRefreshPeriod != 0
        && QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0) {
        const double periodMs = static_cast<double>(timing.qpcRefreshPeriod)
            * 1000.0 / static_cast<double>(frequency.QuadPart);
        if (periodMs >= 1.0 && periodMs <= 100.0) {
            return static_cast<int>(std::lround(periodMs));
        }
    }
#endif
    // No compositor timing: pace from the screen's refresh rate, and let the
    // elapsed-time chase absorb a late frame.
    const QScreen* current = screen();
    const qreal refresh = current != nullptr ? current->refreshRate() : 0.0;
    if (!(refresh > 0.0)) {
        return 16;  // 60 Hz
    }
    return std::clamp(static_cast<int>(std::lround(1000.0 / refresh)), 1, 100);
}

int CanvasWidget::SmoothScrollFrameDelayMs() const {
    // The next paint should land just after the display's next vblank, so it
    // is what the compositor presents instead of a frame it overwrites.
    //
    // QWindow::requestUpdate() is Qt's display-refresh primitive, and Qt 6.11
    // implements it on Windows through QDxgiVSyncService (a worker thread
    // waiting for IDXGIOutput::WaitForVBlank).  That service only knows
    // windows registered by QRhi's D3D swapchains: a raster QWidget window is
    // not registered, so QWindowsWindow::requestUpdate falls back to a 5 ms
    // poll (three times the old tick's display-frame budget).  The compositor
    // timing query below is the vblank clock available to a raster widget.
#if defined(Q_OS_WIN)
    DWM_TIMING_INFO timing {};
    timing.cbSize = sizeof(timing);
    LARGE_INTEGER frequency {};
    LARGE_INTEGER now {};
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) && timing.qpcRefreshPeriod != 0
        && QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0
        && QueryPerformanceCounter(&now)) {
        const double ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
        const double periodMs = static_cast<double>(timing.qpcRefreshPeriod) / ticksPerMs;
        const double untilMs = static_cast<double>(timing.qpcVBlank - now.QuadPart) / ticksPerMs;
        if (periodMs >= 1.0 && periodMs <= 100.0 && untilMs >= -periodMs && untilMs <= 2.0 * periodMs) {
            // A millisecond of margin lets the queued paint run before the
            // vblank; a late frame is simply painted for the following one.
            const double delay = std::max(0.0, untilMs) + 1.0;
            return std::clamp(static_cast<int>(std::lround(delay)), 1,
                std::max(1, static_cast<int>(std::lround(2.0 * periodMs))));
        }
    }
#endif
    return SmoothScrollDisplayPeriodMs();
}

void CanvasWidget::RequestSmoothScrollFrame() {
    if (!smoothScroll_.has_value() || smoothScrollFramePending_) {
        return;
    }
    smoothScrollFramePending_ = true;
    scrollFrameTimer_->start(SmoothScrollFrameDelayMs());
}

void CanvasWidget::UpdateSmoothScrollFrame() {
    if (!smoothScroll_.has_value()) {
        smoothScrollFramePending_ = false;
        return;
    }
    ++smoothScrollFrameCount_;
    // The whole frame step runs here, in the event loop, never in paintEvent:
    // PositionOverlays moves the inline editors and the chrome slot touches
    // other widgets, both of which Qt must not do from inside a paint.
    AdvanceSmoothScroll();
    SyncFocusedPage();
    PositionOverlays();
    emit ViewportChanged();
    if (!isVisible()) {
        // Nothing can present this frame.  Keep the elapsed-time chase and its
        // viewport state moving as the old tick did, without a paint.
        smoothScrollFramePending_ = false;
        RequestSmoothScrollFrame();
        return;
    }
    // Queue exactly one full-canvas paint.  paintEvent releases the frame
    // clock after it is presented, so the next step cannot start before then.
    smoothScrollPaintPending_ = true;
    update();
}

void CanvasWidget::AdvanceSmoothScroll() {
    if (!smoothScroll_.has_value()) {
        return;
    }
    // Exponential chase: pan approaches the accumulated target by a fixed
    // fraction of the remaining distance per unit time.  Velocity is
    // continuous across notches (no restart), scales with the backlog (a fast
    // flick moves fast), and is independent of the frame rate because dt comes
    // from the clock between presented frames.
    constexpr double kScrollChaseMs = 30.0;
    const double dt = static_cast<double>(smoothScroll_->clock.restart());
    const double step = 1.0 - std::exp(-dt / kScrollChaseMs);
    const double dx = smoothScroll_->target.x() - panX_;
    const double dy = smoothScroll_->target.y() - panY_;
    if (std::abs(dx) < 0.5 && std::abs(dy) < 0.5) {
        panX_ = static_cast<float>(smoothScroll_->target.x());
        panY_ = static_cast<float>(smoothScroll_->target.y());
        ClampViewportPan();
        StopSmoothScroll();
        return;
    }
    const float oldX = panX_;
    const float oldY = panY_;
    panX_ += static_cast<float>(dx * step);
    panY_ += static_cast<float>(dy * step);
    const float unclampedX = panX_;
    const float unclampedY = panY_;
    ClampViewportPan();
    // The clamp pinned the pan: the accumulated target is unreachable (e.g. a
    // flick past the document edge), so the chase would never converge.  Drop
    // the backlog and stop.  The elapsed guard keeps chasing after a very
    // short frame whose step cannot change the float, unless the clamp itself
    // ate the step; that keeps high-refresh displays converging too.
    const bool pinnedByEdge = panX_ != unclampedX || panY_ != unclampedY;
    if (panX_ == oldX && panY_ == oldY && (dt >= 4.0 || pinnedByEdge)) {
        StopSmoothScroll();
    }
}

QRect CanvasWidget::PageRegionDirtyRect(std::size_t pageIndex, const QRectF& pageRect) const {
    const CanvasPageView view = CalculatePageView(pageIndex);
    if (!view.valid) {
        return rect();
    }
    return QRectF(
        view.rect.left() + static_cast<qreal>(pageRect.x() * view.scale),
        view.rect.top() + static_cast<qreal>(pageRect.y() * view.scale),
        static_cast<qreal>(pageRect.width() * view.scale),
        static_cast<qreal>(pageRect.height() * view.scale))
        .toAlignedRect().intersected(rect());
}

QRect CanvasWidget::StrokeDirtyRect(std::size_t pageIndex, const std::vector<Vec2>& points, float width) const {
    if (points.empty()) {
        return {};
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
    // style.width / 2 page units also covers pressure ink at 1.6x
    // (StrokeRenderInkDiameter is width / 2.15 times the factor).
    const float margin = width * 0.5f + kStrokeDirtyMarginPixels;
    return PageRegionDirtyRect(pageIndex, QRectF(
        static_cast<qreal>(minX - margin), static_cast<qreal>(minY - margin),
        static_cast<qreal>((maxX - minX) + (margin * 2.0f)),
        static_cast<qreal>((maxY - minY) + (margin * 2.0f))));
}

void CanvasWidget::MarkTransientDirty(const QRect& logical) {
    if (logical.isEmpty()) {
        return;
    }
    MarkTransientDirty(QRegion(logical));
}

void CanvasWidget::MarkTransientDirty(const QRegion& logical) {
    // Clip to the widget so accumulated regions stay bounded, and keep the
    // disjoint rects instead of collapsing them to their bounding rect.
    const QRegion clipped = logical.intersected(QRegion(rect()));
    if (clipped.isEmpty()) {
        return;
    }
    transientDirty_ = transientDirty_.isEmpty() ? clipped : transientDirty_.united(clipped);
    std::uint64_t area = 0;
    for (const QRect& part : clipped) {
        area += static_cast<std::uint64_t>(part.width()) * static_cast<std::uint64_t>(part.height());
    }
    lastTransientRepaintArea_ = area;
    update(clipped);
}

std::optional<QRectF> CanvasWidget::PendingEraseObjectBounds(
    std::size_t pageIndex, const ObjectRef& object) const {
    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount()) {
        return std::nullopt;
    }
    // Shared with the eraser's hit rejection: keyed on the page epoch plus the
    // session's transient generation, so a drag sample measures nothing
    // (the erase bounds cache, reused here instead of re-measuring per sample).
    const PageObjectBounds& bounds =
        objectBoundsCache_.ForPage(document, pageIndex, controller_.TransientGeneration());
    const std::vector<ObjectBounds>* list = nullptr;
    switch (object.kind) {
    case ObjectKind::Stroke:
        list = &bounds.strokes;
        break;
    case ObjectKind::Image:
        list = &bounds.images;
        break;
    case ObjectKind::Text:
        list = &bounds.texts;
        break;
    case ObjectKind::Latex:
        list = &bounds.latexes;
        break;
    }
    if (list == nullptr || object.objectIndex >= list->size()) {
        return std::nullopt;
    }
    const ObjectBounds& objectBounds = (*list)[object.objectIndex];
    if (!objectBounds.valid) {
        return std::nullopt;
    }
    // Cached stroke bounds already include the pen half-width; the erase
    // preview's damage/patch keep the 2-page-unit ink margin the previous
    // preview used so antialiased caps cannot fall outside a tile.
    const float margin = object.kind == ObjectKind::Stroke ? 2.0f : 0.0f;
    return QRectF(
        static_cast<qreal>(objectBounds.left - margin),
        static_cast<qreal>(objectBounds.top - margin),
        static_cast<qreal>((objectBounds.right - objectBounds.left) + margin * 2.0f),
        static_cast<qreal>((objectBounds.bottom - objectBounds.top) + margin * 2.0f));
}

QRect CanvasWidget::PendingEraseDeviceRect(
    const CanvasPageView& view, const Page& page, const QRectF& pageBounds) const {
    const render::PageRenderParams params = RenderParamsFor(view);
    const double deviceScale = std::max(0.01f, params.scale * params.devicePixelRatio);
    const QSize pageSize = render::PageSurfacePixelSize(page, params);
    const auto clampToInt = [](double value) {
        return static_cast<int>(std::clamp(value, -1.0e7, 1.0e7));
    };
    const int alignment = std::max(1, render::RegionAlignment(params));
    const auto alignDown = [alignment](int value) {
        return static_cast<int>(std::floor(static_cast<double>(value) / alignment) * alignment);
    };
    const int left = alignDown(clampToInt(std::floor(pageBounds.left() * deviceScale)));
    const int top = alignDown(clampToInt(std::floor(pageBounds.top() * deviceScale)));
    const int right = clampToInt(std::ceil(pageBounds.right() * deviceScale));
    const int bottom = clampToInt(std::ceil(pageBounds.bottom() * deviceScale));
    if (right <= left || bottom <= top) {
        return {};
    }
    // The aligned origin is what makes the tile's glyph subpixel phase (and
    // therefore every pixel) match the full-page raster this overlays; see
    // RenderPageSurfaceRegionPixels and RegionAlignment.
    return QRect(left, top, right - left, bottom - top)
        .intersected(QRect(QPoint(0, 0), pageSize));
}

QRect CanvasWidget::PendingEraseWidgetRect(const CanvasPageView& view, const QRect& device) const {
    const qreal dpr = cachedDevicePixelRatio_ > 0.0 ? cachedDevicePixelRatio_ : 1.0;
    return QRectF(
        view.rect.left() + static_cast<qreal>(device.x()) / dpr,
        view.rect.top() + static_cast<qreal>(device.y()) / dpr,
        static_cast<qreal>(device.width()) / dpr,
        static_cast<qreal>(device.height()) / dpr)
        .toAlignedRect()
        .intersected(rect());
}

void CanvasWidget::SyncPendingEraseKey(
    std::size_t pageIndex, PendingErasePage& state, const CanvasPageView& view) {
    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount() || !view.valid) {
        state.tiles.clear();
        state.dirty = QRegion();
        state.failed = false;
        state.keyValid = false;
        return;
    }
    const render::PageRenderParams params = RenderParamsFor(view);
    const bool sameKey = state.keyValid
        && state.epoch == document.PageEpoch(pageIndex)
        && state.transientGeneration == controller_.TransientGeneration()
        && std::abs(state.scale - view.scale) <= 1.0e-4f
        && std::abs(state.devicePixelRatio - params.devicePixelRatio) <= 1.0e-4f;
    if (sameKey) {
        if (!state.failed && state.tiles.empty() && state.dirty.isEmpty() && !state.indices.Empty()) {
            // The marks were recorded while the page had no usable view; build
            // their tiles now that the page is being painted.
            QueueAllPendingEraseTiles(pageIndex, state, view);
        }
        return;
    }
    // A committed edit (page epoch), an in-place gesture in any view
    // (transient generation), or a scale/DPR change invalidates every tile:
    // the raster and its translation no longer describe this page.
    state.epoch = document.PageEpoch(pageIndex);
    state.transientGeneration = controller_.TransientGeneration();
    state.scale = view.scale;
    state.devicePixelRatio = params.devicePixelRatio;
    state.keyValid = true;
    state.failed = false;
    state.tiles.clear();
    state.dirty = QRegion();
    QueueAllPendingEraseTiles(pageIndex, state, view);
}

void CanvasWidget::QueueAllPendingEraseTiles(
    std::size_t pageIndex, PendingErasePage& state, const CanvasPageView& view) {
    const Document& document = controller_.DocumentRef();
    if (pageIndex >= document.PageCount()) {
        return;
    }
    const Page& page = document.PageAt(pageIndex);
    const auto queue = [&](ObjectKind kind, const std::vector<std::size_t>& list) {
        for (const std::size_t index : list) {
            const std::optional<QRectF> bounds =
                PendingEraseObjectBounds(pageIndex, ObjectRef { pageIndex, kind, index });
            if (!bounds.has_value()) {
                continue;
            }
            const QRect device = PendingEraseDeviceRect(view, page, *bounds);
            if (!device.isEmpty()) {
                state.dirty += device;
            }
        }
    };
    queue(ObjectKind::Stroke, state.indices.strokes);
    queue(ObjectKind::Image, state.indices.images);
    queue(ObjectKind::Text, state.indices.texts);
    queue(ObjectKind::Latex, state.indices.latexes);
}

void CanvasWidget::InvalidatePendingEraseTiles(PendingErasePage& state, const QRect& device) {
    for (auto tile = state.tiles.begin(); tile != state.tiles.end();) {
        if (tile->deviceRect.intersects(device)) {
            state.dirty += tile->deviceRect;
            tile = state.tiles.erase(tile);
        } else {
            ++tile;
        }
    }
}

bool CanvasWidget::PaintPendingErase(
    QPainter& painter, const CanvasPageView& view, const Page& page, const QRect& clip) {
    const auto found = pendingErase_.find(view.pageIndex);
    if (found == pendingErase_.end() || found->second.indices.Empty()) {
        return false;
    }
    PendingErasePage& state = found->second;
    SyncPendingEraseKey(view.pageIndex, state, view);
    if (state.failed) {
        return false;
    }
    render::PageRenderParams params = RenderParamsForRegion(view);
    params.pendingErase = state.indices;
    if (!state.dirty.isEmpty()) {
        // A fresh region every paint: a failed render below drops the tiles so
        // the caller's vector-live path stays correct.
        const QRegion dirty = state.dirty;
        state.dirty = QRegion();
        std::size_t bytes = 0;
        for (const PendingEraseTile& tile : state.tiles) {
            bytes += tile.image.sizeInBytes();
        }
        // Coalescing dirty rects can split them at another tile's edge, whose
        // origin need not be RegionAlignment-aligned; snap every render origin
        // down so its glyph phase still matches the full-page raster.
        const QSize pageSize = render::PageSurfacePixelSize(page, params);
        const int alignment = std::max(1, render::RegionAlignment(params));
        const auto aligned = [alignment, pageSize](const QRect& rect) {
            const int left = static_cast<int>(std::floor(static_cast<double>(rect.left()) / alignment)) * alignment;
            const int top = static_cast<int>(std::floor(static_cast<double>(rect.top()) / alignment)) * alignment;
            return QRect(left, top, rect.right() + 1 - left, rect.bottom() + 1 - top)
                .intersected(QRect(QPoint(0, 0), pageSize));
        };
        for (const QRect& dirtyRect : dirty) {
            const QRect device = aligned(dirtyRect);
            if (device.isEmpty()) {
                continue;
            }
            const QImage image = render::RenderPageSurfaceRegionPixels(page, params, device);
            ++erasePatchRenders_;
            if (image.isNull()) {
                // Over the raster budget (or allocation failure): paint the
                // page live until the key changes instead of retrying a tile
                // that cannot exist.
                state.failed = true;
                state.tiles.clear();
                return false;
            }
            erasePatchRenderArea_ += static_cast<std::uint64_t>(image.width())
                * static_cast<std::uint64_t>(image.height());
            bytes += image.sizeInBytes();
            if (bytes > render::kSurfaceRenderBytesPerPaint) {
                state.failed = true;
                state.tiles.clear();
                return false;
            }
            state.tiles.push_back(PendingEraseTile { QRect(device.topLeft(), image.size()), image });
        }
    }
    if (state.tiles.empty()) {
        return false;
    }
    const qreal dpr = cachedDevicePixelRatio_ > 0.0 ? cachedDevicePixelRatio_ : 1.0;
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    for (const PendingEraseTile& tile : state.tiles) {
        const QRect widget = PendingEraseWidgetRect(view, tile.deviceRect);
        if (!widget.intersects(clip)) {
            continue;
        }
        // Raw device pixels blitted 1:1 at the tile's aligned origin (same rule
        // as the page-surface tiles).  Tiles may overlap when marked objects
        // do; every tile renders the current membership at an aligned origin,
        // so overlapping pixels agree and draw order cannot matter.
        painter.drawImage(
            QRectF(
                view.rect.left() + static_cast<qreal>(tile.deviceRect.x()) / dpr,
                view.rect.top() + static_cast<qreal>(tile.deviceRect.y()) / dpr,
                static_cast<qreal>(tile.image.width()) / dpr,
                static_cast<qreal>(tile.image.height()) / dpr),
            tile.image);
    }
    return true;
}

void CanvasWidget::ReleasePendingErase() {
    pendingErase_.clear();
}

std::size_t CanvasWidget::PendingEraseObjectCount() const {
    std::size_t count = 0;
    for (const auto& page : pendingErase_) {
        count += PendingEraseIndexCount(page.second.indices);
    }
    return count;
}

std::size_t CanvasWidget::PendingEraseTileCount() const {
    std::size_t count = 0;
    for (const auto& page : pendingErase_) {
        count += page.second.tiles.size();
    }
    return count;
}

std::size_t CanvasWidget::PendingEraseTileBytes() const {
    std::size_t bytes = 0;
    for (const auto& page : pendingErase_) {
        for (const PendingEraseTile& tile : page.second.tiles) {
            bytes += tile.image.sizeInBytes();
        }
    }
    return bytes;
}

QRect CanvasWidget::OverlayDirtyRect() const {
    if (!selection_.Active()) {
        return {};
    }
    // A PDF text drag paints character highlights instead of a marquee; its
    // dirty rect is the selected glyphs' bounds, not the whole page.
    if (selection_.mode == SelectionGesture::Mode::PdfText && selection_.pdfPage.has_value()) {
        const QRegion region = PdfTextRangeRegion(PdfTextRangeOf(selection_));
        return region.isEmpty() ? QRect() : region.boundingRect();
    }
    if (selection_.mode == SelectionGesture::Mode::Lasso && selection_.lassoBoundsValid) {
        // The bounds are tracked as points are appended (explicit min/max:
        // QRectF(point, QSizeF(0,0)) is empty and united() would collapse to
        // the last point).  Reading them is O(1); scanning the whole path on
        // every sample grew with the drag.
        return QRectF(selection_.lassoMin, selection_.lassoMax)
            .adjusted(-2.0, -2.0, 2.0, 2.0).toAlignedRect().intersected(rect());
    }
    return QRectF(selection_.anchor, selection_.current).normalized()
        .adjusted(-2.0, -2.0, 2.0, 2.0).toAlignedRect().intersected(rect());
}

QRectF CanvasWidget::TextCreatePreviewRect() const {
    if (!textCreatePreview_.has_value()) {
        return {};
    }
    const CanvasPageView view = CalculatePageView(textCreatePreview_->pageIndex);
    if (!view.valid) {
        return {};
    }
    return QRectF(
        view.rect.left() + (static_cast<qreal>(textCreatePreview_->topLeft.x) * view.scale),
        view.rect.top() + (static_cast<qreal>(textCreatePreview_->topLeft.y) * view.scale),
        static_cast<qreal>(textCreatePreview_->width) * view.scale,
        static_cast<qreal>(textCreatePreviewHeight_) * view.scale)
        .adjusted(-2.0, -2.0, 2.0, 2.0);
}

void CanvasWidget::PaintTextCreatePreview(QPainter& painter) {
    const QRectF frame = TextCreatePreviewRect().adjusted(2.0, 2.0, -2.0, -2.0);
    if (frame.isEmpty()) {
        return;
    }
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    // A dashed outline in the selection colour: the box the new text wraps in.
    painter.setPen(QPen(ChromeColor(Chrome().accent), 1.0, Qt::DashLine));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(frame);
    painter.restore();
}

std::optional<SelectionBounds> CanvasWidget::SelectionBoundsForPage(std::size_t pageIndex) const {
    return SelectionOutlinesForPage(pageIndex).bounds;
}

const SelectionOutlines& CanvasWidget::SelectionOutlinesForPage(std::size_t pageIndex) const {
    // One cache entry serves the dirty rect, the handle hit test and the
    // overlay paint; it is keyed by page epoch, transient generation and the
    // selected indices, so an in-place gesture or a selection change cannot
    // leave a stale frame behind.
    return selectionGeometryCache_.ForPage(controller_.DocumentRef(), pageIndex,
        controller_.SelectionFor(pageIndex), controller_.TransientGeneration());
}

QRectF CanvasWidget::SelectionFrameRect(const CanvasPageView& view, const SelectionBounds& bounds) {
    return QRectF(
        view.rect.left() + (static_cast<qreal>(bounds.left) * view.scale),
        view.rect.top() + (static_cast<qreal>(bounds.top) * view.scale),
        static_cast<qreal>(bounds.right - bounds.left) * view.scale,
        static_cast<qreal>(bounds.bottom - bounds.top) * view.scale)
        .adjusted(-kSelectionFramePadding, -kSelectionFramePadding, kSelectionFramePadding, kSelectionFramePadding);
}

std::array<QPointF, 4> CanvasWidget::SelectionHandlePositions(const QRectF& frame) {
    const qreal outset = kSelectionHandleOutset;
    return {{
        frame.topLeft() + QPointF(-outset, -outset),
        frame.topRight() + QPointF(outset, -outset),
        frame.bottomRight() + QPointF(outset, outset),
        frame.bottomLeft() + QPointF(-outset, outset),
    }};
}

QPointF CanvasWidget::SelectionRotateHandlePosition(const QRectF& frame) {
    return QPointF(frame.center().x(), frame.top() - kSelectionRotateGap);
}

void CanvasWidget::PaintSelectionOverlay(QPainter& painter) {
    // Where this frame's committed selection chrome lands: a later document
    // notification that changes the selection erases exactly these pixels.
    // Filled inside the draw loops so the paint does not lay the pages out
    // once more.
    paintedSelectionDirty_ = QRegion();
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);

    // Committed selection (transient, never cached), drawn like Excalidraw's:
    // one object gets a solid frame; several get a solid outline each plus a
    // dotted frame around them all.  The frame carries white corner and rotate
    // handles.
    const QColor selectionColor = ChromeColor(Chrome().accent);
    const QPen solidPen(selectionColor, 1.0);
    QPen dottedPen(selectionColor, 1.0);
    dottedPen.setDashPattern({ 2.0, 2.0 });
    // Centres the 1 px lines on device pixels (edges on pixel boundaries) so
    // the thin chrome stays crisp instead of smearing over two pixels.
    const qreal dpr = painter.device()->devicePixelRatioF();
    const qreal lineDevice = solidPen.widthF() * dpr;
    const auto snap = [dpr, lineDevice](qreal value) {
        return (std::round((value * dpr) - (lineDevice * 0.5)) + (lineDevice * 0.5)) / dpr;
    };
    const auto snapPoint = [&snap](const QPointF& point) { return QPointF(snap(point.x()), snap(point.y())); };
    // Selections are few (usually one page), so both passes walk the
    // controller's selected pages and reject each by its cached bounds against
    // the widget instead of by the page rect: an auto-height text box can
    // overhang its page, and the chrome must still paint while the page itself
    // is off-screen.
    const auto& selections = controller_.Selections();
    const PageLayout& layout = EnsurePageLayout();
    for (const auto& entry : selections) {
        const std::size_t pageIndex = entry.first;
        if (pageIndex >= layout.entries.size()) {
            continue;
        }
        const SelectionOutlines& selected = SelectionOutlinesForPage(pageIndex);
        const std::vector<std::array<Vec2, 4>>& outlines = selected.outlines;
        if (!selected.bounds.has_value()) {
            continue;
        }
        const QRect dirty = SelectionDirtyRect(*selected.bounds, pageIndex);
        if (dirty.isEmpty()) {
            continue;
        }
        const CanvasPageView view = PageViewAt(layout, pageIndex);
        if (!view.valid) {
            continue;
        }
        paintedSelectionDirty_ += dirty;
        const QRectF frame = SelectionFrameRect(view, *selected.bounds);

        painter.setBrush(Qt::NoBrush);
        if (outlines.size() > 1U) {
            painter.setPen(solidPen);
            for (const std::array<Vec2, 4>& outline : outlines) {
                QPolygonF polygon = PaddedObjectOutline(view, outline, kSelectionFramePadding);
                for (QPointF& point : polygon) {
                    point = snapPoint(point);
                }
                painter.drawPolygon(polygon);
            }
            painter.setPen(dottedPen);
        } else {
            painter.setPen(solidPen);
        }
        painter.drawRect(QRectF(snapPoint(frame.topLeft()), snapPoint(frame.bottomRight())));

        const qreal handleHalf = kSelectionHandleSize * 0.5;
        const auto handleRect = [&snapPoint, handleHalf](const QPointF& center) {
            return QRectF(snapPoint(center - QPointF(handleHalf, handleHalf)), QSizeF(kSelectionHandleSize, kSelectionHandleSize));
        };
        painter.setPen(solidPen);
        painter.setBrush(Qt::white);
        for (const QPointF& handle : SelectionHandlePositions(frame)) {
            painter.drawRoundedRect(handleRect(handle), kSelectionHandleCornerRadius, kSelectionHandleCornerRadius);
        }
        painter.drawEllipse(handleRect(SelectionRotateHandlePosition(frame)));
    }
    // PDF text highlight (App::PaintPdfTextSelection App.cpp:7818-7915):
    // committed boxes paint the accent translucent; a pdf text drag paints the
    // live range instead of the marquee.  The text is baked into the page
    // raster, so the fill blends to sit behind it: multiply on light paper
    // tints the paper and leaves dark ink as it is, screen does the same for
    // light ink on dark paper.
    QColor pdfHighlight = selectionColor;
    pdfHighlight.setAlpha(96);
    const QRectF widgetRect(rect());
    // A live PDF text drag has not committed its selection yet, so its page is
    // not in the controller's selection map; paint it in addition to the
    // committed pages.
    std::size_t livePdfPage = 0;
    bool hasLivePdfPage = false;
    if (selection_.mode == SelectionGesture::Mode::PdfText && selection_.pdfPage.has_value()) {
        livePdfPage = *selection_.pdfPage;
        hasLivePdfPage = true;
    }
    const auto paintPdfPage = [&](std::size_t pageIndex) {
        if (pageIndex >= layout.entries.size()) {
            return;
        }
        const PageSelection& selection = controller_.SelectionFor(pageIndex);
        const bool hasCommitted = !selection.pdfText.empty();
        const bool showLive = hasLivePdfPage && livePdfPage == pageIndex;
        if (!hasCommitted && !showLive) {
            return;
        }
        const CanvasPageView view = PageViewAt(layout, pageIndex);
        if (!view.valid || view.scale <= 0.0f || !view.rect.intersects(widgetRect)) {
            return;
        }
        paintedSelectionDirty_ += view.rect.toAlignedRect().intersected(rect());
        const Document& document = controller_.DocumentRef();
        const Page& page = document.PageAt(pageIndex);
        // PDF pages are white paper, recoloured when dark pages apply.
        const QColor paper = QColor::fromRgba(DisplayColorsFor(pageIndex).Background(0xFFFFFFFFU));
        painter.setCompositionMode(paper.lightnessF() >= 0.5
            ? QPainter::CompositionMode_Multiply : QPainter::CompositionMode_Screen);
        // Neighbouring cells share their edges; painted unantialiased they
        // tile into one band per line, without seams or doubled alpha.  The
        // damage region uses the same rect helper as this fill.
        const auto paintBox = [&](const PdfTextCharBox& box) {
            const QRectF rect = PdfTextGlyphRect(view, page, box);
            if (!rect.isEmpty()) {
                painter.fillRect(rect, pdfHighlight);
            }
        };
        if (hasCommitted) {
            for (const PdfTextCharBox& box : selection.pdfText) {
                paintBox(box);
            }
        }
        if (!showLive) {
            return;
        }
        // The pointer sample already resolved the range; paint reads it instead
        // of scanning the char boxes again (the anchor index is scanned once
        // per drag, the moving endpoint once per move).  The view is passed so
        // a zoom between samples invalidates only the points that changed.
        SyncPdfTextDragRange(selection_, &view);
        if (!selection_.pdfRangeValid || selection_.pdfBoxes == nullptr) {
            return;
        }
        const std::vector<PdfTextCharBox>& boxes = *selection_.pdfBoxes;
        for (std::size_t index = selection_.pdfFirstIndex; index <= selection_.pdfLastIndex; ++index) {
            paintBox(boxes[index]);
        }
    };
    painter.setRenderHint(QPainter::Antialiasing, false);
    for (const auto& entry : selections) {
        paintPdfPage(entry.first);
    }
    if (hasLivePdfPage && selections.find(livePdfPage) == selections.end()) {
        paintPdfPage(livePdfPage);
    }
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);

    // Live marquee / lasso, Excalidraw's selection box: a solid 1 px outline
    // over a faint wash of the accent.  A pdf text drag suppresses it entirely
    // (the char boxes above are the feedback).
    if (selection_.Active() && selection_.mode != SelectionGesture::Mode::PdfText) {
        const bool lasso = selection_.mode == SelectionGesture::Mode::Lasso;
        QColor wash = selectionColor;
        wash.setAlpha(10);
        painter.setPen(solidPen);
        painter.setBrush(wash);
        if (lasso && selection_.lassoPoints.size() >= 2U) {
            QPainterPath path;
            path.moveTo(selection_.lassoPoints.front());
            for (std::size_t index = 1; index < selection_.lassoPoints.size(); ++index) {
                path.lineTo(selection_.lassoPoints[index]);
            }
            path.closeSubpath();
            painter.drawPath(path);
        } else if (!lasso) {
            painter.drawRect(QRectF(selection_.anchor, selection_.current).normalized());
        }
    }
    painter.restore();
}

render::PendingEraseIndices CanvasWidget::PendingEraseFor(std::size_t pageIndex) const {
    // The per-page membership is already the renderer's per-kind index sets,
    // kept sorted so the fade check is a binary search (App.cpp:5572-5628
    // pendingErase*Indices_).
    const auto page = pendingErase_.find(pageIndex);
    return page == pendingErase_.end() ? render::PendingEraseIndices {} : page->second.indices;
}

}  // namespace cnote::ui
