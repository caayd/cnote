#include "render/PdfiumBackgroundProvider.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "Document.h"
#include "PdfBackend.h"
#include "render/PageRenderer.h"
#include "render/PageRecolor.h"

namespace cnote::render {

namespace {

// Hands the backend's owned BGRA pixels to QImage without copying: the heap
// PixelBuffer kept as the cleanup info holds the (shared) buffer alive until
// the last QImage reference is released. The image is read-only, so painting on
// a detached copy cannot write into the shared raster.
QImage WrapOwnedBgraImage(RasterImage raster) {
    if (raster.width <= 0 || raster.height <= 0 || raster.pixels.empty()) {
        return {};
    }
    auto* owner = new PixelBuffer(std::move(raster.pixels));
    return QImage(owner->data(), raster.width, raster.height,
        raster.stride > 0 ? raster.stride : raster.width * 4, QImage::Format_ARGB32,
        [](void* info) { delete static_cast<PixelBuffer*>(info); }, owner);
}

// Returns `rect` of `source` without copying its pixels: the returned view
// keeps `source` alive through QImage's reference count, so the provider may
// evict the cached raster after handing the patch out.  The view is read-only;
// callers only paint it, and painting never detaches it.
QImage CropShared(const QImage& source, const QRect& rect) {
    if (source.isNull() || rect.isEmpty() || !source.rect().contains(rect)) {
        return {};
    }
    if (rect == source.rect()) {
        return source;
    }
    if (source.format() != QImage::Format_ARGB32) {
        return source.copy(rect);
    }
    auto* owner = new QImage(source);
    const uchar* base = owner->constBits()
        + (static_cast<qsizetype>(rect.y()) * owner->bytesPerLine())
        + (static_cast<qsizetype>(rect.x()) * 4);
    return QImage(const_cast<uchar*>(base), rect.width(), rect.height(), owner->bytesPerLine(),
        QImage::Format_ARGB32, [](void* info) { delete static_cast<QImage*>(info); }, owner);
}

}  // namespace

PdfiumBackgroundProvider::PdfiumBackgroundProvider(const PdfiumBackend& backend, const Document& document,
    std::size_t capacity, std::size_t maxBytes,
    std::size_t thumbnailCapacity, std::size_t thumbnailMaxBytes)
    : backend_(backend),
      document_(&document),
      identity_(&document) {
    canvas_.capacity = std::max<std::size_t>(1U, capacity);
    canvas_.maxBytes = std::max<std::size_t>(1U, maxBytes);
    thumbnails_.capacity = std::max<std::size_t>(1U, thumbnailCapacity);
    thumbnails_.maxBytes = std::max<std::size_t>(1U, thumbnailMaxBytes);
}

PdfiumBackgroundProvider::PdfiumBackgroundProvider(const PdfiumBackend& backend, const Document* identity,
    std::shared_ptr<std::vector<std::uint8_t>> bytes, std::int32_t sourceIndex)
    : backend_(backend),
      identity_(identity),
      fixedBytes_(std::move(bytes)),
      fixedSource_(sourceIndex) {
    canvas_.capacity = 8U;
    canvas_.maxBytes = kPdfBackgroundCacheBytes;
    thumbnails_.capacity = 2U;
    thumbnails_.maxBytes = kPdfThumbnailCacheBytes;
}

std::unique_ptr<PdfBackgroundProvider> PdfiumBackgroundProvider::ThreadSource(
    std::int32_t sourceIndex, std::int32_t pageIndex, float rasterScale) const {
    std::shared_ptr<std::vector<std::uint8_t>> bytes = SourceBytes(sourceIndex);
    if (!bytes || bytes->empty()) {
        return nullptr;
    }
    std::unique_ptr<PdfiumBackgroundProvider> source(
        new PdfiumBackgroundProvider(backend_, identity_, bytes, sourceIndex));
    // Warm rasters of this page at this scale: a worker crop of them matches
    // the pixels the GUI already blitted, exactly as a GUI-side render would.
    // QImage shares the pixels; neither side writes them.
    const int scaleMilli = static_cast<int>(std::lround(rasterScale * 1000.0f));
    const auto seed = [&](const Cache& from, Cache& to) {
        for (const Entry& entry : from.entries) {
            if (entry.status == EntryStatus::Ready && !entry.image.isNull() && entry.key.pdfData == bytes.get()
                && entry.key.source == sourceIndex && entry.key.page == pageIndex
                && entry.key.scaleMilli == scaleMilli) {
                Entry seeded = entry;
                seeded.rendered = false;
                to.bytes += static_cast<std::size_t>(seeded.image.sizeInBytes());
                to.entries.push_back(std::move(seeded));
            }
        }
    };
    seed(canvas_, source->canvas_);
    seed(thumbnails_, source->thumbnails_);
    return source;
}

void PdfiumBackgroundProvider::AdoptRendered(PdfBackgroundProvider& threadSource) {
    auto* source = dynamic_cast<PdfiumBackgroundProvider*>(&threadSource);
    if (source == nullptr || source->identity_ != identity_) {
        return;
    }
    const auto adopt = [this](Cache& from, Cache& to) {
        for (Entry& entry : from.entries) {
            if (!entry.rendered || Lookup(to, entry.key, nullptr)) {
                continue;
            }
            Store(to, entry.key, std::move(entry.image), entry.status);
        }
        from = Cache {};
    };
    adopt(source->canvas_, canvas_);
    adopt(source->thumbnails_, thumbnails_);
    renderCount_ += source->renderCount_;
    fullPageRenderCount_ += source->fullPageRenderCount_;
    regionRenderCount_ += source->regionRenderCount_;
    failedRenderCount_ += source->failedRenderCount_;
    source->renderCount_ = 0;
    source->fullPageRenderCount_ = 0;
    source->regionRenderCount_ = 0;
    source->failedRenderCount_ = 0;
}

std::shared_ptr<std::vector<std::uint8_t>> PdfiumBackgroundProvider::SourceBytes(std::int32_t sourceIndex) const {
    if (document_ == nullptr) {
        return sourceIndex == fixedSource_ ? fixedBytes_ : nullptr;
    }
    const Document::PdfSource* source = document_->PdfSourceAtIndex(sourceIndex);
    return source != nullptr ? source->pdfData : nullptr;
}

void PdfiumBackgroundProvider::Invalidate() {
    canvas_.entries.clear();
    canvas_.bytes = 0;
    thumbnails_.entries.clear();
    thumbnails_.bytes = 0;
}

bool PdfiumBackgroundProvider::Lookup(Cache& cache, const Key& key, QImage* image) const {
    const auto existing = std::find_if(cache.entries.begin(), cache.entries.end(), [&](const Entry& entry) {
        return entry.key == key;
    });
    if (existing == cache.entries.end()) {
        return false;
    }
    Entry entry = std::move(*existing);
    cache.entries.erase(existing);
    cache.entries.push_back(std::move(entry));
    const EntryStatus status = cache.entries.back().status;
    if (image != nullptr) {
        *image = status == EntryStatus::Ready ? cache.entries.back().image : QImage {};
    }
    return true;
}

void PdfiumBackgroundProvider::Store(Cache& cache, const Key& key, QImage image, EntryStatus status) const {
    cache.bytes += static_cast<std::size_t>(image.isNull() ? 0 : image.sizeInBytes());
    cache.entries.push_back({ key, std::move(image), status });
    while (cache.entries.size() > 1U
        && (cache.entries.size() > cache.capacity || cache.bytes > cache.maxBytes)) {
        const Entry& oldest = cache.entries.front();
        if (!oldest.image.isNull()) {
            cache.bytes -= static_cast<std::size_t>(oldest.image.sizeInBytes());
        }
        cache.entries.pop_front();
    }
}

QImage PdfiumBackgroundProvider::PageBackground(std::int32_t sourceIndex, std::int32_t pageIndex,
    float rasterScale, PdfBackgroundUse use, const PageRecolor* recolor) {
    if (identity_ == nullptr || sourceIndex < 0 || pageIndex < 0 || rasterScale <= 0.0f) {
        return {};
    }

    // Validate the current source before trusting the cache: a document may
    // have been retargeted or had its sources replaced under the same address.
    const std::shared_ptr<std::vector<std::uint8_t>> bytes = SourceBytes(sourceIndex);
    if (!bytes || bytes->empty()) {
        return {};
    }

    Cache& cache = CacheFor(use);
    const Key key {
        identity_,
        bytes.get(),
        sourceIndex,
        pageIndex,
        static_cast<int>(std::lround(rasterScale * 1000.0f)),
        QRect(),
        recolor != nullptr ? recolor->Id() : 0U,
    };
    QImage cached;
    if (Lookup(cache, key, &cached)) {
        return cached;
    }

    auto raster = backend_.RenderPage(bytes, static_cast<std::size_t>(pageIndex), rasterScale, recolor);
    if (!raster.has_value() || raster->pixels.empty() || raster->width <= 0 || raster->height <= 0) {
        ++failedRenderCount_;
        Store(cache, key, QImage {}, EntryStatus::Failed);
        return {};
    }

    ++renderCount_;
    ++fullPageRenderCount_;
    QImage image = WrapOwnedBgraImage(std::move(*raster));
    Store(cache, key, image, EntryStatus::Ready);
    return image;
}

std::optional<QImage> PdfiumBackgroundProvider::PageBackgroundRegion(
    std::int32_t sourceIndex, std::int32_t pageIndex, float rasterScale, const QRect& pixelRect,
    QSize fullPagePixelSize, const PageRecolor* recolor) {
    if (identity_ == nullptr || sourceIndex < 0 || pageIndex < 0 || rasterScale <= 0.0f
        || pixelRect.isEmpty()) {
        return std::nullopt;
    }
    const std::shared_ptr<std::vector<std::uint8_t>> bytes = SourceBytes(sourceIndex);
    if (!bytes || bytes->empty()) {
        return std::nullopt;
    }

    const int scaleMilli = static_cast<int>(std::lround(rasterScale * 1000.0f));
    const std::uint64_t recolorId = recolor != nullptr ? recolor->Id() : 0U;

    // A patch must be an exact crop of the pixels the page surface (or its
    // tiles) already blitted.  A warm full-page raster is that source; a fresh
    // PDFium excerpt with a shifted device origin re-rasterizes glyph
    // anti-aliasing, which would leave a visible seam in an erase or move
    // patch.
    const Key fullKey {
        identity_,
        bytes.get(),
        sourceIndex,
        pageIndex,
        scaleMilli,
        QRect(),
        recolorId,
    };
    QImage full;
    if (Lookup(canvas_, fullKey, &full) && !full.isNull()) {
        const QImage patch = CropShared(full, pixelRect);
        if (!patch.isNull()) {
            return patch;
        }
    }

    // Tiled pages never keep a full-page raster (it does not fit the raster
    // budget); every visible tile got its background from one region render of
    // the visible page rect.  Serve patches inside that region from it so they
    // match the tiles.  Newest entry first, matching the most recent blit.
    for (auto entry = canvas_.entries.rbegin(); entry != canvas_.entries.rend(); ++entry) {
        if (entry->status != EntryStatus::Ready || entry->image.isNull()
            || entry->key.document != identity_ || entry->key.pdfData != bytes.get()
            || entry->key.source != sourceIndex || entry->key.page != pageIndex
            || entry->key.scaleMilli != scaleMilli || entry->key.recolor != recolorId
            || entry->key.region.isEmpty()) {
            continue;
        }
        const QRect covered(entry->key.region.topLeft(), entry->image.size());
        if (!covered.contains(pixelRect)) {
            continue;
        }
        const QImage patch = CropShared(entry->image, pixelRect.translated(-covered.topLeft()));
        if (!patch.isNull()) {
            return patch;
        }
    }

    // Cold, and a full-page background fits the raster budget: render it into
    // the cache once and crop.  The page surface that follows is then served
    // from exactly these pixels, so patches and the surrounding page agree.
    // Above the budget (tiled pages) only the requested rect is rendered; a
    // shifted PDFium excerpt can differ in glyph anti-aliasing from a
    // full-page render (#56), which is the documented allowance for those
    // pages.
    if (!fullPagePixelSize.isEmpty()
        && RasterFitsBudget(fullPagePixelSize.width(), fullPagePixelSize.height())) {
        const QImage pageImage = PageBackground(sourceIndex, pageIndex, rasterScale, PdfBackgroundUse::Canvas, recolor);
        const QImage patch = CropShared(pageImage, pixelRect);
        if (!patch.isNull()) {
            return patch;
        }
    }

    const Key key {
        identity_,
        bytes.get(),
        sourceIndex,
        pageIndex,
        scaleMilli,
        pixelRect,
        recolorId,
    };
    QImage cached;
    if (Lookup(canvas_, key, &cached)) {
        return cached.isNull() ? std::nullopt : std::optional<QImage>(std::move(cached));
    }

    auto raster = backend_.RenderPageRegion(
        bytes,
        static_cast<std::size_t>(pageIndex),
        rasterScale,
        PdfPixelRect { pixelRect.x(), pixelRect.y(), pixelRect.width(), pixelRect.height() },
        recolor);
    if (!raster.has_value() || raster->pixels.empty() || raster->width <= 0 || raster->height <= 0) {
        ++failedRenderCount_;
        Store(canvas_, key, QImage {}, EntryStatus::Failed);
        return std::nullopt;
    }

    ++renderCount_;
    ++regionRenderCount_;
    QImage image = WrapOwnedBgraImage(std::move(*raster));
    Store(canvas_, key, image, EntryStatus::Ready);
    return image;
}

}  // namespace cnote::render
