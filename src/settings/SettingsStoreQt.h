#pragma once

#include "Document.h"
#include "settings/KeyBindingQt.h"

#include <QKeySequence>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cnote::settings {

inline constexpr std::size_t kZoomPresetCount = 5;
inline constexpr std::size_t kMaxRecentDocuments = 10;
inline constexpr std::size_t kMaxPaletteColors = 12;
inline constexpr std::size_t kTextSizePresetCount = 3;
inline constexpr float kMinZoom = 0.35f;
inline constexpr float kMaxZoom = 4.0f;
inline constexpr float kMaxBrushSize = 20.0f;

inline constexpr std::array<std::uint32_t, 10> kDefaultPageColors {
    0xFFFFFFFFU,
    0xFFFFFBF5U,
    0xFFF4F0E6U,
    0xFFE3E7EFU,
    0xFFBFC7D4U,
    0xFF1C2430U,
    0xFF161C26U,
    0xFF12171FU,
    0xFF10161FU,
    0xFF090D12U,
};

// The application chrome's colour theme.  Dark is a monochrome dark grey,
// Oled is pure black, Light is a light grey; each takes accentColor as its
// accent.
enum class Theme {
    Dark,
    Oled,
    Light,
};

// The canvas backdrop that goes with each theme: picking a theme resets
// canvasColor and acrylicTintColor to it.
[[nodiscard]] constexpr std::uint32_t ThemeCanvasColor(Theme theme) {
    switch (theme) {
    case Theme::Oled:
        return 0xFF000000U;
    case Theme::Light:
        return 0xFFE4E4E4U;
    case Theme::Dark:
        break;
    }
    return 0xFF1C1C1CU;
}

inline constexpr std::uint32_t kDefaultCanvasColor = ThemeCanvasColor(Theme::Dark);

// The selection purple: the chrome accent until the user picks another.
inline constexpr std::uint32_t kDefaultAccentColor = 0xFF6965DBU;

// Dark pages defaults: the lightest dark page preset and a soft light ink.
inline constexpr std::uint32_t kDefaultDarkPaperColor = 0xFF1C2430U;
inline constexpr std::uint32_t kDefaultDarkInkColor = 0xFFD8DEE9U;

// Portable restatements of the legacy App enums that the settings file stores.
enum class Tool {
    Select,
    Move,
    Text,
    Latex,
    Draw,
    Pan,
    Erase,
    Zoom,
};

enum class DrawCursorKind {
    Dot,
    PrecisionCrosshair,
};

// What shows through the canvas around the pages.  Solid paints
// canvasColor; the others clear it so the desktop shows through, as is
// (Transparent) or as a blur of whatever lies behind the window (Acrylic),
// under acrylicTintColor at acrylicTintOpacity.
// ui::WindowBackdropSupported says which ones this system can show.
enum class CanvasBackdrop {
    Solid,
    Transparent,
    Acrylic,
};

struct NamedPalette {
    std::u16string name {};
    std::vector<std::uint32_t> colors {};

    bool operator==(const NamedPalette&) const = default;
};

struct ShortcutBinding {
    ShortcutAction action = ShortcutAction::ToolDraw;
    QKeySequence sequence {};

    bool operator==(const ShortcutBinding&) const = default;
};

std::vector<std::uint32_t> DefaultPalette();
std::array<ShortcutBinding, kShortcutActionCount> DefaultShortcutBindings();

// Brush-size value codecs shared by the settings file and the dialogs, so no
// snapping/formatting rule is duplicated between the store and the UI.
[[nodiscard]] float SnapBrushSize(float size);
bool TryParseBrushSizePresets(std::string_view value, std::vector<float>& presets);
[[nodiscard]] std::string FormatBrushSizePresets(const std::vector<float>& presets);
[[nodiscard]] std::string FormatBrushSizeValue(float size);

// In-memory image of `settings.ini`; the defaults are the legacy member
// initializers in src/App.h, so a missing file or unparsable field keeps them.
struct Settings {
    std::vector<std::uint32_t> palette = DefaultPalette();
    std::vector<NamedPalette> savedPalettes {};
    std::size_t colorIndex = 0;
    std::size_t paletteIndex = 0;
    std::uint32_t defaultPageColor = kDefaultPageColors.front();
    // Global new-page size as an index into ui::DimensionPresets(); the default
    // is A4 Portrait.  A missing or out-of-range stored value keeps this
    // default.  Custom sizes stay per-project, so they are not a preset here.
    std::size_t defaultPageSizePreset = 3;
    std::vector<std::filesystem::path> recentDocumentPaths {};
    float drawBrushSize = 3.0f;
    float eraseBrushSize = 3.0f;
    float quickSizeSliderMax = 20.0f;
    std::vector<float> brushSizePresets {};
    // The text tool's pending style: the Ctrl+W text-format popup edits these
    // before a text object exists and AddTextObject seeds them, mirroring how
    // the brush sizes persist per tool.  The size is a static preset (no zoom
    // scaling): textSizePreset selects small/medium/large from
    // textSizePresets, both in page units; the dropdown defaults to medium
    // (index 1) until the user picks another preset.
    TextFontFamily textFontFamily = TextFontFamily::ShantellSans;
    bool textBold = false;
    bool textItalic = false;
    bool textUnderline = false;
    TextAlignment textAlignment = TextAlignment::Left;
    std::size_t textSizePreset = 1;
    std::array<float, kTextSizePresetCount> textSizePresets { 16.0f, 24.0f, 36.0f };
    DrawCursorKind drawCursorKind = DrawCursorKind::Dot;
    float drawCursorSize = 8.0f;
    Theme theme = Theme::Dark;
    // Opaque RGB (alpha is always 0xFF): the chrome's highlights and the
    // canvas selection boxes.
    std::uint32_t accentColor = kDefaultAccentColor;
    CanvasBackdrop canvasBackdrop = CanvasBackdrop::Solid;
    // Opaque RGB (alpha is always 0xFF).  The tint opacity runs 0..1; 0 shows
    // the system acrylic material untouched.
    std::uint32_t canvasColor = kDefaultCanvasColor;
    std::uint32_t acrylicTintColor = kDefaultCanvasColor;
    float acrylicTintOpacity = 0.0f;
    // Dark pages recolor the page background and annotation ink at draw time;
    // the document is never modified.  Both colours are opaque RGB (alpha is
    // always 0xFF).  darkPaletteName is a savedPalettes entry used for
    // annotations on dark pages; empty means Auto (annotations are recolored
    // like the page), and a name no saved palette has also means Auto.
    bool darkPages = false;
    std::uint32_t darkPaperColor = kDefaultDarkPaperColor;
    std::uint32_t darkInkColor = kDefaultDarkInkColor;
    std::u16string darkPaletteName {};
    float inputSpacing = 0.85f;
    float inputSmoothing = 0.3f;
    float strokeSmoothing = 0.55f;
    float dashLength = 3.0f;
    float dashGap = 2.0f;
    unsigned int autoSaveIntervalSeconds = 60;
    bool autoHideToolbar = false;
    bool embedProjectInExportedPdfs = true;
    // Scribbling back and forth over ink with the draw tool erases it.
    bool scratchToErase = true;
    std::array<float, kZoomPresetCount> zoomPresets {};
    std::vector<Tool> wheelTools {};
    std::array<ShortcutBinding, kShortcutActionCount> shortcuts = DefaultShortcutBindings();

    bool operator==(const Settings&) const = default;
};

// Portable settings storage for the Qt frontend (plan steps 6.4/6.5).
//
// Path rules:
//   Windows  %APPDATA%/cnote/settings.ini, or `cnote.settings.ini` in the
//            working directory when APPDATA is unset (unchanged legacy rule).
//   other    QStandardPaths::AppConfigLocation plus settings.ini, once the
//            application is named "cnote" with no organization component.
//   override OverrideSettingsPath() replaces both for the whole process (the
//            headless capture mode's scratch settings).
//
// Parse and serialize mirror src/AppSettings.cpp key-for-key.  Persistence goes
// through QSaveFile, so a failed write/commit leaves the previous destination
// untouched.  The store has no document state: nothing here can change a
// document's dirty flag.
class SettingsStoreQt {
public:
    SettingsStoreQt();
    explicit SettingsStoreQt(std::filesystem::path path);

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

    // Missing file: defaults.  Unreadable file: defaults.  Invalid fields keep
    // the legacy ignore/clamp semantics.  Settings parsed from a file whose
    // stats are unchanged are shared with later stores, so opening a window
    // does not reread and reparse what another window already has; a Save
    // updates that shared copy from the bytes it committed.
    [[nodiscard]] Settings Load() const;

    // Diagnostics: how many times Load() has read and parsed a settings file
    // in this process.  A shared unchanged file does not count again.
    [[nodiscard]] static std::uint64_t FileReadCount();

    // Writes `settings`, creating the destination directory first.  Returns
    // false when nothing was written; the previous file is never replaced by a
    // partial or failed write.
    bool Save(const Settings& settings) const;

    static std::filesystem::path ResolveSettingsPath();
    // Every store constructed afterwards uses `path` instead of the platform
    // location.  Call before any window loads its settings.
    static void OverrideSettingsPath(std::filesystem::path path);

    // Exposed for the parity harness and tests: parse/serialize the exact text
    // form shared with the legacy Win32 writer.
    [[nodiscard]] static Settings ParseText(std::string_view text);
    [[nodiscard]] static std::string Serialize(const Settings& settings);

private:
    std::filesystem::path path_ {};
};

}  // namespace cnote::settings
