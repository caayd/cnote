#include "ui/PageRenderQueue.h"

#include <algorithm>
#include <utility>

#include <QPainter>

namespace cnote::ui {

float PageThumbnailScale(const Page& page, QSize size) {
    const qreal scaleX = static_cast<qreal>(size.width()) / std::max(1.0f, page.width);
    const qreal scaleY = static_cast<qreal>(size.height()) / std::max(1.0f, page.height);
    return static_cast<float>(std::min(scaleX, scaleY));
}

QImage RenderPageThumbnail(const Page& page, QSize size, render::PdfBackgroundProvider* pdfBackground) {
    if (size.isEmpty() || page.width <= 0.0f || page.height <= 0.0f) {
        return {};
    }
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return {};
    }
    image.fill(Qt::white);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const float scale = PageThumbnailScale(page, size);
    const QRectF destination(QPointF(0.0, 0.0), QSizeF(size));

    bool drewBackground = false;
    if (pdfBackground != nullptr && page.sourcePdfSourceIndex >= 0 && page.sourcePdfPageIndex >= 0) {
        const QImage background = pdfBackground->PageBackground(
            page.sourcePdfSourceIndex, page.sourcePdfPageIndex, scale, render::PdfBackgroundUse::Thumbnail);
        if (!background.isNull()) {
            // The provider renders source orientation; page rotation applies
            // about the thumbnail centre.
            painter.save();
            painter.translate(destination.center());
            painter.rotate(static_cast<qreal>(page.rotationDegrees));
            painter.drawImage(QRectF(
                    -static_cast<qreal>(background.width()) * 0.5,
                    -static_cast<qreal>(background.height()) * 0.5,
                    static_cast<qreal>(background.width()),
                    static_cast<qreal>(background.height())),
                background);
            painter.restore();
            drewBackground = true;
        }
    }
    if (!drewBackground && !page.raster.pixels.empty() && page.raster.width > 0 && page.raster.height > 0) {
        const QImage view = render::WrapBgraImage(page.raster.pixels.data(), page.raster.width, page.raster.height, page.raster.stride);
        painter.drawImage(destination, view);
    }

    render::PageRenderParams params;
    params.scale = scale;
    params.devicePixelRatio = 1.0f;
    for (const PageImage& pageImage : page.images) {
        render::PaintImage(painter, pageImage, params, 1.0f);
    }
    // The reference thumbnail cache paints images and strokes only; text and
    // LaTeX are intentionally absent (App.cpp:4388-4437).
    for (const Stroke& stroke : page.strokes) {
        render::PaintStrokePreview(painter, stroke, params, 1.0f);
    }
    painter.end();
    return image;
}

PageRenderQueue::PageRenderQueue(std::function<void()> resultsReady)
    : resultsReady_(std::move(resultsReady)),
      worker_([this]() { Run(); }) {}

PageRenderQueue::~PageRenderQueue() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        queued_.clear();
    }
    wake_.notify_all();
    worker_.join();
}

std::uint64_t PageRenderQueue::Enqueue(PageRenderJob job) {
    std::uint64_t id = 0;
    {
        const std::lock_guard lock(mutex_);
        id = nextId_++;
        job.id = id;
        // Stable by priority: the first job of the lowest priority runs next.
        const auto position = std::find_if(queued_.begin(), queued_.end(),
            [&job](const PageRenderJob& queued) { return queued.priority > job.priority; });
        queued_.insert(position, std::move(job));
    }
    wake_.notify_one();
    return id;
}

std::vector<PageRenderJob> PageRenderQueue::CancelIf(const std::function<bool(const PageRenderJob&)>& predicate) {
    std::vector<PageRenderJob> cancelled;
    {
        const std::lock_guard lock(mutex_);
        for (auto job = queued_.begin(); job != queued_.end();) {
            if (predicate(*job)) {
                cancelled.push_back(std::move(*job));
                job = queued_.erase(job);
            } else {
                ++job;
            }
        }
    }
    idle_.notify_all();
    return cancelled;
}

std::vector<PageRenderResult> PageRenderQueue::TakeResults() {
    const std::lock_guard lock(mutex_);
    notified_ = false;
    return std::exchange(results_, {});
}

void PageRenderQueue::WaitIdle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this]() { return queued_.empty() && !rendering_; });
}

void PageRenderQueue::Run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this]() { return stopping_ || !queued_.empty(); });
        if (stopping_) {
            return;
        }
        PageRenderJob job = std::move(queued_.front());
        queued_.pop_front();
        rendering_ = true;
        lock.unlock();
        PageRenderResult result = Render(std::move(job));
        lock.lock();
        rendering_ = false;
        results_.push_back(std::move(result));
        const bool notify = !notified_;
        notified_ = true;
        if (queued_.empty()) {
            idle_.notify_all();
        }
        if (notify && resultsReady_) {
            lock.unlock();
            resultsReady_();
            lock.lock();
        }
    }
}

PageRenderResult PageRenderQueue::Render(PageRenderJob job) {
    PageRenderResult result;
    render::PageRenderParams params = job.params;
    params.objectBounds = job.bounds.get();
    params.pdfBackground = job.pdf.get();
    switch (job.kind) {
    case PageRenderKind::Tiles:
        if (job.pdf != nullptr) {
            // One PDF background render feeds every tile of the job, so a
            // glyph split by a tile edge keeps one subpixel phase.
            params.pdfBackgroundRegion = job.pdfRegion;
        }
        result.tiles.reserve(job.tiles.size());
        for (const QRect& tile : job.tiles) {
            QImage image = render::RenderPageSurfaceRegionPixels(*job.page, params, tile);
            if (!image.isNull()) {
                // Tagged like the full surface so BlitSurface copies it 1:1.
                image.setDevicePixelRatio(params.devicePixelRatio);
            }
            result.tiles.push_back(std::move(image));
        }
        break;
    case PageRenderKind::Surface:
    case PageRenderKind::Backdrop:
        result.surface = render::RenderPageSurface(*job.page, params);
        if (!result.surface.isNull()) {
            result.surface.setDevicePixelRatio(params.devicePixelRatio);
        }
        break;
    case PageRenderKind::Thumbnail:
        result.surface = RenderPageThumbnail(*job.page, job.thumbnailSize, job.pdf.get());
        break;
    }
    // The page copy and bounds die here, on the worker, not in the GUI's drain.
    job.page.reset();
    job.bounds.reset();
    result.job = std::move(job);
    return result;
}

}  // namespace cnote::ui
