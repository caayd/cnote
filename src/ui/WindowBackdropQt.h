#pragma once

#include "settings/SettingsStoreQt.h"

#include <cstdint>

class QWidget;

namespace cnote::ui {

// Whether this system can show `backdrop` behind a window: Solid everywhere,
// Transparent on Windows (DWM per-pixel alpha), Acrylic on Windows 11 22H2
// and later (DWMWA_SYSTEMBACKDROP_TYPE).
[[nodiscard]] bool WindowBackdropSupported(settings::CanvasBackdrop backdrop);

// Puts `backdrop` behind the top-level `window` and returns the one in effect:
// Solid when the system does not support `backdrop`.  Whatever the window
// leaves transparent shows the backdrop, so the window must have had
// Qt::WA_TranslucentBackground before its native window was created.  Acrylic
// drops the window's system menu (WS_SYSMENU) while it is on, or the DWM would
// draw its own caption buttons through the clear canvas.
settings::CanvasBackdrop ApplyWindowBackdrop(QWidget& window, settings::CanvasBackdrop backdrop);

// The ARGB the canvas paints around the pages for the backdrop in effect
// (ApplyWindowBackdrop's result): Solid is settings.canvasColor, Transparent
// is clear, and Acrylic is settings.acrylicTintColor at its tint opacity over
// the system material.  An inactive window (`windowActive` false) gets the
// DWM's solid grey fallback instead of the material, so Acrylic paints the
// tint colour opaque over it.
[[nodiscard]] std::uint32_t CanvasBackdropFill(
    const settings::Settings& settings, settings::CanvasBackdrop effective, bool windowActive);

}  // namespace cnote::ui
