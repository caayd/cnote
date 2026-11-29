#include "ui/EraserTrail.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

namespace cnote::ui {

namespace {

// Excalidraw's easeOut (packages/common/src/utils.ts).
float EaseOut(float k) {
    const float rest = 1.0f - std::clamp(k, 0.0f, 1.0f);
    return 1.0f - (rest * rest * rest * rest);
}

// Radii below this draw nothing; the visible trail starts at the first larger one.
constexpr float kMinVisibleRadius = 0.01f;

}  // namespace

void EraserTrail::Begin(Vec2 point, std::int64_t nowMs, float radius) {
    End();
    Trail trail;
    trail.samples.push_back(Sample { point, nowMs });
    trail.radius = radius;
    trail.head = true;
    trails_.push_back(std::move(trail));
    active_ = true;
}

void EraserTrail::Compact(Trail& trail) {
    const std::size_t first = trail.first;
    std::copy(trail.samples.begin() + static_cast<std::ptrdiff_t>(first), trail.samples.end(), trail.samples.begin());
    trail.samples.resize(trail.samples.size() - first);
    trail.fresh -= first;
    trail.first = 0;
}

void EraserTrail::Add(Vec2 point, std::int64_t nowMs) {
    if (!active_) {
        return;
    }
    Trail& trail = trails_.back();
    const Vec2 last = trail.samples.back().position;
    const float follow = 1.0f - kStreamline;
    const Vec2 filtered { last.x + ((point.x - last.x) * follow), last.y + ((point.y - last.y) * follow) };
    if (Vec2Equal(filtered, last)) {
        return;
    }
    // Pen and touch timestamps can arrive out of order across devices; clamping
    // an older report to the newest sample keeps the history sorted so the
    // fresh cursor below never rewinds.
    const std::int64_t time = std::max(nowMs, trail.samples.back().time);
    const std::size_t capacity = trail.samples.capacity();
    if (trail.samples.size() == capacity && trail.first > 0U) {
        Compact(trail);
    }
    trail.samples.push_back(Sample { filtered, time });
    if (trail.samples.capacity() != capacity) {
        ++frameBufferGrowths_;
    }
    // Sorted timestamps make samples whose age reaches kTaperMs a prefix, so
    // the fresh cursor only moves forward.
    while (trail.fresh + 1U < trail.samples.size() && time - trail.samples[trail.fresh].time >= kTaperMs) {
        ++trail.fresh;
    }
    // Samples kTaperMs behind the newest are drawn with no radius forever;
    // the newest of them stays as the tail's tip.
    if (trail.fresh > trail.first + 1U) {
        trail.first = trail.fresh - 1U;
    }
}

void EraserTrail::End() {
    if (active_) {
        trails_.back().head = false;
        active_ = false;
    }
}

float EraserTrail::RadiusAt(const Trail& trail, std::size_t index, std::int64_t nowMs) {
    if (trail.head && index + 1U == trail.Count()) {
        return trail.radius;
    }
    const std::int64_t sampled = trail.At(index).time;
    const float time = 1.0f - (static_cast<float>(nowMs - sampled) / static_cast<float>(kDecayMs));
    const float behindHead = static_cast<float>(trail.samples.back().time - sampled);
    const float length = 1.0f - (behindHead / static_cast<float>(kTaperMs));
    return trail.radius * std::min(EaseOut(length), EaseOut(time));
}

bool EraserTrail::TrailVisible(const Trail& trail, std::int64_t nowMs) {
    return trail.Count() != 0U && RadiusAt(trail, trail.Count() - 1U, nowMs) > kMinVisibleRadius;
}

bool EraserTrail::Visible(std::int64_t nowMs) const {
    return std::any_of(trails_.begin(), trails_.end(),
        [nowMs](const Trail& trail) { return TrailVisible(trail, nowMs); });
}

bool EraserTrail::Bounds(std::int64_t nowMs, float* left, float* top, float* right, float* bottom) const {
    bool any = false;
    for (const Trail& trail : trails_) {
        const std::size_t count = trail.Count();
        for (std::size_t index = 0; index < count; ++index) {
            const float radius = RadiusAt(trail, index, nowMs);
            if (radius <= kMinVisibleRadius) {
                continue;
            }
            const Vec2 p = trail.At(index).position;
            if (!any) {
                *left = p.x - radius;
                *top = p.y - radius;
                *right = p.x + radius;
                *bottom = p.y + radius;
                any = true;
                continue;
            }
            *left = std::min(*left, p.x - radius);
            *top = std::min(*top, p.y - radius);
            *right = std::max(*right, p.x + radius);
            *bottom = std::max(*bottom, p.y + radius);
        }
    }
    return any;
}

void EraserTrail::AppendOutline(std::int64_t nowMs, float tolerance, InkOutline& outline) {
    // The live trail stays even when only its head shows; a released one is
    // forgotten once its newest sample has decayed.
    trails_.erase(std::remove_if(trails_.begin(), trails_.end(),
                      [nowMs](const Trail& trail) { return !trail.head && !TrailVisible(trail, nowMs); }),
        trails_.end());
    const std::size_t pointCapacity = centerline_.points.capacity();
    const std::size_t radiusCapacity = centerline_.radii.capacity();
    for (const Trail& trail : trails_) {
        // Radii grow toward the head (newer and further from the tail), so
        // the visible part is a suffix.
        centerline_.points.clear();
        centerline_.radii.clear();
        const std::size_t count = trail.Count();
        for (std::size_t index = 0; index < count; ++index) {
            const float radius = RadiusAt(trail, index, nowMs);
            if (radius > kMinVisibleRadius || !centerline_.points.empty()) {
                centerline_.Add(trail.At(index).position, std::max(radius, 0.0f));
            }
        }
        AppendInkOutline(outline, centerline_, tolerance);
    }
    if (centerline_.points.capacity() != pointCapacity || centerline_.radii.capacity() != radiusCapacity) {
        ++frameBufferGrowths_;
    }
}

}  // namespace cnote::ui
