#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <QElapsedTimer>
#include <QCursor>
#include <QPointF>
#include <QRectF>
#include <QRegion>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "cnote_ui_export.h"
#include "Document.h"
#include "latex/LatexCompletion.h"
#include "latex/LatexEngine.h"
#include "render/PageRenderer.h"
#include "settings/SettingsStoreQt.h"
#include "render/PageObjectBounds.h"
#include "ui/SelectionGeometry.h"
#include "ui/CanvasController.h"
#include "ui/PageRenderQueue.h"
#include "ui/EraserTrail.h"
#include "ui/InteractionRouter.h"
#include "ui/InlineMathTextEdit.h"
#include "ui/PrecisionInputSink.h"
#include "selection/StrokeSmoothing.h"
#include "ui/SelectionMath.h"

class QListView;
class QPlainTextEdit;
class QStringListModel;
class QTextCharFormat;
class QTextEdit;
class QTimer;

namespace cnote::ui {

// One page's placement in widget (logical) coordinates.  Document coordinates
// stay page units; `scale` converts page units to logical pixels.
struct CanvasPageView {
    std::size_t pageIndex = 0;
    QRectF rect {};
    float scale = 1.0f;
    bool valid = false;
};

// QWidget canvas for the Qt migration (plan steps 3.1/3.2/3.3, 5.5/5.6).
//
// Owns per-view viewport state, transient interaction state, the raster caches
// derived from them, and the overlaid editors (QTextEdit for styled notes,
// QPlainTextEdit plus a QListView completion popup for LaTeX source).  It is
// only a view: committed objects come from render::PageRenderer, text layout
// from text::TextLayoutQt, edit decisions from text::TextEditingQt and every
// document mutation goes through CanvasController.
class CNOTE_UI_EXPORT CanvasWidget : public QWidget, public EditContentSource, public InteractionHost, public PrecisionInputSink {
    Q_OBJECT

public:
    static constexpr float kMinZoom = 0.35f;
    static constexpr float kMaxZoom = 4.0f;
    static constexpr float kWheelZoomInFactor = 1.1f;
    static constexpr float kWheelZoomOutFactor = 0.9f;
    static constexpr int kPageGap = 26;
    static constexpr int kTopInset = 40;
    static constexpr int kZoomReferenceInset = 120;
    static constexpr int kWheelScrollLines = 3;
    static constexpr int kWheelScrollUnitPixels = 18;
    static constexpr int kZoomSessionDelayMs = 100;
    static constexpr int kTextEditorMinWidth = 360;

    explicit CanvasWidget(CanvasController& controller, QWidget* parent = nullptr);
    ~CanvasWidget() override;

    // --- view state -------------------------------------------------------
    [[nodiscard]] float Zoom() const { return zoom_; }
    void SetZoom(float zoom, std::optional<QPointF> anchor = std::nullopt);
    void ZoomBySteps(int steps, const QPointF& anchor);
    // Reference fit: zoom 1.0 makes the widest page fit the canvas minus the
    // zoom reference inset (App::ApplyZoomPreset of its fit preset).
    void FitToWindow();
    void ResetView();

    void PanBy(const QPointF& delta);
    void CenterOnPage(std::size_t pageIndex);

    // --- geometry ---------------------------------------------------------
    [[nodiscard]] std::vector<CanvasPageView> CalculatePageViews() const;
    [[nodiscard]] CanvasPageView CalculatePageView(std::size_t pageIndex) const;
    [[nodiscard]] std::optional<CanvasPageView> HitTestPageView(const QPointF& logical) const;
    [[nodiscard]] Vec2 ScreenToPage(const CanvasPageView& view, const QPointF& logical, bool clampToPage) const;
    [[nodiscard]] QPointF PageToScreen(std::size_t pageIndex, Vec2 point) const;

    // --- document changes -------------------------------------------------
    void NotifyDocumentChanged();
    // The controller finished extracting a page's PDF text in the background:
    // the hover cursor re-probes (an I-beam may now apply).
    void NotifyPdfTextReady();
    // Non-empty while the shell opens a document in the background: the
    // canvas paints only its backdrop and this label, never the pages of the
    // document being replaced.
    void SetLoadingLabel(const QString& label);
    [[nodiscard]] const QString& LoadingLabel() const { return loadingLabel_; }
    void SetPdfBackgroundProvider(render::PdfBackgroundProvider* provider);
    // Dark pages display colours (null: pages paint their stored colours).
    // Re-renders every page; the document is untouched.
    void SetDarkPages(std::shared_ptr<const render::DarkPages> darkPages);
    [[nodiscard]] const std::shared_ptr<const render::DarkPages>& DarkPages() const { return darkPages_; }

    // --- background rendering --------------------------------------------
    // With background rendering on, page rasters (full surfaces, tiles and
    // tiled pages' backdrops) render on a worker thread from a copy of the
    // page; the canvas paints what it has (other scales, the previous content,
    // or a blank page) until they arrive, so panning and zooming never wait
    // for a raster.  Providers that cannot render off the GUI thread still
    // render inline.  Off by default:
    // a canvas outside the application window renders synchronously.  Turning
    // it off waits for the job in flight.
    void SetBackgroundRendering(bool enabled);
    [[nodiscard]] bool BackgroundRendering() const { return renderQueue_ != nullptr; }
    // Waits for every queued render and applies the results (headless
    // captures and tests that need the finished frame).
    void FinishPendingRenders();
    // Renders queued or running for this canvas.
    [[nodiscard]] std::size_t PendingRenderCount() const { return pendingRenders_.size(); }

    // --- interaction (plan step 5.1: PointerSample-shaped entry points) ----
    // The widget is only a host for the router: it converts Qt events into
    // PointerSample/WheelSample, owns the viewport and transient state, and
    // performs the effects (geometry, caches, model mutation through the
    // controller).  The state machine itself lives in ui::InteractionRouter.
    void HandlePointerPress(const PointerSample& sample);
    void HandlePointerMove(const PointerSample& sample);
    void HandlePointerRelease(const PointerSample& sample);
    void HandlePointerCancel(CancelReason reason);
    // Sets the tool and shows its cursor: only the canvas can build the
    // configured drawing cursor (settings + device pixel ratio), so the cursor
    // call belongs here rather than in the router (MessageLoop.cpp:669-678
    // re-derived it per WM_SETCURSOR in the reference).
    void SetTool(Tool tool);
    void SetSelectionMode(SelectionMode mode) { router_->SetSelectionMode(mode); }
    void SetInteractionModifiers(InteractionModifiers modifiers) { router_->SetModifiers(modifiers); }
    [[nodiscard]] InteractionRouter& Router() { return *router_; }
    [[nodiscard]] InteractionKind ActiveInteraction() const { return router_ != nullptr ? router_->ActiveInteraction() : InteractionKind::None; }

    // --- cursor ---------------------------------------------------------
    // Draw-cursor appearance from the application settings (draw_cursor_kind /
    // draw_cursor_size, App::DrawCursorForCurrentSize).  Dot draws the reference
    // disc of this logical diameter, filled with the active palette colour
    // (argbColor), in the widget's device pixels; PrecisionCrosshair uses the
    // system crosshair.  The canvas rebuilds the pixmap whenever the setting,
    // its colour or its device pixel ratio changes and re-applies it while the
    // drawing tool is active.
    void SetDrawCursorSettings(settings::DrawCursorKind kind, float logicalPixels, std::uint32_t argbColor);
    // Eraser brush size from the application settings (eraseBrushSize,
    // App::EraserRadiusPixels App.cpp:7426-7428).  It sizes both the round
    // erase cursor and the erase hit-test radius.
    void SetEraseBrushSize(float brushSize);
    // The ARGB painted around the pages (settings canvas_backdrop,
    // ui::CanvasBackdropFill).  Anything short of opaque lets the window's
    // backdrop (ui::ApplyWindowBackdrop) show through it.
    void SetBackdropFill(std::uint32_t argb);
    [[nodiscard]] std::uint32_t BackdropFill() const { return backdropFill_; }
    // Builds the sample the Qt event handlers feed to the router.
    [[nodiscard]] PointerSample SampleFromEvent(const QMouseEvent& event);

    // ui::InteractionHost ---------------------------------------------------
    [[nodiscard]] std::optional<PageHit> HitTestPage(const QPointF& logical) const override;
    [[nodiscard]] Vec2 ScreenToPage(const QPointF& logical, bool clampToPage) const override;
    [[nodiscard]] Vec2 ScreenToPageOnPage(std::size_t pageIndex, const QPointF& logical, bool clampToPage) const override;
    [[nodiscard]] bool IsPointInCanvas(const QPointF& logical) const override;
    [[nodiscard]] bool HasSelection() const override;
    [[nodiscard]] bool CursorInteractsWithSelection(const QPointF& logical) const override;
    [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> HitTestText(const QPointF& logical) const override;
    [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> HitTestLatex(const QPointF& logical) const override;
    [[nodiscard]] std::optional<std::size_t> PageWithPdfTextAt(const QPointF& logical) const override;
    [[nodiscard]] std::optional<SelectionHit> HitTestSelectionObject(const QPointF& logical, std::size_t pageIndex) const override;
    [[nodiscard]] std::optional<TransformRequest> HitTestSelectionHandle(const QPointF& logical) const override;
    [[nodiscard]] std::vector<ObjectRef> EraseTargetsAt(std::size_t pageIndex, Vec2 start, Vec2 end) const override;
    [[nodiscard]] std::vector<ObjectRef> ScratchOutTargets(std::size_t pageIndex, const ScratchOut& scratch) const override;
    void ZoomByWheelSteps(int steps, const QPointF& anchor) override;
    void ScrollBy(const QPointF& logicalDelta) override;
    // Cursor the interaction asks for.  CursorKind::Draw shows the configured
    // drawing cursor (dot or precision crosshair, see SetDrawCursorSettings);
    // CursorKind::Arrow restores the plain default arrow.
    void SetCursor(CursorKind cursor) override;
    void InvalidateCanvas() override;
    void SetPointerCapture(bool captured) override;
    void BeginStroke(std::size_t pageIndex, Vec2 pagePoint, bool dotted, StrokeSampling sampling,
        std::optional<float> pressure) override;
    void SetStrokeDotted(bool dotted) override;
    void AppendStrokePoint(Vec2 pagePoint, bool dotted, std::optional<float> pressure) override;
    void ReplaceStrokePoints(const std::vector<Vec2>& points, bool dotted) override;
    void CommitStroke() override;
    void DiscardStroke() override;
    void ClearSelection() override;
    void UpdateSelectionOverlay(const QPointF& anchor, const QPointF& current, bool lasso, const std::vector<QPointF>& lassoPoints) override;
    void UpdateSelectionOverlayProgress(const QPointF& anchor, const QPointF& current, bool lasso) override;
    void AppendSelectionLassoPoint(const QPointF& point) override;
    void CancelSelectionOverlay() override;
    void CommitSelection(const QPointF& anchor, const QPointF& current, bool lasso, bool boxOverride, bool click,
        bool additive) override;
    void AddObjectToSelection(ObjectRef object) override;
    void ToggleObjectInSelection(ObjectRef object) override;
    void BeginMoveSelection(std::size_t pageIndex) override;
    void BeginCloneMoveSelection(std::size_t pageIndex) override;
    void UpdateMoveSelection(const QPointF& logicalDelta) override;
    void CommitMoveSelection() override;
    void CancelMoveSelection() override;
    bool BeginTransform(const TransformRequest& request) override;
    void UpdateTransform(const QPointF& logical, Qt::KeyboardModifiers modifiers) override;
    void CommitTransform() override;
    void CancelTransform() override;
    void UpdatePendingErase(const std::vector<ObjectRef>& added,
        const std::vector<ObjectRef>& removed) override;
    void CommitErase(const std::vector<ObjectRef>& pending) override;
    void CommitScratchOut(const std::vector<ObjectRef>& targets) override;
    void BeginTextEdit(std::size_t pageIndex, std::size_t textIndex) override;
    void CreateTextAt(std::size_t pageIndex, Vec2 pagePoint, float width) override;
    void UpdateTextCreatePreview(std::optional<TextBoxPreview> preview) override;
    void BeginLatexEdit(std::size_t pageIndex, std::size_t latexIndex) override;
    void CreateLatexAt(std::size_t pageIndex, Vec2 pagePoint) override;

    // ui::PrecisionInputSink -------------------------------------------------
    [[nodiscard]] PrecisionInputRoute RoutePrecisionInput(const QPoint& globalPosition) const override;
    void BeginPrecisionGesture() override;
    void ZoomAtAnchor(qreal cumulativeScale, const QPoint& globalAnchor) override;
    void PanBy(qreal deltaX, qreal deltaY) override;
    void EndPrecisionGesture() override;

    // --- programmatic stroke path (used by tests/harness) -----------------
    void BeginStrokeAt(const QPointF& logical);
    bool ExtendStrokeTo(const QPointF& logical);
    void EndStroke();
    void CancelStroke();

    // --- editing overlay --------------------------------------------------
    // Begins editing the topmost text or LaTeX object under `logical`; when no
    // object is hit, nothing happens (the click starts a stroke instead).
    bool BeginEditAt(const QPointF& logical);
    // Shows the overlay for an edit the controller already started (e.g. a new
    // object created from a shell command), or hides it when none is active.
    void SyncEditOverlay();
    // Commits (Ctrl+Enter, Escape) or cancels the active edit.
    void CommitActiveEdit();
    void CancelActiveEdit();
    // The keyboard commit (Escape, Ctrl+Enter): commits and selects the object.
    void CommitActiveEditFromKeyboard();
    [[nodiscard]] bool EditOverlayActive() const;

    [[nodiscard]] QTextEdit* TextEditor() const { return textEditor_; }
    // Page-to-screen scale the live text editor was seeded with (the page
    // view's zoom at overlay open); the shell converts between the model's
    // page-unit font sizes and the editor's point sizes with it.
    [[nodiscard]] float TextEditScale() const { return textEditScale_; }
    [[nodiscard]] QPlainTextEdit* LatexEditor() const { return latexEditor_; }
    // The widest a text typed or pasted on `pageIndex` grows to before it
    // wraps (page units), for the canvas as it is now: text::MaxAutoTextWidth.
    [[nodiscard]] float MaxAutoTextWidth(std::size_t pageIndex) const;
    // Aligns the text under edit (the whole object, as the model stores it).
    void SetTextEditAlignment(TextAlignment alignment);
    // Applies a character-format modifier to the live text editor (updating
    // the object default and block format when the editor is empty).
    void ApplyTextFormat(const QTextCharFormat& modifier);
    // Applies a style to the text overlay's current selection.
    void ApplyTextFormatToSelection(const PageTextStyle& style);

    void SetLatexSource(const QString& source, int cursorPosition);
    [[nodiscard]] QString LatexSource() const;
    [[nodiscard]] bool LatexPopupVisible() const;
    [[nodiscard]] QStringList LatexPopupItems() const;
    [[nodiscard]] int LatexPopupRow() const;
    void SetLatexPopupRow(int row);
    void RefreshLatexPopup();
    bool AcceptLatexSuggestion();

    // ui::EditContentSource (overlay content for manager-driven commits).
    [[nodiscard]] PageText CaptureEditedText() const override;
    [[nodiscard]] QString CaptureEditedLatexSource() const override;

    // Diagnostics used by the gate harness/timings.
    // Page-surface re-renders (a signature change) and scale/DPR cache misses.
    [[nodiscard]] std::uint64_t SurfaceRenderCount() const { return surfaceRenders_; }
    // Region re-renders written into cached rasters by an erase, edit or
    // move/transform commit instead of re-rendering the page.
    [[nodiscard]] std::uint64_t SurfacePatchCount() const { return surfacePatches_; }
    // How many times the erase/scratch bounds cache has measured a page; one
    // per page epoch, not per pointer sample (diag for the bounds work).
    [[nodiscard]] std::size_t ObjectBoundsRecomputeCount() const {
        return objectBoundsCache_.RecomputeCount();
    }
    // How many times the selected objects' outlines were measured.  Damage,
    // handle hover and paint share one cache entry, so a static selection is
    // measured once and a move/transform sample at most once.
    [[nodiscard]] std::size_t SelectionGeometryRecomputeCount() const {
        return selectionGeometryCache_.RecomputeCount();
    }
    // Exact object tests a lasso release performed; objects whose cached
    // bounds do not touch the lasso are rejected before this count.
    [[nodiscard]] std::size_t LassoObjectTestCount() const { return lassoObjectTests_; }
    [[nodiscard]] float ViewportPanX() const { return panX_; }
    [[nodiscard]] float ViewportPanY() const { return panY_; }
    [[nodiscard]] float ZoomReferenceWidth() const { return ZoomReferenceCanvasWidth(); }
    [[nodiscard]] std::uint64_t SurfaceScaleMissCount() const { return surfaceScaleMisses_; }
    [[nodiscard]] std::size_t CachedSurfaceCount() const;
    // Byte accounting for the page-surface cache: current aggregate, the peak
    // observed (the raster budget evidence), how many entries are tiles, and
    // how many raster bytes the most recent paint rendered (the per-paint
    // budget that spreads zoom-settle replacements across frames).
    [[nodiscard]] std::size_t CachedSurfaceBytes() const;
    [[nodiscard]] std::size_t PeakSurfaceBytes() const { return peakSurfaceBytes_; }
    [[nodiscard]] std::size_t CachedTileCount() const;
    [[nodiscard]] std::size_t LastPaintSurfaceBytes() const { return lastPaintSurfaceBytes_; }
    [[nodiscard]] std::size_t PeakPaintSurfaceBytes() const { return peakPaintSurfaceBytes_; }
    [[nodiscard]] std::size_t LastPaintPageCount() const { return lastPaintPageCount_; }
    // Logical-pixel area of the last repaint region queued by the
    // transient-state path (diagnostics for the dirty-rect work: full-widget
    // repaints report the window area).
    [[nodiscard]] std::uint64_t LastTransientRepaintArea() const { return lastTransientRepaintArea_; }
    // PDF-text work diagnostics: full character-box scans performed
    // by the cursor probe, and nearest-box resolutions performed by drag
    // samples (the anchor once per drag, the moving endpoint once per move).
    [[nodiscard]] std::uint64_t PdfTextProbeScanCount() const { return pdfTextProbeScans_; }
    [[nodiscard]] std::uint64_t PdfTextNearestScanCount() const { return pdfTextNearestScans_; }
    // The actual QPaintEvent region of the most recent paint: the check that a
    // narrowed request reached the widget, not only the dirty-rect arithmetic.
    [[nodiscard]] QRegion LastPaintRegion() const { return lastPaintRegion_; }
    // Number of display-cadence frames the wheel chase has presented, and the
    // nominal display period behind that clock, for the cadence tests.
    [[nodiscard]] std::uint64_t SmoothScrollFrameCount() const { return smoothScrollFrameCount_; }
    [[nodiscard]] int SmoothScrollDisplayPeriodMs() const;
    // Page-layout cache diagnostics: how many times the cached
    // document-space placement was rebuilt, and how many layout entries view
    // lookups have touched (derived views + binary-search probes + rebuilt
    // pages).  After a warm layout, a pointer sample or a paint touches a
    // logarithmic handful of entries, independent of the page count.
    [[nodiscard]] std::uint64_t PageLayoutBuildCount() const { return pageLayoutBuilds_; }
    [[nodiscard]] std::uint64_t PageLayoutWorkCount() const { return pageLayoutWork_; }
    // Overlay work diagnostics: how many times the live LaTeX source was
    // parsed (source/style changes, not paints) and how many times overlay
    // mask/geometry placement ran (geometry changes and content edits, not
    // paints).
    [[nodiscard]] std::uint64_t LatexPreviewParseCount() const { return latexPreviewParses_; }
    [[nodiscard]] std::uint64_t OverlayPlacementCount() const { return overlayPlacements_; }
    [[nodiscard]] std::uint64_t LatexPopupRefreshCount() const { return latexPopupRefreshes_; }
    // Erase-preview diagnostics: the marked object count, the retained fade
    // patch (tile count and bytes), and how many tiles / device pixels the
    // patch has rendered (a diff-based update renders only the changed
    // objects' regions, not the growing union).
    [[nodiscard]] std::size_t PendingEraseObjectCount() const;
    [[nodiscard]] std::size_t PendingEraseTileCount() const;
    [[nodiscard]] std::size_t PendingEraseTileBytes() const;
    [[nodiscard]] std::uint64_t PendingEraseRenderCount() const { return erasePatchRenders_; }
    [[nodiscard]] std::uint64_t PendingEraseRenderArea() const { return erasePatchRenderArea_; }
    // Live-ink diagnostics: how many centerline points the last paint had to
    // submit for the pending stroke (the incremental batch plus the
    // provisional tail; the whole smoothed path when the layer does not
    // apply), and how many bytes the live layer has copied while growing and
    // how many growths it performed (live-ink growth evidence).
    [[nodiscard]] std::uint64_t LastLiveStrokePaintPointCount() const {
        return lastLiveStrokePaintPoints_;
    }
    [[nodiscard]] std::uint64_t LiveStrokeLayerCopyBytes() const { return strokeLayerCopyBytes_; }
    [[nodiscard]] std::uint64_t LiveStrokeLayerGrowthCount() const { return strokeLayerGrowths_; }
    [[nodiscard]] std::size_t LiveStrokeLayerBytes() const {
        return static_cast<std::size_t>(strokeLayer_.image.sizeInBytes());
    }
    [[nodiscard]] QSize LiveStrokeLayerPixelSize() const { return strokeLayer_.image.size(); }
    [[nodiscard]] std::uint64_t LiveStrokeLayerBlitBytes() const { return strokeLayerBlitBytes_; }
    // Ghost diagnostics: vector vs raster paints and the retained ghost raster
    // bytes (a fade tick must not paint vector geometry).
    [[nodiscard]] std::uint64_t SnapGhostVectorPaintCount() const { return snapGhostVectorPaints_; }
    [[nodiscard]] std::uint64_t SnapGhostRasterPaintCount() const { return snapGhostRasterPaints_; }
    [[nodiscard]] std::size_t SnapGhostRasterBytes() const {
        return snapGhost_.has_value()
            ? static_cast<std::size_t>(snapGhost_->raster.image.sizeInBytes())
            : 0U;
    }
    // Eraser-trail diagnostics: heap growths by the reused outline,
    // painter path and centerline scratch, so a steady trail frame adds no
    // buffers.
    [[nodiscard]] std::uint64_t EraserTrailOutlineGrowthCount() const { return eraserTrailOutlineGrowths_; }
    [[nodiscard]] std::uint64_t EraserTrailPathGrowthCount() const { return eraserTrailPathGrowths_; }
    [[nodiscard]] std::uint64_t EraserTrailBufferGrowthCount() const { return eraserTrail_.FrameBufferGrowths(); }

signals:
    void ViewportChanged();
    // Ctrl+B pressed in the text editor: the editor's bold command (reference
    // TextEditProc), which the shell applies like the format popup's toggle.
    // Raised from the editor's own event filter, installed when the editor is
    // created, so it works from the first keystroke of the first edit.
    void TextBoldShortcutPressed();
    // Escape or Ctrl+Enter committed an edit and left its object selected.
    void KeyboardCommitSelected();
    // CreateTextAt placed a new text and opened its editor.
    void TextCreated();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    // The cursor is re-applied when the pointer crosses the widget boundary: a
    // child (the text/LaTeX overlay) or the window chrome can leave the canvas
    // without its configured cursor, and entering is where the reference's
    // WM_SETCURSOR ran for the new position.
    void enterEvent(QEnterEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    // Pen input: the same pointer routing as the mouse, plus pressure.
    // Accepting the event stops Qt from synthesizing the mouse event too.
    void tabletEvent(QTabletEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct SurfaceEntry {
        // Document::PageEpoch the raster was rendered/stamped for.  Page
        // indices shift on insert/remove, so entries also validate against
        // the current epoch before a lookup may reuse the raster.
        std::uint64_t pageEpoch = 0;
        float scale = 0.0f;
        float devicePixelRatio = 1.0f;
        // Full-page raster when it fits the raster budget.
        render::PageSurfaceCache cache {};
        // Pages whose full-page raster exceeds the budget cache visible tiles
        // instead.  Tiles are raw device-pixel excerpts of the full-page raster
        // at this scale/DPR (see render::RenderPageSurfaceRegionPixels), keyed
        // by their integer device rect; `tileSignature` is the page signature
        // they were rendered for.
        struct Tile {
            QRect deviceRect;
            QImage image;
        };
        std::uint64_t tileSignature = 0;
        bool tiled = false;
        std::vector<Tile> tiles;
        // Pixels of an earlier content epoch of this page (an edit replaced
        // them in place).  Never reused as the page's raster; painted only
        // underneath fresh rasters until those cover the viewport, so an edit
        // never shows a hole while its replacement tiles are deferred.
        bool stale = false;
    };
    struct PageSurfaces {
        // Newest first; bounded to kScalesPerPage entries.
        std::vector<SurfaceEntry> entries;
    };
    // Move/transform gesture overlay: while a page gesture is in flight the
    // selection is painted live on top of the committed raster, and a small
    // patch re-rendered once per gesture covers the region the selection
    // vacated (the cached surface still shows it at its original position).
    // `excluded` feeds the patch render (selection plus any editing
    // exclusions); `only` is the selection subset painted live.  Both are
    // sorted index lists captured at gesture begin.
    struct GestureItem {
        // Raster of the object rendered at scale * DPR, plus where its
        // top-left sits in page units.  `trackX/trackY` is the object's
        // position at gesture begin (stroke first point, otherwise x/y), so
        // the live offset is current - track.  `live` marks an object whose
        // raster would exceed the raster budget: it paints vector-live every
        // frame instead of allocating an impossible image.
        QImage image;
        bool live = false;
        float originX = 0.0f;
        float originY = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        float trackX = 0.0f;
        float trackY = 0.0f;
        ObjectKind kind = ObjectKind::Stroke;
        std::size_t index = 0;
    };
    struct GestureSurface {
        std::size_t pageIndex = 0;
        render::ExcludedIndices excluded;
        render::ExcludedIndices only;
        // Vacated region in page units (selection bounds at gesture begin,
        // inflated for stroke widths) and its raster at scale * DPR.
        QRectF patchRegion;
        float scale = 0.0f;
        float devicePixelRatio = 0.0f;
        QImage patch;
        // Fallback when no committed raster (or no patch inside the raster
        // budget) exists to reuse: a bounded device-pixel region of the page
        // rendered once with the selection excluded so later moves cannot
        // ghost.  `fallbackRegion` is that region in full-page device pixels.
        render::PageSurfaceCache fallback {};
        QRect fallbackRegion;
        float fallbackScale = 0.0f;
        float fallbackDevicePixelRatio = 0.0f;
        // Move gestures blit one cached raster per object (exact for pure
        // translation); transforms paint the subset live because scaling and
        // rotation change stroke widths and text layout.
        bool transform = false;
        std::vector<GestureItem> items;
        float itemsScale = 0.0f;
        float itemsDevicePixelRatio = 0.0f;
    };

    // Live-stroke ink layer: the pending stroke's stabilized prefix is
    // composited once into a raster covering the stroke's bounds (snapped to
    // the device-pixel grid), so a paint blits it and draws only the small
    // provisional tail instead of re-smoothing and re-rasterizing every point
    // per frame.  `smoothed` holds emitted smoothed points for the consumed
    // raw prefix; `consumedRaw`/`consumedLast`/`firstPoint` detect a replaced
    // point list (line/oval modes) and force a rebuild.
    struct LiveStrokeLayer {
        bool valid = false;
        std::size_t pageIndex = 0;
        float scale = 0.0f;
        float devicePixelRatio = 0.0f;
        StrokeStyle style {};
        float smoothing = 0.0f;
        bool pressure = false;         // pressure ink: composites filled outlines
        QRectF pageRect {};            // stroke bounds the image covers (page units)
        QImage image;                  // ARGB32_Premultiplied at scale * DPR
        std::vector<Vec2> smoothed;
        std::vector<float> smoothedPressures;  // parallel to `smoothed` (zeros without pressure)
        Vec2 lastEnd {};               // end of the last composited segment
        float lastEndPressure = 0.0f;
        std::size_t consumedRaw = 0;   // raw points folded into `smoothed`
        Vec2 consumedLast {};
        Vec2 firstPoint {};
        Vec2 rawLast {};
        // Dotted ink: the dash pattern (pen-width units, like QPen's) and the
        // pattern phase at lastEnd in those same units (the provisional tail
        // continues it with QPen::setDashOffset).
        float dashLength = 0.0f;
        float dashGap = 0.0f;
        float dashPhase = 0.0f;
        // Incremental dash splitter: dashes are cut along the same flattened
        // polyline Qt's QDashStroker walks, and each completed dash is stroked
        // once.  Splitting at append-batch boundaries instead would leave a
        // round cap on both sides of the seam and visibly darken its
        // antialiased edges.
        bool dashStarted = false;
        bool dashOn = true;
        double dashRemaining = 0.0;    // device px left in this dash or gap
        std::vector<Vec2> openDash;    // page units of the unfinished on-dash
        // Raw points this Sync consumed (diagnostics: steady-state appends
        // consume a sample or two, not the whole stroke).
        std::size_t lastSyncRawPoints = 0;
        IncrementalStrokeSmoother smoother;
    };

    // Keeps the live-stroke layer in sync with the pending stroke's stabilized
    // path (`path`, liveStroke_) and reports whether it applies (false:
    // caller falls back to PaintStrokePreview - replaced point lists
    // mid-rebuild, or allocation failure).
    bool SyncStrokeLayer(const Stroke& stroke, const InkPath& path, const CanvasPageView& view);
    void ResetStrokeLayer();
    // Draws the provisional tail (the smoothed segments that still change as
    // points arrive) on top of the layer at widget scale.  Returns the number
    // of centerline points it painted (diagnostics).
    std::size_t PaintStrokeTail(QPainter& painter, const Stroke& stroke, const InkPath& path,
        const CanvasPageView& view);

    [[nodiscard]] render::PageRenderParams RenderParamsFor(const CanvasPageView& view) const;
    // Dark-pages colours of one page (inactive without dark pages).
    [[nodiscard]] render::PageDisplayColors DisplayColorsFor(std::size_t pageIndex) const;
    // RenderParamsFor plus the page's cached conservative object bounds, for
    // region renders (tiles, gesture patch/fallback, pending-erase tiles): the
    // cullRect fast path then skips objects from cached bounds instead of
    // walking every stroke's points once per tile.
    [[nodiscard]] render::PageRenderParams RenderParamsForRegion(const CanvasPageView& view) const;
    // Finds the fresh (not stale) entry for exactly this scale/DPR, if any.
    [[nodiscard]] SurfaceEntry* FindSurfaceEntry(std::size_t pageIndex, float scale, float devicePixelRatio);
    // The fresh full-page raster with the largest scale: the zoom-session
    // snapshot, and the backdrop under a tiled page's pending tiles.
    [[nodiscard]] SurfaceEntry* BestFullSurfaceEntry(std::size_t pageIndex);
    // A page tiled at `view`'s scale keeps one full-page raster of at least
    // render::kTiledBackdropBytes' resolution, so a zoom on it stretches a
    // snapshot instead of rendering tiles every wheel tick and pending tiles
    // always have something underneath.  Reuses a fresh full raster that is
    // at least that sharp; otherwise renders one inside `renderBudget`
    // (setting `deferred` when it does not fit this paint).  Returns true when
    // it appended an entry (pointers into the page's entries are then invalid).
    bool EnsureTiledBackdrop(const CanvasPageView& view, const Page& page,
        std::size_t& renderBudget, bool& deferred);
    // Drops the oldest entries past kScalesPerPage, sparing the best full
    // raster (the snapshot/backdrop).
    void CapPageEntries(std::size_t pageIndex, PageSurfaces& perPage);
    // Paints every cached raster of the page other than `current`, stretched
    // into view.rect: stale (earlier-epoch) layers first, then fresh ones, each
    // coarse-to-sharp, so correct content wins over resolution.  The zoom
    // preview and the underlay for tiles or rasters not rendered yet.  False
    // when nothing was painted.
    bool PaintUnderlay(QPainter& painter, const CanvasPageView& view, const SurfaceEntry* current);
    // True when `entry` (a raster at view.scale) can paint every visible pixel
    // of the page inside `clip` by itself.
    [[nodiscard]] bool EntryCovers(
        const SurfaceEntry& entry, const CanvasPageView& view, const Page& page, const QRect& clip) const;
    // Re-stamps the page's rasters of `epochBefore` as stale underlay of
    // `epochAfter`: an in-place edit whose new rasters render on demand.
    void MarkPageStale(std::size_t pageIndex, std::uint64_t epochBefore, std::uint64_t epochAfter);
    // Re-renders page-space `region` into every fresh raster of `epochBefore`
    // (full surfaces and cached tiles) and re-stamps them to the page's
    // current epoch: an edit confined to `region` keeps the rest of the cached
    // pixels.  Rasters that cannot take the patch are left for MarkPageStale.
    void PatchPageRasters(std::size_t pageIndex, std::uint64_t epochBefore, const QRectF& region);
    // The object an edit begins or ends on, by id (its index can shift).
    struct EditTarget {
        bool latex = false;
        std::uint64_t id = 0;
    };
    [[nodiscard]] std::optional<EditTarget> CurrentEditTarget() const;
    // Page-space bounds of `target` as the page stores it now; empty when the
    // page no longer holds it.
    [[nodiscard]] QRectF EditTargetRegion(std::size_t pageIndex, const EditTarget& target) const;
    // Runs `transition` (beginning, creating, committing or cancelling an
    // edit on `pageIndex`) and patches the edited object's bounds into the
    // affected pages' rasters, so the page stays on screen across the change.
    template <typename Transition>
    void RunEditTransition(std::size_t pageIndex, Transition&& transition);
    // True when the page's full raster fits the per-surface budget.
    [[nodiscard]] bool PageSurfaceFits(const CanvasPageView& view, const Page& page) const;
    // Prepares the gesture overlay for `pageIndex` (sorted selection index
    // lists, vacated-region patch, per-object rasters for moves) and clears
    // it on commit.
    void BeginGestureOverlay(std::size_t pageIndex, bool transform);
    // Page-space region a page's selected objects paint into its rasters:
    // the selection bounds with stroke-width and overhang slack.  Empty
    // without a selection.
    [[nodiscard]] QRectF GestureRasterRegion(std::size_t pageIndex, const std::vector<std::size_t>& strokes) const;
    // Commits the page gesture (move or transform), patches its vacated and
    // landed regions into the page's rasters and clears the overlay.
    void CommitGesture();
    // Ensures the page's raster at `view`'s scale exists (full surface, or the
    // visible tiles above the budget).  Consumes `renderBudget` bytes; sets
    // `deferred` when the budget ran out before the page was complete.
    SurfaceEntry* EnsureSurfaceEntry(const CanvasPageView& view, const Page& page, const QRect& clip,
        std::size_t& renderBudget, bool& deferred);
    // Blits a cached entry 1:1 in device pixels (full image or visible tiles).
    // The 1:1 rules are documented at the definition.
    bool BlitSurface(QPainter& painter, const CanvasPageView& view, const SurfaceEntry& entry, const QRect& clip);
    // Strokes committed while their page's rasters were still on the render
    // worker (rendered without them): painted from the strokes where no fresh
    // raster shows them, and dropped once one does or they leave the page.
    void PaintCommittedInk(QPainter& painter, const CanvasPageView& view, const Page& page);
    // Bounded page region, rendered with the gesture's selection excluded, used
    // when no committed raster or patch can be reused.
    void EnsureGestureFallback(const CanvasPageView& view, const Page& page, const QRect& clip);
    // The page's visible region in full-page device pixels, or nullopt when
    // the page is off screen.
    [[nodiscard]] std::optional<QRect> VisiblePageDeviceRect(
        const CanvasPageView& view, const Page& page, const QRect& clip) const;
    void EnsureVisibleTiles(SurfaceEntry& entry, const CanvasPageView& view, const Page& page,
        const QRect& visibleDeviceRect, std::uint64_t signature, std::size_t& renderBudget, bool& deferred);
    // Device-pixel tile edge for this view: kPageTileSize aligned to the
    // region quantum that keeps text glyph phases identical to the full raster.
    [[nodiscard]] int SurfaceTileSize(const CanvasPageView& view) const;
    void TrimEntryTiles(SurfaceEntry& entry, const QRect& visibleDeviceRect);
    void PaintPageContents(QPainter& painter, const Page& page, const CanvasPageView& view);
    void EndGestureOverlay();
    // Widget-space dirty rect covering the selection frame plus handles.
    [[nodiscard]] QRect SelectionDirtyRect(std::size_t pageIndex) const;
    [[nodiscard]] QRect SelectionDirtyRect(const SelectionBounds& bounds, std::size_t pageIndex) const;
    // Widget-space damage for one page's committed selection chrome (frame,
    // handles and PDF highlight); empty when the page has no selection.
    [[nodiscard]] QRect SelectionOverlayDirtyRect(std::size_t pageIndex) const;
    // Byte-bounded nearby-page cache: keeps pages that left the viewport while
    // the aggregate raster bytes stay under kCanvasSurfaceCacheBytes, evicting
    // the pages farthest from the viewport first.
    void TrimSurfaceCache(const std::vector<std::size_t>& visiblePages);

    // Wheel-notch smooth scroll: notches accumulate onto the target and a
    // frame-rate-independent exponential chase moves the pan toward it, so a
    // fast flick travels its full distance instead of capping at one notch
    // per animation restart.  The frame clock runs the step once per presented
    // frame, scheduled from the compositor's vblank on Windows and the screen
    // refresh interval elsewhere; the paint itself stays free of viewport
    // mutations.
    void StartSmoothScroll(const QPointF& delta);
    void StopSmoothScroll();
    // Moves the pan one presented frame toward the accumulated target.  Called
    // from paintEvent before the frame is painted; the clock is elapsed time,
    // so the motion does not depend on the refresh rate.
    void AdvanceSmoothScroll();
    // Queues the next presented frame while the chase is active.  At most one
    // frame is outstanding, so a slow event loop cannot pile up frames.
    void RequestSmoothScrollFrame();
    // Display-cadence timer callback: runs one frame step (advance, focus,
    // overlay placement, chrome notification) outside paintEvent, then queues
    // exactly one full-canvas paint.  Invokable so the cadence tests can drive
    // the production frame step without the timer.
    Q_INVOKABLE void UpdateSmoothScrollFrame();
    // Milliseconds until the next presented frame.  On Windows this is the
    // compositor's next vblank (DwmGetCompositionTimingInfo); elsewhere, and
    // when the timing is unavailable, it is the screen's refresh interval.
    [[nodiscard]] int SmoothScrollFrameDelayMs() const;

    // Cursor plumbing.  ApplyCursor() maps the kind the interaction asked for to
    // a real QCursor; the drawing and eraser cursors' pixmaps are built from the
    // settings at the widget's device pixel ratio and cached until either
    // changes.
    void ApplyCursor();
    // Recomputes the wanted cursor from the live interaction/tool and the
    // PDF-text hover at `lastPointerPosition_`, then applies it.  The single
    // entry point keeps the hover flag from desynchronising from the tool.
    void RefreshCursor();
    // PageWithPdfTextAt, optionally without waiting for a page whose text is
    // still being extracted (the hover cursor).
    [[nodiscard]] std::optional<std::size_t> ProbePdfText(const QPointF& logical, bool waitForText) const;
    [[nodiscard]] QCursor BuildDrawCursor() const;
    [[nodiscard]] QCursor BuildEraserCursor() const;

    // Selection / erase rendering helpers.
    [[nodiscard]] std::optional<SelectionBounds> SelectionBoundsForPage(std::size_t pageIndex) const;
    // Selected-object outlines for `pageIndex`, measured once per page state
    // and shared with the dirty rect, handle hit test and overlay paint.
    [[nodiscard]] const SelectionOutlines& SelectionOutlinesForPage(std::size_t pageIndex) const;
    // Selection frame geometry in logical pixels, shared by the overlay painter,
    // the dirty rect and the handle hit test: the frame padded around the
    // bounds, its four corner handle centres (top-left, top-right,
    // bottom-right, bottom-left) and the rotate handle above the top edge.
    [[nodiscard]] static QRectF SelectionFrameRect(const CanvasPageView& view, const SelectionBounds& bounds);
    [[nodiscard]] static std::array<QPointF, 4> SelectionHandlePositions(const QRectF& frame);
    [[nodiscard]] static QPointF SelectionRotateHandlePosition(const QRectF& frame);
    // The handle of `frame` under `logical`: rotate first, then the corners,
    // then the edge grips.
    [[nodiscard]] static std::optional<TransformHandle> SelectionHandleAt(const QRectF& frame, const QPointF& logical);
    [[nodiscard]] std::optional<ObjectRef> TopmostObjectAt(const QPointF& logical, bool includeStrokes) const;
    [[nodiscard]] bool EditOverlayOwnsPoint(const QPointF& logical) const;
    void PaintSelectionOverlay(QPainter& painter);
    // The live PDF text drag's resolved box range: which controller box vector
    // it indexes, the inclusive range, and whether the current point is on the
    // anchor's page (only then is a range selected).
    struct PdfTextRange {
        std::size_t pageIndex = 0;
        const std::vector<PdfTextCharBox>* boxes = nullptr;
        std::size_t first = 0;
        std::size_t last = 0;
        bool valid = false;
    };
    // Widget-space region covering one resolved glyph range's highlight fill,
    // clipped to the widget.
    [[nodiscard]] QRegion PdfTextRangeRegion(const PdfTextRange& range) const;
    // The highlight fill rect of one PDF character: its highlight cell
    // clamped to the page, in widget pixels.  Shared by the overlay paint and
    // the damage region so the two cannot drift.
    [[nodiscard]] static QRectF PdfTextGlyphRect(
        const CanvasPageView& view, const Page& page, const PdfTextCharBox& box);
    // Adds the highlight-fill rects of `boxes[first..last]` to `region`.
    void AddPdfGlyphRegion(const CanvasPageView& view, const Page& page,
        const std::vector<PdfTextCharBox>& boxes, std::size_t first, std::size_t last,
        QRegion& region) const;
    // Glyphs entering or leaving between two resolved ranges: exactly the
    // pixels a drag sample changes, instead of the whole page.
    [[nodiscard]] QRegion PdfTextRangeChangeRegion(const PdfTextRange& before,
        const PdfTextRange& after, const CanvasPageView* knownView = nullptr) const;
    // The text-tool drag's box: its logical rect, and the dashed outline.
    [[nodiscard]] QRectF TextCreatePreviewRect() const;
    void PaintTextCreatePreview(QPainter& painter);
    // Per-kind pending-erase index sets for one page, sorted per kind so the
    // renderer fades objects by binary search (App.cpp:5572-5628
    // pendingErase*Indices_).
    [[nodiscard]] render::PendingEraseIndices PendingEraseFor(std::size_t pageIndex) const;
    // One rendered fade-patch tile: the page's pixels (marked objects at
    // kPendingEraseObjectOpacity) for one page-device-pixel rect, rendered at
    // a RegionAlignment-aligned origin so it composites exactly like the
    // full-page raster it overlays.
    struct PendingEraseTile {
        QRect deviceRect;
        QImage image;
    };
    // One page's pending-erase membership and fade patch.  `indices` is the
    // marked set; the key fields (page epoch, transient generation, scale,
    // DPR) decide when every tile is stale; `dirty` holds the device rects
    // whose pixels changed since the last paint and must be re-rendered.
    // `failed` records that a tile exceeded the raster budget, so the page
    // paints vector-live until the key changes instead of retrying per frame.
    struct PendingErasePage {
        render::PendingEraseIndices indices;
        std::uint64_t epoch = 0;
        std::uint64_t transientGeneration = 0;
        float scale = 0.0f;
        float devicePixelRatio = 0.0f;
        bool keyValid = false;
        bool failed = false;
        std::vector<PendingEraseTile> tiles;
        QRegion dirty;
    };
    // Page-space bounds of one pending-erase candidate from the shared object
    // bounds cache (stroke bounds include the pen half-width plus the preview's
    // 2-unit ink margin), or nullopt when the ref is out of range.
    [[nodiscard]] std::optional<QRectF> PendingEraseObjectBounds(
        std::size_t pageIndex, const ObjectRef& object) const;
    // Page-device-pixel rect covering `pageBounds` for this view, origin
    // snapped down to render::RegionAlignment and clipped to the page raster.
    [[nodiscard]] QRect PendingEraseDeviceRect(
        const CanvasPageView& view, const Page& page, const QRectF& pageBounds) const;
    // Widget-space rect of one page-device-pixel rect (the same 1:1 mapping
    // the tile blit uses).
    [[nodiscard]] QRect PendingEraseWidgetRect(const CanvasPageView& view, const QRect& device) const;
    // Drops the page's tiles when its key changed and queues the marked
    // objects' rects so the patch rebuilds at the new scale/content.
    void SyncPendingEraseKey(std::size_t pageIndex, PendingErasePage& state, const CanvasPageView& view);
    // Queues every marked object's device rect for a tile render.
    void QueueAllPendingEraseTiles(std::size_t pageIndex, PendingErasePage& state, const CanvasPageView& view);
    // Removes tiles overlapping `device` and queues their rects for a re-render
    // at the new membership (their content included the changed object).
    void InvalidatePendingEraseTiles(PendingErasePage& state, const QRect& device);
    // Renders queued tiles and draws the page's fade patch over the blitted
    // raster.  False means no reusable raster/patch applies in this paint.
    bool PaintPendingErase(QPainter& painter, const CanvasPageView& view, const Page& page,
        const QRect& clip);
    // Releases every fade-patch tile and the membership they cover.
    void ReleasePendingErase();

    // Widget-space dirty rect covering a page-unit region of `pageIndex`.
    [[nodiscard]] QRect PageRegionDirtyRect(std::size_t pageIndex, const QRectF& pageRect) const;
    // Widget-space dirty rect covering a stroke's rendered pixels on
    // `pageIndex`: its point bounds grown by half the pen width (pressure ink
    // stays inside `width / 2.15`) and the smoothing lookahead margin.
    [[nodiscard]] QRect StrokeDirtyRect(std::size_t pageIndex, const std::vector<Vec2>& points, float width) const;
    // Widget-space dirty rect covering the live marquee/lasso overlay.
    [[nodiscard]] QRect OverlayDirtyRect() const;
    // Records a transient repaint region and queues it; InvalidateCanvas then
    // repaints the accumulated region instead of the whole widget.  The region
    // form keeps widely separated marks sparse.
    void MarkTransientDirty(const QRect& logical);
    void MarkTransientDirty(const QRegion& logical);

    void BeginZoomSession(const QPointF& anchor);
    void EndZoomSession();
    void NotifyViewportChanged();
    // The focused (current) page is the one covering the largest share of the
    // visible canvas; ties go to the page whose centre is nearest the canvas
    // centre.  Leaves the current page alone while no page is visible.
    void SyncFocusedPage();
    void ClampViewportPan();
    [[nodiscard]] QRectF VisibleCanvasRect() const;
    // Reference MaximizedCanvasWidthForZoom (Viewport.cpp:36-52): the fit scale
    // is derived from the monitor work area, not from the window/canvas width.
    [[nodiscard]] float ZoomReferenceCanvasWidth() const;

    // Cached document-space page layout: each page's placement at
    // the current zoom and layout width, without pan.  A view adds the rounded
    // pan to its cached offsets, so a one-page lookup derives one view and a
    // paint derives only the pages in the visible index range; the old code
    // rebuilt every page view for every pointer sample, focus sync and paint.
    // Invalidated by NotifyDocumentChanged on a session swap, page count or
    // page-size change; the key catches zoom, canvas width/position and the
    // monitor work-area width.
    struct PageLayoutEntry {
        float left = 0.0f;    // page left before pan (already rounded)
        float top = 0.0f;     // page top before pan
        float bottom = 0.0f;  // top + rendered height
        int width = 0;
        int height = 0;
        bool valid = false;
    };
    struct PageLayout {
        bool valid = false;
        float zoom = 0.0f;
        qreal canvasLeft = 0.0;
        qreal canvasTop = 0.0;
        qreal canvasWidth = 0.0;
        float referenceWidth = 0.0f;
        float scale = 1.0f;
        float widestPage = 1.0f;
        // Sum of the pages' page-unit heights, in document order (the pan
        // clamp uses it instead of rescanning the document per scroll frame).
        float totalPageHeight = 0.0f;
        std::vector<PageLayoutEntry> entries;
    };
    mutable PageLayout pageLayout_;
    mutable std::uint64_t pageLayoutBuilds_ = 0;
    mutable std::uint64_t pageLayoutWork_ = 0;
    [[nodiscard]] const PageLayout& EnsurePageLayout() const;
    void InvalidatePageLayout();
    [[nodiscard]] CanvasPageView PageViewAt(const PageLayout& layout, std::size_t index) const;
    // Half-open range of pages whose vertical span meets [top, bottom], found
    // by binary search over the cached offsets.
    struct PageIndexRange {
        std::size_t begin = 0;
        std::size_t end = 0;
    };
    [[nodiscard]] PageIndexRange PageRangeForVertical(qreal top, qreal bottom) const;

    // Overlay plumbing.
    void EnsureTextEditor();
    void EnsureLatexEditor();
    void ShowTextOverlay(const PageText& text);
    // Shows the text editor in its page's dark-pages colours (or as stored).
    void ApplyTextEditorColors();
    // Wraps the editor like the committed text: at the object's width, or
    // not at all for one that grows with its content.
    void ApplyTextEditorWrap(const PageText& text);
    // textChanged: fits the edited object's box to the typed content (and
    // switches the editor to wrapping when it stops growing), then places it.
    void FitTextEditor();
    // Pans the edited text's box into the visible canvas (Excalidraw does so
    // when a typed text starts wrapping).
    void RevealEditedText(const PageText& text);
    void ShowLatexOverlay(const PageLatex& object);
    // Re-parses the live LaTeX source, updates its metrics and repositions
    // the source box.  Called on source/style changes, never from paint.
    void RefreshLatexPreview();
    // Coalesces the textChanged and cursorPositionChanged completion
    // triggers into one refresh per event-loop turn.
    void ScheduleLatexPopupRefresh();
    void HideOverlays();
    // Geometry-only placement of the overlays: no source parsing, no resolve
    // of the edited content.
    void PositionOverlays();
    // The LaTeX object being edited with the source box's current text: what
    // the live preview draws, so the source box is placed around it.
    [[nodiscard]] PageLatex LiveLatexPreview(const PageLatex& object) const;
    void SyncLatexPopup();
    bool HandleEditorKey(QObject* watched, QKeyEvent* event);
    bool HandleLatexPairKey(QPlainTextEdit& editor, const QString& text);

    CanvasController& controller_;
    float zoom_ = 1.0f;
    float panX_ = 0.0f;
    float panY_ = 0.0f;

    // Zoom session: while the wheel zoom is in flight, pages that have no
    // surface at the exact scale reuse their newest raster (the zoom snapshot)
    // instead of re-rendering; the settle timer re-renders exactly once.
    struct ZoomSession {
        bool anchorValid = false;
        std::size_t anchorPageIndex = 0;
        Vec2 anchorPage {};
        QPointF anchorCursor {};
    };
    std::optional<ZoomSession> zoomSession_;
    QTimer* zoomSettleTimer_ = nullptr;

    // Constructed in the constructor body: the router's constructor queries the
    // host, so it must not run while the widget is still under construction.
    std::unique_ptr<InteractionRouter> router_;
    bool pointerCaptured_ = false;
    QPointF lastPointerPosition_ {};
    // Mirrors router_->SetTool for the hover cursor (the router does not
    // expose its tool back to the host).
    Tool tool_ = Tool::Draw;

    // Wheel-notch scroll chase: notches accumulate onto the target and a
    // frame-rate-independent exponential approach moves the pan toward it.
    struct SmoothScroll {
        QPointF target {};
        QElapsedTimer clock {};
    };
    std::optional<SmoothScroll> smoothScroll_;
    // Display-cadence frame clock: one single-shot timer per display frame,
    // plus at most one queued paint.  The timer performs the frame step
    // outside paintEvent; paintEvent only reports that the queued frame was
    // presented and re-arms the clock, so a frame the display never presents
    // does no further viewport or chrome work.
    QTimer* scrollFrameTimer_ = nullptr;
    bool smoothScrollFramePending_ = false;
    bool smoothScrollPaintPending_ = false;
    std::uint64_t smoothScrollFrameCount_ = 0;
    qreal precisionStartZoom_ = 1.0;

    // Cursor: the kind the current interaction/tool wants, the drawing cursor
    // settings and the pixmap caches keyed by device pixel ratio.  The draw
    // cursor's colour is the active palette slot (App::DrawCursorForCurrentSize
    // App.cpp:7481 falls back to opaque black when the palette is empty).
    CursorKind cursorKind_ = CursorKind::Arrow;
    settings::DrawCursorKind drawCursorKind_ = settings::DrawCursorKind::Dot;
    float drawCursorSize_ = 8.0f;
    std::uint32_t drawCursorColor_ = 0xFF000000U;
    std::uint32_t backdropFill_ = settings::kDefaultCanvasColor;
    std::optional<QCursor> drawCursor_ {};
    qreal drawCursorDevicePixelRatio_ = 0.0;
    // Eraser brush size in logical pixels, defaulting as settings::Settings
    // does (SettingsStoreQt.h:84).
    float eraseBrushSize_ = 3.0f;
    std::optional<QCursor> eraserCursor_ {};
    qreal eraserCursorDevicePixelRatio_ = 0.0;

    // Transient selection gesture: the canvas owns the one live gesture and
    // CommitSelection consumes it, so the marquee/PDF drag has a single source
    // of truth.  PDF text drags suppress the marquee and highlight characters.
    struct SelectionGesture {
        enum class Mode {
            None,
            Box,
            Lasso,
            PdfText,
        };
        Mode mode = Mode::None;
        QPointF anchor {};
        QPointF current {};
        std::vector<QPointF> lassoPoints;
        // Incremental widget-space bounds of lassoPoints: a pointer sample
        // appends one point instead of copying and rescanning the path.
        QPointF lassoMin {};
        QPointF lassoMax {};
        bool lassoBoundsValid = false;
        std::optional<std::size_t> pdfPage {};
        // Resolved PDF text range for this gesture.  The anchor index is
        // scanned once per drag; the moving endpoint once per pointer sample,
        // not once per paint.  `pdfBoxes`/`pdfEpoch` identify the controller
        // cache entry the indices index, and the page-space points catch a
        // view change between samples.
        const std::vector<PdfTextCharBox>* pdfBoxes = nullptr;
        std::uint64_t pdfEpoch = 0;
        Vec2 pdfAnchorPage {};
        Vec2 pdfCurrentPage {};
        std::size_t pdfAnchorIndex = 0;
        std::size_t pdfCurrentIndex = 0;
        std::size_t pdfFirstIndex = 0;
        std::size_t pdfLastIndex = 0;
        bool pdfAnchorValid = false;
        bool pdfCurrentValid = false;
        bool pdfRangeValid = false;
        [[nodiscard]] bool Active() const { return mode != Mode::None; }
    };
    SelectionGesture selection_;
    [[nodiscard]] static PdfTextRange PdfTextRangeOf(const SelectionGesture& gesture);
    // Resolves the gesture's anchor/current box indices for the current view,
    // reusing completed scans.  `knownView` short-circuits the page lookup
    // when the caller already has the page's view.
    void SyncPdfTextDragRange(SelectionGesture& gesture, const CanvasPageView* knownView = nullptr) const;
    [[nodiscard]] std::size_t NearestPdfTextBoxIndex(const std::vector<PdfTextCharBox>& boxes, Vec2 point) const;
    // Page-space selection bounds at the previous move or transform sample,
    // so a sample repaints old ∪ new without measuring the old frame again.
    // Page space (not widget space) so a view change between samples cannot
    // leave the old rect behind.
    std::optional<SelectionBounds> gestureSelectionBounds_ {};
    // Pending-erase membership and its fade patch, one entry per page with
    // marked objects.  Index lists are kept sorted per kind for the renderer's
    // binary-search opacity checks; tiles are diffed per changed object.
    std::unordered_map<std::size_t, PendingErasePage> pendingErase_;
    // The erase drag's fading trail (widget logical coordinates), animated by
    // eraserTrailTimer_ until it has decayed; eraserTrailRect_ is the region
    // last painted with it, repainted on the next frame to clear old pixels.
    EraserTrail eraserTrail_ {};
    QElapsedTimer eraserTrailClock_ {};
    QTimer* eraserTrailTimer_ = nullptr;
    QRect eraserTrailRect_ {};
    // The trail's outline and painter path, reused across frames:
    // clear() keeps their capacity, so a steady frame allocates none.
    InkOutline eraserTrailOutline_ {};
    QPainterPath eraserTrailPath_ {};
    std::uint64_t eraserTrailOutlineGrowths_ = 0;
    std::uint64_t eraserTrailPathGrowths_ = 0;
    // After the router handled a pointer sample at `position` (nullopt for a
    // cancel): starts, extends or releases the trail with the erase
    // interaction, then repaints/animates what changed.
    void TrackEraserTrail(std::optional<QPointF> position);
    void RefreshEraserTrail();
    // Hold-to-snap: while a stroke is live, shapeHoldTimer_ restarts whenever
    // the pointer leaves kShapeHoldTolerancePixels of shapeHoldAnchor_; when
    // it fires (the pointer rested) SnapHeldStroke snaps it to a shape.
    QTimer* shapeHoldTimer_ = nullptr;
    QPointF shapeHoldAnchor_ {};
    // After the router handled a pointer sample at `position` (nullopt for a
    // cancel): restarts or stops the hold timer with the stroke interaction.
    void TrackShapeHold(std::optional<QPointF> position);
    // Snaps the live stroke and keeps its freehand original as snapGhost_.
    void SnapHeldStroke();

    // A freehand stroke faded out instead of shown as ink: the original a
    // snap replaced, painted faded under the shape while the pointer is down
    // and faded out over kSnapGhostFadeMs after the release, or a scratch-out
    // fading from the release on (snapGhostTimer_ animates it,
    // snapGhostClock_ times it).
    struct SnapGhost {
        std::size_t pageIndex = 0;
        Stroke stroke;
        std::optional<std::int64_t> releasedAt;
        // The stroke's dirty bounds, inflated by the pen extent, cached so a
        // fade tick does not rescan every point.
        QRectF pageBounds {};
        bool boundsValid = false;
        // The fixed geometry rasterized once per view scale/DPR; a fade tick
        // only blits it at the current opacity.  `rasterFailed` remembers a
        // refused/failed allocation for that key so it is not retried every
        // 16 ms frame.
        render::StrokePreviewRaster raster;
        bool rasterFailed = false;
        float rasterKeyScale = 0.0f;
        float rasterKeyDevicePixelRatio = 0.0f;
        float rasterKeySmoothing = 0.0f;
        float rasterKeyDashLength = 0.0f;
        float rasterKeyDashGap = 0.0f;
    };
    std::optional<SnapGhost> snapGhost_;
    QElapsedTimer snapGhostClock_ {};
    QTimer* snapGhostTimer_ = nullptr;
    [[nodiscard]] float SnapGhostOpacity() const;
    // Ensures the ghost raster matches this view's scale/DPR.  False means the
    // bounds are over the raster budget (or allocation failed): the caller
    // paints the vector instead, as before.
    bool EnsureSnapGhostRaster(const CanvasPageView& view);
    void RepaintSnapGhost();
    // The pointer lifted (`fade`: the shape was committed) or the stroke was
    // cancelled (the ghost goes at once).  A ghost already fading is left be.
    void EndSnapGhost(bool fade);
    void RefreshSnapGhost();

    // Transform gesture session: the handle being dragged, the selection
    // bounds captured at BeginTransform and the logical press position
    // (rotation measures the pointer's start angle from it).  Cleared on
    // commit and cancel.
    struct TransformSession {
        TransformHandle handle = TransformHandle::Move;
        SelectionBounds from {};
        QPointF pressLogical {};
    };
    std::optional<TransformSession> transformSession_;

    InlineMathTextEdit* textEditor_ = nullptr;
    QPlainTextEdit* latexEditor_ = nullptr;
    QListView* latexPopup_ = nullptr;
    QStringListModel* latexPopupModel_ = nullptr;
    std::vector<latex::CompletionItem> latexSuggestions_ {};
    // The formula parsed from the current source and its size.  Half-typed
    // source (e.g. a fresh "\frac{}{}") does not parse; the source box keeps
    // its place below the last drawable formula instead of jumping up.
    latex::FormulaHandle latexPreviewFormula_ = nullptr;
    latex::FormulaMetrics latexPreviewMetrics_ {};
    bool latexPopupRefreshScheduled_ = false;
    // The overlay the canvas is showing, refreshed atomically from the
    // controller.  EditOverlayActive() queries the controller instead of this
    // cache; the cache is only for placement and painting.
    struct EditOverlayKey {
        enum class Kind {
            Text,
            Latex,
        };
        Kind kind = Kind::Text;
        std::size_t page = 0;
        std::size_t index = 0;

        friend bool operator==(const EditOverlayKey& a, const EditOverlayKey& b) {
            return a.kind == b.kind && a.page == b.page && a.index == b.index;
        }
    };
    std::optional<EditOverlayKey> editOverlay_;
    // View scale the text editor's fonts were last formatted at; the editor is
    // the live preview, so its glyphs must match the canvas render size.
    float textEditScale_ = 1.0f;
    // The box a text-tool drag is sizing, and the height it previews at
    // (one line in the pending text style, page units).
    std::optional<TextBoxPreview> textCreatePreview_;
    float textCreatePreviewHeight_ = 0.0f;

    std::unordered_map<std::size_t, PageSurfaces> surfaces_;
    // Page-object bounds for the eraser and scratch-out, keyed by page epoch
    // and the session's transient generation: repeated samples over one page
    // measure nothing.
    mutable render::PageObjectBoundsCache objectBoundsCache_;
    // Selected-object outlines shared by damage, handle hover and the overlay
    // paint, keyed by page epoch / transient generation / selected indices.
    mutable SelectionGeometryCache selectionGeometryCache_;
    // Exact object tests the last lasso release performed (diag: the release
    // rejects objects whose cached bounds miss the polygon).
    std::size_t lassoObjectTests_ = 0;
    GestureSurface gesture_ {};
    // Widget-space region the transient state has dirtied since the last
    // paint (live stroke growth, marquee drag, pending-erase marks);
    // InvalidateCanvas repaints it instead of the whole widget.  A QRegion
    // keeps disjoint marks sparse instead of collapsing them to one bounding
    // rect.
    QRegion transientDirty_ {};
    LiveStrokeLayer strokeLayer_ {};
    // The pending stroke's raw samples run through its StrokeSampling as they
    // arrive: point-for-point what BuildStabilizedPath yields at commit, so
    // the live layer and the dirty rects follow the ink that will be drawn.
    IncrementalStrokeStabilizer liveStabilizer_ {};
    InkPath liveStroke_;
    render::PdfBackgroundProvider* pdfBackground_ = nullptr;
    std::shared_ptr<const render::DarkPages> darkPages_ {};
    float cachedDevicePixelRatio_ = 0.0f;
    std::size_t lastPaintPageCount_ = 0;
    std::uint64_t surfaceRenders_ = 0;
    std::uint64_t surfacePatches_ = 0;
    std::uint64_t surfaceScaleMisses_ = 0;
    std::size_t peakSurfaceBytes_ = 0;
    std::size_t lastPaintSurfaceBytes_ = 0;
    std::size_t peakPaintSurfaceBytes_ = 0;
    std::uint64_t lastTransientRepaintArea_ = 0;
    // Completed cursor PDF-text probe, including a miss: the page,
    // its epoch, the controller's box vector and the page-space point it
    // answered.  RefreshCursor asks twice per pointer sample and a press
    // repeats the hover, so repeated probes cost the comparison, not a scan.
    struct PdfTextProbeResult {
        std::size_t pageIndex = 0;
        std::uint64_t pageEpoch = 0;
        const std::vector<PdfTextCharBox>* boxes = nullptr;
        Vec2 pagePoint {};
        bool hit = false;
        bool valid = false;
    };
    mutable PdfTextProbeResult pdfTextProbe_;
    mutable std::uint64_t pdfTextProbeScans_ = 0;
    mutable std::uint64_t pdfTextNearestScans_ = 0;
    // The last paint's actual region (PDF text selection damage evidence).
    QRegion lastPaintRegion_ {};
    std::uint64_t latexPreviewParses_ = 0;
    std::uint64_t overlayPlacements_ = 0;
    std::uint64_t latexPopupRefreshes_ = 0;
    // Document identity of the transient caches above: AttachSession swaps the
    // ProjectSession's document under the same controller, so NotifyDocumentChanged
    // compares this pointer and releases pending/gesture rasters that describe
    // the old session.
    const Document* sessionDocument_ = nullptr;
    // Page layout at the last NotifyDocumentChanged.  A count or page-size
    // change moves the pages under the viewport, so the whole widget repaints;
    // otherwise only pages whose cached surface epoch is stale are damaged
    // (a stroke commit re-stamps its surface, so it adds no damage
    // beyond the stroke's own pixels).
    std::size_t knownPageCount_ = 0;
    std::vector<std::pair<float, float>> knownPageSizes_ {};
    // Page epochs at the last NotifyDocumentChanged.  A page whose epoch
    // changed in place (not by an insert, remove or reorder) keeps its rasters
    // as stale underlay until fresh ones cover it.
    std::vector<std::uint64_t> knownPageEpochs_ {};
    // Pages whose commit this view is applying itself (a stroke composite, an
    // erase patch): the controller's SessionChanged arrives before the commit
    // path re-stamps their rasters and reports their damage.
    std::vector<std::size_t> committingPages_ {};
    // The live preview's page and pen width, so a commit that aborts the
    // pending stroke elsewhere can erase exactly the pixels it painted (the
    // incremental layer is not valid for very short strokes).
    std::size_t liveStrokePage_ = 0;
    float liveStrokeWidth_ = 3.0f;
    // Where the last paint drew the committed selection chrome.  A document
    // notification that remaps or clears the selection must erase those
    // pixels even when the changed page does not cover the handles.
    QRegion paintedSelectionDirty_ {};
    // Erase-preview work counters: tiles and device-pixel area the
    // fade patch has rendered, cumulative over the widget's life.
    std::uint64_t erasePatchRenders_ = 0;
    std::uint64_t erasePatchRenderArea_ = 0;
    // Live-ink work counters: centerline points submitted
    // by the last pending-stroke paint, and the live layer's growth copies.
    std::uint64_t lastLiveStrokePaintPoints_ = 0;
    std::uint64_t strokeLayerCopyBytes_ = 0;
    std::uint64_t strokeLayerGrowths_ = 0;
    std::uint64_t strokeLayerBlitBytes_ = 0;
    // Ghost fade paints that fell back to vector geometry instead of the
    // retained raster.
    std::uint64_t snapGhostVectorPaints_ = 0;
    std::uint64_t snapGhostRasterPaints_ = 0;

    // --- background rendering --------------------------------------------
    // A page copy (and its object bounds) for render jobs, taken once per
    // page epoch and transient generation.  `page` is null when the page must
    // render on the GUI thread (LaTeX, or a PDF provider without a thread
    // source).
    struct PageSnapshot {
        std::size_t pageIndex = 0;
        std::uint64_t epoch = 0;
        std::uint64_t transient = 0;
        std::shared_ptr<const Page> page;
        std::shared_ptr<const render::PageObjectBounds> bounds;
    };
    // A queued or running job, so a paint does not queue the same raster twice.
    struct PendingRender {
        std::uint64_t id = 0;
        std::size_t pageIndex = 0;
        PageRenderKind kind = PageRenderKind::Tiles;
        std::uint64_t signature = 0;
        QRect tile;
    };
    // The page's snapshot when it renders on the worker, else null.
    [[nodiscard]] const PageSnapshot* BackgroundSnapshot(std::size_t pageIndex);
    [[nodiscard]] bool RenderPending(
        std::size_t pageIndex, PageRenderKind kind, std::uint64_t signature, const QRect& tile = QRect()) const;
    [[nodiscard]] bool AnyRenderPending(std::size_t pageIndex) const;
    // Queues one job for `view`'s page; false when the job cannot render off
    // the GUI thread (the caller renders inline).
    bool QueueRender(PageRenderKind kind, int priority, const CanvasPageView& view, const PageSnapshot& snapshot,
        render::PageRenderParams params, std::uint64_t signature, std::vector<QRect> tiles = {},
        const QRect& pdfRegion = QRect());
    // Drops queued jobs the view no longer needs: another scale, another
    // content epoch, or pages far from the viewport.
    void CancelStaleRenders(std::size_t nearbyBegin, std::size_t nearbyEnd, float scale);
    // Queues full surfaces of pages just outside the viewport.
    void PrefetchNearbyPages(std::size_t nearbyBegin, std::size_t nearbyEnd, std::size_t visibleBegin,
        std::size_t visibleEnd);
    // GUI thread: moves finished rasters into their entries and repaints.
    void ApplyRenderResults();
    std::vector<PageSnapshot> pageSnapshots_ {};
    std::vector<PendingRender> pendingRenders_ {};
    QString loadingLabel_ {};
    // PaintCommittedInk's strokes per page, in commit order.
    std::unordered_map<std::size_t, std::vector<Stroke>> committedInk_ {};
    // Last member: destroyed first, so its worker stops before anything a job
    // result could be applied to.
    std::unique_ptr<PageRenderQueue> renderQueue_ {};

    static constexpr std::size_t kScalesPerPage = 3;
};

}  // namespace cnote::ui
