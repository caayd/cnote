#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <QImage>
#include <QRect>

#include "Document.h"
#include "render/PageObjectBounds.h"
#include "render/PageRenderer.h"
#include "render/PdfBackgroundProvider.h"
#include "cnote_ui_export.h"

namespace cnote::ui {

enum class PageRenderKind : std::uint8_t {
    // Device-pixel tiles of a page above the full-surface budget.
    Tiles,
    // The full-page raster at the view's scale.
    Surface,
    // A tiled page's reduced full-page raster (zoom snapshot and underlay).
    Backdrop,
    // A sidebar thumbnail (RenderPageThumbnail) of `thumbnailSize`.
    Thumbnail,
};

// The sidebar's thumbnail of `page`: paper, PDF/raster background, images
// and strokes, in `colors` (dark pages); text and LaTeX are deliberately
// absent.  Thread-safe for a page copy and a provider the caller owns.
[[nodiscard]] CNOTE_UI_EXPORT QImage RenderPageThumbnail(
    const Page& page, QSize size, render::PdfBackgroundProvider* pdfBackground,
    const render::PageDisplayColors& colors = {});
// The raster scale RenderPageThumbnail renders the page at.
[[nodiscard]] CNOTE_UI_EXPORT float PageThumbnailScale(const Page& page, QSize size);

// One raster job for the render worker.  Everything the render reads is owned
// by the job: a copy of the page taken on the GUI thread, a copy of its object
// bounds, render params whose pointers the worker fills from the job, and a
// PDF background source that never touches the document.
struct PageRenderJob {
    std::uint64_t id = 0;
    PageRenderKind kind = PageRenderKind::Tiles;
    // Lower runs first; equal priorities run in queue order.
    int priority = 0;
    std::size_t pageIndex = 0;
    std::uint64_t pageEpoch = 0;
    // The page-surface signature the result belongs to: a result whose entry
    // has moved on (an edit, a setting) is dropped when it arrives.  For a
    // thumbnail, the session's transient generation.
    std::uint64_t signature = 0;
    float scale = 0.0f;
    float devicePixelRatio = 1.0f;
    QSize thumbnailSize;
    // Tiles: device rects of the full-page raster.  `pdfRegion` is the one
    // PDF background region every tile of the job crops from.
    std::vector<QRect> tiles;
    QRect pdfRegion;
    std::shared_ptr<const Page> page;
    std::shared_ptr<const render::PageObjectBounds> bounds;
    // objectBounds, pdfBackground and pdfBackgroundRegion are set by the
    // worker; a thumbnail paints in params.colors.
    render::PageRenderParams params;
    std::unique_ptr<render::PdfBackgroundProvider> pdf;
    // The provider `pdf` came from, to adopt what it rendered (identity only).
    const render::PdfBackgroundProvider* pdfOwner = nullptr;
};

struct PageRenderResult {
    // The job, with its page and bounds released; `pdf` is kept for adoption.
    PageRenderJob job;
    // Tiles: one image per job.tiles entry (null when the render failed).
    std::vector<QImage> tiles;
    // Surface, Backdrop and Thumbnail.
    QImage surface;
};

// A single worker thread that rasterizes page jobs off the GUI thread.  The GUI
// enqueues jobs, cancels the ones that no longer matter, and takes finished
// results when `resultsReady` (called from the worker, once per batch until
// TakeResults) tells it to.  Destruction waits for the job in flight.
class CNOTE_UI_EXPORT PageRenderQueue {
public:
    explicit PageRenderQueue(std::function<void()> resultsReady);
    ~PageRenderQueue();
    PageRenderQueue(const PageRenderQueue&) = delete;
    PageRenderQueue& operator=(const PageRenderQueue&) = delete;

    // Returns the job's id.
    std::uint64_t Enqueue(PageRenderJob job);
    // Removes queued (not yet started) jobs matching `predicate`; returns them.
    std::vector<PageRenderJob> CancelIf(const std::function<bool(const PageRenderJob&)>& predicate);
    [[nodiscard]] std::vector<PageRenderResult> TakeResults();
    // Blocks until nothing is queued or rendering.
    void WaitIdle();

private:
    void Run();
    [[nodiscard]] static PageRenderResult Render(PageRenderJob job);

    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::deque<PageRenderJob> queued_;
    std::vector<PageRenderResult> results_;
    std::uint64_t nextId_ = 1;
    bool rendering_ = false;
    bool stopping_ = false;
    bool notified_ = false;
    std::function<void()> resultsReady_;
    std::thread worker_;
};

}  // namespace cnote::ui
