// Offscreen Qt settings-dialog test (migration plan step 6.2).
//
// Drives the real SettingsDialogQt the way a user would (buttons, sliders, line
// edits, key events) and asserts the observable contract: the legacy control
// inventory, palette add/remove/hex/HSL/named-palette semantics, drawing
// clamping, zoom/quick-size/brush-preset parsing, shortcut capture and duplicate
// clearing, live apply during a slider drag with one persistent write on
// release, discrete edits persisting immediately, refresh-on-open, modeless
// ownership, tab order and deterministic screenshots.

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSlider>
#include <QStandardPaths>
#include <QString>
#include <QTabWidget>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "TestScratch.h"
#include "settings/SettingsStoreQt.h"
#include "ui/SettingsDialogQt.h"
#include "ui/SettingsFormatQt.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", message.c_str());
    }
}

std::filesystem::path ScratchDirectory(const char* name) {
    const std::filesystem::path scratch = cnote::test::UniqueScratchPath(std::string("cnote-dialog-") + name);
    std::error_code error;
    std::filesystem::remove_all(scratch, error);
    std::filesystem::create_directories(scratch, error);
    Check(!error, std::string("create scratch directory ") + scratch.string());
    return scratch;
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

template <typename T>
T* Find(QWidget& dialog, const char* name) {
    T* widget = dialog.findChild<T*>(QString::fromUtf8(name));
    Check(widget != nullptr, std::string("control exists: ") + name);
    return widget;
}

void UseTempSettingsHome(const std::filesystem::path& scratch) {
#ifdef _WIN32
    qputenv("APPDATA", scratch.string().c_str());
#else
    qputenv("XDG_CONFIG_HOME", scratch.string().c_str());
#endif
}

std::string ScreenshotHash(QWidget& widget, const char* label) {
    const QImage image = widget.grab().toImage();
    Check(!image.isNull(), std::string("screenshot rendered: ") + label);
    const QByteArray bytes(
        reinterpret_cast<const char*>(image.constBits()),
        static_cast<qsizetype>(image.sizeInBytes()));
    const QByteArray hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    const std::string hex = hash.toHex().toStdString();
    std::printf("screenshot %-10s %dx%d sha256=%s\n", label, image.width(), image.height(), hex.c_str());
    return hex;
}

cnote::settings::Settings MakeSettings(std::vector<std::uint32_t> palette) {
    cnote::settings::Settings settings;
    settings.palette = std::move(palette);
    return settings;
}

class KeyPressCounter : public QWidget {
public:
    void keyPressEvent(QKeyEvent* event) override {
        ++count;
        QWidget::keyPressEvent(event);
    }

    int count = 0;
};

// 1. The legacy control inventory, with the legacy ranges.
void ControlInventory(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    s::Settings settings = MakeSettings({ 0xFF000000U, 0xFF2563EBU, 0xFFDC2626U });
    cnote::ui::SettingsDialogQt dialog(settings, s::SettingsStoreQt(scratch / "settings.ini"), nullptr);

    auto* tabs = Find<QTabWidget>(dialog, "categoryTabs");
    const QStringList categories {
        QStringLiteral("Palette"), QStringLiteral("Drawing"), QStringLiteral("Sizes"),
        QStringLiteral("View"), QStringLiteral("Documents"), QStringLiteral("Shortcuts"),
    };
    Check(tabs != nullptr && tabs->count() == categories.size(), "six settings categories");
    if (tabs != nullptr && tabs->count() == categories.size()) {
        for (int index = 0; index < categories.size(); ++index) {
            Check(tabs->tabText(index) == categories[index], "category " + categories[index].toStdString());
        }
        // Each control lives on the tab named for its category.
        const std::pair<const char*, const char*> placements[] {
            { "hexColorEdit", "Palette" },
            { "stabilizationSlider", "Drawing" },
            { "dashGapSlider", "Drawing" },
            { "scratchToEraseCheck", "Drawing" },
            { "quickSizeSliderMaxEdit", "Sizes" },
            { "brushSizePresetEdit", "Sizes" },
            { "textSizePresetEdit1", "Sizes" },
            { "themeCombo", "View" },
            { "accentColorEdit", "View" },
            { "drawCursorKindCombo", "View" },
            { "drawCursorSizeSlider", "View" },
            { "canvasBackdropCombo", "View" },
            { "canvasColorEdit", "View" },
            { "acrylicTintColorEdit", "View" },
            { "acrylicTintOpacitySlider", "View" },
            { "darkPagesCheck", "View" },
            { "darkPaperColorEdit", "View" },
            { "darkInkColorEdit", "View" },
            { "darkPaletteCombo", "View" },
            { "autoHideToolbarCheck", "View" },
            { "zoomPresetEdit1", "View" },
            { "defaultPageSizeCombo", "Documents" },
            { "autoSaveSlider", "Documents" },
            { "embedProjectInPdfCheck", "Documents" },
            { "shortcutList", "Shortcuts" },
        };
        for (const auto& [name, category] : placements) {
            auto* control = Find<QWidget>(dialog, name);
            QWidget* page = tabs->widget(static_cast<int>(categories.indexOf(QString::fromUtf8(category))));
            Check(control != nullptr && page != nullptr && page->isAncestorOf(control),
                std::string(name) + " is on the " + category + " tab");
        }
    }

    auto* paletteList = Find<QListWidget>(dialog, "paletteList");
    Find<QPushButton>(dialog, "addColorButton");
    Find<QPushButton>(dialog, "removeColorButton");
    Find<QLineEdit>(dialog, "hexColorEdit");
    auto* hue = Find<QSlider>(dialog, "hueSlider");
    auto* saturation = Find<QSlider>(dialog, "saturationSlider");
    auto* lightness = Find<QSlider>(dialog, "lightnessSlider");
    Find<QLabel>(dialog, "hueLabel");
    Find<QLabel>(dialog, "saturationLabel");
    Find<QLabel>(dialog, "lightnessLabel");
    Find<QLineEdit>(dialog, "savedPaletteNameEdit");
    Find<QPushButton>(dialog, "savePaletteButton");
    Find<QPushButton>(dialog, "applyPaletteButton");
    Find<QPushButton>(dialog, "deletePaletteButton");
    Find<QListWidget>(dialog, "savedPaletteList");
    Check(paletteList != nullptr && paletteList->count() == 3, "palette list shows every colour");

    auto* stabilization = Find<QSlider>(dialog, "stabilizationSlider");
    auto* spacing = Find<QSlider>(dialog, "spacingSlider");
    auto* strokeSmoothing = Find<QSlider>(dialog, "strokeSmoothingSlider");
    auto* cursorKind = Find<QComboBox>(dialog, "drawCursorKindCombo");
    auto* cursorSize = Find<QSlider>(dialog, "drawCursorSizeSlider");
    auto* dashLength = Find<QSlider>(dialog, "dashLengthSlider");
    auto* dashGap = Find<QSlider>(dialog, "dashGapSlider");
    auto* autoSave = Find<QSlider>(dialog, "autoSaveSlider");
    Find<QCheckBox>(dialog, "autoHideToolbarCheck");
    Find<QCheckBox>(dialog, "embedProjectInPdfCheck");
    Find<QCheckBox>(dialog, "scratchToEraseCheck");
    Find<QCheckBox>(dialog, "darkPagesCheck");
    Find<QLineEdit>(dialog, "darkPaperColorEdit");
    Find<QLineEdit>(dialog, "darkInkColorEdit");
    auto* darkPalette = Find<QComboBox>(dialog, "darkPaletteCombo");
    Check(darkPalette != nullptr && darkPalette->count() == 1 && darkPalette->itemText(0) == QStringLiteral("Auto"),
        "dark annotation palette starts with Auto");
    Check(hue != nullptr && hue->minimum() == 0 && hue->maximum() == 360, "hue slider 0..360");
    Check(saturation != nullptr && saturation->minimum() == 0 && saturation->maximum() == 100, "saturation slider 0..100");
    Check(lightness != nullptr && lightness->minimum() == 0 && lightness->maximum() == 100, "lightness slider 0..100");
    Check(stabilization != nullptr && stabilization->minimum() == 5 && stabilization->maximum() == 95, "stabilization slider 5..95");
    Check(spacing != nullptr && spacing->minimum() == 5 && spacing->maximum() == 405, "spacing slider 5..405");
    Check(strokeSmoothing != nullptr && strokeSmoothing->minimum() == 0 && strokeSmoothing->maximum() == 100, "stroke smoothing slider 0..100");
    Check(cursorSize != nullptr && cursorSize->minimum() == 4 && cursorSize->maximum() == 24, "draw cursor size slider 4..24");
    Check(dashLength != nullptr && dashLength->minimum() == 5 && dashLength->maximum() == 80, "dash length slider 5..80");
    Check(dashGap != nullptr && dashGap->minimum() == 5 && dashGap->maximum() == 80, "dash gap slider 5..80");
    Check(autoSave != nullptr && autoSave->minimum() == 0 && autoSave->maximum() == 300, "auto save slider 0..300");
    Check(cursorKind != nullptr && cursorKind->count() == 2 && cursorKind->itemText(0) == QStringLiteral("Dot")
            && cursorKind->itemText(1) == QStringLiteral("Precision Crosshair"),
        "draw cursor kind choices");
    for (int index = 1; index <= 5; ++index) {
        Find<QLineEdit>(dialog, ("zoomPresetEdit" + std::to_string(index)).c_str());
    }
    Find<QLineEdit>(dialog, "quickSizeSliderMaxEdit");
    Find<QLineEdit>(dialog, "brushSizePresetEdit");

    auto* shortcutList = Find<QListWidget>(dialog, "shortcutList");
    Find<QPushButton>(dialog, "changeShortcutButton");
    Find<QPushButton>(dialog, "clearShortcutButton");
    Find<QLabel>(dialog, "shortcutHintLabel");
    Check(shortcutList != nullptr && shortcutList->count() == static_cast<int>(s::ShortcutDefinitions().size()),
        "shortcut list shows every action");
}

// 2. Palette add/remove/hex/HSL/named-palette semantics.
void PaletteOperations(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path path = scratch / "palette-settings.ini";
    s::Settings settings = MakeSettings({ 0xFF000000U, 0xFF2563EBU, 0xFFDC2626U });
    cnote::ui::SettingsDialogQt dialog(settings, s::SettingsStoreQt(path), nullptr);

    auto* paletteList = Find<QListWidget>(dialog, "paletteList");
    auto* addButton = Find<QPushButton>(dialog, "addColorButton");
    auto* removeButton = Find<QPushButton>(dialog, "removeColorButton");
    auto* hexEdit = Find<QLineEdit>(dialog, "hexColorEdit");
    auto* hue = Find<QSlider>(dialog, "hueSlider");
    auto* saturation = Find<QSlider>(dialog, "saturationSlider");
    auto* lightness = Find<QSlider>(dialog, "lightnessSlider");

    paletteList->setCurrentRow(1);
    Check(settings.paletteIndex == 1U, "selecting a palette row updates settings_palette_index");
    Check(hue->value() == static_cast<int>(std::lround(cnote::ui::RgbToHsl(settings.palette[1]).hue)),
        "hue slider follows the selected colour");

    // Add appends a copy of the selected colour (legacy AddPaletteColor).
    addButton->click();
    Check(settings.palette.size() == 4U, "add colour grows the palette");
    Check(settings.palette.back() == 0xFF2563EBU, "add colour copies the selected colour");
    Check(settings.paletteIndex == 3U, "add colour selects the new entry");
    for (int index = 0; index < 8; ++index) {
        addButton->click();
    }
    Check(settings.palette.size() == s::kMaxPaletteColors, "palette caps at 12 colours");
    Check(!addButton->isEnabled(), "add colour disables at the cap");

    // Remove deletes the selected entry and clamps the indices.
    paletteList->setCurrentRow(11);
    Check(settings.paletteIndex == 11U, "selected the last palette entry");
    removeButton->click();
    Check(settings.palette.size() == 11U, "remove colour shrinks the palette");
    Check(settings.paletteIndex == 10U, "remove colour clamps the palette index");
    while (settings.palette.size() > 1U) {
        paletteList->setCurrentRow(0);
        removeButton->click();
    }
    Check(settings.palette.size() == 1U, "palette keeps at least one colour");
    Check(!removeButton->isEnabled(), "remove colour disables at one colour");
    const std::size_t singleSize = settings.palette.size();
    removeButton->click();
    Check(settings.palette.size() == singleSize, "remove colour is a no-op at one colour");

    // Hex edit applies on commit and rejects invalid text.
    hexEdit->setText(QStringLiteral("#123456"));
    hexEdit->editingFinished();
    Check(settings.palette[settings.paletteIndex] == 0xFF123456U, "hex edit applies a valid colour");
    hexEdit->setText(QStringLiteral("zzz"));
    hexEdit->editingFinished();
    Check(settings.palette[settings.paletteIndex] == 0xFF123456U, "invalid hex leaves the colour unchanged");

    // HSL sliders write HslToColor (legacy UpdatePaletteFromHslSliders).
    hue->setValue(0);
    saturation->setValue(100);
    lightness->setValue(50);
    Check(settings.palette[settings.paletteIndex] == cnote::ui::HslToColor(0.0f, 1.0f, 0.5f),
        "HSL sliders produce the legacy HSL colour");

    // Hex edit, entry label and persisted palette all keep an 8-digit ARGB value.
    hexEdit->setText(QStringLiteral("#80123456"));
    hexEdit->editingFinished();
    Check(settings.palette[settings.paletteIndex] == 0x80123456U, "hex edit preserves alpha");
    Check(hexEdit->text() == QStringLiteral("#80123456"), "hex editor shows the ARGB form");
    auto* alphaItem = paletteList->item(static_cast<int>(settings.paletteIndex));
    Check(alphaItem != nullptr && alphaItem->text().contains(QStringLiteral("#80123456")),
        "palette entry label preserves alpha");
    const s::Settings alphaReloaded = s::SettingsStoreQt(path).Load();
    Check(alphaReloaded.palette.size() == 1U && alphaReloaded.palette[0] == 0x80123456U,
        "alpha survives a palette edit round trip");

    // Named palettes: save, case-insensitive replace, apply, delete.
    auto* nameEdit = Find<QLineEdit>(dialog, "savedPaletteNameEdit");
    auto* saveButton = Find<QPushButton>(dialog, "savePaletteButton");
    auto* applyButton = Find<QPushButton>(dialog, "applyPaletteButton");
    auto* deleteButton = Find<QPushButton>(dialog, "deletePaletteButton");
    auto* savedList = Find<QListWidget>(dialog, "savedPaletteList");

    nameEdit->setText(QStringLiteral("Warm"));
    Check(saveButton->isEnabled(), "save enables once a name is typed");
    saveButton->click();
    Check(settings.savedPalettes.size() == 1U, "named palette is saved");
    Check(settings.savedPalettes[0].name == u"Warm", "named palette keeps its name");
    Check(settings.savedPalettes[0].colors == settings.palette, "named palette stores the current colours");

    hue->setValue(120);
    saturation->setValue(100);
    lightness->setValue(50);
    nameEdit->setText(QStringLiteral("warm"));
    saveButton->click();
    Check(settings.savedPalettes.size() == 1U, "a case-insensitive duplicate replaces instead of appending");
    Check(settings.savedPalettes[0].colors == settings.palette, "replaced palette keeps the new colours");

    settings.palette = { 0xFF010203U, 0xFF040506U };
    settings.paletteIndex = 1U;
    savedList->setCurrentRow(0);
    applyButton->click();
    Check(settings.palette == settings.savedPalettes[0].colors, "apply replaces the palette with the saved colours");
    Check(settings.paletteIndex <= settings.palette.size() - 1U, "apply clamps the palette index");

    savedList->setCurrentRow(0);
    deleteButton->click();
    Check(settings.savedPalettes.empty(), "delete removes the saved palette");

    // Every applied palette change was persisted.
    const s::Settings reloaded = s::SettingsStoreQt(path).Load();
    Check(reloaded.palette == settings.palette, "palette edits persisted");
    Check(reloaded.savedPalettes.empty(), "deleted named palette persisted");
}

// 3. Drawing clamping, parsing and toggles.
void DrawingOperations(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path path = scratch / "drawing-settings.ini";
    s::Settings settings = MakeSettings({ 0xFF000000U });
    settings.savedPalettes = { { u"Night", { 0xFF010203U, 0xFF040506U } } };
    cnote::ui::SettingsDialogQt dialog(settings, s::SettingsStoreQt(path), nullptr);

    Find<QSlider>(dialog, "stabilizationSlider")->setValue(5);
    Check(settings.inputSmoothing == 0.05f, "stabilization 5 maps to 0.05");
    Find<QSlider>(dialog, "stabilizationSlider")->setValue(95);
    Check(settings.inputSmoothing == 0.95f, "stabilization 95 maps to 0.95");
    Find<QSlider>(dialog, "spacingSlider")->setValue(405);
    Check(settings.inputSpacing == 4.05f, "spacing 405 maps to 4.05");
    Find<QSlider>(dialog, "strokeSmoothingSlider")->setValue(55);
    Check(settings.strokeSmoothing == 0.55f, "stroke smoothing 55 maps to 0.55");
    Find<QSlider>(dialog, "dashLengthSlider")->setValue(5);
    Check(settings.dashLength == 0.5f, "dash length 5 maps to 0.5");
    Find<QSlider>(dialog, "dashGapSlider")->setValue(80);
    Check(settings.dashGap == 8.0f, "dash gap 80 maps to 8.0");
    Find<QSlider>(dialog, "drawCursorSizeSlider")->setValue(24);
    Check(settings.drawCursorSize == 24.0f, "draw cursor size maps directly");

    auto* autoSave = Find<QSlider>(dialog, "autoSaveSlider");
    auto* autoSaveLabel = Find<QLabel>(dialog, "autoSaveLabel");
    // A held drag keeps the raw handle position and previews the 15 s bucket in
    // the readout; the interval reaches the model (and the app-wide auto-save
    // deadline) only on release.
    autoSave->setSliderDown(true);
    autoSave->setValue(37);
    Check(settings.autoSaveIntervalSeconds == 60U, "an auto-save drag leaves the live interval untouched");
    Check(autoSave->value() == 37, "the auto-save handle keeps the raw drag position");
    Check(autoSaveLabel->text() == QStringLiteral("30 sec"), "the readout shows the snapped bucket during the drag");
    const std::string beforeRelease = ReadFile(path);
    autoSave->setValue(41);
    Check(settings.autoSaveIntervalSeconds == 60U, "later auto-save buckets also stay out of the live model");
    Check(autoSaveLabel->text() == QStringLiteral("45 sec"), "the readout follows the next bucket");
    Check(ReadFile(path) == beforeRelease, "an auto-save drag writes nothing before release");
    autoSave->setSliderDown(false);
    Check(settings.autoSaveIntervalSeconds == 45U, "release applies the dragged bucket to the model");
    Check(autoSave->value() == 45, "release snaps the auto-save handle to the bucket");
    Check(s::SettingsStoreQt(path).Load().autoSaveIntervalSeconds == 45U, "release persists the bucket");
    autoSave->setValue(37);
    Check(settings.autoSaveIntervalSeconds == 30U, "a discrete auto-save step commits the bucket immediately");
    Check(autoSave->value() == 30, "a discrete auto-save step shows the snapped value");
    autoSave->setValue(290);
    Check(settings.autoSaveIntervalSeconds == 285U, "auto save snaps near the cap");
    autoSave->setValue(0);
    Check(settings.autoSaveIntervalSeconds == 0U, "auto save can be off");

    auto* cursorKind = Find<QComboBox>(dialog, "drawCursorKindCombo");
    auto* cursorSize = Find<QSlider>(dialog, "drawCursorSizeSlider");
    cursorKind->setCurrentIndex(1);
    Check(settings.drawCursorKind == s::DrawCursorKind::PrecisionCrosshair, "cursor kind combo selects the crosshair");
    Check(!cursorSize->isEnabled(), "cursor size disables for the crosshair");
    cursorKind->setCurrentIndex(0);
    Check(settings.drawCursorKind == s::DrawCursorKind::Dot, "cursor kind combo restores the dot");
    Check(cursorSize->isEnabled(), "cursor size re-enables for the dot");

    // A theme pick persists and resets both canvas colours to the theme's.
    auto* theme = Find<QComboBox>(dialog, "themeCombo");
    Check(theme->count() == 3 && theme->currentIndex() == static_cast<int>(s::Theme::Dark), "theme combo starts on Dark");
    theme->setCurrentIndex(static_cast<int>(s::Theme::Light));
    Check(settings.theme == s::Theme::Light && settings.canvasColor == s::ThemeCanvasColor(s::Theme::Light)
            && settings.acrylicTintColor == s::ThemeCanvasColor(s::Theme::Light),
        "picking Light applies its canvas colors");
    Check(s::SettingsStoreQt(path).Load().theme == s::Theme::Light, "the theme persists");
    theme->setCurrentIndex(static_cast<int>(s::Theme::Dark));
    Check(settings.theme == s::Theme::Dark && settings.canvasColor == s::kDefaultCanvasColor,
        "picking Dark restores the default canvas");

    // The accent applies opaque and persists; Default restores the purple.
    auto* accent = Find<QLineEdit>(dialog, "accentColorEdit");
    auto* accentReset = Find<QPushButton>(dialog, "accentColorResetButton");
    Check(accent->text() == QStringLiteral("#6965DB") && !accentReset->isEnabled(),
        "accent shows the default purple with Default disabled");
    accent->setText(QStringLiteral("#802E9A5C"));
    accent->editingFinished();
    Check(settings.accentColor == 0xFF2E9A5CU && accent->text() == QStringLiteral("#2E9A5C") && accentReset->isEnabled(),
        "accent applies opaque and enables Default");
    Check(cursorSize->palette().color(QPalette::Accent) == QColor(0x2E, 0x9A, 0x5C),
        "the dialog's sliders paint with the chosen accent");
    Check(s::SettingsStoreQt(path).Load().accentColor == 0xFF2E9A5CU, "the accent persists");
    accent->setText(QStringLiteral("nope"));
    accent->editingFinished();
    Check(settings.accentColor == 0xFF2E9A5CU && accent->text() == QStringLiteral("#2E9A5C"),
        "invalid accent keeps and restores the value");
    theme->setCurrentIndex(static_cast<int>(s::Theme::Light));
    Check(settings.accentColor == 0xFF2E9A5CU, "a theme pick keeps the accent");
    theme->setCurrentIndex(static_cast<int>(s::Theme::Dark));
    accentReset->click();
    Check(settings.accentColor == s::kDefaultAccentColor && accent->text() == QStringLiteral("#6965DB")
            && !accentReset->isEnabled() && cursorSize->palette().color(QPalette::Accent) == QColor(0x69, 0x65, 0xDB),
        "Default restores the purple, sliders included");

    auto* backdrop = Find<QComboBox>(dialog, "canvasBackdropCombo");
    auto* canvasColor = Find<QLineEdit>(dialog, "canvasColorEdit");
    auto* tintColor = Find<QLineEdit>(dialog, "acrylicTintColorEdit");
    auto* tintOpacity = Find<QSlider>(dialog, "acrylicTintOpacitySlider");
    const auto rowShown = [](QWidget* field) { return !field->parentWidget()->isHidden(); };
    backdrop->setCurrentIndex(static_cast<int>(s::CanvasBackdrop::Acrylic));
    Check(settings.canvasBackdrop == s::CanvasBackdrop::Acrylic, "backdrop combo selects acrylic");
    Check(!rowShown(canvasColor) && rowShown(tintColor) && rowShown(tintOpacity), "acrylic shows only the tint rows");
    tintOpacity->setValue(40);
    Check(settings.acrylicTintOpacity == 0.4f, "tint opacity slider applies");
    tintColor->setText(QStringLiteral("#112233"));
    tintColor->editingFinished();
    Check(settings.acrylicTintColor == 0xFF112233U, "tint color hex applies");
    backdrop->setCurrentIndex(static_cast<int>(s::CanvasBackdrop::Solid));
    Check(settings.canvasBackdrop == s::CanvasBackdrop::Solid, "backdrop combo restores solid");
    Check(rowShown(canvasColor) && !rowShown(tintColor) && !rowShown(tintOpacity), "solid shows only the color row");
    canvasColor->setText(QStringLiteral("nope"));
    canvasColor->editingFinished();
    Check(settings.canvasColor == s::kDefaultCanvasColor && canvasColor->text() == QStringLiteral("#1C1C1C"),
        "invalid canvas color keeps and restores the value");
    canvasColor->setText(QStringLiteral("#80AABBCC"));
    canvasColor->editingFinished();
    Check(settings.canvasColor == 0xFFAABBCCU && canvasColor->text() == QStringLiteral("#AABBCC"),
        "canvas color applies opaque");
    backdrop->setCurrentIndex(static_cast<int>(s::CanvasBackdrop::Transparent));
    Check(!rowShown(canvasColor) && !rowShown(tintColor) && !rowShown(tintOpacity), "transparent shows no color rows");

    auto* darkPages = Find<QCheckBox>(dialog, "darkPagesCheck");
    auto* darkPaper = Find<QLineEdit>(dialog, "darkPaperColorEdit");
    auto* darkInk = Find<QLineEdit>(dialog, "darkInkColorEdit");
    auto* darkPalette = Find<QComboBox>(dialog, "darkPaletteCombo");
    Check(darkPalette->count() == 2 && darkPalette->itemText(0) == QStringLiteral("Auto")
            && darkPalette->itemText(1) == QStringLiteral("Night"),
        "dark annotation palette lists Auto then each saved palette");
    Check(darkPaper->text() == QStringLiteral("#1C2430") && darkInk->text() == QStringLiteral("#D8DEE9"),
        "dark page colors show their defaults");
    darkPages->setChecked(true);
    Check(settings.darkPages, "dark pages toggle persists");
    darkPaper->setText(QStringLiteral("#00112233"));
    darkPaper->editingFinished();
    Check(settings.darkPaperColor == 0xFF112233U && darkPaper->text() == QStringLiteral("#112233"),
        "dark paper color applies opaque and normalizes");
    darkPaper->setText(QStringLiteral("nope"));
    darkPaper->editingFinished();
    Check(settings.darkPaperColor == 0xFF112233U, "invalid dark paper color keeps the value");
    darkInk->setText(QStringLiteral("#FFEEDDCC"));
    darkInk->editingFinished();
    Check(settings.darkInkColor == 0xFFEEDDCCU, "dark ink color applies opaque");
    darkPalette->setCurrentIndex(1);
    Check(settings.darkPaletteName == u"Night", "dark annotation palette selection applies");
    darkPalette->setCurrentIndex(0);
    Check(settings.darkPaletteName.empty(), "Auto clears the dark annotation palette");
    darkPalette->setCurrentIndex(1);

    // Saving a palette refreshes the dark-palette choices and keeps the choice.
    Find<QLineEdit>(dialog, "savedPaletteNameEdit")->setText(QStringLiteral("Paper"));
    Find<QPushButton>(dialog, "savePaletteButton")->click();
    Check(darkPalette->count() == 3 && darkPalette->itemText(2) == QStringLiteral("Paper"),
        "saving a palette refreshes the dark annotation palette");
    Check(darkPalette->currentText() == QStringLiteral("Night"), "the dark annotation palette survives a palette save");

    auto* pageSize = Find<QComboBox>(dialog, "defaultPageSizeCombo");
    pageSize->setCurrentIndex(5);
    Check(settings.defaultPageSizePreset == 5U, "default page size selection applies");
    pageSize->setCurrentIndex(1);
    Check(settings.defaultPageSizePreset == 1U, "default page size selection changes");

    auto* quickSize = Find<QLineEdit>(dialog, "quickSizeSliderMaxEdit");
    settings.drawBrushSize = 15.0f;
    settings.eraseBrushSize = 18.0f;
    quickSize->setText(QStringLiteral("5"));
    quickSize->editingFinished();
    Check(settings.quickSizeSliderMax == 5.0f, "quick size max accepts an in-range value");
    Check(settings.drawBrushSize == 5.0f && settings.eraseBrushSize == 5.0f, "quick size max shrinks brush sizes");
    quickSize->setText(QStringLiteral("99"));
    quickSize->editingFinished();
    Check(settings.quickSizeSliderMax == s::kMaxBrushSize, "quick size max clamps to 20");
    quickSize->setText(QStringLiteral("abc"));
    quickSize->editingFinished();
    Check(settings.quickSizeSliderMax == s::kMaxBrushSize, "invalid quick size max keeps the value");

    auto* presets = Find<QLineEdit>(dialog, "brushSizePresetEdit");
    presets->setText(QStringLiteral(" 3 , 1.5 ,1.5, 2 "));
    presets->editingFinished();
    Check(settings.brushSizePresets == std::vector<float>({ 1.5f, 2.0f, 3.0f }), "brush presets snap, sort and dedupe");
    presets->setText(QStringLiteral("abc"));
    presets->editingFinished();
    Check(settings.brushSizePresets == std::vector<float>({ 1.5f, 2.0f, 3.0f }), "invalid brush presets keep the value");

    auto* zoom1 = Find<QLineEdit>(dialog, "zoomPresetEdit1");
    zoom1->setText(QStringLiteral("150"));
    zoom1->editingFinished();
    Check(settings.zoomPresets[0] == 1.5f, "zoom preset accepts a percentage");
    Check(zoom1->text() == QStringLiteral("150"), "zoom preset field normalizes to the percentage");
    zoom1->setText(QStringLiteral("1000"));
    zoom1->editingFinished();
    Check(settings.zoomPresets[0] == s::kMaxZoom, "zoom preset clamps to 4.0");
    zoom1->setText(QString());
    zoom1->editingFinished();
    Check(settings.zoomPresets[0] == 0.0f, "empty zoom preset unsets");
    zoom1->setText(QStringLiteral("abc"));
    zoom1->editingFinished();
    Check(settings.zoomPresets[0] == 0.0f, "invalid zoom preset keeps the value");

    auto* autoHide = Find<QCheckBox>(dialog, "autoHideToolbarCheck");
    auto* embed = Find<QCheckBox>(dialog, "embedProjectInPdfCheck");
    autoHide->setChecked(true);
    Check(settings.autoHideToolbar, "auto-hide toggle persists");
    embed->setChecked(false);
    Check(!settings.embedProjectInExportedPdfs, "embed toggle persists");
    auto* scratchToErase = Find<QCheckBox>(dialog, "scratchToEraseCheck");
    Check(scratchToErase->isChecked(), "scratch-to-erase is on by default");
    scratchToErase->setChecked(false);
    Check(!settings.scratchToErase, "scratch-to-erase toggle persists");

    const s::Settings reloaded = s::SettingsStoreQt(path).Load();
    Check(reloaded.inputSmoothing == settings.inputSmoothing, "drawing values persisted");
    Check(reloaded.autoSaveIntervalSeconds == settings.autoSaveIntervalSeconds, "auto save persisted");
    Check(reloaded.brushSizePresets == settings.brushSizePresets, "brush presets persisted");
    Check(reloaded.zoomPresets == settings.zoomPresets, "zoom presets persisted");
    Check(reloaded.defaultPageSizePreset == settings.defaultPageSizePreset, "default page size preset persisted");
    Check(reloaded.autoHideToolbar && !reloaded.embedProjectInExportedPdfs && !reloaded.scratchToErase, "toggles persisted");
    Check(reloaded.canvasBackdrop == s::CanvasBackdrop::Transparent, "canvas backdrop persisted");
    Check(reloaded.canvasColor == 0xFFAABBCCU && reloaded.acrylicTintColor == 0xFF112233U
            && reloaded.acrylicTintOpacity == 0.4f,
        "canvas colors persisted");
    Check(reloaded.darkPages && reloaded.darkPaperColor == 0xFF112233U
            && reloaded.darkInkColor == 0xFFEEDDCCU && reloaded.darkPaletteName == u"Night",
        "dark page settings persisted");
}

// 4. Shortcut capture, duplicate clearing, Escape.
void ShortcutCaptureOperations(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    s::Settings settings = MakeSettings({ 0xFF000000U });
    const s::SettingsStoreQt store(scratch / "shortcut-settings.ini");
    cnote::ui::SettingsDialogQt dialog(settings, store, nullptr);

    const auto binding = [&](s::ShortcutAction action) -> QKeySequence {
        for (const s::ShortcutBinding& entry : settings.shortcuts) {
            if (entry.action == action) {
                return entry.sequence;
            }
        }
        return {};
    };

    dialog.clearSelectedShortcut();
    Check(binding(s::ShortcutAction::ToolDraw).isEmpty(), "clear shortcut unbinds the selected action");

    dialog.beginShortcutCapture(s::ShortcutAction::ToolDraw);
    Check(dialog.capturingShortcut(), "capture mode is active");
    QKeyEvent modifierOnly(QEvent::KeyPress, Qt::Key_Shift, Qt::ShiftModifier);
    QApplication::sendEvent(&dialog, &modifierOnly);
    Check(dialog.capturingShortcut(), "modifier-only key does not finish capture");
    Check(binding(s::ShortcutAction::ToolDraw).isEmpty(), "modifier-only key does not bind");
    QKeyEvent newKey(QEvent::KeyPress, Qt::Key_K, Qt::NoModifier);
    QApplication::sendEvent(&dialog, &newKey);
    Check(!dialog.capturingShortcut(), "key press finishes capture");
    Check(binding(s::ShortcutAction::ToolDraw) == QKeySequence(Qt::Key_K), "captured key becomes the binding");

    // Escape cancels.
    const QKeySequence beforeEscape = binding(s::ShortcutAction::ToolSelect);
    dialog.beginShortcutCapture(s::ShortcutAction::ToolSelect);
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(&dialog, &escape);
    Check(!dialog.capturingShortcut(), "Escape leaves capture mode");
    Check(binding(s::ShortcutAction::ToolSelect) == beforeEscape, "Escape leaves the binding unchanged");

    // A duplicate chord clears the other command (legacy HandleShortcutCapture).
    const QKeySequence saveDefault = binding(s::ShortcutAction::Save);
    Check(!saveDefault.isEmpty(), "Save starts bound");
    dialog.beginShortcutCapture(s::ShortcutAction::ToolDraw);
    QKeyEvent duplicate(QEvent::KeyPress, Qt::Key_S, Qt::ControlModifier);
    QApplication::sendEvent(&dialog, &duplicate);
    Check(binding(s::ShortcutAction::ToolDraw) == saveDefault, "captured chord binds the target action");
    Check(binding(s::ShortcutAction::Save).isEmpty(), "duplicate chord clears the other action");

    const s::Settings reloaded = store.Load();
    Check(reloaded.shortcuts[0].sequence == settings.shortcuts[0].sequence, "captured bindings persisted");

    // Hiding or closing while armed drops the app-wide filter instead of
    // swallowing the next key pressed in another window.
    const QKeySequence moveDefault = binding(s::ShortcutAction::ToolMove);
    dialog.show();
    dialog.beginShortcutCapture(s::ShortcutAction::ToolMove);
    Check(dialog.capturingShortcut(), "capture is armed while the dialog is visible");
    dialog.hide();
    Check(!dialog.capturingShortcut(), "hiding the dialog cancels capture");
    KeyPressCounter hiddenCounter;
    hiddenCounter.show();
    QKeyEvent hiddenKey(QEvent::KeyPress, Qt::Key_J, Qt::NoModifier);
    QApplication::sendEvent(&hiddenCounter, &hiddenKey);
    Check(hiddenCounter.count == 1, "a hidden dialog no longer swallows keys");
    Check(binding(s::ShortcutAction::ToolMove) == moveDefault, "the hidden key does not bind");

    dialog.show();
    dialog.beginShortcutCapture(s::ShortcutAction::ToolMove);
    dialog.close();
    Check(!dialog.capturingShortcut(), "closing the dialog cancels capture");
    KeyPressCounter closedCounter;
    closedCounter.show();
    QKeyEvent closedKey(QEvent::KeyPress, Qt::Key_J, Qt::NoModifier);
    QApplication::sendEvent(&closedCounter, &closedKey);
    Check(closedCounter.count == 1, "a closed dialog no longer swallows keys");
    Check(binding(s::ShortcutAction::ToolMove) == moveDefault, "the closed key does not bind");

    {
        cnote::ui::SettingsDialogQt doomed(settings, store, nullptr);
        doomed.show();
        doomed.beginShortcutCapture(s::ShortcutAction::ToolMove);
    }
    KeyPressCounter destroyedCounter;
    destroyedCounter.show();
    QKeyEvent destroyedKey(QEvent::KeyPress, Qt::Key_J, Qt::NoModifier);
    QApplication::sendEvent(&destroyedCounter, &destroyedKey);
    Check(destroyedCounter.count == 1, "destroying an armed dialog detaches the app filter");
    Check(binding(s::ShortcutAction::ToolMove) == moveDefault, "destruction does not bind the key");
}

// 5. Refresh-on-open (external changes are re-read) and modeless ownership.
void RefreshAndOwnership(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    s::Settings settings = MakeSettings({ 0xFF000000U, 0xFF111111U });
    QWidget owner;
    const s::SettingsStoreQt store(scratch / "refresh-settings.ini");
    cnote::ui::SettingsDialogQt dialog(settings, store, &owner);

    dialog.show();
    Check(!dialog.isModal(), "settings dialog is modeless");
    Check(dialog.parentWidget() == &owner, "settings dialog keeps its owner");
    Check(owner.isEnabled(), "owner stays interactive while the dialog is open");

    auto* spacing = Find<QSlider>(dialog, "spacingSlider");
    auto* zoom1 = Find<QLineEdit>(dialog, "zoomPresetEdit1");
    auto* paletteList = Find<QListWidget>(dialog, "paletteList");
    auto* pageSize = Find<QComboBox>(dialog, "defaultPageSizeCombo");

    settings.zoomPresets[0] = 2.0f;
    settings.inputSpacing = 2.5f;
    settings.palette.push_back(0xFF222222U);
    settings.defaultPageSizePreset = 5U;
    dialog.hide();
    dialog.show();
    Check(zoom1->text() == QStringLiteral("200"), "zoom preset control re-read the model on open");
    Check(spacing->value() == 250, "spacing slider re-read the model on open");
    Check(paletteList->count() == 3, "palette list re-read the model on open");
    Check(pageSize->currentIndex() == 5, "default page size combo re-read the model on open");

    dialog.refreshFromSettings();
    settings.inputSpacing = 1.25f;
    dialog.refreshFromSettings();
    Check(spacing->value() == 125, "refreshFromSettings re-reads the model");

    // Refreshing syncs the combo from the model without re-applying it.
    pageSize->setCurrentIndex(2);
    settings.defaultPageSizePreset = 4U;
    int changedDuringRefresh = 0;
    QObject::connect(&dialog, &cnote::ui::SettingsDialogQt::settingsChanged, [&] { ++changedDuringRefresh; });
    dialog.refreshFromSettings();
    Check(changedDuringRefresh == 0, "refreshFromSettings does not re-apply the page-size selection");
    Check(pageSize->currentIndex() == 4, "refreshFromSettings re-reads the default page size");
    Check(settings.defaultPageSizePreset == 4U, "refreshFromSettings keeps the model page-size value");

    // The legacy dialog had no OK/Cancel: closing does not revert applied edits.
    spacing->setValue(275);
    const float appliedSpacing = settings.inputSpacing;
    Check(appliedSpacing == 2.75f, "spacing slider applied before closing");
    dialog.reject();
    Check(settings.inputSpacing == appliedSpacing, "closing the dialog keeps applied edits");
    Check(store.Load().inputSpacing == appliedSpacing, "closing keeps the persisted value");
}

// 5b. A held drag applies live and writes the file exactly once, on release.
void DragCommitsOnceOnRelease(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path path = scratch / "drag-settings.ini";
    s::Settings settings = MakeSettings({ 0xFF000000U });
    const s::SettingsStoreQt store(path);
    cnote::ui::SettingsDialogQt dialog(settings, store, nullptr);
    Check(store.Save(settings), "drag baseline save succeeds");
    const std::string before = ReadFile(path);

    int changed = 0;
    QObject::connect(&dialog, &cnote::ui::SettingsDialogQt::settingsChanged, [&] { ++changed; });
    auto* spacing = Find<QSlider>(dialog, "spacingSlider");
    auto* label = Find<QLabel>(dialog, "spacingLabel");
    spacing->setSliderDown(true);
    for (int tick = 0; tick < 60; ++tick) {
        const int value = 100 + tick;  // 1.00 .. 1.59 page units
        spacing->setValue(value);
        Check(settings.inputSpacing == static_cast<float>(value) / 100.0f, "each drag tick applies live");
        Check(label->text() == cnote::ui::FormatSpacingLabel(static_cast<float>(value) / 100.0f),
            "each drag tick updates the readout");
        Check(ReadFile(path) == before, "no drag tick writes the settings file");
    }
    Check(changed == 60, "a 60-tick drag emits one live change per effective tick");
    spacing->setSliderDown(false);
    Check(ReadFile(path) != before, "release writes the settings file");
    Check(store.Load().inputSpacing == 1.59f, "release persists the final live value");
    Check(changed == 61, "release applies the persisted model once more");

    // Palette HSL drags follow the same live/commit split: the swatch follows
    // the pointer, and the file changes only on release.
    auto* lightness = Find<QSlider>(dialog, "lightnessSlider");
    auto* saturation = Find<QSlider>(dialog, "saturationSlider");
    lightness->setValue(50);
    Check(settings.palette[0] == 0xFF808080U, "a discrete HSL step reaches the live palette");
    const std::string beforeHslDrag = ReadFile(path);
    saturation->setSliderDown(true);
    saturation->setValue(100);
    Check(settings.palette[0] == cnote::ui::HslToColor(0.0f, 1.0f, 0.5f),
        "an HSL drag applies the live palette colour");
    Check(ReadFile(path) == beforeHslDrag, "an HSL drag writes nothing before release");
    auto* paletteList = Find<QListWidget>(dialog, "paletteList");
    auto* item = paletteList->item(0);
    Check(item != nullptr && item->text().contains(cnote::ui::FormatHexColor(settings.palette[0])),
        "the palette entry shows the live drag colour");
    saturation->setSliderDown(false);
    Check(ReadFile(path) != beforeHslDrag, "releasing the HSL slider writes the palette");
    Check(store.Load().palette == settings.palette, "HSL release persists the live colour");
}

// 5c. Hiding or closing the dialog mid-drag persists the live value.
void HideOrCloseMidDragPersists(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path path = scratch / "flush-settings.ini";
    s::Settings settings = MakeSettings({ 0xFF000000U });
    const s::SettingsStoreQt store(path);
    cnote::ui::SettingsDialogQt dialog(settings, store, nullptr);
    Check(store.Save(settings), "flush baseline save succeeds");

    auto* spacing = Find<QSlider>(dialog, "spacingSlider");
    dialog.show();
    QApplication::processEvents();
    spacing->setSliderDown(true);
    spacing->setValue(290);
    Check(settings.inputSpacing == 2.9f, "the dragged value is live before hiding");
    dialog.hide();
    Check(settings.inputSpacing == 2.9f, "hiding keeps the dragged value in the live model");
    Check(store.Load().inputSpacing == 2.9f, "hiding mid-drag persists the dragged value");
    spacing->setSliderDown(false);
    Check(store.Load().inputSpacing == 2.9f, "the later release does not write a second value");

    dialog.show();
    QApplication::processEvents();
    spacing->setSliderDown(true);
    spacing->setValue(280);
    Check(settings.inputSpacing == 2.8f, "the dragged value is live before closing");
    dialog.close();
    Check(settings.inputSpacing == 2.8f, "closing keeps the dragged value in the live model");
    Check(store.Load().inputSpacing == 2.8f, "closing mid-drag persists the dragged value");
    spacing->setSliderDown(false);

    // The auto-save interval is model-committed on release/flush too, not while
    // the drag is held.
    auto* autoSave = Find<QSlider>(dialog, "autoSaveSlider");
    dialog.show();
    QApplication::processEvents();
    const unsigned int committedInterval = settings.autoSaveIntervalSeconds;
    autoSave->setSliderDown(true);
    autoSave->setValue(120);
    Check(settings.autoSaveIntervalSeconds == committedInterval,
        "an auto-save drag leaves the model untouched before hiding");
    dialog.hide();
    Check(settings.autoSaveIntervalSeconds == 120U, "hiding commits the previewed auto-save bucket");
    Check(store.Load().autoSaveIntervalSeconds == 120U, "hiding mid auto-save drag persists the bucket");
    autoSave->setSliderDown(false);
    Check(store.Load().autoSaveIntervalSeconds == 120U, "the later auto-save release writes no second value");
}

// 6. A failed persist reports failure, keeps the file and leaves live settings unchanged.
void FailedPersist(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path dest = scratch / "readonly" / "settings.ini";
    s::Settings settings = MakeSettings({ 0xFF000000U });
    s::SettingsStoreQt store(dest);
    cnote::ui::SettingsDialogQt dialog(settings, store, nullptr);
    Check(store.Save(settings), "initial save succeeds");
    const std::string previous = ReadFile(dest);

    int saveFailures = 0;
    QObject::connect(&dialog, &cnote::ui::SettingsDialogQt::settingsSaveFailed, [&](const QString&) { ++saveFailures; });

#ifdef _WIN32
    std::error_code error;
    std::filesystem::permissions(dest, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace, error);
    Check(!error, "make the destination read-only");
#else
    std::error_code error;
    std::filesystem::permissions(dest.parent_path(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, error);
    Check(!error, "make the destination directory read-only");
#endif

    const float beforeSpacing = settings.inputSpacing;
    auto* spacing = Find<QSlider>(dialog, "spacingSlider");
    auto* spacingLabel = Find<QLabel>(dialog, "spacingLabel");
    spacing->setSliderDown(true);
    spacing->setValue(300);
    Check(settings.inputSpacing == 3.0f, "a drag tick applies the live value before any write");
    Check(spacingLabel->text() == cnote::ui::FormatSpacingLabel(3.0f), "the readout follows the live drag value");
    Check(saveFailures == 0, "no write is attempted during the drag");
    spacing->setValue(320);
    Check(settings.inputSpacing == 3.2f, "later drag ticks keep applying live");
    Check(ReadFile(dest) == previous, "the drag leaves the file untouched until release");
    spacing->setSliderDown(false);
    Check(!dialog.lastSaveSucceeded(), "the failed release write reports failure");
    Check(saveFailures == 1, "a failed release emits settingsSaveFailed once, not per tick");
    Check(settings.inputSpacing == beforeSpacing, "a failed release restores the last persisted value");
    Check(spacing->value() == static_cast<int>(std::lround(beforeSpacing * 100.0f)),
        "a failed release restores the control to the persisted value");
    spacing->setValue(310);
    Check(saveFailures == 2, "a keyboard-style tick after a failed drag reports again");
    Check(settings.inputSpacing == beforeSpacing, "the failed discrete tick keeps the live settings unchanged");
    auto* autoHide = Find<QCheckBox>(dialog, "autoHideToolbarCheck");
    autoHide->setChecked(!autoHide->isChecked());
    Check(saveFailures == 3, "a separate failed edit reports its own write failure");
    Check(!dialog.lastSaveError().isEmpty(), "failed persist reports a reason");
    Check(ReadFile(dest) == previous, "failed persist leaves the previous file intact");
    Check(store.Load().inputSpacing == beforeSpacing, "failed persist leaves the stored value unchanged");

#ifdef _WIN32
    std::filesystem::permissions(dest, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
#else
    std::filesystem::permissions(dest.parent_path(), std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
#endif
}

// 6b. Ticks that snap or round back to the stored value write nothing.
void UnchangedTicksDoNotPersist(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    const std::filesystem::path path = scratch / "noop-ticks-settings.ini";
    s::Settings settings = MakeSettings({ 0xFF808080U });
    settings.autoSaveIntervalSeconds = 60U;
    const s::SettingsStoreQt store(path);
    cnote::ui::SettingsDialogQt dialog(settings, store, nullptr);
    Check(store.Save(settings), "baseline save succeeds");
    const std::string before = ReadFile(path);
    int changed = 0;
    QObject::connect(&dialog, &cnote::ui::SettingsDialogQt::settingsChanged, [&] { ++changed; });

    auto* autoSave = Find<QSlider>(dialog, "autoSaveSlider");
    autoSave->setValue(61);
    Check(settings.autoSaveIntervalSeconds == 60U, "a no-op auto-save tick keeps the stored interval");
    Check(autoSave->value() == 60, "a no-op auto-save tick snaps the handle back");
    Check(ReadFile(path) == before, "a no-op auto-save tick writes nothing");
    Check(changed == 0, "a no-op auto-save tick does not signal a change");

    auto* hue = Find<QSlider>(dialog, "hueSlider");
    hue->setValue(120);
    Check(settings.palette[0] == 0xFF808080U, "a hue tick on a grey keeps the same colour");
    Check(ReadFile(path) == before, "a hue tick that changes no RGB writes nothing");
    Check(changed == 0, "a hue tick that changes no RGB does not signal a change");
    Check(Find<QLabel>(dialog, "hueLabel")->text() == QStringLiteral("Hue: 0 deg"),
        "the readout still describes the effective colour");

    // The next effective value still persists immediately.
    autoSave->setValue(90);
    Check(settings.autoSaveIntervalSeconds == 90U, "a real auto-save tick persists");
    Check(changed == 1, "a real auto-save tick signals one change");
    Check(ReadFile(path) != before, "a real auto-save tick rewrites the file");
}

// 7. Keyboard focus/tab order and deterministic screenshots.
void TabOrderAndScreenshots(const std::filesystem::path& scratch) {
    namespace s = cnote::settings;
    s::Settings settings = MakeSettings({ 0xFF000000U, 0xFF2563EBU });
    cnote::ui::SettingsDialogQt dialog(settings, s::SettingsStoreQt(scratch / "screenshot-settings.ini"), nullptr);
    dialog.resize(900, 700);
    dialog.show();
    QApplication::processEvents();

    const QStringList expected {
        QStringLiteral("paletteList"),
        QStringLiteral("addColorButton"),
        QStringLiteral("removeColorButton"),
        QStringLiteral("hexColorEdit"),
        QStringLiteral("hueSlider"),
        QStringLiteral("saturationSlider"),
        QStringLiteral("lightnessSlider"),
        QStringLiteral("savedPaletteNameEdit"),
        QStringLiteral("savePaletteButton"),
        QStringLiteral("applyPaletteButton"),
        QStringLiteral("deletePaletteButton"),
        QStringLiteral("savedPaletteList"),
        QStringLiteral("stabilizationSlider"),
        QStringLiteral("spacingSlider"),
        QStringLiteral("strokeSmoothingSlider"),
        QStringLiteral("drawCursorKindCombo"),
        QStringLiteral("drawCursorSizeSlider"),
        QStringLiteral("dashLengthSlider"),
        QStringLiteral("dashGapSlider"),
        QStringLiteral("autoSaveSlider"),
        QStringLiteral("scratchToEraseCheck"),
        QStringLiteral("autoHideToolbarCheck"),
        QStringLiteral("embedProjectInPdfCheck"),
        QStringLiteral("zoomPresetEdit1"),
        QStringLiteral("zoomPresetEdit5"),
        QStringLiteral("quickSizeSliderMaxEdit"),
        QStringLiteral("brushSizePresetEdit"),
        QStringLiteral("shortcutList"),
        QStringLiteral("changeShortcutButton"),
        QStringLiteral("clearShortcutButton"),
    };

    QStringList focusOrder;
    QWidget* widget = dialog.focusWidget() != nullptr ? dialog.focusWidget() : &dialog;
    QWidget* start = widget;
    do {
        if (widget->focusPolicy() != Qt::NoFocus && !widget->objectName().isEmpty()
            && widget->objectName() != QStringLiteral("settingsDialog")) {
            focusOrder.append(widget->objectName());
        }
        widget = widget->nextInFocusChain();
    } while (widget != nullptr && widget != start);

    for (const QString& name : expected) {
        Check(focusOrder.contains(name), "tab order reaches " + name.toStdString());
    }
    const int paletteListIndex = focusOrder.indexOf(QStringLiteral("paletteList"));
    const int shortcutListIndex = focusOrder.indexOf(QStringLiteral("shortcutList"));
    Check(paletteListIndex >= 0 && shortcutListIndex > paletteListIndex, "palette controls precede shortcut controls in the tab order");

    auto* tabs = Find<QTabWidget>(dialog, "categoryTabs");
    const std::string paletteHash = ScreenshotHash(dialog, "palette");
    std::vector<std::string> hashes { paletteHash };
    for (int index = 1; index < tabs->count(); ++index) {
        tabs->setCurrentIndex(index);
        QApplication::processEvents();
        hashes.push_back(ScreenshotHash(dialog, tabs->tabText(index).toStdString().c_str()));
    }
    std::sort(hashes.begin(), hashes.end());
    Check(!paletteHash.empty() && std::adjacent_find(hashes.begin(), hashes.end()) == hashes.end(),
        "each category renders a distinct screenshot");

    tabs->setCurrentIndex(0);
    QApplication::processEvents();
    Check(ScreenshotHash(dialog, "palette2") == paletteHash, "screenshots are deterministic");
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    const std::filesystem::path scratch = ScratchDirectory("settings");
    UseTempSettingsHome(scratch);

    ControlInventory(scratch);
    PaletteOperations(scratch);
    DrawingOperations(scratch);
    ShortcutCaptureOperations(scratch);
    RefreshAndOwnership(scratch);
    DragCommitsOnceOnRelease(scratch);
    HideOrCloseMidDragPersists(scratch);
    FailedPersist(scratch);
    UnchangedTicksDoNotPersist(scratch);
    TabOrderAndScreenshots(scratch);

    std::error_code error;
    std::filesystem::remove_all(scratch, error);
    std::printf(g_failures == 0 ? "ALL SETTINGS DIALOG CHECKS PASSED\n" : "%d SETTINGS DIALOG CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
