#include "recognition/MathInkInput.h"

#include <QPainter>
#include <QPainterPath>
#include <QPen>

#include <algorithm>
#include <cmath>
#include <limits>

namespace cnote::recognition {
namespace {

constexpr float kCharUnits = 24.0f;    // median stroke extent after scaling
constexpr float kStrokeUnits = 1.0f;   // stroke width in those units
constexpr float kShortSide = 447.0f;   // the model's resize target
constexpr float kImageMean = 0.9545467f;
constexpr float kImageStd = 0.15394445f;

float MedianExtent(std::span<const Stroke> strokes) {
    std::vector<float> extents;
    for (const Stroke& stroke : strokes) {
        if (stroke.points.empty()) {
            continue;
        }
        float minX = std::numeric_limits<float>::max(), minY = minX;
        float maxX = std::numeric_limits<float>::lowest(), maxY = maxX;
        for (const Vec2 p : stroke.points) {
            minX = std::min(minX, p.x);
            minY = std::min(minY, p.y);
            maxX = std::max(maxX, p.x);
            maxY = std::max(maxY, p.y);
        }
        const float extent = std::max(maxX - minX, maxY - minY);
        if (extent > 0.0f) {
            extents.push_back(extent);
        }
    }
    if (extents.empty()) {
        return 1.0f;  // only dots: any scale draws them the same
    }
    const auto middle = extents.begin() + static_cast<std::ptrdiff_t>(extents.size() / 2);
    std::nth_element(extents.begin(), middle, extents.end());
    if (extents.size() % 2 == 1) {
        return *middle;
    }
    return (*middle + *std::max_element(extents.begin(), middle)) / 2.0f;
}

}  // namespace

QImage RenderMathInk(std::span<const Stroke> strokes) {
    const float scale = kCharUnits / MedianExtent(strokes);
    float minX = std::numeric_limits<float>::max(), minY = minX;
    float maxX = std::numeric_limits<float>::lowest(), maxY = maxX;
    for (const Stroke& stroke : strokes) {
        for (const Vec2 p : stroke.points) {
            minX = std::min(minX, p.x * scale);
            minY = std::min(minY, p.y * scale);
            maxX = std::max(maxX, p.x * scale);
            maxY = std::max(maxY, p.y * scale);
        }
    }
    if (minX > maxX) {
        return {};
    }
    // The ink's bounds include the round caps.
    const float half = kStrokeUnits / 2.0f;
    minX -= half;
    minY -= half;
    const float width = maxX + half - minX;
    const float height = maxY + half - minY;
    const float pixelsPerUnit = std::min(kShortSide / std::min(width, height),
                                         static_cast<float>(kMathInputSize) / std::max(width, height));
    const int imageWidth = std::clamp(static_cast<int>(std::lround(width * pixelsPerUnit)), 1, kMathInputSize);
    const int imageHeight = std::clamp(static_cast<int>(std::lround(height * pixelsPerUnit)), 1, kMathInputSize);

    QImage image(imageWidth, imageHeight, QImage::Format_Grayscale8);
    image.fill(Qt::white);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(Qt::black, kStrokeUnits * pixelsPerUnit, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);
    const auto toImage = [&](Vec2 p) {
        return QPointF((p.x * scale - minX) * pixelsPerUnit, (p.y * scale - minY) * pixelsPerUnit);
    };
    for (const Stroke& stroke : strokes) {
        if (stroke.points.size() == 1) {
            painter.drawPoint(toImage(stroke.points.front()));
            continue;
        }
        QPainterPath path;
        for (std::size_t i = 0; i < stroke.points.size(); ++i) {
            if (i == 0) {
                path.moveTo(toImage(stroke.points[i]));
            } else {
                path.lineTo(toImage(stroke.points[i]));
            }
        }
        painter.drawPath(path);
    }
    painter.end();
    return image;
}

std::vector<float> MathInkTensor(const QImage& ink) {
    std::vector<float> tensor(static_cast<std::size_t>(kMathInputSize) * kMathInputSize, 0.0f);
    const QImage gray = ink.format() == QImage::Format_Grayscale8 ? ink : ink.convertToFormat(QImage::Format_Grayscale8);
    const int rows = std::min(gray.height(), kMathInputSize);
    const int columns = std::min(gray.width(), kMathInputSize);
    for (int y = 0; y < rows; ++y) {
        const uchar* line = gray.constScanLine(y);
        float* out = tensor.data() + static_cast<std::size_t>(y) * kMathInputSize;
        for (int x = 0; x < columns; ++x) {
            out[x] = (static_cast<float>(line[x]) / 255.0f - kImageMean) / kImageStd;
        }
    }
    return tensor;
}

}  // namespace cnote::recognition
