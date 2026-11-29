#include "ui/PageRenderQueue.h"

#include <algorithm>
#include <utility>

namespace cnote::ui {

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
    }
    // The page copy and bounds die here, on the worker, not in the GUI's drain.
    job.page.reset();
    job.bounds.reset();
    result.job = std::move(job);
    return result;
}

}  // namespace cnote::ui
