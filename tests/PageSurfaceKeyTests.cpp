// Deterministic offscreen regression test for the page-surface content key
// (PERF-031) and the region-render cull bounds (PERF-072).
//
// PERF-031: EnsurePageSurface used to rehash every object header, text span and
// LaTeX source before answering a warm hit.  The surface key is now the inputs
// that actually change a raster - page epoch, page-scoped transient generation,
// render settings, LaTeX engine lifetime, exclusion/pending-erase lists, the
// stored background raster and the PDF background identity - so a warm hit
// hashes no text or LaTeX.  This test drives every mutation kind through the
// real QtDocumentController and asserts the key changes (or, for a cancelled
// gesture and a page reorder, stays the same because the painted content did).
//
// PERF-072: a region/tile render culled each stroke by walking its raw points.
// Cached PageObjectBounds now feed the cull path, so many tiles scan the page's
// points at most once.  This test renders a dense page as tiles with and
// without the bounds, asserts the counters (one page measurement for all
// tiles), and asserts byte-exact parity between each culled tile and an
// unculled paint of the same region.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QApplication>
#include <QImage>
#include <QPainter>
#include <QString>

#include "Document.h"
#include "document/SelectionClipboardCodec.h"
#include "latex/LatexEngine.h"
#include "qt/QtDocumentController.h"
#include "render/PageObjectBounds.h"
#include "render/PageRenderer.h"
#include "shell/AppManager.h"
#include "text/TextLayoutQt.h"
#include "ui/CanvasController.h"
#include "ui/CanvasWidget.h"
#include "ui/PageDefaultsQt.h"
#include "ui/SelectionMath.h"

namespace {

using cnote::Document;
using cnote::Page;
using cnote::PageLatex;
using cnote::PageText;
using cnote::Stroke;
using cnote::Vec2;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("%s  %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) {
        ++g_failures;
    }
}

cnote::render::PageRenderParams ParamsFor(const cnote::qt::QtDocumentController& controller,
    std::size_t pageIndex, float scale = 1.0f) {
    cnote::render::PageRenderParams params;
    params.scale = scale;
    params.devicePixelRatio = 1.0f;
    params.textPixelRatio = 1.0f;
    params.contentRevision = controller.DocumentRef().PageEpoch(pageIndex);
    params.transientGeneration = controller.PageTransientGeneration(pageIndex);
    return params;
}

std::uint64_t Signature(const cnote::qt::QtDocumentController& controller, std::size_t pageIndex) {
    const Document& document = controller.DocumentRef();
    if (pageIndex >= document.PageCount()) {
        return 0U;
    }
    return cnote::render::PageSurfaceSignature(document.PageAt(pageIndex), ParamsFor(controller, pageIndex));
}

// A dense page: STROKES strokes of POINTS points spread over the whole page,
// plus text and LaTeX objects, so a tile render has real candidates to cull.
constexpr int kDenseStrokes = 120;
constexpr int kDensePoints = 300;
constexpr float kDensePageWidth = 2200.0f;
constexpr float kDensePageHeight = 1500.0f;

Page MakeDensePage() {
    Page page {};
    page.width = kDensePageWidth;
    page.height = kDensePageHeight;
    page.strokes.reserve(kDenseStrokes);
    for (int strokeIndex = 0; strokeIndex < kDenseStrokes; ++strokeIndex) {
        Stroke stroke;
        stroke.style.width = 2.5f;
        stroke.points.reserve(kDensePoints);
        const float baseY = 20.0f
            + static_cast<float>(strokeIndex % 12) * (kDensePageHeight - 40.0f) / 12.0f;
        const float amplitude = 12.0f + static_cast<float>(strokeIndex % 5) * 6.0f;
        for (int point = 0; point < kDensePoints; ++point) {
            const float t = static_cast<float>(point) / static_cast<float>(kDensePoints - 1);
            stroke.points.push_back(Vec2 {
                20.0f + t * (kDensePageWidth - 40.0f),
                baseY + amplitude * std::sin(t * 6.2831853f + static_cast<float>(strokeIndex)),
            });
        }
        page.strokes.push_back(std::move(stroke));
    }
    PageText text;
    text.id = 1U;
    text.x = 60.0f;
    text.y = 60.0f;
    text.width = 300.0f;
    text.fontSize = 21.0f;
    text.content = u"dense fixture text for the cull bounds";
    page.texts.push_back(text);
    PageLatex latex;
    latex.id = 2U;
    latex.x = 1700.0f;
    latex.y = 1200.0f;
    latex.fontSize = 24.0f;
    latex.content = u"x^2 + y^2";
    page.latexes.push_back(latex);
    return page;
}

std::size_t DensePointCount(const Page& page) {
    std::size_t points = 0;
    for (const Stroke& stroke : page.strokes) {
        points += stroke.points.size();
    }
    return points;
}

void TestCullBounds() {
    std::printf("--- PERF-072: tile render cull bounds ---\n");
    Document document = Document::CreateBlank();
    document.PageAt(0) = MakeDensePage();
    document.TouchPage(0);
    const Page& page = document.PageAt(0);
    const std::size_t totalPoints = DensePointCount(page);
    Check(totalPoints == static_cast<std::size_t>(kDenseStrokes * kDensePoints),
        "dense fixture has " + std::to_string(totalPoints) + " raw stroke points");

    cnote::render::PageRenderParams params;
    params.scale = 1.0f;
    params.devicePixelRatio = 1.0f;
    params.textPixelRatio = 1.0f;
    params.contentRevision = document.PageEpoch(0);

    const int tileSize = cnote::render::PageTileSize(params);
    const QSize pageSize = cnote::render::PageSurfacePixelSize(page, params);
    std::vector<QRect> tiles;
    for (int top = 0; top < pageSize.height(); top += tileSize) {
        for (int left = 0; left < pageSize.width(); left += tileSize) {
            tiles.push_back(QRect(left, top,
                std::min(tileSize, pageSize.width() - left),
                std::min(tileSize, pageSize.height() - top)));
        }
    }
    Check(tiles.size() >= 4U, "dense page renders as " + std::to_string(tiles.size()) + " tiles");

    cnote::render::PageObjectBoundsCache cache;
    cnote::render::ResetPageObjectBoundsCounters();
    std::vector<QImage> boundsTiles;
    boundsTiles.reserve(tiles.size());
    for (const QRect& tile : tiles) {
        params.objectBounds = &cache.ForPage(document, 0, 0U);
        boundsTiles.push_back(cnote::render::RenderPageSurfaceRegionPixels(page, params, tile));
    }
    const std::size_t boundsMeasurements = cnote::render::PageObjectBoundsMeasurements();
    const std::size_t boundsPoints = cnote::render::PageObjectBoundsPointsScanned();
    std::printf(
        "WITH-BOUNDS tiles=%zu pageMeasurements=%zu strokePointsScanned=%zu (page points=%zu)\n",
        tiles.size(), boundsMeasurements, boundsPoints, totalPoints);
    Check(cache.RecomputeCount() == 1U, "one cached bounds measurement serves every tile render");
    Check(boundsMeasurements == 1U, "tile renders scan no points beyond that one measurement");
    Check(boundsPoints == totalPoints, "the one measurement walked the page's points once");

    // The same renders without caller-supplied bounds measure per tile: this is
    // the pre-PERF-072 cost (O(page points) per region render).
    cnote::render::ResetPageObjectBoundsCounters();
    cnote::render::PageRenderParams unbounded = params;
    unbounded.objectBounds = nullptr;
    std::vector<QImage> unboundedTiles;
    unboundedTiles.reserve(tiles.size());
    for (const QRect& tile : tiles) {
        unboundedTiles.push_back(cnote::render::RenderPageSurfaceRegionPixels(page, unbounded, tile));
    }
    const std::size_t unboundedPoints = cnote::render::PageObjectBoundsPointsScanned();
    std::printf("WITHOUT-BOUNDS tiles=%zu strokePointsScanned=%zu\n", tiles.size(), unboundedPoints);
    Check(cnote::render::PageObjectBoundsMeasurements() == tiles.size(),
        "an unbounded region render still measures the page (per tile)");
    Check(unboundedPoints == totalPoints * tiles.size(),
        "the unbounded path scans the page's points once per tile");

    // Exact-output parity 1: cached bounds and per-render measurement produce
    // the same tile (the cache serves the same conservative boxes).
    for (std::size_t index = 0; index < tiles.size(); ++index) {
        Check(boundsTiles[index].size() == tiles[index].size() && !boundsTiles[index].isNull(),
            "tile " + std::to_string(index) + " renders at its rect size");
        Check(boundsTiles[index] == unboundedTiles[index],
            "tile " + std::to_string(index) + " is identical with cached bounds");
    }

    // Exact-output parity 2: the cull must never skip an object that paints
    // into the tile.  Paint the page into a tile-sized image with no cullRect
    // at the same origin and compare byte for byte; any conservative-bounds
    // mistake (too small a stroke margin, an edge-touching text box) shows up
    // here as missing ink.
    for (std::size_t index = 0; index < tiles.size(); ++index) {
        QImage direct(tiles[index].size(), QImage::Format_ARGB32_Premultiplied);
        direct.fill(Qt::transparent);
        QPainter painter(&direct);
        cnote::render::PageRenderParams noCull = params;
        noCull.cullRect.reset();
        noCull.objectBounds = nullptr;
        cnote::render::PaintPage(painter, page,
            QPointF(-static_cast<qreal>(tiles[index].x()), -static_cast<qreal>(tiles[index].y())), noCull);
        painter.end();
        Check(boundsTiles[index] == direct,
            "tile " + std::to_string(index) + " cull draws exactly the unculled page region");
    }

    // Composition across tile boundaries is not asserted here: Qt anti-aliases
    // ink clipped at an image edge differently from the same ink in the larger
    // page raster (painting with no cull into the tile-sized image shows the same
    // up-to-4-LSB delta at a boundary column, independent of culling).  The
    // parity assertions above are the exact ones: the cull path draws the same
    // pixels as an unculled paint of the same region.
}

void TestWarmSurfaceHit() {
    std::printf("--- PERF-031: warm surface hit key ---\n");
    Page page = MakeDensePage();
    page.width = 400.0f;
    page.height = 300.0f;
    page.strokes.resize(20U);
    for (Stroke& stroke : page.strokes) {
        stroke.points.resize(40U);
    }
    cnote::render::PageRenderParams params;
    params.scale = 1.0f;
    params.textPixelRatio = 1.0f;
    params.contentRevision = 42U;
    cnote::render::PageSurfaceCache cache;
    cnote::render::EnsurePageSurface(cache, page, params);
    Check(cache.valid && !cache.image.isNull(), "fixture surface renders");

    const std::uint64_t signatureCalls = cnote::text::TextLayoutSignatureCalls();
    const std::uint64_t layoutMisses = cnote::text::TextLayoutCacheMisses();
    const uchar* bits = cache.image.constBits();
    cnote::render::EnsurePageSurface(cache, page, params);
    Check(cache.image.constBits() == bits, "second EnsurePageSurface reuses the cached image");
    Check(cnote::text::TextLayoutSignatureCalls() == signatureCalls,
        "a warm surface hit hashes no text (TextLayoutSignature calls unchanged)");
    Check(cnote::text::TextLayoutCacheMisses() == layoutMisses,
        "a warm surface hit lays out nothing");

    const std::uint64_t warm = cnote::render::PageSurfaceSignature(page, params);
    cnote::render::PageRenderParams epochBumped = params;
    epochBumped.contentRevision += 1U;
    Check(cnote::render::PageSurfaceSignature(page, epochBumped) != warm,
        "a committed page epoch changes the key");
    cnote::render::PageRenderParams transientBumped = params;
    transientBumped.transientGeneration = 9U;
    Check(cnote::render::PageSurfaceSignature(page, transientBumped) != warm,
        "an in-place transient generation changes the key");
    cnote::render::PageRenderParams dashChanged = params;
    dashChanged.dashGap += 0.5f;
    Check(cnote::render::PageSurfaceSignature(page, dashChanged) != warm,
        "a render setting changes the key");
    cnote::render::PageRenderParams excluded = params;
    excluded.excluded.texts.push_back(0U);
    Check(cnote::render::PageSurfaceSignature(page, excluded) != warm,
        "an exclusion changes the key");
    cnote::render::PageRenderParams pending = params;
    pending.pendingErase.strokes.push_back(0U);
    Check(cnote::render::PageSurfaceSignature(page, pending) != warm,
        "a pending-erase mark changes the key");
    Page detached = page;
    detached.rotationDegrees = 90.0f;
    Check(cnote::render::PageSurfaceSignature(detached, params) != warm,
        "page rotation changes the key");
}

void TestMutationInvalidation() {
    std::printf("--- PERF-031: every mutation kind invalidates ---\n");
    cnote::AppManager manager;
    cnote::qt::QtDocumentController controller(manager);
    controller.NewBlankDocument();
    Document& document = controller.Session()->document;
    Page& page = document.PageAt(0);

    std::uint64_t before = Signature(controller, 0);
    const auto expectChanged = [&](const char* what) {
        const std::uint64_t after = Signature(controller, 0);
        Check(after != before, std::string(what) + " invalidates the page surface key");
        before = after;
    };

    // Stroke commit.
    controller.BeginStroke(0, { 40.0f, 40.0f }, cnote::StrokeSampling {}, std::nullopt);
    controller.ExtendStroke({ 120.0f, 80.0f }, std::nullopt);
    controller.EndStroke();
    expectChanged("stroke commit");

    // Text create / update / remove.
    const std::size_t textIndex = controller.AddTextObject(0, { 40.0f, 140.0f }, 20.0f, 160.0f);
    cnote::PageText edited = *controller.EditingTextObject();
    edited.content = u"hello";
    controller.CommitTextEdit(edited);
    expectChanged("text create");
    Check(controller.BeginTextEdit(0, textIndex), "text edit begins");
    edited = *controller.EditingTextObject();
    edited.content = u"hello world";
    controller.CommitTextEdit(edited);
    expectChanged("text update");
    Check(controller.BeginTextEdit(0, textIndex), "text edit begins for removal");
    cnote::PageText empty = *controller.EditingTextObject();
    empty.content.clear();
    controller.CommitTextEdit(empty);
    Check(page.texts.empty(), "empty text commit removes the object");
    expectChanged("text remove");

    // LaTeX create / update / remove.
    const std::size_t latexIndex = controller.AddLatexObject(0, { 300.0f, 60.0f }, 20.0f);
    controller.CommitLatexEdit(QStringLiteral("x^2"));
    expectChanged("LaTeX create");
    Check(controller.BeginLatexEdit(0, latexIndex), "LaTeX edit begins");
    controller.CommitLatexEdit(QStringLiteral("y^3"));
    expectChanged("LaTeX update");
    Check(controller.BeginLatexEdit(0, latexIndex), "LaTeX edit begins for removal");
    controller.CommitLatexEdit(QString {});
    Check(page.latexes.empty(), "empty LaTeX commit removes the object");
    expectChanged("LaTeX remove");

    // In-place gesture mutations: the transient generation is the only key that
    // changes until the gesture commits.
    cnote::ui::PageSelection selection;
    selection.strokes = { 0U };
    controller.SelectObjects(0, selection);
    controller.BeginPageGesture(0);
    const std::uint64_t preMove = Signature(controller, 0);
    controller.MoveSelectionBy(0, { 12.0f, 6.0f });
    Check(Signature(controller, 0) != preMove, "in-place move invalidates the page surface key");
    controller.CommitPageGesture();
    expectChanged("move commit");

    controller.BeginPageGesture(0);
    cnote::ui::SelectionTransform transform;
    transform.from = cnote::ui::SelectionBounds { 52.0f, 40.0f, 132.0f, 86.0f, true };
    transform.to = cnote::ui::SelectionBounds { 40.0f, 40.0f, 140.0f, 86.0f, true };
    const std::uint64_t preTransform = Signature(controller, 0);
    controller.TransformSelection(0, transform);
    Check(Signature(controller, 0) != preTransform,
        "in-place transform invalidates the page surface key");
    controller.CommitPageGesture();
    expectChanged("transform commit");

    controller.BeginPageGesture(0);
    const std::uint64_t preClone = Signature(controller, 0);
    Check(controller.CloneSelection(0), "selection clone inserts objects");
    Check(Signature(controller, 0) != preClone, "in-place clone invalidates the page surface key");
    controller.CommitPageGesture();
    expectChanged("clone commit");
    Check(page.strokes.size() == 2U, "clone left two strokes");

    // Recolor goes through a gesture and commits as one transaction.
    Check(controller.RecolorSelection(0xFF3366CCU), "recolor mutates the selection");
    expectChanged("recolor commit");

    // Cancel restores the committed content in place without an epoch bump, so
    // it must still change the key: another view may be holding mid-drag pixels.
    const std::uint64_t beforeCancel = Signature(controller, 0);
    controller.BeginPageGesture(0);
    controller.MoveSelectionBy(0, { 30.0f, 0.0f });
    Check(Signature(controller, 0) != beforeCancel, "gesture move changes the key");
    controller.CancelPageGesture();
    Check(Signature(controller, 0) != beforeCancel,
        "cancelled gesture invalidates the key (the page was restored in place)");
    before = Signature(controller, 0);

    // Erase and selection delete.
    controller.CommitErase({ cnote::ui::ObjectRef { 0U, cnote::ui::ObjectKind::Stroke, 0U } });
    Check(page.strokes.size() == 1U, "erase removed one stroke");
    expectChanged("erase commit");
    selection = cnote::ui::PageSelection {};
    selection.strokes = { 0U };
    controller.SelectObjects(0, selection);
    Check(controller.RemoveSelection(), "selection delete removes the object");
    Check(page.strokes.empty(), "selection delete removed the stroke");
    expectChanged("selection delete");

    // Paste inserts objects and selects them.
    cnote::SelectionClipboardData payload;
    Stroke pastedStroke;
    pastedStroke.points = { { 0.0f, 0.0f }, { 20.0f, 10.0f } };
    payload.strokes.push_back(pastedStroke);
    payload.minX = 0.0f;
    payload.minY = 0.0f;
    payload.maxX = 20.0f;
    payload.maxY = 10.0f;
    Check(controller.PastePayload(0, { 200.0f, 200.0f }, payload), "paste inserts a stroke");
    expectChanged("paste");
    Check(controller.RecolorSelection(0xFF00FF00U), "pasted selection recolors");
    expectChanged("recolor pasted object");

    // Undo and redo of an object delta.
    Check(controller.Undo(), "undo applies");
    expectChanged("undo");
    Check(controller.Redo(), "redo applies");
    expectChanged("redo");

    // Page operations: inserted pages get fresh epochs, removing them leaves
    // survivors' keys, and a reorder moves pages with their epochs.
    cnote::ui::NewPageDraft draft;
    Check(controller.InsertPages(1, 2, draft) == 1U, "two pages inserted");
    Check(document.PageCount() == 3U, "document has three pages");
    Check(Signature(controller, 0) == before, "page insert leaves the untouched page's key");
    const std::uint64_t pageOne = Signature(controller, 1);
    const std::uint64_t pageTwo = Signature(controller, 2);
    Check(pageOne != 0U && pageTwo != 0U && pageOne != pageTwo,
        "inserted pages have distinct epoch keys");
    Check(controller.MovePages({ 2U }, 0U).has_value(), "page reorder applies");
    Check(Signature(controller, 0) == pageTwo && Signature(controller, 1) == before
            && Signature(controller, 2) == pageOne,
        "pages carry their epoch keys through a reorder");
    Check(controller.RemovePages({ 1U, 2U }), "pages removed");
    Check(document.PageCount() == 1U && Signature(controller, 0) == pageTwo,
        "page removal leaves the survivor's key");
    before = Signature(controller, 0);

    Check(controller.RotatePage(0, 1), "page rotates");
    expectChanged("page rotation");

    cnote::ui::NewPageDraft applied;
    applied.width = 800.0f;
    applied.height = 600.0f;
    applied.backgroundColor = 0xFF112233U;
    controller.ApplyNewPageDraft(applied, cnote::ui::NewPageApplyScope::AllPages);
    Check(document.PageAt(0).width == 800.0f && document.PageAt(0).height == 600.0f,
        "page settings apply to the current page");
    expectChanged("page settings apply");

    // A gesture on one page must not invalidate another page's key, and
    // cancelling it restores that page's key as well.
    Check(controller.InsertPages(1, 1, draft) == 1U, "second page for isolation probe");
    controller.BeginStroke(1, { 20.0f, 20.0f }, cnote::StrokeSampling {}, std::nullopt);
    controller.ExtendStroke({ 80.0f, 60.0f }, std::nullopt);
    controller.EndStroke();
    const std::uint64_t page0Key = Signature(controller, 0);
    const std::uint64_t page1Key = Signature(controller, 1);
    cnote::ui::PageSelection pageOneSelection;
    pageOneSelection.strokes = { 0U };
    controller.SelectObjects(1, pageOneSelection);
    controller.BeginPageGesture(1);
    controller.MoveSelectionBy(1, { 5.0f, 5.0f });
    Check(Signature(controller, 0) == page0Key,
        "an in-place gesture on page 1 leaves page 0's key");
    Check(Signature(controller, 1) != page1Key, "the gesture page's key follows its transient generation");
    controller.CancelPageGesture();
    Check(Signature(controller, 1) != page1Key,
        "cancelling invalidates the gesture page's key (restored in place)");
    Check(Signature(controller, 0) == page0Key, "cancelling leaves the other page's key");
}

// Two windows share one ProjectSession.  An in-place gesture in view A mutates
// the page without an epoch bump; view B must not keep a mid-gesture image
// cached after A cancels (the restore is also epoch-less).  The per-page
// transient revision therefore lives in the session, keyed by page epoch.
void TestTwoViewTransientIsolation() {
    std::printf("--- PERF-031: session-owned revision across views ---\n");
    cnote::AppManager manager;
    cnote::qt::QtDocumentController viewA(manager);
    viewA.NewBlankDocument();
    cnote::qt::QtDocumentController viewB(manager);
    viewB.AttachSession(viewA.Session());

    Document& document = viewA.Session()->document;
    Page& page = document.PageAt(0);
    page.strokes.clear();
    Stroke stroke;
    stroke.style.width = 3.0f;
    stroke.points = { { 100.0f, 100.0f }, { 200.0f, 100.0f } };
    page.strokes.push_back(stroke);
    document.TouchPage(0);

    cnote::render::PageSurfaceCache committedCache;
    cnote::render::EnsurePageSurface(committedCache, page, ParamsFor(viewB, 0));
    const QImage committed = committedCache.image;
    Check(!committed.isNull(), "view B renders the committed page");

    cnote::ui::PageSelection selection;
    selection.strokes = { 0U };
    viewA.SelectObjects(0, selection);
    viewA.BeginPageGesture(0);
    viewA.MoveSelectionBy(0, { 0.0f, 150.0f });
    Check(std::abs(viewA.DocumentRef().PageAt(0).strokes[0].points[0].y - 250.0f) < 0.01f,
        "the gesture moved the stroke in place");
    Check(viewB.PageTransientGeneration(0) != 0U,
        "view B sees the in-place revision through the shared session");
    Check(viewB.PageTransientGeneration(0) == viewA.PageTransientGeneration(0),
        "both views read the same per-page revision");

    // View B's surface entry for this page was evicted (or is at another
    // scale) while A drags: it starts cold and caches the mid-drag pixels.
    cnote::render::PageSurfaceCache midDragCache;
    cnote::render::EnsurePageSurface(midDragCache, page, ParamsFor(viewB, 0));
    const QImage midDrag = midDragCache.image;
    Check(midDrag != committed, "a cold view renders the mid-drag page");

    viewA.CancelPageGesture();
    Check(std::abs(viewA.DocumentRef().PageAt(0).strokes[0].points[0].y - 100.0f) < 0.01f,
        "cancel restored the stroke in place");
    cnote::render::EnsurePageSurface(midDragCache, page, ParamsFor(viewB, 0));
    Check(midDragCache.image == committed,
        "view B re-renders the restored page after the cancel, not its mid-drag cache");

    // The bounds cache (keyed on the session-wide counter) sees the restored
    // geometry through view B's own controller.
    cnote::ui::CanvasWidget canvasB(viewB);
    canvasB.resize(1400, 1400);
    canvasB.SetEraseBrushSize(3.0f);
    const auto hitsStroke = [](const std::vector<cnote::ui::ObjectRef>& targets) {
        return std::any_of(targets.begin(), targets.end(), [](const cnote::ui::ObjectRef& target) {
            return target.kind == cnote::ui::ObjectKind::Stroke && target.objectIndex == 0U;
        });
    };
    Check(hitsStroke(canvasB.EraseTargetsAt(0, { 90.0f, 100.0f }, { 160.0f, 100.0f })),
        "view B's bounds-based erase hits the restored stroke");
    Check(!hitsStroke(canvasB.EraseTargetsAt(0, { 90.0f, 250.0f }, { 160.0f, 250.0f })),
        "view B's bounds-based erase misses the vacated drag position");

    // An abort driven by a commit on another page: starting a text edit on
    // page 1 aborts the page-0 drag; B must drop its mid-drag page-0 cache.
    cnote::ui::NewPageDraft draft;
    Check(viewA.InsertPages(1, 1, draft) == 1U, "second page inserted");
    cnote::render::PageSurfaceCache page0BeforeAbort;
    cnote::render::EnsurePageSurface(page0BeforeAbort, viewB.DocumentRef().PageAt(0),
        ParamsFor(viewB, 0));
    const QImage page0Committed = page0BeforeAbort.image;
    viewA.SelectObjects(0, selection);
    viewA.BeginPageGesture(0);
    viewA.MoveSelectionBy(0, { 0.0f, 150.0f });
    cnote::render::PageSurfaceCache page0MidAbort;
    cnote::render::EnsurePageSurface(page0MidAbort, viewB.DocumentRef().PageAt(0),
        ParamsFor(viewB, 0));
    Check(page0MidAbort.image != page0Committed, "view B renders the mid-drag page before the abort");
    static_cast<void>(viewA.AddTextObject(1, { 20.0f, 20.0f }, 18.0f, 120.0f));
    viewA.CancelTextEdit();
    Check(std::abs(viewA.DocumentRef().PageAt(0).strokes[0].points[0].y - 100.0f) < 0.01f,
        "the edit on page 1 aborted the page-0 drag and restored it");
    cnote::render::EnsurePageSurface(page0MidAbort, viewB.DocumentRef().PageAt(0),
        ParamsFor(viewB, 0));
    Check(page0MidAbort.image == page0Committed,
        "view B re-renders the restored page after the edit-driven abort");
}

void TestEngineGenerationKey() {
    std::printf("--- PERF-031: LaTeX engine lifetime is part of the key ---\n");
    Page page = MakeDensePage();
    page.width = 400.0f;
    page.height = 300.0f;
    page.strokes.clear();
    cnote::render::PageRenderParams params;
    params.contentRevision = 3U;
    const std::uint64_t before = cnote::render::PageSurfaceSignature(page, params);
    cnote::latex::Shutdown();
    const std::uint64_t afterShutdown = cnote::render::PageSurfaceSignature(page, params);
    Check(afterShutdown != before, "a LaTeX engine Shutdown changes the key");
    Check(cnote::latex::Initialize(std::filesystem::path(CNOTE_LATEX_RES_ROOT)),
        "LaTeX engine re-initializes");
    Check(cnote::render::PageSurfaceSignature(page, params) != afterShutdown,
        "a LaTeX engine re-initialize changes the key");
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
        std::fprintf(stderr, "page surface key: QApplication did not initialize within 30 s\n");
        std::fflush(stderr);
        std::_Exit(7);
    });
    watchdog.detach();

    QApplication app(argc, argv);
    appReady.store(true);

    if (!cnote::latex::Initialize(std::filesystem::path(CNOTE_LATEX_RES_ROOT))) {
        std::printf("FAIL  LaTeX engine initialization\n");
        return 1;
    }

    TestCullBounds();
    TestWarmSurfaceHit();
    TestMutationInvalidation();
    TestTwoViewTransientIsolation();
    TestEngineGenerationKey();

    cnote::latex::Shutdown();
    std::printf(g_failures == 0 ? "ALL PAGE SURFACE KEY CHECKS PASSED\n"
                                : "%d PAGE SURFACE KEY CHECK(S) FAILED\n",
        g_failures);
    return g_failures == 0 ? 0 : 1;
}
