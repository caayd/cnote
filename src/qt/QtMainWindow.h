#pragma once

#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <array>
#include <cstdint>

#include <QMainWindow>
#include <QPoint>
#include <QPointer>
#include <QTextCharFormat>
#include <QWindow>

#include "qt/QtDocumentController.h"
#include "settings/SettingsStoreQt.h"
#include "ui/PrecisionInputFilterQt.h"
#include "ui/ToolbarWidget.h"

#if defined(Q_OS_WIN)
#include "platform/windows/PrecisionTouchpadQt.h"
#endif

class QAction;
class QMenu;
class QVBoxLayout;
class QWidget;

namespace cnote {
class AppManager;
}

namespace cnote::render {
class DarkPages;
}

namespace cnote::ui {
class CanvasWidget;
class NewPageDialogQt;
class SettingsDialogQt;
class SidebarWidget;
class ToolbarWidget;
}

namespace cnote::qt {

// What the close-confirmation seam answers for an unsaved document.
enum class CloseDecision {
    Save,
    Discard,
    Cancel,
};

// Shell for the runnable Qt slice: window, canvas, session registration with the
// AppManager and the file/editing commands the canvas gate exercises.  Chrome,
// settings dialogs and session/AppManager parity for the full app are later
// slices (plan steps 4-7).
class QtMainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit QtMainWindow(cnote::AppManager& manager, QWidget* parent = nullptr);
    // A view of an existing session (New View of This Project).  Attaching the
    // session in construction means the view never creates and registers a
    // throwaway blank document first.
    QtMainWindow(cnote::AppManager& manager, std::shared_ptr<cnote::ProjectSession> session);
    ~QtMainWindow() override;

    // Loads a project or PDF, joining an already-open session for the same file.
    // Returns false without touching the current document when it cannot load.
    [[nodiscard]] bool OpenPath(const std::filesystem::path& path);
    // The interactive open (Open dialog, recent files, OS open requests,
    // startup): the file loads on a worker thread while the window stays
    // responsive and shows "Opening <name>…" instead of any document; its
    // commands are disabled meanwhile, except open/new/new-window, which
    // supersede it.  An already-open session is joined at once, as OpenPath
    // does.  `onFinished` reports whether the document was attached; it is
    // not called when the user cancels the replacement or another open or New
    // supersedes this one.
    void OpenPathInBackground(const std::filesystem::path& path, std::function<void(bool)> onFinished = {});
    [[nodiscard]] bool OpeningDocument() const { return pendingOpen_.has_value(); }

    // Close-confirmation policy seam: the default shows the real
    // Save/Don't Save/Cancel dialog, while tests/harness runs inject a
    // deterministic answer so a headless run can never construct a modal
    // dialog (plan 6.6 close semantics are covered by tests either way).
    void SetCloseDecisionProvider(std::function<CloseDecision()> provider);

    // Headless/test runs (CNOTE_HEADLESS=1) must never block on a modal dialog:
    // informational modals are logged to stderr instead, and the close prompt
    // falls back to Discard unless a test injected a CloseDecisionProvider.
    [[nodiscard]] static bool HeadlessModals();
    // Non-interactive entry points (the packaging --self-check, harnesses) must
    // never construct a modal dialog even without CNOTE_HEADLESS: this forces
    // HeadlessModals() on for the whole process before the window exists.
    static void SetHeadlessModals(bool headless);

    [[nodiscard]] ui::CanvasWidget* Canvas() const { return canvas_; }
    [[nodiscard]] QtDocumentController& Controller() { return controller_; }
    // Test instrumentation: completed chrome geometry passes
    // (UpdateChromeGeometry), one per geometry notification.
    [[nodiscard]] std::uint64_t ChromeGeometryPassCount() const { return chromeGeometryPasses_; }
    // Test instrumentation: settings writes and recent-menu rebuilds caused by
    // RecordRecentPath.  Reopening the file already at the head of the list
    // performs neither.
    [[nodiscard]] std::uint64_t RecentSettingsWriteCount() const { return recentSettingsWrites_; }
    [[nodiscard]] std::uint64_t RecentMenuRebuildCount() const { return recentMenuRebuilds_; }

public slots:
    void OpenFileDialog();
    // Selection clipboard (plan 6.2: Ctrl+C/X/V through SelectionClipboardQt).
    void CopySelection();
    void CutSelection();
    void PasteSelection();
    // Chrome commands routed from the toolbar widget.
    void ToggleSettingsDialog();
    void ToggleSidebar();
    // Flips settings dark_pages and persists it (the Dark Pages action).
    void ToggleDarkPages();
    void AddPage();
    void OpenNewPageSettings();
    void ShowTitleMenu();
    void NewDocument();
    // Title-menu window commands (reference App::OpenNewWindow/OpenNewView,
    // Startup.cpp:46-47): a fresh untitled project, or a second view sharing
    // this session with live updates through the AppManager view registry.
    void OpenNewWindow();
    void OpenNewView();
    void Save();
    bool SaveAs();
    // Asks for a destination and exports there in the background (see
    // QtDocumentController::ExportPdfInBackground); true when it started.
    bool ExportPdf(bool embedProject);
    void Undo();
    void Redo();
    void FitToWindow();
    void ZoomIn();
    void ZoomOut();
    void AddTextObject();
    void AddLatexObject();

protected:
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    // Windows custom caption (see kUsesCustomCaption): removes the native title
    // bar from the frame and restores the reference's hit testing.
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private:
    QtMainWindow(cnote::AppManager& manager, std::shared_ptr<cnote::ProjectSession> session, QWidget* parent);

    // The reference frontend has no native caption on Windows: the band carries
    // the app's own minimize/maximize/close cluster and the title menu, and the
    // whole band hides with the toolbar.  Platforms that keep native decorations
    // must not draw a second set of window buttons inside the client area.
#if defined(Q_OS_WIN)
    static constexpr bool kUsesCustomCaption = true;
#else
    static constexpr bool kUsesCustomCaption = false;
#endif
    // Handles WM_NCCALCSIZE/WM_NCHITTEST; returns true when the message was
    // consumed.  Defined on Windows only.
    bool HandleNativeChromeMessage(void* message, qintptr* result);
    // Completes the armed caption-button press (minimize/maximize/close) when
    // the release still lands on that button; also clears the armed state.
    // Defined on Windows only.
    void CompleteCaptionButtonCycle(ui::ToolbarControl released);
    // Toolbar auto-hide when the cursor crossed the client boundary (left the
    // window, or moved between client and non-client): reads the cursor.
    void UpdateToolbarAutoHideAtBoundary();
    // Gives a hovering pen the client-area leave/enter the mouse gets when it
    // crosses the caption strip or a resize edge.  Takes a pointer message's
    // fields.  Defined on Windows only.
    void SyncPenClientArea(unsigned int message, quintptr wParam, qintptr lParam);
    // An active canvas drag/edit gesture (the reference auto-hide guard list).
    [[nodiscard]] bool CanvasInteractionActive() const;
    // Caption button under a client-coordinate mouse position (physical
    // pixels, as a mouse MSG lParam carries); mirrors the WM_NCHITTEST band
    // math.  Defined on Windows only.
    [[nodiscard]] ui::ToolbarControl CaptionControlAtClientPosition(qintptr lParam) const;
    // Maximized state that drives the band layout.  Maximizing never goes
    // through Qt on Windows - double-clicking the band and Aero snap are system
    // paths - so this asks the reference's own source of truth (IsZoomed) first
    // and only falls back to Qt's cached window state.
    [[nodiscard]] bool IsWindowMaximized() const;
    // Feeds the toolbar the DPI-scaled native frame width (LayoutQt is logical,
    // the frame metrics are physical): while maximized the reference insets the
    // caption cluster from the window's right edge by that width because the
    // maximized client area extends past the work area by the frame.
    void UpdateNativeFrameThickness();
#if defined(Q_OS_WIN)
    // Per-HWND/DPI native frame metrics.  A hit test used to query
    // GetSystemMetricsForDpi on every pointer message; the key also catches an
    // HWND change, and WM_DPICHANGED drops the entry.
    struct NativeFrameMetrics {
        quintptr window = 0;
        unsigned int dpi = 0;
        int frameThicknessX = 0;
        int frameThicknessY = 0;
    };
    [[nodiscard]] const NativeFrameMetrics& CurrentNativeFrameMetrics();
    void InvalidateNativeFrameMetrics();
    NativeFrameMetrics nativeFrameMetrics_ {};
#endif
    void UpdateChrome();
    // Viewport-dependent chrome only: the zoom readout and the sidebar's page
    // indicator.  A pan/zoom tick must never rebuild the title, command
    // actions, editor style or dialog models; UpdateChrome calls
    // this so the full refresh still covers the viewport fields.
    void UpdateViewportChrome();
    // Chrome geometry: the toolbar band and the sidebar host rect (both widgets
    // position themselves; the window only supplies their contract inputs).
    void UpdateChromeGeometry();
    void ApplySettingsToShell();
    // Rebuilds the dark-pages display state from settings_ and hands it to the
    // canvas and sidebar when it changed.
    void ApplyDarkPages();
    // Merges `modifier` - only the properties it sets - into the active text
    // editor's selection, or its typing format without one (the toolbar's
    // format commands; no-op unless a text edit is open).
    void ApplyTextFormat(const QTextCharFormat& modifier);
    // Pending text style (the Ctrl+W popup's pre-placement state): copies the
    // open editor's format into settings_ after a format command so the next
    // text object inherits the last-used style, and pushes settings_ into the
    // controller's input state so AddTextObject can seed it.
    void SyncPendingTextStyle();
    void ApplyPendingTextStyle();
    void ApplyToolToCanvas();
    void ApplyStrokeStyle();
    void ResetView();
    void ApplyZoomPreset(std::size_t index);
    // Zoom anchor in canvas coordinates (reference App::ApplyZoomPreset,
    // Viewport.cpp:607-631): the open palette wheel's centre first, then the
    // cursor when it is over the canvas, then the canvas centre.
    [[nodiscard]] QPointF ZoomAnchorPoint() const;
    void FocusPage(std::size_t pageIndex);
    void PreviousPage();
    void NextPage();
    // The pages sidebar copy/cut/delete act on: the sidebar's multi-page
    // selection when there is one, else the current page.
    [[nodiscard]] std::vector<std::size_t> SidebarTargetPages() const;
    // Pastes the page clipboard after `pageIndex`; a pasted block of several
    // pages stays selected in the sidebar.  False when the clipboard is empty.
    bool PasteSidebarPages(std::size_t pageIndex);
    // Reference App::ToggleQuickSizePopup (ToolbarState.cpp): text formatting
    // while a text edit is open, the brush-size popup for the pen tools, inert
    // otherwise.  The Ctrl+W binding is its only caller; the reference toolbar
    // has no quick-size control (HandleToolbarClick, App.cpp:5904).
    void ToggleQuickPopup();
    // The popup's anchor: the cursor in host coordinates, falling back to the
    // canvas centre 120 device px below its top when the cursor is outside the
    // canvas (App::ToggleQuickSizePopup, ToolbarState.cpp:246-258).
    [[nodiscard]] QPointF QuickPopupCursorAnchor() const;
    // Whether a text/LaTeX edit is active; the tool shortcuts stand down then.
    [[nodiscard]] bool EditorOwnsKeyboard() const;
    void RefreshShortcutBindings();
    void RefreshRecentMenu();
    // Replacement/close policy for the attached session: a dirty session is
    // saved, explicitly discarded or retained instead of being dropped
    // silently. Returns false when the caller must not proceed.
    [[nodiscard]] bool RetainCurrentSession();
    // Starts an off-thread save and returns; a write failure is reported from
    // its completion, like the old inline save reported it after returning.
    bool StartSave(const std::filesystem::path& destination, std::string* error);
    // Commits the destination before returning, for the close decision: the
    // window must not go away before its own save is on disk.
    bool SaveSynchronously(const std::filesystem::path& destination);
    bool SaveAsSynchronously();
    void RecordRecentPath(const std::filesystem::path& path);
    void OpenRecentPath(const std::filesystem::path& path);
    // Background open (OpenPathInBackground).
    struct PendingOpen {
        std::uint64_t id = 0;
        std::filesystem::path path;
        std::function<void(bool)> onFinished;
        // The session RetainCurrentSession settled for this open, at this
        // revision (closeEvent does not ask about it again).
        std::shared_ptr<ProjectSession> settledSession;
        std::uint64_t settledRevision = 0;
    };
    struct LoadResult {
        std::optional<Document> document;
        std::string error;
    };
    void ApplyBackgroundOpen(std::uint64_t id, LoadResult result);
    // Drops the pending open, if any, and shows the current document again.
    void CancelPendingOpen();
    void SetOpeningState(bool opening);
    // Shared tail of every successful open: view reset, sidebar, chrome, recent list.
    void FinishOpen(const std::filesystem::path& path);
    void ReportOpenError(const std::filesystem::path& path, const std::string& error);
    void CreateChrome();
    [[nodiscard]] settings::Tool ActiveTool() const { return activeTool_; }
    void SetActiveTool(settings::Tool tool);
    [[nodiscard]] ui::NewPageDraft CurrentPageDraft() const;

    cnote::AppManager& manager_;
    QtDocumentController controller_;
    ui::CanvasWidget* canvas_ = nullptr;
    // The canvas lives below the reserved toolbar band, exactly like the
    // reference client layout (App::CanvasRect starts under the chrome); the
    // toolbar and sidebar are overlays on the window.
    QWidget* content_ = nullptr;
    QVBoxLayout* contentLayout_ = nullptr;
    int reservedTop_ = -1;
    std::uint64_t chromeGeometryPasses_ = 0;
    std::uint64_t recentSettingsWrites_ = 0;
    std::uint64_t recentMenuRebuilds_ = 0;
    QAction* saveAction_ = nullptr;
    QAction* exportAction_ = nullptr;
    QAction* newAction_ = nullptr;
    QAction* openAction_ = nullptr;
    QAction* resetViewAction_ = nullptr;
    std::array<QAction*, settings::kZoomPresetCount> zoomPresetActions_ {};
    QAction* previousPageAction_ = nullptr;
    QAction* nextPageAction_ = nullptr;
    QAction* undoAction_ = nullptr;
    QAction* redoAction_ = nullptr;
    QAction* addTextAction_ = nullptr;
    QAction* addLatexAction_ = nullptr;
    QAction* settingsAction_ = nullptr;
    QAction* sidebarAction_ = nullptr;
    QAction* darkPagesAction_ = nullptr;
    QAction* quickSizeAction_ = nullptr;
    QAction* wheelAction_ = nullptr;
    QAction* addPageAction_ = nullptr;
    QAction* newPageSettingsAction_ = nullptr;
    QAction* copyAction_ = nullptr;
    QAction* cutAction_ = nullptr;
    QAction* pasteAction_ = nullptr;

    settings::SettingsStoreQt settingsStore_;
    settings::Settings settings_ {};
    // The settings_ last handed to ApplySettingsToShell/RefreshShortcutBindings.
    // A dialog edit is a delta against this: unrelated fields must not rebuild
    // shortcut actions or reapply the shell.
    settings::Settings appliedSettings_ {};
    // A quick-size drag or text edit has changed the live brush size but not
    // yet the file.  The release writes once; a failed write restores this
    // value.
    bool quickSizePending_ = false;
    settings::Tool quickSizePendingTool_ = settings::Tool::Draw;
    float quickSizeBaseline_ = 0.0f;
    // The canvas_backdrop last handed to ui::ApplyWindowBackdrop, and the one
    // it put in effect.
    std::optional<settings::CanvasBackdrop> appliedBackdrop_ {};
    settings::CanvasBackdrop effectiveBackdrop_ = settings::CanvasBackdrop::Solid;
    // The settings theme and accent last handed to ui::SetChromeTheme.
    std::optional<settings::Theme> appliedTheme_ {};
    std::optional<std::uint32_t> appliedAccentColor_ {};
    settings::Tool activeTool_ = settings::Tool::Draw;
    // What the canvas and sidebar paint pages with (null: stored colours).
    std::shared_ptr<const render::DarkPages> darkPages_ {};
    std::vector<std::uint32_t> recentPageColors_ {};
    std::vector<QAction*> toolShortcutActions_ {};
    ui::ToolbarWidget* toolbar_ = nullptr;
    ui::SidebarWidget* sidebar_ = nullptr;
#if defined(Q_OS_WIN)
    // Precision touchpad adapter + the Qt-side suppression filter sharing its
    // router (plan 5.4); constructed in the constructor on Windows only.
    std::unique_ptr<ui::PrecisionTouchpadQt> precisionTouchpad_;
    std::unique_ptr<ui::PrecisionInputFilterQt> precisionFilter_;
#endif
    // Caption button the last WM_NCLBUTTONDOWN armed on the in-client cluster
    // (the HT*BUTTON codes leave activation to us); completed/cancelled on
    // WM_NCLBUTTONUP / WM_NCMOUSELEAVE.
    ui::ToolbarControl ncButtonArmed_ = ui::ToolbarControl::None;
    // WM_NCMOUSELEAVE is requested (TrackMouseEvent) until it arrives.
    bool ncLeaveTracked_ = false;
    // A pen is over the client area as Qt sees it; Qt was sent a leave for a
    // pen that moved onto the frame and is owed the enter.
    bool penInClient_ = false;
    bool penLeftForFrame_ = false;
    // Qt has queued the leave for a pen WM_POINTERLEAVE; it is flushed before
    // the next input message can queue an enter to merge with it.
    bool penLeaveQueued_ = false;
    // Native window whose mouse/enter/leave events drive the toolbar
    // auto-hide; installed on show (the handle exists from then on).
    QPointer<QWindow> autoHideInputWindow_;
    ui::SettingsDialogQt* settingsDialog_ = nullptr;
    ui::NewPageDialogQt* newPageDialog_ = nullptr;
    QMenu* titleMenu_ = nullptr;
    QMenu* recentMenu_ = nullptr;
    QAction* recentMenuAction_ = nullptr;
    QAction* newWindowAction_ = nullptr;
    QAction* newViewAction_ = nullptr;
    std::function<CloseDecision()> closeDecision_;
    bool startSizeApplied_ = false;
    // The bundled text fonts are registered once, in idle time after
    // the window's first frame, so the first text edit does not pay for it.
    bool textFontsWarmScheduled_ = false;

    void ReportError(const QString& text);

    std::optional<PendingOpen> pendingOpen_ {};
    std::uint64_t nextOpenId_ = 0;
    // File name of the export in flight, for the chrome title.
    QString exportingLabel_ {};
    // Loads in flight, including superseded ones whose result will be
    // dropped.  Last member: destruction waits for them before anything else
    // of the window goes (their completion only posts to it).
    std::vector<std::future<void>> openLoads_ {};
};

}  // namespace cnote::qt
