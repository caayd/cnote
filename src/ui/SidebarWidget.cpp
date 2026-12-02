#include "ui/SidebarWidget.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <utility>

#include <QApplication>
#include <QFocusEvent>
#include <QFontMetricsF>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QSignalBlocker>
#include <QTimer>
#include <QVariantAnimation>
#include <QWheelEvent>

#include "Document.h"
#include "render/PageRenderer.h"
#include "render/PdfBackgroundProvider.h"
#include "ui/PageRenderQueue.h"
#include "ui/ChromeAssetsQt.h"
#include "ui/ChromeStyleQt.h"

namespace cnote::ui {

namespace {

namespace appui = cnote::appui;
namespace qt = cnote::appui::qt;

QString FormatPageJumpLabel(std::size_t currentPage, std::size_t pageCount) {
    return QStringLiteral("%1 / %2").arg(currentPage + 1U).arg(pageCount);
}

qreal Smoothstep(qreal linear) {
    return linear * linear * (3.0 - (2.0 * linear));
}

// --- thumbnail input fingerprint ----------------------------------------
//
// Thumbnails paint the PDF/raster background, images and strokes only (text
// and LaTeX are deliberately absent), so their cache key hashes exactly those
// inputs.  Pixel buffers hash their stable identity instead of their bytes;
// stroke points have no shared identity, so they are hashed directly.  The
// check only runs when a page epoch moved, and a text-only commit then keeps
// the raster.  Add any new field the thumbnail painter reads to this hash.
std::uint64_t HashValue(std::uint64_t hash, std::uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ULL;
    return hash;
}

std::uint64_t HashFloat(std::uint64_t hash, float value) {
    return HashValue(hash, std::bit_cast<std::uint32_t>(value));
}

// `darkPages` (null: stored colours) recolours the paper and strokes.
std::uint64_t ThumbnailInputFingerprint(const Page& page, const render::PdfBackgroundProvider* pdfBackground,
    const render::DarkPages* darkPages) {
    std::uint64_t hash = 14695981039346656037ULL;
    hash = HashFloat(hash, page.width);
    hash = HashFloat(hash, page.height);
    hash = HashFloat(hash, page.rotationDegrees);
    hash = HashValue(hash, static_cast<std::uint32_t>(page.sourcePdfSourceIndex));
    hash = HashValue(hash, static_cast<std::uint32_t>(page.sourcePdfPageIndex));
    if (pdfBackground != nullptr) {
        hash = HashValue(hash, reinterpret_cast<std::uintptr_t>(pdfBackground));
    }
    hash = HashValue(hash, page.raster.width);
    hash = HashValue(hash, page.raster.height);
    hash = HashValue(hash, page.raster.stride);
    hash = HashValue(hash, page.raster.pixels.size());
    hash = HashValue(hash, page.raster.pixels.Identity());
    hash = HashValue(hash, page.images.size());
    for (std::size_t index = 0; index < page.images.size(); ++index) {
        const PageImage& image = page.images[index];
        hash = HashValue(hash, index);
        hash = HashFloat(hash, image.x);
        hash = HashFloat(hash, image.y);
        hash = HashFloat(hash, image.width);
        hash = HashFloat(hash, image.height);
        hash = HashFloat(hash, image.rotationDegrees);
        hash = HashValue(hash, image.pixelWidth);
        hash = HashValue(hash, image.pixelHeight);
        hash = HashValue(hash, image.stride);
        hash = HashValue(hash, image.pixels.size());
        hash = HashValue(hash, image.pixels.Identity());
    }
    hash = HashValue(hash, page.strokes.size());
    for (std::size_t index = 0; index < page.strokes.size(); ++index) {
        const Stroke& stroke = page.strokes[index];
        hash = HashValue(hash, index);
        hash = HashValue(hash, stroke.style.color);
        hash = HashFloat(hash, stroke.style.width);
        hash = HashValue(hash, stroke.style.dotted ? 1U : 0U);
        hash = HashFloat(hash, stroke.smoothing);
        hash = HashFloat(hash, stroke.sampling.streamline);
        hash = HashFloat(hash, stroke.sampling.spacing);
        hash = HashValue(hash, stroke.points.size());
        for (const Vec2& point : stroke.points) {
            hash = HashFloat(hash, point.x);
            hash = HashFloat(hash, point.y);
        }
        hash = HashValue(hash, stroke.pressures.size());
        for (const float pressure : stroke.pressures) {
            hash = HashFloat(hash, pressure);
        }
    }
    if (darkPages != nullptr) {
        hash = HashValue(hash, darkPages->Id());
        // A dark palette maps strokes through the page's palette profile.
        for (const std::uint32_t color : page.paletteProfile) {
            hash = HashValue(hash, color);
        }
    }
    return hash;
}

// Drag-to-reorder auto-scroll: the band at each end of the content area that
// scrolls the list, and the step per 16 ms tick at the very edge.
constexpr int kDragScrollEdge = 32;
constexpr int kDragScrollMaxStep = 14;
constexpr qreal kDropIndicatorThickness = 3.0;

bool ContainsPixel(const QRect& rect, const QPoint& point) {
    return rect.isValid() && point.x() >= rect.left() && point.x() < rect.right()
        && point.y() >= rect.top() && point.y() < rect.bottom();
}

// One list row's thumbnail height: the item width times the page aspect,
// floored at the metric minimum (the reference math).  The item rect and the
// cached prefix table both use this, so their heights cannot drift apart.
int ThumbHeightFor(const qt::SidebarMetrics& metrics, int itemWidth, float pageWidth, float pageHeight) {
    const qreal aspect = pageWidth > 0.0f ? (pageHeight / pageWidth) : (11.0f / 8.5f);
    return std::max(
        static_cast<int>(metrics.minThumbHeight),
        static_cast<int>(std::lround(static_cast<qreal>(itemWidth) * aspect)));
}

}  // namespace

SidebarWidget::SidebarWidget(QWidget* parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("cnoteSidebar"));
    setFocusPolicy(Qt::ClickFocus);
    setAttribute(Qt::WA_OpaquePaintEvent, true);

    // QVariantAnimation owns frame pacing; the legacy WM_TIMER-style 8 ms
    // PreciseTimer loop is gone.  Qt warns on Custom easing curves inside
    // QVariantAnimation, so the animations stay linear and Smoothstep is
    // applied to the progress in the handlers (same curve as the port).
    slideAnimation_ = new QVariantAnimation(this);
    slideAnimation_->setDuration(kSlideAnimationMs);
    connect(slideAnimation_, &QVariantAnimation::valueChanged, this, [this](const QVariant&) {
        // A value emitted while the old run is being stopped belongs to no
        // transition; it must not republish progress or a terminal state.
        if (slideStopping_) {
            return;
        }
        const qreal t = slideAnimation_->duration() > 0
            ? std::clamp(static_cast<qreal>(slideAnimation_->currentTime()) / slideAnimation_->duration(), 0.0, 1.0)
            : 1.0;
        const qreal from = slideAnimation_->startValue().toReal();
        const qreal to = slideAnimation_->endValue().toReal();
        slideProgress_ = from + ((to - from) * Smoothstep(t));
        if (t >= 1.0) {
            slideState_ = slideTarget_ >= 1.0 ? SlideState::Open : SlideState::Closed;
        }
        UpdateGeometry();
        UpdateVisibility();
        RequestThumbnailRenders();
        emit SlideProgressChanged(slideProgress_);
    });
    connect(slideAnimation_, &QVariantAnimation::finished, this, [this]() {
        // `stop()` can also emit finished in Qt; a stopped run must not settle
        // the new transition.  Only the run that actually reached its end and
        // still matches the current target may publish Open/Closed.
        if (slideStopping_ || slideAnimation_->currentTime() < slideAnimation_->duration()
            || std::abs(slideAnimation_->endValue().toReal() - slideTarget_) > 0.001) {
            return;
        }
        const bool changed = std::abs(slideProgress_ - slideTarget_) > 0.0001;
        slideProgress_ = slideTarget_;
        slideState_ = slideTarget_ >= 1.0 ? SlideState::Open : SlideState::Closed;
        UpdateGeometry();
        UpdateVisibility();
        RequestThumbnailRenders();
        if (changed) {
            emit SlideProgressChanged(slideProgress_);
        }
    });

    scrollAnimation_ = new QVariantAnimation(this);
    scrollAnimation_->setDuration(kScrollAnimationMs);
    connect(scrollAnimation_, &QVariantAnimation::valueChanged, this, [this](const QVariant&) {
        const qreal t = scrollAnimation_->duration() > 0
            ? std::clamp(static_cast<qreal>(scrollAnimation_->currentTime()) / scrollAnimation_->duration(), 0.0, 1.0)
            : 1.0;
        const qreal from = scrollAnimation_->startValue().toReal();
        const qreal to = scrollAnimation_->endValue().toReal();
        const int y = static_cast<int>(std::lround(from + ((to - from) * Smoothstep(t))));
        if (y != scrollY_) {
            scrollY_ = y;
            update();
            emit ScrollChanged(scrollY_);
        }
        if (t >= 1.0) {
            scrollTarget_ = y;
        }
    });
    connect(scrollAnimation_, &QVariantAnimation::finished, this, [this]() {
        if (scrollY_ != scrollTarget_) {
            scrollY_ = scrollTarget_;
            update();
            emit ScrollChanged(scrollY_);
        }
    });

    dragScrollTimer_ = new QTimer(this);
    dragScrollTimer_->setInterval(16);
    connect(dragScrollTimer_, &QTimer::timeout, this, &SidebarWidget::AutoScrollPageDrag);

    // Thumbnail misses are composed here, never inside paint: frames of the
    // opening slide stay budgeted by the animation, and a burst of scroll or
    // commit paints coalesces into one pass over the visible pages.
    thumbnailTimer_ = new QTimer(this);
    thumbnailTimer_->setSingleShot(true);
    thumbnailTimer_->setInterval(0);
    connect(thumbnailTimer_, &QTimer::timeout, this, &SidebarWidget::RenderVisibleThumbnails);

    hide();
}

SidebarWidget::~SidebarWidget() = default;

void SidebarWidget::SetTransientGenerationProvider(TransientGenerationProvider provider) {
    transientGenerationProvider_ = std::move(provider);
}

std::uint64_t SidebarWidget::TransientGeneration() const {
    return transientGenerationProvider_ ? transientGenerationProvider_() : 0U;
}

void SidebarWidget::SetDocument(const Document* document, render::PdfBackgroundProvider* pdfBackground) {
    // A replacement document (or a page insert/remove on the same one) makes
    // the page-jump text and every cached thumbnail meaningless.
    CancelPageJumpEdit();
    const std::size_t pageCount = document != nullptr ? document->PageCount() : 0U;
    const bool documentChanged = document_ != document;
    const bool backgroundChanged = pdfBackground_ != pdfBackground;
    if (!documentChanged && !backgroundChanged && documentPageCount_ == pageCount) {
        return;
    }
    CancelPageDrag();
    ClearPageSelection();
    selectionAnchor_.reset();
    if (documentChanged) {
        // A new document resets navigation and the scroll position; a page
        // insert/remove below only drops the caches.
        currentPage_ = document != nullptr ? document->CurrentPageIndex() : 0;
        scrollY_ = 0;
        scrollTarget_ = 0;
        scrollAnimation_->stop();
        wheelRemainder_ = 0.0;
    }
    document_ = document;
    pdfBackground_ = pdfBackground;
    documentPageCount_ = pageCount;
    InvalidatePageLayout();
    InvalidateThumbnails();
    SnapshotPageRevisions();
    // Removed pages shorten the list: keep the scroll inside it.  Whichever of
    // SetDocument/NotifyDocumentChanged sees the new page count first clamps.
    SetScrollY(scrollY_);
    UpdateVisibility();
    update();
}

void SidebarWidget::SetDarkPages(std::shared_ptr<const render::DarkPages> darkPages) {
    if (darkPages_ == darkPages) {
        return;
    }
    darkPages_ = std::move(darkPages);
    InvalidateThumbnails();
    update();
}

void SidebarWidget::NotifyDocumentChanged() {
    // Repaint only the item rects this commit touched; thumbnails validate
    // against their own input fingerprint, so a text-only commit on one page
    // does not re-rasterize it and the panel is not fully repainted.
    if (document_ != nullptr && document_->PageCount() != documentPageCount_) {
        documentPageCount_ = document_->PageCount();
        CancelPageJumpEdit();
        CancelPageDrag();
        InvalidatePageLayout();
        InvalidateThumbnails();
        SnapshotPageRevisions();
        // Removed pages shorten the list: keep the scroll inside it.
        SetScrollY(scrollY_);
        // Any commit (an undo included) may have moved the selected pages; the
        // host reselects a block it just moved (SelectPages).
        ClearPageSelection();
        update();
        return;
    }
    QRect dirty;
    bool layoutChanged = false;
    if (document_ == nullptr || knownPageEpochs_.size() != document_->PageCount()) {
        InvalidatePageLayout();
        SnapshotPageRevisions();
        ClearPageSelection();
        update();
        return;
    }
    {
        const std::size_t pageCount = document_->PageCount();
        for (std::size_t index = 0; index < pageCount; ++index) {
            const Page& page = document_->PageAt(index);
            const std::uint64_t epoch = document_->PageEpoch(index);
            const bool contentChanged = epoch != knownPageEpochs_[index];
            const bool sizeChanged = page.width != knownPageSizes_[index].first
                || page.height != knownPageSizes_[index].second;
            knownPageEpochs_[index] = epoch;
            knownPageSizes_[index] = { page.width, page.height };
            if (!contentChanged && !sizeChanged) {
                continue;
            }
            if (sizeChanged) {
                // The item's height changed, so every page below it moved.
                // Drop the prefix table before any later PageItemRect in this
                // loop reads it; the full-band dirty below covers the move.
                if (!layoutChanged) {
                    InvalidatePageLayout();
                }
                layoutChanged = true;
            } else if (const std::optional<QRect> item = PageItemRect(index); item.has_value()) {
                dirty = dirty.isNull() ? *item : dirty.united(*item);
            }
        }
    }
    if (layoutChanged) {
        const QRect content = ContentRect();
        dirty = dirty.isNull() ? content : dirty.united(content);
    }
    // Any commit (an undo included) may have moved the selected pages; the
    // host reselects a block it just moved (SelectPages).
    ClearPageSelection();
    if (!dirty.isNull()) {
        update(dirty);
    }
}

void SidebarWidget::SelectPages(std::size_t first, std::size_t count) {
    const std::size_t pageCount = PageCount();
    QRect dirty;
    for (const std::size_t index : selectedPages_) {
        if (const std::optional<QRect> item = PageItemRect(index); item.has_value()) {
            dirty = dirty.isNull() ? *item : dirty.united(*item);
        }
    }
    selectedPages_.clear();
    for (std::size_t index = first; index < first + count && index < pageCount; ++index) {
        selectedPages_.push_back(index);
        if (const std::optional<QRect> item = PageItemRect(index); item.has_value()) {
            dirty = dirty.isNull() ? *item : dirty.united(*item);
        }
    }
    selectionAnchor_ = first < pageCount ? std::optional<std::size_t>(first) : std::nullopt;
    if (!dirty.isNull()) {
        update(dirty);
    }
}

void SidebarWidget::ClearPageSelection() {
    if (selectedPages_.empty()) {
        return;
    }
    QRect dirty;
    for (const std::size_t index : selectedPages_) {
        if (const std::optional<QRect> item = PageItemRect(index); item.has_value()) {
            dirty = dirty.isNull() ? *item : dirty.united(*item);
        }
    }
    selectedPages_.clear();
    if (!dirty.isNull()) {
        update(dirty);
    }
}

void SidebarWidget::SetCurrentPage(std::size_t index) {
    if (document_ == nullptr || index >= document_->PageCount()) {
        return;
    }
    if (currentPage_ == index) {
        return;
    }
    currentPage_ = index;
    EnsureCurrentPageVisible();
    update();
}

void SidebarWidget::InvalidateThumbnails() {
    thumbnails_.clear();
    thumbnailCacheBytes_ = 0;
    pendingThumbnailPages_.clear();
    if (thumbnailTimer_ != nullptr) {
        thumbnailTimer_->stop();
    }
    // Jobs in flight compose a page of the previous list; their results no
    // longer match `thumbnailJobs_` and are dropped.
    thumbnailJobs_.clear();
    if (renderQueue_ != nullptr) {
        static_cast<void>(renderQueue_->CancelIf([](const PageRenderJob&) { return true; }));
    }
}

void SidebarWidget::SnapshotPageRevisions() {
    knownPageEpochs_.clear();
    knownPageSizes_.clear();
    if (document_ == nullptr) {
        return;
    }
    const std::size_t pageCount = document_->PageCount();
    knownPageEpochs_.reserve(pageCount);
    knownPageSizes_.reserve(pageCount);
    for (std::size_t index = 0; index < pageCount; ++index) {
        const Page& page = document_->PageAt(index);
        knownPageEpochs_.push_back(document_->PageEpoch(index));
        knownPageSizes_.emplace_back(page.width, page.height);
    }
}

std::size_t SidebarWidget::PageCount() const {
    return document_ != nullptr ? document_->PageCount() : 0U;
}

appui::qt::SidebarMetrics SidebarWidget::Metrics() const {
    return qt::BuildSidebarMetrics();
}

appui::qt::SidebarHeaderLayout SidebarWidget::HeaderLayout() const {
    return qt::BuildSidebarHeaderLayout(QRectF(rect()), maximized_);
}

QRect SidebarWidget::ContentRect() const {
    const qt::SidebarHeaderLayout layout = HeaderLayout();
    return layout.contentRect.toAlignedRect();
}

int SidebarWidget::ItemWidth() const {
    const qt::SidebarHeaderLayout layout = HeaderLayout();
    const qt::SidebarMetrics metrics = Metrics();
    return std::max(1, static_cast<int>(layout.headerRect.width() - (metrics.itemInset * 2.0)));
}

const SidebarWidget::PageLayoutCache& SidebarWidget::EnsurePageLayout() const {
    PageLayoutCache& layout = pageLayout_;
    if (document_ == nullptr) {
        layout.valid = false;
        layout.document = nullptr;
        layout.pageCount = 0;
        layout.itemTops.assign(1, 0);
        layout.thumbHeights.clear();
        return layout;
    }
    const qt::SidebarMetrics metrics = Metrics();
    const qt::SidebarHeaderLayout headerLayout = HeaderLayout();
    const int itemWidth = ItemWidth();
    // The old per-item math, split into the two pieces that vary: the origin
    // (panel height/maximized) and the row prefix (page aspects).
    const int contentTop = static_cast<int>(headerLayout.contentRect.top() + metrics.contentPadding);
    const int contentPadding = static_cast<int>(metrics.contentPadding);
    const int labelHeight = static_cast<int>(metrics.labelHeight);
    const int rowAdvance = static_cast<int>(metrics.labelHeight + metrics.itemGap);
    const int minThumbHeight = static_cast<int>(metrics.minThumbHeight);
    const std::size_t pageCount = document_->PageCount();
    if (layout.valid && layout.document == document_ && layout.pageCount == pageCount
        && layout.itemWidth == itemWidth && layout.contentTop == contentTop
        && layout.contentPadding == contentPadding && layout.labelHeight == labelHeight
        && layout.rowAdvance == rowAdvance && layout.minThumbHeight == minThumbHeight) {
        return layout;
    }

    layout.itemTops.resize(pageCount + 1U);
    layout.thumbHeights.resize(pageCount);
    layout.itemTops[0] = 0;
    int offset = 0;
    for (std::size_t index = 0; index < pageCount; ++index) {
        const Page& page = document_->PageAt(index);
        const int thumbHeight = ThumbHeightFor(metrics, itemWidth, page.width, page.height);
        layout.thumbHeights[index] = thumbHeight;
        layout.itemTops[index] = offset;
        offset += thumbHeight + rowAdvance;
    }
    layout.itemTops[pageCount] = offset;
    layout.valid = true;
    layout.document = document_;
    layout.pageCount = pageCount;
    layout.itemWidth = itemWidth;
    layout.contentTop = contentTop;
    layout.contentPadding = contentPadding;
    layout.labelHeight = labelHeight;
    layout.rowAdvance = rowAdvance;
    layout.minThumbHeight = minThumbHeight;
    ++pageLayoutBuildCount_;
    return layout;
}

void SidebarWidget::InvalidatePageLayout() {
    pageLayout_.valid = false;
}

int SidebarWidget::CachedItemTop(const PageLayoutCache& layout, std::size_t index) const {
    ++pageLayoutRowReads_;
    return layout.contentTop + layout.itemTops[index] - scrollY_;
}

int SidebarWidget::CachedItemRectHeight(const PageLayoutCache& layout, std::size_t index) const {
    ++pageLayoutRowReads_;
    return layout.thumbHeights[index] + layout.labelHeight;
}

std::size_t SidebarWidget::FirstItemWithBottomAfter(const PageLayoutCache& layout, int y) const {
    // QRect items are ordered and disjoint: each row advances by its thumbnail
    // height plus the label/gap, so `bottom` strictly increases with index.
    std::size_t low = 0;
    std::size_t high = layout.pageCount;
    while (low < high) {
        const std::size_t mid = low + ((high - low) / 2U);
        // QRect::bottom() is top + height - 1.
        const int bottom = layout.contentTop + layout.itemTops[mid]
            + layout.thumbHeights[mid] + layout.labelHeight - 1 - scrollY_;
        ++pageLayoutRowReads_;
        if (bottom > y) {
            high = mid;
        } else {
            low = mid + 1U;
        }
    }
    return low;
}

std::size_t SidebarWidget::FirstItemWithCenterAfter(const PageLayoutCache& layout, int y) const {
    std::size_t low = 0;
    std::size_t high = layout.pageCount;
    while (low < high) {
        const std::size_t mid = low + ((high - low) / 2U);
        const int top = layout.contentTop + layout.itemTops[mid] - scrollY_;
        const int height = layout.thumbHeights[mid] + layout.labelHeight;
        // QRect::center().y() is (top + (top + height - 1)) / 2, truncated.
        const int center = (top + (top + height - 1)) / 2;
        ++pageLayoutRowReads_;
        if (center > y) {
            high = mid;
        } else {
            low = mid + 1U;
        }
    }
    return low;
}

std::optional<QRect> SidebarWidget::PageItemRect(std::size_t index) const {
    if (document_ == nullptr || index >= document_->PageCount()) {
        return std::nullopt;
    }
    const PageLayoutCache& layout = EnsurePageLayout();
    if (index >= layout.pageCount) {
        return std::nullopt;
    }
    const int left = ((rect().left() + rect().right()) - layout.itemWidth) / 2;
    return QRect(left, CachedItemTop(layout, index), layout.itemWidth, CachedItemRectHeight(layout, index));
}

std::optional<std::size_t> SidebarWidget::PageAtWidgetPosition(const QPoint& position) const {
    if (document_ == nullptr) {
        return std::nullopt;
    }
    const QRect content = ContentRect();
    if (!content.contains(position)) {
        return std::nullopt;
    }
    const PageLayoutCache& layout = EnsurePageLayout();
    if (layout.pageCount == 0U) {
        return std::nullopt;
    }
    const int left = ((rect().left() + rect().right()) - layout.itemWidth) / 2;
    // ContainsPixel() is half-open, so the item's last column/row is a miss.
    if (position.x() < left || position.x() >= left + layout.itemWidth - 1) {
        return std::nullopt;
    }
    // Rows are ordered: the first item whose bottom is past the y is the only
    // candidate, and a y in the gap between rows is a miss.
    const std::size_t index = FirstItemWithBottomAfter(layout, position.y());
    if (index >= layout.pageCount) {
        return std::nullopt;
    }
    if (position.y() < CachedItemTop(layout, index)) {
        return std::nullopt;
    }
    return index;
}

int SidebarWidget::MaxScroll() const {
    if (document_ == nullptr || document_->PageCount() == 0U) {
        return 0;
    }
    const PageLayoutCache& layout = EnsurePageLayout();
    const int contentHeight = layout.contentPadding + layout.itemTops.back();
    const int viewportHeight = std::max(1, HeaderLayout().contentRect.toAlignedRect().height());
    return std::max(0, contentHeight - viewportHeight);
}

void SidebarWidget::SetScrollY(int scrollY, bool animated) {
    const int clamped = std::clamp(scrollY, 0, MaxScroll());
    if (animated) {
        StartScrollAnimation(clamped);
        return;
    }
    scrollAnimation_->stop();
    scrollTarget_ = clamped;
    if (scrollY_ == clamped) {
        return;
    }
    scrollY_ = clamped;
    update();
    emit ScrollChanged(scrollY_);
}

void SidebarWidget::ScrollByPixels(int pixels, bool animated) {
    SetScrollY(scrollY_ + pixels, animated);
}

void SidebarWidget::StartScrollAnimation(int target) {
    scrollAnimation_->stop();
    scrollTarget_ = target;
    if (target == scrollY_) {
        return;
    }
    scrollAnimation_->setStartValue(scrollY_);
    scrollAnimation_->setEndValue(target);
    scrollAnimation_->start();
}

void SidebarWidget::EnsureCurrentPageVisible() {
    if (document_ == nullptr || document_->PageCount() == 0U) {
        return;
    }
    const qt::SidebarHeaderLayout layout = HeaderLayout();
    const qt::SidebarMetrics metrics = Metrics();
    const std::optional<QRect> item = PageItemRect(currentPage_);
    if (!item.has_value()) {
        return;
    }
    // PageItemRect is widget-space (the cached item top already subtracts
    // scrollY_), so compare against the widget-space content band and fold the
    // current scroll back into the target.  Comparing against scroll-space
    // edges used to add scrollY_ twice, so any ensure-visible beyond the first
    // page jumped the list to an unrelated place.
    const int visibleTop = static_cast<int>(layout.contentRect.top() + metrics.contentPadding);
    const int visibleBottom = static_cast<int>(layout.contentRect.bottom() - metrics.contentPadding);
    if (item->top() < visibleTop) {
        SetScrollY(scrollY_ + (item->top() - visibleTop), true);
    } else if (item->bottom() > visibleBottom) {
        SetScrollY(scrollY_ + (item->bottom() - visibleBottom), true);
    }
}

void SidebarWidget::SetOpen(bool open) {
    // Hiding or replacing the panel abandons a half-typed page jump; the
    // editor is owned by this widget and must not outlive its visible state.
    CancelPageJumpEdit();
    CancelPageDrag();
    ClearPageSelection();
    if (open == IsOpen()) {
        return;
    }
    StartSlideAnimation(open ? 1.0 : 0.0);
    UpdateVisibility();
    emit OpenChanged(open);
}

void SidebarWidget::StartSlideAnimation(qreal target) {
    const qreal clamped = std::clamp(target, 0.0, 1.0);
    // Stop the previous run *before* retargeting, and suppress its `finished`
    // signal: a stop must never publish Open/Closed for the new transition.
    slideStopping_ = true;
    slideAnimation_->stop();
    slideStopping_ = false;
    slideTarget_ = clamped;

    const bool atTarget = std::abs(clamped - slideProgress_) <= 0.0001;
    if (atTarget) {
        slideState_ = clamped >= 1.0 ? SlideState::Open : SlideState::Closed;
        UpdateGeometry();
        UpdateVisibility();
        RequestThumbnailRenders();
        return;
    }

    // Configuring/starting a stopped QVariantAnimation can synchronously emit
    // valueChanged with the old terminal currentTime, which would settle the
    // new transition before its first real tick.  Block that initial burst and
    // own the transient state explicitly; later ticks are unblocked.
    {
        const QSignalBlocker blocker(slideAnimation_);
        slideAnimation_->setStartValue(slideProgress_);
        slideAnimation_->setEndValue(clamped);
        slideAnimation_->setCurrentTime(0);
        slideAnimation_->start();
    }
    slideState_ = clamped >= 1.0 ? SlideState::Opening : SlideState::Closing;
    UpdateGeometry();
    UpdateVisibility();
}

bool SidebarWidget::SidebarVisible() const {
    return document_ != nullptr && document_->PageCount() > 0U && (IsOpen() || slideProgress_ > 0.001);
}

void SidebarWidget::UpdateVisibility() {
    const bool visible = SidebarVisible();
    if (visible != isVisible()) {
        setVisible(visible);
    }
    // Z-order is the host's call: the sidebar sits above the canvas but below
    // the toolbar band, so it never raises itself (QtMainWindow
    // UpdateChromeGeometry raises it before the toolbar).
}

// The host re-applies its chrome geometry on every toolbar reveal frame, so
// an unchanged rect or state must not repaint the panel.
void SidebarWidget::SetHostClientRect(const QRect& clientRect, int reservedTop) {
    if (clientRect == hostClientRect_ && reservedTop == reservedTop_) {
        return;
    }
    hostClientRect_ = clientRect;
    reservedTop_ = reservedTop;
    UpdateGeometry();
    const int clampedScroll = std::clamp(scrollY_, 0, MaxScroll());
    if (clampedScroll != scrollY_) {
        scrollAnimation_->stop();
        scrollY_ = clampedScroll;
        scrollTarget_ = clampedScroll;
        emit ScrollChanged(scrollY_);
    }
    update();
}

void SidebarWidget::SetMaximized(bool maximized) {
    if (maximized == maximized_) {
        return;
    }
    maximized_ = maximized;
    UpdateGeometry();
    update();
}

void SidebarWidget::UpdateGeometry() {
    if (hostClientRect_.isEmpty()) {
        return;
    }
    const qt::SidebarMetrics metrics = Metrics();
    const int width = static_cast<int>(std::lround(metrics.width));
    const int x = hostClientRect_.left() - static_cast<int>(std::lround(static_cast<qreal>(width) * (1.0 - std::clamp(slideProgress_, 0.0, 1.0))));
    const int y = hostClientRect_.top() + reservedTop_;
    const int height = std::max(1, hostClientRect_.bottom() + 1 - y);
    setGeometry(x, y, width, height);
}

void SidebarWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    update();
}

void SidebarWidget::paintEvent(QPaintEvent* event) {
    if (!SidebarVisible()) {
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QRect hostRect(rect());
    painter.fillRect(hostRect, ChromeColor(Chrome().sidebarBackground));

    const qt::SidebarHeaderLayout headerLayout = HeaderLayout();
    const qt::SidebarMetrics metrics = Metrics();
    const QRect contentRect = headerLayout.contentRect.toAlignedRect();
    const QRect paintRect = event->rect();

    // Thumbnail list, clipped to the content band exactly like
    // App::PaintPdfSidebarContents (App.cpp:7135 IntersectClipRect).
    painter.save();
    painter.setClipRect(contentRect, Qt::IntersectClip);
    const PageLayoutCache& pageLayout = EnsurePageLayout();
    const int itemLeft = ((rect().left() + rect().right()) - pageLayout.itemWidth) / 2;
    // Rows are ordered, so start at the first whose bottom is inside the band
    // and stop after the last; only the visible rows are touched.
    for (std::size_t pageIndex = FirstItemWithBottomAfter(pageLayout, contentRect.top() - 1);
         pageIndex < pageLayout.pageCount; ++pageIndex) {
        const int itemTop = CachedItemTop(pageLayout, pageIndex);
        if (itemTop > contentRect.bottom()) {
            break;
        }
        const QRect item(
            itemLeft, itemTop, pageLayout.itemWidth, CachedItemRectHeight(pageLayout, pageIndex));
        if (!item.intersects(paintRect)) {
            continue;
        }
        const QRect labelRect(item.left(), item.bottom() - pageLayout.labelHeight, item.width(), pageLayout.labelHeight);
        const QRect thumbRect(item.left(), item.top(), item.width(), item.height() - pageLayout.labelHeight);
        const bool selected = pageIndex == currentPage_
            || std::binary_search(selectedPages_.begin(), selectedPages_.end(), pageIndex);
        // Dragged pages stay in place, faded, until they are dropped.
        const bool dragged = PageDragActive()
            && std::binary_search(pageDrag_->pages.begin(), pageDrag_->pages.end(), pageIndex);
        painter.setOpacity(dragged ? 0.4 : 1.0);

        if (selected) {
            painter.fillRect(item, ChromeColor(Chrome().sidebarSelected));
        }

        painter.fillRect(thumbRect,
            QColor::fromRgba(render::PageDisplayColors::For(darkPages_, document_->PageAt(pageIndex)).Background(0xFFFFFFFFU)));

        if (const QImage* thumbnail = ThumbnailAt(pageIndex, thumbRect.width(), thumbRect.height()); thumbnail != nullptr) {
            painter.drawImage(thumbRect, *thumbnail);
        } else {
            // Composing a thumbnail can load and rasterize a PDF page, so it
            // never happens here: the frame shows the placeholder and the
            // zero-timer composes visible misses once the event returns.
            const Page& page = document_->PageAt(pageIndex);
            if (page.width > 0.0f && page.height > 0.0f && !thumbRect.isEmpty()
                && std::find(pendingThumbnailPages_.begin(), pendingThumbnailPages_.end(), pageIndex)
                    == pendingThumbnailPages_.end()) {
                pendingThumbnailPages_.push_back(pageIndex);
            }
            painter.setPen(QPen(ChromeColor(kChromeThumbPlaceholder), 1.0));
            const int inset = static_cast<int>(metrics.placeholderInset);
            const int lineGap = static_cast<int>(metrics.placeholderLineGap);
            painter.drawLine(thumbRect.left() + inset, thumbRect.top() + inset, thumbRect.right() - inset, thumbRect.top() + inset);
            painter.drawLine(thumbRect.left() + inset, thumbRect.top() + inset + lineGap, thumbRect.right() - (inset + 8), thumbRect.top() + inset + lineGap);
            painter.drawLine(thumbRect.left() + inset, thumbRect.top() + inset + (lineGap * 2), thumbRect.right() - (inset + 16), thumbRect.top() + inset + (lineGap * 2));
        }

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(ChromeColor(selected ? Chrome().accent : Chrome().thumbBorder), selected ? 2.0 : 1.0));
        painter.drawRect(thumbRect.adjusted(0, 0, -1, -1));

        painter.setFont(ChromeFont(14));
        painter.setPen(ChromeColor(selected ? Chrome().sidebarLabelSelected : Chrome().sidebarLabel));
        painter.drawText(labelRect, Qt::AlignCenter, QString::number(pageIndex + 1U));
    }
    painter.setOpacity(1.0);
    if (const std::optional<std::size_t> slot = DropSlot(); slot.has_value()) {
        if (const std::optional<int> y = DropIndicatorY(*slot); y.has_value()) {
            const int itemWidth = ItemWidth();
            const qreal left = static_cast<qreal>(((rect().left() + rect().right()) - itemWidth) / 2);
            painter.setPen(QPen(ChromeColor(Chrome().accent), kDropIndicatorThickness, Qt::SolidLine, Qt::RoundCap));
            painter.drawLine(QPointF(left, *y), QPointF(left + itemWidth - 1, *y));
        }
    }
    painter.restore();

    // Bottom header band (App.cpp:7085-7108).
    const QRect bottomBar(hostRect.left(), static_cast<int>(headerLayout.contentRect.bottom()), hostRect.width(), hostRect.bottom() + 1 - static_cast<int>(headerLayout.contentRect.bottom()));
    painter.fillRect(bottomBar, ChromeColor(Chrome().sidebarBottomBar));
    painter.setPen(QPen(ChromeColor(Chrome().sidebarDivider), 1.0));
    painter.drawLine(bottomBar.topLeft(), bottomBar.topRight());

    const QRect addPage = headerLayout.addPageRect.toAlignedRect();
    const QRect newPageSettings = headerLayout.newPageSettingsRect.toAlignedRect();
    const QRect pageLabel = headerLayout.pageLabelRect.toAlignedRect();
    auto paintHeaderIcon = [&](const QRect& target, const QString& iconName, const QString& fallback, const QColor& color) {
        const int iconSize = 26;
        const QRect iconRect(
            target.left() + std::max(0, (target.width() - iconSize) / 2),
            target.top() + std::max(0, (target.height() - iconSize) / 2),
            iconSize,
            iconSize);
        const QPixmap pixmap = ChromeIconPixmap(iconName, QSize(iconSize, iconSize), color, devicePixelRatioF());
        if (!pixmap.isNull()) {
            painter.drawPixmap(iconRect.topLeft(), pixmap);
        } else {
            painter.setPen(color);
            painter.drawText(iconRect, Qt::AlignCenter, fallback);
        }
    };
    paintHeaderIcon(addPage, QStringLiteral("new-page.svg"), QStringLiteral("+"), ChromeColor(Chrome().accent));
    paintHeaderIcon(newPageSettings, QStringLiteral("settings.svg"), QStringLiteral("..."), ChromeColor(Chrome().textPrimary));

    painter.setFont(ChromeFont(14));
    const QString label = PageIndicatorLabel();
    if (pageJump_.active) {
        const QRect entry = pageLabel.adjusted(0, 5, 0, -5);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(ChromeColor(Chrome().accent), 1.0));
        painter.drawRect(entry.adjusted(0, 0, -1, -1));
        const QRect textRect = entry.adjusted(6, 0, -6, 0);
        painter.setPen(ChromeColor(Chrome().selectionBorder));
        painter.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, label);
        const qreal advance = QFontMetricsF(ChromeFont(14)).horizontalAdvance(label);
        const qreal caretX = std::min(static_cast<qreal>(textRect.right() - 1), static_cast<qreal>(textRect.left()) + advance + 1.0);
        painter.drawLine(QPointF(caretX, entry.top() + 4.0), QPointF(caretX, entry.bottom() - 4.0));
    } else {
        painter.setPen(ChromeColor(Chrome().textMuted));
        painter.drawText(pageLabel.adjusted(2, 0, -2, 0), Qt::AlignCenter, label);
    }
    RequestThumbnailRenders();
}

const QImage* SidebarWidget::ThumbnailAt(std::size_t index, int width, int height) {
    if (document_ == nullptr || index >= document_->PageCount() || width <= 0 || height <= 0) {
        return nullptr;
    }
    const auto found = thumbnails_.find(index);
    if (found == thumbnails_.end()) {
        return nullptr;
    }
    Thumbnail& entry = found->second;
    if (!entry.key.IsValid() || entry.key.document != document_
        || entry.key.width != width || entry.key.height != height) {
        return nullptr;
    }
    const std::uint64_t epoch = document_->PageEpoch(index);
    const std::uint64_t transientGeneration = TransientGeneration();
    if (entry.sourceEpoch == epoch && entry.sourceTransientGeneration == transientGeneration) {
        entry.lastUse = ++thumbnailUseClock_;
        return &entry.image;
    }
    // The page epoch or the session transient revision moved.  Thumbnails
    // depict images and strokes only, so a text/LaTeX-only commit hashes equal
    // and keeps the existing raster; a cancelled in-place gesture restores
    // different content and hashes unequal, discarding a mid-gesture raster.
    if (ThumbnailInputFingerprint(document_->PageAt(index), pdfBackground_, darkPages_.get()) == entry.key.fingerprint) {
        entry.sourceEpoch = epoch;
        entry.sourceTransientGeneration = transientGeneration;
        entry.lastUse = ++thumbnailUseClock_;
        return &entry.image;
    }
    return nullptr;
}

bool SidebarWidget::RenderThumbnail(std::size_t index, int width, int height) {
    if (document_ == nullptr || index >= document_->PageCount() || width <= 0 || height <= 0) {
        return false;
    }
    const Page& page = document_->PageAt(index);
    if (page.width <= 0.0f || page.height <= 0.0f) {
        return false;
    }
    const Document* const renderingDocument = document_;
    const render::PdfBackgroundProvider* const renderingBackground = pdfBackground_;
    const std::uint64_t renderingEpoch = document_->PageEpoch(index);
    const std::uint64_t renderingTransientGeneration = TransientGeneration();

    QImage image = RenderPageThumbnail(
        page, QSize(width, height), pdfBackground_, render::PageDisplayColors::For(darkPages_, page));
    if (image.isNull()) {
        return false;
    }
    // A nested event loop inside a background provider could have replaced
    // the document or committed the page; never cache a mixed render.
    if (document_ != renderingDocument || pdfBackground_ != renderingBackground
        || index >= document_->PageCount()
        || document_->PageEpoch(index) != renderingEpoch
        || TransientGeneration() != renderingTransientGeneration) {
        return false;
    }
    StoreThumbnail(index, std::move(image), ThumbnailInputFingerprint(page, pdfBackground_, darkPages_.get()));
    return true;
}

void SidebarWidget::StoreThumbnail(std::size_t index, QImage image, std::uint64_t fingerprint) {
    const ThumbnailKey key {
        document_,
        fingerprint,
        image.width(),
        image.height(),
    };
    const std::size_t bytes = static_cast<std::size_t>(image.sizeInBytes());
    Thumbnail& entry = thumbnails_[index];
    if (!entry.image.isNull()) {
        thumbnailCacheBytes_ -= static_cast<std::size_t>(entry.image.sizeInBytes());
    }
    entry.image = std::move(image);
    entry.key = key;
    entry.sourceEpoch = document_->PageEpoch(index);
    entry.sourceTransientGeneration = TransientGeneration();
    entry.lastUse = ++thumbnailUseClock_;
    thumbnailCacheBytes_ += bytes;
    ++thumbnailRenderCount_;
    TrimThumbnailCache();
}

void SidebarWidget::SetBackgroundRendering(bool enabled) {
    if (enabled == (renderQueue_ != nullptr)) {
        return;
    }
    thumbnailJobs_.clear();
    if (!enabled) {
        // Joins the worker; its posted wake-ups find no queue and return.
        renderQueue_.reset();
        update();
        return;
    }
    renderQueue_ = std::make_unique<PageRenderQueue>([this]() {
        QMetaObject::invokeMethod(this, [this]() { ApplyThumbnailResults(); }, Qt::QueuedConnection);
    });
}

void SidebarWidget::FinishPendingThumbnails() {
    if (renderQueue_ == nullptr) {
        return;
    }
    // Misses the last paint collected are queued by the zero-timer; queue
    // them now instead of waiting for the event loop.
    if (!pendingThumbnailPages_.empty()) {
        thumbnailTimer_->stop();
        RenderVisibleThumbnails();
    }
    renderQueue_->WaitIdle();
    ApplyThumbnailResults();
}

bool SidebarWidget::QueueThumbnail(std::size_t index, int width, int height) {
    const Page& page = document_->PageAt(index);
    const QSize size(width, height);
    PageRenderJob job;
    job.kind = PageRenderKind::Thumbnail;
    job.pageIndex = index;
    job.pageEpoch = document_->PageEpoch(index);
    // What the thumbnail depicts: a commit or gesture elsewhere on the page
    // (text, another page) leaves the result valid.
    job.signature = ThumbnailInputFingerprint(page, pdfBackground_, darkPages_.get());
    job.thumbnailSize = size;
    job.params.colors = render::PageDisplayColors::For(darkPages_, page);
    if (pdfBackground_ != nullptr && page.sourcePdfSourceIndex >= 0 && page.sourcePdfPageIndex >= 0) {
        job.pdf = pdfBackground_->ThreadSource(
            page.sourcePdfSourceIndex, page.sourcePdfPageIndex, PageThumbnailScale(page, size));
        if (job.pdf == nullptr) {
            return false;
        }
        job.pdfOwner = pdfBackground_;
    }
    // Pixel buffers are shared and immutable; the copy is strokes and objects.
    job.page = std::make_shared<const Page>(page);
    thumbnailJobs_[index] = renderQueue_->Enqueue(std::move(job));
    return true;
}

void SidebarWidget::ApplyThumbnailResults() {
    if (renderQueue_ == nullptr) {
        return;
    }
    QRect dirty;
    for (PageRenderResult& result : renderQueue_->TakeResults()) {
        PageRenderJob& job = result.job;
        const auto queued = thumbnailJobs_.find(job.pageIndex);
        if (queued == thumbnailJobs_.end() || queued->second != job.id) {
            continue;  // invalidated or superseded
        }
        thumbnailJobs_.erase(queued);
        if (job.pdf != nullptr && job.pdfOwner == pdfBackground_ && pdfBackground_ != nullptr) {
            pdfBackground_->AdoptRendered(*job.pdf);
        }
        const std::optional<QRect> item = PageItemRect(job.pageIndex);
        if (!item.has_value()) {
            continue;
        }
        // The depicted content moved on while the worker composed it: the
        // repaint finds no thumbnail and queues the page again.  A failed
        // composition of the current page stays a placeholder, as on the GUI
        // path.
        const QSize current(item->width(), item->height() - static_cast<int>(Metrics().labelHeight));
        const std::uint64_t fingerprint =
            ThumbnailInputFingerprint(document_->PageAt(job.pageIndex), pdfBackground_, darkPages_.get());
        if (fingerprint == job.signature && current == job.thumbnailSize) {
            if (result.surface.isNull()) {
                continue;
            }
            StoreThumbnail(job.pageIndex, std::move(result.surface), fingerprint);
        }
        dirty = dirty.isNull() ? *item : dirty.united(*item);
    }
    if (!dirty.isNull()) {
        update(dirty);
    }
}

void SidebarWidget::TrimThumbnailCache() {
    while (thumbnailCacheBytes_ > kThumbnailCacheBudgetBytes && !thumbnails_.empty()) {
        auto victim = thumbnails_.begin();
        for (auto candidate = std::next(thumbnails_.begin()); candidate != thumbnails_.end(); ++candidate) {
            if (candidate->second.lastUse < victim->second.lastUse) {
                victim = candidate;
            }
        }
        thumbnailCacheBytes_ -= static_cast<std::size_t>(victim->second.image.sizeInBytes());
        thumbnails_.erase(victim);
    }
}

void SidebarWidget::RequestThumbnailRenders() {
    if (pendingThumbnailPages_.empty() || document_ == nullptr) {
        return;
    }
    // The opening/closing slide owns the frame budget: misses stay
    // placeholders, and the slide's completion schedules the pass.
    if (slideState_ == SlideState::Opening || slideState_ == SlideState::Closing) {
        return;
    }
    if (!SidebarVisible()) {
        return;
    }
    if (!thumbnailTimer_->isActive()) {
        thumbnailTimer_->start();
    }
}

void SidebarWidget::RenderVisibleThumbnails() {
    if (document_ == nullptr || !SidebarVisible()) {
        pendingThumbnailPages_.clear();
        return;
    }
    if (slideState_ == SlideState::Opening || slideState_ == SlideState::Closing) {
        // A slide started between scheduling and this tick; its completion
        // requests the next pass.
        return;
    }
    const QRect content = ContentRect();
    const int labelHeight = static_cast<int>(Metrics().labelHeight);
    const auto visibleItem = [this, &content](std::size_t index) -> std::optional<QRect> {
        if (index >= PageCount()) {
            return std::nullopt;
        }
        const std::optional<QRect> item = PageItemRect(index);
        if (!item.has_value() || item->bottom() < content.top() || item->top() > content.bottom()) {
            return std::nullopt;
        }
        return item;
    };
    if (renderQueue_ != nullptr) {
        // Pages scrolled out of view before the worker reached them.
        for (const PageRenderJob& job : renderQueue_->CancelIf(
                 [&visibleItem](const PageRenderJob& job) { return !visibleItem(job.pageIndex).has_value(); })) {
            if (const auto queued = thumbnailJobs_.find(job.pageIndex);
                queued != thumbnailJobs_.end() && queued->second == job.id) {
                thumbnailJobs_.erase(queued);
            }
        }
    }
    QRect dirty;
    // On the GUI thread, one composed page per tick: a PDF page render can
    // take tens of milliseconds, and returning to the event loop between
    // pages lets paint and input run.  The worker takes every visible miss at
    // once.  Stale/off-screen queue entries are dropped for free.
    while (!pendingThumbnailPages_.empty()) {
        const std::size_t index = pendingThumbnailPages_.front();
        pendingThumbnailPages_.erase(pendingThumbnailPages_.begin());
        const std::optional<QRect> item = visibleItem(index);
        if (!item.has_value()) {
            continue;
        }
        const int width = item->width();
        const int height = item->height() - labelHeight;
        if (width <= 0 || height <= 0 || ThumbnailAt(index, width, height) != nullptr) {
            continue;
        }
        if (renderQueue_ != nullptr
            && (thumbnailJobs_.find(index) != thumbnailJobs_.end() || QueueThumbnail(index, width, height))) {
            continue;
        }
        if (RenderThumbnail(index, width, height)) {
            dirty = dirty.isNull() ? *item : dirty.united(*item);
            break;
        }
    }
    if (!dirty.isNull()) {
        update(dirty);
    }
    if (!pendingThumbnailPages_.empty() && !thumbnailTimer_->isActive()) {
        thumbnailTimer_->start();
    }
}

bool SidebarWidget::HasThumbnail(std::size_t index) const {
    if (document_ == nullptr || index >= document_->PageCount()) {
        return false;
    }
    const auto found = thumbnails_.find(index);
    if (found == thumbnails_.end()) {
        return false;
    }
    const Thumbnail& entry = found->second;
    if (!entry.key.IsValid() || entry.key.document != document_
        || entry.sourceEpoch != document_->PageEpoch(index)
        || entry.sourceTransientGeneration != TransientGeneration()) {
        return false;
    }
    const std::optional<QRect> item = PageItemRect(index);
    if (!item.has_value()) {
        return false;
    }
    return entry.key.width == item->width()
        && entry.key.height == item->height() - static_cast<int>(Metrics().labelHeight);
}

std::size_t SidebarWidget::RenderedThumbnailCount() const {
    std::size_t count = 0;
    for (const auto& [index, thumbnail] : thumbnails_) {
        static_cast<void>(index);
        if (thumbnail.key.IsValid() && thumbnail.key.document == document_ && !thumbnail.image.isNull()) {
            ++count;
        }
    }
    return count;
}

std::size_t SidebarWidget::VisibleThumbnailCount() const {
    if (document_ == nullptr) {
        return 0;
    }
    const QRect content = ContentRect();
    const PageLayoutCache& layout = EnsurePageLayout();
    std::size_t count = 0;
    for (std::size_t index = FirstItemWithBottomAfter(layout, content.top() - 1);
         index < layout.pageCount; ++index) {
        if (CachedItemTop(layout, index) > content.bottom()) {
            break;
        }
        ++count;
    }
    return count;
}

QString SidebarWidget::PageIndicatorLabel() const {
    if (pageJump_.active) {
        return pageJump_.text;
    }
    return FormatPageJumpLabel(currentPage_, PageCount());
}

void SidebarWidget::BeginPageJumpEdit() {
    if (document_ == nullptr || document_->PageCount() == 0U) {
        return;
    }
    pageJump_.active = true;
    pageJump_.text = QString::number(currentPage_ + 1U);
    setFocus(Qt::MouseFocusReason);
    update();
}

void SidebarWidget::CancelPageJumpEdit() {
    if (!pageJump_.active) {
        return;
    }
    pageJump_.active = false;
    pageJump_.text.clear();
    update();
}

void SidebarWidget::CommitPageJumpEdit() {
    if (!pageJump_.active) {
        return;
    }
    bool ok = false;
    const unsigned long value = pageJump_.text.toULong(&ok);
    pageJump_.active = false;
    pageJump_.text.clear();
    update();
    if (!ok || value == 0UL) {
        return;
    }
    const std::size_t index = static_cast<std::size_t>(value - 1UL);
    if (document_ != nullptr && index < document_->PageCount()) {
        emit PageJumpRequested(index);
    }
}

std::optional<std::size_t> SidebarWidget::DropSlot() const {
    return PageDragActive() ? pageDrag_->dropSlot : std::nullopt;
}

std::optional<int> SidebarWidget::DropIndicatorY(std::size_t slot) const {
    const std::size_t pageCount = PageCount();
    if (pageCount == 0U || slot > pageCount) {
        return std::nullopt;
    }
    const int halfGap = static_cast<int>(std::lround(Metrics().itemGap / 2.0));
    if (slot < pageCount) {
        return PageItemRect(slot)->top() - halfGap;
    }
    return PageItemRect(pageCount - 1U)->bottom() + 1 + halfGap;
}

void SidebarWidget::UpdatePageDrag(const QPoint& position) {
    if (!pageDrag_.has_value()) {
        return;
    }
    pageDrag_->position = position;
    if (!pageDrag_->active) {
        if ((position - pageDrag_->pressPosition).manhattanLength() < QApplication::startDragDistance()) {
            return;
        }
        pageDrag_->active = true;
        setCursor(Qt::ClosedHandCursor);
    }

    // The gap above the first page whose centre is below the pointer; past
    // the last centre, the gap after the last page.
    const std::size_t pageCount = PageCount();
    std::size_t slot = pageCount;
    if (pageCount > 0U) {
        slot = std::min(pageCount, FirstItemWithCenterAfter(EnsurePageLayout(), position.y()));
    }
    // A slot that would leave every page where it is (a single page's own
    // gaps, or inside or around an already contiguous block) is no drop.
    // Checking that directly is O(1): only a contiguous block can land back
    // in its own place, and only in the gaps from its first top through its
    // last bottom.  (Building Document::MovedPageOrder here allocated and
    // scanned every page on each pointer sample.)
    bool moves = false;
    if (!pageDrag_->pages.empty()) {
        const std::size_t firstPage = pageDrag_->pages.front();
        const std::size_t lastPage = pageDrag_->pages.back();
        const bool contiguous = lastPage - firstPage + 1U == pageDrag_->pages.size();
        moves = !contiguous || slot < firstPage || slot > lastPage + 1U;
    }
    pageDrag_->dropSlot = moves ? std::optional<std::size_t>(slot) : std::nullopt;

    const QRect content = ContentRect();
    const bool nearEdge = position.y() < content.top() + kDragScrollEdge || position.y() > content.bottom() - kDragScrollEdge;
    if (nearEdge && !dragScrollTimer_->isActive()) {
        dragScrollTimer_->start();
    } else if (!nearEdge) {
        dragScrollTimer_->stop();
    }
    update();
}

void SidebarWidget::AutoScrollPageDrag() {
    if (!PageDragActive()) {
        dragScrollTimer_->stop();
        return;
    }
    const QRect content = ContentRect();
    const int y = pageDrag_->position.y();
    int step = 0;
    if (y < content.top() + kDragScrollEdge) {
        const int depth = std::min(kDragScrollEdge, content.top() + kDragScrollEdge - y);
        step = -std::max(1, (kDragScrollMaxStep * depth) / kDragScrollEdge);
    } else if (y > content.bottom() - kDragScrollEdge) {
        const int depth = std::min(kDragScrollEdge, y - (content.bottom() - kDragScrollEdge));
        step = std::max(1, (kDragScrollMaxStep * depth) / kDragScrollEdge);
    }
    const int before = scrollY_;
    SetScrollY(scrollY_ + step);
    if (scrollY_ == before) {
        dragScrollTimer_->stop();
        return;
    }
    UpdatePageDrag(pageDrag_->position);
}

void SidebarWidget::CancelPageDrag() {
    if (!pageDrag_.has_value()) {
        return;
    }
    const bool wasActive = pageDrag_->active;
    pageDrag_.reset();
    dragScrollTimer_->stop();
    if (wasActive) {
        unsetCursor();
        update();
    }
}

void SidebarWidget::mousePressEvent(QMouseEvent* event) {
    CancelPageDrag();
    if (event->button() == Qt::RightButton) {
        if (const auto page = PageAtWidgetPosition(event->position().toPoint()); page.has_value()) {
            // A right-click inside the multi-page selection keeps it, so the
            // page menu acts on every selected page; elsewhere it drops it.
            if (!std::binary_search(selectedPages_.begin(), selectedPages_.end(), *page)) {
                ClearPageSelection();
                selectionAnchor_ = *page;
            }
            emit PageActivated(*page);
            emit PageContextMenuRequested(*page, event->globalPosition().toPoint());
        }
        event->accept();
        return;
    }
    if (event->button() != Qt::LeftButton) {
        event->ignore();
        return;
    }
    const QPoint position = event->position().toPoint();
    const qt::SidebarHeaderLayout headerLayout = HeaderLayout();

    if (pageJump_.active && !ContainsPixel(headerLayout.pageLabelRect.toAlignedRect(), position)) {
        CommitPageJumpEdit();
    }

    if (ContainsPixel(headerLayout.pageLabelRect.toAlignedRect(), position)) {
        BeginPageJumpEdit();
        return;
    }
    if (ContainsPixel(headerLayout.addPageRect.toAlignedRect(), position)) {
        emit AddPageRequested();
        return;
    }
    if (ContainsPixel(headerLayout.newPageSettingsRect.toAlignedRect(), position)) {
        emit NewPageSettingsRequested();
        return;
    }
    if (const auto page = PageAtWidgetPosition(position); page.has_value()) {
        PageDrag drag;
        drag.pressedPage = *page;
        drag.pressPosition = position;
        drag.position = position;
        if (event->modifiers().testFlag(Qt::ShiftModifier)) {
            // Range from the anchor; the anchor stays for the next shift-click.
            const std::size_t anchor = std::min(selectionAnchor_.value_or(currentPage_), PageCount() - 1U);
            selectedPages_.clear();
            for (std::size_t index = std::min(anchor, *page); index <= std::max(anchor, *page); ++index) {
                selectedPages_.push_back(index);
            }
            selectionAnchor_ = anchor;
            update();
        } else if (std::binary_search(selectedPages_.begin(), selectedPages_.end(), *page)) {
            drag.collapseOnClick = true;  // keep the selection: this may drag it
        } else {
            ClearPageSelection();
            selectionAnchor_ = *page;
        }
        // A press may become a reorder drag once it moves far enough; it
        // carries the whole selection when the pressed page is part of it.
        drag.pages = selectedPages_.size() > 1U
                && std::binary_search(selectedPages_.begin(), selectedPages_.end(), *page)
            ? selectedPages_
            : std::vector<std::size_t> { *page };
        pageDrag_ = std::move(drag);
        emit PageActivated(*page);
    }
    // The reference HandleSidebarClick consumes any click inside the sidebar.
}

void SidebarWidget::mouseMoveEvent(QMouseEvent* event) {
    if (!pageDrag_.has_value() || !event->buttons().testFlag(Qt::LeftButton)) {
        event->ignore();
        return;
    }
    UpdatePageDrag(event->position().toPoint());
    event->accept();
}

void SidebarWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || !pageDrag_.has_value()) {
        event->ignore();
        return;
    }
    const std::vector<std::size_t> pages = pageDrag_->pages;
    const bool collapse = !pageDrag_->active && pageDrag_->collapseOnClick;
    const std::size_t pressedPage = pageDrag_->pressedPage;
    const std::optional<std::size_t> slot = DropSlot();
    CancelPageDrag();
    if (collapse) {
        // A plain click on a selected page selects only that page.
        ClearPageSelection();
        selectionAnchor_ = pressedPage;
    }
    if (slot.has_value()) {
        emit PagesMoveRequested(pages, *slot);
    }
    event->accept();
}

void SidebarWidget::wheelEvent(QWheelEvent* event) {
    int delta = event->angleDelta().y();
    if (!event->pixelDelta().isNull()) {
        delta = event->pixelDelta().y() * 8;  // precision scrolling reported as pixels
    }
    if (delta == 0) {
        event->ignore();
        return;
    }

    int lines = QApplication::wheelScrollLines();
    float scrollPixels = 0.0f;
    if (lines < 0) {
        scrollPixels = (static_cast<float>(delta) / 120.0f) * static_cast<float>(std::max(1, ContentRect().height()));
    } else {
        if (lines == 0) {
            lines = 3;
        }
        scrollPixels = (static_cast<float>(delta) / 120.0f) * static_cast<float>(lines) * 18.0f;
    }

    wheelRemainder_ += scrollPixels;
    const int wholePixels = static_cast<int>(std::trunc(wheelRemainder_));
    wheelRemainder_ -= static_cast<float>(wholePixels);
    const int target = std::clamp(scrollY_ - wholePixels, 0, MaxScroll());
    if (target != scrollY_) {
        scrollAnimation_->stop();
        scrollY_ = target;
        scrollTarget_ = target;
        update();
        emit ScrollChanged(scrollY_);
        if (PageDragActive()) {
            UpdatePageDrag(pageDrag_->position);
        }
    }
    // Sidebar-local scrolling never pans the canvas (plan step 5.3).
    event->accept();
}

bool SidebarWidget::event(QEvent* event) {
    // The page-jump editor is hand-drawn, not a real line edit, so it must
    // claim ShortcutOverride itself: otherwise window shortcuts (zoom presets
    // on 1-5, tool keys) swallow the digits it is editing.
    if (pageJump_.active && event->type() == QEvent::ShortcutOverride) {
        auto* key = static_cast<QKeyEvent*>(event);
        const QString text = key->text();
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter
            || key->key() == Qt::Key_Escape || key->key() == Qt::Key_Backspace
            || (!text.isEmpty() && text.at(0).isDigit())) {
            event->accept();
            return true;
        }
    }
    // Escape cancels a page drag before any window shortcut sees it.
    if (PageDragActive() && event->type() == QEvent::ShortcutOverride
        && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void SidebarWidget::keyPressEvent(QKeyEvent* event) {
    if (PageDragActive() && event->key() == Qt::Key_Escape) {
        CancelPageDrag();
        return;
    }
    if (!pageJump_.active) {
        QWidget::keyPressEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        CommitPageJumpEdit();
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        CancelPageJumpEdit();
        return;
    }
    if (event->key() == Qt::Key_Backspace) {
        pageJump_.text.chop(1);
        update();
        return;
    }
    const QString text = event->text();
    if (!text.isEmpty() && text.at(0).isDigit()) {
        pageJump_.text += text;
        update();
        return;
    }
    QWidget::keyPressEvent(event);
}

void SidebarWidget::focusOutEvent(QFocusEvent* event) {
    // The page indicator is a hand-drawn editor; losing focus must behave like
    // Return (emit the jump intent) instead of leaving it visually stuck.
    if (pageJump_.active) {
        CommitPageJumpEdit();
    }
    QWidget::focusOutEvent(event);
}

}  // namespace cnote::ui
