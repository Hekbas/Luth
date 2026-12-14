#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // Render overrides that exist only for the quality harness (--set harness.<field>=<value>).
    //
    // Per-source scales: rendering one source at a time in both the realtime path and the path tracer is
    // how energy is attributed. The isolated captures must sum to the combined one, and a source that
    // disagrees with the reference on its own names the culprit.
    //
    // invariant: written on the main thread only between frames (App applies --set before the first one,
    // sequence events between stages), read by LightGatherer, EmissiveLightGatherer, MaterialSystem and the
    // post chain. Never serialized to render.json, so a capture cannot leave a project with its sun off.
    struct HarnessRenderSettings
    {
        f32 sun      = 1.0f;   // directional light intensity
        f32 local    = 1.0f;   // point + spot intensity
        f32 emissive = 1.0f;   // material emission strength, surface and emissive-triangle lights alike
        f32 sky      = 1.0f;   // environment: the visible sky and every sky lookup that lights the scene
        // Every emitter at once (lights, emission, sky), applied to the source values before pre-exposure.
        // With evOffset = log2(scale) the exposed image must not change: the scale-invariance gate.
        f32 scale    = 1.0f;
        f32 evOffset = 0.0f;   // added to the scene's EV100

        // Bumped when the capture warmup (re)starts, i.e. once streaming has settled: part of the path tracer's
        // reset hash, so a reference never averages in frames rendered before its textures or sky existed. It also
        // clears the radiance cache.
        // Not a --set field.
        u32 accumEpoch = 0;

        // Synthetic HDR image fed to bloom + composite in place of scene colour, so the display chain is
        // scored on a known input. 0 off, 1 uniform field, 2 neutral grey ramp, 3 saturated ramp.
        i32 inject = 0;

        // Negative controls for the light-slot gate. denseLightSlots rebuilds the slot table every frame (removing a
        // light renames every later one); slotQuarantine >= 0 overrides the freed-slot quarantine (0 = reuse at once).
        bool denseLightSlots = false;
        i32  slotQuarantine  = -1;

        // History-reset negative controls (ViewHistory::Overrides): historyReset 1 normal, 0 never (only a fresh
        // view starts empty), 2 every render; historyIgnore is a HistoryChannel bit mask that keeps its history
        // through a reset. sceneProbe registers a scene-global probe buffer the sequence reads back.
        i32  historyReset  = 1;
        u32  historyIgnore = 0;
        bool sceneProbe    = false;

        // Picks an independent random stream for the warmup's seed restart (sampling seeds, TAA jitter, PT): the
        // multi-seed estimator gates average over salts instead of trusting one draw. 0 = the default stream.
        u32  seedSalt      = 0;

        // Sub-pixel jitter for the temporal gates. jitter 0 renders un-jittered (denoiser noise without TAA edge
        // aliasing); jitterPhases > 0 cycles an N-phase Halton(2,3) even with TAA off (--accumulate); jitterMvControl
        // drops the previous jitter from the de-jitter so motion vectors keep it: the zero-motion gate's negative control.
        i32  jitter          = 1;
        u32  jitterPhases    = 0;
        bool jitterMvControl = false;
        bool taaNoClip       = false;   // TAA blends history unclamped: the ghost metric's negative control
        bool taaHoldTrail    = false;   // TAAU keeps held highlights while the camera moves: the trail gate's negative control
        bool gtaoNoChange    = false;   // AO history ignores a moved occluder: that gate's negative control
        bool taaNoHold       = false;   // TAAU holds no highlights: the upscaler energy gate's negative control

        // Finite-scrub gate. injectNonFinite writes a 4x4 block at the view centre into scene colour (the path
        // tracer's sample in PT mode) every frame: 1 NaN, 2 +Inf, 3 finite zeros (the run a scrubbed NaN must
        // equal). noScrub turns every scrub off: the negative control, NaN then spreads through TAA and bloom.
        i32  injectNonFinite = 0;
        bool noScrub         = false;

        // Fill the packed denoiser guides even when no denoiser reads them, for --dump GuideViewZ / GuideNormalRoughness.
        // Set it at launch: the images get their full size when the view is created.
        bool denoiseGuides   = false;

        static HarnessRenderSettings& Get() { static HarnessRenderSettings s; return s; }
    };
}
