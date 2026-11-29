#pragma once

// Wrapper around the vendored MicroTeX engine (third_party/microtex).
// The rest of the app never touches tex:: types directly.
//
// Threading: MicroTeX keeps process-global parser state, so every entry point
// here (and the drop of a formula's last handle) runs under one engine-wide
// recursive lock.  Page renders on a worker thread parse and draw formulae
// that way while the UI thread edits and measures them.
//
// Error contract: Parse returns nullptr for structural errors (unbalanced
// braces etc.) and incomplete required arguments such as an empty fraction
// slot. Unknown commands do NOT fail — MicroTeX's partial mode renders them
// as red text in place, which doubles as the live-preview error indication.
//
// Backends: the parse/measure core is backend-independent (LatexEngine.cpp).
// Drawing is provided solely by LatexEngineQt.cpp (QPainter).

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string_view>

#include "Document.h"

namespace tex {
class Graphics2D;
}

class QPainter;

namespace cnote::latex {

// Measured extents of a parsed formula in page units (same coordinate space
// as PageText::x/y and fontSize).
struct FormulaMetrics {
    float width = 0.0f;             // total width
    float height = 0.0f;            // total height (above + below baseline)
    float depth = 0.0f;             // extent below the baseline
    float baselineFraction = 0.0f;  // baseline offset from the top / height
};

struct Formula;
using FormulaHandle = std::shared_ptr<Formula>;

// Must be called once after the platform graphics stack is up (QApplication
// exists and its font database is usable), before any Parse/Draw call. resRoot is the directory containing MicroTeX's resource
// tree (latex-res) and its `.clatexmath-res_root` marker. Returns false and
// leaves the engine Failed (so Parse returns nullptr) when the root is missing
// or the backend cannot initialize; a later call may still succeed.
bool Initialize(const std::filesystem::path& resRoot);
// Makes the engine Uninitialized (Parse returns nullptr) and invalidates
// cached formulae and generation-keyed layouts. The process-wide MicroTeX
// backend stays loaded, so a later Initialize can make the engine Ready again.
void Shutdown();
// True only while the engine is Ready.
bool IsInitialized();

// Monotonic engine-lifetime counter: advanced by every Initialize attempt and
// every Shutdown. Caches that consume engine output (formulae, text layouts)
// include it so results from a previous or failed engine lifetime are never
// reused after recovery.
std::uint64_t EngineGeneration();

// Parses and lays out an equation. fontSize is in page units. display=true
// wraps the source as display math (\[ ... \]) unless it already is; display
// equations take their natural width. Returns nullptr unless the engine is
// Ready. Parsed formulae are cached (LRU) keyed by source+fontSize+display+
// generation; color is applied at draw time, not parse time.
[[nodiscard]] FormulaHandle Parse(std::u16string_view source, float fontSize, bool display);

[[nodiscard]] FormulaMetrics Measure(const FormulaHandle& formula);

// Convenience for model objects.
[[nodiscard]] FormulaHandle Parse(const PageLatex& latex);

namespace detail {

// The engine-wide lock (see Threading above); the drawing backend holds it
// for a whole Draw, since drawing sets the shared formula's colour.
std::recursive_mutex& EngineMutex();

// Backend glue: paints the parsed formula into a graphics context whose
// coordinate system the backend adapter has already positioned and scaled.
// Defined in LatexEngine.cpp; safe to call with a null handle.
void DrawRender(const FormulaHandle& formula, tex::Graphics2D& graphics, std::uint32_t argb);

}  // namespace detail

// Draws with the formula's top-left at (x, y) in the painter's current
// coordinate space, scaled by `scale` (page units -> target units). Vector
// output at any scale. The painter state and the caller's transform are
// preserved. Safe to call with a null handle (no-op).
void Draw(const FormulaHandle& formula, QPainter& painter, float x, float y, float scale, std::uint32_t argb);

}  // namespace cnote::latex
