#pragma once

#include <span>
#include <vector>

#include <QImage>

#include "Document.h"

namespace cnote::recognition {

// The math recognizer's input is one grayscale square of this many pixels.
inline constexpr int kMathInputSize = 448;

// Draws handwritten strokes the way the recognizer reads them, independent of
// how they look on the page: black on white at a fixed width relative to the
// writing, so a heavy pen or a zoomed page reads the same.
//
// The strokes are scaled so their median extent (the larger side of each
// stroke's bounds; the size of a typical character) is 24 units, and drawn
// 1 unit wide with round caps; thinner lines read markedly better than the
// page's pen widths.  The ink's bounds then fill the image as the model was
// trained: the shorter side is 447 pixels unless that would make the longer
// side exceed kMathInputSize, in which case the longer side is kMathInputSize.
// Pressure and pen colour are ignored.
//
// Returns a Format_Grayscale8 image, or a null image when the strokes hold no
// points.
[[nodiscard]] QImage RenderMathInk(std::span<const Stroke> strokes);

// The model tensor for a RenderMathInk image: kMathInputSize x kMathInputSize
// floats, row-major, the image in the top-left corner normalized with the
// training set's mean and deviation, the rest 0 (the mean).
[[nodiscard]] std::vector<float> MathInkTensor(const QImage& ink);

}  // namespace cnote::recognition
