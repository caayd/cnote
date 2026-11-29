// Eraser trail geometry (ui::EraserTrail): the live head, the comet taper and
// the decay after release, over explicit millisecond timestamps.

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "ui/EraserTrail.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("%s  %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) {
        ++g_failures;
    }
}

bool Near(float a, float b, float tolerance = 0.01f) {
    return std::abs(a - b) <= tolerance;
}

using cnote::ui::EraserTrail;

// The pre-PERF-026 implementation, frozen as the exact-output oracle: samples
// in a vector trimmed with find_if + erase per Add, and bounds/outline rescans
// per frame.  The head-index version must reproduce it bit for bit.
class ReferenceTrail {
public:
    void Begin(cnote::Vec2 point, std::int64_t nowMs, float radius) {
        End();
        Trail trail;
        trail.samples.push_back(Sample { point, nowMs });
        trail.radius = radius;
        trail.head = true;
        trails_.push_back(std::move(trail));
        active_ = true;
    }

    void Add(cnote::Vec2 point, std::int64_t nowMs) {
        if (!active_) {
            return;
        }
        std::vector<Sample>& samples = trails_.back().samples;
        const cnote::Vec2 last = samples.back().position;
        const float follow = 1.0f - EraserTrail::kStreamline;
        const cnote::Vec2 filtered { last.x + ((point.x - last.x) * follow), last.y + ((point.y - last.y) * follow) };
        if (cnote::Vec2Equal(filtered, last)) {
            return;
        }
        samples.push_back(Sample { filtered, nowMs });
        const auto taperEnd = std::find_if(samples.begin() + 1, samples.end(),
            [nowMs](const Sample& sample) { return nowMs - sample.time < EraserTrail::kTaperMs; });
        samples.erase(samples.begin(), taperEnd - 1);
    }

    void End() {
        if (active_) {
            trails_.back().head = false;
            active_ = false;
        }
    }

    [[nodiscard]] bool Visible(std::int64_t nowMs) const {
        return std::any_of(trails_.begin(), trails_.end(),
            [nowMs](const Trail& trail) { return TrailVisible(trail, nowMs); });
    }

    [[nodiscard]] bool Bounds(std::int64_t nowMs, float* left, float* top, float* right, float* bottom) const {
        bool any = false;
        for (const Trail& trail : trails_) {
            for (std::size_t index = 0; index < trail.samples.size(); ++index) {
                const float radius = RadiusAt(trail, index, nowMs);
                if (radius <= kMinVisibleRadius) {
                    continue;
                }
                const cnote::Vec2 p = trail.samples[index].position;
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

    void AppendOutline(std::int64_t nowMs, float tolerance, cnote::InkOutline& outline) {
        trails_.erase(std::remove_if(trails_.begin(), trails_.end(),
                          [nowMs](const Trail& trail) { return !trail.head && !TrailVisible(trail, nowMs); }),
            trails_.end());
        for (const Trail& trail : trails_) {
            cnote::InkCenterline centerline;
            for (std::size_t index = 0; index < trail.samples.size(); ++index) {
                const float radius = RadiusAt(trail, index, nowMs);
                if (radius > kMinVisibleRadius || !centerline.points.empty()) {
                    centerline.Add(trail.samples[index].position, std::max(radius, 0.0f));
                }
            }
            cnote::AppendInkOutline(outline, centerline, tolerance);
        }
    }

private:
    struct Sample {
        cnote::Vec2 position {};
        std::int64_t time = 0;
    };
    struct Trail {
        std::vector<Sample> samples;
        float radius = 0.0f;
        bool head = false;
    };

    static constexpr float kMinVisibleRadius = 0.01f;

    static float EaseOut(float k) {
        const float rest = 1.0f - std::clamp(k, 0.0f, 1.0f);
        return 1.0f - (rest * rest * rest * rest);
    }

    [[nodiscard]] static float RadiusAt(const Trail& trail, std::size_t index, std::int64_t nowMs) {
        const std::size_t count = trail.samples.size();
        if (trail.head && index + 1U == count) {
            return trail.radius;
        }
        const std::int64_t sampled = trail.samples[index].time;
        const float time = 1.0f - (static_cast<float>(nowMs - sampled) / static_cast<float>(EraserTrail::kDecayMs));
        const float behindHead = static_cast<float>(trail.samples.back().time - sampled);
        const float length = 1.0f - (behindHead / static_cast<float>(EraserTrail::kTaperMs));
        return trail.radius * std::min(EaseOut(length), EaseOut(time));
    }

    [[nodiscard]] static bool TrailVisible(const Trail& trail, std::int64_t nowMs) {
        return !trail.samples.empty() && RadiusAt(trail, trail.samples.size() - 1U, nowMs) > kMinVisibleRadius;
    }

    std::vector<Trail> trails_;
    bool active_ = false;
};

bool SameBits(float a, float b) {
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}

bool SameOutline(const cnote::InkOutline& a, const cnote::InkOutline& b) {
    if (a.polygonEnds != b.polygonEnds || a.vertices.size() != b.vertices.size()) {
        return false;
    }
    for (std::size_t index = 0; index < a.vertices.size(); ++index) {
        if (!SameBits(a.vertices[index].x, b.vertices[index].x)
            || !SameBits(a.vertices[index].y, b.vertices[index].y)) {
            return false;
        }
    }
    return true;
}

// One frame of both implementations at `nowMs`: visibility, bounds and the
// drawn outline must agree exactly.
bool CompareFrame(ReferenceTrail& reference, EraserTrail& trail, cnote::InkOutline& referenceOutline,
    cnote::InkOutline& outline, std::int64_t nowMs) {
    constexpr float kTolerance = 0.25f;
    referenceOutline.vertices.clear();
    referenceOutline.polygonEnds.clear();
    outline.vertices.clear();
    outline.polygonEnds.clear();
    float referenceLeft = 0.0f, referenceTop = 0.0f, referenceRight = 0.0f, referenceBottom = 0.0f;
    float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
    const bool referenceAny = reference.Bounds(nowMs, &referenceLeft, &referenceTop, &referenceRight, &referenceBottom);
    const bool any = trail.Bounds(nowMs, &left, &top, &right, &bottom);
    reference.AppendOutline(nowMs, kTolerance, referenceOutline);
    trail.AppendOutline(nowMs, kTolerance, outline);
    if (reference.Visible(nowMs) != trail.Visible(nowMs) || referenceAny != any) {
        return false;
    }
    if (!any) {
        return referenceOutline.polygonEnds.empty() && outline.polygonEnds.empty();
    }
    return SameBits(referenceLeft, left) && SameBits(referenceTop, top) && SameBits(referenceRight, right)
        && SameBits(referenceBottom, bottom) && SameOutline(referenceOutline, outline);
}

struct RecordedSample {
    cnote::Vec2 position;
    std::int64_t time;
};

// A zigzag drag with a sharp corner every 20 samples, a duplicate report every
// 13th sample and a pause one third of the way in.
std::vector<RecordedSample> RecordedDrag(int count, std::int64_t stepMs) {
    std::vector<RecordedSample> samples;
    samples.reserve(static_cast<std::size_t>(count));
    std::int64_t pause = 0;
    cnote::Vec2 previous { 100.0f, 200.0f };
    for (int index = 0; index < count; ++index) {
        const int leg = index % 40;
        cnote::Vec2 point { 100.0f + (static_cast<float>(index) * 2.5f),
            200.0f + (static_cast<float>(leg < 20 ? leg : 40 - leg) * 5.0f) };
        if (index > 0 && index % 13 == 0) {
            point = previous;
        }
        samples.push_back(RecordedSample { point, (static_cast<std::int64_t>(index) * stepMs) + pause });
        previous = point;
        if (index == count / 3) {
            pause += 300;
        }
    }
    return samples;
}

bool SameTrail(const std::vector<RecordedSample>& samples, float radius, const std::string& what) {
    ReferenceTrail reference;
    EraserTrail trail;
    cnote::InkOutline referenceOutline;
    cnote::InkOutline outline;
    reference.Begin(samples.front().position, samples.front().time, radius);
    trail.Begin(samples.front().position, samples.front().time, radius);

    bool same = true;
    std::int64_t nextFrame = samples.front().time + 16;
    std::int64_t lastTime = samples.front().time;
    for (std::size_t index = 1; index < samples.size(); ++index) {
        reference.Add(samples[index].position, samples[index].time);
        trail.Add(samples[index].position, samples[index].time);
        lastTime = samples[index].time;
        while (nextFrame <= lastTime) {
            same = CompareFrame(reference, trail, referenceOutline, outline, nextFrame) && same;
            nextFrame += 16;
        }
    }
    reference.End();
    trail.End();
    for (std::int64_t now = lastTime + 16; now <= lastTime + EraserTrail::kDecayMs + 64; now += 16) {
        same = CompareFrame(reference, trail, referenceOutline, outline, now) && same;
    }
    Check(same, what);
    return same;
}

double Micros(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration<double, std::micro>(duration).count();
}

}  // namespace

int main() {
    constexpr float kRadius = 10.0f;

    // A resting eraser keeps its full disc at the head however long it rests.
    {
        EraserTrail trail;
        trail.Begin({ 100.0f, 50.0f }, 0, kRadius);
        float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
        Check(trail.Visible(5000) && trail.Bounds(5000, &left, &top, &right, &bottom)
                && Near(left, 90.0f) && Near(top, 40.0f) && Near(right, 110.0f) && Near(bottom, 60.0f),
            "the live head shows the eraser's full disc while resting");
        cnote::InkOutline outline;
        trail.AppendOutline(5000, 0.25f, outline);
        Check(!outline.polygonEnds.empty(), "the resting head draws");
    }

    // A fast drag shows a short comet: only the samples within kTaperMs of
    // the head have width, so the trail ends well before where the drag began.
    {
        EraserTrail trail;
        trail.Begin({ 0.0f, 0.0f }, 0, kRadius);
        for (int i = 1; i <= 40; ++i) {
            trail.Add({ 10.0f * static_cast<float>(i), 0.0f }, 16 * i);
        }
        float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
        Check(trail.Bounds(16 * 40, &left, &top, &right, &bottom), "the dragging trail has bounds");
        Check(left > 250.0f && right > 380.0f && Near(bottom - top, 2.0f * kRadius),
            "the trail tapers to nothing within its last samples (left=" + std::to_string(left)
                + " right=" + std::to_string(right) + ")");
    }

    // The same drag reported by a 1000 Hz mouse and a 125 Hz pen leaves the
    // same comet: a high report rate must not shrink it to the head's disc.
    {
        const auto dragLeft = [](int intervalMs) {
            EraserTrail trail;
            trail.Begin({ 0.0f, 0.0f }, 0, kRadius);
            for (int t = intervalMs; t <= 400; t += intervalMs) {
                trail.Add({ static_cast<float>(t), 0.0f }, t);
            }
            float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
            return trail.Bounds(400, &left, &top, &right, &bottom) ? left : 0.0f;
        };
        const float mouse = dragLeft(1);
        const float pen = dragLeft(8);
        Check(mouse < 330.0f && std::abs(mouse - pen) < kRadius,
            "the trail's length does not depend on the report rate (1 ms left=" + std::to_string(mouse)
                + " 8 ms left=" + std::to_string(pen) + ")");
    }

    // After release the trail decays within kDecayMs of its newest sample and
    // is forgotten, so the canvas stops animating.
    {
        EraserTrail trail;
        trail.Begin({ 0.0f, 0.0f }, 1000, kRadius);
        trail.Add({ 20.0f, 0.0f }, 1010);
        trail.End();
        Check(!trail.Active(), "release ends the live trail");
        Check(trail.Visible(1010 + EraserTrail::kDecayMs - 20), "the released trail is still fading just before the decay time");
        Check(!trail.Visible(1010 + EraserTrail::kDecayMs), "the released trail is gone at the decay time");
        cnote::InkOutline outline;
        trail.AppendOutline(1010 + EraserTrail::kDecayMs + 50, 0.25f, outline);
        Check(outline.polygonEnds.empty(), "a decayed trail draws nothing");
    }

    // Exact-output parity (PERF-026): trimming with a head index, the reused
    // centerline and the null traversal must reproduce the old sample set,
    // radii, bounds and outline bit for bit at every frame.
    {
        const std::vector<RecordedSample> fast = RecordedDrag(600, 1);
        const std::vector<RecordedSample> pen = RecordedDrag(60, 8);
        const std::vector<RecordedSample> coarse = RecordedDrag(200, 3);
        SameTrail(fast, 24.0f, "1 kHz drag matches the pre-PERF-026 trail exactly");
        SameTrail(pen, 10.0f, "125 Hz drag matches the pre-PERF-026 trail exactly");
        SameTrail(coarse, 6.0f, "3 ms drag with a 300 ms pause matches the pre-PERF-026 trail exactly");
    }

    // Two trails share the frame while the first decays, then the second one
    // ends: bounds and both outlines still have to match the reference.
    {
        ReferenceTrail reference;
        EraserTrail trail;
        cnote::InkOutline referenceOutline;
        cnote::InkOutline outline;
        reference.Begin({ 50.0f, 50.0f }, 0, 8.0f);
        trail.Begin({ 50.0f, 50.0f }, 0, 8.0f);
        bool same = true;
        for (int index = 1; index <= 40; ++index) {
            reference.Add({ 50.0f + (2.0f * static_cast<float>(index)), 50.0f + static_cast<float>(index % 7) }, index);
            trail.Add({ 50.0f + (2.0f * static_cast<float>(index)), 50.0f + static_cast<float>(index % 7) }, index);
        }
        reference.End();
        trail.End();
        reference.Begin({ 300.0f, 100.0f }, 40, 12.0f);
        trail.Begin({ 300.0f, 100.0f }, 40, 12.0f);
        for (int index = 1; index <= 40; ++index) {
            reference.Add({ 300.0f + (3.0f * static_cast<float>(index)), 100.0f + (5.0f * static_cast<float>(index % 5)) }, 40 + index);
            trail.Add({ 300.0f + (3.0f * static_cast<float>(index)), 100.0f + (5.0f * static_cast<float>(index % 5)) }, 40 + index);
        }
        for (std::int64_t now = 80; now <= 500; now += 8) {
            same = CompareFrame(reference, trail, referenceOutline, outline, now) && same;
        }
        Check(same, "concurrent decaying and live trails match the pre-PERF-026 trail exactly");
    }

    // A backdated report (pen and touch timestamps can arrive out of order
    // across devices) must not rewind the history: an older time is clamped to
    // the newest sample's time.  The old trim kept a different set for it, so
    // this asserts the trail stays well formed and bounded, and that the
    // reports behave exactly like their clamped, sorted sequence.
    {
        constexpr float kOutOfOrderRadius = 18.0f;
        std::vector<RecordedSample> reports;
        std::vector<RecordedSample> clamped;
        std::int64_t raw = 1000;
        std::int64_t newest = raw;
        int backdated = 0;
        for (int index = 0; index < 600; ++index) {
            const std::int64_t ordered = 1000 + (2 * static_cast<std::int64_t>(index));
            raw = ordered;
            if (index % 4 == 1) {
                raw -= 30;   // a late report from another device
            }
            if (index % 9 == 7) {
                raw -= 3;
            }
            const cnote::Vec2 position { 100.0f + (2.0f * static_cast<float>(index)),
                200.0f + (4.0f * static_cast<float>(index % 24)) };
            reports.push_back(RecordedSample { position, raw });
            if (!clamped.empty() && raw < clamped.back().time) {
                ++backdated;
            }
            newest = std::max(newest, raw);
            clamped.push_back(RecordedSample { position, newest });
        }

        EraserTrail trail;
        cnote::InkOutline outline;
        trail.Begin(reports.front().position, reports.front().time, kOutOfOrderRadius);
        for (std::size_t index = 1; index < reports.size(); ++index) {
            trail.Add(reports[index].position, reports[index].time);
        }
        bool wellFormed = true;
        std::size_t maxVertices = 0;
        for (std::int64_t now = clamped.front().time + 16; now <= clamped.back().time; now += 16) {
            float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
            const bool any = trail.Bounds(now, &left, &top, &right, &bottom);
            outline.vertices.clear();
            outline.polygonEnds.clear();
            trail.AppendOutline(now, 0.25f, outline);
            std::uint32_t previous = 0;
            for (const std::uint32_t end : outline.polygonEnds) {
                wellFormed = wellFormed && end >= previous && end <= outline.vertices.size();
                previous = end;
            }
            for (const cnote::Vec2& vertex : outline.vertices) {
                wellFormed = wellFormed && std::isfinite(vertex.x) && std::isfinite(vertex.y);
            }
            if (any) {
                wellFormed = wellFormed && std::isfinite(left) && std::isfinite(top) && std::isfinite(right)
                    && std::isfinite(bottom) && left <= right && top <= bottom;
            } else {
                wellFormed = wellFormed && outline.polygonEnds.empty();
            }
            maxVertices = std::max(maxVertices, outline.vertices.size());
        }
        Check(wellFormed && backdated > 0 && maxVertices > 500 && maxVertices < 4000,
            "out-of-order reports keep the live trail well formed and bounded (backdated="
                + std::to_string(backdated) + " vertices=" + std::to_string(maxVertices) + ")");
        // The clamp has to be exactly "older than the newest sample": the
        // reports fed out of order must draw what the same reports do when a
        // sorted caller supplies them, which the frozen reference implements.
        ReferenceTrail reference;
        cnote::InkOutline referenceOutline;
        reference.Begin(clamped.front().position, clamped.front().time, kOutOfOrderRadius);
        for (std::size_t index = 1; index < clamped.size(); ++index) {
            reference.Add(clamped[index].position, clamped[index].time);
        }
        bool same = true;
        for (std::int64_t now = clamped.front().time + 16; now <= clamped.back().time; now += 16) {
            same = CompareFrame(reference, trail, referenceOutline, outline, now) && same;
        }
        Check(same, "out-of-order reports draw exactly what their clamped, sorted times draw");
        trail.End();
        for (std::int64_t now = clamped.back().time; now <= clamped.back().time + EraserTrail::kDecayMs + 64; now += 16) {
            outline.vertices.clear();
            outline.polygonEnds.clear();
            trail.AppendOutline(now, 0.25f, outline);
        }
        Check(!trail.Visible(clamped.back().time + EraserTrail::kDecayMs) && outline.polygonEnds.empty(),
            "an out-of-order trail decays away like a sorted one");
    }

    // Steady state (PERF-026): a long 1 kHz drag painted at 60 Hz must stop
    // growing the sample history, the centerline scratch and the caller's
    // outline, so a frame allocates nothing.
    {
        constexpr float kSteadyRadius = 24.0f;
        constexpr int kFrameMs = 16;
        constexpr int kFrames = 300;
        EraserTrail trail;
        cnote::InkOutline outline;
        trail.Begin({ 200.0f, 300.0f }, 0, kSteadyRadius);
        std::uint64_t warmGrowths = 0;
        std::size_t warmVertexCapacity = 0;
        std::size_t warmPolygonCapacity = 0;
        std::size_t maxVertices = 0;
        std::size_t growthFrames = 0;
        std::size_t steadyGrowthFrames = 0;
        std::size_t frames = 0;
        double boundsUs = 0.0;
        double appendUs = 0.0;
        std::int64_t nextFrame = kFrameMs;
        for (int t = 1; t <= kFrames * kFrameMs; ++t) {
            const float s = static_cast<float>(t);
            const int leg = t % 48;
            trail.Add({ 200.0f + (s * 0.35f), 300.0f + (static_cast<float>(leg < 24 ? leg : 48 - leg) * 4.0f) }, t);
            if (t < nextFrame) {
                continue;
            }
            nextFrame += kFrameMs;
            float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
            const auto boundsStart = std::chrono::steady_clock::now();
            const bool any = trail.Bounds(t, &left, &top, &right, &bottom);
            const auto boundsEnd = std::chrono::steady_clock::now();
            outline.vertices.clear();
            outline.polygonEnds.clear();
            const std::size_t vertexCapacity = outline.vertices.capacity();
            const std::size_t polygonCapacity = outline.polygonEnds.capacity();
            const std::uint64_t growths = trail.FrameBufferGrowths();
            const auto appendStart = std::chrono::steady_clock::now();
            trail.AppendOutline(t, 0.25f, outline);
            const auto appendEnd = std::chrono::steady_clock::now();
            if (vertexCapacity != outline.vertices.capacity() || polygonCapacity != outline.polygonEnds.capacity()
                || growths != trail.FrameBufferGrowths()) {
                ++growthFrames;
                if (frames >= 40) {
                    ++steadyGrowthFrames;
                }
            }
            boundsUs += Micros(boundsEnd - boundsStart);
            appendUs += Micros(appendEnd - appendStart);
            maxVertices = std::max(maxVertices, outline.vertices.size());
            ++frames;
            if (frames == 40) {
                warmGrowths = trail.FrameBufferGrowths();
                warmVertexCapacity = outline.vertices.capacity();
                warmPolygonCapacity = outline.polygonEnds.capacity();
                Check(any, "the long drag has bounds");
            }
        }
        std::printf(
            "ERASER-TRAIL PERF-026 frames=%zu vertices max=%zu perFrame %.2f us: bounds=%.2f append=%.2f growthFrames=%zu steadyGrowthFrames=%zu\n",
            frames, maxVertices, (boundsUs + appendUs) / static_cast<double>(frames),
            boundsUs / static_cast<double>(frames), appendUs / static_cast<double>(frames), growthFrames,
            steadyGrowthFrames);
        Check(trail.FrameBufferGrowths() == warmGrowths
                && outline.vertices.capacity() == warmVertexCapacity
                && outline.polygonEnds.capacity() == warmPolygonCapacity,
            "a steady eraser-trail frame reuses the sample history, centerline and outline buffers");
        Check(steadyGrowthFrames == 0, "no frame after the first windowful grows a trail buffer");
        Check(maxVertices > 500 && maxVertices < 4500,
            "the drawn outline stays bounded by the taper window rather than the drag length (vertices="
                + std::to_string(maxVertices) + ")");
    }

    std::printf("SUMMARY failures=%d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
