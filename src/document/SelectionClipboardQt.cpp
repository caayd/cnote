#include "document/SelectionClipboardQt.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QClipboard>
#include <QGuiApplication>
#include <QMimeData>

namespace cnote::clipboard {

namespace {

// QImage::Format_ARGB32 is a 32-bit 0xAARRGGBB word, so little-endian memory
// holds it as BGRA - exactly the model's byte order.  Big-endian hosts need the
// per-channel swizzle for both conversions.
constexpr bool kNativeArgb32IsBgra = std::endian::native == std::endian::little;

bool HasObjects(const SelectionClipboardData& data) {
    return !data.strokes.empty() || !data.texts.empty() || !data.images.empty() || !data.latexes.empty();
}

// Outcome of scanning the structured flavors: absent (no such format),
// valid (decoded) or invalid (present but unusable, which stops the fallback).
enum class StructuredState {
    Absent,
    Valid,
    Invalid,
};

struct StructuredResult {
    StructuredState state = StructuredState::Absent;
    SelectionClipboardData data {};
};

StructuredResult ReadStructured(const QMimeData& mime) {
    const char* const formats[] = { kSelectionMimeType, kWindowsSelectionMimeType };
    for (const char* const format : formats) {
        const QLatin1String name(format);
        if (!mime.hasFormat(name)) {
            continue;
        }
        const QByteArray bytes = mime.data(name);
        const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.constData());
        const std::optional<SelectionClipboardData> decoded = DecodeSelectionClipboard(
            std::span<const std::uint8_t>(begin, static_cast<std::size_t>(bytes.size())));
        if (!decoded.has_value() || !HasObjects(*decoded)) {
            return { StructuredState::Invalid, {} };
        }
        return { StructuredState::Valid, std::move(*decoded) };
    }
    return {};
}

bool IsSingleImage(const SelectionClipboardData& data) {
    return data.images.size() == 1U && data.strokes.empty() && data.texts.empty() && data.latexes.empty();
}

}  // namespace

bool WriteSelection(const SelectionClipboardData& data) {
    if (!HasObjects(data)) {
        return false;
    }
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (clipboard == nullptr) {
        return false;
    }

    const std::vector<std::uint8_t> encoded = EncodeSelectionClipboard(data);
    const QByteArray bytes(
        reinterpret_cast<const char*>(encoded.data()),
        static_cast<qsizetype>(encoded.size()));

    auto* mime = new QMimeData;
    mime->setData(QLatin1String(kSelectionMimeType), bytes);
#ifdef Q_OS_WIN
    mime->setData(QLatin1String(kWindowsSelectionMimeType), bytes);
#endif
    if (IsSingleImage(data)) {
        const QImage image = QImageFromPageImage(data.images.front());
        if (!image.isNull()) {
            mime->setImageData(image);
        }
    }

    clipboard->setMimeData(mime, QClipboard::Clipboard);
    return true;
}

bool WriteImage(const QImage& image) {
    if (image.isNull()) {
        return false;
    }
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (clipboard == nullptr) {
        return false;
    }
    clipboard->setImage(image, QClipboard::Clipboard);
    return true;
}

bool WritePlainText(const QString& text) {
    if (text.isEmpty()) {
        return false;
    }
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (clipboard == nullptr) {
        return false;
    }
    clipboard->setText(text, QClipboard::Clipboard);
    return true;
}

ClipboardContent Read() {
    ClipboardContent content;
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (clipboard == nullptr) {
        return content;
    }
    const QMimeData* mime = clipboard->mimeData(QClipboard::Clipboard);
    if (mime == nullptr) {
        return content;
    }

    StructuredResult structured = ReadStructured(*mime);
    if (structured.state == StructuredState::Invalid) {
        return content;
    }
    if (structured.state == StructuredState::Valid) {
        content.kind = ClipboardKind::Selection;
        content.selection = std::move(structured.data);
        return content;
    }

    if (mime->hasImage()) {
        QImage image = qvariant_cast<QImage>(mime->imageData());
        if (!image.isNull()) {
            content.kind = ClipboardKind::Image;
            content.image = std::move(image);
            return content;
        }
    }

    if (mime->hasText()) {
        QString text = mime->text();
        if (!text.isEmpty()) {
            content.kind = ClipboardKind::Text;
            content.text = std::move(text);
            return content;
        }
    }

    return content;
}

QImage QImageFromPageImage(const PageImage& source) {
    if (source.pixelWidth <= 0 || source.pixelHeight <= 0 || source.pixels.empty()) {
        return {};
    }
    const std::size_t rowBytes = static_cast<std::size_t>(source.pixelWidth) * 4U;
    const std::size_t stride =
        source.stride > 0 ? static_cast<std::size_t>(source.stride) : rowBytes;
    if (stride < rowBytes) {
        return {};
    }
    const std::size_t required =
        stride * static_cast<std::size_t>(source.pixelHeight - 1) + rowBytes;
    if (source.pixels.size() < required) {
        return {};
    }

    QImage image(source.pixelWidth, source.pixelHeight, QImage::Format_ARGB32);
    if (image.isNull() || image.format() != QImage::Format_ARGB32
        || image.bytesPerLine() < static_cast<qsizetype>(rowBytes)) {
        return {};
    }
    for (int y = 0; y < source.pixelHeight; ++y) {
        const std::uint8_t* sourceRow =
            source.pixels.data() + static_cast<std::size_t>(y) * stride;
        auto* destinationRow = image.scanLine(y);
        if constexpr (kNativeArgb32IsBgra) {
            // ARGB32's in-memory bytes are already the model's BGRA order; copy
            // the row and skip the per-channel swizzle.
            std::memcpy(destinationRow, sourceRow, rowBytes);
        } else {
            auto* pixels = reinterpret_cast<QRgb*>(destinationRow);
            for (int x = 0; x < source.pixelWidth; ++x) {
                const std::uint8_t* pixel = sourceRow + static_cast<std::size_t>(x) * 4U;
                // Stored order is BGRA; QImage::Format_ARGB32 keeps straight alpha.
                pixels[x] = qRgba(pixel[2], pixel[1], pixel[0], pixel[3]);
            }
        }
    }
    return image;
}

PageImage PageImageFromQImage(const QImage& source) {
    PageImage image;
    if (source.isNull()) {
        return image;
    }
    const QImage converted = source.convertToFormat(QImage::Format_ARGB32);
    if (converted.isNull() || converted.format() != QImage::Format_ARGB32) {
        return image;
    }

    const int width = converted.width();
    const int height = converted.height();
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4U;
    if (converted.bytesPerLine() < static_cast<qsizetype>(rowBytes)) {
        return image;
    }
    image.pixelWidth = width;
    image.pixelHeight = height;
    image.stride = static_cast<int>(rowBytes);
    std::vector<std::uint8_t> pixels(rowBytes * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        const auto* sourceRow = converted.constScanLine(y);
        std::uint8_t* destinationRow = pixels.data() + static_cast<std::size_t>(y) * rowBytes;
        if constexpr (kNativeArgb32IsBgra) {
            std::memcpy(destinationRow, sourceRow, rowBytes);
        } else {
            const auto* sourcePixels = reinterpret_cast<const QRgb*>(sourceRow);
            for (int x = 0; x < width; ++x) {
                std::uint8_t* pixel = destinationRow + static_cast<std::size_t>(x) * 4U;
                pixel[0] = static_cast<std::uint8_t>(qBlue(sourcePixels[x]));
                pixel[1] = static_cast<std::uint8_t>(qGreen(sourcePixels[x]));
                pixel[2] = static_cast<std::uint8_t>(qRed(sourcePixels[x]));
                pixel[3] = static_cast<std::uint8_t>(qAlpha(sourcePixels[x]));
            }
        }
    }
    image.pixels = PixelBuffer(std::move(pixels));
    return image;
}

}  // namespace cnote::clipboard
