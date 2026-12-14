#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/scene/SceneEnvironment.h"

#include <algorithm>
#include <cmath>

// CPU side of auto exposure: which EV100 a view's pre-exposure stands for. The GPU meters and adapts every frame and
// the composite shows that value at once; the pre-exposure only has to keep radiance in fp16 range, so it follows the
// value read back a few frames later, in half-stop steps. see arch/rendering-pipeline.md "Auto exposure"
namespace Luth::AutoExposure
{
    inline constexpr f32 k_Step = 0.5f;   // stops per pre-exposure step
    // The path tracer restarts on every pre-exposure change, and its first noisy samples meter darker than the
    // converged image: following it closely would restart it forever. It does need some following, because its firefly
    // clamp acts on pre-exposed values. With a frozen clock the eye snaps to every noisy image, so it gets more room.
    inline constexpr f32 k_PathTraceTolerance       = 2.0f;
    inline constexpr f32 k_PathTraceFrozenTolerance = 4.0f;

    // Mirrors ExposureReadback in exposure_adapt.slang: one per frame in flight, host-mapped.
    struct Readback
    {
        f32 adaptedEV   = 0.0f;
        f32 targetEV    = 0.0f;
        u32 metered     = 0;
        u32 renderIndex = 0;   // ViewHistory::RenderIndex of the render that wrote it; 0 = never written
    };
    static_assert(sizeof(Readback) == 16, "Readback must match ExposureReadback in exposure_adapt.slang");

    struct PreExposure
    {
        f32  ev       = 0.0f;    // EV100 the pre-exposure stands for, a multiple of k_Step
        f32  eye      = 0.0f;    // last known adapted EV100; a render with no eye state and nothing to meter shows it
        bool started  = false;
        bool carried  = false;   // eye comes from the resources this view had before a resize
        bool fresh    = true;    // this render starts over from eye: the GPU state says nothing
        // After a reset the eye snaps to its target until a reading taken under the current pre-exposure agrees with
        // it: a pre-exposure far from the new content clips the image the meter reads, so one snap is not enough.
        bool settling = true;
        u64  resetAt  = 0;       // readings from renders before it describe other content
        u64  movedAt  = 0;       // first render that used ev
        Readback last{};
    };

    inline f32 Quantise(f32 ev) { return std::round(ev / k_Step) * k_Step; }

    inline f32 StartEV(const SceneEnvironment::Exposure& s)
    {
        return std::clamp(s.ev100, std::min(s.minEV100, s.maxEV100), std::max(s.minEV100, s.maxEV100));
    }

    // Once per render, before anything is pre-exposed. `reset`: the view's exposure history is invalid. `fresh`: the
    // content is new as well (first render, scene load), so the running value says nothing; a camera cut keeps it.
    // `tolerance`: how far, in stops, the adapted value may leave the pre-exposure's before that moves.
    inline void Step(PreExposure& s, const SceneEnvironment::Exposure& settings, const Readback* reading,
                     u64 renderIndex, bool reset, bool fresh, f32 tolerance = k_Step)
    {
        if (reset || !s.started)
        {
            s.fresh = fresh || !s.started;
            if (s.fresh)
            {
                if (!s.carried) s.eye = StartEV(settings);
                s.carried = false;
                s.ev      = Quantise(s.eye);
                s.movedAt = renderIndex;
            }
            s.started  = true;
            s.settling = true;
            s.resetAt  = renderIndex;
        }
        else s.fresh = false;
        if (!reading || reading->renderIndex == 0 || reading->renderIndex < s.resetAt
            || reading->renderIndex <= s.last.renderIndex || !std::isfinite(reading->adaptedEV))
            return;
        s.last = *reading;
        s.eye  = reading->adaptedEV;
        // The tolerance is the hysteresis: rounding leaves the value at most half a step away, so it takes at least
        // another half step of adaptation to move again.
        if (std::abs(reading->adaptedEV - s.ev) >= tolerance)
        {
            s.ev      = Quantise(reading->adaptedEV);
            s.movedAt = renderIndex;
        }
        else if (reading->renderIndex >= s.movedAt)
            s.settling = false;
    }
}
