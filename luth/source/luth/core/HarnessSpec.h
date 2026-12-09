#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/platform/Window.h"

#include <filesystem>
#include <string>
#include <vector>

namespace Luth
{
    // Offscreen tooling request parsed from argv by App::ParseCommandLineArgs. Drives two independent
    // jobs that share a scene, a camera and an offscreen window: PNG capture (--shot) and frame-time
    // benchmarking (--bench). Either alone is valid; both together capture and measure in one run.
    //
    // warmupFrames exists because TAA, ReSTIR and the volumetric resolve all accumulate temporally: a
    // single-frame capture is noise, and a benchmark window opened before convergence measures the
    // ramp rather than steady state. Jitter and history are keyed per-FrameTargets in ViewResources,
    // so the harness view converges on its own without disturbing any other view.
    struct HarnessSpec
    {
        std::filesystem::path scenePath;
        std::filesystem::path shotPath;
        std::filesystem::path logPath;
        std::filesystem::path benchPath;
        // Per-pass GPU ms + CPU stage times over the second half of a capture's warmup (--timing), so a
        // quality run records its own cost without turning into a --bench run.
        std::filesystem::path timingPath;
        // Environment HDR override (--env). Closed-form fixtures need a known sky, e.g. a uniform white one
        // for the absolute furnace, instead of whatever textures/environment.hdr the project ships.
        std::filesystem::path envPath;

        // Quality scoring. hdrPath dumps the LINEAR scene colour, which is the only image worth
        // measuring: the tonemap clips a firefly to white in both the test and the reference, so a
        // comparison of display-encoded PNGs reads near-zero error exactly where the noise is. The PNG
        // from --shot stays the human-viewable output. see tools/ImageMetrics.h
        std::filesystem::path hdrPath;
        std::filesystem::path comparePath;    // reference .hdr to score against
        std::filesystem::path metricsPath;    // scores as JSON
        std::filesystem::path errorMapPath;   // false-colour per-pixel relative error, PNG

        // Closed-form gate (--expect <luminance>): scored against what physics dictates, not another
        // render. --roi cx,cy,r restricts every metric to a disc (UV centre, radius in image heights).
        f32 expectLum = -1.0f;
        // --hdr-exposed: --hdr / metrics read the pre-exposed buffer as the display transform receives it,
        // instead of absolute nits.
        bool hdrExposed = false;
        // Display-chain scoring of the 8-bit output (--ldr-metrics): neutrality, monotonicity and code
        // values of a synthetic ramp injected with --set harness.inject=N. see common/harness_inject.slang
        std::filesystem::path ldrMetricsPath;

        // Frame sequence (--sequence out.json): after warmup, seqFrames consecutive linear-HDR frames are
        // scored for temporal noise on a static view and for response to scripted events
        // (--seq-event <frame>:<lights-off|lights-on|sun-off|sun-on|ev-up|ev-down>). An event applies between frames,
        // so the measured response includes the engine's own Game/Render pipelining latency. History events:
        // cut:<ex,ey,ez,tx,ty,tz[,fov]> (camera jump with a cut), move:<...> (jump without one), reset (cut in place),
        // reset-scene (Scene::RequestHistoryReset), resize:<W>x<H>, scene:<path>, set:<render key or scene address>=<value>,
        // trim (force-evict unreferenced assets), stream-ok (allow streaming from here on: lifetime stress only),
        // teleport:<tag>,x,y,z (Scene::MarkTeleported), warp:<tag>,x,y,z (same jump, unmarked), camera:<tag> (switch).
        // Asset streaming during a sequence is an error.
        std::filesystem::path sequencePath;
        u32 seqFrames = 60;
        std::vector<std::pair<u32, std::string>> seqEvents;
        // --seq-post-taa scores the image the post chain reads (after TAA) instead of scene colour; --seq-dump <dir>
        // writes every sequence frame from --seq-dump-from on as <dir>/frame_NNN.pfm, for per-pixel comparisons.
        bool seqPostTaa = false;
        std::filesystem::path seqDumpDir;
        u32 seqDumpFrom = 0;
        // --seq-dump-ids <dir>: every sequence frame's EntityID buffer as <dir>/ids_NNN.bin (u32 w, u32 h, w*h u32), the
        // exact per-pixel visibility the culling gate compares between runs, and its depth as <dir>/depth_NNN.bin (f32).
        std::filesystem::path seqDumpIdsDir;

        // --camera ex,ey,ez,tx,ty,tz,fovDeg: an explicit eye/target/vertical-FOV that wins over the scene's
        // Camera entity, so one scene can carry several reference viewpoints without editing its content.
        bool  hasCamera = false;
        f32   camEye[3] = {}, camTarget[3] = {}, camFovDeg = 60.0f;
        f32   camNear = 0.05f;   // --near: near plane of --camera and the cut / move events, in metres
        bool  grid    = false;   // --grid on: keep the editor grid in the LDR output

        // --dump <NamedTexture>=<out.hdr|out.bin>: read back an engine texture after the capture frame and log its
        // per-channel mean, e.g. SvgfSpecMoments0 whose .z is the reflection history length. .bin holds the decoded
        // texels as they are (u32 w, u32 h, w*h*4 f32); RGBE drops sign, alpha and precision.
        std::vector<std::pair<std::string, std::filesystem::path>> dumps;

        // --shade <N>: capture a debug ShadeMode (e.g. a raw GI/DI/reflection channel) as linear HDR.
        i32 shadeMode = -1;
        f32 roiCx = 0.5f, roiCy = 0.5f, roiR = 0.0f;

        // Hold the capture until the path tracer has accumulated this many samples. 0 = capture on the
        // --frames schedule instead. Sturdier than counting frames because it reads the accumulator
        // rather than assuming samplesPerFrame, and a reset mid-run cannot be mistaken for progress.
        u32 spp = 0;

        // --reference: the unbiased path-traced oracle. Firefly clamp off and a depth cap far past where
        // Russian roulette terminates, so nothing the realtime path also clamps can cancel in a comparison.
        // Applied before --set, so a depth-matched bake (--set pathTrace.maxBounces=2) still wins.
        bool reference = false;
        static constexpr u32 k_ReferenceMaxBounces = 256;

        u32 width        = 1280;
        u32 height       = 720;
        u32 warmupFrames = 32;
        u32 benchFrames  = 300;
        // --bench-stats: also capture per-pass pipeline statistics (primitives) and the cull counters. Queries cost a
        // little GPU time, so timing runs leave it off.
        bool benchStats  = false;

        // Benchmarks want Immediate: Mailbox couples frame pacing to the presentation engine, which
        // shows up as acquire stall rather than as the render work we are trying to measure.
        PresentMode presentMode = PresentMode::Default;
        // --present-sync: present in the submitting frame instead of one frame late (A/B control for the deferral).
        bool presentSync = false;

        // Let the run's imports write beside the sources (.mat files, sidecars, bakes), as the editor does. Off by
        // default: a capture measures a project and must leave its files as it found them.
        bool importAssets = false;

        // --default-settings: skip the project's saved render settings (git-ignored editor state), so a closed-form
        // fixture reads the same in every checkout. --set still applies on top.
        bool defaultSettings = false;

        // Half-resolution overrides for the RT channels (--half). -1 leaves the built-in default alone;
        // 0/1 force it. Exists so an A/B runs against one binary under one set of machine conditions,
        // which is the only way to compare when something else on the box is also using the GPU.
        i8 halfDi = -1, halfGi = -1, halfRefl = -1;

        // Determinism controls. Both default to the reproducible setting whenever the harness is active,
        // because a capture exists to be compared against another capture.
        //
        // Wind is procedural vertex deformation phased on time (deform.slang), enabled by default at
        // strength 0.5, so leaving it on makes two runs bend the same mesh differently and smears a
        // progressive reference bake across the accumulation. --wind on opts back in.
        //
        // timeStep pins Time's clock (see Time::SetFixedDelta): 0 freezes time so wind, gusts and film
        // grain land identically, while TAA jitter / ReSTIR / SVGF keep converging because they index
        // on frame count, not seconds. A positive value advances time reproducibly instead, for
        // measuring temporal stability under motion. Negative restores the live wall clock.
        bool wind     = false;
        f32  timeStep = 0.0f;

        // Volumetric fog stays off unless asked for: the stock density swallows an auto-framed scene.
        // --fog on defers to the saved ViewRenderSettings instead of forcing it either way.
        bool fog = false;

        // --set overrides, applied in order. <section>.<field>=<value> is a render setting, applied after
        // <project>/.luth/render.json loads; <entity>:<Component>.<field>=<value> (or scene:environment.<field>)
        // is a scene property, applied after the scene loads (see reflection/PropertyAccess.h). An unknown key
        // is fatal, so a typo in a sweep script cannot quietly measure the default and report it as a result.
        std::vector<std::string> overrides;

        static bool IsSceneOverride(const std::string& assignment)
        {
            return assignment.substr(0, assignment.find('=')).find(':') != std::string::npos;
        }

        // --accumulate N: the frozen jittered reference. TAA off, an N-phase Halton jitter, and the capture is the mean
        // of N consecutive frames of scene colour: a supersampled image of the same signal, at the capture's resolution.
        u32 accumulate = 0;

        bool WantsCapture()   const { return !shotPath.empty() || !hdrPath.empty() || !ldrMetricsPath.empty()
                                          || !sequencePath.empty() || WantsMetrics(); }
        bool WantsSequence()  const { return !sequencePath.empty(); }
        bool WantsMetrics()   const { return !comparePath.empty() || expectLum > 0.0f; }
        bool WantsBenchmark() const { return !benchPath.empty(); }
        bool WantsTiming()    const { return !timingPath.empty() && benchPath.empty(); }

        // Why this request cannot run, or null. A harness flag whose partner is missing would otherwise leave IsActive
        // false and start the normal app, which never exits: an unattended caller hangs.
        const char* RequestError() const
        {
            const bool output = WantsCapture() || WantsBenchmark();
            if (!output && WantsTiming())
                return "--timing needs a capture output (--shot, --hdr, --ldr-metrics, --sequence, --compare or --expect)";
            if (output && scenePath.empty()) return "a capture or benchmark needs --scene";
            return nullptr;
        }

        // A harness run exits 2 on a logged error whether or not it writes the log: a caller that forgets --log must not
        // read a run with a shader that failed to compile as clean.
        bool CountsErrors() const { return IsActive() || !logPath.empty(); }

        // Gates scene load, offscreen window sizing and the harness objects; both jobs need all three.
        bool IsActive() const { return !scenePath.empty() && (WantsCapture() || WantsBenchmark()); }
    };
}
