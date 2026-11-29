// Page-rotation regression test (PERF-061).
//
// The quarter-turn used to copy one pixel at a time with a branch per pixel,
// which read the source in cache-hostile columns.  It now walks destination
// tiles so each source row is streamed and the destination cache lines of a
// tile stay hot.  Speed is not asserted; the paired reference below is the old
// per-pixel algorithm and every case asserts byte-identical output, so an
// optimization cannot change a pixel, a dimension or the stride.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "Document.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::printf("FAIL: %s\n", message.c_str());
    }
}

// The pre-PERF-061 implementation, kept in the test as the independent oracle.
cnote::RasterImage ReferenceRotate(const cnote::RasterImage& raster, int quarterTurns) {
    const int turns = ((quarterTurns % 4) + 4) % 4;
    if (turns == 0 || raster.pixels.empty() || raster.width <= 0 || raster.height <= 0
        || raster.stride < raster.width * 4) {
        return raster;
    }

    cnote::RasterImage rotated {};
    rotated.width = (turns % 2 == 0) ? raster.width : raster.height;
    rotated.height = (turns % 2 == 0) ? raster.height : raster.width;
    rotated.stride = rotated.width * 4;
    rotated.scale = raster.scale;
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(rotated.stride) * static_cast<std::size_t>(rotated.height));

    for (int y = 0; y < rotated.height; ++y) {
        for (int x = 0; x < rotated.width; ++x) {
            // Map the destination pixel back to its source: the inverse turn.
            int sourceX = 0;
            int sourceY = 0;
            switch (turns) {
            case 1:
                sourceX = y;
                sourceY = raster.height - 1 - x;
                break;
            case 2:
                sourceX = raster.width - 1 - x;
                sourceY = raster.height - 1 - y;
                break;
            default:
                sourceX = raster.width - 1 - y;
                sourceY = x;
                break;
            }
            const auto* source = raster.pixels.data()
                + (static_cast<std::size_t>(sourceY) * static_cast<std::size_t>(raster.stride))
                + (static_cast<std::size_t>(sourceX) * 4U);
            std::uint8_t* destination = pixels.data()
                + (static_cast<std::size_t>(y) * static_cast<std::size_t>(rotated.stride))
                + (static_cast<std::size_t>(x) * 4U);
            std::copy_n(source, 4U, destination);
        }
    }
    rotated.pixels = cnote::PixelBuffer(std::move(pixels));
    return rotated;
}

// Distinct BGRA per pixel (alpha included), with a marker in any row padding.
cnote::RasterImage MakeRaster(int width, int height, int rowPadding, float scale = 2.5f) {
    cnote::RasterImage raster {};
    raster.width = width;
    raster.height = height;
    raster.stride = width * 4 + rowPadding;
    raster.scale = scale;
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(raster.stride) * static_cast<std::size_t>(height), 0x5A);
    std::uint32_t state = 0x12345678U;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            state = state * 1664525U + 1013904223U;
            std::uint8_t* pixel = pixels.data() + static_cast<std::size_t>(y) * raster.stride
                + static_cast<std::size_t>(x) * 4U;
            pixel[0] = static_cast<std::uint8_t>(state >> 24);
            pixel[1] = static_cast<std::uint8_t>(x * 29 + y * 7);
            pixel[2] = static_cast<std::uint8_t>(x * 3 + y * 31);
            pixel[3] = static_cast<std::uint8_t>(255U - (x + y) % 17U);
        }
    }
    raster.pixels = cnote::PixelBuffer(std::move(pixels));
    return raster;
}

std::string SizeLabel(int width, int height, int padding, int turns) {
    return std::to_string(width) + "x" + std::to_string(height) + " pad=" + std::to_string(padding)
        + " turns=" + std::to_string(turns);
}

bool SameRaster(const cnote::RasterImage& a, const cnote::RasterImage& b) {
    return a.width == b.width && a.height == b.height && a.stride == b.stride && a.scale == b.scale
        && a.pixels.size() == b.pixels.size()
        && (a.pixels.empty() || std::memcmp(a.pixels.data(), b.pixels.data(), a.pixels.size()) == 0);
}

void CheckParity(const cnote::RasterImage& raster, int turns) {
    const cnote::RasterImage expected = ReferenceRotate(raster, turns);
    const cnote::RasterImage actual = cnote::RotateRasterQuarterTurn(raster, turns);
    const int padding = raster.stride - raster.width * 4;
    Check(SameRaster(expected, actual),
        "rotated raster is byte-identical to the reference ("
            + SizeLabel(raster.width, raster.height, padding, turns) + ")");
    const int normalized = ((turns % 4) + 4) % 4;
    if (normalized != 0) {
        Check(actual.width == expected.width && actual.height == expected.height,
            "rotated raster dimensions match the reference ("
                + SizeLabel(raster.width, raster.height, padding, turns) + ")");
        Check(actual.stride == actual.width * 4,
            "rotated raster rebases its stride to width*4 ("
                + SizeLabel(raster.width, raster.height, padding, turns) + ")");
    }
}

}  // namespace

int main() {
    // Odd and boundary-crossing sizes: one-pixel slivers, non-square frames,
    // sizes straddling the 64-pixel transpose tile, and padded source rows.
    struct Case {
        int width;
        int height;
        int padding;
    };
    const Case cases[] = {
        { 1, 1, 0 },
        { 1, 13, 0 },
        { 13, 1, 0 },
        { 2, 3, 0 },
        { 7, 5, 0 },
        { 17, 9, 12 },
        { 5, 17, 4 },
        { 63, 65, 0 },
        { 64, 64, 0 },
        { 65, 63, 0 },
        { 127, 129, 8 },
        { 130, 127, 0 },
    };
    for (const Case& probe : cases) {
        const cnote::RasterImage raster = MakeRaster(probe.width, probe.height, probe.padding);
        for (int turns = 0; turns <= 3; ++turns) {
            CheckParity(raster, turns);
        }
        // Negative and over-rotation normalize to the same four states.
        CheckParity(raster, -1);
        CheckParity(raster, 4);
        CheckParity(raster, 9);
    }

    // Zero turns is a no-op that keeps sharing the immutable buffer: a copy
    // here would double a page's raster bytes for every no-op rotation.
    {
        const cnote::RasterImage raster = MakeRaster(17, 9, 12);
        const cnote::RasterImage unchanged = cnote::RotateRasterQuarterTurn(raster, 0);
        Check(unchanged.pixels.Identity() == raster.pixels.Identity()
                && unchanged.pixels.data() == raster.pixels.data(),
            "zero turns returns the shared input buffer");
        const cnote::RasterImage unchangedFour = cnote::RotateRasterQuarterTurn(raster, 4);
        Check(unchangedFour.pixels.Identity() == raster.pixels.Identity(),
            "four turns normalizes to the shared input buffer");
    }

    // Refusals keep the caller's raster rather than producing garbage.
    {
        cnote::RasterImage empty = MakeRaster(9, 7, 0);
        empty.pixels = cnote::PixelBuffer {};
        Check(cnote::RotateRasterQuarterTurn(empty, 1).pixels.empty(),
            "an empty raster is returned unchanged");
        cnote::RasterImage shortStride = MakeRaster(9, 7, 0);
        shortStride.stride = shortStride.width * 4 - 4;
        Check(cnote::RotateRasterQuarterTurn(shortStride, 1).pixels.Identity() == shortStride.pixels.Identity(),
            "a stride shorter than a row is returned unchanged");
        cnote::RasterImage noWidth = MakeRaster(9, 7, 0);
        noWidth.width = 0;
        Check(cnote::RotateRasterQuarterTurn(noWidth, 1).pixels.Identity() == noWidth.pixels.Identity(),
            "a zero-width raster is returned unchanged");
    }

    // Four quarter turns restore the page's pixels, dimensions and turn count.
    {
        cnote::Page page;
        page.width = 130.0f;
        page.height = 127.0f;
        page.raster = MakeRaster(130, 127, 0);
        const cnote::RasterImage originalRaster = page.raster;
        for (int turn = 1; turn <= 4; ++turn) {
            cnote::RotatePageContents(page, 1);
            const int normalized = turn % 4;
            const cnote::RasterImage expected = ReferenceRotate(originalRaster, normalized);
            Check(SameRaster(page.raster, expected),
                "RotatePageContents rotates its stored raster like the reference (turn " + std::to_string(turn) + ")");
        }
        Check(page.width == 130.0f && page.height == 127.0f && page.rotationDegrees == 0.0f,
            "four quarter turns restore the page frame and rotation");
        Check(SameRaster(page.raster, originalRaster),
            "four quarter turns restore the stored raster bytes");
    }

    // The large fixture: a 4x A4 background, the size the audit asked to
    // measure.  Byte parity is asserted once per turn; the printed times are
    // the measurement record (reference = old per-pixel copy).
    {
        constexpr int kWidth = 2380;
        constexpr int kHeight = 3368;
        const cnote::RasterImage large = MakeRaster(kWidth, kHeight, 0);
        for (int turns = 1; turns <= 3; ++turns) {
            // Parity on the warmed fixture.
            const cnote::RasterImage expected = ReferenceRotate(large, turns);
            const cnote::RasterImage actual = cnote::RotateRasterQuarterTurn(large, turns);
            Check(SameRaster(expected, actual),
                "4x A4 raster is byte-identical to the reference (turns " + std::to_string(turns) + ")");

            // Alternate the order so neither path always runs on a cache the
            // other one warmed; the printed best is a same-process comparison.
            double referenceBest = 1e9;
            double blockedBest = 1e9;
            for (int round = 0; round < 4; ++round) {
                if (round % 2 == 0) {
                    const auto referenceStart = std::chrono::steady_clock::now();
                    const cnote::RasterImage reference = ReferenceRotate(large, turns);
                    const auto referenceEnd = std::chrono::steady_clock::now();
                    const auto blockedStart = std::chrono::steady_clock::now();
                    const cnote::RasterImage blocked = cnote::RotateRasterQuarterTurn(large, turns);
                    const auto blockedEnd = std::chrono::steady_clock::now();
                    static_cast<void>(reference);
                    static_cast<void>(blocked);
                    referenceBest = std::min(referenceBest,
                        std::chrono::duration<double, std::milli>(referenceEnd - referenceStart).count());
                    blockedBest = std::min(blockedBest,
                        std::chrono::duration<double, std::milli>(blockedEnd - blockedStart).count());
                } else {
                    const auto blockedStart = std::chrono::steady_clock::now();
                    const cnote::RasterImage blocked = cnote::RotateRasterQuarterTurn(large, turns);
                    const auto blockedEnd = std::chrono::steady_clock::now();
                    const auto referenceStart = std::chrono::steady_clock::now();
                    const cnote::RasterImage reference = ReferenceRotate(large, turns);
                    const auto referenceEnd = std::chrono::steady_clock::now();
                    static_cast<void>(reference);
                    static_cast<void>(blocked);
                    referenceBest = std::min(referenceBest,
                        std::chrono::duration<double, std::milli>(referenceEnd - referenceStart).count());
                    blockedBest = std::min(blockedBest,
                        std::chrono::duration<double, std::milli>(blockedEnd - blockedStart).count());
                }
            }
            std::printf("    4x A4 2380x3368 turns=%d reference best %.2f ms blocked best %.2f ms\n",
                turns, referenceBest, blockedBest);
        }
        // A half turn has equal dimensions; four quarter turns round-trip.
        cnote::RasterImage roundTrip = large;
        for (int turn = 0; turn < 4; ++turn) {
            roundTrip = cnote::RotateRasterQuarterTurn(roundTrip, 1);
        }
        Check(SameRaster(roundTrip, large), "four quarter turns round-trip a 4x A4 raster");
    }

    std::printf(g_failures == 0 ? "ALL PAGE ROTATION CHECKS PASSED\n" : "%d PAGE ROTATION CHECK(S) FAILED\n",
        g_failures);
    return g_failures == 0 ? 0 : 1;
}
