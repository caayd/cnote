#include "qt/QtDocumentController.h"

#include <QPointer>

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <utility>
#include <vector>

#include "PdfBackend.h"
#include "ProjectFile.h"
#include "ProjectSaveQueue.h"
#include "Unicode.h"
#include "document/HistoryReducer.h"
#include "qt/QtDocumentIo.h"
#include "render/PdfiumBackgroundProvider.h"
#include "text/TextEditingQt.h"
#include "text/TextLayoutQt.h"
#include "ui/SelectionMath.h"

namespace cnote::qt {

namespace {

// Upper bound on extracted PDF char-box pages kept per view; extraction is
// per-pointer-event work in the reference, cached here instead.
constexpr std::size_t kPdfTextCacheCapacity = 64;

// App::AppendPdfUnicode (Clipboard.cpp:27-37): code points beyond the BMP are
// stored as a UTF-16 surrogate pair.
void AppendPdfUnicode(std::u16string& text, std::uint32_t unicode) {
    if (unicode <= 0xFFFFU) {
        text.push_back(static_cast<char16_t>(unicode));
        return;
    }
    if (unicode <= 0x10FFFFU) {
        const std::uint32_t codePoint = unicode - 0x10000U;
        text.push_back(static_cast<char16_t>(0xD800U + (codePoint >> 10U)));
        text.push_back(static_cast<char16_t>(0xDC00U + (codePoint & 0x3FFU)));
    }
}

// Lazily rendered PDF page rasters kept alive by the background provider.
constexpr std::size_t kPdfBackgroundCapacity = 8;

// Reference App::ExportPdf fallback scale for pages without a raster.
constexpr float kPdfExportRenderScale = 4.0f;

// One view's per-page object selection, keyed by the page's index.
using SelectionMap = std::map<std::size_t, ui::PageSelection>;

bool SortedUniqueIndices(const std::vector<std::size_t>& indices) {
    return std::is_sorted(indices.begin(), indices.end())
        && std::adjacent_find(indices.begin(), indices.end()) == indices.end();
}

// Maps one kind's selected object positions from the page state being left to
// the state being entered.  `fromIndices` are the affected objects' positions
// in the old state, `toIndices` their positions in the new one: an index on one
// side only is removed or inserted, an index on both is updated in place.
// Returns false when the pair cannot describe a positional mapping (mixed
// insertions and removals, or a different update on each side), so the caller
// clears the selection instead of leaving an index that names another object.
bool MapObjectIndices(std::vector<std::size_t>& selected,
    const std::vector<std::size_t>& fromIndices, const std::vector<std::size_t>& toIndices) {
    if (!SortedUniqueIndices(fromIndices) || !SortedUniqueIndices(toIndices)) {
        return false;
    }
    std::vector<std::size_t> removed;
    std::vector<std::size_t> inserted;
    std::size_t from = 0;
    std::size_t to = 0;
    while (from < fromIndices.size() || to < toIndices.size()) {
        if (to == toIndices.size() || (from < fromIndices.size() && fromIndices[from] < toIndices[to])) {
            removed.push_back(fromIndices[from]);
            ++from;
        } else if (from == fromIndices.size() || toIndices[to] < fromIndices[from]) {
            inserted.push_back(toIndices[to]);
            ++to;
        } else {
            // The same position on both sides is an in-place update.
            ++from;
            ++to;
        }
    }
    if (!removed.empty() && !inserted.empty()) {
        return false;
    }
    if (!removed.empty()) {
        std::vector<std::size_t> kept;
        kept.reserve(selected.size());
        for (const std::size_t index : selected) {
            if (std::binary_search(removed.begin(), removed.end(), index)) {
                continue;
            }
            const std::size_t erasedBefore = static_cast<std::size_t>(
                std::lower_bound(removed.begin(), removed.end(), index) - removed.begin());
            kept.push_back(index - erasedBefore);
        }
        selected = std::move(kept);
    } else if (!inserted.empty()) {
        // Insertion indices are positions in the new state; each one at or
        // before the mapped position pushes the old object past it.
        for (std::size_t& index : selected) {
            for (const std::size_t at : inserted) {
                if (at <= index) {
                    ++index;
                } else {
                    break;
                }
            }
        }
    }
    return true;
}

// One object inserted or removed at `index`: every selected position at or
// after it shifts by one.
bool MapSingleObjectIndex(std::vector<std::size_t>& selected, std::size_t index, bool inserted) {
    static const std::vector<std::size_t> kNone {};
    const std::vector<std::size_t> at { index };
    return inserted ? MapObjectIndices(selected, kNone, at)
                    : MapObjectIndices(selected, at, kNone);
}

// Applies a ReplaceObjects page delta to one page's selection.  False when the
// delta's index lists do not match its object lists or a kind cannot be mapped.
bool MapPageSelection(ui::PageSelection& selection, const PageObjectSet& from, const PageObjectSet& to) {
    if (from.strokeIndices.size() != from.strokes.size()
        || from.imageIndices.size() != from.images.size()
        || from.textIndices.size() != from.texts.size()
        || from.latexIndices.size() != from.latexes.size()
        || to.strokeIndices.size() != to.strokes.size()
        || to.imageIndices.size() != to.images.size()
        || to.textIndices.size() != to.texts.size()
        || to.latexIndices.size() != to.latexes.size()) {
        return false;
    }
    return MapObjectIndices(selection.strokes, from.strokeIndices, to.strokeIndices)
        && MapObjectIndices(selection.images, from.imageIndices, to.imageIndices)
        && MapObjectIndices(selection.texts, from.textIndices, to.textIndices)
        && MapObjectIndices(selection.latexes, from.latexIndices, to.latexIndices);
}

// A mapped index must still name an object on the page it moved to.
void DropOutOfRangeIndices(ui::PageSelection& selection, const Page& page) {
    const auto drop = [](std::vector<std::size_t>& indices, std::size_t count) {
        std::erase_if(indices, [count](std::size_t index) { return index >= count; });
    };
    drop(selection.strokes, page.strokes.size());
    drop(selection.images, page.images.size());
    drop(selection.texts, page.texts.size());
    drop(selection.latexes, page.latexes.size());
}

// Same selection state?  The remap only ever moves or drops per-kind index
// lists, so the PDF text payloads it never touches only need their sizes.
bool SameSelection(const ui::PageSelection& a, const ui::PageSelection& b) {
    return a.strokes == b.strokes && a.images == b.images && a.texts == b.texts
        && a.latexes == b.latexes && a.pdfText.size() == b.pdfText.size();
}

bool SameSelectionMap(const SelectionMap& a, const SelectionMap& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (auto left = a.begin(), right = b.begin(); left != a.end(); ++left, ++right) {
        if (left->first != right->first || !SameSelection(left->second, right->second)) {
            return false;
        }
    }
    return true;
}

// Pages inserted at `positions` (in the new document) shift every selection at
// or after each one up by the number of insertions before it.
void InsertSelectionPages(SelectionMap& selection, const std::vector<std::size_t>& positions) {
    SelectionMap remapped;
    for (auto& entry : selection) {
        std::size_t page = entry.first;
        for (const std::size_t at : positions) {
            if (at <= page) {
                ++page;
            } else {
                break;
            }
        }
        remapped[page] = std::move(entry.second);
    }
    selection = std::move(remapped);
}

// Pages at `positions` (in the old document) disappear: their selection dies
// with them and every later one shifts down.
void RemoveSelectionPages(SelectionMap& selection, const std::vector<std::size_t>& positions) {
    SelectionMap remapped;
    for (auto& entry : selection) {
        if (std::binary_search(positions.begin(), positions.end(), entry.first)) {
            continue;
        }
        const std::size_t removedBefore = static_cast<std::size_t>(
            std::lower_bound(positions.begin(), positions.end(), entry.first) - positions.begin());
        remapped[entry.first - removedBefore] = std::move(entry.second);
    }
    selection = std::move(remapped);
}

// `order[new] = old`; false when it is not a permutation of every page, which
// leaves the selection untouched for the caller to clear.
bool ReorderSelectionPages(SelectionMap& selection, const std::vector<std::size_t>& order) {
    const std::size_t pageCount = order.size();
    std::vector<std::size_t> newIndex(pageCount, 0U);
    std::vector<bool> seen(pageCount, false);
    for (std::size_t index = 0; index < pageCount; ++index) {
        if (order[index] >= pageCount || seen[order[index]]) {
            return false;
        }
        seen[order[index]] = true;
        newIndex[order[index]] = index;
    }
    for (const auto& entry : selection) {
        if (entry.first >= pageCount) {
            return false;
        }
    }
    SelectionMap remapped;
    for (auto& entry : selection) {
        remapped[newIndex[entry.first]] = std::move(entry.second);
    }
    selection = std::move(remapped);
    return true;
}

// Same object-location rule as cnote::ApplyHistoryAction: an edit addresses its
// object by id, so a page insert, a rotation or a remote commit that moved the
// object can never make the commit write to whatever now sits at an old index.
std::optional<std::size_t> FindTextIndexById(const Page& page, std::uint64_t textId) {
    for (std::size_t index = 0; index < page.texts.size(); ++index) {
        if (page.texts[index].id == textId) {
            return index;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> FindLatexIndexById(const Page& page, std::uint64_t latexId) {
    for (std::size_t index = 0; index < page.latexes.size(); ++index) {
        if (page.latexes[index].id == latexId) {
            return index;
        }
    }
    return std::nullopt;
}

// Applies one committed write to its session and tells every view.  The path
// and kind are properties of the destination, so a successful save records
// them even when an edit landed during the write; dirty is cleared only when
// the revision that reached the disk is still the current one.
void ApplySaveOutcome(AppManager& manager, const std::shared_ptr<ProjectSession>& session,
    const std::filesystem::path& destination, std::uint64_t revision,
    const ProjectSaveResult& result) {
    if (session == nullptr) {
        return;
    }
    if (!result.success) {
        // The file still holds the previous bytes: stay dirty and let the
        // auto-save timer retry at its interval.
        manager.NotifySaveFinished(session, false);
        return;
    }
    session->document.SetFilePath(destination);
    // The destination is a cnote project file now, so the document is one:
    // a PDF-backed document turns into a project (an in-place save is safe
    // from here on), and the save/close policy stops routing through Save As.
    session->document.SetKind(DocumentKind::Project);
    // A successful write ends the auto-save failure streak, even when an edit
    // landed during it.
    session->autoSaveFailureReported = false;
    if (session->revision == revision) {
        session->dirty = false;
    }
    // A write of an older revision leaves dirty set and re-arms the deadline
    // from the first edit that landed after its snapshot.
    manager.NotifySaveFinished(session, true);

    ProjectChange change;
    change.kind = ProjectChange::Kind::Saved;
    for (QObject* owner : manager.ViewsForSession(session)) {
        if (auto* view = qobject_cast<QtDocumentController*>(owner); view != nullptr) {
            // Saved mutates observable state (FilePath, dirty), so even the
            // view that asked for the save needs the signal to refresh chrome.
            view->OnSessionChanged(change, false);
        }
    }
}

}  // namespace

QtDocumentController::QtDocumentController(AppManager& manager, QObject* parent)
    : QObject(parent),
      manager_(manager),
      pdfBackend_(std::make_unique<PdfiumBackend>()) {
    pdfTextWorker_.setMaxThreadCount(1);
    exportWorker_.setMaxThreadCount(1);
}

QtDocumentController::~QtDocumentController() {
    // A running extraction or export uses the backend: finish it first.  A
    // queued export still writes its file; results die with this object.
    pdfTextWorker_.clear();
    pdfTextWorker_.waitForDone();
    exportWorker_.waitForDone();
    manager_.UnregisterView(this);
    // Drop the provider (it references this session's document) before
    // releasing the session, then sweep: if this view was the last owner, the
    // cached PDF handles are now collectable and are closed before their
    // source bytes are freed.
    pdfBackground_.reset();
    session_.reset();
    PdfiumBackend::ReleaseUnreferencedDocuments();
}

// --- session ---------------------------------------------------------------

void QtDocumentController::AttachSession(std::shared_ptr<ProjectSession> session) {
    AbortTransientState();
    manager_.UnregisterView(this);
    session_ = std::move(session);
    // Seed the session's object-ID mark from the document it was created or
    // loaded with, before any edit can remove an ID-bearing page or object.
    // A second view joining the session is a no-op (the mark only grows).
    if (session_ != nullptr) {
        session_->SeedObjectIds();
    }
    // A replaced session may have just released the previous document's PDF
    // sources. Close their cached handles now (before the bytes go away) rather
    // than waiting for the next PDF operation.
    PdfiumBackend::ReleaseUnreferencedDocuments();
    if (session_ != nullptr) {
        manager_.RegisterView(this, this, session_);
    }
    currentPage_ = 0;
    if (session_ != nullptr) {
        // The session owns the viewed page (it is what ProjectFile serializes);
        // a view joining an existing session must not silently look at page 0.
        SetCurrentPageIndex(session_->document.CurrentPageIndex());
    }
    RebuildPdfBackground();
    emit SessionChanged();
    emit EditStateChanged();
}

bool QtDocumentController::OpenFile(const std::filesystem::path& path, std::string* error) {
    // Same-file joins are the shell's decision (AppManager::FindOpenSession);
    // this entry point always loads a fresh session for the view.
    std::optional<Document> document = LoadDocument(path, *pdfBackend_, error);
    if (!document.has_value()) {
        return false;
    }
    AttachLoadedDocument(std::move(*document));
    return true;
}

void QtDocumentController::AttachLoadedDocument(Document document) {
    auto session = std::make_shared<ProjectSession>();
    session->document = std::move(document);
    AttachSession(std::move(session));
}

void QtDocumentController::NewBlankDocument() {
    auto session = std::make_shared<ProjectSession>();
    Document::PageDefaults defaults;
    defaults.width = defaultPageWidth_;
    defaults.height = defaultPageHeight_;
    session->document.SetNewPageDefaults(defaults);
    session->document.CurrentPage().width = defaults.width;
    session->document.CurrentPage().height = defaults.height;
    AttachSession(std::move(session));
}

void QtDocumentController::SetDefaultPageSize(float width, float height) {
    defaultPageWidth_ = width;
    defaultPageHeight_ = height;
}

void QtDocumentController::DetachForClose() {
    AbortTransientState();
    manager_.UnregisterView(this);
}

void QtDocumentController::ReattachForShow() {
    if (session_ != nullptr) {
        manager_.RegisterView(this, this, session_);
    }
}

bool QtDocumentController::RequestSave(const std::filesystem::path& path, std::string* error,
    SaveCompletion onDone) {
    if (session_ == nullptr || path.empty()) {
        return false;
    }

    // A PDF-backed document's path is the PDF file.  Without this check the
    // first save wrote project bytes over the user's PDF (and the same for a
    // project recovered from a PDF attachment).  Saving to another destination
    // is legitimate - that is what Save As is for - and turns the document
    // into a project.
    const bool pdfBacked = !CanSaveInPlace();
    if (pdfBacked) {
        bool samePdfDestination = path == session_->document.FilePath();
        if (!samePdfDestination && !session_->document.FilePath().empty()) {
            // A relative FilePath (a command-line open) and the dialog's
            // absolute destination are the same file: compare the resolved
            // paths, not their spelling.
            std::error_code equivalentError;
            samePdfDestination = std::filesystem::equivalent(
                path, session_->document.FilePath(), equivalentError);
        }
        if (samePdfDestination) {
            if (error != nullptr) {
                *error = "cannot overwrite a PDF document: " + PathToUtf8(path) + " (use Save As)";
            }
            return false;
        }
    }

    // The worker must never read the live document: take the immutable
    // snapshot here, on the GUI thread.  Pages copy their objects and share
    // rasters and embedded PDF bytes through PixelBuffer/PdfSource ownership.
    std::shared_ptr<const Document> snapshot = std::make_shared<const Document>(session_->document);
    const std::uint64_t revision = session_->revision;
    const std::shared_ptr<ProjectSession> saved = session_;
    const std::filesystem::path destination = path;
    QPointer<QtDocumentController> view(this);
    // The snapshot covers every edit made up to here: the next edit starts a
    // new maximum dirty age (and a failure re-arms the retry at the interval).
    manager_.NotifySaveRequested(saved);
    manager_.ProjectSaves().Enqueue(
        { std::move(snapshot), destination },
        [manager = &manager_, saved, destination, revision, view, onDone = std::move(onDone)](
            const ProjectSaveResult& result) {
            ApplySaveOutcome(*manager, saved, destination, revision, result);
            if (result.success && !view.isNull()) {
                ++view->savedChangeCount_;
            }
            if (onDone) {
                SaveOutcome outcome;
                outcome.success = result.success;
                outcome.error = result.error;
                outcome.path = destination;
                outcome.revision = revision;
                onDone(outcome);
            }
        });
    return true;
}

void QtDocumentController::AutoSave() {
    if (session_ == nullptr || session_->document.FilePath().empty()) {
        return;
    }
    const std::shared_ptr<ProjectSession> saved = session_;
    static_cast<void>(RequestSave(session_->document.FilePath(), nullptr,
        [manager = &manager_, saved](const SaveOutcome& outcome) {
            if (!outcome.success) {
                // The manager owns the failure streak and defers the report
                // while any view of the session is interacting.
                manager->NotifyAutoSaveFailed(saved, outcome.error);
            }
        }));
}

void QtDocumentController::SetAutoSaveErrorHandler(std::function<void(const QString&)> handler) {
    autoSaveErrorHandler_ = std::move(handler);
}

void QtDocumentController::ShowAutoSaveFailure(const std::string& error) {
    if (autoSaveErrorHandler_) {
        autoSaveErrorHandler_(QString::fromStdString(error));
    }
}

bool QtDocumentController::SaveTo(const std::filesystem::path& path, std::string* error) {
    // Wait for the destination to commit before returning: the last-view close
    // and the persistence tests continue only once the file exists.
    SaveOutcome outcome;
    if (!RequestSave(path, error, [&outcome](const SaveOutcome& result) { outcome = result; })) {
        return false;
    }
    manager_.ProjectSaves().WaitForIdle();
    if (!outcome.success) {
        if (error != nullptr && !outcome.error.empty()) {
            *error = outcome.error;
        }
        return false;
    }
    return true;
}

std::optional<QtDocumentController::PdfExportRequest> QtDocumentController::PrepareExport(
    const std::filesystem::path& path, bool embedProject) const {
    if (session_ == nullptr || path.empty()) {
        return std::nullopt;
    }
    const Document& document = session_->document;
    for (std::size_t pageIndex = 0; pageIndex < document.PageCount(); ++pageIndex) {
        if (!document.PageAt(pageIndex).texts.empty()) {
            // Text overlays lay out on the exporting thread; the bundled fonts
            // register on this one first.
            text::WarmTextFonts();
            break;
        }
    }
    // The exporter never reads the live document: pages copy their objects and
    // share rasters and PDF bytes, as the save snapshot does.
    return PdfExportRequest {
        std::make_shared<const Document>(document),
        path,
        embedProject,
        input_.strokeSmoothing,
        input_.dashLength,
        input_.dashGap,
    };
}

bool QtDocumentController::RunExport(
    const PdfiumBackend& backend, const PdfExportRequest& request, std::string* error) {
    const std::vector<std::uint8_t> serialized =
        request.embedProject ? ProjectFile::Serialize(*request.document) : std::vector<std::uint8_t> {};

    // Write to a temporary destination and only replace the requested file
    // after a successful export (plan step 6.6).
    std::filesystem::path temporary = request.path;
    temporary += ".tmp";
    std::error_code removeError;
    std::filesystem::remove(temporary, removeError);

    if (!backend.ExportPdf(
            *request.document,
            temporary,
            kPdfExportRenderScale,
            request.strokeSmoothing,
            request.dashLength,
            request.dashGap,
            std::span<const std::uint8_t>(serialized))) {
        std::filesystem::remove(temporary, removeError);
        if (error != nullptr) {
            *error = "cannot export PDF " + request.path.string();
        }
        return false;
    }

    std::error_code renameError;
    std::filesystem::rename(temporary, request.path, renameError);
    if (renameError) {
        std::filesystem::remove(temporary, removeError);
        if (error != nullptr) {
            *error = "cannot replace " + request.path.string();
        }
        return false;
    }
    return true;
}

bool QtDocumentController::ExportPdf(const std::filesystem::path& path, bool embedProject, std::string* error) {
    const std::optional<PdfExportRequest> request = PrepareExport(path, embedProject);
    return request.has_value() && RunExport(*pdfBackend_, *request, error);
}

bool QtDocumentController::ExportPdfInBackground(
    const std::filesystem::path& path, bool embedProject, ExportCompletion onDone) {
    std::optional<PdfExportRequest> request = PrepareExport(path, embedProject);
    if (!request.has_value()) {
        return false;
    }
    ++exportsInFlight_;
    // The backend outlives the task (the destructor waits for the pool); the
    // result is reported on this thread.
    const PdfiumBackend* backend = pdfBackend_.get();
    exportWorker_.start([this, backend, request = std::move(*request), onDone = std::move(onDone)]() mutable {
        auto error = std::make_shared<std::string>();
        const bool exported = RunExport(*backend, request, error.get());
        QMetaObject::invokeMethod(this,
            [this, exported, error, onDone = std::move(onDone)]() {
                --exportsInFlight_;
                if (onDone) {
                    onDone(exported, *error);
                }
                emit ExportStateChanged();
            },
            Qt::QueuedConnection);
    });
    emit ExportStateChanged();
    return true;
}

bool QtDocumentController::HasSavedPath() const {
    return session_ != nullptr && !session_->document.FilePath().empty();
}

bool QtDocumentController::CanSaveInPlace() const {
    if (session_ == nullptr) {
        return false;
    }
    const DocumentKind kind = session_->document.Kind();
    return kind != DocumentKind::PdfContainer && kind != DocumentKind::EmbeddedProject;
}

const std::filesystem::path& QtDocumentController::FilePath() const {
    static const std::filesystem::path kEmpty {};
    return session_ != nullptr ? session_->document.FilePath() : kEmpty;
}

void QtDocumentController::RebuildPdfBackground() {
    pdfBackground_.reset();
    if (session_ == nullptr) {
        return;
    }
    pdfBackground_ = std::make_unique<render::PdfiumBackgroundProvider>(
        *pdfBackend_, session_->document, kPdfBackgroundCapacity);
}

void QtDocumentController::NotifySessionChanged(bool originating, const HistoryAction* appliedAction,
    bool appliedUndo) {
    if (session_ == nullptr) {
        return;
    }
    ProjectChange change;
    change.kind = ProjectChange::Kind::Committed;
    change.appliedAction = appliedAction;
    change.appliedUndo = appliedUndo;
    for (QObject* owner : manager_.ViewsForSession(session_)) {
        if (auto* view = qobject_cast<QtDocumentController*>(owner); view != nullptr) {
            view->OnSessionChanged(change, view == this && originating);
        }
    }
    manager_.UpdateAutoSaveTimer(session_);
    if (originating) {
        emit SessionChanged();
    }
}

// --- SessionView ------------------------------------------------------------

bool QtDocumentController::IsInteractionActive() const {
    return pendingStroke_.has_value() || edit_.has_value() || gesture_.has_value();
}

void QtDocumentController::AbortTransientState(bool commitOpenEdit, bool restoreGesture) {
    // A half-drawn stroke is a preview, never a commit: undo/redo, a session
    // switch or a remote change ends it without writing to history.
    CancelStroke();
    if (gesture_.has_value()) {
        // The gesture snapshot was taken before this point in time.  Restore it
        // first, then finish the edit: a commit that landed before the restore
        // would be silently rolled back by the page snapshot.
        if (restoreGesture) {
            CancelPageGesture();
        } else {
            // The snapshot predates the other view's committed change: putting
            // it back would erase that change.  Just forget the gesture.
            gesture_.reset();
        }
    }
    if (commitOpenEdit) {
        FinishOpenEdit();
    } else {
        CancelTextEdit();
        CancelLatexEdit();
    }
}

void QtDocumentController::FinishOpenEdit() {
    if (!edit_.has_value()) {
        return;
    }
    // No source means no captured overlay content.  Committing an empty value
    // here is exactly the data-loss bug this session state exists to stop, so
    // cancel instead.
    if (editContent_ == nullptr) {
        CancelTextEdit();
        CancelLatexEdit();
        return;
    }
    if (edit_->kind == EditSession::Kind::Text) {
        CommitTextEdit(editContent_->CaptureEditedText());
    } else {
        CommitLatexEdit(editContent_->CaptureEditedLatexSource());
    }
}

void QtDocumentController::FinishInteraction() {
    if (pendingStroke_.has_value()) {
        EndStroke();
    }
    FinishOpenEdit();
    if (gesture_.has_value()) {
        CommitPageGesture();
    }
}

void QtDocumentController::OnSessionChanged(const ProjectChange& change, bool originating) {
    if (originating) {
        return;
    }
    if (change.kind == ProjectChange::Kind::Committed) {
        // Another view committed: any edit or gesture here points at a snapshot
        // (and, for the edit, an object) of a page this view no longer has the
        // last word on.  Drop it without writing anything back; never commit by
        // an index the other view may have shifted.
        AbortTransientState(false, false);
        // The selection is this view's state too: carry it across the same
        // object and page moves the committed action applied, and clear it where
        // no exact mapping exists, instead of leaving indices that now name
        // other objects.  A commit without a history action moved no page or
        // object, so the selection still names the same content.
        if (change.appliedAction != nullptr) {
            ApplySelectionChange(*change.appliedAction, change.appliedUndo);
        }
    }
    emit SessionChanged();
}

void QtDocumentController::SetCurrentPageIndex(std::size_t index) {
    if (session_ == nullptr || index >= session_->document.PageCount()) {
        return;
    }
    // The controller's page and the document's page are one state: the document
    // is what ProjectFile serializes, so a viewed-page change must reach it.
    session_->document.SetCurrentPageIndex(index);
    currentPage_ = index;
}

void QtDocumentController::NoteCommitted(const HistoryAction* appliedAction, bool appliedUndo) {
    if (session_ == nullptr) {
        return;
    }
    session_->dirty = true;
    ++session_->revision;
    // The focused page follows the viewport (CanvasWidget::SyncFocusedPage), not
    // the edited page; the document keeps its index on the same page across
    // inserts and removals, so only resync to it here.
    SetCurrentPageIndex(session_->document.CurrentPageIndex());
    NotifySessionChanged(true, appliedAction, appliedUndo);
}

void QtDocumentController::RecordCommit(HistoryAction action) {
    if (session_ == nullptr) {
        return;
    }
    session_->undoActions.push_back(std::move(action));
    session_->redoActions.clear();
    // The operation that made this change already kept this view's selection in
    // step with it; the other views map theirs through the recorded action.
    NoteCommitted(&session_->undoActions.back(), false);
}

void QtDocumentController::ApplySelectionChange(const HistoryAction& action, bool undo) {
    if (session_ == nullptr || selection_.empty()) {
        return;
    }
    const SelectionMap before = selection_;
    bool mapped = true;

    // A mapped position must still name an object, and a selection on a page
    // that no longer exists cannot name anything.
    const auto validate = [this](std::size_t pageIndex) {
        const auto entry = selection_.find(pageIndex);
        if (entry == selection_.end()) {
            return;
        }
        if (pageIndex >= session_->document.PageCount()) {
            selection_.erase(entry);
            return;
        }
        DropOutOfRangeIndices(entry->second, session_->document.PageAt(pageIndex));
        if (entry->second.Empty()) {
            selection_.erase(entry);
        }
    };

    const auto mapSingle = [&](std::vector<std::size_t>& selected, std::size_t pageIndex, std::size_t index,
                               bool inserted) {
        if (selected.empty()) {
            return;
        }
        if (!MapSingleObjectIndex(selected, index, inserted)) {
            mapped = false;
            return;
        }
        validate(pageIndex);
    };

    switch (action.type) {
    case HistoryActionType::ReplaceObjects: {
        if (action.pageIndices.size() != action.beforeObjects.size()
            || action.pageIndices.size() != action.afterObjects.size()) {
            mapped = false;
            break;
        }
        for (std::size_t index = 0; index < action.pageIndices.size(); ++index) {
            const auto entry = selection_.find(action.pageIndices[index]);
            if (entry == selection_.end()) {
                continue;
            }
            const PageObjectSet& from = undo ? action.afterObjects[index] : action.beforeObjects[index];
            const PageObjectSet& to = undo ? action.beforeObjects[index] : action.afterObjects[index];
            if (!MapPageSelection(entry->second, from, to)) {
                mapped = false;
                break;
            }
            validate(action.pageIndices[index]);
        }
        break;
    }
    case HistoryActionType::AddPages: {
        // Forward the recorded pages appear; undo removes them again.
        std::vector<std::size_t> positions(action.pages.size());
        std::iota(positions.begin(), positions.end(), action.index);
        if (undo) {
            RemoveSelectionPages(selection_, positions);
        } else {
            InsertSelectionPages(selection_, positions);
        }
        break;
    }
    case HistoryActionType::RemovePages: {
        // Forward the recorded pages disappear (their selections with them);
        // undo puts them back at the same positions.
        if (undo) {
            InsertSelectionPages(selection_, action.pageIndices);
        } else {
            RemoveSelectionPages(selection_, action.pageIndices);
        }
        break;
    }
    case HistoryActionType::ReorderPages: {
        if (!undo) {
            mapped = ReorderSelectionPages(selection_, action.pageIndices);
            break;
        }
        // order[new] = old, so the inverse puts each page back at its old index.
        std::vector<std::size_t> inverse(action.pageIndices.size(), 0U);
        for (std::size_t index = 0; index < action.pageIndices.size(); ++index) {
            if (action.pageIndices[index] >= inverse.size()) {
                mapped = false;
                break;
            }
            inverse[action.pageIndices[index]] = index;
        }
        if (mapped) {
            mapped = ReorderSelectionPages(selection_, inverse);
        }
        break;
    }
    case HistoryActionType::ReplacePages: {
        // Whole-page replacement (rotation, page settings): the page's objects
        // are not positionally comparable, so a selection on it must go rather
        // than keep an index that may now name another object.
        for (const std::size_t pageIndex : action.pageIndices) {
            selection_.erase(pageIndex);
        }
        break;
    }
    case HistoryActionType::AddStroke:
    case HistoryActionType::RemoveStroke: {
        const bool inserted = action.type == HistoryActionType::AddStroke ? !undo : undo;
        const auto entry = selection_.find(action.pageIndex);
        if (entry != selection_.end()) {
            mapSingle(entry->second.strokes, action.pageIndex, action.index, inserted);
        }
        break;
    }
    case HistoryActionType::AddText:
    case HistoryActionType::RemoveText: {
        const bool inserted = action.type == HistoryActionType::AddText ? !undo : undo;
        const auto entry = selection_.find(action.pageIndex);
        if (entry != selection_.end()) {
            mapSingle(entry->second.texts, action.pageIndex, action.index, inserted);
        }
        break;
    }
    case HistoryActionType::AddLatex:
    case HistoryActionType::RemoveLatex: {
        const bool inserted = action.type == HistoryActionType::AddLatex ? !undo : undo;
        const auto entry = selection_.find(action.pageIndex);
        if (entry != selection_.end()) {
            mapSingle(entry->second.latexes, action.pageIndex, action.index, inserted);
        }
        break;
    }
    case HistoryActionType::UpdateText:
    case HistoryActionType::UpdateLatex:
        // In-place update at the same position: every selected index still
        // names the same object.
        break;
    default:
        // An action this mapping does not know: fail safe.
        mapped = false;
        break;
    }

    if (!mapped) {
        selection_.clear();
    }
    if (!SameSelectionMap(before, selection_)) {
        emit SelectionChanged();
    }
}

const Document& QtDocumentController::DocumentRef() const {
    static const Document kEmpty {};
    return session_ != nullptr ? session_->document : kEmpty;
}

Page* QtDocumentController::PageAt(std::size_t pageIndex) {
    if (session_ == nullptr || pageIndex >= session_->document.PageCount()) {
        return nullptr;
    }
    return &session_->document.PageAt(pageIndex);
}

const Page* QtDocumentController::PageAt(std::size_t pageIndex) const {
    if (session_ == nullptr || pageIndex >= session_->document.PageCount()) {
        return nullptr;
    }
    return &session_->document.PageAt(pageIndex);
}

// --- strokes ----------------------------------------------------------------

namespace {

float ClampPressure(float pressure) {
    return std::isfinite(pressure) ? std::clamp(pressure, 0.0f, 1.0f) : 0.5f;
}

}  // namespace

void QtDocumentController::BeginStroke(std::size_t pageIndex, Vec2 point, StrokeSampling sampling,
    std::optional<float> pressure) {
    FinishInteraction();
    pendingStroke_.reset();
    if (PageAt(pageIndex) == nullptr) {
        return;
    }

    PendingStrokeState pending;
    pending.pageIndex = pageIndex;
    pending.stroke.style = strokeStyle_;
    pending.stroke.smoothing = input_.strokeSmoothing;
    pending.stroke.sampling = sampling;
    pending.stroke.points.push_back(point);
    if (pressure.has_value()) {
        pending.stroke.pressures.push_back(ClampPressure(*pressure));
    }
    pendingStroke_ = std::move(pending);
}

void QtDocumentController::ExtendStroke(Vec2 point, std::optional<float> pressure) {
    if (!pendingStroke_.has_value()) {
        return;
    }
    Stroke& stroke = pendingStroke_->stroke;
    stroke.points.push_back(point);
    if (!stroke.pressures.empty()) {
        stroke.pressures.push_back(pressure.has_value() ? ClampPressure(*pressure) : stroke.pressures.back());
    }
}

void QtDocumentController::EndStroke() {
    if (!pendingStroke_.has_value() || session_ == nullptr) {
        CancelStroke();
        return;
    }

    PendingStrokeState finished = std::move(*pendingStroke_);
    pendingStroke_.reset();
    Page* page = PageAt(finished.pageIndex);
    if (page == nullptr || finished.stroke.points.empty()) {
        return;
    }

    // Same commit shape as the reference (App::EndStroke): append, push an
    // AddStroke action with its insert index, then the shared commit tail.
    session_->document.TouchPage(finished.pageIndex);
    HistoryAction action {};
    action.type = HistoryActionType::AddStroke;
    action.index = page->strokes.size();
    action.pageIndex = finished.pageIndex;
    action.stroke = std::move(finished.stroke);
    page->strokes.push_back(action.stroke);
    RecordCommit(std::move(action));
}

void QtDocumentController::CancelStroke() {
    pendingStroke_.reset();
}

const Stroke* QtDocumentController::PendingStroke() const {
    return pendingStroke_.has_value() ? &pendingStroke_->stroke : nullptr;
}

std::size_t QtDocumentController::PendingStrokePage() const {
    return pendingStroke_.has_value() ? pendingStroke_->pageIndex : 0U;
}

// --- history ----------------------------------------------------------------

bool QtDocumentController::CanUndo() const {
    return session_ != nullptr && !session_->undoActions.empty();
}

bool QtDocumentController::CanRedo() const {
    return session_ != nullptr && !session_->redoActions.empty();
}

bool QtDocumentController::Undo() {
    // The edit is a transient preview: finish it first (committing captured
    // overlay content when a source exists, cancelling otherwise) so the undo
    // below is a history step and never an empty commit that erased the object.
    AbortTransientState();
    if (session_ == nullptr || session_->undoActions.empty()) {
        return false;
    }

    HistoryAction action = std::move(session_->undoActions.back());
    session_->undoActions.pop_back();
    if (!ApplyHistoryAction(session_->document, action, true)) {
        session_->undoActions.push_back(std::move(action));
        return false;
    }

    session_->redoActions.push_back(std::move(action));
    // An undo moves the object and page indices back exactly like the forward
    // commit did, for this view too: keep every view's selection naming the
    // same objects rather than the positions it left behind.
    ApplySelectionChange(session_->redoActions.back(), true);
    NoteCommitted(&session_->redoActions.back(), true);
    return true;
}

bool QtDocumentController::Redo() {
    AbortTransientState();
    if (session_ == nullptr || session_->redoActions.empty()) {
        return false;
    }

    HistoryAction action = std::move(session_->redoActions.back());
    session_->redoActions.pop_back();
    if (!ApplyHistoryAction(session_->document, action, false)) {
        session_->redoActions.push_back(std::move(action));
        return false;
    }

    session_->undoActions.push_back(std::move(action));
    ApplySelectionChange(session_->undoActions.back(), false);
    NoteCommitted(&session_->undoActions.back(), false);
    return true;
}

// --- object creation and text editing ---------------------------------------

std::size_t QtDocumentController::AddTextObject(std::size_t pageIndex, Vec2 topLeft, float fontSize, float width) {
    AbortTransientState();
    Page* page = PageAt(pageIndex);
    if (page == nullptr) {
        return 0U;
    }

    PageText text;
    text.id = session_->AllocateObjectId();
    text.x = topLeft.x;
    text.y = topLeft.y;
    text.width = width > 0.0f ? std::max(kMinTextWidth, width) : 0.0f;
    text.fontSize = fontSize;
    text.color = input_.objectColor;
    // Pending style from the text-format popup (CanvasInputSettings): every
    // attribute the popup exposes seeds the placeholder so the editor opens
    // already formatted.
    text.fontFamily = input_.textFontFamily;
    text.alignment = input_.textAlignment;
    text.bold = input_.textBold;
    text.italic = input_.textItalic;
    text.underline = input_.textUnderline;
    // The placeholder enters the page now (excluded from cached surfaces while
    // it is under edit); bump the epoch so a failed BeginTextEdit still leaves
    // consistent caches.
    session_->document.TouchPage(pageIndex);
    page->texts.push_back(text);
    const std::size_t index = page->texts.size() - 1U;
    if (BeginTextEdit(pageIndex, index)) {
        edit_->creates = true;
    }
    return index;
}

std::size_t QtDocumentController::AddLatexObject(std::size_t pageIndex, Vec2 topLeft, float fontSize) {
    AbortTransientState();
    Page* page = PageAt(pageIndex);
    if (page == nullptr) {
        return 0U;
    }

    PageLatex latex;
    latex.id = session_->AllocateObjectId();
    latex.x = topLeft.x;
    latex.y = topLeft.y;
    latex.fontSize = fontSize;
    latex.color = input_.objectColor;
    session_->document.TouchPage(pageIndex);
    page->latexes.push_back(latex);
    const std::size_t index = page->latexes.size() - 1U;
    if (BeginLatexEdit(pageIndex, index)) {
        edit_->creates = true;
    }
    return index;
}

bool QtDocumentController::BeginTextEdit(std::size_t pageIndex, std::size_t textIndex) {
    AbortTransientState();
    Page* page = PageAt(pageIndex);
    if (page == nullptr || textIndex >= page->texts.size()) {
        return false;
    }

    EditSession edit;
    edit.kind = EditSession::Kind::Text;
    edit.pageIndex = pageIndex;
    edit.objectId = page->texts[textIndex].id;
    edit.textBefore = page->texts[textIndex];
    edit.text = edit.textBefore;
    edit_ = std::move(edit);
    emit EditStateChanged();
    return true;
}

const PageText* QtDocumentController::EditingTextObject() const {
    if (!EditingText()) {
        return nullptr;
    }
    return &edit_->text;
}

void QtDocumentController::FitEditingText(const PageText& edited, float maxAutoWidth) {
    if (!EditingText()) {
        return;
    }
    PageText next = edit_->text;
    next.content = edited.content;
    next.styleSpans = edited.styleSpans;
    next.fontSize = edited.fontSize;
    next.color = edited.color;
    next.fontFamily = edited.fontFamily;
    next.bold = edited.bold;
    next.italic = edited.italic;
    next.underline = edited.underline;
    edit_->text = text::FitTextBox(edit_->text, std::move(next), maxAutoWidth);
}

void QtDocumentController::SetEditingTextAlignment(TextAlignment alignment) {
    if (EditingText()) {
        edit_->text.alignment = alignment;
    }
}

bool QtDocumentController::BeginLatexEdit(std::size_t pageIndex, std::size_t latexIndex) {
    AbortTransientState();
    Page* page = PageAt(pageIndex);
    if (page == nullptr || latexIndex >= page->latexes.size()) {
        return false;
    }

    EditSession edit;
    edit.kind = EditSession::Kind::LaTeX;
    edit.pageIndex = pageIndex;
    edit.objectId = page->latexes[latexIndex].id;
    edit.latexBefore = page->latexes[latexIndex];
    edit_ = std::move(edit);
    emit EditStateChanged();
    return true;
}

const PageLatex* QtDocumentController::EditingLatexObject() const {
    if (!EditingLatex()) {
        return nullptr;
    }
    return &edit_->latexBefore;
}

std::size_t QtDocumentController::EditingPageIndex() const {
    return edit_.has_value() ? edit_->pageIndex : currentPage_;
}

std::optional<std::size_t> QtDocumentController::EditingTextIndex() const {
    if (!EditingText()) {
        return std::nullopt;
    }
    const Page* page = PageAt(edit_->pageIndex);
    if (page == nullptr) {
        return std::nullopt;
    }
    return FindTextIndexById(*page, edit_->objectId);
}

std::optional<std::size_t> QtDocumentController::EditingLatexIndex() const {
    if (!EditingLatex()) {
        return std::nullopt;
    }
    const Page* page = PageAt(edit_->pageIndex);
    if (page == nullptr) {
        return std::nullopt;
    }
    return FindLatexIndexById(*page, edit_->objectId);
}

void QtDocumentController::CommitTextEdit(PageText edited) {
    if (!EditingText() || session_ == nullptr) {
        CancelTextEdit();
        return;
    }

    const EditSession session = std::move(*edit_);
    edit_.reset();

    Page* page = PageAt(session.pageIndex);
    const std::optional<std::size_t> located =
        page != nullptr ? FindTextIndexById(*page, session.objectId) : std::nullopt;
    if (page == nullptr || !located.has_value()) {
        emit EditStateChanged();
        return;
    }
    const std::size_t textIndex = *located;

    // The session owns the box (FitEditingText grew it while it was typed);
    // the edit brings content and spans, and the box is fitted to them once
    // more so content that changed since the last fit keeps the anchor.
    PageText& stored = page->texts[textIndex];
    if (edited.id == 0U) {
        edited.id = stored.id;
    }
    edited.x = session.text.x;
    edited.y = session.text.y;
    edited.width = session.text.width;

    HistoryAction action {};
    bool changed = false;
    if (edited.content.empty()) {
        session_->document.TouchPage(session.pageIndex);
        page->texts.erase(page->texts.begin() + static_cast<std::ptrdiff_t>(textIndex));
        if (!session.creates) {
            action.type = HistoryActionType::RemoveText;
            action.pageIndex = session.pageIndex;
            action.index = textIndex;
            action.text = session.textBefore;
            changed = true;
        }
    } else {
        edited = text::FitTextBox(session.text, text::NormalizeCommittedText(edited), 0.0f);
        session_->document.TouchPage(session.pageIndex);
        page->texts[textIndex] = edited;
        if (session.creates) {
            action.type = HistoryActionType::AddText;
            action.pageIndex = session.pageIndex;
            action.index = textIndex;
            action.text = edited;
            changed = true;
        } else if (!PageTextEqual(session.textBefore, edited)) {
            action.type = HistoryActionType::UpdateText;
            action.pageIndex = session.pageIndex;
            action.index = textIndex;
            action.text = session.textBefore;
            action.replacementText = edited;
            changed = true;
        }
    }

    if (changed) {
        // An empty commit removes an existing text: later indices shift down,
        // so this view's own selection moves with them too.
        ApplySelectionChange(action, false);
        RecordCommit(std::move(action));
    }
    emit EditStateChanged();
}

void QtDocumentController::CancelTextEdit() {
    if (!EditingText()) {
        return;
    }
    const EditSession session = std::move(*edit_);
    edit_.reset();
    // A cancelled creation removes its placeholder again (the reference erases
    // an object created by the cancelled edit); nothing was recorded in history.
    if (session.creates && session_ != nullptr) {
        Page* page = PageAt(session.pageIndex);
        const std::optional<std::size_t> located =
            page != nullptr ? FindTextIndexById(*page, session.objectId) : std::nullopt;
        if (located.has_value()) {
            session_->document.TouchPage(session.pageIndex);
            page->texts.erase(page->texts.begin() + static_cast<std::ptrdiff_t>(*located));
        }
    }
    emit EditStateChanged();
}

void QtDocumentController::CommitLatexEdit(const QString& source) {
    if (!EditingLatex() || session_ == nullptr) {
        CancelLatexEdit();
        return;
    }

    const EditSession session = std::move(*edit_);
    edit_.reset();

    Page* page = PageAt(session.pageIndex);
    const std::optional<std::size_t> located =
        page != nullptr ? FindLatexIndexById(*page, session.objectId) : std::nullopt;
    if (page == nullptr || !located.has_value()) {
        emit EditStateChanged();
        return;
    }
    const std::size_t latexIndex = *located;

    PageLatex edited = page->latexes[latexIndex];
    edited.id = session.latexBefore.id;
    edited.content = source.toStdU16String();

    HistoryAction action {};
    bool changed = false;
    if (edited.content.empty()) {
        session_->document.TouchPage(session.pageIndex);
        page->latexes.erase(page->latexes.begin() + static_cast<std::ptrdiff_t>(latexIndex));
        if (!session.creates) {
            action.type = HistoryActionType::RemoveLatex;
            action.pageIndex = session.pageIndex;
            action.index = latexIndex;
            action.latex = session.latexBefore;
            changed = true;
        }
    } else {
        session_->document.TouchPage(session.pageIndex);
        page->latexes[latexIndex] = edited;
        if (session.creates) {
            action.type = HistoryActionType::AddLatex;
            action.pageIndex = session.pageIndex;
            action.index = latexIndex;
            action.latex = edited;
            changed = true;
        } else if (!PageLatexEqual(session.latexBefore, edited)) {
            action.type = HistoryActionType::UpdateLatex;
            action.pageIndex = session.pageIndex;
            action.index = latexIndex;
            action.latex = session.latexBefore;
            action.replacementLatex = edited;
            changed = true;
        }
    }

    if (changed) {
        ApplySelectionChange(action, false);
        RecordCommit(std::move(action));
    }
    emit EditStateChanged();
}

void QtDocumentController::CancelLatexEdit() {
    if (!EditingLatex()) {
        return;
    }
    const EditSession session = std::move(*edit_);
    edit_.reset();
    if (session.creates && session_ != nullptr) {
        Page* page = PageAt(session.pageIndex);
        const std::optional<std::size_t> located =
            page != nullptr ? FindLatexIndexById(*page, session.objectId) : std::nullopt;
        if (located.has_value()) {
            session_->document.TouchPage(session.pageIndex);
            page->latexes.erase(page->latexes.begin() + static_cast<std::ptrdiff_t>(*located));
        }
    }
    emit EditStateChanged();
}

// --- selection, page gestures and erase -------------------------------------

bool QtDocumentController::HasSelection() const {
    for (const auto& entry : selection_) {
        if (!entry.second.Empty()) {
            return true;
        }
    }
    return false;
}

const ui::PageSelection& QtDocumentController::SelectionFor(std::size_t pageIndex) const {
    static const ui::PageSelection kEmpty {};
    const auto entry = selection_.find(pageIndex);
    return entry != selection_.end() ? entry->second : kEmpty;
}

const std::map<std::size_t, ui::PageSelection>& QtDocumentController::Selections() const {
    return selection_;
}

void QtDocumentController::ClearSelection() {
    selection_.clear();
    emit SelectionChanged();
}

namespace {

std::vector<std::size_t>& SelectedIndices(ui::PageSelection& selection, ui::ObjectKind kind) {
    switch (kind) {
    case ui::ObjectKind::Stroke:
        return selection.strokes;
    case ui::ObjectKind::Image:
        return selection.images;
    case ui::ObjectKind::Text:
        return selection.texts;
    case ui::ObjectKind::Latex:
        break;
    }
    return selection.latexes;
}

}  // namespace

void QtDocumentController::AddObjectToSelection(const ui::ObjectRef& object) {
    SelectedIndices(selection_[object.pageIndex], object.kind).push_back(object.objectIndex);
    emit SelectionChanged();
}

void QtDocumentController::SelectObjects(std::size_t pageIndex, ui::PageSelection selection) {
    if (selection.Empty()) {
        selection_.erase(pageIndex);
    } else {
        selection_[pageIndex] = std::move(selection);
    }
    emit SelectionChanged();
}

void QtDocumentController::ToggleObjectInSelection(const ui::ObjectRef& object) {
    std::erase_if(selection_, [&](const auto& entry) { return entry.first != object.pageIndex; });
    ui::PageSelection& selection = selection_[object.pageIndex];
    selection.pdfText.clear();  // a page never carries objects and PDF text
    std::vector<std::size_t>& indices = SelectedIndices(selection, object.kind);
    if (const auto found = std::find(indices.begin(), indices.end(), object.objectIndex); found != indices.end()) {
        indices.erase(found);
    } else {
        // Ascending, like the indices a marquee/lasso commit produces.
        indices.insert(std::lower_bound(indices.begin(), indices.end(), object.objectIndex), object.objectIndex);
    }
    if (selection.Empty()) {
        selection_.erase(object.pageIndex);
    }
    emit SelectionChanged();
}

void QtDocumentController::AddToSelection(std::size_t pageIndex, ui::PageSelection selection) {
    std::erase_if(selection_, [&](const auto& entry) { return entry.first != pageIndex; });
    ui::PageSelection& merged = selection_[pageIndex];
    if (!selection.pdfText.empty() || (!merged.pdfText.empty() && !selection.Empty())) {
        merged = std::move(selection);
    } else {
        const auto unite = [](std::vector<std::size_t>& into, const std::vector<std::size_t>& added) {
            into.insert(into.end(), added.begin(), added.end());
            std::sort(into.begin(), into.end());
            into.erase(std::unique(into.begin(), into.end()), into.end());
        };
        unite(merged.strokes, selection.strokes);
        unite(merged.images, selection.images);
        unite(merged.texts, selection.texts);
        unite(merged.latexes, selection.latexes);
    }
    if (merged.Empty()) {
        selection_.erase(pageIndex);
    }
    emit SelectionChanged();
}

void QtDocumentController::BeginPageGesture(std::size_t pageIndex) {
    CancelPageGesture();
    if (PageAt(pageIndex) == nullptr) {
        return;
    }
    PageGesture gesture;
    gesture.pageIndex = pageIndex;
    gesture_ = std::move(gesture);
}

void QtDocumentController::CaptureGestureSelection(const Page& page, const ui::PageSelection& selection) {
    if (!gesture_.has_value()) {
        return;
    }
    PageGesture& gesture = *gesture_;
    for (const std::size_t index : selection.strokes) {
        if (index < page.strokes.size() && gesture.insertedStrokes.find(index) == gesture.insertedStrokes.end()) {
            gesture.beforeStrokes.try_emplace(index, page.strokes[index]);
        }
    }
    for (const std::size_t index : selection.images) {
        if (index < page.images.size() && gesture.insertedImages.find(index) == gesture.insertedImages.end()) {
            gesture.beforeImages.try_emplace(index, page.images[index]);
        }
    }
    for (const std::size_t index : selection.texts) {
        if (index < page.texts.size() && gesture.insertedTexts.find(index) == gesture.insertedTexts.end()) {
            gesture.beforeTexts.try_emplace(index, page.texts[index]);
        }
    }
    for (const std::size_t index : selection.latexes) {
        if (index < page.latexes.size() && gesture.insertedLatexes.find(index) == gesture.insertedLatexes.end()) {
            gesture.beforeLatexes.try_emplace(index, page.latexes[index]);
        }
    }
}

std::optional<QtDocumentController::PdfTextRequest> QtDocumentController::PdfTextRequestFor(
    std::size_t pageIndex) const {
    const Page* page = PageAt(pageIndex);
    if (page == nullptr || pdfBackend_ == nullptr) {
        return std::nullopt;
    }
    const Document::PdfSource* pdfSource = DocumentRef().PdfSourceAtIndex(page->sourcePdfSourceIndex);
    if (pdfSource == nullptr || page->sourcePdfPageIndex < 0
        || !pdfSource->pdfData || pdfSource->pdfData->empty()) {
        return std::nullopt;
    }
    const int quarterTurns = static_cast<int>(std::lround(page->rotationDegrees / 90.0f)) & 3;
    // Boxes come back in source-page space; the page already swapped its
    // frame, so the source dims are the swapped-back page dims.
    return PdfTextRequest {
        PdfTextCacheKey { pdfSource->pdfData, static_cast<std::size_t>(page->sourcePdfPageIndex), quarterTurns },
        pdfSource->pdfData,
        (quarterTurns % 2 != 0) ? page->height : page->width,
        (quarterTurns % 2 != 0) ? page->width : page->height,
    };
}

std::optional<std::vector<PdfTextCharBox>> QtDocumentController::ExtractPdfText(
    const PdfiumBackend& backend, const PdfTextRequest& request) {
    std::optional<std::vector<PdfTextCharBox>> boxes = backend.ExtractTextCharBoxes(request.bytes, request.key.sourcePage);
    if (!boxes.has_value() || request.key.quarterTurns == 0) {
        return boxes;
    }
    const auto rotate = [&request](float& left, float& top, float& right, float& bottom) {
        const Vec2 tl = RotatePointQuarterTurn(
            { left, top }, request.sourceWidth, request.sourceHeight, request.key.quarterTurns);
        const Vec2 br = RotatePointQuarterTurn(
            { right, bottom }, request.sourceWidth, request.sourceHeight, request.key.quarterTurns);
        left = std::min(tl.x, br.x);
        right = std::max(tl.x, br.x);
        top = std::min(tl.y, br.y);
        bottom = std::max(tl.y, br.y);
    };
    for (PdfTextCharBox& box : *boxes) {
        rotate(box.left, box.top, box.right, box.bottom);
        rotate(box.highlightLeft, box.highlightTop, box.highlightRight, box.highlightBottom);
    }
    return boxes;
}

const std::vector<PdfTextCharBox>* QtDocumentController::CachedPdfText(const PdfTextCacheKey& key) const {
    const auto cached = pdfTextCache_.find(key);
    if (cached == pdfTextCache_.end()) {
        return nullptr;
    }
    cached->second.lastUse = ++pdfTextCacheTick_;
    return &cached->second.boxes;
}

const std::vector<PdfTextCharBox>* QtDocumentController::StorePdfText(
    const PdfTextCacheKey& key, std::vector<PdfTextCharBox> boxes) const {
    // Extraction reads the whole PDF text page (PDFium text-page walk), so
    // hit-testing without this cache cost ~10 ms per probe.
    if (pdfTextCache_.size() >= kPdfTextCacheCapacity) {
        const auto leastRecent = std::min_element(pdfTextCache_.begin(), pdfTextCache_.end(),
            [](const auto& a, const auto& b) { return a.second.lastUse < b.second.lastUse; });
        if (leastRecent != pdfTextCache_.end()) {
            pdfTextCache_.erase(leastRecent);
        }
    }
    // Extraction output moves straight into the cache instead of being copied.
    const auto inserted = pdfTextCache_.emplace(key, PdfTextCacheEntry { std::move(boxes), ++pdfTextCacheTick_ });
    return &inserted.first->second.boxes;
}

const std::vector<PdfTextCharBox>* QtDocumentController::PdfTextCharBoxesFor(std::size_t pageIndex) const {
    const std::optional<PdfTextRequest> request = PdfTextRequestFor(pageIndex);
    if (!request.has_value()) {
        return nullptr;
    }
    if (const std::vector<PdfTextCharBox>* cached = CachedPdfText(request->key); cached != nullptr) {
        return cached;
    }
    ++pdfTextExtractionCount_;
    std::optional<std::vector<PdfTextCharBox>> extracted = ExtractPdfText(*pdfBackend_, *request);
    if (!extracted.has_value()) {
        return nullptr;
    }
    return StorePdfText(request->key, std::move(*extracted));
}

const std::vector<PdfTextCharBox>* QtDocumentController::PdfTextCharBoxesIfReady(std::size_t pageIndex) {
    std::optional<PdfTextRequest> request = PdfTextRequestFor(pageIndex);
    if (!request.has_value()) {
        return nullptr;
    }
    if (const std::vector<PdfTextCharBox>* cached = CachedPdfText(request->key); cached != nullptr) {
        return cached;
    }
    if (!pdfTextPending_.insert(request->key).second) {
        return nullptr;
    }
    ++pdfTextExtractionCount_;
    // The task owns the source bytes; the backend outlives it (the destructor
    // waits for the pool).  PDFium calls serialize inside the backend.
    const PdfiumBackend* backend = pdfBackend_.get();
    pdfTextWorker_.start([this, backend, request = std::move(*request)]() {
        std::optional<std::vector<PdfTextCharBox>> extracted = ExtractPdfText(*backend, request);
        QMetaObject::invokeMethod(this,
            [this, key = request.key, extracted = std::move(extracted)]() mutable {
                pdfTextPending_.erase(key);
                if (CachedPdfText(key) == nullptr) {
                    // A page PDFium cannot read has no selectable text; caching
                    // that stops the hover probe from queueing it again.
                    StorePdfText(key, extracted.has_value() ? std::move(*extracted) : std::vector<PdfTextCharBox> {});
                }
                emit PdfTextReady();
            },
            Qt::QueuedConnection);
    });
    return nullptr;
}

bool QtDocumentController::HasSelectedPdfText() const {
    for (const auto& [pageIndex, selection] : selection_) {
        if (!selection.pdfText.empty()) {
            return true;
        }
    }
    return false;
}

QString QtDocumentController::SelectedPdfText() const {
    // App::CopyPdfTextSelectionToClipboard (Clipboard.cpp:73-113): characters
    // are emitted in document order.  PDFium marks line ends with real \r/\n
    // chars; they normalize to a single '\n'.  Where a PDF supplies no line
    // markers at all, the geometric check stays as the fallback: a line break
    // is inserted when the next box sits well below the previous one or wraps
    // back to the left.
    const auto isLineBreak = [](std::uint32_t unicode) {
        return unicode == static_cast<std::uint32_t>(L'\r') || unicode == static_cast<std::uint32_t>(L'\n');
    };
    std::u16string text;
    const PdfTextCharBox* previousBox = nullptr;
    for (const auto& [pageIndex, selection] : selection_) {
        for (const PdfTextCharBox& box : selection.pdfText) {
            if (isLineBreak(box.unicode)) {
                // A \r\n pair collapses to one break.
                if (previousBox == nullptr || !isLineBreak(previousBox->unicode)) {
                    text.push_back(L'\n');
                }
            } else {
                // Whitespace carries a word gap at a degenerate box and is no
                // layout anchor: a zero-width space left of the previous
                // glyph would trip the wrap-back check as a phantom break.
                const bool whitespace = box.unicode == static_cast<std::uint32_t>(L' ')
                    || box.unicode == static_cast<std::uint32_t>(L'\t');
                if (previousBox != nullptr && !whitespace && !isLineBreak(previousBox->unicode)) {
                    const float previousHeight = previousBox->bottom - previousBox->top;
                    const float currentHeight = box.bottom - box.top;
                    const float lineBreakThreshold = std::max(previousHeight, currentHeight) * 0.5f;
                    if (box.top > previousBox->bottom + lineBreakThreshold
                        || box.left + (box.right - box.left) * 0.5f < previousBox->left) {
                        text.push_back(L'\n');
                    }
                }
                AppendPdfUnicode(text, box.unicode);
            }
            previousBox = &box;
        }
    }
    return QString::fromStdU16String(text);
}


Page* QtDocumentController::GesturePage() {
    return gesture_.has_value() ? PageAt(gesture_->pageIndex) : nullptr;
}

std::optional<HistoryAction> QtDocumentController::BuildPageGestureAction() const {
    if (!gesture_.has_value() || session_ == nullptr) {
        return std::nullopt;
    }
    const Page* page = PageAt(gesture_->pageIndex);
    if (page == nullptr) {
        return std::nullopt;
    }
    const PageGesture& gesture = *gesture_;
    PageObjectSet before {};
    PageObjectSet after {};

    // Compare only the objects this gesture captured: an object the gesture
    // never touched (or one it restored to its start state) is not recorded,
    // replacing the former whole-page PageEqual check.
    const auto appendUpdates = [](const auto& beforeMap, const auto& current,
        auto& beforeIndices, auto& beforeObjects,
        auto& afterIndices, auto& afterObjects, const auto& equal) {
        for (const auto& [index, object] : beforeMap) {
            if (index >= current.size() || equal(object, current[index])) {
                continue;
            }
            beforeIndices.push_back(index);
            beforeObjects.push_back(object);
            afterIndices.push_back(index);
            afterObjects.push_back(current[index]);
        }
    };
    appendUpdates(gesture.beforeStrokes, page->strokes,
        before.strokeIndices, before.strokes,
        after.strokeIndices, after.strokes, StrokeEqual);
    appendUpdates(gesture.beforeImages, page->images,
        before.imageIndices, before.images,
        after.imageIndices, after.images, PageImageEqual);
    appendUpdates(gesture.beforeTexts, page->texts,
        before.textIndices, before.texts,
        after.textIndices, after.texts, PageTextEqual);
    appendUpdates(gesture.beforeLatexes, page->latexes,
        before.latexIndices, before.latexes,
        after.latexIndices, after.latexes, PageLatexEqual);

    // Erased objects never pass through a page gesture: QtDocumentController::
    // CommitErase erases a whole drag (across pages) and records its own
    // ReplaceObjects action.  Cloned objects belong to the after side only.
    for (const std::size_t index : gesture.insertedStrokes) {
        if (index < page->strokes.size()) {
            after.strokeIndices.push_back(index);
            after.strokes.push_back(page->strokes[index]);
        }
    }
    for (const std::size_t index : gesture.insertedImages) {
        if (index < page->images.size()) {
            after.imageIndices.push_back(index);
            after.images.push_back(page->images[index]);
        }
    }
    for (const std::size_t index : gesture.insertedTexts) {
        if (index < page->texts.size()) {
            after.textIndices.push_back(index);
            after.texts.push_back(page->texts[index]);
        }
    }
    for (const std::size_t index : gesture.insertedLatexes) {
        if (index < page->latexes.size()) {
            after.latexIndices.push_back(index);
            after.latexes.push_back(page->latexes[index]);
        }
    }
    if (before.Empty() && after.Empty()) {
        return std::nullopt;
    }
    HistoryAction action {};
    action.type = HistoryActionType::ReplaceObjects;
    action.pageIndices = { gesture.pageIndex };
    action.beforeObjects.push_back(std::move(before));
    action.afterObjects.push_back(std::move(after));
    return action;
}

void QtDocumentController::CommitPageGesture() {
    if (!gesture_.has_value()) {
        return;
    }
    const std::size_t pageIndex = gesture_->pageIndex;
    std::optional<HistoryAction> action = BuildPageGestureAction();
    gesture_.reset();
    if (!action.has_value()) {
        return;
    }

    // The page was mutated in place during the gesture (each sample touched
    // excluded objects only, so no epoch was needed mid-flight); the commit
    // makes the change visible to renderer caches.
    session_->document.TouchPage(pageIndex);
    // One transaction per gesture; only the affected objects are retained.
    RecordCommit(std::move(*action));
}

void QtDocumentController::CancelPageGesture() {
    if (!gesture_.has_value()) {
        return;
    }
    const std::size_t pageIndex = gesture_->pageIndex;
    std::optional<HistoryAction> action = BuildPageGestureAction();
    gesture_.reset();
    if (!action.has_value()) {
        return;
    }
    Page* page = PageAt(pageIndex);
    if (page == nullptr) {
        return;
    }
    // Restore without TouchPage: the page returns to the state renderer caches
    // already hold, so surfaces and thumbnails need no invalidation.
    static_cast<void>(ApplyPageObjectDelta(
        *page, action->beforeObjects.front(), action->afterObjects.front(), true));
    // The restore does not bump the page epoch; every view must still drop
    // bounds measured from the gesture's in-place state.
    TouchTransient(pageIndex);
}

void QtDocumentController::MoveSelectionBy(std::size_t pageIndex, Vec2 delta) {
    Page* page = GesturePage();
    if (page == nullptr || (delta.x == 0.0f && delta.y == 0.0f)) {
        return;
    }
    PageGesture& gesture = *gesture_;
    PageGesture::MoveBounds& moveBounds = gesture.moveBounds;
    const ui::PageSelection& selection = SelectionFor(pageIndex);
    // Snapshot the moved objects before the first mutation.
    CaptureGestureSelection(*page, selection);

    // First move of the gesture measures every selected object's bounds once;
    // later samples reuse them and translate by the applied delta.  Without
    // this each pointer event re-scans every selected stroke's points and
    // re-runs text/LaTeX measurement just to clamp the delta.
    if (!moveBounds.built) {
        moveBounds.strokes.clear();
        moveBounds.images.clear();
        moveBounds.texts.clear();
        moveBounds.latexes.clear();
        for (const std::size_t index : selection.strokes) {
            ui::SelectionBounds bounds {};
            if (index < page->strokes.size()) {
                bounds.valid = ui::StrokeBounds(
                    page->strokes[index], &bounds.left, &bounds.top, &bounds.right, &bounds.bottom);
            }
            moveBounds.strokes.push_back(bounds);
        }
        for (const std::size_t index : selection.images) {
            ui::SelectionBounds bounds {};
            if (index < page->images.size()) {
                for (const Vec2& corner : ui::ImageCorners(page->images[index])) {
                    if (!bounds.valid) {
                        bounds = ui::SelectionBounds { corner.x, corner.y, corner.x, corner.y, true };
                        continue;
                    }
                    bounds.left = std::min(bounds.left, corner.x);
                    bounds.top = std::min(bounds.top, corner.y);
                    bounds.right = std::max(bounds.right, corner.x);
                    bounds.bottom = std::max(bounds.bottom, corner.y);
                }
            }
            moveBounds.images.push_back(bounds);
        }
        for (const std::size_t index : selection.texts) {
            ui::SelectionBounds bounds {};
            if (index < page->texts.size()) {
                const PageText& text = page->texts[index];
                const text::QtTextBounds textBounds = text::MeasurePageTextBoundsQt(text, page->width);
                for (const Vec2& corner : ui::RotatedRectCorners(
                        textBounds.left, textBounds.top, textBounds.right, textBounds.bottom,
                        text.rotationDegrees)) {
                    if (!bounds.valid) {
                        bounds = ui::SelectionBounds { corner.x, corner.y, corner.x, corner.y, true };
                        continue;
                    }
                    bounds.left = std::min(bounds.left, corner.x);
                    bounds.top = std::min(bounds.top, corner.y);
                    bounds.right = std::max(bounds.right, corner.x);
                    bounds.bottom = std::max(bounds.bottom, corner.y);
                }
            }
            moveBounds.texts.push_back(bounds);
        }
        for (const std::size_t index : selection.latexes) {
            ui::SelectionBounds bounds {};
            if (index < page->latexes.size()) {
                const PageLatex& latex = page->latexes[index];
                const ui::LatexBounds latexBounds = ui::MeasurePageLatexBounds(latex, page->width);
                for (const Vec2& corner : ui::RotatedRectCorners(
                        latexBounds.left, latexBounds.top, latexBounds.right, latexBounds.bottom,
                        latex.rotationDegrees)) {
                    if (!bounds.valid) {
                        bounds = ui::SelectionBounds { corner.x, corner.y, corner.x, corner.y, true };
                        continue;
                    }
                    bounds.left = std::min(bounds.left, corner.x);
                    bounds.top = std::min(bounds.top, corner.y);
                    bounds.right = std::max(bounds.right, corner.x);
                    bounds.bottom = std::max(bounds.bottom, corner.y);
                }
            }
            moveBounds.latexes.push_back(bounds);
        }
        moveBounds.built = true;
    }

    // Clamps `delta` against the cached bounds and keeps them current by
    // translating with whatever was actually applied.
    bool mutated = false;
    const auto clampedDelta = [this, page](std::size_t slot, const std::vector<ui::SelectionBounds>& bounds, Vec2 delta) {
        const ui::SelectionBounds& b = bounds[slot];
        if (!b.valid) {
            return Vec2 {};
        }
        return Vec2 {
            std::clamp(delta.x, -b.left, page->width - b.right),
            std::clamp(delta.y, -b.top, page->height - b.bottom),
        };
    };
    const auto advance = [](ui::SelectionBounds& b, Vec2 applied) {
        b.left += applied.x;
        b.right += applied.x;
        b.top += applied.y;
        b.bottom += applied.y;
    };

    for (std::size_t slot = 0; slot < selection.strokes.size(); ++slot) {
        const std::size_t index = selection.strokes[slot];
        if (index >= page->strokes.size() || slot >= moveBounds.strokes.size()) {
            continue;
        }
        const Vec2 clamped = clampedDelta(slot, moveBounds.strokes, delta);
        if (clamped.x == 0.0f && clamped.y == 0.0f) {
            continue;
        }
        ui::TranslateStrokePoints(page->strokes[index], clamped);
        advance(moveBounds.strokes[slot], clamped);
        mutated = true;
    }
    for (std::size_t slot = 0; slot < selection.images.size(); ++slot) {
        const std::size_t index = selection.images[slot];
        if (index >= page->images.size() || slot >= moveBounds.images.size()) {
            continue;
        }
        const Vec2 clamped = clampedDelta(slot, moveBounds.images, delta);
        if (clamped.x == 0.0f && clamped.y == 0.0f) {
            continue;
        }
        page->images[index].x += clamped.x;
        page->images[index].y += clamped.y;
        advance(moveBounds.images[slot], clamped);
        mutated = true;
    }
    for (std::size_t slot = 0; slot < selection.texts.size(); ++slot) {
        const std::size_t index = selection.texts[slot];
        if (index >= page->texts.size() || slot >= moveBounds.texts.size()) {
            continue;
        }
        const Vec2 clamped = clampedDelta(slot, moveBounds.texts, delta);
        if (clamped.x == 0.0f && clamped.y == 0.0f) {
            continue;
        }
        page->texts[index].x += clamped.x;
        page->texts[index].y += clamped.y;
        advance(moveBounds.texts[slot], clamped);
        mutated = true;
    }
    for (std::size_t slot = 0; slot < selection.latexes.size(); ++slot) {
        const std::size_t index = selection.latexes[slot];
        if (index >= page->latexes.size() || slot >= moveBounds.latexes.size()) {
            continue;
        }
        const Vec2 clamped = clampedDelta(slot, moveBounds.latexes, delta);
        if (clamped.x == 0.0f && clamped.y == 0.0f) {
            continue;
        }
        page->latexes[index].x += clamped.x;
        page->latexes[index].y += clamped.y;
        advance(moveBounds.latexes[slot], clamped);
        mutated = true;
    }
    if (mutated) {
        TouchTransient(pageIndex);
    }
}

bool QtDocumentController::CloneSelection(std::size_t pageIndex) {
    Page* page = GesturePage();
    if (page == nullptr) {
        return false;
    }
    ui::PageSelection clones {};
    const ui::PageSelection& selection = SelectionFor(pageIndex);
    // Copy first, then append: a push_back of the source element straight out
    // of the same vector can invalidate the argument on reallocation.
    for (const std::size_t index : selection.strokes) {
        if (index >= page->strokes.size()) {
            continue;
        }
        Stroke clone = page->strokes[index];
        clones.strokes.push_back(page->strokes.size());
        gesture_->insertedStrokes.insert(clones.strokes.back());
        page->strokes.push_back(std::move(clone));
    }
    for (const std::size_t index : selection.images) {
        if (index >= page->images.size()) {
            continue;
        }
        PageImage clone = page->images[index];
        clones.images.push_back(page->images.size());
        gesture_->insertedImages.insert(clones.images.back());
        page->images.push_back(std::move(clone));
    }
    for (const std::size_t index : selection.texts) {
        if (index >= page->texts.size()) {
            continue;
        }
        PageText clone = page->texts[index];
        clone.id = session_->AllocateObjectId();
        clones.texts.push_back(page->texts.size());
        gesture_->insertedTexts.insert(clones.texts.back());
        page->texts.push_back(std::move(clone));
    }
    for (const std::size_t index : selection.latexes) {
        if (index >= page->latexes.size()) {
            continue;
        }
        PageLatex clone = page->latexes[index];
        clone.id = session_->AllocateObjectId();
        clones.latexes.push_back(page->latexes.size());
        gesture_->insertedLatexes.insert(clones.latexes.back());
        page->latexes.push_back(std::move(clone));
    }
    if (clones.Empty()) {
        return false;
    }
    selection_[pageIndex] = std::move(clones);
    // The clones are recorded as insertions, so the commit keeps them even if
    // the pointer never moves afterwards.
    TouchTransient(pageIndex);
    return true;
}

void QtDocumentController::TransformSelection(std::size_t pageIndex, const ui::SelectionTransform& transform) {
    Page* page = GesturePage();
    if (page == nullptr || !transform.from.valid) {
        return;
    }

    // Absolute, not cumulative: every update restores the captured objects and
    // re-applies the transform, so repeated UpdateTransform calls cannot drift.
    // Only the selected objects are captured and restored — copying the whole
    // page per pointer event deep-copied every unselected stroke, image raster
    // and text run, which dominated the gesture on dense pages.
    const ui::PageSelection& selection = SelectionFor(pageIndex);
    CaptureGestureSelection(*page, selection);
    for (const std::size_t index : selection.strokes) {
        if (const auto found = gesture_->beforeStrokes.find(index); found != gesture_->beforeStrokes.end()) {
            page->strokes[index] = found->second;
        }
    }
    for (const std::size_t index : selection.images) {
        if (const auto found = gesture_->beforeImages.find(index); found != gesture_->beforeImages.end()) {
            page->images[index] = found->second;
        }
    }
    for (const std::size_t index : selection.texts) {
        if (const auto found = gesture_->beforeTexts.find(index); found != gesture_->beforeTexts.end()) {
            page->texts[index] = found->second;
        }
    }
    for (const std::size_t index : selection.latexes) {
        if (const auto found = gesture_->beforeLatexes.find(index); found != gesture_->beforeLatexes.end()) {
            page->latexes[index] = found->second;
        }
    }
    if (!selection.Empty()) {
        TouchTransient(pageIndex);
    }

    // One prepared affine map per sample: the scale ratios and the rotation's
    // sin/cos used to be recomputed for every point of every selected stroke.
    const ui::PreparedSelectionTransform map =
        ui::PrepareSelectionTransform(transform.from, transform.to, transform.rotateDegrees);
    // The stabilization replays over the mapped raw points, so its spacing
    // scales with them (exact for uniform scales and rotations; the geometric
    // mean approximates a non-uniform resize).
    const float strokeSpacingScale = std::sqrt(std::abs(map.scaleX * map.scaleY));
    const float textScale = std::max(0.05f,
        (transform.to.right - transform.to.left) / std::max(1.0f, transform.from.right - transform.from.left));

    // Source bounds of the captured text/LaTeX objects, measured once per
    // gesture.  The absolute restore puts every object back before it is
    // measured, so its layout inputs (content, width, font, spans) do not
    // change between samples; only the transformed result does.  Entries are
    // per object index and come from the gesture's capture, so a selection
    // change mid-gesture cannot serve another object's box.
    const auto sourceTextBounds = [this, page](std::size_t index) -> const text::QtTextBounds& {
        auto found = gesture_->transformBounds.texts.find(index);
        if (found == gesture_->transformBounds.texts.end()) {
            const auto before = gesture_->beforeTexts.find(index);
            const text::QtTextBounds measured = before != gesture_->beforeTexts.end()
                ? text::MeasurePageTextBoundsQt(before->second, page->width)
                : text::MeasurePageTextBoundsQt(page->texts[index], page->width);
            found = gesture_->transformBounds.texts.emplace(index, measured).first;
        }
        return found->second;
    };
    const auto sourceLatexBounds = [this, page](std::size_t index) -> const ui::LatexBounds& {
        auto found = gesture_->transformBounds.latexes.find(index);
        if (found == gesture_->transformBounds.latexes.end()) {
            const auto before = gesture_->beforeLatexes.find(index);
            const ui::LatexBounds measured = before != gesture_->beforeLatexes.end()
                ? ui::MeasurePageLatexBounds(before->second, page->width)
                : ui::MeasurePageLatexBounds(page->latexes[index], page->width);
            found = gesture_->transformBounds.latexes.emplace(index, measured).first;
        }
        return found->second;
    };

    for (const std::size_t index : selection.strokes) {
        if (index >= page->strokes.size()) {
            continue;
        }
        Stroke& stroke = page->strokes[index];
        for (Vec2& point : stroke.points) {
            point = map.Map(point);
        }
        stroke.sampling.spacing *= strokeSpacingScale;
    }
    for (const std::size_t index : selection.images) {
        if (index >= page->images.size()) {
            continue;
        }
        PageImage& image = page->images[index];
        // Scale about the mapped centre: the rotated frame is not axis aligned,
        // so the rotated image keeps its own rotation and accumulates the
        // gesture's.
        const Vec2 mappedCenter = map.Map(ui::ImageCenter(image));
        image.width *= map.scaleX;
        image.height *= map.scaleY;
        image.x = mappedCenter.x - (image.width * 0.5f);
        image.y = mappedCenter.y - (image.height * 0.5f);
        image.rotationDegrees += transform.rotateDegrees;
    }
    for (const std::size_t index : selection.texts) {
        if (index >= page->texts.size()) {
            continue;
        }
        PageText& text = page->texts[index];
        const text::QtTextBounds bounds = sourceTextBounds(index);
        if (transform.rotateDegrees != 0.0f || transform.scaleTextFont) {
            // Rotation and Shift-resize keep the reference behaviour: the
            // origin follows the mapped top-left and the font scales with the
            // frame (App::UpdateTextTransform shift path, App.cpp:5032-5038).
            // Already-rotated text instead tracks its bounds centre - the
            // reference had no rotated text, and a centre-anchor keeps the
            // accumulated object rotation meaningful.
            if (std::abs(text.rotationDegrees) > 0.0001f) {
                const Vec2 boundsCenter {
                    (bounds.left + bounds.right) * 0.5f, (bounds.top + bounds.bottom) * 0.5f };
                const Vec2 mappedCenter = map.Map(boundsCenter);
                text.x += mappedCenter.x - boundsCenter.x;
                text.y += mappedCenter.y - boundsCenter.y;
            } else {
                const Vec2 mapped = map.Map({ bounds.left, bounds.top });
                text.x += mapped.x - bounds.left;
                text.y += mapped.y - bounds.top;
            }
            text.rotationDegrees += transform.rotateDegrees;
            if (transform.scaleTextFont) {
                text.fontSize = std::max(1.0f, text.fontSize * textScale);
                for (PageTextStyleSpan& span : text.styleSpans) {
                    span.style.fontSize = std::max(1.0f, span.style.fontSize * textScale);
                }
                if (text.width > 0.0f) {
                    text.width = std::max(kMinTextWidth, text.width * textScale);
                }
            }
            continue;
        }

        // Box resize (Excalidraw's e/w text handles): the box's left edge
        // follows the mapped bounds and a horizontal drag sets the width the
        // text wraps at (an auto-width text starts wrapping).  The height is
        // never set: it is always the wrapped content's, so a vertical drag
        // only carries the text along with the rest of the selection.
        const Vec2 mappedTopLeft = map.Map({ bounds.left, bounds.top });
        const Vec2 mappedBottomRight = map.Map({ bounds.right, bounds.bottom });
        const bool widthChanged = transform.to.left != transform.from.left
            || transform.to.right != transform.from.right;
        text.x += mappedTopLeft.x - bounds.left;
        text.y += mappedTopLeft.y - bounds.top;
        if (widthChanged) {
            text.width = std::max(kMinTextWidth, mappedBottomRight.x - mappedTopLeft.x);
        }
    }
    for (const std::size_t index : selection.latexes) {
        if (index >= page->latexes.size()) {
            continue;
        }
        PageLatex& object = page->latexes[index];
        const ui::LatexBounds bounds = sourceLatexBounds(index);
        // Same centre-anchor rule as text: rotated latex tracks its bounds
        // centre so the accumulated rotation stays meaningful.
        if (std::abs(object.rotationDegrees) > 0.0001f || transform.rotateDegrees != 0.0f) {
            const Vec2 boundsCenter {
                (bounds.left + bounds.right) * 0.5f, (bounds.top + bounds.bottom) * 0.5f };
            const Vec2 mappedCenter = map.Map(boundsCenter);
            object.x += mappedCenter.x - boundsCenter.x;
            object.y += mappedCenter.y - boundsCenter.y;
            object.rotationDegrees += transform.rotateDegrees;
        } else {
            const Vec2 mapped = map.Map({ bounds.left, bounds.top });
            object.x += mapped.x - bounds.left;
            object.y += mapped.y - bounds.top;
        }
        object.fontSize *= map.scaleY;
    }
}

namespace {

// One page's pending erase targets, collected before any page is mutated.
struct PendingErasePage {
    std::vector<std::size_t> strokes {};
    std::vector<std::size_t> images {};
    std::vector<std::size_t> texts {};
    std::vector<std::size_t> latexes {};
};

// Records the objects at `indices` (which the caller may pass unsorted or with
// stale duplicates) and removes them from `objects` in one compaction pass,
// instead of erasing each index and shifting the tail every time.
template <typename T>
void EraseObjectsAt(std::vector<T>& objects, std::vector<std::size_t>& indices,
    std::vector<std::size_t>& recordedIndices, std::vector<T>& recordedObjects) {
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    indices.erase(
        std::remove_if(indices.begin(), indices.end(),
            [&objects](std::size_t index) { return index >= objects.size(); }),
        indices.end());
    recordedIndices = indices;
    if (indices.empty()) {
        return;
    }
    recordedObjects.reserve(indices.size());
    for (const std::size_t index : indices) {
        // The slot is dropped below, so moving it into history is the one copy
        // the undo delta needs.
        recordedObjects.push_back(std::move(objects[index]));
    }
    std::size_t write = 0;
    std::size_t erased = 0;
    for (std::size_t read = 0; read < objects.size(); ++read) {
        if (erased < indices.size() && indices[erased] == read) {
            ++erased;
            continue;
        }
        if (write != read) {
            objects[write] = std::move(objects[read]);
        }
        ++write;
    }
    objects.erase(objects.begin() + static_cast<std::ptrdiff_t>(write), objects.end());
}

}  // namespace

void QtDocumentController::CommitErase(const std::vector<ui::ObjectRef>& targets) {
    if (session_ == nullptr || targets.empty()) {
        return;
    }

    std::map<std::size_t, PendingErasePage> pending;
    for (const ui::ObjectRef& target : targets) {
        PendingErasePage& page = pending[target.pageIndex];
        switch (target.kind) {
        case ui::ObjectKind::Stroke: page.strokes.push_back(target.objectIndex); break;
        case ui::ObjectKind::Image: page.images.push_back(target.objectIndex); break;
        case ui::ObjectKind::Text: page.texts.push_back(target.objectIndex); break;
        case ui::ObjectKind::Latex: page.latexes.push_back(target.objectIndex); break;
        }
    }

    // One erase drag is one transaction.  An open page gesture belongs to an
    // older interaction and cannot span pages; settle it first.
    CancelPageGesture();

    HistoryAction action {};
    action.type = HistoryActionType::ReplaceObjects;
    for (auto& [pageIndex, kinds] : pending) {
        Page* page = PageAt(pageIndex);
        if (page == nullptr) {
            continue;
        }

        PageObjectSet before {};
        // Reference order (App::EndErase): texts, latexes, images, strokes.
        EraseObjectsAt(page->texts, kinds.texts, before.textIndices, before.texts);
        EraseObjectsAt(page->latexes, kinds.latexes, before.latexIndices, before.latexes);
        EraseObjectsAt(page->images, kinds.images, before.imageIndices, before.images);
        EraseObjectsAt(page->strokes, kinds.strokes, before.strokeIndices, before.strokes);
        if (before.Empty()) {
            continue;
        }

        session_->document.TouchPage(pageIndex);
        action.pageIndices.push_back(pageIndex);
        action.beforeObjects.push_back(std::move(before));
        action.afterObjects.emplace_back();
    }
    if (action.pageIndices.empty()) {
        return;
    }
    // The erased objects leave the selection and the survivors' indices shift
    // down with their objects, through the same mapping every other view uses.
    ApplySelectionChange(action, false);
    // One record and one notification for the whole drag, even when it
    // crossed pages.
    RecordCommit(std::move(action));
}
bool QtDocumentController::RecolorSelection(std::uint32_t color) {
    // Reference App::SetColorIndex (ToolbarState.cpp:512-543) recolors selected
    // strokes; this port extends the same idea to text and LaTeX objects and
    // routes it through the page-gesture machinery so the recolor is one
    // undoable object-delta action instead of an unrecorded mutation.
    bool recolored = false;
    for (auto& [pageIndex, selection] : selection_) {
        if (selection.Empty()) {
            continue;
        }
        BeginPageGesture(pageIndex);
        Page* page = GesturePage();
        if (page == nullptr) {
            continue;
        }
        CaptureGestureSelection(*page, selection);
        bool pageChanged = false;
        for (const std::size_t index : selection.strokes) {
            if (index < page->strokes.size() && page->strokes[index].style.color != color) {
                page->strokes[index].style.color = color;
                pageChanged = true;
            }
        }
        for (const std::size_t index : selection.texts) {
            if (index >= page->texts.size()) {
                continue;
            }
            PageText& text = page->texts[index];
            if (text.color != color) {
                text.color = color;
                pageChanged = true;
            }
            for (PageTextStyleSpan& span : text.styleSpans) {
                if (span.style.color != color) {
                    span.style.color = color;
                    pageChanged = true;
                }
            }
        }
        for (const std::size_t index : selection.latexes) {
            if (index < page->latexes.size() && page->latexes[index].color != color) {
                page->latexes[index].color = color;
                pageChanged = true;
            }
        }
        recolored = recolored || pageChanged;
        CommitPageGesture();
    }
    return recolored;
}



void QtDocumentController::SetPendingStrokeDotted(bool dotted) {
    if (pendingStroke_.has_value()) {
        pendingStroke_->stroke.style.dotted = dotted;
    }
}

void QtDocumentController::ReplacePendingStrokePoints(const std::vector<Vec2>& points, bool dotted) {
    if (!pendingStroke_.has_value()) {
        return;
    }
    pendingStroke_->stroke.points = points;
    pendingStroke_->stroke.sampling = {};
    pendingStroke_->stroke.pressures.clear();
    pendingStroke_->stroke.style.dotted = dotted;
}

// --- page operations --------------------------------------------------------

namespace {

// Page snapshot from the new-page draft, exactly like the reference
// NewPageSettingsWindow apply path.
Page MakePageFromDraft(const ui::NewPageDraft& draft, const std::vector<std::uint32_t>& palette) {
    Page page {};
    ui::ApplyConfiguredSettingsToPage(
        page,
        std::max(ui::kMinPageSize, draft.width),
        std::max(ui::kMinPageSize, draft.height),
        draft.backgroundColor,
        ui::ResolvedPaletteProfile(draft.paletteProfile, palette),
        draft.applyPaletteProfileToExistingStrokes);
    return page;
}

}  // namespace

std::size_t QtDocumentController::InsertPages(std::size_t index, std::size_t count, const ui::NewPageDraft& draft) {
    if (session_ == nullptr || count == 0U) {
        return 0U;
    }
    Document& document = session_->document;
    const std::size_t insertIndex = std::min(index, document.PageCount());

    std::vector<Page> pages;
    pages.reserve(count);
    for (std::size_t offset = 0; offset < count; ++offset) {
        pages.push_back(MakePageFromDraft(draft, session_->document.NewPageDefaults().paletteProfile));
    }
    for (std::size_t offset = 0; offset < pages.size(); ++offset) {
        document.InsertPage(insertIndex + offset, pages[offset]);
    }

    // Selection indices are per-page positions: every selection at or after
    // the insertion point shifts by the inserted count, through the same
    // mapping every other view uses.
    HistoryAction action {};
    action.type = HistoryActionType::AddPages;
    action.pages = std::move(pages);
    action.index = insertIndex;
    ApplySelectionChange(action, false);
    RecordCommit(std::move(action));
    return insertIndex;
}

namespace {

// Sorted, unique and every index below `pageCount`: the page-list contract
// of the sidebar page operations.
bool IsPageList(const std::vector<std::size_t>& pages, std::size_t pageCount) {
    return !pages.empty() && std::is_sorted(pages.begin(), pages.end())
        && std::adjacent_find(pages.begin(), pages.end()) == pages.end() && pages.back() < pageCount;
}

}  // namespace

bool QtDocumentController::CopyPages(const std::vector<std::size_t>& pages) {
    if (session_ == nullptr || !IsPageList(pages, DocumentRef().PageCount())) {
        return false;
    }
    std::vector<Page> copied;
    copied.reserve(pages.size());
    for (const std::size_t index : pages) {
        copied.push_back(DocumentRef().PageAt(index));
    }
    manager_.SetClipboardPages(std::move(copied));
    return true;
}

bool QtDocumentController::CutPages(const std::vector<std::size_t>& pages) {
    if (session_ == nullptr || pages.size() >= DocumentRef().PageCount()) {
        return false;
    }
    return CopyPages(pages) && RemovePages(pages);
}

bool QtDocumentController::RemovePages(const std::vector<std::size_t>& pages) {
    if (session_ == nullptr) {
        return false;
    }
    Document& document = session_->document;
    if (!IsPageList(pages, document.PageCount()) || pages.size() >= document.PageCount()) {
        return false;
    }

    std::vector<Page> removed;
    removed.reserve(pages.size());
    for (const std::size_t index : pages) {
        removed.push_back(document.PageAt(index));
    }
    for (auto index = pages.rbegin(); index != pages.rend(); ++index) {
        document.RemovePage(*index);
    }

    HistoryAction action {};
    action.type = HistoryActionType::RemovePages;
    action.pages = std::move(removed);
    action.pageIndices = pages;
    // A removed page's selection dies with it and every later one shifts down,
    // through the same mapping every other view uses.
    ApplySelectionChange(action, false);
    RecordCommit(std::move(action));
    return true;
}

std::optional<std::size_t> QtDocumentController::PastePages(std::size_t index) {
    if (session_ == nullptr || !manager_.HasClipboardPages()) {
        return std::nullopt;
    }
    Document& document = session_->document;
    const std::size_t insertIndex = std::min(index + 1U, document.PageCount());
    // The clipboard belongs to AppManager and must survive the paste, so the
    // document and the history each take their own copy; reading it by
    // reference only removes the intermediate copy of every page.
    const std::vector<Page>& clipboard = manager_.ClipboardPages();

    std::vector<std::size_t> positions(clipboard.size());
    std::iota(positions.begin(), positions.end(), insertIndex);
    if (!document.InsertPages(positions, clipboard)) {
        return std::nullopt;
    }
    // Pages pasted from another session carry its text/LaTeX IDs; keeping this
    // session's mark above them makes a later allocation unable to collide
    // with an object the paste's history can restore.
    for (const Page& page : clipboard) {
        for (const PageText& text : page.texts) {
            session_->NoteObjectId(text.id);
        }
        for (const PageLatex& latex : page.latexes) {
            session_->NoteObjectId(latex.id);
        }
    }

    // Same per-page index shift as InsertPages.  The history owns its snapshot
    // because a later copy or cut replaces the clipboard.
    HistoryAction action {};
    action.type = HistoryActionType::AddPages;
    action.pages = clipboard;
    action.index = insertIndex;
    ApplySelectionChange(action, false);
    RecordCommit(std::move(action));
    return insertIndex;
}

std::optional<std::size_t> QtDocumentController::MovePages(const std::vector<std::size_t>& pages, std::size_t slot) {
    if (session_ == nullptr) {
        return std::nullopt;
    }
    const std::size_t pageCount = session_->document.PageCount();
    if (slot > pageCount || !IsPageList(pages, pageCount)) {
        return std::nullopt;
    }
    // An open edit or stroke addresses its page by index: settle it first.
    AbortTransientState();
    std::vector<std::size_t> order = Document::MovedPageOrder(pageCount, pages, slot);
    if (!session_->document.ReorderPages(order)) {
        return std::nullopt;
    }

    // The block lands after every unmoved page that sat before the slot.
    const std::size_t movedBeforeSlot = static_cast<std::size_t>(
        std::lower_bound(pages.begin(), pages.end(), slot) - pages.begin());
    const std::size_t landed = slot - movedBeforeSlot;

    HistoryAction action {};
    action.type = HistoryActionType::ReorderPages;
    action.pageIndices = std::move(order);
    // Per-page selections follow their pages, through the same mapping every
    // other view uses.
    ApplySelectionChange(action, false);
    RecordCommit(std::move(action));
    return landed;
}

bool QtDocumentController::RotatePage(std::size_t pageIndex, int quarterTurns) {
    const int turns = ((quarterTurns % 4) + 4) % 4;
    if (session_ == nullptr || turns == 0 || pageIndex >= session_->document.PageCount()) {
        return false;
    }
    Document& document = session_->document;
    Page& page = document.PageAt(pageIndex);
    Page before = page;

    // Text and LaTeX boxes come from layout (no stored height), so each one's
    // measured bounds centre follows the page and the box - whose size a turn
    // does not change, since it rotates about that centre - is re-centred on
    // it after RotatePageContents accumulates the rotation.
    const float width = page.width;
    const float height = page.height;
    struct Box {
        Vec2 center;
        float width = 0.0f;
        float height = 0.0f;
    };
    const auto boxOf = [](float left, float top, float right, float bottom) {
        return Box { { (left + right) * 0.5f, (top + bottom) * 0.5f }, right - left, bottom - top };
    };
    std::vector<Box> textBoxes;
    textBoxes.reserve(page.texts.size());
    for (const PageText& text : page.texts) {
        const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, width);
        textBoxes.push_back(boxOf(bounds.left, bounds.top, bounds.right, bounds.bottom));
    }
    std::vector<Box> latexBoxes;
    latexBoxes.reserve(page.latexes.size());
    for (const PageLatex& latex : page.latexes) {
        const ui::LatexBounds bounds = ui::MeasurePageLatexBounds(latex, width);
        latexBoxes.push_back(boxOf(bounds.left, bounds.top, bounds.right, bounds.bottom));
    }

    RotatePageContents(page, turns);

    const auto recentre = [&](const Box& box, float& x, float& y) {
        const Vec2 mapped = RotatePointQuarterTurn(box.center, width, height, turns);
        x = mapped.x - box.width * 0.5f;
        y = mapped.y - box.height * 0.5f;
    };
    for (std::size_t index = 0; index < page.texts.size(); ++index) {
        recentre(textBoxes[index], page.texts[index].x, page.texts[index].y);
    }
    for (std::size_t index = 0; index < page.latexes.size(); ++index) {
        recentre(latexBoxes[index], page.latexes[index].x, page.latexes[index].y);
    }

    document.TouchPage(pageIndex);
    pdfTextCache_.clear();
    HistoryAction action {};
    action.type = HistoryActionType::ReplacePages;
    action.pageIndices = { pageIndex };
    // Keep ReplacePages' two whole-page snapshots, but move the before copy
    // into the action: a braced initializer would copy every object again.
    action.pages.push_back(std::move(before));
    action.replacementPages.push_back(page);
    RecordCommit(std::move(action));
    return true;
}

void QtDocumentController::ApplyNewPageDraft(const ui::NewPageDraft& draft, ui::NewPageApplyScope scope) {
    if (session_ == nullptr) {
        return;
    }
    Document& document = session_->document;
    const std::vector<std::uint32_t> palette = document.NewPageDefaults().paletteProfile;

    if (scope == ui::NewPageApplyScope::FuturePages) {
        SetNewPageDefaults(ui::NewPageDefaults {
            std::max(ui::kMinPageSize, draft.width),
            std::max(ui::kMinPageSize, draft.height),
            draft.backgroundColor,
            ui::ResolvedPaletteProfile(draft.paletteProfile, palette),
            draft.applyPaletteProfileToExistingStrokes,
        });
        return;
    }

    std::vector<std::size_t> indices;
    if (scope == ui::NewPageApplyScope::AllPages) {
        indices.reserve(document.PageCount());
        for (std::size_t page = 0; page < document.PageCount(); ++page) {
            indices.push_back(page);
        }
    } else if (document.PageCount() > 0U) {
        indices.push_back(std::min(currentPage_, document.PageCount() - 1U));
    }
    if (indices.empty()) {
        return;
    }

    const float width = std::max(ui::kMinPageSize, draft.width);
    const float height = std::max(ui::kMinPageSize, draft.height);
    const std::vector<std::uint32_t> profile = ui::ResolvedPaletteProfile(draft.paletteProfile, palette);

    // Only pages that change are snapshotted, so the one ReplacePages action
    // (and its undo/redo) covers exactly the pages it must restore.  The
    // predicate shares ApplyConfiguredSettingsToPage's decision and never
    // builds the replacement raster, so unchanged pages cost one scan.
    std::vector<std::size_t> changedIndices;
    std::vector<Page> before;
    changedIndices.reserve(indices.size());
    before.reserve(indices.size());
    for (const std::size_t pageIndex : indices) {
        Page& page = document.PageAt(pageIndex);
        if (!ui::PageSettingsWouldChange(
                page, width, height, draft.backgroundColor, profile, draft.applyPaletteProfileToExistingStrokes)) {
            continue;
        }
        before.push_back(page);
        ui::ApplyConfiguredSettingsToPage(
            page, width, height, draft.backgroundColor, profile, draft.applyPaletteProfileToExistingStrokes);
        document.TouchPage(pageIndex);
        changedIndices.push_back(pageIndex);
    }
    if (changedIndices.empty()) {
        return;
    }

    std::vector<Page> after;
    after.reserve(changedIndices.size());
    for (const std::size_t pageIndex : changedIndices) {
        after.push_back(document.PageAt(pageIndex));
    }

    HistoryAction action {};
    action.type = HistoryActionType::ReplacePages;
    action.pageIndices = std::move(changedIndices);
    action.pages = std::move(before);
    action.replacementPages = std::move(after);
    RecordCommit(std::move(action));
}

void QtDocumentController::SetNewPageDefaults(const ui::NewPageDefaults& defaults) {
    if (session_ == nullptr) {
        return;
    }
    Document& document = session_->document;
    Document::PageDefaults pageDefaults {};
    pageDefaults.width = std::max(ui::kMinPageSize, defaults.width);
    pageDefaults.height = std::max(ui::kMinPageSize, defaults.height);
    pageDefaults.backgroundColor = defaults.backgroundColor;
    pageDefaults.paletteProfile = defaults.paletteProfile;
    pageDefaults.sizeOverridden = true;
    const Document::PageDefaults& stored = document.NewPageDefaults();
    const bool same = stored.width == pageDefaults.width && stored.height == pageDefaults.height
        && stored.backgroundColor == pageDefaults.backgroundColor
        && stored.paletteProfile == pageDefaults.paletteProfile
        && stored.sizeOverridden;
    if (same) {
        return;
    }
    document.SetNewPageDefaults(pageDefaults);
    NoteCommitted();
}

ui::NewPageDefaults QtDocumentController::NewPageDefaults() const {
    const Document& document = DocumentRef();
    const Document::PageDefaults& stored = document.NewPageDefaults();
    ui::NewPageDefaults defaults {};
    defaults.width = stored.sizeOverridden ? stored.width : defaultPageWidth_;
    defaults.height = stored.sizeOverridden ? stored.height : defaultPageHeight_;
    defaults.backgroundColor = stored.backgroundColor;
    defaults.paletteProfile = stored.paletteProfile;
    return defaults;
}

// --- selection clipboard, document side -------------------------------------

bool QtDocumentController::BuildSelectionPayload(cnote::SelectionClipboardData& data) const {
    const Document& document = DocumentRef();
    data = cnote::SelectionClipboardData {};
    bool any = false;
    bool haveBounds = false;

    const auto growPoint = [&](float x, float y) {
        if (!haveBounds) {
            data.minX = data.maxX = x;
            data.minY = data.maxY = y;
            haveBounds = true;
            return;
        }
        data.minX = std::min(data.minX, x);
        data.minY = std::min(data.minY, y);
        data.maxX = std::max(data.maxX, x);
        data.maxY = std::max(data.maxY, y);
    };

    for (const auto& [pageIndex, selection] : selection_) {
        if (pageIndex >= document.PageCount() || selection.Empty()) {
            continue;
        }
        const Page& page = document.PageAt(pageIndex);
        for (const std::size_t index : selection.strokes) {
            if (index >= page.strokes.size()) {
                continue;
            }
            for (const Vec2& point : page.strokes[index].points) {
                growPoint(point.x, point.y);
            }
            data.strokes.push_back(page.strokes[index]);
            any = true;
        }
        for (const std::size_t index : selection.texts) {
            if (index >= page.texts.size()) {
                continue;
            }
            const PageText& text = page.texts[index];
            const text::QtTextBounds bounds = text::MeasurePageTextBoundsQt(text, page.width);
            growPoint(bounds.left, bounds.top);
            growPoint(bounds.right, bounds.bottom);
            data.texts.push_back(text);
            any = true;
        }
        for (const std::size_t index : selection.latexes) {
            if (index >= page.latexes.size()) {
                continue;
            }
            growPoint(page.latexes[index].x, page.latexes[index].y);
            data.latexes.push_back(page.latexes[index]);
            any = true;
        }
        for (const std::size_t index : selection.images) {
            if (index >= page.images.size()) {
                continue;
            }
            const PageImage& image = page.images[index];
            growPoint(image.x, image.y);
            growPoint(image.x + image.width, image.y + image.height);
            data.images.push_back(image);
            any = true;
        }
    }
    return any;
}

bool QtDocumentController::RemoveSelection() {
    if (session_ == nullptr || selection_.empty()) {
        return false;
    }
    // PDF text is not document content: the reference's DeleteSelection just
    // clears it (Clipboard.cpp:225-235 cut still copies it first). Strip it
    // here; the object path below then handles any remaining real selection,
    // and a pdf-text-only selection ends as a clear, not a history step.
    for (auto& [pageIndex, selection] : selection_) {
        selection.pdfText.clear();
    }
    {
        bool hasObjects = false;
        for (const auto& [pageIndex, selection] : selection_) {
            if (pageIndex < session_->document.PageCount()
                && (!selection.strokes.empty() || !selection.images.empty()
                    || !selection.texts.empty() || !selection.latexes.empty())) {
                hasObjects = true;
                break;
            }
        }
        if (!hasObjects) {
            selection_.clear();
            emit SelectionChanged();
            return true;
        }
    }
    Document& document = session_->document;
    HistoryAction action {};
    action.type = HistoryActionType::ReplaceObjects;

    // Deleting a selection is a removal delta per page: the removed objects at
    // their pre-removal indices, which undo reinserts.  A multi-page selection
    // (not produced by the current single-page selection UI) stays one step.
    for (const auto& [pageIndex, selection] : selection_) {
        if (pageIndex >= document.PageCount() || selection.Empty()) {
            continue;
        }
        Page& page = document.PageAt(pageIndex);
        PageObjectSet before {};
        const auto recordRemoved = [](auto& objects, std::vector<std::size_t> indices,
                                      auto& removedIndices, auto& removedObjects) {
            std::sort(indices.begin(), indices.end());
            indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
            for (const std::size_t index : indices) {
                if (index < objects.size()) {
                    removedIndices.push_back(index);
                    removedObjects.push_back(objects[index]);
                }
            }
        };
        recordRemoved(page.strokes, selection.strokes, before.strokeIndices, before.strokes);
        recordRemoved(page.texts, selection.texts, before.textIndices, before.texts);
        recordRemoved(page.latexes, selection.latexes, before.latexIndices, before.latexes);
        recordRemoved(page.images, selection.images, before.imageIndices, before.images);
        if (before.Empty()) {
            continue;
        }

        const auto removeAt = [](auto& objects, std::vector<std::size_t> indices) {
            std::sort(indices.begin(), indices.end(), std::greater<> {});
            indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
            for (const std::size_t index : indices) {
                if (index < objects.size()) {
                    objects.erase(objects.begin() + static_cast<std::ptrdiff_t>(index));
                }
            }
        };
        removeAt(page.strokes, selection.strokes);
        removeAt(page.texts, selection.texts);
        removeAt(page.latexes, selection.latexes);
        removeAt(page.images, selection.images);
        document.TouchPage(pageIndex);
        action.pageIndices.push_back(pageIndex);
        action.beforeObjects.push_back(std::move(before));
        action.afterObjects.emplace_back();
    }
    if (action.pageIndices.empty()) {
        return false;
    }

    selection_.clear();
    emit SelectionChanged();
    RecordCommit(std::move(action));
    return true;
}

bool QtDocumentController::PastePayload(
    std::size_t pageIndex, Vec2 target, const cnote::SelectionClipboardData& data) {
    if (session_ == nullptr || DocumentRef().PageCount() == 0U) {
        return false;
    }
    if (data.strokes.empty() && data.texts.empty() && data.latexes.empty() && data.images.empty()) {
        return false;
    }
    pageIndex = std::min(pageIndex, DocumentRef().PageCount() - 1U);
    Document& document = session_->document;
    Page& page = document.PageAt(pageIndex);

    // Center the payload on the target and keep it inside the page when it fits.
    const float width = data.maxX - data.minX;
    const float height = data.maxY - data.minY;
    float deltaX = target.x - (data.minX + width * 0.5f);
    float deltaY = target.y - (data.minY + height * 0.5f);
    if (width <= page.width) {
        deltaX = std::clamp(deltaX, -data.minX, page.width - data.maxX);
    }
    if (height <= page.height) {
        deltaY = std::clamp(deltaY, -data.minY, page.height - data.maxY);
    }

    // Paste is an insertion delta: the appended objects at their new indices,
    // which undo removes.  Keeping them by value also preserves the new
    // text/LaTeX ids across undo and redo.
    PageObjectSet after {};
    ui::PageSelection pasted {};
    // The payload lands in the page and, as the recorded insertion delta, in
    // the history.  Reserving both sides once keeps the appends from
    // reallocating (and moving) the growing object vectors per object.
    page.strokes.reserve(page.strokes.size() + data.strokes.size());
    page.images.reserve(page.images.size() + data.images.size());
    page.texts.reserve(page.texts.size() + data.texts.size());
    page.latexes.reserve(page.latexes.size() + data.latexes.size());
    pasted.strokes.reserve(data.strokes.size());
    pasted.images.reserve(data.images.size());
    pasted.texts.reserve(data.texts.size());
    pasted.latexes.reserve(data.latexes.size());
    after.strokeIndices.reserve(data.strokes.size());
    after.imageIndices.reserve(data.images.size());
    after.textIndices.reserve(data.texts.size());
    after.latexIndices.reserve(data.latexes.size());
    after.strokes.reserve(data.strokes.size());
    after.images.reserve(data.images.size());
    after.texts.reserve(data.texts.size());
    after.latexes.reserve(data.latexes.size());
    for (const Stroke& source : data.strokes) {
        Stroke stroke = source;
        ui::TranslateStrokePoints(stroke, Vec2 { deltaX, deltaY });
        pasted.strokes.push_back(page.strokes.size());
        after.strokeIndices.push_back(page.strokes.size());
        page.strokes.push_back(std::move(stroke));
        after.strokes.push_back(page.strokes.back());
    }
    for (const PageText& source : data.texts) {
        PageText text = source;
        text.id = session_->AllocateObjectId();
        text.x += deltaX;
        text.y += deltaY;
        pasted.texts.push_back(page.texts.size());
        after.textIndices.push_back(page.texts.size());
        page.texts.push_back(std::move(text));
        after.texts.push_back(page.texts.back());
    }
    for (const PageLatex& source : data.latexes) {
        PageLatex latex = source;
        latex.id = session_->AllocateObjectId();
        latex.x += deltaX;
        latex.y += deltaY;
        pasted.latexes.push_back(page.latexes.size());
        after.latexIndices.push_back(page.latexes.size());
        page.latexes.push_back(std::move(latex));
        after.latexes.push_back(page.latexes.back());
    }
    for (const PageImage& source : data.images) {
        PageImage image = source;
        image.x += deltaX;
        image.y += deltaY;
        pasted.images.push_back(page.images.size());
        after.imageIndices.push_back(page.images.size());
        page.images.push_back(std::move(image));
        after.images.push_back(page.images.back());
    }

    document.TouchPage(pageIndex);

    HistoryAction action {};
    action.type = HistoryActionType::ReplaceObjects;
    action.pageIndices = { pageIndex };
    action.beforeObjects.emplace_back();
    action.afterObjects.push_back(std::move(after));

    selection_.clear();
    selection_[pageIndex] = std::move(pasted);
    emit SelectionChanged();
    RecordCommit(std::move(action));
    return true;
}

}  // namespace cnote::qt
