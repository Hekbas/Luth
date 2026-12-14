#include <doctest/doctest.h>

#include "luth/renderer/AutoExposure.h"

#include <array>

using namespace Luth;

namespace
{
    // A view whose meter writes a reading every render and whose CPU sees it three renders later, as the ring does.
    struct View
    {
        AutoExposure::PreExposure step;
        std::array<AutoExposure::Readback, 3> ring{};
        u64 render = 0;

        // meter(preExposureEV) is the EV the GPU reads when the image was pre-exposed for it.
        template<typename Meter>
        void Render(const SceneEnvironment::Exposure& s, Meter meter, bool reset = false, bool fresh = false)
        {
            ++render;
            auto& slot = ring[render % 3];
            AutoExposure::Step(step, s, &slot, render, reset, fresh);
            const f32 ev = meter(step.ev);
            slot = { ev, ev, 1u, static_cast<u32>(render) };
        }
    };

    SceneEnvironment::Exposure AutoAt(f32 ev)
    {
        SceneEnvironment::Exposure s;
        s.mode = SceneEnvironment::Exposure::Mode::Auto;
        s.ev100 = ev;
        return s;
    }
}

TEST_CASE("AutoExposure: the pre-exposure starts at the scene's EV, inside the adaptation range [renderer]")
{
    View v;
    v.Render(AutoAt(40.0f), [](f32) { return 16.0f; }, true, true);
    CHECK(v.step.ev == 16.0f);
    CHECK(v.step.settling);
}

TEST_CASE("AutoExposure: the pre-exposure follows the adapted EV in half stops, with hysteresis [renderer]")
{
    View v;
    const auto s = AutoAt(8.0f);
    for (int i = 0; i < 8; ++i) v.Render(s, [](f32) { return 8.0f; }, i == 0, i == 0);
    CHECK(v.step.ev == 8.0f);

    u32 changes = 0;
    auto run = [&](f32 ev) { const f32 before = v.step.ev; v.Render(s, [ev](f32) { return ev; }); changes += v.step.ev != before; };
    for (int i = 0; i < 60; ++i) run(i & 1 ? 8.24f : 8.26f);   // noise across a rounding edge
    for (int i = 0; i < 60; ++i) run(i & 1 ? 8.49f : 7.51f);
    CHECK(changes == 0);

    for (int i = 0; i <= 400; ++i)   // a slow ramp of four stops takes eight steps, never more than half a stop behind
    {
        run(8.0f + 0.01f * f32(i));
        CHECK(std::abs(v.step.ev - (8.0f + 0.01f * f32(i))) < 0.55f);
        CHECK(v.step.ev == AutoExposure::Quantise(v.step.ev));
    }
    CHECK(changes <= 9);
}

TEST_CASE("AutoExposure: a fresh view keeps snapping until the meter agrees with the pre-exposure it read under [renderer]")
{
    // The image clips 10 stops above its pre-exposure: a scene 20 stops brighter cannot be read in one go.
    auto s = AutoAt(-4.0f);
    auto clipped = [](f32 ev) { return std::min(16.0f, ev + 10.0f); };
    View v;
    v.Render(s, clipped, true, true);
    u32 settledAt = 0;
    for (u32 i = 1; i < 30 && !settledAt; ++i) { v.Render(s, clipped); if (!v.step.settling) settledAt = i; }
    CHECK(v.step.ev == 16.0f);
    CHECK(settledAt >= 6);    // two round trips at least
    CHECK(settledAt <= 12);
}

TEST_CASE("AutoExposure: a cut keeps the running value, a scene load does not read the old scene [renderer]")
{
    View v;
    const auto s = AutoAt(10.0f);
    for (int i = 0; i < 10; ++i) v.Render(s, [](f32) { return 4.0f; }, i == 0, i == 0);
    REQUIRE(v.step.ev == 4.0f);
    REQUIRE_FALSE(v.step.settling);

    v.Render(s, [](f32) { return 4.0f; }, true, false);
    CHECK(v.step.ev == 4.0f);
    CHECK(v.step.settling);
    for (int i = 0; i < 6; ++i) v.Render(s, [](f32) { return 4.0f; });
    CHECK_FALSE(v.step.settling);

    v.Render(s, [](f32) { return 10.0f; }, true, true);
    CHECK(v.step.ev == 10.0f);
    for (int i = 0; i < 6; ++i) { v.Render(s, [](f32) { return 10.0f; }); CHECK(v.step.ev == 10.0f); }   // 4 is never taken
}

TEST_CASE("AutoExposure: only new content or a first render gives up the eye; a resized view starts from the old one [renderer]")
{
    View v;
    const auto s = AutoAt(14.0f);
    v.Render(s, [](f32) { return 5.0f; }, true, true);
    CHECK(v.step.fresh);
    CHECK(v.step.eye == 14.0f);
    for (int i = 0; i < 8; ++i) v.Render(s, [](f32) { return 5.0f; });
    CHECK_FALSE(v.step.fresh);
    v.Render(s, [](f32) { return 5.0f; }, true, false);   // a debug view or a cut
    CHECK_FALSE(v.step.fresh);
    CHECK(v.step.eye == 5.0f);

    View resized;
    resized.step.eye = v.step.eye;
    resized.step.carried = true;
    resized.Render(s, [](f32) { return 5.0f; }, true, true);
    CHECK(resized.step.ev == 5.0f);
    resized.Render(s, [](f32) { return 5.0f; }, true, true);   // a scene load right after is new content again
    CHECK(resized.step.ev == 14.0f);
}

// The eye adapts at 1/s and ten frames a second, the slowest this has to hold for, or snaps to every image.
TEST_CASE("AutoExposure: a path traced view does not chase its own convergence [renderer]")
{
    for (const bool frozen : { false, true })
    {
        AutoExposure::PreExposure s;
        const auto settings = AutoAt(8.0f);
        AutoExposure::Readback reading{};
        u32 restarts = 0;
        u64 since = 1;   // the render the accumulation last restarted on
        for (u64 r = 1; r < 600; ++r)
        {
            const f32 before = s.ev;
            AutoExposure::Step(s, settings, &reading, r, r == 1, r == 1,
                               frozen ? AutoExposure::k_PathTraceFrozenTolerance : AutoExposure::k_PathTraceTolerance);
            if (r > 1 && s.ev != before) { ++restarts; since = r; }
            const f32 target = 11.0f - 3.0f / std::sqrt(f32(r - since + 1));   // noise hides three stops of the mean at first
            const f32 ev = frozen || s.settling ? target : reading.adaptedEV + (target - reading.adaptedEV) * 0.095f;
            reading = { ev, target, 1u, static_cast<u32>(r) };
        }
        CHECK(restarts <= 1);
        CHECK_FALSE(s.settling);
    }
}

TEST_CASE("AutoExposure: an unreadable reading changes nothing [renderer]")
{
    View v;
    const auto s = AutoAt(6.0f);
    v.Render(s, [](f32) { return std::nanf(""); }, true, true);
    for (int i = 0; i < 6; ++i) v.Render(s, [](f32) { return std::nanf(""); });
    CHECK(v.step.ev == 6.0f);
}

TEST_CASE("SceneEnvironment: the emitter power floor is judged at the darkest exposure the view can reach [renderer]")
{
    auto s = AutoAt(14.0f);
    CHECK(s.DarkestEV100() == s.minEV100);
    s.mode = SceneEnvironment::Exposure::Mode::Manual;
    CHECK(s.DarkestEV100() == 14.0f);
}
