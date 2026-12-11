// Inline $...$ math in the text tool's editor (ui::InlineMathTextEdit).
//
// Drives real key events into the editor offscreen and asserts what the user
// sees and gets back: formulas render except the one the caret touches,
// undo/redo walk the typed source and never stop at a formula rendering or
// expanding, copy exports `$...$` source, prices stay text, and toolbar
// styling reaches rendered formulas.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <QApplication>
#include <QClipboard>
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextOption>
#include <QtTest/QTest>

#include "Document.h"
#include "Unicode.h"
#include "latex/LatexEngine.h"
#include "text/InlineMathQt.h"
#include "text/TextEditingQt.h"
#include "ui/InlineMathTextEdit.h"
#include "render/PageRenderer.h"
#include "text/TextLayoutQt.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", message.c_str());
    }
}

cnote::PageText MakeText(const std::u16string& content) {
    cnote::PageText text {};
    text.fontSize = 20.0f;
    text.color = 0xFF000000U;
    text.fontFamily = cnote::TextFontFamily::Sans;
    text.content = content;
    return text;
}

std::size_t RenderedCount(const cnote::ui::InlineMathTextEdit& editor) {
    return cnote::text::ReadDocumentContent(*editor.document()).map.math.size();
}

std::u16string Content(const cnote::ui::InlineMathTextEdit& editor) {
    return editor.CapturePageText().content;
}

std::string Quote(const std::u16string& value) {
    return "\"" + cnote::Utf16ToUtf8(value) + "\"";
}

void Press(cnote::ui::InlineMathTextEdit& editor, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QTest::keyClick(&editor, key, modifiers);
    QApplication::processEvents();
}

void Type(cnote::ui::InlineMathTextEdit& editor, const QString& text) {
    QTest::keyClicks(&editor, text);
    QApplication::processEvents();
}

}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);

    // --- a failed engine is explicit, and recovery rebuilds the layout ------
    const std::filesystem::path resRoot(CNOTE_LATEX_RES_ROOT);
    const std::filesystem::path missingResRoot =
        resRoot.parent_path() / "cnote-missing-latex-res-root";
    Check(!cnote::latex::Initialize(missingResRoot), "a missing resource root fails initialization");
    Check(!cnote::latex::IsInitialized(), "a failed Initialize leaves the engine uninitialized");
    Check(cnote::latex::Parse(u"x^2", 20.0f, false) == nullptr,
        "no formula parses while initialization failed");

    cnote::ui::InlineMathTextEdit editor;
    editor.setAcceptRichText(false);
    editor.resize(700, 200);
    editor.show();
    editor.setFocus();
    QApplication::processEvents();

    // With the engine down the source stays visible; no formula-less object
    // layout is installed that a later engine lifetime could reuse.
    editor.LoadPageText(MakeText(u"Area $x^2$ end"), 1.0f);
    Check(RenderedCount(editor) == 0U, "formulas stay source while the engine is uninitialized");
    Check(Content(editor) == u"Area $x^2$ end",
        "the down-engine source survives, got " + Quote(Content(editor)));

    const std::uint64_t generationBeforeRecovery = cnote::latex::EngineGeneration();
    Check(cnote::latex::Initialize(resRoot),
        "latex engine initializes after a failed attempt");
    Check(cnote::latex::IsInitialized(), "the engine is ready after recovery");
    Check(cnote::latex::EngineGeneration() > generationBeforeRecovery,
        "recovery advances the engine generation");

    // --- loading renders formulas away from the caret ------------------------
    editor.LoadPageText(MakeText(u"Area $x^2$ end"), 1.0f);
    Check(RenderedCount(editor) == 1U, "a formula parsed after recovery renders in the layout");
    Check(Content(editor) == u"Area $x^2$ end", "capture returns the stored source, got " + Quote(Content(editor)));

    // --- typing: the formula being written stays source until left -----------
    Type(editor, QStringLiteral(" $y$"));
    Check(Content(editor) == u"Area $x^2$ end $y$", "typed formula is captured as source, got " + Quote(Content(editor)));
    Check(RenderedCount(editor) == 1U, "the formula the caret touches stays source");
    Press(editor, Qt::Key_Space);
    Check(RenderedCount(editor) == 2U, "moving past the closing $ renders the formula");

    // --- caret entering a rendered formula shows its source ------------------
    Press(editor, Qt::Key_Left);
    Check(RenderedCount(editor) == 1U, "arrowing onto a rendered formula expands it");
    Press(editor, Qt::Key_Left);
    Type(editor, QStringLiteral("^2"));
    Check(Content(editor) == u"Area $x^2$ end $y^2$ ", "edits inside an expanded formula land in its source, got " + Quote(Content(editor)));
    Press(editor, Qt::Key_End);
    Check(RenderedCount(editor) == 2U, "leaving the formula renders it again");

    // --- undo/redo walk typed source only ------------------------------------
    // Steps: " $y$" (one word), " " (word boundary), "^2" (new position).
    // The arrow-key expansions and collapses in between are not steps.
    const std::u16string expectedUndo[] = {
        u"Area $x^2$ end $y$ ",
        u"Area $x^2$ end $y$",
        u"Area $x^2$ end",
    };
    for (const std::u16string& expected : expectedUndo) {
        Press(editor, Qt::Key_Z, Qt::ControlModifier);
        Check(Content(editor) == expected, "undo restores " + Quote(expected) + ", got " + Quote(Content(editor)));
    }
    Check(!editor.CanUndoEdit(), "three undo steps reach the loaded text (formula rendering adds none)");
    Check(RenderedCount(editor) == 1U, "the undone text renders its formula again");
    for (int step = 0; step < 3; ++step) {
        Press(editor, Qt::Key_Y, Qt::ControlModifier);
    }
    Check(Content(editor) == u"Area $x^2$ end $y^2$ ", "redo replays every typed step, got " + Quote(Content(editor)));
    Check(!editor.CanRedoEdit(), "redo stops at the latest edit");

    // --- copy exports source --------------------------------------------------
    editor.selectAll();
    editor.copy();
    QApplication::processEvents();
    const std::u16string copied = QApplication::clipboard()->text().toStdU16String();
    Check(copied == u"Area $x^2$ end $y^2$ ", "copy exports $...$ source, got " + Quote(copied));

    // --- prices and other prose stay text -------------------------------------
    editor.LoadPageText(MakeText(u"costs"), 1.0f);
    Type(editor, QStringLiteral(" $5 and $10 today"));
    Check(RenderedCount(editor) == 0U && Content(editor) == u"costs $5 and $10 today",
        "prices never render as math, got " + Quote(Content(editor)));

    // --- toolbar styling reaches rendered formulas ----------------------------
    editor.LoadPageText(MakeText(u"a $x$ b"), 1.0f);
    editor.selectAll();
    const cnote::PageTextStyle bigBold { 30.0f, 0xFF000000U, cnote::TextFontFamily::Sans, true, false, false };
    editor.textCursor().mergeCharFormat(cnote::text::CharFormatForStyle(bigBold));
    QApplication::processEvents();
    const cnote::PageText styled = editor.CapturePageText();
    Check(styled.styleSpans.size() == 1U && styled.styleSpans.front().start == 0U
            && styled.styleSpans.front().length == styled.content.size()
            && std::abs(styled.styleSpans.front().style.fontSize - 30.0f) < 0.01f
            && styled.styleSpans.front().style.bold,
        "a style applied over a rendered formula captures as one span");
    double formulaSize = 0.0;
    QTextCursor probe(editor.document());
    for (int position = 1; position < editor.document()->characterCount(); ++position) {
        probe.setPosition(position);
        if (probe.charFormat().objectType() == cnote::text::kInlineMathObjectType) {
            formulaSize = probe.charFormat().doubleProperty(cnote::text::kInlineMathFontSizeProperty);
        }
    }
    Check(std::abs(formulaSize - 30.0) < 0.01, "the rendered formula follows the new text size");

    // --- caret moves and keystrokes do local work only -----------------------
    {
        editor.LoadPageText(MakeText(u"intro $a+b$ middle $c$ end"), 1.0f);
        QApplication::processEvents();
        Check(RenderedCount(editor) == 2U, "both formulas render away from the caret");
        const std::uint64_t reads = editor.FullDocumentReadCount();
        const std::uint64_t captures = editor.FullFormattingCaptureCount();
        const std::uint64_t scans = editor.FullFormulaScanCount();

        Press(editor, Qt::Key_Home);
        for (int step = 0; step < 6; ++step) {
            Press(editor, Qt::Key_Right);
        }
        Check(RenderedCount(editor) == 1U, "the caret entering a formula expands only that formula");
        Check(editor.FullDocumentReadCount() == reads, "caret moves do not read the whole document");
        Check(editor.FullFormattingCaptureCount() == captures, "caret moves do not capture all formatting");
        Check(editor.FullFormulaScanCount() == scans, "caret moves do not rescan every formula");

        // Leave the formula, then type: the edit is spliced and re-scanned
        // for its line only, never by a whole-document pass.
        Press(editor, Qt::Key_End);
        Type(editor, QStringLiteral(" word"));
        const std::u16string typedContent = u"intro $a+b$ middle $c$ end word";
        Check(Content(editor) == typedContent,
            "typing past a formula keeps its source, got " + Quote(Content(editor)));
        Check(editor.FullDocumentReadCount() == reads, "typing does not read the whole document");
        Check(editor.FullFormattingCaptureCount() == captures, "typing does not capture all formatting");
        Check(editor.FullFormulaScanCount() == scans, "typing does not rescan every formula");

        // Copy maps only the selection through the cached map.
        editor.selectAll();
        editor.copy();
        QApplication::processEvents();
        Check(QApplication::clipboard()->text().toStdU16String() == typedContent,
            "copy after typing exports the source, got " + Quote(QApplication::clipboard()->text().toStdU16String()));
        Check(editor.FullDocumentReadCount() == reads, "copy does not read the whole document");

        // The incrementally maintained span list is exactly what a full
        // capture over the same document produces.
        const auto spansMatch = [](const std::vector<cnote::PageTextStyleSpan>& a,
                                    const std::vector<cnote::PageTextStyleSpan>& b) {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t index = 0; index < a.size(); ++index) {
                if (a[index].start != b[index].start || a[index].length != b[index].length
                    || !cnote::PageTextStyleEqual(a[index].style, b[index].style)) {
                    return false;
                }
            }
            return true;
        };
        const cnote::PageText incremental = editor.CapturePageText();
        Check(cnote::text::ReadDocumentContent(*editor.document()).content == incremental.content,
            "the cached content matches a full read after typing");
        Check(spansMatch(incremental.styleSpans,
                  cnote::text::CapturePageTextFormatting(*editor.document(), incremental, 1.0f)),
            "the cached spans match a full capture after typing");

        // A style edit must produce the same spans through the cached path.
        editor.selectAll();
        const cnote::PageTextStyle restyle { 30.0f, 0xFF000000U, cnote::TextFontFamily::Sans, true, false, false };
        editor.textCursor().mergeCharFormat(cnote::text::CharFormatForStyle(restyle));
        QApplication::processEvents();
        const cnote::PageText restyled = editor.CapturePageText();
        Check(spansMatch(restyled.styleSpans,
                  cnote::text::CapturePageTextFormatting(*editor.document(), restyled, 1.0f)),
            "the cached spans match a full capture after a style edit");

        // Multiline edits through a styled run: typing inside it, splitting
        // the line and joining it back must stay byte-identical to a full
        // capture (the incremental span splice is the risky part).
        editor.LoadPageText(MakeText(u"alpha beta\ngamma delta"), 1.0f);
        QApplication::processEvents();
        {
            QTextCursor cursor = editor.textCursor();
            cursor.setPosition(6);
            cursor.setPosition(10, QTextCursor::KeepAnchor);
            cursor.mergeCharFormat(cnote::text::CharFormatForStyle(
                cnote::PageTextStyle { 30.0f, 0xFF000000U, cnote::TextFontFamily::Sans, true, false, false }));
        }
        QApplication::processEvents();
        const auto checkParity = [&](const char* what) {
            const cnote::PageText cached = editor.CapturePageText();
            Check(cnote::text::ReadDocumentContent(*editor.document()).content == cached.content,
                std::string("content matches a full read after ") + what);
            Check(spansMatch(cached.styleSpans,
                      cnote::text::CapturePageTextFormatting(*editor.document(), cached, 1.0f)),
                std::string("cached spans match a full capture after ") + what);
        };
        checkParity("styling a word");
        {
            QTextCursor cursor = editor.textCursor();
            cursor.setPosition(8);
            editor.setTextCursor(cursor);
        }
        Type(editor, QStringLiteral("X"));
        checkParity("typing inside a styled word");
        Press(editor, Qt::Key_Return);
        checkParity("splitting a styled line");
        Press(editor, Qt::Key_Backspace);
        checkParity("joining the split line");
    }

    // --- the editor shows exactly what the commit renders ---------------------
    // Formula widths must count for line breaking, rules must antialias the
    // same way, and glyphs must rasterize at the device size wherever the DPR
    // lives (widget device transform vs. page-surface world transform).
    {
        cnote::Page page {};
        page.width = 420.0f;
        page.height = 140.0f;
        cnote::PageText note = MakeText(
            u"Area $x^2$ and $\\frac{a}{b}$ then $\\sum_{i=0}^n i$ more words wrap here.");
        note.fontSize = 18.0f;
        note.width = 400.0f;
        page.texts = { note };
        for (const float zoom : { 1.0f, 1.37f, 2.1f }) {
            cnote::ui::InlineMathTextEdit view;
            view.setFrameShape(QFrame::NoFrame);
            view.setStyleSheet(QStringLiteral("QTextEdit { background: white; border: none; }"));
            view.setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            view.setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            view.document()->setDocumentMargin(0.0);
            QTextOption option;
            option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            view.document()->setDefaultTextOption(option);
            view.setLineWrapMode(QTextEdit::FixedPixelWidth);
            view.setLineWrapColumnOrWidth(cnote::text::TextWrapWidthPx(note, zoom));
            view.LoadPageText(note, zoom);
            view.resize(static_cast<int>(page.width * zoom), static_cast<int>(page.height * zoom));
            view.show();
            view.setReadOnly(true);  // read-only editors draw no caret in the grab
            QApplication::processEvents();
            const QImage edited = view.grab().toImage().convertToFormat(QImage::Format_ARGB32);

            cnote::render::PageRenderParams params;
            params.scale = zoom;
            params.devicePixelRatio = static_cast<float>(view.devicePixelRatioF());
            params.textPixelRatio = 1.0f;
            const QImage committed = cnote::render::RenderPageSurface(page, params).convertToFormat(QImage::Format_ARGB32);
            // The two paths rasterise the same glyphs at the same positions, but
            // CoreText (macOS) at a fractional DPR differs on a handful of
            // isolated edge pixels.  A real mismatch - an offset glyph, a
            // different size, subpixel colour fringes - changes thousands, so
            // allow at most 0.05% of the compared pixels beyond 8 gray levels.
            int worst = 0;
            long long compared = 0;
            long long differing = 0;
            for (int y = 0; y < std::min(edited.height(), committed.height()); ++y) {
                for (int x = 0; x < std::min(edited.width(), committed.width()); ++x) {
                    if (qAlpha(committed.pixel(x, y)) == 255) {
                        const int delta = std::abs(qGray(committed.pixel(x, y)) - qGray(edited.pixel(x, y)));
                        worst = std::max(worst, delta);
                        ++compared;
                        differing += delta > 8 ? 1 : 0;
                    }
                }
            }
            Check(cnote::text::ReadDocumentContent(*view.document()).map.math.size() == 3U,
                "every formula renders in the parity probe at zoom " + std::to_string(zoom));
            Check(compared > 0 && differing * 2000 <= compared,
                "the editor matches the committed render at zoom " + std::to_string(zoom) + " dpr "
                    + std::to_string(view.devicePixelRatioF()) + " (" + std::to_string(differing) + " of "
                    + std::to_string(compared) + " pixels beyond 8 gray levels, worst " + std::to_string(worst) + ")");
        }
    }

    // --- tab stops scale with font size and zoom -----------------------------
    // A tab advances the same font-relative page distance at every zoom, so
    // smaller fonts get proportionally smaller tabs and the editor matches the
    // page-unit layout (bounds, wrapping, PDF export).
    {
        double previousWidth = 0.0;
        for (const float fontSize : { 12.0f, 20.0f, 36.0f }) {
            cnote::PageText tabbed = MakeText(u"a\tb\tc");
            tabbed.fontSize = fontSize;
            const cnote::text::QtTextBounds bounds = cnote::text::MeasurePageTextBoundsQt(tabbed, 600.0f);
            const double pageWidth = static_cast<double>(bounds.right - bounds.left);
            if (previousWidth > 0.0) {
                Check(pageWidth > previousWidth,
                    "tabbed text width grows with font size (" + std::to_string(pageWidth)
                        + " > " + std::to_string(previousWidth) + ")");
            }
            previousWidth = pageWidth;
            for (const float zoom : { 1.0f, 2.1f }) {
                cnote::ui::InlineMathTextEdit view;
                view.document()->setDocumentMargin(0.0);
                QTextOption option;
                option.setWrapMode(QTextOption::NoWrap);
                view.document()->setDefaultTextOption(option);
                view.setLineWrapMode(QTextEdit::NoWrap);
                view.LoadPageText(tabbed, zoom);
                const double editorWidth = view.document()->idealWidth() / zoom;
                Check(std::abs(editorWidth - pageWidth) < 2.0,
                    "tabbed text at size " + std::to_string(fontSize) + " spans the same page width at zoom "
                        + std::to_string(zoom) + " (editor " + std::to_string(editorWidth)
                        + ", page layout " + std::to_string(pageWidth) + ")");
            }
        }

        // Changing a tabbed paragraph's font size mid-edit updates its tab
        // stops to match the committed layout.
        cnote::PageText heading = MakeText(u"H\n");
        heading.fontSize = 36.0f;
        editor.document()->setDocumentMargin(0.0);
        editor.setLineWrapMode(QTextEdit::NoWrap);
        editor.LoadPageText(heading, 1.0f);
        QTextCharFormat smallFmt;
        cnote::text::SetScaleLinearPointSize(smallFmt, 12.0 * cnote::text::kPointsPerPageUnit);
        editor.ApplyCharFormat(smallFmt);
        Press(editor, Qt::Key_Tab);
        Type(editor, QStringLiteral("x"));
        const cnote::PageText captured = editor.CapturePageText();
        const cnote::text::QtTextBounds committedBounds = cnote::text::MeasurePageTextBoundsQt(captured, 600.0f);
        const double committedWidth = static_cast<double>(committedBounds.right - committedBounds.left);
        const double liveWidth = editor.document()->idealWidth();
        Check(std::abs(liveWidth - committedWidth) < 2.0,
            "live editor tab stops match committed layout for a smaller span paragraph (live "
                + std::to_string(liveWidth) + ", committed " + std::to_string(committedWidth) + ")");
    }

    // --- empty composer retains format changes across type + delete ----------
    {
        editor.LoadPageText(MakeText(u""), 1.0f);
        QTextCharFormat familyMod;
        familyMod.setFontFamilies({ cnote::text::TextFontFamilyName(cnote::TextFontFamily::Monospace) });
        editor.ApplyCharFormat(familyMod);
        QTextCharFormat sizeMod;
        cnote::text::SetScaleLinearPointSize(sizeMod, 14.0 * cnote::text::kPointsPerPageUnit);
        editor.ApplyCharFormat(sizeMod);
        QTextCharFormat boldMod;
        boldMod.setFontWeight(QFont::Bold);
        editor.ApplyCharFormat(boldMod);

        // Zooming while still empty must keep the chosen format.
        editor.SetDisplayScale(1.5f);
        editor.SetDisplayScale(1.0f);

        Type(editor, QStringLiteral("abc"));
        for (int i = 0; i < 3; ++i) {
            Press(editor, Qt::Key_Backspace);
        }
        Check(Content(editor).empty(), "editor is empty after deleting typed characters");
        const cnote::PageTextStyle afterDelete = cnote::text::StyleForCharFormat(
            editor.currentCharFormat(), cnote::PageTextStyle {}, 1.0f);
        Check(afterDelete.fontFamily == cnote::TextFontFamily::Monospace
                && std::abs(afterDelete.fontSize - 14.0f) < 0.05f && afterDelete.bold,
            "emptying the editor keeps the font, size and bold chosen while empty");
        Type(editor, QStringLiteral("z"));
        const cnote::PageText retyped = editor.CapturePageText();
        Check(retyped.content == u"z" && retyped.fontFamily == cnote::TextFontFamily::Monospace
                && std::abs(retyped.fontSize - 14.0f) < 0.05f && retyped.bold && retyped.styleSpans.empty(),
            "text typed after emptying keeps the new default style with no stale fallback");

        // Selecting all and changing font on non-empty text, then deleting all,
        // keeps the changed font too; Undo restores the deleted text in that font.
        editor.selectAll();
        QTextCharFormat serifMod;
        serifMod.setFontFamilies({ cnote::text::TextFontFamilyName(cnote::TextFontFamily::Serif) });
        editor.ApplyCharFormat(serifMod);
        Press(editor, Qt::Key_Backspace);
        const cnote::PageTextStyle afterSelectDelete = cnote::text::StyleForCharFormat(
            editor.currentCharFormat(), cnote::PageTextStyle {}, 1.0f);
        Check(Content(editor).empty() && afterSelectDelete.fontFamily == cnote::TextFontFamily::Serif,
            "deleting all text after restyling it keeps the new font");
        Press(editor, Qt::Key_Z, Qt::ControlModifier);
        const cnote::PageText undone = editor.CapturePageText();
        Check(undone.content == u"z" && !undone.styleSpans.empty()
                && undone.styleSpans.front().style.fontFamily == cnote::TextFontFamily::Serif,
            "undoing the deletion restores the styled text");
        Press(editor, Qt::Key_Y, Qt::ControlModifier);
        const cnote::PageText redone = editor.CapturePageText();
        Check(redone.content.empty() && redone.fontFamily == cnote::TextFontFamily::Serif,
            "redoing the deletion keeps the empty composer in the new font");
    }

    // The caret stays visible whatever is behind it.  On dark pages the
    // transparent editor paints into the recolour effect's empty pixmap, and
    // Qt's caret, which inverts what is under it, drew nothing there.
    {
        cnote::ui::InlineMathTextEdit view;
        view.setFrameShape(QFrame::NoFrame);
        view.setStyleSheet(QStringLiteral("QTextEdit { background: transparent; border: none; }"));
        view.resize(300, 80);
        view.show();
        view.activateWindow();
        view.setFocus();
        static_cast<void>(QTest::qWaitForWindowActive(&view));
        // Empty, so no glyph next to the caret counts as caret pixels.
        view.LoadPageText(MakeText(u""), 1.0f);
        QApplication::processEvents();
        Check(view.hasFocus(), "caret probe: the editor has the keyboard");
        const qreal dpr = view.devicePixelRatioF();
        QImage layer((QSizeF(view.size()) * dpr).toSize(), QImage::Format_ARGB32_Premultiplied);
        layer.setDevicePixelRatio(dpr);
        layer.fill(Qt::transparent);
        view.render(&layer);
        const QRect caret = QRect(view.viewport()->mapTo(&view, view.cursorRect().topLeft()), view.cursorRect().size())
            .adjusted(-2, 0, 4, 0);
        const QRect device = QRectF(QPointF(caret.topLeft()) * dpr, QSizeF(caret.size()) * dpr)
            .toAlignedRect().intersected(layer.rect());
        for (const QRgb background : { qRgb(0, 0, 0), qRgb(255, 255, 255), qRgb(128, 128, 128), qRgb(14, 14, 14) }) {
            QImage page(layer.size(), QImage::Format_ARGB32_Premultiplied);
            page.setDevicePixelRatio(dpr);
            page.fill(background);
            QPainter painter(&page);
            painter.drawImage(QPoint(0, 0), layer);
            painter.end();
            int contrasting = 0;
            for (int y = device.top(); y <= device.bottom(); ++y) {
                for (int x = device.left(); x <= device.right(); ++x) {
                    contrasting += std::abs(qGray(page.pixel(x, y)) - qGray(background)) > 96 ? 1 : 0;
                }
            }
            Check(contrasting >= device.height(), "the caret stands out on page colour " + QColor(background).name().toStdString()
                    + " (" + std::to_string(contrasting) + " contrasting pixels)");
        }
    }

    cnote::latex::Shutdown();
    std::printf(g_failures == 0 ? "ALL INLINE MATH EDITOR CHECKS PASSED\n" : "%d INLINE MATH EDITOR CHECK(S) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
