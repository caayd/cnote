#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

#include "Document.h"

namespace cnote {

enum class HistoryActionType {
    AddStroke,
    RemoveStroke,
    AddText,
    RemoveText,
    UpdateText,
    // `pages` inserted as one block at `index`.
    AddPages,
    // `pages` removed from the sorted indices `pageIndices` (pre-removal).
    RemovePages,
    // Only the affected objects of the listed pages change; each entry of
    // `beforeObjects`/`afterObjects` is one page's delta, parallel to
    // `pageIndices`.  Used for object edits (move, transform, recolor, clone,
    // erase, cut, paste) so their history cost is O(affected objects), not
    // O(page).
    ReplaceObjects,
    ReplacePages,
    // Document::ReorderPages with `pageIndices` as the order; undo applies
    // its inverse.
    ReorderPages,
    AddLatex,
    RemoveLatex,
    UpdateLatex,
};

// The objects a ReplaceObjects action touches, grouped by kind.  Indices are
// the objects' positions in the page's vectors when the action was recorded.
// An index present on one side only means the object was inserted (after) or
// removed (before); an index on both sides is an in-place update.  Objects of
// one kind in one action are all of the same sort (updates, insertions or
// removals) and the index lists are sorted ascending.
struct PageObjectSet {
    std::vector<std::size_t> strokeIndices {};
    std::vector<Stroke> strokes {};
    std::vector<std::size_t> imageIndices {};
    std::vector<PageImage> images {};
    std::vector<std::size_t> textIndices {};
    std::vector<PageText> texts {};
    std::vector<std::size_t> latexIndices {};
    std::vector<PageLatex> latexes {};

    [[nodiscard]] bool Empty() const noexcept {
        return strokeIndices.empty() && imageIndices.empty() && textIndices.empty() && latexIndices.empty();
    }
};

struct HistoryAction {
    HistoryActionType type = HistoryActionType::AddStroke;
    Stroke stroke {};
    PageText text {};
    PageText replacementText {};
    PageLatex latex {};
    PageLatex replacementLatex {};
    std::vector<Page> pages {};
    std::vector<Page> replacementPages {};
    // ReplaceObjects only: one affected-object set per page index, parallel to
    // `pageIndices`.  A multi-page object edit (delete/cut across a selection)
    // remains one undo step.
    std::vector<PageObjectSet> beforeObjects {};
    std::vector<PageObjectSet> afterObjects {};
    std::vector<std::size_t> pageIndices {};
    std::size_t index = 0;
    std::size_t pageIndex = 0;
};

// Committed content and save-state events are distinct from any future transient
// preview stream. Revisions identify document commits, never viewport changes.
struct ProjectChange {
    enum class Kind { Committed, Saved };
    Kind kind = Kind::Committed;
    // For a Committed change: the history action that produced it (a commit or
    // an undo/redo) and its direction, so a view that made no change of its own
    // can carry its per-page object selection across the same page and object
    // index moves.  Points into the session's undo/redo stack, which owns it for
    // the synchronous broadcast.  Null when the commit moved no page or object
    // (a settings or save-state change), so selections stay valid.
    const HistoryAction* appliedAction = nullptr;
    bool appliedUndo = false;
};

// Accessed exclusively on the application's UI thread. All attached views share
// content, history and save ownership; selections and interaction state live in
// the canvas (CanvasWidget/InteractionRouter) and its QtDocumentController, not
// here. The set of attached views is owned by the window/session manager, not
// here.
struct ProjectSession {
    Document document = Document::CreateBlank();
    std::vector<HistoryAction> undoActions;
    std::vector<HistoryAction> redoActions;
    bool dirty = false;
    std::uint64_t revision = 0;
    // Set when an auto-save failure has been reported, so a persistently
    // unwritable file raises one dialog per failure streak; cleared by the
    // next successful write.
    bool autoSaveFailureReported = false;
    // Bumped by every in-place page gesture mutation (move/transform/clone/
    // cancel), which does not bump Document::PageEpoch until it commits.  Any
    // view's cache keyed on page contents must include it so a gesture started
    // here invalidates every view, including aborts driven from elsewhere in
    // the controller.
    std::uint64_t transientGeneration = 0;
    // Per-page in-place revisions, keyed by Document::PageEpoch.  Epochs are
    // process-unique and travel with their page through insert/remove/reorder,
    // so this survives page-index shifts; an entry for an epoch the document
    // no longer holds (the page changed committed content or left) is pruned
    // when the map outgrows the page count.  Every view reads the same session
    // record, so a gesture in one window invalidates another window's cache of
    // that page - including after an in-place cancel, which bumps without an
    // epoch change.  Revisions are recorded sparsely: pages never touched in
    // place have no entry and report 0.
    std::unordered_map<std::uint64_t, std::uint64_t> pageTransientRevisions {};

    // In-place revision of the page currently at `pageIndex`: 0 when its
    // committed epoch is the only version anyone can have cached.
    [[nodiscard]] std::uint64_t PageTransientRevision(std::size_t pageIndex) const {
        if (pageIndex >= document.PageCount()) {
            return 0U;
        }
        const auto found = pageTransientRevisions.find(document.PageEpoch(pageIndex));
        return found != pageTransientRevisions.end() ? found->second : 0U;
    }

    // Records that `pageIndex` changed in place without an epoch bump.  Also
    // advances the session-wide counter, which caches that cannot use a page
    // epoch (the object-bounds cache) key on.
    void BumpPageTransient(std::size_t pageIndex) {
        ++transientGeneration;
        if (pageIndex >= document.PageCount()) {
            return;
        }
        pageTransientRevisions[document.PageEpoch(pageIndex)] = transientGeneration;
        if (pageTransientRevisions.size() > document.PageCount()) {
            PrunePageTransients();
        }
    }

    // Highest text/LaTeX object ID this session has issued or observed.  IDs
    // name history targets (the reducer finds objects by ID), so they are never
    // reused: undoing an object or cutting its page leaves an ID that a later
    // redo/undo still restores.  One mark per session, so every view sharing it
    // allocates from the same sequence.
    std::uint64_t objectIdHighWater = 0;
    // False until the document's existing IDs are scanned; a high-water mark
    // of 0 is legitimate (a blank document), so it cannot double as the flag.
    bool objectIdsSeeded = false;

    // Next text/LaTeX object ID: O(1) after the one-time document scan, so
    // pasting N objects does O(N) ID work instead of N full-document scans.
    [[nodiscard]] std::uint64_t AllocateObjectId() {
        SeedObjectIds();
        return ++objectIdHighWater;
    }

    // Keeps the mark ahead of an ID that arrives without allocation: pages
    // pasted from another session's clipboard carry that session's IDs.
    void NoteObjectId(std::uint64_t id) {
        objectIdHighWater = std::max(objectIdHighWater, id);
    }

    // Records every ID already in the document.  Called by the first view to
    // attach (the document is loaded or created before then), so IDs on a page
    // that is later cut are already above the mark.  Monotonic and idempotent:
    // seeding after some allocation can only raise the mark.
    void SeedObjectIds() {
        if (objectIdsSeeded) {
            return;
        }
        for (std::size_t pageIndex = 0; pageIndex < document.PageCount(); ++pageIndex) {
            const Page& page = document.PageAt(pageIndex);
            for (const PageText& text : page.texts) {
                NoteObjectId(text.id);
            }
            for (const PageLatex& latex : page.latexes) {
                NoteObjectId(latex.id);
            }
        }
        objectIdsSeeded = true;
    }

private:
    // Drops revisions whose epoch is no longer one of the document's pages.
    // Runs only when stale entries accumulate, never per gesture sample.
    void PrunePageTransients() {
        std::unordered_map<std::uint64_t, std::uint64_t> live;
        live.reserve(std::min(pageTransientRevisions.size(), document.PageCount()));
        for (std::size_t index = 0; index < document.PageCount(); ++index) {
            const std::uint64_t epoch = document.PageEpoch(index);
            if (const auto found = pageTransientRevisions.find(epoch);
                found != pageTransientRevisions.end()) {
                live.emplace(epoch, found->second);
            }
        }
        pageTransientRevisions = std::move(live);
    }
};

} // namespace cnote
