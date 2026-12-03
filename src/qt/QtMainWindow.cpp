#include "qt/QtMainWindow.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPointer>
#include <QResizeEvent>
#include <QScreen>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>
#include <qpa/qwindowsysteminterface.h>

#include "PdfBackend.h"
#include "ProjectSaveQueue.h"
#include "qt/QtDocumentIo.h"
#include "Unicode.h"
#include "document/SelectionClipboardQt.h"
#include "render/PageRecolor.h"
#include "settings/KeyBindingQt.h"
#include "shell/AppManager.h"
#include "text/TextEditingQt.h"
#include "ui/ChromeStyleQt.h"
#include "ui/CanvasWidget.h"
#include "ui/LayoutQt.h"
#include "ui/NewPageDialogQt.h"
#include "ui/PointerPositionQt.h"
#include "ui/SettingsDialogQt.h"
#include "ui/SettingsFormatQt.h"
#include "ui/SidebarWidget.h"
#include "ui/ToolbarWidget.h"
#include "ui/WindowBackdropQt.h"
#include "ui/WindowBehaviorQt.h"

#if defined(Q_OS_WIN)
#include <windows.h>
#include <windowsx.h>

// windows.h only declares the per-DPI metrics/DPI surface when WINVER >= 0x0605,
// and cnote_ui pins _WIN32_WINNT=0x0602 for its Windows 8 API surface.  Qt 6.11
// requires Windows 10, where both of these user32 exports exist on every
// supported system, so they are declared here for this translation unit only
// instead of raising the target version for the whole library.
extern "C" {
WINUSERAPI UINT WINAPI GetDpiForWindow(HWND hwnd);
WINUSERAPI int WINAPI GetSystemMetricsForDpi(int nIndex, UINT dpi);
}
#endif

namespace cnote::qt {

namespace {

#if defined(Q_OS_WIN)
LRESULT HitCodeFor(ui::WindowChromeHit hit) {
    switch (hit) {
        case ui::WindowChromeHit::Caption: return HTCAPTION;
        case ui::WindowChromeHit::MinButton: return HTMINBUTTON;
        case ui::WindowChromeHit::MaxButton: return HTMAXBUTTON;
        case ui::WindowChromeHit::CloseButton: return HTCLOSE;
        case ui::WindowChromeHit::Top: return HTTOP;
        case ui::WindowChromeHit::Bottom: return HTBOTTOM;
        case ui::WindowChromeHit::Left: return HTLEFT;
        case ui::WindowChromeHit::Right: return HTRIGHT;
        case ui::WindowChromeHit::TopLeft: return HTTOPLEFT;
        case ui::WindowChromeHit::TopRight: return HTTOPRIGHT;
        case ui::WindowChromeHit::BottomLeft: return HTBOTTOMLEFT;
        case ui::WindowChromeHit::BottomRight: return HTBOTTOMRIGHT;
        case ui::WindowChromeHit::Client: break;
    }
    return HTCLIENT;
}

ui::ToolbarControl HitCodeControl(LRESULT code) {
    switch (code) {
        case HTMINBUTTON: return ui::ToolbarControl::Minimize;
        case HTMAXBUTTON: return ui::ToolbarControl::Maximize;
        case HTCLOSE: return ui::ToolbarControl::Close;
        default: return ui::ToolbarControl::None;
    }
}
#endif

// Brings a modeless dialog forward.  A dialog kept off screen (the capture
// driver's WA_DontShowOnScreen, shell/CaptureDriver.h) must not ask the OS for
// activation: Windows would move keyboard focus from the user's foreground
// application to an invisible window.  The driver activates it inside Qt.
void ShowModeless(QWidget* dialog) {
    dialog->show();
    dialog->raise();
    if (!dialog->testAttribute(Qt::WA_DontShowOnScreen)) {
        dialog->activateWindow();
    }
}

// The native file dialogs ignore Qt's off-screen attributes and block, so a
// headless run (CNOTE_HEADLESS, --self-check, --capture/--script) answers them
// as cancelled.
QString AskFileName(QWidget* parent, bool save, const QString& caption, const QString& filter) {
    if (QtMainWindow::HeadlessModals()) {
        std::fprintf(stderr, "MODAL cnote: %s dialog -> cancelled (headless)\n", caption.toUtf8().constData());
        return QString();
    }
    return save ? QFileDialog::getSaveFileName(parent, caption, QString(), filter)
                : QFileDialog::getOpenFileName(parent, caption, QString(), filter);
}

// settings::Tool and ui::Tool mirror each other one for one (settings cannot
// include the router header); the switch keeps a future addition a compile
// error instead of a silent miscast.
ui::Tool ToCanvasTool(settings::Tool tool) {
    switch (tool) {
        case settings::Tool::Select:
            return ui::Tool::Select;
        case settings::Tool::Move:
            return ui::Tool::Move;
        case settings::Tool::Text:
            return ui::Tool::Text;
        case settings::Tool::Latex:
            return ui::Tool::Latex;
        case settings::Tool::Draw:
            return ui::Tool::Draw;
        case settings::Tool::Pan:
            return ui::Tool::Pan;
        case settings::Tool::Erase:
            return ui::Tool::Erase;
        case settings::Tool::Zoom:
            return ui::Tool::Zoom;
    }
    return ui::Tool::Draw;
}

// Strokes take their colour from the active palette slot and their width from
// the tool's brush size (App::CurrentStrokeStyle).
StrokeStyle StrokeStyleFor(
    const settings::Settings& settings, settings::Tool tool, float quickSizeValue) {
    StrokeStyle style {};
    const std::size_t colorIndex = settings.palette.empty()
        ? 0U
        : std::min(settings.colorIndex, settings.palette.size() - 1U);
    if (!settings.palette.empty()) {
        style.color = settings.palette[colorIndex];
    }
    style.width = tool == settings::Tool::Erase ? settings.eraseBrushSize : settings.drawBrushSize;
    if (quickSizeValue > 0.0f && (tool == settings::Tool::Draw || tool == settings::Tool::Erase)) {
        style.width = quickSizeValue;
    }
    style.dotted = false;
    return style;
}

enum class TextToggle {
    Bold,
    Italic,
    Underline,
};

struct TextToggleState {
    bool bold = true;
    bool italic = true;
    bool underline = true;
};

TextToggleState TogglesOf(const QTextCharFormat& format) {
    const QFont font = format.font();
    return { font.bold(), font.italic(), font.underline() };
}

// Whether every selected character - or, without a selection, the typing
// format - has each toggle on, read in one fragment pass.  Asking only the
// caret's format answered for the character before the caret, which for a
// selection made leftwards lies outside it.  TextStyleFromEditor used to walk
// the same fragments once per toggle.
TextToggleState SelectionToggles(const QTextEdit& editor) {
    const QTextCursor cursor = editor.textCursor();
    if (!cursor.hasSelection()) {
        return TogglesOf(editor.currentCharFormat());
    }
    const int start = cursor.selectionStart();
    const int end = cursor.selectionEnd();
    TextToggleState state;
    for (QTextBlock block = editor.document()->findBlock(start); block.isValid() && block.position() < end;
         block = block.next()) {
        for (QTextBlock::iterator iterator = block.begin(); !iterator.atEnd(); ++iterator) {
            const QTextFragment fragment = iterator.fragment();
            if (fragment.position() + fragment.length() <= start || fragment.position() >= end) {
                continue;
            }
            const TextToggleState run = TogglesOf(fragment.charFormat());
            state.bold = state.bold && run.bold;
            state.italic = state.italic && run.italic;
            state.underline = state.underline && run.underline;
            if (!state.bold && !state.italic && !state.underline) {
                return state;
            }
        }
    }
    return state;
}

bool ToggleOn(const TextToggleState& state, TextToggle toggle) {
    switch (toggle) {
    case TextToggle::Bold:
        return state.bold;
    case TextToggle::Italic:
        return state.italic;
    case TextToggle::Underline:
    default:
        return state.underline;
    }
}

// A toolbar toggle switches the property on for the whole selection unless
// all of it has it already (then off).  The modifier sets only that property,
// so the rest of every selected run's style stays as it was.
QTextCharFormat ToggleModifier(const QTextEdit* editor, TextToggle toggle) {
    QTextCharFormat modifier;
    if (editor == nullptr) {
        return modifier;
    }
    const bool on = !ToggleOn(SelectionToggles(*editor), toggle);
    switch (toggle) {
    case TextToggle::Bold:
        modifier.setFontWeight(on ? QFont::Bold : QFont::Normal);
        break;
    case TextToggle::Italic:
        modifier.setFontItalic(on);
        break;
    case TextToggle::Underline:
        modifier.setFontUnderline(on);
        break;
    }
    return modifier;
}

TextAlignment NextTextAlignment(TextAlignment alignment) {
    return alignment == TextAlignment::Left
        ? TextAlignment::Center
        : (alignment == TextAlignment::Center ? TextAlignment::Right : TextAlignment::Left);
}

PageTextStyle TextStyleFromEditor(const QTextEdit* editor) {
    PageTextStyle style {};
    if (editor == nullptr) {
        return style;
    }
    const QTextCharFormat format = editor->currentCharFormat();
    // fontFamily comes from the shared capture mapping (its page-unit
    // fontSize is overwritten below: the popup shows the editor's screen point
    // size, same as the legacy size box).  The toggles read the whole
    // selection, the state the next toggle acts on.
    style = text::StyleForCharFormat(format, style, 1.0f);
    if (format.hasProperty(QTextFormat::FontPointSize)) {
        style.fontSize = static_cast<float>(format.fontPointSize());
    }
    const TextToggleState toggles = SelectionToggles(*editor);
    style.bold = toggles.bold;
    style.italic = toggles.italic;
    style.underline = toggles.underline;
    return style;
}

// Fields whose consumers do not need ApplySettingsToShell: the auto-save
// interval is pushed to the AppManager (which owns every session's timer) by
// the settings-changed handler, and PDF export, the new-page dialog and the
// recents menu read the live model themselves.  Shortcut sequences are handled
// by RefreshShortcutBindings instead.  Every other field is compared, so a
// newly added Settings field reapplies the shell by default.
void NeutralizeShellIrrelevant(settings::Settings& settings) {
    // Saved palettes matter to the shell only as the dark-pages palette.
    std::erase_if(settings.savedPalettes, [&settings](const settings::NamedPalette& palette) {
        return palette.name != settings.darkPaletteName;
    });
    settings.paletteIndex = 0;
    settings.defaultPageColor = 0;
    settings.recentDocumentPaths.clear();
    settings.autoSaveIntervalSeconds = 0;
    settings.embedProjectInExportedPdfs = false;
    settings.shortcuts = {};
}

bool ShellSettingsEqual(const settings::Settings& a, const settings::Settings& b) {
    if (a == b) {
        return true;
    }
    settings::Settings left = a;
    settings::Settings right = b;
    NeutralizeShellIrrelevant(left);
    NeutralizeShellIrrelevant(right);
    return left == right;
}

// The dark-pages display state `settings` asks for, or null.  The dark palette
// is the saved palette named darkPaletteName; a name no saved palette has
// (or none) is the Auto palette.
std::shared_ptr<const render::DarkPages> DarkPagesFor(const settings::Settings& settings) {
    if (!settings.darkPages) {
        return nullptr;
    }
    std::vector<std::uint32_t> darkPalette;
    if (!settings.darkPaletteName.empty()) {
        const auto saved = std::find_if(settings.savedPalettes.begin(), settings.savedPalettes.end(),
            [&settings](const settings::NamedPalette& palette) { return palette.name == settings.darkPaletteName; });
        if (saved != settings.savedPalettes.end()) {
            darkPalette = saved->colors;
        }
    }
    return std::make_shared<const render::DarkPages>(settings.darkPaperColor, settings.darkInkColor,
        settings.palette.empty() ? settings::DefaultPalette() : settings.palette, std::move(darkPalette));
}

// The toolbar only shows palette colours (picks come back as slot indices),
// so under dark pages it shows them as the pages paint them.
settings::Settings ToolbarSettingsFor(const settings::Settings& settings, const render::DarkPages* darkPages) {
    settings::Settings shown = settings;
    if (darkPages != nullptr && !shown.palette.empty()) {
        shown.palette = darkPages->DisplayPalette();
    }
    return shown;
}

// Dark pages are app-wide: copies `from`'s dark-pages fields into `to`.
// Returns whether anything changed.
bool SyncDarkPagesSettings(settings::Settings& to, const settings::Settings& from) {
    if (to.darkPages == from.darkPages && to.darkPaperColor == from.darkPaperColor
        && to.darkInkColor == from.darkInkColor && to.darkPaletteName == from.darkPaletteName) {
        return false;
    }
    to.darkPages = from.darkPages;
    to.darkPaperColor = from.darkPaperColor;
    to.darkInkColor = from.darkInkColor;
    to.darkPaletteName = from.darkPaletteName;
    return true;
}

// The theme and accent are app-wide (one chrome palette per process): copies
// `from`'s accent and theme into `to`, with the canvas colours that picking
// the theme reset.  Returns whether anything changed.
bool SyncThemeSettings(settings::Settings& to, const settings::Settings& from) {
    if (to.theme == from.theme && to.accentColor == from.accentColor) {
        return false;
    }
    to.accentColor = from.accentColor;
    if (to.theme != from.theme) {
        to.theme = from.theme;
        to.canvasColor = from.canvasColor;
        to.acrylicTintColor = from.acrylicTintColor;
    }
    return true;
}

}  // namespace

QtMainWindow::QtMainWindow(cnote::AppManager& manager, QWidget* parent)
    : QtMainWindow(manager, nullptr, parent) {}

QtMainWindow::QtMainWindow(cnote::AppManager& manager, std::shared_ptr<ProjectSession> session)
    : QtMainWindow(manager, std::move(session), nullptr) {}

QtMainWindow::QtMainWindow(
    cnote::AppManager& manager, std::shared_ptr<ProjectSession> initialSession, QWidget* parent)
    : QMainWindow(parent),
      manager_(manager),
      controller_(manager) {
    // The window title starts as the default and UpdateChrome (below) swaps in
    // the document's file name once the session exists.
    setWindowTitle(QStringLiteral("cnote"));
    settings_ = settingsStore_.Load();
    // Auto-save is app-wide: the manager owns the interval every session
    // follows.  A window created later loads the same stored value.
    manager_.SetAutoSaveInterval(settings_.autoSaveIntervalSeconds);
#if defined(Q_OS_WIN)
    // An alpha backing store, so the canvas can leave its backdrop to the DWM
    // (settings canvas_backdrop).  Qt only honours this before the native
    // window exists, so it is always on; the solid backdrop paints over it.
    setAttribute(Qt::WA_TranslucentBackground);
#endif

    content_ = new QWidget(this);
    contentLayout_ = new QVBoxLayout(content_);
    contentLayout_->setContentsMargins(0, 0, 0, 0);
    contentLayout_->setSpacing(0);
    canvas_ = new ui::CanvasWidget(controller_, content_);
    canvas_->setMouseTracking(true);
    // Page rasters render on the canvas' worker thread: panning, scrolling and
    // zoom settles never wait for a tile or a PDF background.
    canvas_->SetBackgroundRendering(true);
    // The canvas is the live overlay content: controller-initiated commits
    // (Undo/Redo, a remote commit, session replacement) capture the typed text
    // through it instead of committing an empty value.
    controller_.SetEditContentSource(canvas_);
    controller_.SetAutoSaveErrorHandler([this](const QString& reason) {
        ReportError(QStringLiteral("Could not auto-save: %1").arg(reason));
    });
    contentLayout_->addWidget(canvas_);
    setCentralWidget(content_);

    CreateChrome();
    ApplySettingsToShell();

#if defined(Q_OS_WIN)
    // Precision touchpad (plan 5.4): the Windows adapter consumes WM_POINTER
    // frames for the canvas and applies its pan/inertia frames 1:1, while this
    // filter drops the wheel/native-gesture events Qt synthesises on top of a
    // consumed frame.  Both must share ONE router (the adapter's), otherwise
    // suppression state is invisible to the filter and one gesture pans twice.
    precisionTouchpad_ = std::make_unique<ui::PrecisionTouchpadQt>(*canvas_);
    precisionFilter_ = std::make_unique<ui::PrecisionInputFilterQt>(precisionTouchpad_->Router());
    canvas_->installEventFilter(precisionFilter_.get());
    // Create the native window the adapter binds to, then hand it the real
    // QWindow: the adapter maps gesture coordinates through it and uses its
    // HWND only for the Win32 interaction context.
    winId();
    precisionTouchpad_->Install(windowHandle());
#endif

    connect(canvas_, &ui::CanvasWidget::ViewportChanged, this, &QtMainWindow::UpdateViewportChrome);
    // Refresh the selection-gated actions (copy/cut) on every selection change,
    // whatever its origin (a canvas gesture, a cut, or a paste that selects what
    // it inserted): the controller owns the selection state.
    connect(&controller_, &QtDocumentController::SelectionChanged, this, &QtMainWindow::UpdateChrome);
    connect(&controller_, &QtDocumentController::SessionChanged, this, [this]() {
        // Session replacement (AttachSession frees the previous session) or a
        // rebuilt PDF background leaves these widgets pointing at a destroyed
        // Document/provider until the open path rebinds them after this
        // signal. Rebind before anything dereferences the old pointers; the
        // same-document commits that also emit this signal compare equal and
        // skip the work.
        canvas_->SetPdfBackgroundProvider(controller_.PdfBackground());
        if (sidebar_ != nullptr) {
            if (sidebar_->BoundDocument() != &controller_.DocumentRef()
                || sidebar_->BoundBackground() != controller_.PdfBackground()) {
                sidebar_->SetDocument(&controller_.DocumentRef(), controller_.PdfBackground());
            }
        }
        canvas_->NotifyDocumentChanged();
        if (sidebar_ != nullptr) {
            sidebar_->NotifyDocumentChanged();
        }
        UpdateChrome();
    });
    connect(&controller_, &QtDocumentController::PdfTextReady, canvas_, &ui::CanvasWidget::NotifyPdfTextReady);
    connect(&controller_, &QtDocumentController::ExportStateChanged, this, [this]() { UpdateChrome(); });
    connect(&controller_, &QtDocumentController::EditStateChanged, this, [this]() {
        // An edit that ended outside the canvas (Undo/Redo, a remote commit,
        // session replacement) leaves its overlay editor behind; sync hides
        // it.  At begin the canvas opens the overlay itself, so only the end
        // needs the nudge.
        if (!controller_.EditingText() && !controller_.EditingLatex()) {
            canvas_->SyncEditOverlay();
        }
        UpdateChrome();
    });

    canvas_->installEventFilter(this);
    if (initialSession != nullptr) {
        // A New View joins the session its source view already owns; creating a
        // blank document here would register a second, discarded session and
        // announce a document switch the view never shows.
        controller_.AttachSession(std::move(initialSession));
    } else {
        controller_.NewBlankDocument();
    }
    canvas_->SetPdfBackgroundProvider(controller_.PdfBackground());
    if (sidebar_ != nullptr) {
        sidebar_->SetDocument(&controller_.DocumentRef(), controller_.PdfBackground());
    }
    UpdateChrome();
}

void QtMainWindow::CreateChrome() {
    // One QAction per command (plan 6.2), shared by the window's shortcuts, the
    // title menu and the ported toolbar widget, which only reports intents.
    newAction_ = new QAction(QStringLiteral("New"), this);
    connect(newAction_, &QAction::triggered, this, &QtMainWindow::NewDocument);

    openAction_ = new QAction(QStringLiteral("Open"), this);
    connect(openAction_, &QAction::triggered, this, &QtMainWindow::OpenFileDialog);

    saveAction_ = new QAction(QStringLiteral("Save"), this);
    connect(saveAction_, &QAction::triggered, this, &QtMainWindow::Save);

    QAction* saveAsAction = new QAction(QStringLiteral("Save As"), this);
    saveAsAction->setShortcut(QKeySequence::SaveAs);
    connect(saveAsAction, &QAction::triggered, this, [this]() { SaveAs(); });

    // Whether the project embeds in the export is the settings toggle
    // (embed_project_in_exported_pdfs), read at export time.
    exportAction_ = new QAction(QStringLiteral("Export PDF"), this);
    connect(exportAction_, &QAction::triggered, this, [this]() { ExportPdf(settings_.embedProjectInExportedPdfs); });

    undoAction_ = new QAction(QStringLiteral("Undo"), this);
    connect(undoAction_, &QAction::triggered, this, &QtMainWindow::Undo);

    redoAction_ = new QAction(QStringLiteral("Redo"), this);
    connect(redoAction_, &QAction::triggered, this, &QtMainWindow::Redo);

    copyAction_ = new QAction(QStringLiteral("Copy"), this);
    connect(copyAction_, &QAction::triggered, this, &QtMainWindow::CopySelection);

    cutAction_ = new QAction(QStringLiteral("Cut"), this);
    connect(cutAction_, &QAction::triggered, this, &QtMainWindow::CutSelection);

    pasteAction_ = new QAction(QStringLiteral("Paste"), this);
    connect(pasteAction_, &QAction::triggered, this, &QtMainWindow::PasteSelection);

    addTextAction_ = new QAction(QStringLiteral("Add Text"), this);
    connect(addTextAction_, &QAction::triggered, this, &QtMainWindow::AddTextObject);

    addLatexAction_ = new QAction(QStringLiteral("Add Equation"), this);
    connect(addLatexAction_, &QAction::triggered, this, &QtMainWindow::AddLatexObject);

    addPageAction_ = new QAction(QStringLiteral("Add Page"), this);
    connect(addPageAction_, &QAction::triggered, this, &QtMainWindow::AddPage);

    newPageSettingsAction_ = new QAction(QStringLiteral("New Page Settings..."), this);
    connect(newPageSettingsAction_, &QAction::triggered, this, &QtMainWindow::OpenNewPageSettings);

    settingsAction_ = new QAction(QStringLiteral("Settings..."), this);
    connect(settingsAction_, &QAction::triggered, this, &QtMainWindow::ToggleSettingsDialog);

    sidebarAction_ = new QAction(QStringLiteral("Pages Panel"), this);
    sidebarAction_->setCheckable(true);
    connect(sidebarAction_, &QAction::triggered, this, &QtMainWindow::ToggleSidebar);

    darkPagesAction_ = new QAction(QStringLiteral("Dark Pages"), this);
    darkPagesAction_->setCheckable(true);
    connect(darkPagesAction_, &QAction::triggered, this, &QtMainWindow::ToggleDarkPages);

    quickSizeAction_ = new QAction(QStringLiteral("Brush Size"), this);
    connect(quickSizeAction_, &QAction::triggered, this, [this]() { ToggleQuickPopup(); });

    wheelAction_ = new QAction(QStringLiteral("Tool Wheel"), this);
    connect(wheelAction_, &QAction::triggered, this, [this]() {
        if (toolbar_ != nullptr) {
            // App::TogglePaletteWheel (ToolbarState.cpp:127-159): the wheel
            // anchors at the cursor; the toolbar computes the fallback.
            toolbar_->TogglePaletteWheel();
        }
    });

    QAction* fitAction = new QAction(QStringLiteral("Fit"), this);
    fitAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+0")));
    connect(fitAction, &QAction::triggered, this, &QtMainWindow::FitToWindow);

    QAction* zoomInAction = new QAction(QStringLiteral("Zoom In"), this);
    // QKeySequence::ZoomIn resolves to Ctrl+'+' (Qt::Key_Plus) only, so the
    // unshifted Ctrl+'=' key on a US layout would be dead; bind it as an alias
    // of the same action.
    zoomInAction->setShortcuts({ QKeySequence::ZoomIn, QKeySequence(QStringLiteral("Ctrl+=")) });
    connect(zoomInAction, &QAction::triggered, this, &QtMainWindow::ZoomIn);

    QAction* zoomOutAction = new QAction(QStringLiteral("Zoom Out"), this);
    zoomOutAction->setShortcut(QKeySequence::ZoomOut);
    connect(zoomOutAction, &QAction::triggered, this, &QtMainWindow::ZoomOut);

    QAction* quitAction = new QAction(QStringLiteral("Quit"), this);
    connect(quitAction, &QAction::triggered, this, [this]() { close(); });

    // Commands that exist as settings bindings without a chrome control of their
    // own (the reference table is authoritative: Reset View, the five zoom
    // presets and the page keys).  They are window actions so the settings
    // dialog can remap them like every other command.
    resetViewAction_ = new QAction(QStringLiteral("Reset View"), this);
    connect(resetViewAction_, &QAction::triggered, this, &QtMainWindow::ResetView);

    for (std::size_t index = 0; index < zoomPresetActions_.size(); ++index) {
        zoomPresetActions_[index] = new QAction(QStringLiteral("Zoom Preset %1").arg(index + 1U), this);
        connect(zoomPresetActions_[index], &QAction::triggered, this, [this, index]() { ApplyZoomPreset(index); });
    }

    previousPageAction_ = new QAction(QStringLiteral("Previous Page"), this);
    connect(previousPageAction_, &QAction::triggered, this, &QtMainWindow::PreviousPage);

    nextPageAction_ = new QAction(QStringLiteral("Next Page"), this);
    connect(nextPageAction_, &QAction::triggered, this, &QtMainWindow::NextPage);

    std::vector<QAction*> actions {
        newAction_, openAction_, saveAction_, saveAsAction, exportAction_,
        undoAction_, redoAction_, copyAction_, cutAction_, pasteAction_,
        addTextAction_, addLatexAction_, addPageAction_, newPageSettingsAction_,
        settingsAction_, sidebarAction_, darkPagesAction_, quickSizeAction_, wheelAction_,
        fitAction, zoomInAction, zoomOutAction, quitAction,
        resetViewAction_, previousPageAction_, nextPageAction_,
    };
    actions.insert(actions.end(), zoomPresetActions_.begin(), zoomPresetActions_.end());
    for (QAction* action : actions) {
        addAction(action);
    }

    // Title menu: project/file management only.  Tool selection, editing and
    // zoom commands stay bound to their shortcuts (the actions are still
    // registered on the window above) but no longer appear here.
    titleMenu_ = new QMenu(this);
    titleMenu_->addAction(newAction_);
    titleMenu_->addAction(openAction_);
    recentMenu_ = titleMenu_->addMenu(QStringLiteral("Open Recent"));
    recentMenuAction_ = recentMenu_->menuAction();
    // Reference title menu order (App.cpp:5954-5957): New, New window, New view
    // of this project, then the save/export entries.
    newWindowAction_ = titleMenu_->addAction(QStringLiteral("New Window"));
    connect(newWindowAction_, &QAction::triggered, this, &QtMainWindow::OpenNewWindow);
    newViewAction_ = titleMenu_->addAction(QStringLiteral("New View of This Project"));
    connect(newViewAction_, &QAction::triggered, this, &QtMainWindow::OpenNewView);
    titleMenu_->addSeparator();
    titleMenu_->addAction(saveAction_);
    titleMenu_->addAction(saveAsAction);
    titleMenu_->addAction(exportAction_);
    titleMenu_->addSeparator();
    titleMenu_->addAction(settingsAction_);
    titleMenu_->addAction(darkPagesAction_);
    titleMenu_->addSeparator();
    titleMenu_->addAction(quitAction);
    RefreshRecentMenu();

    toolbar_ = new ui::ToolbarWidget(this);
    // The band carries the app's own window buttons where the native caption is
    // removed (Windows); platforms with native decorations keep only the reserve.
    toolbar_->SetCaptionButtonsVisible(kUsesCustomCaption);
    toolbar_->SetSettings(ToolbarSettingsFor(settings_, darkPages_.get()));
    toolbar_->SetActiveTool(activeTool_);
    toolbar_->SetMaximized(IsWindowMaximized());
    connect(toolbar_, &ui::ToolbarWidget::CommandTriggered, this, [this](ui::ToolbarCommand command) {
        // Toolbar controls bypass QAction enablement: apply the same editor
        // precedence here that UpdateChrome puts on the window actions, so a
        // window/menu command cannot fire while a text/LaTeX editor owns the
        // keyboard.  Undo/Redo are the exception - they end the edit first
        // (committing its captured content) and then act on the document.
        if (EditorOwnsKeyboard()
            && command != ui::ToolbarCommand::Undo
            && command != ui::ToolbarCommand::Redo) {
            return;
        }
        switch (command) {
            case ui::ToolbarCommand::Undo: Undo(); break;
            case ui::ToolbarCommand::Redo: Redo(); break;
            case ui::ToolbarCommand::Minimize: showMinimized(); break;
            case ui::ToolbarCommand::Maximize: IsWindowMaximized() ? showNormal() : showMaximized(); UpdateChrome(); break;
            case ui::ToolbarCommand::Close: close(); break;
            case ui::ToolbarCommand::OpenTitleMenu: ShowTitleMenu(); break;
            case ui::ToolbarCommand::OpenPalettePicker: ToggleSettingsDialog(); break;
        }
    });
    connect(toolbar_, &ui::ToolbarWidget::ToolSelected, this, [this](settings::Tool tool) {
        // The tool shortcuts stand down while an editor owns the keyboard; the
        // toolbar buttons must not route around that gate.
        if (EditorOwnsKeyboard()) {
            return;
        }
        SetActiveTool(tool);
    });
    connect(toolbar_, &ui::ToolbarWidget::ColorSelected, this, [this](std::size_t index) {
        settings_.colorIndex = index;
        ApplyStrokeStyle();
        settingsStore_.Save(settings_);
        // Reference App::SetColorIndex (ToolbarState.cpp:520-535): a palette
        // pick recolors the current selection as well as the active slot.
        if (!settings_.palette.empty() && !pendingOpen_.has_value()) {
            controller_.RecolorSelection(settings_.palette[index % settings_.palette.size()]);
        }
        UpdateChrome();
    });
    connect(toolbar_, &ui::ToolbarWidget::WheelToolToggled, this, [this](settings::Tool tool) {
        // App::ToggleToolInWheel (ToolbarState.cpp:87-99): membership toggles
        // in place and persists immediately.
        const auto existing = std::find(settings_.wheelTools.begin(), settings_.wheelTools.end(), tool);
        if (existing != settings_.wheelTools.end()) {
            settings_.wheelTools.erase(existing);
        } else {
            settings_.wheelTools.push_back(tool);
        }
        settingsStore_.Save(settings_);
        ApplySettingsToShell();
    });
    connect(toolbar_, &ui::ToolbarWidget::PalettePickerRequested, this, &QtMainWindow::ToggleSettingsDialog);
    connect(toolbar_, &ui::ToolbarWidget::ZoomTextCommitted, this, [this](const QString& text) {
        bool ok = false;
        const double percent = QString(text).remove(QLatin1Char('%')).toDouble(&ok);
        if (ok && percent > 0.0) {
            canvas_->SetZoom(static_cast<float>(percent / 100.0));
        }
        UpdateChrome();
    });
    connect(toolbar_, &ui::ToolbarWidget::ZoomPresetRequested, this, [this](float zoom) {
        canvas_->SetZoom(zoom, ZoomAnchorPoint());
        UpdateChrome();
    });
    connect(toolbar_, &ui::ToolbarWidget::BrushSizeChanged, this, [this](settings::Tool tool, float size) {
        // A held drag sends every pointer sample.  Update the live model and
        // visuals immediately but write nothing; the popup's release (or the
        // end of its text edit) sends BrushSizeCommitted once.
        float& brushSize = tool == settings::Tool::Erase ? settings_.eraseBrushSize : settings_.drawBrushSize;
        if (brushSize == size) {
            return;
        }
        if (!quickSizePending_) {
            quickSizePending_ = true;
            quickSizePendingTool_ = tool;
            quickSizeBaseline_ = brushSize;
        }
        brushSize = size;
        ApplyStrokeStyle();
        UpdateChrome();
    });
    connect(toolbar_, &ui::ToolbarWidget::BrushSizeCommitted, this, [this](settings::Tool tool, float size) {
        if (!quickSizePending_ || tool != quickSizePendingTool_) {
            return;
        }
        const float baseline = quickSizeBaseline_;
        quickSizePending_ = false;
        float& brushSize = tool == settings::Tool::Erase ? settings_.eraseBrushSize : settings_.drawBrushSize;
        brushSize = size;
        if (settingsStore_.Save(settings_)) {
            return;
        }
        // One write per interaction, so this is the single report.  The file
        // still holds the previous value; put both the model and the popup
        // back to it.
        ReportError(QStringLiteral("Could not save settings: Could not write %1")
                        .arg(QString::fromStdString(settingsStore_.path().string())));
        brushSize = baseline;
        ApplySettingsToShell();
        UpdateChrome();
    });
    // Text-format popup (Ctrl+W): while a text edit is open the commands apply
    // to the editor's char format and the result is mirrored into the pending
    // style; without an editor they edit settings_ directly.  Either way the
    // pending style persists like the other tools' settings.
    const auto persistPendingTextStyle = [this]() {
        SyncPendingTextStyle();
        ApplyPendingTextStyle();
        settingsStore_.Save(settings_);
        UpdateChrome();
    };
    const auto toggleTextFormat = [this, persistPendingTextStyle](TextToggle toggle, bool& pending) {
        if (controller_.EditingText()) {
            ApplyTextFormat(ToggleModifier(canvas_->TextEditor(), toggle));
        } else {
            pending = !pending;
        }
        persistPendingTextStyle();
    };
    connect(toolbar_, &ui::ToolbarWidget::TextBoldToggleRequested, this, [this, toggleTextFormat]() {
        toggleTextFormat(TextToggle::Bold, settings_.textBold);
    });
    // Ctrl+B in the text editor is the same command (reference TextEditProc).
    connect(canvas_, &ui::CanvasWidget::TextBoldShortcutPressed, this, [this, toggleTextFormat]() {
        toggleTextFormat(TextToggle::Bold, settings_.textBold);
    });
    // Like Excalidraw, which goes back to the selection tool as soon as a
    // text is placed, the Select tool takes over from the Text tool when it
    // creates one: clicking outside the editor commits the text and then
    // selects, instead of placing another text.  Clicking an existing text
    // with the Text tool keeps the tool.
    connect(canvas_, &ui::CanvasWidget::TextCreated, this, [this]() {
        if (activeTool_ == settings::Tool::Text) {
            SetActiveTool(settings::Tool::Select);
        }
    });
    // A keyboard commit leaves its object selected; the Select tool takes
    // over so the object can be moved or resized right away.
    connect(canvas_, &ui::CanvasWidget::KeyboardCommitSelected, this, [this]() {
        SetActiveTool(settings::Tool::Select);
    });
    connect(toolbar_, &ui::ToolbarWidget::TextItalicToggleRequested, this, [this, toggleTextFormat]() {
        toggleTextFormat(TextToggle::Italic, settings_.textItalic);
    });
    connect(toolbar_, &ui::ToolbarWidget::TextUnderlineToggleRequested, this, [this, toggleTextFormat]() {
        toggleTextFormat(TextToggle::Underline, settings_.textUnderline);
    });
    connect(toolbar_, &ui::ToolbarWidget::TextAlignCycleRequested, this, [this, persistPendingTextStyle]() {
        // Alignment belongs to the whole object (PageText::alignment), not to
        // the editor's paragraph under the caret.
        if (const PageText* object = controller_.EditingTextObject(); object != nullptr) {
            canvas_->SetTextEditAlignment(NextTextAlignment(object->alignment));
        } else {
            settings_.textAlignment = NextTextAlignment(settings_.textAlignment);
        }
        persistPendingTextStyle();
    });
    connect(toolbar_, &ui::ToolbarWidget::TextSizePresetChanged, this, [this, persistPendingTextStyle](std::size_t index) {
        if (index >= settings_.textSizePresets.size()) {
            return;
        }
        // Static size: the preset is a page-unit value and goes straight into
        // the pending style; while editing, the live editor wants the same
        // size in screen points (FontForStyle's displayScale convention).
        settings_.textSizePreset = index;
        if (controller_.EditingText()) {
            const float points = settings_.textSizePresets[index]
                * std::max(0.01f, canvas_->TextEditScale()) * text::kPointsPerPageUnit;
            QTextCharFormat modifier;
            text::SetScaleLinearPointSize(modifier, points);
            ApplyTextFormat(modifier);
        }
        persistPendingTextStyle();
    });
    connect(toolbar_, &ui::ToolbarWidget::TextFontFamilyChanged, this, [this, persistPendingTextStyle](TextFontFamily family) {
        settings_.textFontFamily = family;
        if (controller_.EditingText()) {
            QTextCharFormat modifier;
            modifier.setFontFamilies({ text::TextFontFamilyName(family) });
            ApplyTextFormat(modifier);
        }
        persistPendingTextStyle();
    });
    // A reveal frame that moves the band emits exactly one
    // ToolbarGeometryChanged; update the dependent chrome from that single
    // notification.  RevealProgressChanged is not a geometry
    // notification and must not run a second pass.
    connect(toolbar_, &ui::ToolbarWidget::ToolbarGeometryChanged, this, [this]() { UpdateChromeGeometry(); });
    connect(toolbar_, &ui::ToolbarWidget::PaletteOverlayToggled, this, [this](bool) { UpdateChrome(); });

    sidebar_ = new ui::SidebarWidget(this);
    sidebar_->SetBackgroundRendering(true);
    {
        // Thumbnails cache committed page content.  In-place gestures mutate
        // it without a page epoch bump and are tracked by the shared session's
        // transient generation instead; ask the controller every time so a
        // gesture started in another view is visible too.  QPointer keeps the
        // lookup safe during window teardown.
        const QPointer<QtDocumentController> controller(&controller_);
        sidebar_->SetTransientGenerationProvider([controller]() {
            return controller != nullptr ? controller->TransientGeneration() : 0U;
        });
    }
    sidebar_->SetDocument(&controller_.DocumentRef(), controller_.PdfBackground());
    connect(sidebar_, &ui::SidebarWidget::PageActivated, this, [this](std::size_t pageIndex) {
        FocusPage(pageIndex);
    });
    connect(sidebar_, &ui::SidebarWidget::PageJumpRequested, this, [this](std::size_t pageIndex) {
        FocusPage(pageIndex);
    });
    connect(sidebar_, &ui::SidebarWidget::PagesMoveRequested, this,
        [this](const std::vector<std::size_t>& pages, std::size_t slot) {
            // The move settles an open edit first; its overlay must follow.
            const std::optional<std::size_t> landed = controller_.MovePages(pages, slot);
            canvas_->SyncEditOverlay();
            if (!landed.has_value()) {
                return;
            }
            FocusPage(*landed);  // keep the moved pages in view where they landed
            if (pages.size() > 1U) {
                sidebar_->SelectPages(*landed, pages.size());  // so the block can be dragged again
            }
        });
    connect(sidebar_, &ui::SidebarWidget::AddPageRequested, this, &QtMainWindow::AddPage);
    connect(sidebar_, &ui::SidebarWidget::NewPageSettingsRequested, this, &QtMainWindow::OpenNewPageSettings);
    connect(sidebar_, &ui::SidebarWidget::PageContextMenuRequested, this,
        [this](std::size_t pageIndex, const QPoint& globalPosition) {
            // A right-click inside the multi-page selection targets all of
            // it; elsewhere the sidebar has already dropped the selection.
            const std::vector<std::size_t>& selected = sidebar_->SelectedPages();
            const std::vector<std::size_t> targets
                = std::binary_search(selected.begin(), selected.end(), pageIndex) ? selected
                                                                                 : std::vector<std::size_t> { pageIndex };
            const auto label = [](const QString& verb, std::size_t count) {
                return count > 1U ? QStringLiteral("%1 %2 Pages").arg(verb).arg(count)
                                  : QStringLiteral("%1 Page").arg(verb);
            };
            QMenu menu(this);
            QAction* copy = menu.addAction(label(QStringLiteral("Copy"), targets.size()));
            QAction* cut = menu.addAction(label(QStringLiteral("Cut"), targets.size()));
            QAction* paste = menu.addAction(label(QStringLiteral("Paste"), manager_.ClipboardPages().size()));
            QAction* deletePage = menu.addAction(label(QStringLiteral("Delete"), targets.size()));
            menu.addSeparator();
            QAction* rotateCw = menu.addAction(QStringLiteral("Rotate 90° Clockwise"));
            QAction* rotateCcw = menu.addAction(QStringLiteral("Rotate 90° Counterclockwise"));
            QAction* rotate180 = menu.addAction(QStringLiteral("Rotate 180°"));
            paste->setEnabled(manager_.HasClipboardPages());
            // At least one page must stay.
            const bool removable = targets.size() < controller_.DocumentRef().PageCount();
            cut->setEnabled(removable);
            deletePage->setEnabled(removable);
            QAction* chosen = menu.exec(globalPosition);
            if (chosen == copy) {
                static_cast<void>(controller_.CopyPages(targets));
            } else if (chosen == cut) {
                static_cast<void>(controller_.CutPages(targets));
            } else if (chosen == paste) {
                static_cast<void>(PasteSidebarPages(targets.back()));
            } else if (chosen == deletePage) {
                static_cast<void>(controller_.RemovePages(targets));
            } else if (chosen == rotateCw) {
                static_cast<void>(controller_.RotatePage(pageIndex, 1));
            } else if (chosen == rotateCcw) {
                static_cast<void>(controller_.RotatePage(pageIndex, 3));
            } else if (chosen == rotate180) {
                static_cast<void>(controller_.RotatePage(pageIndex, 2));
            }
        });
    connect(sidebar_, &ui::SidebarWidget::OpenChanged, this, [this](bool open) {
        if (sidebarAction_ != nullptr) {
            sidebarAction_->setChecked(open);
        }
        UpdateChrome();
    });
    connect(sidebar_, &ui::SidebarWidget::ScrollChanged, this, [this](int) { UpdateChrome(); });
    sidebar_->installEventFilter(this);

    RefreshShortcutBindings();
    UpdateChromeGeometry();
}

void QtMainWindow::ApplyTextFormat(const QTextCharFormat& modifier) {
    QTextEdit* editor = canvas_->TextEditor();
    if (editor == nullptr || !controller_.EditingText()) {
        return;
    }
    editor->mergeCurrentCharFormat(modifier);
    UpdateChrome();
}

void QtMainWindow::SyncPendingTextStyle() {
    QTextEdit* editor = canvas_ != nullptr ? canvas_->TextEditor() : nullptr;
    if (editor == nullptr || !controller_.EditingText()) {
        return;
    }
    // The editor's current char format is the last-applied style; the pending
    // popup state mirrors it so the next created text inherits it (the per-tool
    // persistence pattern: last use wins).  Color is deliberately not part of
    // the pending style - new objects take the active palette slot - and the
    // size comes from the preset index alone (the editor's point size is a
    // view-scale conversion, not a pending choice).
    const PageTextStyle style = TextStyleFromEditor(editor);
    settings_.textFontFamily = style.fontFamily;
    settings_.textBold = style.bold;
    settings_.textItalic = style.italic;
    settings_.textUnderline = style.underline;
    settings_.textAlignment = controller_.EditingTextObject()->alignment;
}

void QtMainWindow::ApplyPendingTextStyle() {
    ui::CanvasInputSettings input = controller_.InputSettings();
    input.textFontFamily = settings_.textFontFamily;
    input.textAlignment = settings_.textAlignment;
    input.textFontSize = settings_.textSizePresets[
        std::min(settings_.textSizePreset, settings_.textSizePresets.size() - 1U)];
    input.textBold = settings_.textBold;
    input.textItalic = settings_.textItalic;
    input.textUnderline = settings_.textUnderline;
    controller_.SetInputSettings(input);
}

void QtMainWindow::ApplySettingsToShell() {
    const auto presets = ui::DimensionPresets();
    const auto& pageSize = presets[settings_.defaultPageSizePreset];
    controller_.SetDefaultPageSize(pageSize.width, pageSize.height);
    if (newPageDialog_ != nullptr
        && !controller_.DocumentRef().NewPageDefaults().sizeOverridden
        && (newPageDialog_->defaults().width != pageSize.width || newPageDialog_->defaults().height != pageSize.height)) {
        newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
        newPageDialog_->syncDraftFromDefaults();
    }
    ui::CanvasInputSettings input {};
    input.strokeSmoothing = settings_.strokeSmoothing;
    input.dashLength = settings_.dashLength;
    input.dashGap = settings_.dashGap;
    controller_.SetInputSettings(input);
    ApplyPendingTextStyle();
    ApplyDarkPages();
    ApplyStrokeStyle();
    ApplyToolToCanvas();
    if (toolbar_ != nullptr) {
        toolbar_->SetSettings(ToolbarSettingsFor(settings_, darkPages_.get()));
        toolbar_->SetActiveTool(activeTool_);
        toolbar_->SetColorIndex(settings_.colorIndex);
        toolbar_->SetCaptionButtonsVisible(kUsesCustomCaption);
        toolbar_->SetAutoHideEnabled(settings_.autoHideToolbar);
        if (!settings_.autoHideToolbar) {
            toolbar_->SetRevealed(true);
        }
    }
    if (sidebar_ != nullptr) {
        sidebar_->SetMaximized(IsWindowMaximized());
    }
    if (appliedTheme_ != settings_.theme || appliedAccentColor_ != settings_.accentColor) {
        appliedTheme_ = settings_.theme;
        appliedAccentColor_ = settings_.accentColor;
        ui::SetChromeTheme(settings_.theme, settings_.accentColor);
        if (toolbar_ != nullptr) {
            toolbar_->update();
        }
        if (sidebar_ != nullptr) {
            sidebar_->update();
        }
        canvas_->update();
        // The acrylic material follows the window's light/dark mode.
        if (settings_.canvasBackdrop == settings::CanvasBackdrop::Acrylic) {
            appliedBackdrop_.reset();
        }
    }
    if (appliedBackdrop_ != settings_.canvasBackdrop) {
        appliedBackdrop_ = settings_.canvasBackdrop;
        effectiveBackdrop_ = ui::ApplyWindowBackdrop(*this, settings_.canvasBackdrop);
    }
    canvas_->SetBackdropFill(ui::CanvasBackdropFill(settings_, effectiveBackdrop_));
    appliedSettings_ = settings_;
}

void QtMainWindow::ApplyDarkPages() {
    std::shared_ptr<const render::DarkPages> next = DarkPagesFor(settings_);
    const bool unchanged = next == nullptr
        ? darkPages_ == nullptr
        : darkPages_ != nullptr && darkPages_->Id() == next->Id();
    if (!unchanged) {
        darkPages_ = std::move(next);
        canvas_->SetDarkPages(darkPages_);
        if (sidebar_ != nullptr) {
            sidebar_->SetDarkPages(darkPages_);
        }
    }
    if (darkPagesAction_ != nullptr) {
        darkPagesAction_->setChecked(settings_.darkPages);
    }
}

void QtMainWindow::ApplyStrokeStyle() {
    const StrokeStyle style = StrokeStyleFor(settings_, activeTool_, 0.0f);
    controller_.SetActiveStrokeStyle(style);
    // New text/LaTeX objects take the same active palette colour.
    ui::CanvasInputSettings input = controller_.InputSettings();
    input.objectColor = style.color;
    controller_.SetInputSettings(input);
    // The cursors track the same settings: the dot fills with the active
    // palette colour (App::DrawCursorForCurrentSize, App.cpp:7471-7489) and the
    // eraser square sizes from eraseBrushSize (App::EraserCursorForCurrentSize,
    // App.cpp:7459-7468).  Both setters early-out when nothing changed.
    canvas_->SetDrawCursorSettings(settings_.drawCursorKind, settings_.drawCursorSize,
        darkPages_ != nullptr ? darkPages_->AnnotationColor({}, style.color) : style.color);
    canvas_->SetEraseBrushSize(settings_.eraseBrushSize);
}

void QtMainWindow::ApplyToolToCanvas() {
    canvas_->SetTool(ToCanvasTool(activeTool_));
    canvas_->Router().SetTuning(ui::InteractionTuning {
        settings_.inputSpacing,
        settings_.inputSmoothing,
        settings_.scratchToErase,
    });
}

// Whether a text/LaTeX editor owns the keyboard right now.
//
// This asks the controller, which is the authoritative source at the moment its
// EditStateChanged is delivered: BeginTextEdit sets its index *before* emitting,
// and Commit/CancelTextEdit reset it before emitting, so the answer is correct in
// both directions.  CanvasWidget::EditOverlayActive() is not: it is a view-state
// cache that opens only when SyncEditOverlay/ShowTextOverlay runs *after*
// BeginTextEdit has already emitted, so a gate keyed on it would read "no editor"
// while one is opening (and it used to read "editor" while one was closing -
// CommitActiveEdit/CancelActiveEdit cleared it after the controller call, which
// left the tool actions disabled after the editor had closed).  That close-side
// ordering is now fixed in CanvasWidget too, but the controller remains the
// single state that is never stale at signal time.
bool QtMainWindow::EditorOwnsKeyboard() const {
    return controller_.EditingText() || controller_.EditingLatex();
}

void QtMainWindow::SetActiveTool(settings::Tool tool) {
    activeTool_ = tool;
    ApplyStrokeStyle();
    ApplyToolToCanvas();
    if (toolbar_ != nullptr) {
        toolbar_->SetActiveTool(activeTool_);
    }
    UpdateChrome();
}

void QtMainWindow::RefreshShortcutBindings() {
    // KeyBindingQt is the reference shortcut table and the settings store is the
    // only source of a runtime binding: every action below takes its sequence
    // from settings_.shortcuts, so a remap reaches all of them.  The tool
    // actions are the ones that must stand down while a text/LaTeX editor owns
    // the keyboard (editor precedence, App::ShortcutAction::Tool*), which is the
    // editor-overlay state - never the active tool.
    //
    // The previous tool actions must be destroyed, not just forgotten: a QAction
    // stays in its window's action list while it lives, and Qt treats two live
    // actions with the same sequence as an *ambiguous* shortcut and fires
    // neither - so dropping the vector silently killed every tool key as soon as
    // the settings dialog re-ran this (it does so on each edit, e.g. the
    // auto-hide toggle).
    for (QAction* stale : toolShortcutActions_) {
        delete stale;
    }
    toolShortcutActions_.clear();
    const auto toolAction = [this](settings::ShortcutAction action, settings::Tool tool) {
        auto* item = new QAction(this);
        addAction(item);
        item->setShortcut(settings_.shortcuts[static_cast<std::size_t>(action)].sequence);
        connect(item, &QAction::triggered, this, [this, tool]() { SetActiveTool(tool); });
        toolShortcutActions_.push_back(item);
    };
    toolAction(settings::ShortcutAction::ToolDraw, settings::Tool::Draw);
    toolAction(settings::ShortcutAction::ToolSelect, settings::Tool::Select);
    toolAction(settings::ShortcutAction::ToolMove, settings::Tool::Move);
    toolAction(settings::ShortcutAction::ToolText, settings::Tool::Text);
    toolAction(settings::ShortcutAction::ToolLatex, settings::Tool::Latex);
    toolAction(settings::ShortcutAction::ToolErase, settings::Tool::Erase);
    toolAction(settings::ShortcutAction::ToolPan, settings::Tool::Pan);

    const auto bind = [this](settings::ShortcutAction action, QAction* target) {
        if (target != nullptr) {
            target->setShortcut(settings_.shortcuts[static_cast<std::size_t>(action)].sequence);
        }
    };
    bind(settings::ShortcutAction::New, newAction_);
    bind(settings::ShortcutAction::Open, openAction_);
    bind(settings::ShortcutAction::Save, saveAction_);
    bind(settings::ShortcutAction::ExportPdf, exportAction_);
    bind(settings::ShortcutAction::Undo, undoAction_);
    bind(settings::ShortcutAction::Redo, redoAction_);
    bind(settings::ShortcutAction::Copy, copyAction_);
    bind(settings::ShortcutAction::Cut, cutAction_);
    bind(settings::ShortcutAction::Paste, pasteAction_);
    bind(settings::ShortcutAction::ResetView, resetViewAction_);
    bind(settings::ShortcutAction::PreviousPage, previousPageAction_);
    bind(settings::ShortcutAction::NextPage, nextPageAction_);
    bind(settings::ShortcutAction::ToggleSettings, settingsAction_);
    bind(settings::ShortcutAction::TogglePdfSidebar, sidebarAction_);
    bind(settings::ShortcutAction::ToggleDarkPages, darkPagesAction_);
    bind(settings::ShortcutAction::ToggleQuickSize, quickSizeAction_);
    bind(settings::ShortcutAction::ToggleWheel, wheelAction_);
    constexpr std::array<settings::ShortcutAction, settings::kZoomPresetCount> kZoomPresetActions {
        settings::ShortcutAction::ZoomPreset1,
        settings::ShortcutAction::ZoomPreset2,
        settings::ShortcutAction::ZoomPreset3,
        settings::ShortcutAction::ZoomPreset4,
        settings::ShortcutAction::ZoomPreset5,
    };
    for (std::size_t index = 0; index < zoomPresetActions_.size(); ++index) {
        bind(kZoomPresetActions[index], zoomPresetActions_[index]);
    }

    for (QAction* action : toolShortcutActions_) {
        action->setEnabled(!EditorOwnsKeyboard());
    }
    appliedSettings_ = settings_;
}

void QtMainWindow::ResetView() {
    canvas_->ResetView();
    UpdateChrome();
}

void QtMainWindow::ApplyZoomPreset(std::size_t index) {
    if (index >= settings_.zoomPresets.size()) {
        return;
    }
    const float preset = settings_.zoomPresets[index];
    if (preset <= 0.0f) {
        return;
    }
    canvas_->SetZoom(std::clamp(preset, settings::kMinZoom, settings::kMaxZoom), ZoomAnchorPoint());
    UpdateChrome();
}

QPointF QtMainWindow::ZoomAnchorPoint() const {
    // Reference App::ApplyZoomPreset (Viewport.cpp:607-631): the wheel's centre
    // wins while the wheel is open (MessageLoop.cpp:427 passes wheel_.center),
    // then the cursor when it is inside the client, then the client centre.
    if (toolbar_ != nullptr && toolbar_->PaletteWheelVisible()) {
        const QPointF anchor = canvas_->mapFrom(this, toolbar_->PaletteWheelCenter());
        if (canvas_->rect().contains(anchor.toPoint())) {
            return anchor;
        }
    }
    const QPoint cursor = canvas_->mapFromGlobal(ui::GlobalCursorPos());
    if (canvas_->rect().contains(cursor)) {
        return QPointF(cursor);
    }
    return QPointF(canvas_->rect().center());
}

void QtMainWindow::FocusPage(std::size_t pageIndex) {
    if (pageIndex >= controller_.DocumentRef().PageCount()) {
        return;
    }
    canvas_->CenterOnPage(pageIndex);
    controller_.SetCurrentPageIndex(pageIndex);
    if (sidebar_ != nullptr) {
        sidebar_->SetCurrentPage(pageIndex);
    }
    UpdateChrome();
}

std::vector<std::size_t> QtMainWindow::SidebarTargetPages() const {
    if (sidebar_ != nullptr && !sidebar_->SelectedPages().empty()) {
        return sidebar_->SelectedPages();
    }
    return { controller_.CurrentPageIndex() };
}

bool QtMainWindow::PasteSidebarPages(std::size_t pageIndex) {
    const std::size_t count = manager_.ClipboardPages().size();
    const std::optional<std::size_t> first = controller_.PastePages(pageIndex);
    if (!first.has_value()) {
        return false;
    }
    if (count > 1U && sidebar_ != nullptr) {
        sidebar_->SelectPages(*first, count);
    }
    return true;
}

void QtMainWindow::PreviousPage() {
    const std::size_t current = controller_.CurrentPageIndex();
    if (current > 0U) {
        FocusPage(current - 1U);
    }
}

void QtMainWindow::NextPage() {
    const std::size_t current = controller_.CurrentPageIndex();
    FocusPage(current + 1U);  // FocusPage ignores an out-of-range page
}

void QtMainWindow::ToggleQuickPopup() {
    if (toolbar_ == nullptr) {
        return;
    }
    // Reference TextEditProc WM_KEYDOWN ctrl+W (MessageLoop.cpp): a text edit
    // owns Ctrl+W and toggles the text-format popup.  A LaTeX edit does not, and
    // the brush popup only belongs to the pen tools (IsToolbarBrushTool); every
    // other state is inert, exactly like App::ToggleQuickSizePopup.
    if (controller_.EditingText()) {
        if (toolbar_->TextFormatPopupVisible()) {
            toolbar_->HideTextFormatPopup();
            return;
        }
        QTextEdit* editor = canvas_->TextEditor();
        const QRectF editRect = editor != nullptr
            ? QRectF(canvas_->mapTo(this, editor->pos()), QSizeF(editor->size()))
            : QRectF();
        toolbar_->ShowTextFormatPopup(editRect);
        return;
    }
    // The Text tool owns Ctrl+W before any edit exists: the same text-format
    // popup edits the pending style that AddTextObject seeds.  Anchored at the
    // cursor like the brush popup (there is no edit rect yet).
    if (activeTool_ == settings::Tool::Text) {
        if (toolbar_->TextFormatPopupVisible()) {
            toolbar_->HideTextFormatPopup();
            return;
        }
        const QPointF anchor = QuickPopupCursorAnchor();
        toolbar_->ShowTextFormatPopup(QRectF(anchor, anchor));
        return;
    }
    if (activeTool_ != settings::Tool::Draw && activeTool_ != settings::Tool::Erase) {
        return;
    }
    if (toolbar_->QuickSizePopupVisible() && toolbar_->QuickSizeTool() == activeTool_) {
        toolbar_->HideQuickSizePopup();
        return;
    }
    toolbar_->ShowQuickSizePopup(activeTool_, QuickPopupCursorAnchor());
}

QPointF QtMainWindow::QuickPopupCursorAnchor() const {
    // App::ToggleQuickSizePopup (ToolbarState.cpp:246-258): the popup anchors at
    // the cursor in client coordinates; when the cursor is outside the canvas
    // (exclusive right/bottom edges, like the reference PtInRect-style check)
    // the anchor falls back to the canvas centre 120 px below its top.  Qt
    // works in device-independent pixels, so the offset is used as-is.
    const QPointF cursor = mapFromGlobal(ui::GlobalCursorPos());
    const QRectF canvas = toolbar_ != nullptr ? toolbar_->HostCanvasRect() : QRectF();
    const bool inside = cursor.x() >= canvas.left() && cursor.x() < canvas.right()
        && cursor.y() >= canvas.top() && cursor.y() < canvas.bottom();
    if (inside) {
        return cursor;
    }
    return QPointF((canvas.left() + canvas.right()) / 2.0, canvas.top() + 120.0);
}

void QtMainWindow::RecordRecentPath(const std::filesystem::path& path) {
    const bool acceptable = AppManager::HasCnoteExtension(path) || AppManager::HasPdfExtension(path);
    if (!acceptable) {
        return;
    }
    std::error_code absoluteError;
    const std::filesystem::path absolute = std::filesystem::absolute(path, absoluteError);
    const std::filesystem::path normalized = absoluteError ? path : absolute.lexically_normal();

    std::vector<std::filesystem::path>& recents = settings_.recentDocumentPaths;
    // The list is duplicate-free by construction: every record removes the
    // same-file entries.  A path already at the head therefore reproduces the
    // list exactly, so skip the alias scan, the settings write and the menu
    // rebuild.
    if (!recents.empty() && recents.front() == normalized) {
        return;
    }

    std::vector<std::filesystem::path> updated;
    updated.reserve(std::min(recents.size() + 1U, settings::kMaxRecentDocuments));
    updated.push_back(normalized);
    for (const std::filesystem::path& candidate : recents) {
        if (updated.size() >= settings::kMaxRecentDocuments) {
            break;
        }
        if (AppManager::PathsReferToSameFile(candidate, normalized)) {
            continue;
        }
        updated.push_back(candidate);
    }
    recents = std::move(updated);
    ++recentSettingsWrites_;
    settingsStore_.Save(settings_);
    RefreshRecentMenu();
}

void QtMainWindow::RefreshRecentMenu() {
    if (recentMenu_ == nullptr) {
        return;
    }
    ++recentMenuRebuilds_;
    recentMenu_->clear();
    for (const std::filesystem::path& path : settings_.recentDocumentPaths) {
        const QString label = QFileInfo(QString::fromStdU16String(path.u16string())).fileName();
        QAction* item = recentMenu_->addAction(label);
        item->setToolTip(QString::fromStdU16String(path.u16string()));
        const std::filesystem::path target = path;
        connect(item, &QAction::triggered, this, [this, target]() { OpenRecentPath(target); });
    }
    recentMenu_->setEnabled(!settings_.recentDocumentPaths.empty());
}

void QtMainWindow::OpenRecentPath(const std::filesystem::path& path) {
    OpenPathInBackground(path);
}

ui::NewPageDraft QtMainWindow::CurrentPageDraft() const {
    if (newPageDialog_ != nullptr && newPageDialog_->isVisible()) {
        return newPageDialog_->draft();
    }
    ui::NewPageDraft draft {};
    const ui::NewPageDefaults defaults = controller_.NewPageDefaults();
    draft.width = defaults.width;
    draft.height = defaults.height;
    draft.backgroundColor = defaults.backgroundColor;
    draft.paletteProfile = defaults.paletteProfile;
    draft.applyPaletteProfileToExistingStrokes = defaults.applyPaletteProfileToExistingStrokes;
    return draft;
}

void QtMainWindow::ToggleSettingsDialog() {
    if (settingsDialog_ == nullptr) {
        settingsDialog_ = new ui::SettingsDialogQt(settings_, settingsStore_, this);
        connect(settingsDialog_, &ui::SettingsDialogQt::settingsChanged, this, [this]() {
            // One edit used to reapply everything; a slider drag then did it per
            // tick.  Compare against what the shell last consumed and touch only
            // the matching state.  Both diffs are read before the
            // first apply, because each apply updates appliedSettings_.
            const bool shortcutsChanged = settings_.shortcuts != appliedSettings_.shortcuts;
            if (!ShellSettingsEqual(settings_, appliedSettings_)) {
                ApplySettingsToShell();
            }
            if (shortcutsChanged) {
                RefreshShortcutBindings();
            }
            // Auto-save is app-wide; the manager re-arms every open session.
            // NeutralizeShellIrrelevant keeps this field out of the shell diff
            // above, so push it here.  Comparing against the manager (not the
            // window's appliedSettings_) keeps the value correct when another
            // window was the last editor.
            if (manager_.AutoSaveInterval() != settings_.autoSaveIntervalSeconds) {
                manager_.SetAutoSaveInterval(settings_.autoSaveIntervalSeconds);
            }
            UpdateChrome();
            // The app preset and the auto-save interval are global across open
            // windows, while each controller resolves its project's explicit
            // page-size override separately.  Keep the other windows' models in
            // step so a later unrelated edit there cannot push a stale value
            // back into the manager or the store.
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                auto* window = qobject_cast<QtMainWindow*>(widget);
                if (window == nullptr || window == this) {
                    continue;
                }
                bool shellChanged = false;
                bool dialogChanged = false;
                if (window->settings_.defaultPageSizePreset != settings_.defaultPageSizePreset) {
                    window->settings_.defaultPageSizePreset = settings_.defaultPageSizePreset;
                    shellChanged = true;
                    dialogChanged = true;
                }
                if (window->settings_.autoSaveIntervalSeconds != settings_.autoSaveIntervalSeconds) {
                    window->settings_.autoSaveIntervalSeconds = settings_.autoSaveIntervalSeconds;
                    dialogChanged = true;
                }
                if (SyncDarkPagesSettings(window->settings_, settings_)) {
                    shellChanged = true;
                    dialogChanged = true;
                }
                if (SyncThemeSettings(window->settings_, settings_)) {
                    shellChanged = true;
                    dialogChanged = true;
                }
                if (shellChanged) {
                    window->ApplySettingsToShell();
                }
                if (dialogChanged && window->settingsDialog_ != nullptr) {
                    window->settingsDialog_->refreshFromSettings();
                }
                if (shellChanged) {
                    window->UpdateChrome();
                }
            }
        });
        connect(settingsDialog_, &ui::SettingsDialogQt::settingsSaveFailed, this, [this](const QString& reason) {
            ReportError(QStringLiteral("Could not save settings: %1").arg(reason));
        });
    }
    settingsDialog_->refreshFromSettings();
    ShowModeless(settingsDialog_);
}

void QtMainWindow::ToggleSidebar() {
    if (sidebar_ == nullptr) {
        return;
    }
    sidebar_->SetOpen(!sidebar_->IsOpen());
    if (sidebarAction_ != nullptr) {
        sidebarAction_->setChecked(sidebar_->IsOpen());
    }
    UpdateChrome();
}

void QtMainWindow::ToggleDarkPages() {
    settings_.darkPages = !settings_.darkPages;
    if (!settingsStore_.Save(settings_)) {
        ReportError(QStringLiteral("Could not save settings."));
    }
    // App-wide, like the settings dialog's dark-pages rows.
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        auto* window = qobject_cast<QtMainWindow*>(widget);
        if (window == nullptr || !SyncDarkPagesSettings(window->settings_, settings_)) {
            continue;
        }
        window->ApplySettingsToShell();
        if (window->settingsDialog_ != nullptr) {
            window->settingsDialog_->refreshFromSettings();
        }
        window->UpdateChrome();
    }
    ApplySettingsToShell();
    if (settingsDialog_ != nullptr) {
        settingsDialog_->refreshFromSettings();
    }
    UpdateChrome();
}

void QtMainWindow::ShowTitleMenu() {
    if (titleMenu_ == nullptr) {
        return;
    }
    const QPoint anchor = toolbar_ != nullptr
        ? toolbar_->ControlRect(ui::ToolbarControl::TitleMenu).topLeft().toPoint()
        : QPoint(0, 0);
    titleMenu_->popup(mapToGlobal(anchor));
}

void QtMainWindow::AddPage() {
    const std::size_t current = controller_.CurrentPageIndex();
    const std::size_t inserted = controller_.InsertPages(current + 1U, 1U, CurrentPageDraft());
    if (sidebar_ != nullptr) {
        sidebar_->SetDocument(&controller_.DocumentRef(), controller_.PdfBackground());
        sidebar_->NotifyDocumentChanged();
        sidebar_->SetCurrentPage(inserted);
    }
    canvas_->NotifyDocumentChanged();
    canvas_->CenterOnPage(inserted);
    UpdateChrome();
}

void QtMainWindow::OpenNewPageSettings() {
    if (newPageDialog_ == nullptr) {
        newPageDialog_ = new ui::NewPageDialogQt(settings_, this);
        newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
        connect(newPageDialog_, &ui::NewPageDialogQt::applyRequested, this,
            [this](const ui::NewPageDraft& draft, ui::NewPageApplyScope scope) {
                controller_.ApplyNewPageDraft(draft, scope);
                recentPageColors_ = newPageDialog_->recentColors();
                canvas_->NotifyDocumentChanged();
                UpdateChrome();
            });
        connect(newPageDialog_, &ui::NewPageDialogQt::futureDefaultsChanged, this,
            [this](const ui::NewPageDefaults& defaults, const std::vector<std::uint32_t>& recentColors) {
                controller_.SetNewPageDefaults(defaults);
                recentPageColors_ = recentColors;
            });
        connect(newPageDialog_, &ui::NewPageDialogQt::appendPagesRequested, this, [this]() {
            AddPage();
        });
    }
    newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
    newPageDialog_->refreshFromSettings();
    ShowModeless(newPageDialog_);
}

void QtMainWindow::CopySelection() {
    // Clipboard.cpp:120-121 CopySelectionToClipboard: selected PDF text copies
    // as plain text before any object payload is considered.
    if (controller_.HasSelectedPdfText()) {
        static_cast<void>(cnote::clipboard::WritePlainText(controller_.SelectedPdfText()));
        return;
    }
    cnote::SelectionClipboardData data;
    if (controller_.BuildSelectionPayload(data)) {
        static_cast<void>(cnote::clipboard::WriteSelection(data));
    }
}

void QtMainWindow::CutSelection() {
    // CutSelectionToClipboard (Clipboard.cpp:225-235): the pdf branch still
    // copies; the "cut" only clears the selection since the source text is
    // baked into the page.
    if (controller_.HasSelectedPdfText()) {
        if (cnote::clipboard::WritePlainText(controller_.SelectedPdfText())) {
            controller_.ClearSelection();
            canvas_->NotifyDocumentChanged();
            UpdateChrome();
        }
        return;
    }
    cnote::SelectionClipboardData data;
    if (controller_.BuildSelectionPayload(data) && cnote::clipboard::WriteSelection(data)) {
        controller_.RemoveSelection();
        canvas_->NotifyDocumentChanged();
        UpdateChrome();
    }
}

void QtMainWindow::PasteSelection() {
    const cnote::clipboard::ClipboardContent content = cnote::clipboard::Read();
    switch (content.kind) {
        case cnote::clipboard::ClipboardKind::None:
            return;
        case cnote::clipboard::ClipboardKind::Selection: {
            const Vec2 target = canvas_->ScreenToPage(canvas_->rect().center(), true);
            if (controller_.PastePayload(controller_.CurrentPageIndex(), target, content.selection)) {
                canvas_->NotifyDocumentChanged();
                UpdateChrome();
            }
            return;
        }
        case cnote::clipboard::ClipboardKind::Image: {
            PageImage image = cnote::clipboard::PageImageFromQImage(content.image);
            if (image.pixelWidth <= 0 || image.pixelHeight <= 0) {
                return;
            }

            // Reference Clipboard.cpp:391-401 PasteImageFromClipboard: the
            // pasted image keeps its on-screen pixel size (pixels / view
            // scale), capped at 75% of the page width, aspect preserved.
            const std::size_t pageIndex = controller_.CurrentPageIndex();
            const Page& page = controller_.DocumentRef().PageAt(pageIndex);
            const ui::CanvasPageView view = canvas_->CalculatePageView(pageIndex);
            const float pageScale = std::max(0.1f, view.valid ? view.scale : 1.0f);
            image.width = std::min(page.width * 0.75f,
                static_cast<float>(image.pixelWidth) / pageScale);
            image.height = image.width
                * (static_cast<float>(image.pixelHeight)
                    / std::max(1.0f, static_cast<float>(image.pixelWidth)));

            cnote::SelectionClipboardData payload;
            payload.images.push_back(image);
            payload.minX = 0.0f;
            payload.minY = 0.0f;
            payload.maxX = image.width;
            payload.maxY = image.height;
            const Vec2 target = canvas_->ScreenToPage(canvas_->rect().center(), true);
            if (controller_.PastePayload(pageIndex, target, payload)) {
                canvas_->NotifyDocumentChanged();
                UpdateChrome();
            }
            return;
        }
        case cnote::clipboard::ClipboardKind::Text: {
            if (content.text.isEmpty()) {
                return;
            }
            const std::size_t page = controller_.CurrentPageIndex();
            const Vec2 target = canvas_->ScreenToPage(canvas_->rect().center(), true);
            const std::size_t index = controller_.AddTextObject(page, target, 24.0f, 0.0f);
            PageText text = *controller_.EditingTextObject();
            text.content = Utf8ToUtf16(content.text.toUtf8().toStdString());
            text.styleSpans.clear();
            // A pasted text wraps where a typed one would (Excalidraw's paste
            // uses the same getMaxTextWidth).
            controller_.FitEditingText(text, canvas_->MaxAutoTextWidth(page));
            controller_.CommitTextEdit(text);
            (void)index;
            canvas_->NotifyDocumentChanged();
            UpdateChrome();
            return;
        }
    }
}

QtMainWindow::~QtMainWindow() {
    // The settings and new-page dialogs read settings_ by reference, and
    // tearing one down can still commit its focused field (focus-out emits
    // editingFinished): destroy them while settings_ and the shell they apply
    // to exist, not as children after the members are gone.
    delete settingsDialog_;
    settingsDialog_ = nullptr;
    delete newPageDialog_;
    newPageDialog_ = nullptr;
    // The render workers use the controller's PDF backend; stop them while
    // the controller (a member, destroyed before child widgets) still exists.
    canvas_->SetBackgroundRendering(false);
    sidebar_->SetBackgroundRendering(false);
}

bool QtMainWindow::OpenPath(const std::filesystem::path& path) {
    // A synchronous open replaces whatever a background open would attach.
    CancelPendingOpen();
    // Finish the live overlay first: its typed content is committed, never
    // discarded, and the document is settled before a replacement can happen.
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();

    // Same-file joins: reuse the shared session instead of decoding twice.
    if (const std::shared_ptr<ProjectSession> existing = manager_.FindOpenSession(path); existing != nullptr) {
        // Re-joining this view's own session replaces nothing; joining another
        // session discards this view's attachment, so unsaved work must be
        // retained first.
        if (existing != controller_.Session() && !RetainCurrentSession()) {
            return false;
        }
        controller_.AttachSession(existing);
        FinishOpen(path);
        return true;
    }

    if (!RetainCurrentSession()) {
        return false;
    }

    std::string error;
    if (!controller_.OpenFile(path, &error)) {
        ReportOpenError(path, error);
        return false;
    }
    FinishOpen(path);
    return true;
}

void QtMainWindow::OpenPathInBackground(const std::filesystem::path& path, std::function<void(bool)> onFinished) {
    if (pendingOpen_.has_value() && pendingOpen_->path == path) {
        return;  // already on its way
    }
    CancelPendingOpen();
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();
    if (manager_.FindOpenSession(path) != nullptr) {
        // Joining an open session decodes nothing.
        const bool opened = OpenPath(path);
        if (onFinished) {
            onFinished(opened);
        }
        return;
    }
    if (!RetainCurrentSession()) {
        return;
    }
    const std::uint64_t id = ++nextOpenId_;
    // The document on screen was just settled (saved, discarded, or kept by
    // another view); closing before the load lands must not ask again.
    pendingOpen_ = PendingOpen {
        id, path, std::move(onFinished), controller_.Session(),
        controller_.Session() != nullptr ? controller_.Session()->revision : 0U };
    SetOpeningState(true);
    // The worker owns its inputs and its own backend handle (PDFium calls
    // serialize globally); the result is applied on this thread.  A
    // superseded load still runs to its end, and its result is dropped.
    openLoads_.push_back(std::async(std::launch::async, [this, id, path]() {
        PdfiumBackend backend;
        auto result = std::make_shared<LoadResult>();
        result->document = LoadDocument(path, backend, &result->error);
        QMetaObject::invokeMethod(this, [this, id, result]() { ApplyBackgroundOpen(id, std::move(*result)); },
            Qt::QueuedConnection);
    }));
}

void QtMainWindow::ApplyBackgroundOpen(std::uint64_t id, LoadResult result) {
    std::erase_if(openLoads_, [](const std::future<void>& load) {
        return load.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    if (!pendingOpen_.has_value() || pendingOpen_->id != id) {
        return;  // superseded or cancelled
    }
    PendingOpen open = std::move(*pendingOpen_);
    pendingOpen_.reset();
    SetOpeningState(false);
    if (!result.document.has_value()) {
        ReportOpenError(open.path, result.error);
        if (open.onFinished) {
            open.onFinished(false);
        }
        return;
    }
    // Another window may have opened the same file meanwhile: one session per
    // file, so join it instead of attaching a second copy.
    if (const std::shared_ptr<ProjectSession> existing = manager_.FindOpenSession(open.path); existing != nullptr) {
        controller_.AttachSession(existing);
    } else {
        controller_.AttachLoadedDocument(std::move(*result.document));
    }
    FinishOpen(open.path);
    if (open.onFinished) {
        open.onFinished(true);
    }
}

void QtMainWindow::CancelPendingOpen() {
    if (!pendingOpen_.has_value()) {
        return;
    }
    pendingOpen_.reset();
    SetOpeningState(false);
}

void QtMainWindow::SetOpeningState(bool opening) {
    // The canvas and sidebar go inert and show no page of the document being
    // replaced; UpdateChrome disables the window commands (pendingOpen_).
    canvas_->SetLoadingLabel(opening
            ? QStringLiteral("Opening %1\u2026")
                  .arg(QFileInfo(QString::fromStdU16String(pendingOpen_->path.u16string())).fileName())
            : QString());
    canvas_->setEnabled(!opening);
    if (sidebar_ != nullptr) {
        sidebar_->setEnabled(!opening);
    }
    UpdateChrome();
}

void QtMainWindow::FinishOpen(const std::filesystem::path& path) {
    if (newPageDialog_ != nullptr) {
        newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
        newPageDialog_->syncDraftFromDefaults();
    }
    canvas_->SetPdfBackgroundProvider(controller_.PdfBackground());
    // Reference open: zoom 1.0 and panY_ 0, i.e. the current page's top sits
    // kTopInset below the canvas top; the view is not centred on open.
    canvas_->ResetView();
    if (sidebar_ != nullptr) {
        sidebar_->SetDocument(&controller_.DocumentRef(), controller_.PdfBackground());
        sidebar_->NotifyDocumentChanged();
        sidebar_->SetCurrentPage(controller_.CurrentPageIndex());
    }
    UpdateChrome();
    RecordRecentPath(path);
}

void QtMainWindow::ReportOpenError(const std::filesystem::path& path, const std::string& error) {
    ReportError(QStringLiteral("Could not open %1\n%2")
        .arg(QString::fromStdString(path.string()), QString::fromStdString(error)));
}

void QtMainWindow::OpenFileDialog() {
    const QString selected = AskFileName(
        this, false, QStringLiteral("Open"), QStringLiteral("cnote projects and PDFs (*.cnote *.pdf);;All files (*)"));
    if (!selected.isEmpty()) {
        OpenPathInBackground(std::filesystem::path(selected.toStdString()));
    }
}

void QtMainWindow::NewDocument() {
    CancelPendingOpen();
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();
    if (!RetainCurrentSession()) {
        return;
    }
    controller_.NewBlankDocument();
    canvas_->SetPdfBackgroundProvider(controller_.PdfBackground());
    if (newPageDialog_ != nullptr) {
        newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
        newPageDialog_->syncDraftFromDefaults();
    }
    canvas_->ResetView();
    UpdateChrome();
}

void QtMainWindow::OpenNewWindow() {
    // Reference App::CreateAdditionalWindow(false) (Startup.cpp:49-79): an
    // independent window on a fresh untitled session.  Qt owns the lifetime:
    // WA_DeleteOnClose frees the window and its controller unregisters the
    // view, and quitOnLastWindowClosed ends the app when the last one goes.
    // The current window stays open: finish its live edit into the model (never
    // discard typed content) before handing focus to the new window.
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();
    auto* window = new QtMainWindow(manager_);
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->resize(size());
    window->show();
}

void QtMainWindow::OpenNewView() {
    // Reference App::CreateAdditionalWindow(true): a second view attached to
    // the same ProjectSession, so edits propagate live through the manager's
    // view registry.  The new view inherits the current page, zoom, pan and
    // sidebar state (Startup.cpp:56-66).
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();
    const std::shared_ptr<ProjectSession> session = controller_.Session();
    // Attach the shared session in construction: the new view never owns or
    // registers a blank document, even transiently.
    auto* window = new QtMainWindow(manager_, session);
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->resize(size());
    window->controller_.SetCurrentPageIndex(controller_.CurrentPageIndex());
    window->canvas_->SetZoom(canvas_->Zoom());
    window->canvas_->PanBy(QPointF(
        static_cast<qreal>(canvas_->ViewportPanX() - window->canvas_->ViewportPanX()),
        static_cast<qreal>(canvas_->ViewportPanY() - window->canvas_->ViewportPanY())));
    if (sidebar_ != nullptr && sidebar_->IsOpen() && window->sidebar_ != nullptr) {
        window->sidebar_->SetOpen(true);
    }
    if (window->sidebar_ != nullptr) {
        window->sidebar_->SetDocument(&window->controller_.DocumentRef(), window->controller_.PdfBackground());
        window->sidebar_->NotifyDocumentChanged();
        window->sidebar_->SetCurrentPage(window->controller_.CurrentPageIndex());
    }
    window->UpdateChrome();
    window->show();
}

void QtMainWindow::Save() {
    // FilePath/dirty only change when a queued write's completion runs, so
    // settle any in-flight write before deciding between Save and Save As:
    // Ctrl+S right after Save As must not reopen the file dialog.
    manager_.ProjectSaves().WaitForIdle();
    // A PDF-backed document's FilePath is the PDF: an in-place save would
    // overwrite it, so it always goes through Save As.
    if (controller_.CanSaveInPlace() && controller_.HasSavedPath()) {
        std::string error;
        if (!StartSave(controller_.FilePath(), &error)) {
            ReportError(QStringLiteral("Could not save: %1").arg(QString::fromStdString(error)));
            UpdateChrome();
        }
        return;
    }
    SaveAs();
}

bool QtMainWindow::SaveAs() {
    manager_.ProjectSaves().WaitForIdle();
    const QString selected = AskFileName(this, true, QStringLiteral("Save As"), QStringLiteral("cnote project (*.cnote)"));
    if (selected.isEmpty()) {
        return false;
    }
    std::string error;
    const std::filesystem::path destination(selected.toStdString());
    if (!StartSave(destination, &error)) {
        ReportError(QStringLiteral("Could not save: %1").arg(QString::fromStdString(error)));
        UpdateChrome();
        return false;
    }
    return true;
}

bool QtMainWindow::StartSave(const std::filesystem::path& destination, std::string* error) {
    QPointer<QtMainWindow> window(this);
    return controller_.RequestSave(destination, error,
        [window, destination](const QtDocumentController::SaveOutcome& outcome) {
            if (window.isNull()) {
                return;
            }
            if (!outcome.success) {
                window->ReportError(
                    QStringLiteral("Could not save: %1").arg(QString::fromStdString(outcome.error)));
            } else {
                window->RecordRecentPath(destination);
            }
            window->UpdateChrome();
        });
}

bool QtMainWindow::SaveSynchronously(const std::filesystem::path& destination) {
    std::string error;
    if (!controller_.SaveTo(destination, &error)) {
        ReportError(QStringLiteral("Could not save: %1").arg(QString::fromStdString(error)));
        UpdateChrome();
        return false;
    }
    RecordRecentPath(destination);
    UpdateChrome();
    return true;
}

bool QtMainWindow::SaveAsSynchronously() {
    const QString selected = AskFileName(this, true, QStringLiteral("Save As"), QStringLiteral("cnote project (*.cnote)"));
    if (selected.isEmpty()) {
        return false;
    }
    return SaveSynchronously(std::filesystem::path(selected.toStdString()));
}

bool QtMainWindow::ExportPdf(bool embedProject) {
    canvas_->CommitActiveEdit();
    const QString selected = AskFileName(this, true, QStringLiteral("Export PDF"), QStringLiteral("PDF (*.pdf)"));
    if (selected.isEmpty()) {
        return false;
    }
    const std::filesystem::path destination(selected.toStdString());
    // The file is written on a worker from the document as it is now; the
    // window stays usable and reports the outcome when it lands.
    QPointer<QtMainWindow> window(this);
    exportingLabel_ = QFileInfo(selected).fileName();
    if (!controller_.ExportPdfInBackground(destination, embedProject,
            [window, destination](bool exported, const std::string& error) {
                if (window.isNull()) {
                    return;
                }
                if (!exported) {
                    window->ReportError(QStringLiteral("Could not export: %1").arg(QString::fromStdString(error)));
                    return;
                }
                window->RecordRecentPath(destination);
            })) {
        return false;
    }
    return true;
}

void QtMainWindow::Undo() {
    if (pendingOpen_.has_value()) {
        return;  // the document on screen is being replaced
    }
    // Undo stays reachable from the toolbar while an editor owns the keyboard.
    // The controller commits the captured overlay content first (never an empty
    // commit that erased the object) and then applies the history step.
    if (controller_.Undo()) {
        canvas_->NotifyDocumentChanged();
    }
    canvas_->SyncEditOverlay();
    UpdateChrome();
}

void QtMainWindow::Redo() {
    if (pendingOpen_.has_value()) {
        return;
    }
    if (controller_.Redo()) {
        canvas_->NotifyDocumentChanged();
    }
    canvas_->SyncEditOverlay();
    UpdateChrome();
}

void QtMainWindow::FitToWindow() {
    canvas_->FitToWindow();
    UpdateChrome();
}

void QtMainWindow::ZoomIn() {
    canvas_->ZoomBySteps(1, ZoomAnchorPoint());
    UpdateChrome();
}

void QtMainWindow::AddTextObject() {
    const std::optional<ui::CanvasPageView> hit = canvas_->HitTestPageView(canvas_->rect().center());
    const std::size_t pageIndex = hit.has_value() ? hit->pageIndex : controller_.CurrentPageIndex();
    const Vec2 point = hit.has_value()
        ? canvas_->ScreenToPage(*hit, canvas_->rect().center(), false)
        : Vec2 { 60.0f, 80.0f };
    // The text tool's own creation path: static pending size, and the page's
    // rasters patched rather than dropped.
    canvas_->CreateTextAt(pageIndex, point, 0.0f);
    UpdateChrome();
}

void QtMainWindow::ZoomOut() {
    canvas_->ZoomBySteps(-1, ZoomAnchorPoint());
    UpdateChrome();
}

void QtMainWindow::AddLatexObject() {
    const std::optional<ui::CanvasPageView> hit = canvas_->HitTestPageView(canvas_->rect().center());
    const std::size_t pageIndex = hit.has_value() ? hit->pageIndex : controller_.CurrentPageIndex();
    const Vec2 point = hit.has_value()
        ? canvas_->ScreenToPage(*hit, canvas_->rect().center(), false)
        : Vec2 { 60.0f, 120.0f };
    canvas_->CreateLatexAt(pageIndex, point);
    UpdateChrome();
}

void QtMainWindow::closeEvent(QCloseEvent* event) {
    // A slider dragged with the pointer still down would otherwise lose its
    // live value on a window close: persist it before the close settles the
    // document.
    if (settingsDialog_ != nullptr) {
        settingsDialog_->flushPendingDrag();
    }
    if (toolbar_ != nullptr) {
        toolbar_->CommitPendingQuickSize();
    }
    // Settle the live edit/stroke before the close decision and any write: the
    // captured overlay content must reach the model first.
    controller_.FinishInteraction();
    canvas_->SyncEditOverlay();
    // A pending background open settled this document when it started, and
    // its window has taken no edits since (they are disabled while it loads):
    // the close does not ask again.  An edit through another view of the
    // session moves its revision, and the usual decision applies.
    const bool settledByOpen = pendingOpen_.has_value() && controller_.Session() != nullptr
        && pendingOpen_->settledSession == controller_.Session()
        && pendingOpen_->settledRevision == controller_.Session()->revision;
    if (!settledByOpen && !RetainCurrentSession()) {
        event->ignore();
        return;
    }

    QMainWindow::closeEvent(event);
    if (event->isAccepted()) {
        // The window may be shown again; re-registering on show restores it.
        controller_.DetachForClose();
    }
}

bool QtMainWindow::RetainCurrentSession() {
    // A Save As that is still queued already chose a destination: settle it
    // before the close decision reads dirty/FilePath, or the last view would
    // treat the document as untitled and prompt again.
    manager_.ProjectSaves().WaitForIdle();
    if (!controller_.Dirty()) {
        return true;
    }
    const std::shared_ptr<ProjectSession>& session = controller_.Session();
    // A shared session survives this view being replaced or closed; its other
    // views keep the unsaved work and its history.
    if (session == nullptr || manager_.ViewsForSession(session).size() > 1U) {
        return true;
    }

    if (controller_.CanSaveInPlace() && controller_.HasSavedPath()) {
        // Plan 4.5: the last view of a saved project saves in place; a failed
        // save keeps the current document.  The wait also covers a write that
        // was already in flight, so the window never closes ahead of it.
        return SaveSynchronously(controller_.FilePath());
    }

    // Reference WM_CLOSE -> ConfirmCloseWithUnsavedChanges
    // (MessageLoop.cpp:1083): Save / Don't Save / Cancel.  Also the save
    // prompt for a PDF-backed document, whose path must never be overwritten.
    CloseDecision decision = CloseDecision::Cancel;
    if (closeDecision_) {
        decision = closeDecision_();
    } else if (HeadlessModals()) {
        std::fprintf(stderr, "MODAL cnote: Save this cnote? -> Discard (headless)\n");
        decision = CloseDecision::Discard;
    } else {
        const QMessageBox::StandardButton choice = QMessageBox::warning(
            this,
            QStringLiteral("cnote"),
            QStringLiteral("Save this cnote?"),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
            QMessageBox::Save);
        decision = choice == QMessageBox::Save
            ? CloseDecision::Save
            : (choice == QMessageBox::Discard ? CloseDecision::Discard : CloseDecision::Cancel);
    }
    if (decision == CloseDecision::Cancel) {
        return false;
    }
    if (decision == CloseDecision::Discard) {
        return true;
    }
    return (controller_.CanSaveInPlace() && controller_.HasSavedPath())
        ? SaveSynchronously(controller_.FilePath())
        : SaveAsSynchronously();
}

void QtMainWindow::SetCloseDecisionProvider(std::function<CloseDecision()> provider) {
    closeDecision_ = std::move(provider);
}

namespace {

bool& ForcedHeadlessModals() {
    static bool forced = false;
    return forced;
}

}  // namespace

bool QtMainWindow::HeadlessModals() {
    static const bool fromEnvironment = qEnvironmentVariableIsSet("CNOTE_HEADLESS");
    return fromEnvironment || ForcedHeadlessModals();
}

void QtMainWindow::SetHeadlessModals(bool headless) {
    ForcedHeadlessModals() = headless;
}

void QtMainWindow::ReportError(const QString& text) {
    if (HeadlessModals()) {
        std::fprintf(stderr, "MODAL cnote: %s\n", text.toUtf8().constData());
        return;
    }
    QMessageBox::critical(this, QStringLiteral("cnote"), text);
}

bool QtMainWindow::IsWindowMaximized() const {
#if defined(Q_OS_WIN)
    const QWindow* handle = windowHandle();
    if (handle != nullptr) {
        return IsZoomed(reinterpret_cast<HWND>(handle->winId())) != FALSE;
    }
#endif
    return isMaximized();
}

void QtMainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    controller_.ReattachForShow();
    if (!startSizeApplied_) {
        startSizeApplied_ = true;
        if (const QScreen* windowScreen = screen(); windowScreen != nullptr) {
            const QSize start = ui::PreferredStartSize(windowScreen->availableGeometry());
            if (start.isValid() && start.width() > 0 && start.height() > 0) {
                resize(start);
            }
        }
    }
    if (QWindow* handle = windowHandle(); handle != nullptr && handle != autoHideInputWindow_) {
        if (autoHideInputWindow_ != nullptr) {
            autoHideInputWindow_->removeEventFilter(this);
        }
        autoHideInputWindow_ = handle;
        handle->installEventFilter(this);
    }
    UpdateChromeGeometry();
}

bool QtMainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
#if defined(Q_OS_WIN)
    static const QByteArray kWindowsMessage = QByteArrayLiteral("windows_generic_MSG");
    if (eventType == kWindowsMessage && HandleNativeChromeMessage(message, result)) {
        return true;
    }
#else
    static_cast<void>(eventType);
    static_cast<void>(message);
    static_cast<void>(result);
#endif
    return QMainWindow::nativeEvent(eventType, message, result);
}

#if defined(Q_OS_WIN)
bool QtMainWindow::HandleNativeChromeMessage(void* message, qintptr* result) {
    auto* msg = static_cast<MSG*>(message);
    // Qt queues the pen's WM_POINTERLEAVE leave and delivers it later, merged
    // with an enter queued in between: the merged enter targets this window's
    // top widget, not the canvas under the point, so the canvas never gets
    // its enter and every cursor it sets afterwards is applied as the main
    // window's arrow.  The mouse path queues exactly that enter when the pen
    // leaves range mid-drag (the pen button's mouse release lands under
    // capture), and so does a pen that comes straight back.  Deliver the
    // leave on its own before Qt handles the next input message.
    if (penLeaveQueued_
        && ((msg->message >= WM_MOUSEFIRST && msg->message <= WM_MOUSELAST)
            || (msg->message >= WM_NCPOINTERUPDATE && msg->message <= WM_POINTERHWHEEL))) {
        penLeaveQueued_ = false;
        QWindowSystemInterface::flushWindowSystemEvents();
    }
    switch (msg->message) {
    case WM_DPICHANGED:
        // The cached native frame metrics belong to the previous DPI.
        InvalidateNativeFrameMetrics();
        return false;
    case WM_NCCALCSIZE:
        // App::HandleMessage (MessageLoop.cpp:87): the whole window rectangle is
        // client area, so the caption is never drawn.  The WS_OVERLAPPEDWINDOW
        // style stays in place - that is what keeps the DWM shadow, Aero snap,
        // double-click maximize/restore, the resize edges and the work-area
        // maximize clamp, all of which Qt::FramelessWindowHint gives up.
        *result = 0;
        return true;
    case WM_NCACTIVATE:
        // App::HandleMessage (MessageLoop.cpp:85-86) never lets the default
        // handler draw a frame on activation: the whole window is client area.
        // It still runs, with lParam -1 (update the state, paint nothing), so
        // the DWM knows the window is active: without it the acrylic backdrop
        // stays on its inactive, solid fallback.
        *result = DefWindowProcW(msg->hwnd, WM_NCACTIVATE, msg->wParam, -1);
        return true;
    case WM_NCHITTEST: {
        const HWND window = reinterpret_cast<HWND>(winId());
        RECT windowRect {};
        GetWindowRect(window, &windowRect);
        const QPoint screenCursor(GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam));

        POINT clientCursor { screenCursor.x(), screenCursor.y() };
        ScreenToClient(window, &clientCursor);
        const qreal ratio = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
        const QPointF clientPosition(
            static_cast<qreal>(clientCursor.x) / ratio,
            static_cast<qreal>(clientCursor.y) / ratio);

        qreal visibleBand = 0.0;
        if (toolbar_ != nullptr) {
            const bool interactionActive = canvas_ != nullptr
                && canvas_->ActiveInteraction() != ui::InteractionKind::None;
            // App::HandleMessage WM_NCHITTEST (MessageLoop.cpp:141-152): the hit
            // test is what reveals an auto-hidden band.  It also carries the band
            // hover state, because the caption strip's mouse moves arrive as
            // non-client messages the widget never sees.
            toolbar_->UpdateAutoHideForCursor(clientPosition, interactionActive);
            visibleBand = toolbar_->VisibleToolbarHeight();
        }

        ui::WindowChromeHitTest hit;
        hit.windowRect = QRect(
            QPoint(windowRect.left, windowRect.top),
            QSize(windowRect.right - windowRect.left, windowRect.bottom - windowRect.top));
        hit.cursor = screenCursor;
        const NativeFrameMetrics& nativeMetrics = CurrentNativeFrameMetrics();
        hit.frameThicknessX = nativeMetrics.frameThicknessX;
        hit.frameThicknessY = nativeMetrics.frameThicknessY;
        hit.maximized = IsZoomed(window) != FALSE;
        hit.cursorInBand = toolbar_ != nullptr
            && clientPosition.y() >= 0.0
            && clientPosition.y() < visibleBand;
        // Resolve the control once and share it between the hover state and the
        // native hit code: the point, band and layout are identical.
        const ui::ToolbarControl control = hit.cursorInBand
            ? toolbar_->ControlAtHostPosition(clientPosition)
            : ui::ToolbarControl::None;
        if (toolbar_ != nullptr) {
            toolbar_->SetHoveredControl(control);
        }
        hit.cursorOverToolbarControl = control != ui::ToolbarControl::None;
        hit.cursorOverMinButton = control == ui::ToolbarControl::Minimize;
        hit.cursorOverMaxButton = control == ui::ToolbarControl::Maximize;
        hit.cursorOverCloseButton = control == ui::ToolbarControl::Close;
        *result = static_cast<qintptr>(HitCodeFor(ui::ResolveWindowChromeHit(hit)));
        return true;
    }
    case WM_NCLBUTTONDOWN: {
        // The HT*BUTTON hit codes make the cluster real non-client buttons
        // (Windows 11 uses them for the snap-layouts flyout).  DefWindowProc
        // cannot complete the click - the WM_NCCALCSIZE override leaves it no
        // caption rect - so the press is armed here and completed on release.
        // SetCapture routes the release to the client mouse path; consuming
        // the message keeps DefWindowProc out of its own dead-end tracking.
        const ui::ToolbarControl armed = HitCodeControl(static_cast<LRESULT>(msg->wParam));
        if (armed == ui::ToolbarControl::None) {
            // Not a caption button: DefWindowProc still needs the press (title
            // bar drag, resize, system menu).
            return false;
        }
        ncButtonArmed_ = armed;
        SetCapture(reinterpret_cast<HWND>(winId()));
        if (toolbar_ != nullptr) {
            toolbar_->SetPressedControl(armed);
        }
        *result = 0;
        return true;
    }
    case WM_CAPTURECHANGED:
        // Another window stealing the capture mid-press abandons the cycle.
        ncButtonArmed_ = ui::ToolbarControl::None;
        if (toolbar_ != nullptr) {
            toolbar_->SetPressedControl(ui::ToolbarControl::None);
        }
        return false;
    case WM_MOUSEMOVE:
        // Drag off/on the armed button mirrors the native push feel.
        if (ncButtonArmed_ != ui::ToolbarControl::None && (msg->wParam & MK_LBUTTON) != 0 && toolbar_ != nullptr) {
            const ui::ToolbarControl over = (ncButtonArmed_ == CaptionControlAtClientPosition(msg->lParam))
                ? ncButtonArmed_
                : ui::ToolbarControl::None;
            toolbar_->SetPressedControl(over);
        }
        return false;
    case WM_LBUTTONUP:
        // The release lands here while the press is captured; complete the
        // cycle only when it still lands on the armed button.
        if (ncButtonArmed_ != ui::ToolbarControl::None) {
            // Complete before ReleaseCapture: its WM_CAPTURECHANGED clears the
            // armed state.
            CompleteCaptionButtonCycle(CaptionControlAtClientPosition(msg->lParam));
            ReleaseCapture();
            *result = 0;
            return true;
        }
        return false;
    case WM_NCLBUTTONUP:
        // Defensive: a press armed without capture still completes here.
        CompleteCaptionButtonCycle(HitCodeControl(static_cast<LRESULT>(msg->wParam)));
        return false;
    case WM_NCMOUSEMOVE:
        // Ask for WM_NCMOUSELEAVE: the band's caption strip and the frame
        // edges are non-client, so a cursor leaving the window from there
        // never produces a client-area leave.
        if (!ncLeaveTracked_) {
            TRACKMOUSEEVENT track {};
            track.cbSize = sizeof(track);
            track.dwFlags = TME_LEAVE | TME_NONCLIENT;
            track.hwndTrack = msg->hwnd;
            ncLeaveTracked_ = TrackMouseEvent(&track) != FALSE;
        }
        return false;
    case WM_NCMOUSELEAVE:
        // The pressed visual and any armed press clear when the non-client
        // area loses the cursor.
        ncLeaveTracked_ = false;
        ncButtonArmed_ = ui::ToolbarControl::None;
        if (toolbar_ != nullptr) {
            toolbar_->SetPressedControl(ui::ToolbarControl::None);
        }
        // App WM_MOUSELEAVE (MessageLoop.cpp:369-396), for the non-client
        // band: still inside the band keeps it, anywhere else hides it.
        UpdateToolbarAutoHideAtBoundary();
        return false;
    case WM_NCPOINTERDOWN:
    case WM_NCPOINTERUPDATE:
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERLEAVE:
        SyncPenClientArea(msg->message, msg->wParam, msg->lParam);
        return false;
    case WM_MOUSELEAVE:
        // Qt's pen enter arms TrackMouseEvent, and Windows answers at once with
        // WM_MOUSELEAVE because the mouse - not the pen - is elsewhere.  Qt takes
        // that as the pointer leaving: it stops applying cursors to this window,
        // and the pen's moves never re-enter it, so the canvas keeps whatever
        // cursor was last shown.  While a pen hovers the window its leave comes
        // from WM_POINTERLEAVE (Qt) and the frame crossing (SyncPenClientArea).
        if (penInClient_ || penLeftForFrame_) {
            *result = 0;
            return true;
        }
        return false;
    default:
        break;
    }
    return false;
}

void QtMainWindow::SyncPenClientArea(unsigned int message, quintptr wParam, qintptr lParam) {
    POINTER_INPUT_TYPE type = PT_POINTER;
    if (GetPointerType(GET_POINTERID_WPARAM(wParam), &type) == FALSE || type != PT_PEN) {
        return;
    }
    QWindow* window = windowHandle();
    switch (message) {
    case WM_NCPOINTERDOWN:
    case WM_NCPOINTERUPDATE:
        // Qt's pen enter/leave follows the window rectangle (WM_POINTERENTER /
        // WM_POINTERLEAVE), not the client area the mouse path tracks.  Over the
        // caption strip and the resize edges DefWindowProc shows its own arrow
        // or resize cursor, and with no leave Qt never re-applies the widget
        // cursor when the pen comes back.  Leave here like the mouse does, and
        // deliver it now so the enter below cannot be merged with it.
        if (penInClient_) {
            penInClient_ = false;
            penLeftForFrame_ = true;
            QWindowSystemInterface::handleLeaveEvent(window);
            QWindowSystemInterface::flushWindowSystemEvents();
        }
        return;
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
        if (penLeftForFrame_) {
            penLeftForFrame_ = false;
            // Native coordinates: the physical screen point the message carries.
            const QPoint global(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            POINT client { global.x(), global.y() };
            ScreenToClient(reinterpret_cast<HWND>(winId()), &client);
            QWindowSystemInterface::handleEnterEvent(window, QPointF(client.x, client.y), QPointF(global));
        }
        penInClient_ = true;
        return;
    default:
        // WM_POINTERLEAVE: Qt sends its own leave, and its own enter when the
        // pen comes back into the window.
        penInClient_ = false;
        penLeftForFrame_ = false;
        penLeaveQueued_ = true;
        return;
    }
}

void QtMainWindow::CompleteCaptionButtonCycle(ui::ToolbarControl released) {
    const ui::ToolbarControl armed = ncButtonArmed_;
    ncButtonArmed_ = ui::ToolbarControl::None;
    if (toolbar_ != nullptr) {
        toolbar_->SetPressedControl(ui::ToolbarControl::None);
    }
    if (armed == ui::ToolbarControl::None || released != armed) {
        return;
    }
    switch (armed) {
    case ui::ToolbarControl::Minimize: showMinimized(); break;
    case ui::ToolbarControl::Maximize:
        IsWindowMaximized() ? showNormal() : showMaximized();
        UpdateChrome();
        break;
    case ui::ToolbarControl::Close: close(); break;
    default: break;
    }
}

ui::ToolbarControl QtMainWindow::CaptionControlAtClientPosition(qintptr lParam) const {
    if (toolbar_ == nullptr) {
        return ui::ToolbarControl::None;
    }
    const qreal ratio = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
    const QPointF clientPosition(
        static_cast<qreal>(GET_X_LPARAM(static_cast<LPARAM>(lParam))) / ratio,
        static_cast<qreal>(GET_Y_LPARAM(static_cast<LPARAM>(lParam))) / ratio);
    if (clientPosition.y() < 0.0 || clientPosition.y() >= toolbar_->VisibleToolbarHeight()) {
        return ui::ToolbarControl::None;
    }
    return toolbar_->ControlAtHostPosition(clientPosition);
}
#endif  // Q_OS_WIN

#if defined(Q_OS_WIN)
const QtMainWindow::NativeFrameMetrics& QtMainWindow::CurrentNativeFrameMetrics() {
    const HWND window = reinterpret_cast<HWND>(winId());
    const quintptr windowKey = reinterpret_cast<quintptr>(window);
    const UINT dpi = GetDpiForWindow(window);
    if (nativeFrameMetrics_.window == windowKey && nativeFrameMetrics_.dpi == dpi) {
        return nativeFrameMetrics_;
    }
    // Reference WindowFrameThicknessX/Y (Layout.cpp:110-113,
    // MessageLoop.cpp:68-70): the resize border plus the padded border at the
    // window's DPI.  Cached because a hit test asked for them per pointer
    // message; WM_DPICHANGED also drops the entry.
    nativeFrameMetrics_.window = windowKey;
    nativeFrameMetrics_.dpi = dpi;
    nativeFrameMetrics_.frameThicknessX =
        GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    nativeFrameMetrics_.frameThicknessY =
        GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    return nativeFrameMetrics_;
}

void QtMainWindow::InvalidateNativeFrameMetrics() {
    nativeFrameMetrics_.window = 0;
    nativeFrameMetrics_.dpi = 0;
}
#endif

void QtMainWindow::UpdateNativeFrameThickness() {
    if (toolbar_ == nullptr) {
        return;
    }
#if defined(Q_OS_WIN)
    if (windowHandle() == nullptr) {
        toolbar_->SetFrameThicknessX(0.0);
        return;
    }
    const qreal ratio = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
    toolbar_->SetFrameThicknessX(static_cast<qreal>(CurrentNativeFrameMetrics().frameThicknessX) / ratio);
#else
    // Only the Windows chrome removes the caption, so only Windows needs the
    // frame inset the maximized layout subtracts from the caption cluster.
    toolbar_->SetFrameThicknessX(0.0);
#endif
}

void QtMainWindow::UpdateChromeGeometry() {
    ++chromeGeometryPasses_;
    const bool maximized = IsWindowMaximized();
    const int band = qRound(cnote::appui::qt::ToolbarHeight(maximized));
    const int reserved = qRound(cnote::appui::qt::ReservedToolbarHeight(
        toolbar_ != nullptr && toolbar_->AutoHideEnabled(), maximized));
    if (sidebar_ != nullptr) {
        sidebar_->SetMaximized(maximized);
        sidebar_->SetHostClientRect(rect(), reserved);
    }
    if (toolbar_ != nullptr) {
        UpdateNativeFrameThickness();
        toolbar_->SetMaximized(maximized);
        // The widget owns the 120 ms reveal offset; the window only supplies the
        // band's width and the maximized state.
        toolbar_->setGeometry(0, qRound(toolbar_->ToolbarOffsetY()), width(), band);
    }
    // The sidebar overlays the canvas but stays below the toolbar band, so
    // the toolbar is the topmost child and the sidebar the one under it.
    // This runs on every reveal frame, and a raise() repaints the raised
    // widget whole, so only re-stack when that order is broken.
    QWidget* top = nullptr;
    QWidget* belowTop = nullptr;
    const QObjectList& stack = children();
    for (auto it = stack.crbegin(); it != stack.crend() && belowTop == nullptr; ++it) {
        auto* widget = qobject_cast<QWidget*>(*it);
        if (widget == nullptr || widget->isWindow()) {
            continue;
        }
        (top == nullptr ? top : belowTop) = widget;
    }
    if (top != toolbar_ || belowTop != sidebar_) {
        if (sidebar_ != nullptr) {
            sidebar_->raise();
        }
        if (toolbar_ != nullptr) {
            toolbar_->raise();
        }
    }
    if (contentLayout_ != nullptr && reservedTop_ != reserved) {
        reservedTop_ = reserved;
        contentLayout_->setContentsMargins(0, reserved, 0, 0);
    }
}

void QtMainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    UpdateChromeGeometry();
}

void QtMainWindow::UpdateToolbarAutoHideAtBoundary() {
    if (toolbar_ != nullptr) {
        toolbar_->UpdateAutoHideAtBoundary(mapFromGlobal(QPointF(ui::GlobalCursorPos())), CanvasInteractionActive());
    }
}

bool QtMainWindow::CanvasInteractionActive() const {
    return canvas_ != nullptr && canvas_->ActiveInteraction() != ui::InteractionKind::None;
}

bool QtMainWindow::eventFilter(QObject* watched, QEvent* event) {
    // After the window's first canvas frame, register the bundled
    // text fonts in idle time.  The registration parses both TTFs (~18 ms cold)
    // and the first text edit would otherwise stall on it.  A document that
    // already shows Shantell text registers during that first paint, so this
    // becomes a no-op there.
    if (!textFontsWarmScheduled_ && (watched == canvas_ || watched == toolbar_)
        && event->type() == QEvent::Paint) {
        textFontsWarmScheduled_ = true;
        QTimer::singleShot(0, this, []() { text::WarmTextFonts(); });
    }

    // The window-level input feeds the toolbar auto-hide (App::HandleMessage
    // WM_MOUSEMOVE / WM_LBUTTONDOWN / WM_MOUSELEAVE, MessageLoop.cpp:193-396):
    // the QWindow sees every move in client coordinates whichever child is
    // under the cursor, before that child starts an interaction on a press.
    if (watched == autoHideInputWindow_ && toolbar_ != nullptr) {
        switch (event->type()) {
            case QEvent::MouseMove:
            case QEvent::MouseButtonPress:
                toolbar_->UpdateAutoHideForCursor(static_cast<QMouseEvent*>(event)->position(), CanvasInteractionActive());
                break;
            case QEvent::Enter:
                toolbar_->UpdateAutoHideAtBoundary(static_cast<QEnterEvent*>(event)->position(), CanvasInteractionActive());
                break;
            case QEvent::Leave:
                UpdateToolbarAutoHideAtBoundary();
                break;
            default:
                break;
        }
    }

    // Reference SidebarOwnsKeyboardShortcuts (App.cpp:4069-4081): while the
    // pages panel owns the keyboard - the cursor is over it, or the sidebar
    // widget itself has focus (it is ClickFocus) - clipboard keys and Delete
    // act on the sidebar's pages (SidebarTargetPages) instead of the canvas
    // selection.  The claim happens on ShortcutOverride and the action on the
    // key press itself.
    if ((watched == canvas_ || watched == sidebar_) && sidebar_ != nullptr && sidebar_->SidebarVisible()
        && !sidebar_->PageJumpEditing()
        && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)) {
        auto* key = static_cast<QKeyEvent*>(event);
        const bool ctrl = key->modifiers().testFlag(Qt::ControlModifier);
        const bool pageKey = (ctrl && (key->key() == Qt::Key_C || key->key() == Qt::Key_X || key->key() == Qt::Key_V))
            || key->key() == Qt::Key_Delete;
        const bool sidebarOwnsKeys = watched == sidebar_
            || sidebar_->rect().contains(sidebar_->mapFromGlobal(ui::GlobalCursorPos()));
        if (pageKey && sidebarOwnsKeys) {
            const std::vector<std::size_t> pages = SidebarTargetPages();
            if (event->type() == QEvent::ShortcutOverride) {
                // Claim C/X/Delete unconditionally (copy/cut/delete always own
                // the key); V only when a page is actually on the clipboard,
                // otherwise an empty page clipboard would swallow a selection
                // paste.
                if (key->key() != Qt::Key_V || manager_.HasClipboardPages()) {
                    event->accept();
                    return true;
                }
            } else {
                bool handled = false;
                if (key->key() == Qt::Key_C) {
                    handled = controller_.CopyPages(pages);
                } else if (key->key() == Qt::Key_X) {
                    handled = controller_.CutPages(pages);
                } else if (key->key() == Qt::Key_V) {
                    handled = PasteSidebarPages(pages.back());
                } else {
                    handled = controller_.RemovePages(pages);
                }
                if (handled || key->key() != Qt::Key_V) {
                    event->accept();
                    return true;
                }
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void QtMainWindow::UpdateChrome() {
    const Document& document = controller_.DocumentRef();
    const std::size_t pages = document.PageCount();
    // While a document opens in the background the chrome names that file;
    // the one being replaced is no longer on screen.
    const QString documentLabel = !canvas_->LoadingLabel().isEmpty()
        ? canvas_->LoadingLabel()
        : (document.FilePath().empty()
                ? QStringLiteral("Untitled")
                : QFileInfo(QString::fromStdU16String(document.FilePath().u16string())).fileName());
    // A background export names its file until it lands.
    const QString fileLabel = controller_.ExportInProgress()
        ? QStringLiteral("%1 \u2014 Exporting %2\u2026").arg(documentLabel, exportingLabel_)
        : documentLabel;
    // The title that taskbar/Alt-Tab and any native frame show follows the
    // open document's file name, matching the toolbar band's own label.
    setWindowTitle(fileLabel);
    (void)pages;
    // The reference frontend has no status bar: file/zoom live in the toolbar
    // band and the page indicator lives in the sidebar, so the canvas keeps the
    // full client height above its chrome.
    const bool editorOwnsKeyboard = EditorOwnsKeyboard();
    if (saveAction_ != nullptr) {
        saveAction_->setEnabled(controller_.Dirty() && !editorOwnsKeyboard);
    }
    if (undoAction_ != nullptr) {
        undoAction_->setEnabled(controller_.CanUndo() && !editorOwnsKeyboard);
    }
    if (redoAction_ != nullptr) {
        redoAction_->setEnabled(controller_.CanRedo() && !editorOwnsKeyboard);
    }
    if (copyAction_ != nullptr) {
        const bool hasSelection = controller_.HasSelection() && !editorOwnsKeyboard;
        copyAction_->setEnabled(hasSelection);
        cutAction_->setEnabled(hasSelection);
    }
    if (toolbar_ != nullptr) {
        // While an edit owns the keyboard its content is still uncommitted: the
        // button must stay reachable so the click commits that content (and
        // then undoes), instead of looking dead and losing the edit.
        toolbar_->SetUndoRedoEnabled(
            !pendingOpen_.has_value() && (controller_.CanUndo() || editorOwnsKeyboard),
            !pendingOpen_.has_value() && (controller_.CanRedo() || editorOwnsKeyboard));
        toolbar_->SetTitle(fileLabel);
        toolbar_->SetMaximized(IsWindowMaximized());
        toolbar_->SetColorIndex(settings_.colorIndex);
        // The popup belongs to the text tool as a whole now: while a text edit
        // is open it shows that editor's format, otherwise the pending style
        // the next created text will inherit.
        toolbar_->SetTextFormatAvailable(controller_.EditingText() || activeTool_ == settings::Tool::Text);
        if (controller_.EditingText()) {
            const PageTextStyle style = TextStyleFromEditor(canvas_ != nullptr ? canvas_->TextEditor() : nullptr);
            toolbar_->SetTextFormatState(style, controller_.EditingTextObject()->alignment, settings_.textSizePreset);
        } else {
            toolbar_->SetTextFormatState(
                PageTextStyle {
                    settings_.textSizePresets[
                        std::min(settings_.textSizePreset, settings_.textSizePresets.size() - 1U)],
                    0xFF111827U,
                    settings_.textFontFamily,
                    settings_.textBold,
                    settings_.textItalic,
                    settings_.textUnderline,
                },
                settings_.textAlignment,
                settings_.textSizePreset);
        }
    }
    if (sidebar_ != nullptr) {
        sidebar_->SetDocument(pendingOpen_.has_value() ? nullptr : &document, controller_.PdfBackground());
        if (sidebarAction_ != nullptr) {
            sidebarAction_->setChecked(sidebar_->IsOpen());
        }
    }
    // The viewport-dependent fields are refreshed through their own entry
    // point so a pan/zoom tick never reaches the title, actions, editor style
    // or dialog models above.
    UpdateViewportChrome();
    if (newPageDialog_ != nullptr) {
        newPageDialog_->setDefaults(controller_.NewPageDefaults(), recentPageColors_);
    }
    // Editor focus precedence: the single-letter tool shortcuts stand down while
    // a text/LaTeX editor owns the keyboard (App::ShortcutAction::Tool*), and so
    // do the page keys - the legacy editor child window consumed PgUp/PgDn for
    // caret/scroll movement, so page navigation was only reachable from the
    // canvas.  The gate follows the controller's edit state, which is already
    // cleared by the time its EditStateChanged reaches this function (see
    // EditorOwnsKeyboard).
    // Editor focus precedence: every window shortcut stands down while a
    // text/LaTeX editor owns the keyboard - the editor's own bindings (Ctrl+B
    // bold, Ctrl+C/X/V clipboard, caret keys) take the keys instead, and
    // command shortcuts like zoom presets or tool keys must not fire mid-edit.
    // Command-state actions (save/undo/redo/copy/cut above) combine the gate
    // with their own applicability; the rest are simply disabled.
    // While a document opens in the background, commands would act on the
    // document it replaces: only open/new/new-window stay (they supersede it).
    const bool opening = pendingOpen_.has_value();
    for (QAction* action : actions()) {
        if (action == saveAction_ || action == undoAction_ || action == redoAction_
            || action == copyAction_ || action == cutAction_) {
            if (opening) {
                action->setEnabled(false);
            }
            continue;  // gated above with their command state
        }
        if (action == openAction_ || action == newAction_ || action == newWindowAction_) {
            action->setEnabled(!editorOwnsKeyboard);
            continue;
        }
        if (action == quickSizeAction_) {
            // Ctrl+W is context-sensitive: it opens the text-format popup
            // while editing, so only a background open disables it.  Skipping
            // it instead left it disabled for good once an open had landed.
            action->setEnabled(!opening);
            continue;
        }
        // One export at a time: the next starts once this one has landed.
        action->setEnabled(!editorOwnsKeyboard && !opening
            && !(action == exportAction_ && controller_.ExportInProgress()));
    }
    if (toolbar_ != nullptr) {
        toolbar_->SetAutoHideEnabled(settings_.autoHideToolbar);
    }
}

void QtMainWindow::UpdateViewportChrome() {
    // Everything a pan or zoom can change.  The zoom readout and the sidebar's
    // page indicator follow the visible page; title, command actions, editor
    // style and the New Page dialog model do not, so they stay on the full
    // UpdateChrome path.  A field that is not proven viewport-only
    // belongs in UpdateChrome, never here.
    if (toolbar_ != nullptr) {
        toolbar_->SetZoomLabel(QStringLiteral("%1%").arg(canvas_ != nullptr ? qRound(canvas_->Zoom() * 100.0) : 100));
        toolbar_->SetPageScale(canvas_ != nullptr ? canvas_->Zoom() : 1.0);
    }
    if (sidebar_ != nullptr) {
        sidebar_->SetCurrentPage(controller_.CurrentPageIndex());
    }
}

}  // namespace cnote::qt
