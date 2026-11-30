#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace cnote {
struct Page;
}  // namespace cnote

namespace cnote::render {

// A device-pixel rectangle (half-open) that PageRecolor::Apply leaves as is.
struct RecolorKeepRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

// True when `argb` reads as light paper (luma at least half).
[[nodiscard]] bool IsLightColor(std::uint32_t argb) noexcept;

// The dark-pages colour transform.  It inverts lightness and keeps hue: a
// colour's luma picks a point on the line from `ink` (luma 0) to `paper`
// (luma 255) and its chroma (each channel minus the luma) is added back.  So
// white becomes exactly `paper`, black exactly `ink`, and red text or a blue
// chart line turns into a light red or light blue.  Alpha is kept.
//
// Every page background (PDF renders and stored page rasters) and every
// annotation colour goes through the same instance, which is what keeps blank
// pages and PDF paper the same colour on screen.
class PageRecolor {
public:
    PageRecolor(std::uint32_t paper, std::uint32_t ink);

    [[nodiscard]] std::uint32_t Paper() const noexcept { return paper_; }
    [[nodiscard]] std::uint32_t Ink() const noexcept { return ink_; }
    // Nonzero, and equal for equal paper/ink: a cache key component.
    [[nodiscard]] std::uint64_t Id() const noexcept;

    [[nodiscard]] std::uint32_t Map(std::uint32_t argb) const noexcept;

    // Recolors 32-bit pixels in QImage::Format_ARGB32 memory order (B, G, R,
    // A bytes) in place.  Pixels inside a `keep` rect are left untouched.
    void Apply(std::uint8_t* pixels, int width, int height, int stride,
        std::span<const RecolorKeepRect> keep = {}) const;

private:
    std::uint32_t paper_ = 0;
    std::uint32_t ink_ = 0;
    // [channel: 0 red, 1 green, 2 blue][luma]: the paper/ink line.
    std::array<std::array<std::uint8_t, 256>, 3> base_ {};
};

// The dark-pages display state, immutable and shared by every renderer
// (canvas surfaces, render worker jobs, sidebar thumbnails).  Annotation
// colours that are palette slots map to the same slot of `darkPalette` when
// one is set; every other colour (and every colour when `darkPalette` is
// empty, the Auto palette) goes through the page recolor.
class DarkPages {
public:
    DarkPages(std::uint32_t paper, std::uint32_t ink, std::vector<std::uint32_t> palette,
        std::vector<std::uint32_t> darkPalette);

    [[nodiscard]] const PageRecolor& Recolor() const noexcept { return recolor_; }
    // Changes whenever any displayed colour would.
    [[nodiscard]] std::uint64_t Id() const noexcept { return id_; }

    // False for a page whose stored background is already dark: it keeps its
    // stored colours, annotations included.  PDF and blank pages are paper.
    [[nodiscard]] bool AppliesTo(const Page& page) const noexcept;

    // How annotation colour `color` shows on a page whose palette profile is
    // `pageProfile` (empty: the application palette).
    [[nodiscard]] std::uint32_t AnnotationColor(
        const std::vector<std::uint32_t>& pageProfile, std::uint32_t color) const noexcept;

    // The application palette as the toolbar should show it.
    [[nodiscard]] std::vector<std::uint32_t> DisplayPalette() const;

    // Whether AnnotationColor needs the page's own palette profile.
    [[nodiscard]] bool UsesPageProfile() const noexcept { return !darkPalette_.empty(); }

private:
    PageRecolor recolor_;
    std::vector<std::uint32_t> palette_;
    std::vector<std::uint32_t> darkPalette_;
    std::uint64_t id_ = 0;
};

// One page's display colours: null `dark` paints as stored.  Built per page
// (PageDisplayColors::For), so a page that is already dark stays inactive.
struct PageDisplayColors {
    std::shared_ptr<const DarkPages> dark;
    // The page's palette profile, copied only when the dark palette needs it.
    std::vector<std::uint32_t> pageProfile;

    [[nodiscard]] static PageDisplayColors For(const std::shared_ptr<const DarkPages>& dark, const Page& page);

    [[nodiscard]] bool Active() const noexcept { return dark != nullptr; }
    [[nodiscard]] const PageRecolor* Recolor() const noexcept { return dark ? &dark->Recolor() : nullptr; }
    [[nodiscard]] std::uint64_t Id() const noexcept { return dark ? dark->Id() : 0U; }
    [[nodiscard]] std::uint32_t Annotation(std::uint32_t color) const noexcept {
        return dark ? dark->AnnotationColor(pageProfile, color) : color;
    }
    [[nodiscard]] std::uint32_t Background(std::uint32_t color) const noexcept {
        return dark ? dark->Recolor().Map(color) : color;
    }
};

}  // namespace cnote::render
