#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>

#include <QString>

#include "Document.h"
#include "PdfBackend.h"
#include "ui/InteractionRouter.h"
#include "ui/SelectionMath.h"

namespace cnote::ui {

// Selected object indices for one page, exactly like the reference's
// selected*Indices_ maps.  Selection is per view and never part of history.
struct PageSelection {
    std::vector<std::size_t> strokes;
    std::vector<std::size_t> images;
    std::vector<std::size_t> texts;
    std::vector<std::size_t> latexes;
    // PDF text selected on this page (the reference's selectedPdfTextBoxes_):
    // every selected character's box and code point, in document order. A page
    // never carries both object and pdf-text selections.
    std::vector<PdfTextCharBox> pdfText;

    [[nodiscard]] bool Empty() const {
        return strokes.empty() && images.empty() && texts.empty() && latexes.empty()
            && pdfText.empty();
    }
};

// Implemented by the canvas: the controller needs the overlay's current content
// when an edit is finished from outside the canvas (e.g. the session manager
// finishes interactions before another view edits).
class EditContentSource {
public:
    virtual ~EditContentSource() = default;
    [[nodiscard]] virtual PageText CaptureEditedText() const = 0;
    [[nodiscard]] virtual QString CaptureEditedLatexSource() const = 0;
};

// Tuning values the legacy App read from its settings; the canvas needs them to
// preview and hit-test strokes exactly like the reference frontend.  Pointer
// sampling (spacing, stabilization) is the router's: InteractionTuning.
struct CanvasInputSettings {
    float strokeSmoothing = 0.55f;  // render-time smoothing strength
    std::uint32_t objectColor = 0xFF111827;  // active palette slot; seeds new text/LaTeX objects
    // Pending style for text objects created before one exists (the Ctrl+W
    // format popup edits these; AddTextObject seeds them).  textFontSize is a
    // static page-unit size (the selected small/medium/large preset) - text
    // scales with the page like every other committed object.
    TextFontFamily textFontFamily = TextFontFamily::ShantellSans;
    TextAlignment textAlignment = TextAlignment::Left;
    float textFontSize = 24.0f;
    bool textBold = false;
    bool textItalic = false;
    bool textUnderline = false;
    float dashLength = 3.0f;  // dotted-stroke dash pattern (settings dash_length/dash_gap)
    float dashGap = 2.0f;
};

// One resize/rotate step of the whole selection on a page: the selection bounds
// captured at BeginTransform (`from`), the dragged bounds (`to`) and the
// additional rotation about the `from` centre.  `rotateDegrees` is 0 for pure
// resizes.
struct SelectionTransform {
    SelectionBounds from;
    SelectionBounds to;
    float rotateDegrees = 0.0f;
    // Shift-resize: texts scale their font (and box) like the reference's
    // UpdateTextTransform instead of reflowing into the resized box.
    bool scaleTextFont = false;
};

// Per-view seam between CanvasWidget (viewport, transient interaction state,
// caches) and the editor controller that owns the shared ProjectSession
// (plan steps 3.1 and 4.1).  CanvasWidget never touches App, HWND/HDC or the
// document directly: it reads the model through DocumentRef() and mutates only
// through these calls, so the same widget will work with the Qt App controller
// without a second rendering path.
class CanvasController {
public:
    virtual ~CanvasController() = default;

    // Shared model. Valid until the controller is destroyed; the widget treats
    // the returned reference as read-only.
    [[nodiscard]] virtual const Document& DocumentRef() const = 0;
    [[nodiscard]] virtual CanvasInputSettings InputSettings() const = 0;
    // Session-wide counter bumped by every in-place page gesture mutation.
    // Document::PageEpoch only changes when the gesture commits, so caches
    // derived from page geometry must key on both.
    [[nodiscard]] virtual std::uint64_t TransientGeneration() const = 0;
    // In-place revision of one page's content for renderer cache keys: 0 when
    // its committed page epoch is the only cached version, nonzero while a
    // gesture mutates it and after an in-place restore.  The controller reads
    // the shared session record, so every view sees the same value and a
    // gesture in one window invalidates another window's cache of that page
    // (including a cancel, which restores without an epoch bump).
    [[nodiscard]] virtual std::uint64_t PageTransientGeneration(std::size_t pageIndex) const = 0;

    // Freehand stroke lifecycle. CanvasWidget owns the per-view page scale and
    // segments strokes at page boundaries; it always calls
    // Begin -> Extend* -> End|Cancel.  Points are raw pointer samples, stored
    // as given; `sampling` is the stabilization the stroke renders with.  A
    // stroke begun with a pen `pressure` keeps one per point (an Extend
    // without one repeats the last); one begun without stays constant width.
    virtual void BeginStroke(std::size_t pageIndex, Vec2 point, StrokeSampling sampling,
        std::optional<float> pressure) = 0;
    virtual void ExtendStroke(Vec2 point, std::optional<float> pressure) = 0;
    virtual void EndStroke() = 0;
    virtual void CancelStroke() = 0;
    // Live stroke modes the interaction router tracks (Space toggles dotted;
    // line/oval replace the whole pending point list with exact geometry,
    // which renders with the identity sampling at constant width).
    virtual void SetPendingStrokeDotted(bool dotted) = 0;
    virtual void ReplacePendingStrokePoints(const std::vector<Vec2>& points, bool dotted) = 0;

    // In-progress stroke, for the live preview. Null when no stroke is active.
    [[nodiscard]] virtual const Stroke* PendingStroke() const = 0;
    // Page of PendingStroke(); 0 when there is none, so test PendingStroke()
    // before comparing it with a page index.
    [[nodiscard]] virtual std::size_t PendingStrokePage() const = 0;

    // --- editing (plan steps 5.5/5.6) -------------------------------------
    // The overlay editors live in the canvas; the controller owns the edit
    // session (object snapshot, history action) and the renderer exclusion.
    [[nodiscard]] virtual bool BeginTextEdit(std::size_t pageIndex, std::size_t textIndex) = 0;
    [[nodiscard]] virtual bool BeginLatexEdit(std::size_t pageIndex, std::size_t latexIndex) = 0;
    [[nodiscard]] virtual const PageText* EditingTextObject() const = 0;
    [[nodiscard]] virtual const PageLatex* EditingLatexObject() const = 0;
    [[nodiscard]] virtual std::size_t EditingPageIndex() const = 0;
    [[nodiscard]] virtual std::optional<std::size_t> EditingTextIndex() const = 0;
    [[nodiscard]] virtual std::optional<std::size_t> EditingLatexIndex() const = 0;
    // Re-fits the edited text's box to the overlay's content and spans
    // (text::FitTextBox): an auto-width text keeps its alignment's anchor
    // and starts wrapping once it outgrows `maxAutoWidth` (page units).
    virtual void FitEditingText(const PageText& edited, float maxAutoWidth) = 0;
    // Changes the alignment of the object under edit (one per object; the
    // commit records it).  Its box stays where it is.
    virtual void SetEditingTextAlignment(TextAlignment alignment) = 0;
    virtual void CommitTextEdit(PageText edited) = 0;
    virtual void CancelTextEdit() = 0;
    virtual void CommitLatexEdit(const QString& source) = 0;
    virtual void CancelLatexEdit() = 0;
    // Object creation from the text/LaTeX tools (the host positions the object).
    // A text `width` of 0 grows with its content, anything else wraps there.
    virtual std::size_t AddTextObject(std::size_t pageIndex, Vec2 topLeft, float fontSize, float width) = 0;
    virtual std::size_t AddLatexObject(std::size_t pageIndex, Vec2 topLeft, float fontSize) = 0;

    // --- selection, gestures and erase (ui::InteractionHost effects) --------
    [[nodiscard]] virtual bool HasSelection() const = 0;
    [[nodiscard]] virtual const PageSelection& SelectionFor(std::size_t pageIndex) const = 0;
    // Committed selections by page.  The overlay and handle hit test iterate
    // these small sets instead of every page: a selection's chrome reaches
    // outside its page (an auto-height text box overhangs the page bottom), so
    // the page rect alone cannot decide what is visible.
    [[nodiscard]] virtual const std::map<std::size_t, PageSelection>& Selections() const = 0;
    virtual void ClearSelection() = 0;
    virtual void AddObjectToSelection(const ObjectRef& object) = 0;
    virtual void SelectObjects(std::size_t pageIndex, PageSelection selection) = 0;
    // Shift multi-select.  Both keep the selection on one page: a selection on
    // another page is dropped first, since move and transform act on one page.
    // Shift-click: adds `object`, or removes it when it is already selected.
    virtual void ToggleObjectInSelection(const ObjectRef& object) = 0;
    // Shift-marquee/lasso: unions `selection` into the page's selection.  PDF
    // text never merges with objects: it replaces the selection.
    virtual void AddToSelection(std::size_t pageIndex, PageSelection selection) = 0;
    // Page-space character boxes of the page's imported PDF text (the
    // reference called PdfiumBackend::ExtractTextCharBoxes per query; the
    // controller caches per source). Empty/nullptr when the page has no PDF
    // text.
    [[nodiscard]] virtual const std::vector<PdfTextCharBox>* PdfTextCharBoxesFor(std::size_t pageIndex) const = 0;
    // The same boxes when already extracted; otherwise nullptr, and the
    // extraction runs in the background (hover probes must not wait on
    // PDFium while it renders).
    [[nodiscard]] virtual const std::vector<PdfTextCharBox>* PdfTextCharBoxesIfReady(std::size_t pageIndex) = 0;
    // Removes every selected object as one undo step and clears the selection
    // (the Delete key path); false when nothing was selected. A pdf-text-only
    // selection is cleared, not removed.
    virtual bool RemoveSelection() = 0;
    virtual void SetCurrentPageIndex(std::size_t index) = 0;

    // One transaction per gesture: only the affected objects are captured, one
    // object-delta history action is recorded on commit, and cancel restores
    // them.
    virtual void BeginPageGesture(std::size_t pageIndex) = 0;
    virtual void CommitPageGesture() = 0;
    virtual void CancelPageGesture() = 0;
    [[nodiscard]] virtual std::optional<std::size_t> GesturePageIndex() const = 0;
    virtual void MoveSelectionBy(std::size_t pageIndex, Vec2 delta) = 0;
    // Duplicates every selected object on `pageIndex` in place (new ids for
    // texts/LaTeX) and repoints the selection at the clones. Must be called
    // inside an open page gesture so the clone plus the drag that follows it
    // commits as one history action (the Alt-drag move path); false when
    // nothing was cloned.
    virtual bool CloneSelection(std::size_t pageIndex) = 0;
    // One affine transform of the whole selection on `pageIndex`, applied on top
    // of the gesture's begin snapshot (implementations restore the snapshot before
    // applying, so calls are absolute, not cumulative). `from` is the selection
    // bounds captured at BeginTransform; `to` is the dragged bounds; `rotateDegrees`
    // is the additional rotation about the `from` center (0 for pure resizes).
    virtual void TransformSelection(std::size_t pageIndex, const SelectionTransform& transform) = 0;
    // Removes every target, wherever it lives, as one transaction: one
    // ReplaceObjects action carrying one delta per affected page, one page
    // epoch bump per affected page and one change notification for the whole
    // erase drag.
    virtual void CommitErase(const std::vector<ObjectRef>& targets) = 0;
    // Recolors every selected stroke/text/LaTeX object to `color` as one undo
    // step (the palette-click path); false when nothing was recolored.
    virtual bool RecolorSelection(std::uint32_t color) = 0;

    [[nodiscard]] virtual bool CanUndo() const = 0;
    [[nodiscard]] virtual bool CanRedo() const = 0;
    [[nodiscard]] virtual bool Undo() = 0;
    [[nodiscard]] virtual bool Redo() = 0;
};

}  // namespace cnote::ui
