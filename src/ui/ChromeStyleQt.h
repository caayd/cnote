#pragma once

#include <cstdint>

#include <QApplication>
#include <QColor>
#include <QFont>
#include <QOperatingSystemVersion>
#include <QPainter>
#include <QPainterPath>
#include <QRectF>
#include <QStringList>
#include <QWidget>

#include "cnote_ui_export.h"
#include "settings/SettingsStoreQt.h"

namespace cnote::ui {

// The application-chrome palette and paint helpers.  Every colour the
// toolbar, sidebar, popups, palette wheel and canvas chrome paint comes from
// the active ChromePalette: the theme's (settings `theme`) around the user's
// accent (settings `accent_color`).  SetChromeTheme switches it process-wide.

struct ChromePalette {
    bool dark = true;
    std::uint32_t toolbarBackground;
    std::uint32_t windowBackground;
    std::uint32_t panelBorder;
    std::uint32_t panelFill;
    std::uint32_t panelStroke;
    std::uint32_t buttonFillHover;
    std::uint32_t accent;
    std::uint32_t textPrimary;
    std::uint32_t textMuted;
    std::uint32_t iconDisabled;
    std::uint32_t iconSelected;
    // Text being edited in place, the selected swatch's ring, the wheel badge.
    std::uint32_t selectionBorder;

    std::uint32_t sidebarBackground;
    std::uint32_t sidebarDivider;
    std::uint32_t sidebarBottomBar;
    std::uint32_t sidebarSelected;
    std::uint32_t thumbBorder;
    std::uint32_t sidebarLabelSelected;
    std::uint32_t sidebarLabel;

    std::uint32_t sliderTrack;
    std::uint32_t sliderTick;
    std::uint32_t sliderThumb;
    std::uint32_t sliderThumbBorder;
    std::uint32_t sliderThumbActiveBorder;

    std::uint32_t formatButtonFill;
    std::uint32_t formatTextMuted;
    std::uint32_t formatAccentFill;
    std::uint32_t palettePicker;

    // Palette wheel: tool slices, the faint edge a slice or the centre disc
    // takes when its fill is close to the backdrop, and the centre disc
    // (zoom-preset mode tints it with the accent).
    std::uint32_t wheelUnselectedFill;
    std::uint32_t wheelSliceEdge;
    std::uint32_t wheelToolIconTint;
    std::uint32_t wheelSelectedIconTint;
    std::uint32_t wheelCenterFill;
    std::uint32_t wheelZoomCenterFill;
    std::uint32_t wheelZoomCenterBorder;

    // The hairline around each page on the canvas: translucent, so it only
    // shows where the page is close to the backdrop (dark pages).
    std::uint32_t pageBorder;

    // In-client caption buttons paint with the OS-native chrome style: the
    // WinUI 3 caption-button colours for the theme's light/dark mode (the
    // values QWindows11Style hardcodes), or the Windows 10 titlebar ones.
    std::uint32_t captionFillHover;
    std::uint32_t captionFillPressed;
    std::uint32_t captionFillWin10Hover;
    std::uint32_t captionFillWin10Pressed;
    std::uint32_t captionText;
    std::uint32_t captionTextInactive;
    std::uint32_t captionTextPressed;
    std::uint32_t captionTextWin10;
    std::uint32_t captionTextWin10Inactive;
};

// `theme`'s palette with `accent` (opaque RGB) as its accent.  The stock
// palettes are hand-tuned for settings::kDefaultAccentColor; any other accent
// also recolours the tints derived from it (selected icons, accent fills).
[[nodiscard]] CNOTE_UI_EXPORT ChromePalette ChromePaletteFor(
    settings::Theme theme, std::uint32_t accent = settings::kDefaultAccentColor);
// The palette every chrome widget paints with now.
[[nodiscard]] CNOTE_UI_EXPORT const ChromePalette& Chrome();
// Makes ChromePaletteFor(theme, accent) the active palette and points the
// application's colour scheme (native menus and dialogs) at its light/dark
// mode.  Callers repaint their widgets.
CNOTE_UI_EXPORT void SetChromeTheme(settings::Theme theme, std::uint32_t accent);

// The close button keeps the system red and white glyph in every theme
// (App.cpp:6573 = the WinUI/DWM red; pressed: alpha E6 fill, B3 glyph).
inline constexpr std::uint32_t kChromeCaptionCloseHover = 0xFFC42B1CU;
inline constexpr std::uint32_t kChromeCaptionClosePressed = 0xE6C42B1CU;
inline constexpr std::uint32_t kChromeCaptionCloseText = 0xFFFFFFFFU;
inline constexpr std::uint32_t kChromeCaptionCloseTextPressed = 0xB3FFFFFFU;
// Placeholder lines inside a sidebar thumbnail that is still composing; they
// sit on the page background, not on the chrome.
inline constexpr std::uint32_t kChromeThumbPlaceholder = 0xFFCDD3DCU;  // App.cpp:7188

// Reference rounded-rect radius (src/ui/UiUtil.cpp:281 CreateRoundedRectPath 6.0f).
inline constexpr qreal kChromeCornerRadius = 6.0;

// Chrome text uses the platform application font at the reference 15
// logical-pixel body size / 13 logical-pixel label size (App.cpp:6485-6488
// FontHeightForDpi(15|13)).  Plan step 3.7 keeps the platform UI family.
inline QFont ChromeFont(int pixelSize) {
    QFont font = QApplication::font();
    font.setPixelSize(pixelSize);
    return font;
}

inline QColor ChromeColor(std::uint32_t argb) {
    return QColor::fromRgba(argb);
}

inline QPainterPath ChromeRoundedPath(const QRectF& rect, qreal radius = kChromeCornerRadius) {
    QPainterPath path;
    const qreal clamped = qMin(radius, qMin(rect.width(), rect.height()) * 0.5);
    path.addRoundedRect(rect, clamped, clamped);
    return path;
}

inline void ChromeFillRoundedRect(QPainter& painter, const QRectF& rect, const QColor& color, qreal radius = kChromeCornerRadius) {
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawPath(ChromeRoundedPath(rect, radius));
}

inline void ChromeStrokeRoundedRect(QPainter& painter, const QRectF& rect, const QColor& color, qreal width = 1.0, qreal radius = kChromeCornerRadius) {
    painter.setBrush(Qt::NoBrush);
    QPen pen(color, width);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.drawPath(ChromeRoundedPath(rect, radius));
}

inline void ChromePanel(QPainter& painter, const QRectF& rect) {
    ChromeFillRoundedRect(painter, rect, ChromeColor(Chrome().panelFill));
    ChromeStrokeRoundedRect(painter, rect, ChromeColor(Chrome().panelStroke), 1.0);
}

// OS-native caption button painting for the in-client chrome on Windows.
//
// The glyphs are the same Unicode codepoints the system caption uses:
//   minimize E921, maximize E922, restore E923, close E8BB
// rendered from Segoe Fluent Icons on Windows 11 (Qt's QWindows11Style uses
// the identical family + codepoints) and Segoe MDL2 Assets on Windows 10 -
// the two families share this block, so the family list doubles as the
// fallback order on any non-Windows build (the cluster is not painted there).
// Normal/hover/pressed fills are the WinUI 3 caption colors; on Windows 10
// the classic dark-titlebar fills are used instead.  `windowActive` maps the
// system inactive-caption glyph dimming.
enum class CaptionGlyph {
    Minimize,
    Maximize,
    Restore,
    Close,
};

inline bool Windows11OrLater() {
    static const bool modern =
        QOperatingSystemVersion::current() >= QOperatingSystemVersion(QOperatingSystemVersion::Windows, 10, 0, 22000);
    return modern;
}

inline QChar CaptionGlyphChar(CaptionGlyph glyph) {
    switch (glyph) {
    case CaptionGlyph::Minimize: return QChar(0xE921);
    case CaptionGlyph::Maximize: return QChar(0xE922);
    case CaptionGlyph::Restore: return QChar(0xE923);
    case CaptionGlyph::Close: return QChar(0xE8BB);
    }
    return {};
}

// `pressed` draws only while the button is also hovered (native caption
// buttons keep the armed state but show no pressed fill when slid off).
inline void PaintCaptionButton(
    QPainter& painter, const QRectF& rect, CaptionGlyph glyph,
    bool hovered, bool pressed, bool windowActive) {
    const ChromePalette& chrome = Chrome();
    const bool win11 = Windows11OrLater();
    const bool isClose = glyph == CaptionGlyph::Close;

    if (pressed && hovered) {
        painter.fillRect(rect, ChromeColor(
            isClose ? kChromeCaptionClosePressed
                    : (win11 ? chrome.captionFillPressed : chrome.captionFillWin10Pressed)));
    } else if (hovered) {
        painter.fillRect(rect, ChromeColor(
            isClose ? kChromeCaptionCloseHover
                    : (win11 ? chrome.captionFillHover : chrome.captionFillWin10Hover)));
    }

    std::uint32_t textColor;
    if (isClose && hovered) {
        // White glyph over the red fill (pressed keeps the same family at a
        // dimmer alpha, WinUI shellCaptionCloseTextFillColorSecondary).
        textColor = pressed ? kChromeCaptionCloseTextPressed : kChromeCaptionCloseText;
    } else if (pressed && hovered) {
        textColor = chrome.captionTextPressed;
    } else if (!windowActive) {
        textColor = win11 ? chrome.captionTextInactive : chrome.captionTextWin10Inactive;
    } else {
        textColor = win11 ? chrome.captionText : chrome.captionTextWin10;
    }

    QFont font(QStringList {
        QStringLiteral("Segoe Fluent Icons"),
        QStringLiteral("Segoe MDL2 Assets"),
    });
    font.setPixelSize(10);  // the system's caption glyph size (QWindows11Style: 8pt)
    painter.setFont(font);
    painter.setPen(ChromeColor(textColor));
    painter.drawText(rect, Qt::AlignCenter, QString(CaptionGlyphChar(glyph)));
}

}  // namespace cnote::ui
