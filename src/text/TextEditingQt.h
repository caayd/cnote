#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <QtCore/qnamespace.h>

#include "Document.h"
#include "latex/LatexCompletion.h"
#include "text/InlineMath.h"

class QFont;
class QString;
class QTextCharFormat;
class QTextDocument;

namespace cnote::text {

struct TextOffsetMap;

// The stored font size is pixel-like at the 96-DPI reference scale; Qt wants
// points.  Page zoom and DPR are applied by the callers, never baked into the
// model.  Exported so callers that reason in the popup's point units (the
// text-format popup's pending size) can convert both ways.
inline constexpr float kPointsPerPageUnit = 72.0f / 96.0f;

// --- style conversion (authoritative for live editing and rendering) --------
// The Qt family name for a model font family; the single mapping shared by
// FontForStyle and the toolbar's format application.  The bundled families
// (Shantell Sans) are registered with the application font database on first
// use.
[[nodiscard]] QString TextFontFamilyName(TextFontFamily family);

// Registers the bundled text fonts ahead of the first text object.  The
// registration parses both TTFs and updates the application font database; it
// costs about 18 ms in a cold process, so the shell warms it after its first
// frame instead of paying that on the first edit.  Idempotent, and a
// no-op while no QGuiApplication exists.
void WarmTextFonts();

// Diagnostic counter: how many times the bundled fonts were registered in this
// process (0 or 1).  A warmup must cover FontForStyle's first Shantell Sans
// request; the text tests use it to prove that.
[[nodiscard]] std::uint64_t TextFontRegistrationCount() noexcept;

// displayScale multiplies font sizes for on-screen editing at a zoomed view;
// the model always stores unscaled (page-unit) sizes, so capture divides the
// same factor back out.  Rendering code passes the default 1.0.
[[nodiscard]] QFont FontForStyle(const PageTextStyle& style, float displayScale = 1.0f);
[[nodiscard]] QTextCharFormat CharFormatForStyle(const PageTextStyle& style, float displayScale = 1.0f);
[[nodiscard]] PageTextStyle StyleForCharFormat(const QTextCharFormat& format, const PageTextStyle& fallback, float displayScale = 1.0f);

// Qt lays text out with every font at a whole pixel size, so the same text
// laid out at two zooms is not to scale: 23 page units at 53% is a 12 px font
// (not 12.19), and its line runs 2% long.  Text here must be to scale - its
// page-unit box is measured once and drawn and edited at any zoom - so fonts
// are made scale-linear: unhinted (advances follow the design, not the pixel
// grid) and letter-spaced by requested/actual size, which brings the
// rounded font's advances back to the requested size.  Sets `font` to
// `pointSize` that way; FontForStyle does it for every text font.
void SetScaleLinearPointSize(QFont& font, double pointSize);
// The same for a char-format merge that only changes the size.
void SetScaleLinearPointSize(QTextCharFormat& format, double pointSize);
// The line distance that brings `font`'s laid-out line height (from its
// rounded pixel size) back to the requested size's: what
// ApplyPageTextFormatting gives every block for the object's base font.
[[nodiscard]] double ScaleLinearLineDistance(const QFont& font);

// Tab stop distance in layout pixels for a given page-unit font size and
// display scale: proportional to font size so tabs scale with both text size
// and view zoom.
[[nodiscard]] double TabStopDistance(float fontSize, float displayScale = 1.0f);

// Syncs per-block tab stops for blocks overlapping [documentStart, documentEnd]
// so paragraphs whose tabs use a span font size different from `text.fontSize`
// get tab stops scaled to that font size, while paragraphs at the default size
// use the document's default tabStopDistance.
void SyncTabStopsForRange(QTextDocument& document, const PageText& text,
    std::uint32_t documentStart, std::uint32_t documentEnd, float displayScale = 1.0f);

// How `$...$` formulas appear in a QTextDocument built from a PageText:
// as their source characters (the editor, for now) or as one rendered
// inline-math object each (the committed render).
enum class InlineMathMode {
    Source,
    Rendered,
};

struct TextOffsetMap;

// Applies the model's default style, its page-unit tab stops and every span
// to the document (sizes and tab stops scaled by displayScale).  In
// Rendered mode the document must hold BuildTextOffsetMap(text, Rendered)
// text; each formula placeholder becomes an inline math object styled like
// the run it sits in.
void ApplyPageTextFormatting(QTextDocument& document, const PageText& text, float displayScale = 1.0f,
    InlineMathMode mathMode = InlineMathMode::Source);
// Same, with the document's Rendered-mode offset map already built (`map`
// must be BuildTextOffsetMap(text, Rendered) and the document must already
// hold map.normalized), so building a document scans the text for formulas
// only once.
void ApplyPageTextFormatting(QTextDocument& document, const PageText& text, const TextOffsetMap& map,
    float displayScale = 1.0f);

// Captures the document's character formats back into spans in model UTF-16
// offsets (the model being ReadDocumentContent(document).content; `text`
// supplies the default style).  displayScale must match the scale the
// document was formatted with.
[[nodiscard]] std::vector<PageTextStyleSpan> CapturePageTextFormatting(const QTextDocument& document, const PageText& text, float displayScale = 1.0f);
// The same capture for a caller that already holds the document's offset map:
// no second ReadDocumentContent pass.  `map` must belong to `document`.
[[nodiscard]] std::vector<PageTextStyleSpan> CapturePageTextFormatting(const QTextDocument& document, const PageText& text,
    const TextOffsetMap& map, float displayScale = 1.0f);
// Captures only the fragments inside the document-offset range [documentStart,
// documentEnd).  Spans come back in absolute model offsets.  Used to update a
// cached span list after a local edit without re-walking the whole document;
// the result must match CapturePageTextFormatting over the same document.
[[nodiscard]] std::vector<PageTextStyleSpan> CapturePageTextFormattingRange(const QTextDocument& document, const PageText& text,
    const TextOffsetMap& map, std::uint32_t documentStart, std::uint32_t documentEnd, float displayScale = 1.0f);

// --- offset mapping ---------------------------------------------------------

// Maps model UTF-16 offsets to QTextDocument offsets and back.  A CRLF pair
// becomes one paragraph separator; in Rendered mode each formula (delimiters
// included) becomes one U+FFFC placeholder.  Model offsets inside a formula
// map to its placeholder; the placeholder maps back to the opening `$`.
struct TextOffsetMap {
    std::u16string normalized;
    std::vector<std::uint32_t> modelToDocument;
    std::vector<std::uint32_t> documentToModel;
    // Rendered formulas in model offsets, in order.
    std::vector<InlineMathRange> math;
};

[[nodiscard]] TextOffsetMap BuildTextOffsetMap(std::u16string_view content);
// Rendered-mode map: `math` must be ordered, non-overlapping ranges inside
// `content` (RenderableInlineMath).
[[nodiscard]] TextOffsetMap BuildTextOffsetMap(std::u16string_view content, std::vector<InlineMathRange> math);
// The map ApplyPageTextFormatting and the renderer use for `text` in `mode`.
[[nodiscard]] TextOffsetMap BuildTextOffsetMap(const PageText& text, InlineMathMode mode);
[[nodiscard]] std::uint32_t DocumentOffsetForModel(const TextOffsetMap& map, std::uint32_t modelOffset);
[[nodiscard]] std::uint32_t ModelOffsetForDocument(const TextOffsetMap& map, std::uint32_t documentOffset);

// The model content a document holds, with the offset map between the two.
// Formula placeholders expand back to their `$...$` source, so this works
// for any mix of rendered and source formulas; separators and non-breaking
// spaces convert like QTextDocument::toPlainText.
struct DocumentContent {
    std::u16string content;
    TextOffsetMap map;
};
[[nodiscard]] DocumentContent ReadDocumentContent(const QTextDocument& document);

// The model text a document-offset range holds: formula placeholders expand
// back to their `$...$` source and separators convert like
// ReadDocumentContent.  Reads only the fragments that overlap the range, so
// an incremental editor can consume one edit without a whole-document pass.
[[nodiscard]] std::u16string ReadDocumentTextRange(const QTextDocument& document,
    std::uint32_t documentStart, std::uint32_t documentEnd);

// --- commit normalization ---------------------------------------------------

// Normalizes CRLF/CR to LF and remaps every span into the normalized offsets.
[[nodiscard]] PageText NormalizeCommittedText(const PageText& text);

// --- editing decisions ------------------------------------------------------

// True when committing an empty object should delete it.
[[nodiscard]] bool ShouldDeleteEmptyObject(std::u16string_view content);

struct TextRange {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
};

// Ctrl+Backspace range: from the cursor back over trailing whitespace and the
// preceding word.
[[nodiscard]] TextRange WordDeletionRange(std::u16string_view content, std::uint32_t cursor);

// --- LaTeX editing ----------------------------------------------------------

struct LatexEditResult {
    std::u16string content;
    std::uint32_t cursor = 0;
};

// Wraps the selection in a matching pair, or skips over an existing closing
// character. Returns nullopt when the typed character is not a pair character.
[[nodiscard]] std::optional<LatexEditResult> ApplyLatexAutoPair(
    std::u16string_view content,
    std::uint32_t selectionStart,
    std::uint32_t selectionEnd,
    char16_t typed);

enum class LatexSuggestionKeyAction {
    None,
    Accept,
    SelectPrevious,
    SelectNext,
    PageUp,
    PageDown,
    Dismiss,
};

[[nodiscard]] LatexSuggestionKeyAction LatexSuggestionActionForKey(Qt::Key key);

struct LatexCompletionDecision {
    bool show = false;
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::vector<latex::CompletionItem> suggestions;
};

[[nodiscard]] LatexCompletionDecision LatexCompletionFor(std::u16string_view content, std::uint32_t cursor);

[[nodiscard]] std::optional<LatexEditResult> ApplyLatexCompletion(
    std::u16string_view content,
    std::uint32_t cursor,
    const latex::CompletionItem& item);

}  // namespace cnote::text
