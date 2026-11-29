// PERF-062 clipboard codec and byte-layout contract.
//
// Deterministic (no OS clipboard): the CTSB encoder's exact bytes are pinned,
// the decoder reproduces that fixture, declared record counts cannot reserve
// beyond the bytes that remain, and the BGRA <-> QImage conversions match the
// per-pixel reference on every host and input layout.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QColor>
#include <QGuiApplication>
#include <QImage>

#include "Document.h"
#include "document/SelectionClipboardCodec.h"
#include "document/SelectionClipboardQt.h"

namespace {

using cnote::PageImage;
using cnote::PageLatex;
using cnote::PageText;
using cnote::SelectionClipboardData;
using cnote::Stroke;

int gFailures = 0;

void Check(bool condition, const std::string& message) {
    if (condition) {
        std::printf("ok   %s\n", message.c_str());
    } else {
        std::printf("FAIL %s\n", message.c_str());
        ++gFailures;
    }
}

PageImage MakeImage(std::uint8_t alpha) {
    PageImage image;
    image.x = 5.0f;
    image.y = 6.0f;
    image.width = 30.0f;
    image.height = 20.0f;
    image.rotationDegrees = 15.0f;
    image.pixelWidth = 3;
    image.pixelHeight = 2;
    image.stride = 12;
    std::vector<std::uint8_t> pixels(24U, 0U);
    for (int i = 0; i < 6; ++i) {
        pixels[static_cast<std::size_t>(i) * 4U + 0U] = static_cast<std::uint8_t>(1 + i);   // blue
        pixels[static_cast<std::size_t>(i) * 4U + 1U] = static_cast<std::uint8_t>(11 + i);  // green
        pixels[static_cast<std::size_t>(i) * 4U + 2U] = static_cast<std::uint8_t>(21 + i);  // red
        pixels[static_cast<std::size_t>(i) * 4U + 3U] = alpha;
    }
    image.pixels = cnote::PixelBuffer(std::move(pixels));
    return image;
}

SelectionClipboardData MakeSelection() {
    SelectionClipboardData data;
    Stroke stroke;
    stroke.style.color = 0xFF3366AAU;
    stroke.style.width = 4.5f;
    stroke.style.dotted = true;
    stroke.smoothing = 0.25f;
    stroke.sampling = { 0.4f, 1.25f };
    stroke.points = { { 1.5f, 2.5f }, { -3.25f, 8.0f } };
    stroke.pressures = { 0.25f, 0.75f };
    data.strokes.push_back(stroke);

    PageText text;
    text.id = 42;
    text.x = 10.0f;
    text.y = 20.0f;
    text.width = 180.0f;
    text.fontSize = 18.5f;
    text.rotationDegrees = 17.0f;
    text.color = 0xFF102030U;
    text.alignment = cnote::TextAlignment::Center;
    text.fontFamily = cnote::TextFontFamily::Serif;
    text.bold = true;
    text.italic = true;
    text.underline = true;
    text.content = u"A\U0001F600B\r\n\u03B1";
    text.styleSpans.push_back({ 3U, 1U, { 20.0f, 0xFFFF0000U, cnote::TextFontFamily::Sans, false, false, false } });
    data.texts.push_back(text);

    PageLatex latex;
    latex.id = 7;
    latex.x = 30.0f;
    latex.y = 40.0f;
    latex.fontSize = 22.0f;
    latex.rotationDegrees = -23.0f;
    latex.color = 0xFF00FF00U;
    latex.content = u"\\frac{a}{b}";
    data.latexes.push_back(latex);

    data.images.push_back(MakeImage(255U));
    data.minX = -3.25f;
    data.minY = 2.5f;
    data.maxX = 200.0f;
    data.maxY = 120.0f;
    return data;
}

// Pinned CTSB payload for MakeSelection(): the on-the-wire contract shared with
// the legacy Windows frontend.  Frozen here so encoder compatibility is
// checked by exact bytes rather than by round-tripping the current writer.
constexpr std::uint8_t kPinnedSelectionBytes[] = {
    0x43, 0x54, 0x53, 0x42, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x50, 0xC0, 0x00, 0x00, 0x20, 0x40,
    0x00, 0x00, 0x48, 0x43, 0x00, 0x00, 0xF0, 0x42, 0xAA, 0x66, 0x33, 0xFF,
    0x00, 0x00, 0x90, 0x40, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3E,
    0xCD, 0xCC, 0xCC, 0x3E, 0x00, 0x00, 0xA0, 0x3F, 0x02, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xC0, 0x3F, 0x00, 0x00, 0x20, 0x40, 0x00, 0x00, 0x50, 0xC0,
    0x00, 0x00, 0x00, 0x41, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3E,
    0x00, 0x00, 0x40, 0x3F, 0x00, 0x00, 0x20, 0x41, 0x00, 0x00, 0xA0, 0x41,
    0x00, 0x00, 0x34, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x88, 0x41,
    0x00, 0x00, 0x94, 0x41, 0x30, 0x20, 0x10, 0xFF, 0x01, 0x01, 0x07, 0x00,
    0x07, 0x00, 0x00, 0x00, 0x41, 0x00, 0x3D, 0xD8, 0x00, 0xDE, 0x42, 0x00,
    0x0D, 0x00, 0x0A, 0x00, 0xB1, 0x03, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00,
    0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0xA0, 0x41, 0x00, 0x00,
    0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xA0, 0x40, 0x00, 0x00,
    0xC0, 0x40, 0x00, 0x00, 0xF0, 0x41, 0x00, 0x00, 0xA0, 0x41, 0x00, 0x00,
    0x70, 0x41, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x0C, 0x00,
    0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x01, 0x0B, 0x15, 0xFF, 0x02, 0x0C,
    0x16, 0xFF, 0x03, 0x0D, 0x17, 0xFF, 0x04, 0x0E, 0x18, 0xFF, 0x05, 0x0F,
    0x19, 0xFF, 0x06, 0x10, 0x1A, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xF0, 0x41, 0x00, 0x00, 0x20, 0x42, 0x00, 0x00, 0xB0, 0x41, 0x00, 0x00,
    0xB8, 0xC1, 0x00, 0xFF, 0x00, 0xFF, 0x0B, 0x00, 0x00, 0x00, 0x5C, 0x00,
    0x66, 0x00, 0x72, 0x00, 0x61, 0x00, 0x63, 0x00, 0x7B, 0x00, 0x61, 0x00,
    0x7D, 0x00, 0x7B, 0x00, 0x62, 0x00, 0x7D, 0x00,
};

const std::vector<std::uint8_t>& PinnedSelectionBytes() {
    static const std::vector<std::uint8_t> bytes(
        kPinnedSelectionBytes, kPinnedSelectionBytes + sizeof(kPinnedSelectionBytes));
    return bytes;
}

PageImage MakePaddedImage() {
    PageImage image;
    image.pixelWidth = 5;
    image.pixelHeight = 3;
    image.stride = 24;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(image.stride) * 3U, 0xEEU);
    for (int y = 0; y < image.pixelHeight; ++y) {
        for (int x = 0; x < image.pixelWidth; ++x) {
            std::uint8_t* pixel =
                pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(image.stride)
                + static_cast<std::size_t>(x) * 4U;
            pixel[0] = static_cast<std::uint8_t>(3 + x + y);    // blue
            pixel[1] = static_cast<std::uint8_t>(13 + x * 2);   // green
            pixel[2] = static_cast<std::uint8_t>(23 + y * 3);   // red
            pixel[3] = static_cast<std::uint8_t>(31 + x + y * 5);
        }
    }
    image.pixels = cnote::PixelBuffer(std::move(pixels));
    return image;
}

// The pre-row-copy conversion, written independently: expected ARGB32 pixels
// for the model's top-down straight-alpha BGRA rows.
QImage ReferenceQImage(const PageImage& source) {
    QImage image(source.pixelWidth, source.pixelHeight, QImage::Format_ARGB32);
    if (image.isNull()) {
        return {};
    }
    const int rowBytes = source.pixelWidth * 4;
    const int stride = source.stride > 0 ? source.stride : rowBytes;
    for (int y = 0; y < source.pixelHeight; ++y) {
        const std::uint8_t* sourceRow =
            source.pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride);
        auto* destinationRow = reinterpret_cast<QRgb*>(image.scanLine(y));
        for (int x = 0; x < source.pixelWidth; ++x) {
            const std::uint8_t* pixel = sourceRow + static_cast<std::size_t>(x) * 4U;
            destinationRow[x] = qRgba(pixel[2], pixel[1], pixel[0], pixel[3]);
        }
    }
    return image;
}

bool SameQImage(const QImage& a, const QImage& b) {
    if (a.size() != b.size() || a.format() != b.format()) {
        return false;
    }
    for (int y = 0; y < a.height(); ++y) {
        if (std::memcmp(a.constScanLine(y), b.constScanLine(y),
                static_cast<std::size_t>(a.width()) * 4U) != 0) {
            return false;
        }
    }
    return true;
}

void CheckImageConversionParity() {
    const PageImage padded = MakePaddedImage();
    const QImage fromModel = cnote::clipboard::QImageFromPageImage(padded);
    const QImage reference = ReferenceQImage(padded);
    Check(!fromModel.isNull() && SameQImage(fromModel, reference),
        "BGRA row copy matches the per-pixel ARGB32 reference with padded stride");
    Check(fromModel.bytesPerLine() == fromModel.width() * 4,
        "the converted QImage keeps tightly packed ARGB32 rows");
    Check(fromModel.pixel(0, 0) == qRgba(23, 13, 3, 31), "the first pixel keeps channel order and alpha");
    Check(fromModel.pixel(4, 2) == qRgba(29, 21, 9, 45), "the last pixel keeps channel order and alpha");

    const PageImage tight = cnote::clipboard::PageImageFromQImage(fromModel);
    Check(tight.pixelWidth == padded.pixelWidth && tight.pixelHeight == padded.pixelHeight
            && tight.stride == padded.pixelWidth * 4,
        "the model image is tightly packed regardless of the source layout");
    std::vector<std::uint8_t> expectedTight;
    expectedTight.reserve(tight.pixels.size());
    for (int y = 0; y < padded.pixelHeight; ++y) {
        const std::uint8_t* row = padded.pixels.data()
            + static_cast<std::size_t>(y) * static_cast<std::size_t>(padded.stride);
        expectedTight.insert(expectedTight.end(), row, row + static_cast<std::size_t>(padded.pixelWidth) * 4U);
    }
    Check(tight.pixels == cnote::PixelBuffer(std::move(expectedTight)),
        "QImage -> model row copy matches the per-pixel reference");

    // A QImage whose own rows carry padding must be read by rowBytes, not by a
    // tightly packed assumption.
    const int sourceStride = padded.pixelWidth * 4 + 8;
    std::vector<std::uint8_t> sourceBuffer(
        static_cast<std::size_t>(sourceStride) * static_cast<std::size_t>(padded.pixelHeight), 0xEEU);
    QImage paddedQt(sourceBuffer.data(), padded.pixelWidth, padded.pixelHeight, sourceStride,
        QImage::Format_ARGB32);
    Check(paddedQt.bytesPerLine() == sourceStride, "the source QImage really has padded rows");
    for (int y = 0; y < paddedQt.height(); ++y) {
        auto* row = reinterpret_cast<QRgb*>(paddedQt.scanLine(y));
        for (int x = 0; x < paddedQt.width(); ++x) {
            row[x] = qRgba(100 + x, 50 + y, 10, 200 - x);
        }
    }
    const PageImage fromQt = cnote::clipboard::PageImageFromQImage(paddedQt);
    bool matches = fromQt.pixelWidth == paddedQt.width() && fromQt.pixelHeight == paddedQt.height()
        && fromQt.stride == paddedQt.width() * 4;
    for (int y = 0; matches && y < paddedQt.height(); ++y) {
        for (int x = 0; x < paddedQt.width(); ++x) {
            const QRgb expected = qRgba(100 + x, 50 + y, 10, 200 - x);
            const std::uint8_t* pixel = fromQt.pixels.data()
                + static_cast<std::size_t>(y) * static_cast<std::size_t>(fromQt.stride)
                + static_cast<std::size_t>(x) * 4U;
            matches = pixel[0] == static_cast<std::uint8_t>(qBlue(expected))
                && pixel[1] == static_cast<std::uint8_t>(qGreen(expected))
                && pixel[2] == static_cast<std::uint8_t>(qRed(expected))
                && pixel[3] == static_cast<std::uint8_t>(qAlpha(expected));
        }
    }
    Check(matches, "a padded QImage converts to the same BGRA bytes as per-pixel conversion");

    // Non-ARGB32 sources go through convertToFormat first; the stored bytes must
    // still be the model's straight-alpha BGRA.
    QImage rgb(padded.pixelWidth, padded.pixelHeight, QImage::Format_RGB32);
    rgb.fill(QColor(10, 20, 30));
    const PageImage fromRgb = cnote::clipboard::PageImageFromQImage(rgb);
    const std::uint8_t* rgbPixel = fromRgb.pixels.data();
    Check(fromRgb.pixelWidth == padded.pixelWidth && rgbPixel[0] == 30U && rgbPixel[1] == 20U
            && rgbPixel[2] == 10U && rgbPixel[3] == 255U,
        "an RGB32 source converts to opaque BGRA bytes");

    Check(cnote::clipboard::QImageFromPageImage(PageImage {}).isNull(),
        "an empty model image yields a null QImage");
}

std::vector<std::uint8_t> CraftHeader(std::uint32_t strokeCount, std::uint32_t textCount,
    std::uint32_t imageCount, std::size_t payloadSize) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(payloadSize);
    const char magic[] = { 'C', 'T', 'S', 'B' };
    bytes.insert(bytes.end(), magic, magic + 4);
    const auto appendUint32 = [&bytes](std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
        }
    };
    appendUint32(strokeCount);
    appendUint32(textCount);
    appendUint32(imageCount);
    for (int i = 0; i < 4; ++i) {
        appendUint32(0U);
    }
    bytes.resize(payloadSize, 0U);
    return bytes;
}

void CheckDeclaredCountsAreBounded() {
    // Counts far beyond the records the payload can hold are rejected before
    // the decoder reserves storage for them.
    const std::vector<std::uint8_t> strokes = CraftHeader(100000U, 0U, 0U, 4096U);
    Check(!cnote::DecodeSelectionClipboard(strokes).has_value(),
        "a stroke count beyond the remaining record capacity is rejected");
    const std::vector<std::uint8_t> texts = CraftHeader(0U, 100000U, 0U, 4096U);
    Check(!cnote::DecodeSelectionClipboard(texts).has_value(),
        "a text count beyond the remaining record capacity is rejected");
    const std::vector<std::uint8_t> images = CraftHeader(0U, 0U, 100000U, 4096U);
    Check(!cnote::DecodeSelectionClipboard(images).has_value(),
        "an image count beyond the remaining record capacity is rejected");
    Check(!cnote::DecodeSelectionClipboard(std::vector<std::uint8_t> {}).has_value(),
        "an empty payload is rejected");
}

}  // namespace

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);

    const SelectionClipboardData selection = MakeSelection();
    const std::vector<std::uint8_t> encoded = cnote::EncodeSelectionClipboard(selection);
    Check(encoded.size() == PinnedSelectionBytes().size(),
        "the CTSB payload keeps its pinned size");
    Check(encoded == PinnedSelectionBytes(), "the CTSB payload is byte-identical to the pinned fixture");

    const std::optional<SelectionClipboardData> decoded = cnote::DecodeSelectionClipboard(PinnedSelectionBytes());
    Check(decoded.has_value(), "the pinned CTSB payload decodes");
    if (decoded.has_value()) {
        Check(decoded->strokes.size() == 1U && decoded->texts.size() == 1U
                && decoded->latexes.size() == 1U && decoded->images.size() == 1U,
            "the pinned payload decodes to the fixture's objects");
        Check(decoded->texts[0].content == u"A\U0001F600B\r\n\u03B1",
            "the pinned payload keeps its UTF-16 text");
        Check(decoded->strokes[0].pressures == selection.strokes[0].pressures,
            "the pinned payload keeps its pen pressures");
        Check(cnote::EncodeSelectionClipboard(*decoded) == PinnedSelectionBytes(),
            "decoding the pinned payload re-encodes to identical bytes");
    }

    CheckDeclaredCountsAreBounded();
    CheckImageConversionParity();

    std::printf(gFailures == 0 ? "ALL CLIPBOARD CODEC CHECKS PASSED\n" : "%d CLIPBOARD CODEC CHECK(S) FAILED\n",
        gFailures);
    return gFailures == 0 ? 0 : 1;
}
