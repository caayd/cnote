#include "render/PageRecolor.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "Document.h"

namespace cnote::render {

namespace {

// Rec. 601 luma in 8.8 fixed point; the weights sum to 256, so white is 255.
int Luma(int red, int green, int blue) noexcept {
    return ((77 * red) + (150 * green) + (29 * blue) + 128) >> 8;
}

int Channel(std::uint32_t argb, int shift) noexcept {
    return static_cast<int>((argb >> shift) & 0xFFU);
}

std::uint64_t HashValue(std::uint64_t hash, std::uint64_t value) noexcept {
    hash ^= value;
    hash *= 1099511628211ULL;
    return hash;
}

}  // namespace

bool IsLightColor(std::uint32_t argb) noexcept {
    return Luma(Channel(argb, 16), Channel(argb, 8), Channel(argb, 0)) >= 128;
}

PageRecolor::PageRecolor(std::uint32_t paper, std::uint32_t ink) : paper_(paper), ink_(ink) {
    constexpr int kShifts[3] = { 16, 8, 0 };
    for (int channel = 0; channel < 3; ++channel) {
        const int from = Channel(ink, kShifts[channel]);
        const int to = Channel(paper, kShifts[channel]);
        for (int luma = 0; luma < 256; ++luma) {
            const int value = from + static_cast<int>(std::lround(static_cast<double>((to - from) * luma) / 255.0));
            base_[static_cast<std::size_t>(channel)][static_cast<std::size_t>(luma)] =
                static_cast<std::uint8_t>(std::clamp(value, 0, 255));
        }
    }
}

std::uint64_t PageRecolor::Id() const noexcept {
    // Paper and ink are opaque, so the alpha byte keeps this nonzero.
    return (static_cast<std::uint64_t>(paper_) << 32U) | ink_;
}

std::uint32_t PageRecolor::Map(std::uint32_t argb) const noexcept {
    const int red = Channel(argb, 16);
    const int green = Channel(argb, 8);
    const int blue = Channel(argb, 0);
    const int luma = Luma(red, green, blue);
    const auto out = [&](int channel, int value) {
        return static_cast<std::uint32_t>(
            std::clamp(base_[static_cast<std::size_t>(channel)][static_cast<std::size_t>(luma)] + value - luma, 0, 255));
    };
    return (argb & 0xFF000000U) | (out(0, red) << 16U) | (out(1, green) << 8U) | out(2, blue);
}

void PageRecolor::Apply(std::uint8_t* pixels, int width, int height, int stride,
    std::span<const RecolorKeepRect> keep) const {
    if (pixels == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const std::size_t rowBytes = stride > 0 ? static_cast<std::size_t>(stride) : static_cast<std::size_t>(width) * 4U;
    const auto& red = base_[0];
    const auto& green = base_[1];
    const auto& blue = base_[2];
    const auto recolor = [&](std::uint8_t* pixel, int count) {
        for (int index = 0; index < count; ++index, pixel += 4) {
            const int b = pixel[0];
            const int g = pixel[1];
            const int r = pixel[2];
            const int luma = Luma(r, g, b);
            const auto at = static_cast<std::size_t>(luma);
            pixel[0] = static_cast<std::uint8_t>(std::clamp(blue[at] + b - luma, 0, 255));
            pixel[1] = static_cast<std::uint8_t>(std::clamp(green[at] + g - luma, 0, 255));
            pixel[2] = static_cast<std::uint8_t>(std::clamp(red[at] + r - luma, 0, 255));
        }
    };

    // Keep intervals of the current row, sorted by left edge.
    std::vector<std::pair<int, int>> spans;
    spans.reserve(keep.size());
    for (int y = 0; y < height; ++y) {
        std::uint8_t* row = pixels + (static_cast<std::size_t>(y) * rowBytes);
        spans.clear();
        for (const RecolorKeepRect& rect : keep) {
            if (y >= rect.top && y < rect.bottom) {
                const int left = std::clamp(rect.left, 0, width);
                const int right = std::clamp(rect.right, 0, width);
                if (left < right) {
                    spans.emplace_back(left, right);
                }
            }
        }
        if (spans.empty()) {
            recolor(row, width);
            continue;
        }
        std::sort(spans.begin(), spans.end());
        int x = 0;
        for (const auto& [left, right] : spans) {
            if (left > x) {
                recolor(row + (static_cast<std::size_t>(x) * 4U), left - x);
            }
            x = std::max(x, right);
        }
        if (x < width) {
            recolor(row + (static_cast<std::size_t>(x) * 4U), width - x);
        }
    }
}

DarkPages::DarkPages(std::uint32_t paper, std::uint32_t ink, std::vector<std::uint32_t> palette,
    std::vector<std::uint32_t> darkPalette)
    : recolor_(paper, ink),
      palette_(std::move(palette)),
      darkPalette_(std::move(darkPalette)) {
    std::uint64_t hash = HashValue(14695981039346656037ULL, recolor_.Id());
    // The application palette only matters when a dark palette replaces its
    // slots; under Auto every colour maps through the recolor alone.
    if (!darkPalette_.empty()) {
        hash = HashValue(hash, palette_.size());
        for (const std::uint32_t color : palette_) {
            hash = HashValue(hash, color);
        }
        hash = HashValue(hash, darkPalette_.size());
        for (const std::uint32_t color : darkPalette_) {
            hash = HashValue(hash, color);
        }
    }
    id_ = hash != 0U ? hash : 1U;
}

bool DarkPages::AppliesTo(const Page& page) const noexcept {
    // Stored rasters are solid page fills (or legacy flattened pages): their
    // first pixel is the page's paper.  Pages without one paint white paper
    // or a PDF page.
    if (page.raster.pixels.size() < 4U || page.raster.width <= 0 || page.raster.height <= 0) {
        return true;
    }
    const std::uint8_t* pixel = page.raster.pixels.data();
    const std::uint32_t argb = (static_cast<std::uint32_t>(pixel[3]) << 24U)
        | (static_cast<std::uint32_t>(pixel[2]) << 16U)
        | (static_cast<std::uint32_t>(pixel[1]) << 8U)
        | static_cast<std::uint32_t>(pixel[0]);
    return IsLightColor(argb);
}

std::uint32_t DarkPages::AnnotationColor(
    const std::vector<std::uint32_t>& pageProfile, std::uint32_t color) const noexcept {
    if (!darkPalette_.empty()) {
        const std::vector<std::uint32_t>& profile = pageProfile.empty() ? palette_ : pageProfile;
        const std::size_t count = std::min(profile.size(), darkPalette_.size());
        for (std::size_t index = 0; index < count; ++index) {
            if (profile[index] == color) {
                return darkPalette_[index];
            }
        }
    }
    return recolor_.Map(color);
}

std::vector<std::uint32_t> DarkPages::DisplayPalette() const {
    std::vector<std::uint32_t> display;
    display.reserve(palette_.size());
    for (const std::uint32_t color : palette_) {
        display.push_back(AnnotationColor({}, color));
    }
    return display;
}

PageDisplayColors PageDisplayColors::For(const std::shared_ptr<const DarkPages>& dark, const Page& page) {
    PageDisplayColors colors;
    if (dark == nullptr || !dark->AppliesTo(page)) {
        return colors;
    }
    colors.dark = dark;
    if (dark->UsesPageProfile()) {
        colors.pageProfile = page.paletteProfile;
    }
    return colors;
}

}  // namespace cnote::render
