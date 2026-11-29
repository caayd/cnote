#pragma once

#include <cstdint>
#include <vector>

#include "Document.h"
#include "selection/InkOutline.h"

namespace cnote::ui {

// The eraser's fading trail, after Excalidraw's EraserTrail: a translucent
// comet in widget coordinates that follows an erase drag.  A point shrinks
// as it ages and is gone kDecayMs after it was sampled; the trail also tapers
// toward the tail over the kTaperMs before its newest sample, both eased out
// (1 - (1 - k)^4).  The taper is by time, not by sample count, so a 1000 Hz
// mouse draws the same comet as a 125 Hz pen and keeps every report for a
// smooth outline.  While the drag lasts its head keeps the full radius, so a
// resting eraser still shows its swept disc; after release the whole trail
// decays away.  Pure geometry over caller-supplied millisecond timestamps; a
// report older than the newest sample is clamped to it, so out-of-order device
// timestamps keep the history sorted and bounded.
class EraserTrail {
public:
    static constexpr std::int64_t kDecayMs = 200;
    // Excalidraw tapers over 10 samples, one per 60 Hz frame.
    static constexpr std::int64_t kTaperMs = 160;
    // Samples follow the pointer by 1 - kStreamline (Excalidraw's 0.2).
    static constexpr float kStreamline = 0.2f;

    // Starts a trail at `point`; a trail still in progress decays on its own.
    void Begin(Vec2 point, std::int64_t nowMs, float radius);
    void Add(Vec2 point, std::int64_t nowMs);
    // Releases the head: the trail now only decays.
    void End();

    [[nodiscard]] bool Active() const { return active_; }
    // Whether anything is left to draw at `nowMs` (drives the animation).
    [[nodiscard]] bool Visible(std::int64_t nowMs) const;
    // Bounds of what AppendOutline draws at `nowMs`; false when nothing.
    [[nodiscard]] bool Bounds(std::int64_t nowMs, float* left, float* top, float* right, float* bottom) const;
    // Appends the trail at `nowMs` and forgets trails that have decayed.
    void AppendOutline(std::int64_t nowMs, float tolerance, InkOutline& outline);

    // Heap growths by the reusable per-frame buffers (the sample history and
    // the outline's centerline scratch) over this object's life.  A steady
    // frame after the first windowful must not grow them (PERF-026 evidence).
    [[nodiscard]] std::uint64_t FrameBufferGrowths() const { return frameBufferGrowths_; }

private:
    struct Sample {
        Vec2 position {};
        std::int64_t time = 0;
    };
    struct Trail {
        // Samples in time order, newest last.  Everything before `fresh` is at
        // least kTaperMs behind the newest sample, so it draws at zero radius
        // and only the newest of them survives as the tail tip: trimming
        // advances `first` instead of erasing the prefix, and the forgotten
        // prefix is dropped in place only when the back needs room.
        std::vector<Sample> samples;
        std::size_t first = 0;
        std::size_t fresh = 0;   // oldest sample within kTaperMs of the newest
        float radius = 0.0f;
        bool head = false;   // the live trail: its newest sample keeps the full radius

        [[nodiscard]] std::size_t Count() const { return samples.size() - first; }
        [[nodiscard]] const Sample& At(std::size_t index) const { return samples[first + index]; }
    };

    [[nodiscard]] static float RadiusAt(const Trail& trail, std::size_t index, std::int64_t nowMs);
    [[nodiscard]] static bool TrailVisible(const Trail& trail, std::int64_t nowMs);
    // Moves the retained suffix to the front so the back has room again.
    void Compact(Trail& trail);

    std::vector<Trail> trails_;
    // Reused across trails and frames: AppendOutline fills it from the live
    // samples and AppendInkOutline reads it, so a frame adds no vectors.
    InkCenterline centerline_;
    bool active_ = false;   // trails_.back() is the live trail
    std::uint64_t frameBufferGrowths_ = 0;
};

}  // namespace cnote::ui
