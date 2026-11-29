#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include <QElapsedTimer>
#include <QFont>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QWidget>

#include "cnote_ui_export.h"
#include "Document.h"
#include "settings/SettingsStoreQt.h"
#include "ui/LayoutQt.h"

class QFocusEvent;
class QPainter;
class QTimer;

namespace cnote::ui {

class QuickSizePopup;
class TextFormatPopup;
class PaletteMenuPopup;
class PaletteWheelOverlay;

// Hand-drawn inline editor state shared by the toolbar's zoom label and the
// sidebar's page indicator.  Exactly one owner at a time; `active` gates both
// paint and key handling, `text` is the pending digits.
struct InlineEdit {
    bool active = false;
    QString text {};
};

// The four transient toolbar surfaces.  One value is the truth: at most one is
// open, and every show/hide transition goes through Open/Toggle/CloseOverlay.
enum class OverlayId {
    None,
    PaletteMenu,
    PaletteWheel,
    QuickSize,
    TextFormat,
};

// Auto-hide animation phase.  `from`/`to` are the endpoints of the running
// segment; `RevealProgress()` is the interpolated value between them.
enum class RevealPhase {
    Hidden,
    Showing,
    Shown,
    Hiding,
};

// One control of the reference compact toolbar.  The geometry of every control
// comes from cnote::appui::qt::BuildToolbarLayout; this enum is the identity used
// for hit-testing, hover state and the per-control click intent.
enum class ToolbarControl {
    None,
    TitleMenu,
    Zoom,
    Minimize,
    Maximize,
    Close,
    Undo,
    Redo,
    SelectTool,
    MoveTool,
    TextTool,
    LatexTool,
    DrawTool,
    PanTool,
    EraseTool,
    CurrentColor,
};

// Discrete command intents the shell owns (plan step 6.2: one action per
// command, shared with menus/shortcuts; the widget never executes them).
enum class ToolbarCommand {
    Undo,
    Redo,
    Minimize,
    Maximize,
    Close,
    OpenTitleMenu,
    OpenPalettePicker,
};

// The reference compact toolbar (plan steps 6.1/6.3).
//
// Owns the toolbar strip (34 logical pixels, 39 maximized), its hover state,
// its auto-hide 120 ms reveal/hide animation, and the four reference overlays:
// the palette swatch menu, the palette/tool wheel, the quick-size brush popup
// and the text-format popup.  It holds only view state - the settings payload,
// the active tool, undo/redo availability, title/zoom labels and the current
// text format - and reports every command as a signal so the Qt shell can route
// it through its QActions.  No document, App, HWND or HDC state is involved.
//
// Placement contract: the widget occupies the full client width of its host
// window at y == 0 (the shell reserves appui::qt::ReservedToolbarHeight()).
// Overlays are children of window() positioned in host coordinates; the host
// must therefore be the top-level window, and it must not use a QLayout for the
// toolbar or its overlays.
class CNOTE_UI_EXPORT ToolbarWidget : public QWidget {
    Q_OBJECT

public:
    explicit ToolbarWidget(QWidget* parent = nullptr);
    ~ToolbarWidget() override;

    // --- model / settings payload ----------------------------------------
    void SetSettings(const settings::Settings& settings);
    [[nodiscard]] const settings::Settings& Settings() const { return settings_; }

    void SetActiveTool(settings::Tool tool);
    [[nodiscard]] settings::Tool ActiveTool() const { return activeTool_; }
    void SetUndoRedoEnabled(bool canUndo, bool canRedo);
    void SetTitle(const QString& title);
    [[nodiscard]] QString Title() const { return title_; }
    void SetZoomLabel(const QString& label);
    void SetMaximized(bool maximized);
    [[nodiscard]] bool Maximized() const { return maximized_; }
    // Current canvas page scale, used only for the quick-size preview diameter
    // (App::QuickSizePreviewDiameterForTool).  Defaults to the reference 1.0.
    void SetPageScale(qreal scale);
    [[nodiscard]] qreal PageScale() const { return pageScale_; }
    // The reference frontend draws its own minimize/maximize/close cluster in
    // the band (there is no native caption), so the Windows shell enables it;
    // platforms that keep native decorations leave it off.  The cluster's
    // geometry is always reserved by the layout either way.
    void SetCaptionButtonsVisible(bool visible);
    // Native frame width the reference subtracts from the caption cluster's
    // right edge while maximized (WindowFrameThicknessX, Layout.cpp:211) and the
    // reveal band's top inset (App.cpp:2465).  Logical pixels; the shell supplies
    // it from the window's DPI-scaled frame metrics.
    void SetFrameThicknessX(qreal thickness);

    // Text-format state for the popup's active buttons (filled from the active
    // edit; the popup is only shown while SetTextFormatAvailable(true)).
    void SetTextFormatAvailable(bool available);
    void SetTextFormatState(const std::optional<PageTextStyle>& style, TextAlignment alignment, std::size_t sizePreset);

    // --- geometry ---------------------------------------------------------
    [[nodiscard]] appui::qt::ToolbarLayout ComputeLayout() const;
    [[nodiscard]] appui::qt::ToolbarTitleLayout ComputeTitleLayout() const;
    [[nodiscard]] QRectF ControlRect(ToolbarControl control) const;
    [[nodiscard]] ToolbarControl ControlAt(const QPointF& widgetPosition) const;
    [[nodiscard]] ToolbarControl HoveredControl() const { return hovered_; }
    // Same hit test in host (window client) coordinates: the widget is offset
    // while the auto-hide reveal animation runs, so the native hit test cannot
    // use raw client positions.  The shell's WM_NCHITTEST and the widget's own
    // mouse routing must agree on where the controls are.
    [[nodiscard]] ToolbarControl ControlAtHostPosition(const QPointF& hostPosition) const;
    // Hover state driven by the native hit test, which also sees the moves
    // Windows routes as non-client (the band's caption strip) and therefore
    // never reaches the widget's own mouse handlers.  The caller resolves the
    // control once with ControlAtHostPosition and shares that result with the
    // native hit code.
    void SetHoveredControl(ToolbarControl control);
    // Pressed state of the in-client caption buttons.  The Windows shell's hit
    // test answers HT*BUTTON for the cluster, so the press cycle runs in the
    // non-client space and arrives as WM_NCLBUTTONDOWN/UP (wParam = the HT
    // code) instead of widget mouse events; the shell mirrors it here so the
    // native pressed fill can be drawn.  Widget-driven clicks (tests, touch
    // paths that stay client-space) set and clear it in the mouse handlers.
    void SetPressedControl(ToolbarControl control);
    [[nodiscard]] ToolbarControl PressedControl() const { return pressed_; }
    [[nodiscard]] static std::optional<settings::Tool> ToolForControl(ToolbarControl control);
    [[nodiscard]] static ToolbarControl ControlForTool(settings::Tool tool);

    // --- zoom inline edit -------------------------------------------------
    void BeginZoomEdit();
    void CancelZoomEdit();
    void CommitZoomEdit();
    [[nodiscard]] bool ZoomEditing() const { return zoomEdit_.active; }

    // --- overlays ---------------------------------------------------------
    // The single open overlay, if any.  The per-overlay *Visible() accessors
    // below derive from this value rather than from widget visibility, so a
    // host-side hide can never leave the widget and the model disagreeing.
    [[nodiscard]] OverlayId ActiveOverlay() const { return activeOverlay_; }
    // The host-space canvas rect (client area below the reserved toolbar band)
    // that anchors and clamps the overlays - the reference App::CanvasRect.
    // The shell needs it to resolve the Ctrl+W cursor anchor's out-of-canvas
    // fallback (App::ToggleQuickSizePopup, ToolbarState.cpp).
    [[nodiscard]] QRectF HostCanvasRect() const;
    void ShowQuickSizePopup(settings::Tool tool, const QPointF& hostAnchor);
    void HideQuickSizePopup();
    // Writes a quick-size drag that is still held when the host window closes.
    void CommitPendingQuickSize();
    [[nodiscard]] bool QuickSizePopupVisible() const;
    [[nodiscard]] QRect QuickSizePopupBounds() const;
    [[nodiscard]] bool QuickSizeSliderDragging() const;
    [[nodiscard]] float QuickSizeValue() const;
    [[nodiscard]] settings::Tool QuickSizeTool() const;

    void ShowTextFormatPopup(const QRectF& editRectInHost);
    void HideTextFormatPopup();
    [[nodiscard]] bool TextFormatPopupVisible() const;
    [[nodiscard]] QRect TextFormatPopupBounds() const;

    void TogglePaletteMenu();
    void HidePaletteMenu();
    [[nodiscard]] bool PaletteMenuVisible() const;
    [[nodiscard]] QRectF PaletteMenuBounds() const;

    // Reference entry (App::TogglePaletteWheel, ToolbarState.cpp:127-159): the
    // wheel opens centred on the cursor, or - when the cursor is outside the
    // host client rect - below the toolbar's current-colour swatch.  The shell
    // uses this overload; the explicit-anchor one stays public for callers and
    // tests that already know the host-space centre.
    void TogglePaletteWheel();
    void TogglePaletteWheel(const QPointF& hostCenter);
    void HidePaletteWheel();
    [[nodiscard]] bool PaletteWheelVisible() const;
    // Host-space centre the open wheel is anchored on (the zoom anchor the
    // reference passes to ApplyZoomPreset, MessageLoop.cpp:427).
    [[nodiscard]] QPointF PaletteWheelCenter() const { return wheelCenter_; }
    [[nodiscard]] std::optional<std::size_t> PaletteWheelHoverIndex() const { return wheelHoverIndex_; }
    [[nodiscard]] std::vector<settings::Tool> PaletteWheelDisplayedTools() const;

    void CloseOverlays();
    [[nodiscard]] bool AnyOverlayVisible() const;

    // Applies/updates the palette color index; mirror of App::SetColorIndex's
    // view state (the shell owns the actual stroke recoloring).
    void SetColorIndex(std::size_t index);

    // --- auto-hide (plan step 6.1, App.cpp:2298-2600) ---------------------
    void SetAutoHideEnabled(bool enabled);
    [[nodiscard]] bool AutoHideEnabled() const { return settings_.autoHideToolbar; }
    void SetRevealed(bool revealed);
    [[nodiscard]] bool Revealed() const {
        return reveal_.phase == RevealPhase::Showing || reveal_.phase == RevealPhase::Shown;
    }
    [[nodiscard]] RevealPhase Phase() const { return reveal_.phase; }
    [[nodiscard]] qreal RevealProgress() const { return revealProgress_; }
    // `hostPosition` is in host (window) coordinates, `interactionActive` is the
    // reference guard list of active drags/editors.
    void UpdateAutoHideForCursor(const QPointF& hostPosition, bool interactionActive);
    // The cursor entered or left the host's client area at `hostPosition`
    // (qt::ResolveToolbarAutoHideAtBoundary): inside the band area reveals,
    // anywhere else hides, under the same guards as UpdateAutoHideForCursor.
    void UpdateAutoHideAtBoundary(const QPointF& hostPosition, bool interactionActive);
    // Current vertical offset inside the host for the reveal animation
    // (App::ToolbarOffsetYForProgress).
    [[nodiscard]] qreal ToolbarOffsetY() const;
    // App::VisibleToolbarHeight: the band height while the toolbar counts as
    // visible - auto-hide off, revealed, mid-animation, or an editor/overlay
    // owning the band - otherwise 0.  The native hit test uses it to decide
    // whether the band's non-control strip is a caption drag area.
    [[nodiscard]] qreal VisibleToolbarHeight() const;

    [[nodiscard]] QSize sizeHint() const override;

signals:
    void CommandTriggered(ToolbarCommand command);
    void ToolSelected(settings::Tool tool);
    void ColorSelected(std::size_t colorIndex);
    // The reference palette "..." picker (App::OpenToolbarPaletteSwapMenu).
    void PalettePickerRequested();
    void ZoomTextCommitted(const QString& text);
    // A live brush-size change while the quick-size popup is dragged or typed
    // into; the shell applies it to its model and visuals but writes nothing.
    void BrushSizeChanged(settings::Tool tool, float size);
    // The interaction ended (pointer release, committed text edit, or a hide
    // that flushes a held drag); the shell writes the one settings file.
    void BrushSizeCommitted(settings::Tool tool, float size);
    void TextAlignCycleRequested();
    void TextBoldToggleRequested();
    void TextItalicToggleRequested();
    void TextUnderlineToggleRequested();
    void TextSizePresetChanged(std::size_t presetIndex);
    void TextFontFamilyChanged(TextFontFamily family);
    void PaletteOverlayToggled(bool open);
    void ZoomPresetRequested(float zoom);
    // The reference tool-button context menu (App::HandleToolbarRightClick,
    // App.cpp:6195-6239) toggles a tool's Quick Wheel membership; the shell
    // owns persisting it into settings.
    void WheelToolToggled(settings::Tool tool);
    void RevealProgressChanged(qreal progress);
    void RevealStateChanged(bool revealed);
    void ToolbarGeometryChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool event(QEvent* event) override;

private:
    // The control layout and the text-measured title layout, cached together.
    // Native hit testing asks for a rect on every mouse message, and the title
    // and zoom rects require font text measurement; rebuilding both per control
    // (and again per hover/code pass) dominated a hit test.  The cache key is
    // every input that changes a rect: widget size, DPR, font, title/zoom text,
    // maximized state, native frame inset, and the palette/tool counts
    // BuildToolbarLayout receives.  Auto-hide and reveal state move the widget
    // in host space but do not change its local rects.
    struct LayoutCache {
        QSize size {};
        qreal devicePixelRatio = 0.0;
        QFont font {};
        QString title {};
        QString zoomLabel {};
        bool maximized = false;
        qreal frameThicknessX = 0.0;
        std::size_t paletteSize = 0;
        int activeTool = 0;
        appui::qt::ToolbarLayout layout {};
        appui::qt::ToolbarTitleLayout titleLayout {};
    };
    [[nodiscard]] const LayoutCache& CachedLayout() const;
    [[nodiscard]] static QRectF ControlRectIn(const LayoutCache& cache, ToolbarControl control);
    // Repaints only the rects whose hover/pressed fill changed, instead of the
    // whole band (the fills are the only pixels those states affect).
    void UpdateControlRepaint(ToolbarControl control);

    void UpdateToolbarGeometry();
    void PaintBand(QPainter& painter);
    // The only writer of the reveal state: starts (or snaps) the transition to
    // `revealed`, emits RevealStateChanged when the exposed truth changes, and
    // always leaves geometry and RevealProgressChanged consistent.
    void SetRevealTarget(bool revealed, bool animate = true);
    void OnRevealTick();
    // Overlay truth: at most one is open.  Opening always closes the previous
    // one; closing only acts when `id` is active.
    void OpenOverlay(OverlayId id);
    void ToggleOverlay(OverlayId id);
    void CloseOverlay(OverlayId id);
    [[nodiscard]] bool MayShowOverlay(OverlayId id) const;
    void EnsureOverlays();
    void PositionOverlays();
    void UpdateQuickSizePopupState(settings::Tool tool);
    void OnQuickSizeChanged(settings::Tool tool, float size);
    void OnQuickSizeCommitted(settings::Tool tool, float size);
    void OnTextFormatChanged();
    void OnPaletteSelection(std::size_t index);
    void OnPaletteToolSelection(settings::Tool tool);
    // Right-click on a tool button or the zoom indicator shows the "Add/Remove
    // from Quick Wheel" menu (App::HandleToolbarRightClick).  Returns true when
    // the click landed on a tool rect and the menu was shown.
    bool ShowWheelToolMenu(const QPointF& widgetPosition, const QPoint& globalPosition);
    [[nodiscard]] bool IsToolInWheel(settings::Tool tool) const;
    void OnWheelZoomModeChanged(bool zoomPresetMode);
    void SetTextFormatFontMenuOpen(bool open);
    void SetTextFormatSizeMenuOpen(bool open);
    void ToggleTextFormatBold();
    void ToggleTextFormatItalic();
    void ToggleTextFormatUnderline();
    void ZoomCommitIfEditing();
    [[nodiscard]] QRectF HostClientRect() const;

    settings::Settings settings_ {};
    settings::Tool activeTool_ = settings::Tool::Draw;
    bool canUndo_ = false;
    bool canRedo_ = false;
    QString title_ {};
    QString zoomLabel_ {};
    bool maximized_ = false;
    bool captionButtonsVisible_ = false;
    qreal frameThicknessX_ = 0.0;
    qreal pageScale_ = 1.0;
    bool textFormatAvailable_ = false;
    std::optional<PageTextStyle> formatStyle_ {};
    TextAlignment formatAlignment_ = TextAlignment::Left;
    std::size_t formatSizePreset_ = 1;  // medium until the shell reports otherwise
    ToolbarControl hovered_ = ToolbarControl::None;
    ToolbarControl pressed_ = ToolbarControl::None;
    InlineEdit zoomEdit_ {};
    mutable std::optional<LayoutCache> layoutCache_ {};

    struct RevealState {
        RevealPhase phase = RevealPhase::Shown;
        qreal from = 1.0;
        qreal to = 1.0;
    };
    RevealState reveal_ {};
    qreal revealProgress_ = 1.0;
    QTimer* revealTimer_ = nullptr;
    QElapsedTimer revealClock_ {};

    OverlayId activeOverlay_ = OverlayId::None;

    std::optional<std::size_t> wheelHoverIndex_ {};
    QRectF textFormatEditRect_ {};

    // Overlays are parented to window() and tracked with QPointer semantics via
    // Qt's parent ownership; the raw pointers are cleared on destruction.
    QuickSizePopup* quickSizePopup_ = nullptr;
    TextFormatPopup* textFormatPopup_ = nullptr;
    PaletteMenuPopup* paletteMenuPopup_ = nullptr;
    PaletteWheelOverlay* paletteWheel_ = nullptr;
    QPointF wheelCenter_ {};

    friend class QuickSizePopup;
    friend class TextFormatPopup;
    friend class PaletteMenuPopup;
    friend class PaletteWheelOverlay;
};

// Process-wide diagnostic counters for the chrome regression tests.  A layout
// build is one cache miss in CachedLayout(); hover and hit tests must reuse the
// cache.  A hit is one in-band ControlAt() point resolution; the Windows
// hit-test message must resolve the cursor exactly once.
[[nodiscard]] std::uint64_t ToolbarLayoutBuildCount() noexcept;
void ResetToolbarLayoutBuildCount() noexcept;
[[nodiscard]] std::uint64_t ToolbarHitTestCount() noexcept;
void ResetToolbarHitTestCount() noexcept;

}  // namespace cnote::ui
