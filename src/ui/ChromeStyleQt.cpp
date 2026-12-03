#include "ui/ChromeStyleQt.h"

#include <QGuiApplication>
#include <QStyleHints>

#include <cmath>

namespace cnote::ui {

namespace {

// WinUI 3 caption-button colours, dark mode (QWindows11Style's values) and
// the Windows 10 dark titlebar buttons.
constexpr std::uint32_t kDarkCaptionFillHover = 0x0FFFFFFFU;         // fillSubtleSecondary
constexpr std::uint32_t kDarkCaptionFillPressed = 0x0AFFFFFFU;       // fillSubtleTertiary
constexpr std::uint32_t kDarkCaptionFillWin10Hover = 0xFF383838U;
constexpr std::uint32_t kDarkCaptionFillWin10Pressed = 0xFF2C2C2CU;
constexpr std::uint32_t kDarkCaptionText = 0xE4FFFFFFU;              // textPrimary (89.56%)
constexpr std::uint32_t kDarkCaptionTextInactive = 0xC8FFFFFFU;      // textSecondary (78.6%)
constexpr std::uint32_t kDarkCaptionTextPressed = 0xB3FFFFFFU;
constexpr std::uint32_t kDarkCaptionTextWin10 = 0xFFFFFFFFU;
constexpr std::uint32_t kDarkCaptionTextWin10Inactive = 0xA8FFFFFFU;

constexpr ChromePalette kDarkPalette {
    .dark = true,
    .toolbarBackground = 0xFF141414U,
    .windowBackground = 0xFF171717U,
    .panelBorder = 0xFF2E2E2EU,
    .panelFill = 0xFF1A1A1AU,
    .panelStroke = 0xFF363636U,
    .buttonFillHover = 0xFF2A2A2AU,
    .accent = settings::kDefaultAccentColor,
    .textPrimary = 0xFFEDEDEDU,
    .textMuted = 0xFFA3A3A3U,
    .iconDisabled = 0xFF6B6B6BU,
    .iconSelected = 0xFFA9A6F5U,
    .selectionBorder = 0xFFF5F5F5U,
    .sidebarBackground = 0xFF171717U,
    .sidebarDivider = 0xFF2E2E2EU,
    .sidebarBottomBar = 0xFF141414U,
    .sidebarSelected = 0xFF2A2A2AU,
    .thumbBorder = 0xFF4D4D4DU,
    .sidebarLabelSelected = 0xFFF5F5F5U,
    .sidebarLabel = 0xFFC2C2C2U,
    .sliderTrack = 0xFF333333U,
    .sliderTick = 0xFFE6E6E6U,
    .sliderThumb = 0xFFF5F5F5U,
    .sliderThumbBorder = 0xFF8C8C8CU,
    .sliderThumbActiveBorder = 0xFFFFFFFFU,
    .formatButtonFill = 0xFF222222U,
    .formatTextMuted = 0xFFB8B8B8U,
    .formatAccentFill = 0xFF36346BU,
    .palettePicker = 0xFF2A2A2AU,
    .wheelUnselectedFill = 0xF5242424U,
    .wheelSliceEdge = 0x30FFFFFFU,
    .wheelToolIconTint = 0xFFEDEDEDU,
    .wheelSelectedIconTint = 0xFFFFFFFFU,
    .wheelCenterFill = 0xFF1A1A1AU,
    .wheelZoomCenterFill = 0xFF36346BU,
    .wheelZoomCenterBorder = 0xEBA9A6F5U,
    .pageBorder = 0xFF5C5C5CU,
    .captionFillHover = kDarkCaptionFillHover,
    .captionFillPressed = kDarkCaptionFillPressed,
    .captionFillWin10Hover = kDarkCaptionFillWin10Hover,
    .captionFillWin10Pressed = kDarkCaptionFillWin10Pressed,
    .captionText = kDarkCaptionText,
    .captionTextInactive = kDarkCaptionTextInactive,
    .captionTextPressed = kDarkCaptionTextPressed,
    .captionTextWin10 = kDarkCaptionTextWin10,
    .captionTextWin10Inactive = kDarkCaptionTextWin10Inactive,
};

// Dark with every surface pure black, so an OLED panel turns those pixels
// off; panels, slices and fills stay a hair above black to keep their edges.
constexpr ChromePalette kOledPalette {
    .dark = true,
    .toolbarBackground = 0xFF000000U,
    .windowBackground = 0xFF000000U,
    .panelBorder = 0xFF262626U,
    .panelFill = 0xFF0A0A0AU,
    .panelStroke = 0xFF2B2B2BU,
    .buttonFillHover = 0xFF1F1F1FU,
    .accent = settings::kDefaultAccentColor,
    .textPrimary = 0xFFEDEDEDU,
    .textMuted = 0xFF9E9E9EU,
    .iconDisabled = 0xFF5C5C5CU,
    .iconSelected = 0xFFA9A6F5U,
    .selectionBorder = 0xFFF5F5F5U,
    .sidebarBackground = 0xFF000000U,
    .sidebarDivider = 0xFF262626U,
    .sidebarBottomBar = 0xFF000000U,
    .sidebarSelected = 0xFF1A1A1AU,
    .thumbBorder = 0xFF404040U,
    .sidebarLabelSelected = 0xFFF5F5F5U,
    .sidebarLabel = 0xFFBDBDBDU,
    .sliderTrack = 0xFF2B2B2BU,
    .sliderTick = 0xFFE6E6E6U,
    .sliderThumb = 0xFFF5F5F5U,
    .sliderThumbBorder = 0xFF808080U,
    .sliderThumbActiveBorder = 0xFFFFFFFFU,
    .formatButtonFill = 0xFF121212U,
    .formatTextMuted = 0xFFB3B3B3U,
    .formatAccentFill = 0xFF2C2A5CU,
    .palettePicker = 0xFF1A1A1AU,
    .wheelUnselectedFill = 0xF5141414U,
    .wheelSliceEdge = 0x30FFFFFFU,
    .wheelToolIconTint = 0xFFEDEDEDU,
    .wheelSelectedIconTint = 0xFFFFFFFFU,
    .wheelCenterFill = 0xFF0A0A0AU,
    .wheelZoomCenterFill = 0xFF2C2A5CU,
    .wheelZoomCenterBorder = 0xEBA9A6F5U,
    .pageBorder = 0xFF474747U,
    .captionFillHover = kDarkCaptionFillHover,
    .captionFillPressed = kDarkCaptionFillPressed,
    .captionFillWin10Hover = kDarkCaptionFillWin10Hover,
    .captionFillWin10Pressed = kDarkCaptionFillWin10Pressed,
    .captionText = kDarkCaptionText,
    .captionTextInactive = kDarkCaptionTextInactive,
    .captionTextPressed = kDarkCaptionTextPressed,
    .captionTextWin10 = kDarkCaptionTextWin10,
    .captionTextWin10Inactive = kDarkCaptionTextWin10Inactive,
};

// Light grey chrome with dark text.  The caption colours are WinUI 3's light
// mode and the Windows 10 light titlebar buttons; tool icons on the light
// wheel take a deeper accent, since white would vanish on its slices.
constexpr ChromePalette kLightPalette {
    .dark = false,
    .toolbarBackground = 0xFFF3F3F3U,
    .windowBackground = 0xFFEBEBEBU,
    .panelBorder = 0xFFD4D4D4U,
    .panelFill = 0xFFFCFCFCU,
    .panelStroke = 0xFFD0D0D0U,
    .buttonFillHover = 0xFFE3E3E3U,
    .accent = settings::kDefaultAccentColor,
    .textPrimary = 0xFF1F1F1FU,
    .textMuted = 0xFF5E5E5EU,
    .iconDisabled = 0xFFADADADU,
    .iconSelected = 0xFF4F4AC9U,
    .selectionBorder = 0xFF1F1F1FU,
    .sidebarBackground = 0xFFF7F7F7U,
    .sidebarDivider = 0xFFD4D4D4U,
    .sidebarBottomBar = 0xFFF3F3F3U,
    .sidebarSelected = 0xFFE3E3E3U,
    .thumbBorder = 0xFFBDBDBDU,
    .sidebarLabelSelected = 0xFF1F1F1FU,
    .sidebarLabel = 0xFF525252U,
    .sliderTrack = 0xFFD6D6D6U,
    .sliderTick = 0xFF6B6B6BU,
    .sliderThumb = 0xFFFFFFFFU,
    .sliderThumbBorder = 0xFF8C8C8CU,
    .sliderThumbActiveBorder = 0xFF1F1F1FU,
    .formatButtonFill = 0xFFF7F7F7U,
    .formatTextMuted = 0xFF4D4D4DU,
    .formatAccentFill = 0xFFE0DFF8U,
    .palettePicker = 0xFFEBEBEBU,
    .wheelUnselectedFill = 0xF5FCFCFCU,
    .wheelSliceEdge = 0x30000000U,
    .wheelToolIconTint = 0xFF1F1F1FU,
    .wheelSelectedIconTint = 0xFF4F4AC9U,
    .wheelCenterFill = 0xFFFCFCFCU,
    .wheelZoomCenterFill = 0xFFE0DFF8U,
    .wheelZoomCenterBorder = 0xEB6965DBU,
    .pageBorder = 0xFFB3B3B3U,
    .captionFillHover = 0x09000000U,         // fillSubtleSecondary (light)
    .captionFillPressed = 0x06000000U,       // fillSubtleTertiary (light)
    .captionFillWin10Hover = 0xFFE5E5E5U,
    .captionFillWin10Pressed = 0xFFCACACAU,
    .captionText = 0xE4000000U,              // textPrimary (light)
    .captionTextInactive = 0x9E000000U,      // textSecondary (light)
    .captionTextPressed = 0x72000000U,       // textTertiary (light)
    .captionTextWin10 = 0xFF000000U,
    .captionTextWin10Inactive = 0x99000000U,
};

ChromePalette activePalette = kDarkPalette;

// Per-channel blend of two opaque colours: `t` 0 is `from`, 1 is `to`.
std::uint32_t Mix(std::uint32_t from, std::uint32_t to, double t) {
    std::uint32_t mixed = 0xFF000000U;
    for (const int shift : { 0, 8, 16 }) {
        const double a = static_cast<double>((from >> shift) & 0xFFU);
        const double b = static_cast<double>((to >> shift) & 0xFFU);
        mixed |= static_cast<std::uint32_t>(std::lround(a + (b - a) * t)) << shift;
    }
    return mixed;
}

std::uint32_t WithAlpha(std::uint32_t color, std::uint32_t alpha) {
    return (color & 0x00FFFFFFU) | (alpha << 24);
}

}  // namespace

ChromePalette ChromePaletteFor(settings::Theme theme, std::uint32_t accent) {
    ChromePalette palette = kDarkPalette;
    switch (theme) {
    case settings::Theme::Oled:
        palette = kOledPalette;
        break;
    case settings::Theme::Light:
        palette = kLightPalette;
        break;
    case settings::Theme::Dark:
        break;
    }
    accent |= 0xFF000000U;
    if (accent == palette.accent) {
        return palette;
    }
    // The stock tints' relation to the default accent: on dark chrome the
    // selected icon is a lighter accent and the accent fill a dim one over the
    // panel; on light chrome the icon is a deeper accent (white would vanish on
    // the wheel's slices) and the fill a pale one.
    palette.accent = accent;
    if (palette.dark) {
        palette.iconSelected = Mix(accent, 0xFFFFFFFFU, 0.45);
        palette.formatAccentFill = Mix(palette.panelFill, accent, 0.37);
        palette.wheelZoomCenterBorder = WithAlpha(palette.iconSelected, 0xEBU);
    } else {
        palette.iconSelected = Mix(accent, 0xFF000000U, 0.2);
        palette.wheelSelectedIconTint = palette.iconSelected;
        palette.formatAccentFill = Mix(palette.panelFill, accent, 0.2);
        palette.wheelZoomCenterBorder = WithAlpha(accent, 0xEBU);
    }
    palette.wheelZoomCenterFill = palette.formatAccentFill;
    return palette;
}

const ChromePalette& Chrome() {
    return activePalette;
}

void SetChromeTheme(settings::Theme theme, std::uint32_t accent) {
    activePalette = ChromePaletteFor(theme, accent);
    if (qGuiApp != nullptr) {
        qGuiApp->styleHints()->setColorScheme(activePalette.dark ? Qt::ColorScheme::Dark : Qt::ColorScheme::Light);
    }
}

}  // namespace cnote::ui
