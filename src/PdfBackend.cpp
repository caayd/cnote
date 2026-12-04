#include "PdfBackend.h"

#include <array>
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <mutex>
#include <thread>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include <QSaveFile>

#include "PdfOverlay.h"
#include "Unicode.h"
#include "selection/InkOutline.h"
#include "selection/StrokeSmoothing.h"
#include "render/PageRecolor.h"

#include "fpdf_attachment.h"
#include "fpdf_edit.h"
#include "fpdf_ppo.h"
#include "fpdf_save.h"
#include "fpdf_text.h"
#include "fpdfview.h"

namespace cnote {

namespace {

constexpr float kStrokeRenderWidthDivisor = 2.15f;
constexpr char16_t kEmbeddedCnoteAttachmentName[] = u"cnote-edit-data.cnote";

// PDFium wide strings are UTF-16 code units; build a null-terminated
// FPDF_WCHAR buffer explicitly rather than reinterpreting wchar_t.
std::vector<FPDF_WCHAR> PdfWideString(std::u16string_view value) {
    std::vector<FPDF_WCHAR> buffer;
    buffer.reserve(value.size() + 1U);
    for (char16_t unit : value) {
        buffer.push_back(static_cast<FPDF_WCHAR>(unit));
    }
    buffer.push_back(0);
    return buffer;
}

std::optional<std::u16string> AttachmentName(FPDF_ATTACHMENT attachment) {
    const unsigned long byteLength = FPDFAttachment_GetName(attachment, nullptr, 0);
    if (byteLength < sizeof(FPDF_WCHAR) || byteLength % sizeof(FPDF_WCHAR) != 0) {
        return std::nullopt;
    }

    std::vector<FPDF_WCHAR> buffer(byteLength / sizeof(FPDF_WCHAR));
    const unsigned long copiedLength = FPDFAttachment_GetName(attachment, buffer.data(), byteLength);
    if (copiedLength != byteLength || buffer.empty()) {
        return std::nullopt;
    }

    const std::size_t charCount = buffer.back() == 0 ? buffer.size() - 1U : buffer.size();
    std::u16string name;
    name.reserve(charCount);
    for (std::size_t index = 0; index < charCount; ++index) {
        name.push_back(static_cast<char16_t>(buffer[index]));
    }
    return name;
}

std::optional<std::vector<std::uint8_t>> AttachmentFileBytes(FPDF_ATTACHMENT attachment) {
    unsigned long byteLength = 0;
    if (FPDFAttachment_GetFile(attachment, nullptr, 0, &byteLength) == 0 || byteLength == 0) {
        return std::nullopt;
    }

    std::vector<std::uint8_t> bytes(byteLength);
    unsigned long copiedLength = 0;
    if (FPDFAttachment_GetFile(attachment, bytes.data(), byteLength, &copiedLength) == 0
        || copiedLength != byteLength) {
        return std::nullopt;
    }
    return bytes;
}

bool AppendEmbeddedCnoteProject(
    FPDF_DOCUMENT documentHandle,
    std::span<const std::uint8_t> projectBytes) {
    // PDFium only supports attachment contents smaller than INT_MAX bytes;
    // reject earlier instead of handing it a length it cannot write.
    if (documentHandle == nullptr || projectBytes.empty()
        || projectBytes.size() >= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    const std::vector<FPDF_WCHAR> attachmentName = PdfWideString(kEmbeddedCnoteAttachmentName);
    FPDF_ATTACHMENT attachment = FPDFDoc_AddAttachment(documentHandle, attachmentName.data());
    if (attachment == nullptr) {
        return false;
    }

    return FPDFAttachment_SetFile(
        attachment,
        documentHandle,
        projectBytes.data(),
        static_cast<unsigned long>(projectBytes.size())) != 0;
}

// Hard ceiling for one PDFium bitmap: the screen path keeps its page rasters
// far below this, but export and stored-raster paths must still never hand
// PDFium/QImage a dimension that overflows or cannot exist.
constexpr int kMaxPdfBitmapDimension = 16384;

// Rounds a page size at a raster scale, or 0 when the resulting bitmap must not
// be allocated (non-finite, non-positive, past the hard ceiling, or out of the
// int range - casting a huge double to int is undefined).
int CheckedPdfPixelSize(float pageSize, float renderScale) {
    const double value = static_cast<double>(pageSize) * static_cast<double>(renderScale);
    if (!std::isfinite(value) || value < 1.0 || value > kMaxPdfBitmapDimension) {
        return 0;
    }
    return static_cast<int>(std::lround(value));
}

// An image covering at least this share of the page is the page itself (a
// scan), so dark pages recolour it like vector content.
constexpr double kPageSizedImageShare = 0.7;
// Form XObjects nest; deeper nesting than this is not searched for images.
constexpr int kMaxFormDepth = 4;

FS_MATRIX Concat(const FS_MATRIX& inner, const FS_MATRIX& outer) {
    return FS_MATRIX {
        (inner.a * outer.a) + (inner.b * outer.c),
        (inner.a * outer.b) + (inner.b * outer.d),
        (inner.c * outer.a) + (inner.d * outer.c),
        (inner.c * outer.b) + (inner.d * outer.d),
        (inner.e * outer.a) + (inner.f * outer.c) + outer.e,
        (inner.e * outer.b) + (inner.f * outer.d) + outer.f,
    };
}

// Page-space bounds (left, bottom, right, top) of every colour image object,
// descending into form XObjects.  1-bit images are scanned text or stencil
// masks: ink, so they are recoloured with the rest.
void CollectImageBounds(FPDF_PAGE pageHandle, FPDF_PAGEOBJECT object, const FS_MATRIX& toPage, int depth,
    std::vector<std::array<float, 4>>& bounds) {
    const int type = FPDFPageObj_GetType(object);
    if (type == FPDF_PAGEOBJ_FORM) {
        if (depth >= kMaxFormDepth) {
            return;
        }
        FS_MATRIX formMatrix {};
        if (FPDFPageObj_GetMatrix(object, &formMatrix) == 0) {
            return;
        }
        const FS_MATRIX childToPage = Concat(formMatrix, toPage);
        const int count = FPDFFormObj_CountObjects(object);
        for (int index = 0; index < count; ++index) {
            if (FPDF_PAGEOBJECT child = FPDFFormObj_GetObject(object, static_cast<unsigned long>(index));
                child != nullptr) {
                CollectImageBounds(pageHandle, child, childToPage, depth + 1, bounds);
            }
        }
        return;
    }
    if (type != FPDF_PAGEOBJ_IMAGE) {
        return;
    }
    FPDF_IMAGEOBJ_METADATA metadata {};
    if (FPDFImageObj_GetImageMetadata(object, pageHandle, &metadata) == 0 || metadata.bits_per_pixel <= 1U) {
        return;
    }
    float left = 0.0f;
    float bottom = 0.0f;
    float right = 0.0f;
    float top = 0.0f;
    if (FPDFPageObj_GetBounds(object, &left, &bottom, &right, &top) == 0) {
        return;
    }
    float minX = std::numeric_limits<float>::max();
    float minY = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxY = std::numeric_limits<float>::lowest();
    for (const auto& [x, y] : { std::pair { left, bottom }, std::pair { right, bottom },
             std::pair { right, top }, std::pair { left, top } }) {
        const float pageX = (x * toPage.a) + (y * toPage.c) + toPage.e;
        const float pageY = (x * toPage.b) + (y * toPage.d) + toPage.f;
        minX = std::min(minX, pageX);
        minY = std::min(minY, pageY);
        maxX = std::max(maxX, pageX);
        maxY = std::max(maxY, pageY);
    }
    bounds.push_back({ minX, minY, maxX, maxY });
}

// Device-pixel rects (in the bitmap the page is drawn into at
// drawX/drawY/drawWidth/drawHeight) of the page's colour images, which dark
// pages keep as they are.  A page-sized image is a scan and is not kept.
std::vector<render::RecolorKeepRect> ImageKeepRects(FPDF_PAGE pageHandle,
    int bitmapWidth, int bitmapHeight, int drawX, int drawY, int drawWidth, int drawHeight) {
    std::vector<std::array<float, 4>> bounds;
    constexpr FS_MATRIX kIdentity { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
    const int count = FPDFPage_CountObjects(pageHandle);
    for (int index = 0; index < count; ++index) {
        if (FPDF_PAGEOBJECT object = FPDFPage_GetObject(pageHandle, index); object != nullptr) {
            CollectImageBounds(pageHandle, object, kIdentity, 0, bounds);
        }
    }

    std::vector<render::RecolorKeepRect> rects;
    const double pageArea = static_cast<double>(drawWidth) * static_cast<double>(drawHeight);
    for (const auto& [left, bottom, right, top] : bounds) {
        int minX = std::numeric_limits<int>::max();
        int minY = std::numeric_limits<int>::max();
        int maxX = std::numeric_limits<int>::lowest();
        int maxY = std::numeric_limits<int>::lowest();
        for (const auto& [x, y] : { std::pair { left, bottom }, std::pair { right, top } }) {
            int deviceX = 0;
            int deviceY = 0;
            if (FPDF_PageToDevice(pageHandle, drawX, drawY, drawWidth, drawHeight, 0,
                    static_cast<double>(x), static_cast<double>(y), &deviceX, &deviceY) == 0) {
                continue;
            }
            minX = std::min(minX, deviceX);
            minY = std::min(minY, deviceY);
            maxX = std::max(maxX, deviceX);
            maxY = std::max(maxY, deviceY);
        }
        if (minX > maxX || minY > maxY) {
            continue;
        }
        const double area = static_cast<double>(maxX - minX) * static_cast<double>(maxY - minY);
        if (area >= pageArea * kPageSizedImageShare) {
            continue;
        }
        // Exact (rounded) bounds: trimming them would recolour the image's
        // own edge pixels into a bright or dark outline.
        const render::RecolorKeepRect rect { std::max(0, minX), std::max(0, minY),
            std::min(bitmapWidth, maxX), std::min(bitmapHeight, maxY) };
        if (rect.left < rect.right && rect.top < rect.bottom) {
            rects.push_back(rect);
        }
    }
    return rects;
}

// Renders one page bitmap straight into the raster's own pixel buffer. Passing
// that buffer to FPDFBitmap_CreateEx means PDFium writes the final pixels
// exactly once: the caller gets owned BGRA bytes instead of a PDFium bitmap
// copied through an intermediate vector.  With `recolor` the pixels are then
// recoloured in place, around the page's colour images.
std::optional<RasterImage> RenderPageIntoOwnedRaster(FPDF_PAGE pageHandle,
    int bitmapWidth, int bitmapHeight, float renderScale,
    int drawX, int drawY, int drawWidth, int drawHeight, const render::PageRecolor* recolor) {
    if (pageHandle == nullptr || bitmapWidth <= 0 || bitmapHeight <= 0 || renderScale <= 0.0f) {
        return std::nullopt;
    }

    const int stride = bitmapWidth * 4;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(stride) * static_cast<std::size_t>(bitmapHeight));
    FPDF_BITMAP bitmap = FPDFBitmap_CreateEx(
        bitmapWidth, bitmapHeight, FPDFBitmap_BGRA, pixels.data(), stride);
    if (bitmap == nullptr) {
        return std::nullopt;
    }

    FPDFBitmap_FillRect(bitmap, 0, 0, bitmapWidth, bitmapHeight, 0xFFFFFFFF);
    FPDF_RenderPageBitmap(bitmap, pageHandle, drawX, drawY, drawWidth, drawHeight, 0, FPDF_ANNOT);

    RasterImage raster {};
    raster.width = bitmapWidth;
    raster.height = bitmapHeight;
    raster.stride = FPDFBitmap_GetStride(bitmap);
    raster.scale = renderScale;
    FPDFBitmap_Destroy(bitmap);
    if (recolor != nullptr) {
        const std::vector<render::RecolorKeepRect> keep =
            ImageKeepRects(pageHandle, bitmapWidth, bitmapHeight, drawX, drawY, drawWidth, drawHeight);
        recolor->Apply(pixels.data(), bitmapWidth, bitmapHeight, raster.stride, keep);
    }
    raster.pixels = PixelBuffer(std::move(pixels));
    return raster;
}

std::optional<RasterImage> RenderPageBitmap(FPDF_PAGE pageHandle, float renderScale,
    const render::PageRecolor* recolor = nullptr) {
    if (pageHandle == nullptr || renderScale <= 0.0f) {
        return std::nullopt;
    }

    const float pageWidth = std::max(1.0f, FPDF_GetPageWidthF(pageHandle));
    const float pageHeight = std::max(1.0f, FPDF_GetPageHeightF(pageHandle));
    const int bitmapWidth = CheckedPdfPixelSize(pageWidth, renderScale);
    const int bitmapHeight = CheckedPdfPixelSize(pageHeight, renderScale);
    if (bitmapWidth == 0 || bitmapHeight == 0) {
        return std::nullopt;
    }

    return RenderPageIntoOwnedRaster(
        pageHandle, bitmapWidth, bitmapHeight, renderScale, 0, 0, bitmapWidth, bitmapHeight, recolor);
}
float ToPdfY(float pageHeight, float pageY) {
    return pageHeight - pageY;
}

// Pressure ink as one nonzero-filled path of its outline pieces (see
// selection/InkOutline.h), in page units.
bool AppendVectorInk(FPDF_PAGE pageHandle, const Page& page, const Stroke& stroke, const InkPath& ink) {
    constexpr float kPdfInkTolerance = 0.02f;
    InkOutline outline;
    AppendInkOutline(outline,
        BuildInkCenterline(ink, 1.0f,
            [&stroke](float pressure) {
                return std::max(0.6f, stroke.style.width / kStrokeRenderWidthDivisor * InkWidthFactor(pressure));
            },
            kPdfInkTolerance),
        kPdfInkTolerance);
    if (outline.polygonEnds.empty()) {
        return true;
    }

    const Vec2 first = outline.vertices.front();
    FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(first.x, ToPdfY(page.height, first.y));
    if (path == nullptr) {
        return false;
    }
    bool ok = true;
    std::uint32_t begin = 0;
    for (const std::uint32_t end : outline.polygonEnds) {
        if (begin != 0U) {
            ok = ok && FPDFPath_MoveTo(path, outline.vertices[begin].x, ToPdfY(page.height, outline.vertices[begin].y)) != 0;
        }
        for (std::uint32_t index = begin + 1U; ok && index < end; ++index) {
            ok = FPDFPath_LineTo(path, outline.vertices[index].x, ToPdfY(page.height, outline.vertices[index].y)) != 0;
        }
        ok = ok && FPDFPath_Close(path) != 0;
        begin = end;
    }

    const auto alpha = static_cast<unsigned int>((stroke.style.color >> 24U) & 0xFFU);
    const auto red = static_cast<unsigned int>((stroke.style.color >> 16U) & 0xFFU);
    const auto green = static_cast<unsigned int>((stroke.style.color >> 8U) & 0xFFU);
    const auto blue = static_cast<unsigned int>(stroke.style.color & 0xFFU);
    ok = ok
        && FPDFPageObj_SetFillColor(path, red, green, blue, alpha) != 0
        && FPDFPath_SetDrawMode(path, FPDF_FILLMODE_WINDING, 0) != 0;
    if (!ok) {
        FPDFPageObj_Destroy(path);
        return false;
    }
    FPDFPage_InsertObject(pageHandle, path);
    return true;
}

bool AppendVectorStroke(FPDF_PAGE pageHandle, const Page& page, const Stroke& stroke, float strokeSmoothing, float dashLength, float dashGap) {
    if (stroke.points.empty()) {
        return true;
    }

    const std::shared_ptr<const InkPath> ink = CachedStrokeRenderPath(stroke, strokeSmoothing, true);
    if (StrokeHasPressure(stroke)) {
        return AppendVectorInk(pageHandle, page, stroke, *ink);
    }
    const std::vector<Vec2>& smoothedPoints = ink->points;
    if (smoothedPoints.empty()) {
        return true;
    }

    const Vec2 firstPoint = smoothedPoints.front();
    FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(firstPoint.x, ToPdfY(page.height, firstPoint.y));
    if (path == nullptr) {
        return false;
    }

    bool ok = true;
    if (smoothedPoints.size() == 1U) {
        // A one-point stroke is a round dot: a 0.01-unit segment under a round
        // cap, the same shape the renderer fills as a disc.
        ok = FPDFPath_LineTo(path, firstPoint.x + 0.01f, ToPdfY(page.height, firstPoint.y)) != 0;
    } else if (smoothedPoints.size() == 2U) {
        ok = FPDFPath_LineTo(
            path,
            smoothedPoints[1].x,
            ToPdfY(page.height, smoothedPoints[1].y)) != 0;
    } else {
        // More than two points: the same midpoint-spline curve the page
        // renderer draws.  Each quadratic converts exactly to a
        // cubic whose control points sit two thirds of the way from each end
        // towards the quadratic's control.
        constexpr float kTwoThirds = 2.0f / 3.0f;
        ForEachStrokeCurveSegment(smoothedPoints, [&](const StrokeCurveSegment& segment) {
            if (!ok) {
                return;
            }
            if (!segment.quadratic) {
                ok = FPDFPath_LineTo(
                    path, segment.end.x, ToPdfY(page.height, segment.end.y)) != 0;
                return;
            }
            const float control1X = segment.start.x + (segment.control.x - segment.start.x) * kTwoThirds;
            const float control1Y = segment.start.y + (segment.control.y - segment.start.y) * kTwoThirds;
            const float control2X = segment.end.x + (segment.control.x - segment.end.x) * kTwoThirds;
            const float control2Y = segment.end.y + (segment.control.y - segment.end.y) * kTwoThirds;
            ok = FPDFPath_BezierTo(
                path,
                control1X, ToPdfY(page.height, control1Y),
                control2X, ToPdfY(page.height, control2Y),
                segment.end.x, ToPdfY(page.height, segment.end.y)) != 0;
        });
    }

    const auto alpha = static_cast<unsigned int>((stroke.style.color >> 24U) & 0xFFU);
    const auto red = static_cast<unsigned int>((stroke.style.color >> 16U) & 0xFFU);
    const auto green = static_cast<unsigned int>((stroke.style.color >> 8U) & 0xFFU);
    const auto blue = static_cast<unsigned int>(stroke.style.color & 0xFFU);
    const float pdfStrokeWidth = std::max(0.6f, stroke.style.width / kStrokeRenderWidthDivisor);

    ok = ok
        && FPDFPageObj_SetStrokeColor(path, red, green, blue, alpha) != 0
        && FPDFPageObj_SetStrokeWidth(path, pdfStrokeWidth) != 0
        && FPDFPageObj_SetLineJoin(path, FPDF_LINEJOIN_ROUND) != 0
        && FPDFPageObj_SetLineCap(path, FPDF_LINECAP_ROUND) != 0
        && FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1) != 0;
    if (ok && stroke.style.dotted) {
        const float dashArray[] {
            std::max(0.01f, pdfStrokeWidth * std::max(0.5f, dashLength)),
            std::max(0.01f, pdfStrokeWidth * std::max(0.5f, dashGap)),
        };
        ok = FPDFPageObj_SetDashArray(path, dashArray, 2, 0.0f) != 0;
    }
    if (!ok) {
        return false;
    }

    FPDFPage_InsertObject(pageHandle, path);
    return true;
}

bool AppendBitmapObject(
    FPDF_DOCUMENT documentHandle,
    FPDF_PAGE pageHandle,
    int pixelWidth,
    int pixelHeight,
    int stride,
    const std::uint8_t* pixels,
    double a,
    double b,
    double c,
    double d,
    double e,
    double f,
    bool opaque,
    std::vector<FPDF_BITMAP>& ownedBitmaps) {
    if (documentHandle == nullptr || pageHandle == nullptr || pixels == nullptr
        || pixelWidth <= 0 || pixelHeight <= 0 || stride <= 0) {
        return false;
    }

    // PDFium only reads an external BGRA buffer it is handed for an image
    // object; the API just lacks a const overload. BGRx is the same byte
    // layout with the alpha byte ignored, and PDFium then skips cloning a
    // full-image alpha mask for opaque rasters.
    FPDF_BITMAP bitmapHandle = FPDFBitmap_CreateEx(
        pixelWidth,
        pixelHeight,
        opaque ? FPDFBitmap_BGRx : FPDFBitmap_BGRA,
        const_cast<std::uint8_t*>(pixels),
        stride);
    if (bitmapHandle == nullptr) {
        return false;
    }

    FPDF_PAGEOBJECT imageObject = FPDFPageObj_NewImageObj(documentHandle);
    if (imageObject == nullptr) {
        FPDFBitmap_Destroy(bitmapHandle);
        return false;
    }

    const bool ok = FPDFImageObj_SetBitmap(nullptr, 0, imageObject, bitmapHandle) != 0
        && FPDFImageObj_SetMatrix(imageObject, a, b, c, d, e, f) != 0;
    if (!ok) {
        FPDFPageObj_Destroy(imageObject);
        FPDFBitmap_Destroy(bitmapHandle);
        return false;
    }

    ownedBitmaps.push_back(bitmapHandle);
    FPDFPage_InsertObject(pageHandle, imageObject);
    return true;
}

// Places a raster over its page rectangle. PDF image space has v = 0 at the
// image's bottom row, so the matrix' y scale is positive and f is the page
// height of the rectangle's bottom edge.
bool AppendRasterObject(
    FPDF_DOCUMENT documentHandle,
    FPDF_PAGE pageHandle,
    const Page& page,
    const PlacedRaster& placed,
    std::vector<FPDF_BITMAP>& ownedBitmaps) {
    const double height = static_cast<double>(placed.bottom) - static_cast<double>(placed.top);
    if (height <= 0.0) {
        return true;
    }
    return AppendBitmapObject(
        documentHandle,
        pageHandle,
        placed.image.width,
        placed.image.height,
        placed.image.stride,
        placed.image.pixels.data(),
        static_cast<double>(placed.right) - static_cast<double>(placed.left),
        0.0,
        0.0,
        height,
        placed.left,
        static_cast<double>(page.height) - static_cast<double>(placed.bottom),
        placed.opaque,
        ownedBitmaps);
}

bool AppendPageImageObject(
    FPDF_DOCUMENT documentHandle,
    FPDF_PAGE pageHandle,
    const Page& page,
    const PageImage& image,
    std::vector<FPDF_BITMAP>& ownedBitmaps) {
    if (image.pixels.empty() || image.pixelWidth <= 0 || image.pixelHeight <= 0 || image.stride <= 0) {
        return true;
    }

    const double rotationRadians = -static_cast<double>(image.rotationDegrees) * std::numbers::pi / 180.0;
    const double cosine = std::cos(rotationRadians);
    const double sine = std::sin(rotationRadians);
    const double width = static_cast<double>(image.width);
    const double height = static_cast<double>(image.height);
    const double centerX = static_cast<double>(image.x) + (width * 0.5);
    const double centerY = static_cast<double>(page.height) - static_cast<double>(image.y) - (height * 0.5);
    const double a = cosine * width;
    const double b = sine * width;
    const double c = -sine * height;
    const double d = cosine * height;
    const double e = centerX - ((a + c) * 0.5);
    const double f = centerY - ((b + d) * 0.5);

    return AppendBitmapObject(
        documentHandle,
        pageHandle,
        image.pixelWidth,
        image.pixelHeight,
        image.stride,
        image.pixels.data(),
        a,
        b,
        c,
        d,
        e,
        f,
        false,
        ownedBitmaps);
}

struct PdfFileWriter {
    FPDF_FILEWRITE writer {};
    QSaveFile* file = nullptr;

    static int WriteBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
        auto* fileWriter = reinterpret_cast<PdfFileWriter*>(self);
        const qint64 expected = static_cast<qint64>(size);
        return fileWriter->file->write(static_cast<const char*>(data), expected) == expected ? 1 : 0;
    }
};

// Owns one export page and the bitmaps that back the image objects inserted
// into it, releasing both at the end of the page instead of at the end of the
// document.
//
// Lifetime contract (PDFium 148 sources):
//   * FPDFImageObj_SetBitmap -> CPDF_ImageObject::SetImage ->
//     CPDF_Image::SetImage copies the whole bitmap into a document-owned
//     CPDF_Stream (and clones the alpha mask into its own stream), then drops
//     its local CFX_DIBitmap reference. The public header does not document
//     that lifetime, so the buffers are kept until the page's
//     FPDFPage_GenerateContent, the last call that reads page objects
//     (CPDF_PageContentGenerator::ProcessImage reads CPDF_Image::GetStream()).
//   * FPDF_ClosePage drops the last reference to the CPDF_Page view; page
//     dictionaries and content streams stay in the CPDF_Document, which
//     FPDF_SaveAsCopy writes through CPDF_Creator. Closing before the save is
//     therefore safe and frees each page's parsed objects and image caches.
struct ExportPageScope {
    FPDF_PAGE page = nullptr;
    std::vector<FPDF_BITMAP> bitmaps;

    ExportPageScope() = default;
    ExportPageScope(const ExportPageScope&) = delete;
    ExportPageScope& operator=(const ExportPageScope&) = delete;

    ~ExportPageScope() {
        for (FPDF_BITMAP bitmap : bitmaps) {
            FPDFBitmap_Destroy(bitmap);
        }
        if (page != nullptr) {
            FPDF_ClosePage(page);
        }
    }
};

// Turns each char's loose box (stored in its highlight fields) into its
// selection highlight cell.  Consecutive chars whose boxes share a line and
// sit closer than a line height form one run: every cell in it takes the
// run's full height, neighbours meet at the middle of the gap between their
// glyphs, and the run's ends get a little padding.  A selected range then
// paints as one even band per line.  Chars without a loose box keep an empty
// cell; the neighbours' cells cover their gap.
void LayOutHighlightCells(std::vector<PdfTextCharBox>& boxes, float pageWidth, float pageHeight) {
    constexpr float kEndPaddingPerHeight = 0.15f;
    const auto hasCell = [](const PdfTextCharBox& box) {
        return box.highlightRight > box.highlightLeft && box.highlightBottom > box.highlightTop;
    };
    std::vector<std::size_t> run;
    std::size_t index = 0;
    while (index < boxes.size()) {
        run.clear();
        float top = 0.0f;
        float bottom = 0.0f;
        for (; index < boxes.size(); ++index) {
            PdfTextCharBox& box = boxes[index];
            if (!hasCell(box)) {
                box.highlightLeft = box.highlightTop = box.highlightRight = box.highlightBottom = 0.0f;
                continue;
            }
            if (!run.empty()) {
                const PdfTextCharBox& previous = boxes[run.back()];
                const float height = bottom - top;
                const float overlap = std::min(bottom, box.highlightBottom) - std::max(top, box.highlightTop);
                const float shorter = std::min(height, box.highlightBottom - box.highlightTop);
                if (overlap < shorter * 0.5f || box.highlightLeft < previous.highlightLeft
                    || box.highlightLeft - previous.highlightRight > height) {
                    break;
                }
            }
            top = run.empty() ? box.highlightTop : std::min(top, box.highlightTop);
            bottom = run.empty() ? box.highlightBottom : std::max(bottom, box.highlightBottom);
            run.push_back(index);
        }
        const float padding = kEndPaddingPerHeight * (bottom - top);
        float cellLeft = run.empty() ? 0.0f : std::max(0.0f, boxes[run.front()].highlightLeft - padding);
        for (std::size_t member = 0; member < run.size(); ++member) {
            PdfTextCharBox& box = boxes[run[member]];
            const float cellRight = member + 1U < run.size()
                ? (box.highlightRight + boxes[run[member + 1U]].highlightLeft) * 0.5f
                : std::min(pageWidth, box.highlightRight + padding);
            box.highlightLeft = cellLeft;
            box.highlightRight = std::max(cellLeft, cellRight);
            box.highlightTop = std::max(0.0f, top);
            box.highlightBottom = std::min(pageHeight, bottom);
            cellLeft = box.highlightRight;
        }
    }
}

}  // namespace

namespace {

// One open PDFium document per PDF source byte buffer. PDFium keeps parsing
// from the caller's memory, so the entry holds a strong reference to those
// bytes: the buffer is guaranteed to outlive the handle, and it is only
// released after the handle has been closed. An entry is dropped as soon as
// the cache is its only owner (every Acquire, the explicit release hook, and
// shutdown check that), so a closed document's parsed memory does not linger.
// Reacquiring by a different shared_ptr to the same buffer (the controller and
// Document share one) reuses the handle; the stored address is the live
// vector's, and a strong reference means the allocator cannot reuse it.
//
// PDFium itself is not thread-safe: every PdfiumBackend entry point holds
// PdfiumMutex() for its whole use of the library, including this cache, so the
// canvas' render worker and the GUI thread take turns.  The cache is an LRU of
// a few documents, because holding every PDF a session ever opened would
// retain parsed page trees and font caches.
class PdfDocumentCache {
public:
    static constexpr std::size_t kMaxCachedDocuments = 8;

    [[nodiscard]] FPDF_DOCUMENT Acquire(const std::shared_ptr<std::vector<std::uint8_t>>& pdfBytes) {
        if (!pdfBytes) {
            return nullptr;
        }
        SweepUnreferenced();
        const std::vector<std::uint8_t>* address = pdfBytes.get();
        for (auto entry = entries_.begin(); entry != entries_.end(); ++entry) {
            if (entry->address != address) {
                continue;
            }
            // Same live buffer object: a hit. Keep it MRU without touching the
            // handle.
            entries_.splice(entries_.end(), entries_, entry);
            return entries_.back().handle;
        }

        if (pdfBytes->empty()) {
            return nullptr;
        }
        ++loadCount_;
        FPDF_DOCUMENT handle = FPDF_LoadMemDocument64(pdfBytes->data(), pdfBytes->size(), nullptr);
        entries_.push_back(CachedDocument {
            std::shared_ptr<const std::vector<std::uint8_t>>(pdfBytes),
            address,
            handle,
        });
        while (entries_.size() > kMaxCachedDocuments) {
            // Close before the entry's reference to the bytes is released.
            Close(entries_.front());
            entries_.pop_front();
        }
        return handle;
    }

    [[nodiscard]] std::size_t LoadCount() const noexcept { return loadCount_; }
    [[nodiscard]] std::size_t CloseCount() const noexcept { return closeCount_; }
    [[nodiscard]] std::size_t EntryCount() const noexcept { return entries_.size(); }

    void Start() {
        // The library was initialized for the first time; nothing can be open.
        entries_.clear();
        loadCount_ = 0;
        closeCount_ = 0;
    }

    // Closes every open document. Must run before FPDF_DestroyLibrary.
    void Shutdown() {
        for (CachedDocument& entry : entries_) {
            Close(entry);
        }
        entries_.clear();
    }

    // Drops every entry whose bytes no Document references any more. Callers
    // must have released their own references first.
    void ReleaseUnreferenced() {
        SweepUnreferenced();
    }

private:
    struct CachedDocument {
        // Strong: the buffer outlives the handle. Only the cache holding it is
        // what makes the entry collectable.
        std::shared_ptr<const std::vector<std::uint8_t>> bytes;
        const std::vector<std::uint8_t>* address = nullptr;
        // Null records a failed open, so a broken source is not reparsed per
        // render or pointer probe. It expires with the buffer like a success.
        FPDF_DOCUMENT handle = nullptr;
    };

    void Close(CachedDocument& entry) {
        if (entry.handle != nullptr) {
            FPDF_CloseDocument(entry.handle);
            entry.handle = nullptr;
            ++closeCount_;
        }
    }

    // Closes and removes entries only the cache still references, then lets the
    // entry's shared_ptr release the bytes. Close always runs first.
    void SweepUnreferenced() {
        for (auto entry = entries_.begin(); entry != entries_.end();) {
            if (entry->bytes.use_count() == 1) {
                Close(*entry);
                entry = entries_.erase(entry);
            } else {
                ++entry;
            }
        }
    }

    std::list<CachedDocument> entries_;
    std::size_t loadCount_ = 0;
    std::size_t closeCount_ = 0;
};

PdfDocumentCache& PdfDocuments() {
    static PdfDocumentCache cache;
    return cache;
}

// Serializes every use of PDFium (see PdfDocumentCache).  Recursive because
// entry points such as ExportPdf reach others while holding it.
std::recursive_mutex& PdfiumMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

}  // namespace

RasterImage CreateBlankRaster(float pageWidth, float pageHeight, float renderScale) {
    const int bitmapWidth = CheckedPdfPixelSize(std::max(1.0f, pageWidth), renderScale);
    const int bitmapHeight = CheckedPdfPixelSize(std::max(1.0f, pageHeight), renderScale);
    if (bitmapWidth == 0 || bitmapHeight == 0) {
        // Refused size: an empty raster makes the export path fail cleanly
        // instead of allocating an impossible bitmap.
        return {};
    }
    const int stride = bitmapWidth * 4;

    RasterImage raster {};
    raster.width = bitmapWidth;
    raster.height = bitmapHeight;
    raster.stride = stride;
    raster.scale = renderScale;
    raster.pixels = PixelBuffer(std::vector<std::uint8_t>(static_cast<std::size_t>(stride) * static_cast<std::size_t>(bitmapHeight), 0xFF));
    return raster;
}

std::optional<std::vector<std::uint8_t>> PdfiumBackend::ExtractEmbeddedProject(
    const std::shared_ptr<std::vector<std::uint8_t>>& pdfBytes) const {
    const std::lock_guard lock(PdfiumMutex());
    if (!pdfBytes || pdfBytes->empty()) {
        return std::nullopt;
    }
    FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfBytes);
    if (documentHandle == nullptr) {
        return std::nullopt;
    }

    std::optional<std::vector<std::uint8_t>> projectBytes;
    const int attachmentCount = FPDFDoc_GetAttachmentCount(documentHandle);
    for (int attachmentIndex = 0; attachmentIndex < attachmentCount; ++attachmentIndex) {
        FPDF_ATTACHMENT attachment = FPDFDoc_GetAttachment(documentHandle, attachmentIndex);
        if (attachment == nullptr) {
            continue;
        }

        const std::optional<std::u16string> name = AttachmentName(attachment);
        if (name.has_value() && *name == kEmbeddedCnoteAttachmentName) {
            projectBytes = AttachmentFileBytes(attachment);
            break;
        }
    }

    return projectBytes;
}

namespace { unsigned int pdfiumUsers = 0; }

PdfiumBackend::PdfiumBackend() {
    const std::lock_guard lock(PdfiumMutex());
    if (pdfiumUsers++ == 0) {
        FPDF_InitLibrary();
        PdfDocuments().Start();
    }
    initialized_ = true;
}

PdfiumBackend::~PdfiumBackend() {
    const std::lock_guard lock(PdfiumMutex());
    if (initialized_ && --pdfiumUsers == 0) {
        // Cached documents must close while the library still exists.
        PdfDocuments().Shutdown();
        FPDF_DestroyLibrary();
    }
}

std::optional<Document> PdfiumBackend::OpenFromMemory(
    const std::filesystem::path& sourcePath,
    std::shared_ptr<std::vector<std::uint8_t>> pdfBytes) const {
    const std::lock_guard lock(PdfiumMutex());
    if (!initialized_ || !pdfBytes || pdfBytes->empty()) {
        return std::nullopt;
    }

    FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfBytes);
    if (documentHandle == nullptr) {
        return std::nullopt;
    }

    const int pageCount = FPDF_GetPageCount(documentHandle);
    if (pageCount <= 0) {
        return std::nullopt;
    }

    // Page sizes come from the page dictionaries; no page is loaded (and its
    // content parsed) just to build the page list, and no raster is allocated.
    // A page whose dictionary cannot be read keeps the default size, claims no
    // source, and paints as blank paper, so later pages keep their indices.
    std::vector<Page> pages;
    pages.reserve(static_cast<std::size_t>(pageCount));
    for (int pageIndex = 0; pageIndex < pageCount; ++pageIndex) {
        Page page {};
        FS_SIZEF size {};
        if (FPDF_GetPageSizeByIndexF(documentHandle, pageIndex, &size) != 0) {
            page.width = std::max(1.0f, size.width);
            page.height = std::max(1.0f, size.height);
            page.sourcePdfSourceIndex = 0;
            page.sourcePdfPageIndex = pageIndex;
        } else {
            page.sourcePdfSourceIndex = -1;
            page.sourcePdfPageIndex = -1;
        }
        pages.push_back(std::move(page));
    }

    return Document::CreatePdfDocument(sourcePath, std::move(pdfBytes), std::move(pages), 0, {});
}

void PdfiumBackend::HydrateProject(Document& document) const {
    const std::lock_guard lock(PdfiumMutex());
    // The open handles live in the shared document cache, so every source is
    // parsed once per session.  A page is checked the way OpenFromMemory
    // builds a PDF's page list: its dictionary must be readable.  Its content
    // is not parsed here (FPDF_LoadPage did that for every page, about 0.1 ms
    // each); a page whose content later fails to render paints as blank
    // paper, exactly like a page that claims no source, and a stored raster
    // still takes precedence over the source when painting.
    for (std::size_t pageIndex = 0; pageIndex < document.PageCount(); ++pageIndex) {
        // Hydration mutates page contents on a document that may already be
        // attached to a session; keep the page-epoch caches honest.
        document.TouchPage(pageIndex);
        Page& page = document.PageAt(pageIndex);
        bool hasValidPdfSource = false;
        if (page.sourcePdfSourceIndex >= 0 && page.sourcePdfPageIndex >= 0) {
            const Document::PdfSource* pdfSource = document.PdfSourceAtIndex(page.sourcePdfSourceIndex);
            if (pdfSource != nullptr && pdfSource->pdfData && !pdfSource->pdfData->empty()) {
                FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfSource->pdfData);
                const std::size_t sourcePageIndex = static_cast<std::size_t>(page.sourcePdfPageIndex);
                FS_SIZEF size {};
                if (documentHandle != nullptr
                    && sourcePageIndex < static_cast<std::size_t>(FPDF_GetPageCount(documentHandle))
                    && FPDF_GetPageSizeByIndexF(documentHandle, page.sourcePdfPageIndex, &size) != 0) {
                    hasValidPdfSource = true;
                }
            }
        }
        if (!hasValidPdfSource) {
            // The page must not claim a source it cannot render. Its stored
            // raster (if any) stays; with none, the renderer paints blank paper
            // instead of this allocating a full-page fallback raster.
            page.sourcePdfSourceIndex = -1;
            page.sourcePdfPageIndex = -1;
        }
    }
}

std::optional<RasterImage> PdfiumBackend::RenderPage(
    const std::shared_ptr<std::vector<std::uint8_t>>& pdfBytes,
    std::size_t pageIndex,
    float renderScale,
    const render::PageRecolor* recolor) const {
    const std::lock_guard lock(PdfiumMutex());
    if (!initialized_ || !pdfBytes || pdfBytes->empty() || renderScale <= 0.0f) {
        return std::nullopt;
    }

    FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfBytes);
    if (documentHandle == nullptr) {
        return std::nullopt;
    }

    const int pageCount = FPDF_GetPageCount(documentHandle);
    if (pageCount <= 0 || pageIndex >= static_cast<std::size_t>(pageCount)) {
        return std::nullopt;
    }

    FPDF_PAGE pageHandle = FPDF_LoadPage(documentHandle, static_cast<int>(pageIndex));
    if (pageHandle == nullptr) {
        return std::nullopt;
    }

    const auto raster = RenderPageBitmap(pageHandle, renderScale, recolor);

    FPDF_ClosePage(pageHandle);
    return raster;
}

std::optional<RasterImage> PdfiumBackend::RenderPageRegion(
    const std::shared_ptr<std::vector<std::uint8_t>>& pdfBytes,
    std::size_t pageIndex,
    float renderScale,
    PdfPixelRect region,
    const render::PageRecolor* recolor) const {
    const std::lock_guard lock(PdfiumMutex());
    if (!initialized_ || !pdfBytes || pdfBytes->empty() || renderScale <= 0.0f) {
        return std::nullopt;
    }

    FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfBytes);
    if (documentHandle == nullptr) {
        return std::nullopt;
    }

    const int pageCount = FPDF_GetPageCount(documentHandle);
    if (pageCount <= 0 || pageIndex >= static_cast<std::size_t>(pageCount)) {
        return std::nullopt;
    }

    FPDF_PAGE pageHandle = FPDF_LoadPage(documentHandle, static_cast<int>(pageIndex));
    if (pageHandle == nullptr) {
        return std::nullopt;
    }

    const float pageWidth = std::max(1.0f, FPDF_GetPageWidthF(pageHandle));
    const float pageHeight = std::max(1.0f, FPDF_GetPageHeightF(pageHandle));
    const int fullWidth = CheckedPdfPixelSize(pageWidth, renderScale);
    const int fullHeight = CheckedPdfPixelSize(pageHeight, renderScale);
    if (fullWidth == 0 || fullHeight == 0) {
        FPDF_ClosePage(pageHandle);
        return std::nullopt;
    }

    // Clamp to the full-page raster RenderPage would produce; the excerpt is
    // exactly that raster's pixels.
    const int left = std::clamp(region.x, 0, fullWidth - 1);
    const int top = std::clamp(region.y, 0, fullHeight - 1);
    const int right = std::clamp(region.x + std::max(1, region.width), left + 1, fullWidth);
    const int bottom = std::clamp(region.y + std::max(1, region.height), top + 1, fullHeight);
    const int bitmapWidth = right - left;
    const int bitmapHeight = bottom - top;

    // Same call and same page -> bitmap mapping as the full RenderPage path,
    // with the excerpt's integer device origin as the start position: PDFium
    // then rasterizes each pixel exactly as the full-page render does, so
    // bounded excerpts composite without seams.
    const auto raster = RenderPageIntoOwnedRaster(
        pageHandle, bitmapWidth, bitmapHeight, renderScale, -left, -top, fullWidth, fullHeight, recolor);

    FPDF_ClosePage(pageHandle);
    return raster;
}
std::optional<std::vector<PdfTextCharBox>> PdfiumBackend::ExtractTextCharBoxes(
    const std::shared_ptr<std::vector<std::uint8_t>>& pdfBytes,
    std::size_t pageIndex) const {
    const std::lock_guard lock(PdfiumMutex());
    if (!initialized_ || !pdfBytes || pdfBytes->empty()) {
        return std::nullopt;
    }

    FPDF_DOCUMENT documentHandle = PdfDocuments().Acquire(pdfBytes);
    if (documentHandle == nullptr) {
        return std::nullopt;
    }

    const int pageCount = FPDF_GetPageCount(documentHandle);
    if (pageCount <= 0 || pageIndex >= static_cast<std::size_t>(pageCount)) {
        return std::nullopt;
    }

    FPDF_PAGE pageHandle = FPDF_LoadPage(documentHandle, static_cast<int>(pageIndex));
    if (pageHandle == nullptr) {
        return std::nullopt;
    }

    FPDF_TEXTPAGE textPage = FPDFText_LoadPage(pageHandle);
    std::vector<PdfTextCharBox> boxes;
    if (textPage != nullptr) {
        const int characterCount = FPDFText_CountChars(textPage);
        const float pageWidth = std::max(1.0f, FPDF_GetPageWidthF(pageHandle));
        const float pageHeight = std::max(1.0f, FPDF_GetPageHeightF(pageHandle));
        if (characterCount > 0) {
            boxes.reserve(static_cast<std::size_t>(characterCount));
        }

        for (int characterIndex = 0; characterIndex < characterCount; ++characterIndex) {
            const unsigned int unicode = FPDFText_GetUnicode(textPage, characterIndex);
            if (unicode == 0U) {
                continue;
            }

            double left = 0.0;
            double right = 0.0;
            double bottom = 0.0;
            double top = 0.0;
            if (FPDFText_GetCharBox(textPage, characterIndex, &left, &right, &bottom, &top) == 0
                || !std::isfinite(left)
                || !std::isfinite(right)
                || !std::isfinite(bottom)
                || !std::isfinite(top)) {
                continue;
            }

            // PDFium reports whitespace as a degenerate box: space chars that
            // carry a word gap sit at a point, and its inserted \r/\n line
            // markers always are.  Those chars are the only source of spaces
            // and line breaks for copied text, so they stay in the list (a
            // point/zero-area box still cannot contain a hit-test point);
            // anything else without extent is a broken glyph and goes.
            const bool whitespace = unicode == static_cast<unsigned int>(L' ')
                || unicode == static_cast<unsigned int>(L'\t')
                || unicode == static_cast<unsigned int>(L'\r')
                || unicode == static_cast<unsigned int>(L'\n');
            if (!whitespace && (right <= left || top <= bottom)) {
                continue;
            }

            // The loose box spans the font's ascent to descent, so every char
            // of a line has the same height; LayOutHighlightCells widens it
            // into the char's highlight cell.
            FS_RECTF loose {};
            const bool hasLoose = FPDFText_GetLooseCharBox(textPage, characterIndex, &loose) != 0
                && std::isfinite(loose.left) && std::isfinite(loose.right)
                && std::isfinite(loose.top) && std::isfinite(loose.bottom);
            PdfTextCharBox box {
                .unicode = unicode,
                .left = static_cast<float>(left),
                .top = static_cast<float>(pageHeight - top),
                .right = static_cast<float>(right),
                .bottom = static_cast<float>(pageHeight - bottom),
            };
            if (hasLoose) {
                box.highlightLeft = loose.left;
                box.highlightTop = pageHeight - loose.top;
                box.highlightRight = loose.right;
                box.highlightBottom = pageHeight - loose.bottom;
            }
            boxes.push_back(box);
        }
        LayOutHighlightCells(boxes, pageWidth, pageHeight);

        FPDFText_ClosePage(textPage);
    }

    FPDF_ClosePage(pageHandle);
    return boxes;
}

std::size_t PdfiumBackend::DocumentLoadCount() const {
    const std::lock_guard lock(PdfiumMutex());
    return PdfDocuments().LoadCount();
}

std::size_t PdfiumBackend::DocumentCloseCount() const {
    const std::lock_guard lock(PdfiumMutex());
    return PdfDocuments().CloseCount();
}

std::size_t PdfiumBackend::CachedDocumentCount() const {
    const std::lock_guard lock(PdfiumMutex());
    return PdfDocuments().EntryCount();
}

void PdfiumBackend::ReleaseUnreferencedDocuments() {
    const std::lock_guard lock(PdfiumMutex());
    PdfDocuments().ReleaseUnreferenced();
}

bool PdfiumBackend::ExportPdf(
    const Document& document,
    const std::filesystem::path& filePath,
    float renderScale,
    float strokeSmoothing,
    float dashLength,
    float dashGap,
    std::span<const std::uint8_t> embeddedProject) const {
    // Held per page, not for the whole export: an export on a worker thread
    // lets the GUI's PDFium calls (text, inline renders) in between pages.
    // Its own handles are local, so nothing else can touch them meanwhile.
    std::unique_lock lock(PdfiumMutex());
    if (!initialized_ || filePath.empty() || document.PageCount() == 0U || renderScale <= 0.0f) {
        return false;
    }

    FPDF_DOCUMENT outputDocument = FPDF_CreateNewDocument();
    if (outputDocument == nullptr) {
        return false;
    }

    std::vector<FPDF_DOCUMENT> sourceDocuments(document.PdfSourceCount(), nullptr);

    bool ok = true;
    for (std::size_t pageIndex = 0; ok && pageIndex < document.PageCount(); ++pageIndex) {
        if (pageIndex > 0U) {
            // The previous page's scope is closed; nothing is mid-call here.
            lock.unlock();
            std::this_thread::yield();
            lock.lock();
        }
        const Page& sourcePage = document.PageAt(pageIndex);
        // Releases this page's bitmaps and handle at the end of the iteration,
        // after FPDFPage_GenerateContent.
        ExportPageScope page;
        bool importedSourcePage = false;
        bool imagesAlreadyFlattened = false;

        if (const Document::PdfSource* pdfSource = document.PdfSourceAtIndex(sourcePage.sourcePdfSourceIndex);
            pdfSource != nullptr && sourcePage.sourcePdfPageIndex >= 0) {
            FPDF_DOCUMENT& sourceDocument = sourceDocuments[static_cast<std::size_t>(sourcePage.sourcePdfSourceIndex)];
            if (sourceDocument == nullptr && pdfSource->pdfData && !pdfSource->pdfData->empty()) {
                sourceDocument = FPDF_LoadMemDocument64(pdfSource->pdfData->data(), pdfSource->pdfData->size(), nullptr);
            }

            if (sourceDocument != nullptr) {
                const int sourcePageIndex = sourcePage.sourcePdfPageIndex;
                importedSourcePage = FPDF_ImportPagesByIndex(
                    outputDocument,
                    sourceDocument,
                    &sourcePageIndex,
                    1,
                    static_cast<int>(pageIndex)) != 0;
                if (importedSourcePage) {
                    page.page = FPDF_LoadPage(outputDocument, static_cast<int>(pageIndex));
                    if (page.page == nullptr) {
                        ok = false;
                        break;
                    }
                }
            }
        }

        if (page.page == nullptr) {
            page.page = FPDFPage_New(
                outputDocument,
                static_cast<int>(pageIndex),
                sourcePage.width,
                sourcePage.height);
            if (page.page == nullptr) {
                ok = false;
                break;
            }

            std::optional<PlacedRaster> background;
            if (!importedSourcePage && sourcePage.sourcePdfPageIndex >= 0) {
                background = ComposePageRaster(*this, document, pageIndex, renderScale, strokeSmoothing, dashLength, dashGap, false);
                imagesAlreadyFlattened = true;
            } else if (!sourcePage.raster.pixels.empty()
                && sourcePage.raster.width > 0
                && sourcePage.raster.height > 0
                && sourcePage.raster.stride > 0) {
                background = PlacedRaster {
                    sourcePage.raster,
                    0.0f,
                    0.0f,
                    sourcePage.width,
                    sourcePage.height,
                    IsOpaqueBgra(sourcePage.raster),
                };
            }

            if (background.has_value()
                && !AppendRasterObject(outputDocument, page.page, sourcePage, *background, page.bitmaps)) {
                ok = false;
                break;
            }
        }

        if (!imagesAlreadyFlattened) {
            for (const PageImage& image : sourcePage.images) {
                ok = AppendPageImageObject(outputDocument, page.page, sourcePage, image, page.bitmaps);
                if (!ok) {
                    break;
                }
            }
            if (!ok) {
                break;
            }
        }

        for (const PlacedRaster& textOverlay : ComposeTextOverlayRasters(sourcePage, renderScale)) {
            ok = AppendRasterObject(outputDocument, page.page, sourcePage, textOverlay, page.bitmaps);
            if (!ok) {
                break;
            }
        }
        if (!ok) {
            break;
        }

        for (const Stroke& stroke : sourcePage.strokes) {
            ok = AppendVectorStroke(page.page, sourcePage, stroke, strokeSmoothing, dashLength, dashGap);
            if (!ok) {
                break;
            }
        }
        if (!ok) {
            break;
        }
        ok = FPDFPage_GenerateContent(page.page) != 0;
    }

    if (ok && !embeddedProject.empty()) {
        ok = AppendEmbeddedCnoteProject(outputDocument, embeddedProject);
    }

    if (ok) {
        const std::string utf8Path = PathToUtf8(filePath);
        QSaveFile file(QString::fromUtf8(utf8Path.c_str()));
        if (!file.open(QIODevice::WriteOnly)) {
            ok = false;
        } else {
            PdfFileWriter fileWriter {};
            fileWriter.writer.version = 1;
            fileWriter.writer.WriteBlock = &PdfFileWriter::WriteBlock;
            fileWriter.file = &file;
            ok = FPDF_SaveAsCopy(outputDocument, &fileWriter.writer, FPDF_NO_INCREMENTAL) != 0;
            // Only a successful copy may replace the destination; otherwise the
            // temporary is discarded by the QSaveFile destructor.
            if (ok) {
                ok = file.commit();
            }
        }
    }

    for (FPDF_DOCUMENT sourceDocument : sourceDocuments) {
        if (sourceDocument != nullptr) {
            FPDF_CloseDocument(sourceDocument);
        }
    }
    FPDF_CloseDocument(outputDocument);
    return ok;
}

}  // namespace cnote
