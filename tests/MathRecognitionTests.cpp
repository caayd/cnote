// Handwritten math recognition (src/recognition):
//   detokenizer  byte-level BPE decoding against a small tokenizer.json written
//                to a scratch directory: byte-alphabet tokens, added tokens,
//                special tokens, invalid UTF-8, the clean-up rules, load errors.
//   ink          what the recognizer is shown: the size rule, independence from
//                page position, zoom and pen style, and the model tensor.
//   model        the converted TexTeller model from $CNOTE_MODELS/texteller-ncnn
//                (skipped, exit 77, without it): the real tokenizer against
//                Hugging Face decodes, handwritten expressions, cancellation.

#include <QFile>
#include <QImage>
#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "Document.h"
#include "TestScratch.h"
#include "recognition/BpeDetokenizer.h"
#include "recognition/MathInkInput.h"
#include "recognition/MathRecognizer.h"

namespace {

using cnote::Stroke;
using cnote::Vec2;
using cnote::recognition::BpeDetokenizer;
using cnote::recognition::kMathInputSize;
using cnote::recognition::MathInkTensor;
using cnote::recognition::MathRecognizer;
using cnote::recognition::RenderMathInk;

constexpr int kSkipped = 77;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("%s  %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) {
        ++g_failures;
    }
}

std::string Utf8(const std::u16string& text) {
    return QString::fromStdU16String(text).toStdString();
}

void CheckText(const std::u16string& actual, const std::u16string& expected, const std::string& what) {
    Check(actual == expected, what + ": got \"" + Utf8(actual) + "\", expected \"" + Utf8(expected) + "\"");
}

// --- detokenizer -----------------------------------------------------------------

// Byte-level spellings: "Ġ" is a space (0x20 -> U+0120), "Ċ" a newline,
// "Ã©" the two UTF-8 bytes of "é", a lone "Ã" an incomplete sequence.
constexpr char kTokenizerJson[] = R"({
  "added_tokens": [
    {"id": 0, "content": "<s>", "special": true},
    {"id": 1, "content": "<pad>", "special": true},
    {"id": 2, "content": "</s>", "special": true},
    {"id": 20, "content": "\u77d7", "special": false}
  ],
  "decoder": {"type": "ByteLevel"},
  "model": {
    "type": "BPE",
    "vocab": {
      "<s>": 0, "<pad>": 1, "</s>": 2,
      "\\frac": 5, "\u0120x": 6, "{": 7, "}": 8, "\u00c3\u00a9": 9,
      "\u0120,": 10, "\u010a": 11, "\u00c3": 12, "\u0120n't": 13
    }
  }
})";

bool WriteFile(const std::filesystem::path& path, const QByteArray& bytes) {
    QFile file(QString::fromStdU16String(path.u16string()));
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

void TestDetokenizer() {
    const std::filesystem::path dir = cnote::test::UniqueScratchPath("cnote-math-detokenizer");
    std::filesystem::create_directories(dir);
    const QString tokenizerPath = QString::fromStdU16String((dir / "tokenizer.json").u16string());
    Check(WriteFile(dir / "tokenizer.json", QByteArray(kTokenizerJson)), "fixture written");

    QString error;
    const std::optional<BpeDetokenizer> detokenizer = BpeDetokenizer::Load(tokenizerPath, &error);
    Check(detokenizer.has_value(), "loads a byte-level BPE tokenizer.json (" + error.toStdString() + ")");
    if (!detokenizer) {
        std::filesystem::remove_all(dir);
        return;
    }
    Check(detokenizer->Size() == 21, "ids run up to the largest added token");
    const auto decode = [&](std::vector<int> ids) { return detokenizer->Decode(ids); };
    CheckText(decode({ 0, 5, 7, 6, 8, 2 }), u"\\frac{ x}", "special tokens are dropped, Ġ is a space");
    CheckText(decode({ 9 }), u"\u00e9", "two byte-alphabet characters form one UTF-8 character");
    CheckText(decode({ 6, 11, 6 }), u" x\n x", "Ċ is a newline");
    CheckText(decode({ 20, 6 }), u"\u77d7 x", "an added token outside the byte alphabet stands for itself");
    CheckText(decode({ 12 }), u"\ufffd", "an incomplete UTF-8 sequence becomes U+FFFD");
    CheckText(decode({ 6, 10 }), u" x,", "clean-up joins \" ,\"");
    CheckText(decode({ 6, 13 }), u" xn't", "clean-up joins \" n't\"");
    CheckText(decode({ -1, 3, 4, 999, 6 }), u" x", "negative, unused and out-of-range ids are skipped");
    CheckText(decode({}), u"", "no ids decode to nothing");

    // The load runs before its error text is put in the report.
    const auto checkLoadFails = [](const std::filesystem::path& file, const std::string& what) {
        QString loadError;
        const bool failed = !BpeDetokenizer::Load(QString::fromStdU16String(file.u16string()), &loadError);
        Check(failed && !loadError.isEmpty(), what + ": " + loadError.toStdString());
    };
    checkLoadFails(dir / "missing.json", "a missing file is an error");
    Check(WriteFile(dir / "wordpiece.json", QByteArray(R"({"decoder":{"type":"WordPiece"},"model":{"type":"WordPiece","vocab":{}}})")),
          "wordpiece fixture written");
    checkLoadFails(dir / "wordpiece.json", "a tokenizer that is not byte-level BPE is an error");
    Check(WriteFile(dir / "broken.json", QByteArray("{\"model\":")), "broken fixture written");
    checkLoadFails(dir / "broken.json", "malformed JSON is an error");
    std::filesystem::remove_all(dir);
}

// --- ink ---------------------------------------------------------------------------

Stroke Line(std::vector<Vec2> points) {
    Stroke stroke;
    stroke.points = std::move(points);
    return stroke;
}

// "x+1" written in a 10-unit cell per character.
std::vector<Stroke> SmallExpression() {
    return {
        Line({ { 0, 0 }, { 8, 10 } }),  Line({ { 8, 0 }, { 0, 10 } }),     // x
        Line({ { 12, 5 }, { 20, 5 } }), Line({ { 16, 1 }, { 16, 9 } }),    // +
        Line({ { 24, 2 }, { 27, 0 }, { 27, 10 } }),                         // 1
    };
}

std::vector<Stroke> Transformed(std::vector<Stroke> strokes, float scale, Vec2 offset) {
    for (Stroke& stroke : strokes) {
        for (Vec2& p : stroke.points) {
            p = { p.x * scale + offset.x, p.y * scale + offset.y };
        }
    }
    return strokes;
}

// The largest per-pixel difference, or 255 when the sizes differ.
int MaxDifference(const QImage& a, const QImage& b) {
    if (a.size() != b.size()) {
        return 255;
    }
    int worst = 0;
    for (int y = 0; y < a.height(); ++y) {
        const uchar* la = a.constScanLine(y);
        const uchar* lb = b.constScanLine(y);
        for (int x = 0; x < a.width(); ++x) {
            worst = std::max(worst, std::abs(int(la[x]) - int(lb[x])));
        }
    }
    return worst;
}

int DarkPixels(const QImage& image) {
    int dark = 0;
    for (int y = 0; y < image.height(); ++y) {
        const uchar* line = image.constScanLine(y);
        for (int x = 0; x < image.width(); ++x) {
            dark += line[x] < 128 ? 1 : 0;
        }
    }
    return dark;
}

void TestInk() {
    Check(RenderMathInk({}).isNull(), "no strokes render nothing");
    const std::vector<Stroke> empty { Stroke {}, Stroke {} };
    Check(RenderMathInk(empty).isNull(), "strokes without points render nothing");

    const std::vector<Stroke> expression = SmallExpression();
    const QImage ink = RenderMathInk(expression);
    Check(ink.format() == QImage::Format_Grayscale8, "the ink is 8-bit grayscale");
    // A wide expression: its height is the shorter side, but 447 rows would
    // make it wider than the input, so its width is the full input.
    Check(ink.width() == kMathInputSize && ink.height() < kMathInputSize,
          "a wide expression spans the input's width (" + std::to_string(ink.width()) + "x" +
              std::to_string(ink.height()) + ")");
    Check(DarkPixels(ink) > 0, "the ink is drawn dark");
    Check(ink.pixelColor(0, 0).value() == 255 && ink.pixelColor(ink.width() - 1, ink.height() - 1).value() > 200,
          "the background is white");

    const std::vector<Stroke> square { Line({ { 0, 0 }, { 10, 10 } }), Line({ { 10, 0 }, { 0, 10 } }) };
    const QImage squareInk = RenderMathInk(square);
    Check(squareInk.width() == 447 && squareInk.height() == 447,
          "a square's sides are 447 (" + std::to_string(squareInk.width()) + "x" +
              std::to_string(squareInk.height()) + ")");
    const QImage tall = RenderMathInk(std::vector<Stroke> { Line({ { 0, 0 }, { 0, 50 } }), Line({ { 0, 0 }, { 3, 0 } }) });
    Check(tall.height() == kMathInputSize && tall.width() < tall.height(), "a tall expression spans the input's height");
    const QImage dot = RenderMathInk(std::vector<Stroke> { Line({ { 5, 5 } }) });
    Check(!dot.isNull() && DarkPixels(dot) > 0, "a single point is drawn as a dot");

    const QImage moved = RenderMathInk(Transformed(expression, 3.5f, { 400.0f, -120.0f }));
    // Rounding in the scaled coordinates may shift antialiasing by a level.
    Check(MaxDifference(moved, ink) <= 2, "the page position and zoom do not change what the recognizer sees");
    std::vector<Stroke> styled = expression;
    for (Stroke& stroke : styled) {
        stroke.style.width = 9.0f;
        stroke.style.color = 0xFFFF0000;
        stroke.pressures.assign(stroke.points.size(), 0.2f);
    }
    Check(RenderMathInk(styled) == ink, "pen width, colour and pressure do not change it");

    const std::vector<float> tensor = MathInkTensor(ink);
    Check(tensor.size() == static_cast<std::size_t>(kMathInputSize) * kMathInputSize, "the tensor is 448x448");
    const float white = (1.0f - 0.9545467f) / 0.15394445f;
    Check(std::abs(tensor[0] - white) < 1e-5f, "white normalizes with the training mean and deviation");
    Check(tensor.back() == 0.0f, "the padding below the ink is the mean (0)");
    float darkest = 0.0f;
    for (float v : tensor) {
        darkest = std::min(darkest, v);
    }
    Check(std::abs(darkest - (0.0f - 0.9545467f) / 0.15394445f) < 0.05f, "black normalizes to the darkest value");
}

// --- model ---------------------------------------------------------------------------

// Polylines for a few characters in a 10x10 cell, top-left at (x, 0).
void Glyph(std::vector<Stroke>& out, char c, float x) {
    const auto at = [x](std::vector<Vec2> points) {
        for (Vec2& p : points) {
            p.x += x;
        }
        return Line(std::move(points));
    };
    switch (c) {
    case 'x':
        out.push_back(at({ { 0, 3 }, { 6, 10 } }));
        out.push_back(at({ { 6, 3 }, { 0, 10 } }));
        break;
    case '+':
        out.push_back(at({ { 0, 6 }, { 7, 6 } }));
        out.push_back(at({ { 3.5f, 2.5f }, { 3.5f, 9.5f } }));
        break;
    case '=':
        out.push_back(at({ { 0, 4.5f }, { 7, 4.5f } }));
        out.push_back(at({ { 0, 7.5f }, { 7, 7.5f } }));
        break;
    case '1':
        out.push_back(at({ { 1, 2 }, { 4, 0 }, { 4, 10 } }));
        break;
    case '2':
        out.push_back(at({ { 0, 2.5f }, { 1.5f, 0.5f }, { 4, 0 }, { 6, 1 }, { 6.5f, 3 }, { 5.5f, 5 }, { 0, 10 }, { 7, 10 } }));
        break;
    case 'a':
        out.push_back(at({ { 6, 4.5f }, { 4.5f, 3 }, { 2, 3 }, { 0, 5 }, { 0, 8 }, { 2, 10 }, { 4.5f, 10 }, { 6, 8.5f } }));
        out.push_back(at({ { 6, 3 }, { 6, 10 } }));
        break;
    default:
        break;
    }
}

std::vector<Stroke> Write(const std::string& text) {
    std::vector<Stroke> strokes;
    float x = 0.0f;
    for (const char c : text) {
        Glyph(strokes, c, x);
        x += 11.0f;
    }
    return strokes;
}

std::u16string WithoutSpaces(std::u16string text) {
    std::erase(text, u' ');
    return text;
}

int TestModel() {
    const char* models = std::getenv("CNOTE_MODELS");
    if (models == nullptr || *models == '\0') {
        std::printf("SKIP  CNOTE_MODELS is not set\n");
        return kSkipped;
    }
    const std::filesystem::path dir = std::filesystem::path(models) / "texteller-ncnn";
    if (!std::filesystem::exists(dir / "tokenizer.json")) {
        std::printf("SKIP  %s has no tokenizer.json\n", dir.string().c_str());
        return kSkipped;
    }

    QString error;
    const bool missingFails = MathRecognizer::Load(dir / "missing", &error) == nullptr;
    Check(missingFails && !error.isEmpty(), "a missing model directory is an error: " + error.toStdString());

    // Hugging Face's TexTeller tokenizer, decode(ids, skip_special_tokens=True).
    std::optional<BpeDetokenizer> tokenizer =
        BpeDetokenizer::Load(QString::fromStdU16String((dir / "tokenizer.json").u16string()), &error);
    Check(tokenizer.has_value(), "the model's tokenizer loads");
    if (tokenizer) {
        const auto decode = [&](std::vector<int> ids) { return tokenizer->Decode(ids); };
        CheckText(decode({ 504, 283, 1493, 95, 20, 312, 283, 1493, 95, 20, 388 }),
                  u"\\[( \\overrightarrow{0}, \\overrightarrow{0})\\]", "real tokenizer: vectors");
        CheckText(decode({ 265, 90, 66, 22, 9915, 90, 261, 73, 1171, 2109, 22, 8432, 90, 289, 386, 2109, 22, 270 }),
                  u"\\[v^2={v_{esc}}^2+{v_{\\infty}}^2\\]", "real tokenizer: subscripts");
        CheckText(decode({ 0, 265, 14999, 11500, 2, 270 }), u"\\[\u77d7\u4e00\\]", "real tokenizer: added tokens");
    }

    error.clear();
    const std::unique_ptr<MathRecognizer> recognizer = MathRecognizer::Load(dir, &error);
    Check(recognizer != nullptr, "the model loads (" + error.toStdString() + ")");
    if (!recognizer) {
        return 1;
    }
    Check(!recognizer->Recognize({}).has_value(), "no ink recognizes nothing");
    for (const auto& [text, expected] : std::vector<std::pair<std::string, std::u16string>> {
             { "x+1", u"x+1" },
             { "a=2", u"a=2" },
             { "x+2=1", u"x+2=1" },
         }) {
        const std::optional<std::u16string> latex = recognizer->Recognize(Write(text));
        Check(latex.has_value(), "recognizes \"" + text + "\"");
        if (latex) {
            CheckText(WithoutSpaces(*latex), expected, "\"" + text + "\"");
        }
    }
    std::stop_source stop;
    stop.request_stop();
    Check(!recognizer->Recognize(Write("x+1"), stop.get_token()).has_value(), "a stopped request returns nothing");
    Check(!recognizer->RecognizeTokens(std::vector<float>(10, 0.0f)).has_value(), "a wrongly sized tensor is refused");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "detokenizer") {
        TestDetokenizer();
    } else if (mode == "ink") {
        TestInk();
    } else if (mode == "model") {
        if (TestModel() == kSkipped) {
            return kSkipped;
        }
    } else {
        std::fprintf(stderr, "usage: %s detokenizer|ink|model\n", argv[0]);
        return 2;
    }
    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
