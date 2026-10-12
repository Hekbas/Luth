// ViewHistory: the per-view reset event and history validity every temporal consumer obeys.

#include <doctest/doctest.h>

#include "luth/renderer/ViewHistory.h"

using namespace Luth;

namespace
{
    // One render: begin, then a consumer that asks and writes, as the passes do.
    bool Render(ViewHistory& h, u64 scene = 0, u64 request = 0, u64 settings = 0, bool cut = false,
                ViewHistory::Overrides ov = {})
    {
        h.Begin(scene, request, settings, cut, ov);
        const bool valid = h.Valid(HistoryChannel::Taa);
        h.Written(HistoryChannel::Taa);
        CHECK(h.End() == 0u);
        return valid;
    }
}

TEST_CASE("ViewHistory: a fresh view has no history, the next render does [history]")
{
    ViewHistory h;
    CHECK_FALSE(Render(h));
    CHECK((h.Reasons() & HistoryReset::Created) != 0u);
    CHECK(Render(h));
    CHECK(h.Reasons() == 0u);
    CHECK(Render(h));
}

TEST_CASE("ViewHistory: every reset source invalidates exactly one render [history]")
{
    ViewHistory h;
    Render(h); Render(h);
    CHECK_FALSE(Render(h, 0, 0, 0, /*cut*/ true));    CHECK(h.Reasons() == HistoryReset::Cut);
    CHECK(Render(h));
    CHECK_FALSE(Render(h, /*scene*/ 1));               CHECK(h.Reasons() == HistoryReset::Scene);
    CHECK(Render(h, 1));
    CHECK_FALSE(Render(h, 1, /*request*/ 7));          CHECK(h.Reasons() == HistoryReset::Request);
    CHECK(Render(h, 1, 7));
    CHECK_FALSE(Render(h, 1, 7, /*settings*/ 42));     CHECK(h.Reasons() == HistoryReset::Settings);
    CHECK(Render(h, 1, 7, 42));
    h.Request(HistoryReset::Realloc);
    CHECK_FALSE(Render(h, 1, 7, 42));                  CHECK(h.Reasons() == HistoryReset::Realloc);
    CHECK(Render(h, 1, 7, 42));
    CHECK(h.ResetCount() == 6u);
    CHECK(h.Generation() == 6u);
}

TEST_CASE("ViewHistory: a channel that skipped a render has no history [history]")
{
    ViewHistory h;
    for (int i = 0; i < 3; ++i) { h.Begin(0, 0, 0, false); h.Valid(HistoryChannel::SvgfGi); h.Written(HistoryChannel::SvgfGi); }
    h.Begin(0, 0, 0, false);   // GI off this render: no write
    h.Begin(0, 0, 0, false);
    CHECK_FALSE(h.Valid(HistoryChannel::SvgfGi));
}

TEST_CASE("ViewHistory: frames the view did not render do not invalidate it [history]")
{
    // Validity counts the view's own renders, not global frames, so a view the frame debugger renders every
    // sixth frame keeps converging. Begin is simply not called on the frames it skips.
    ViewHistory h;
    Render(h);
    CHECK(Render(h));
    CHECK(h.RenderIndex() == 2u);
    CHECK(h.Parity() == 0u);
}

TEST_CASE("ViewHistory: harness controls [history]")
{
    ViewHistory h;
    Render(h); Render(h);
    // mode 0: a cut is ignored (only a fresh view resets)
    CHECK(Render(h, 0, 0, 0, true, { 0, 0u }));
    // mode 2: reset every render
    CHECK_FALSE(Render(h, 0, 0, 0, false, { 2, 0u }));
    CHECK_FALSE(Render(h, 0, 0, 0, false, { 2, 0u }));
    // ignore mask keeps one channel's history through a reset
    Render(h);
    h.Begin(0, 0, 0, true, { 1, 1u << static_cast<u32>(HistoryChannel::Taa) });
    CHECK(h.Valid(HistoryChannel::Taa));
    CHECK_FALSE(h.Valid(HistoryChannel::Fog));
}

TEST_CASE("ViewHistory: writing without asking is reported [history]")
{
    ViewHistory h;
    h.Begin(0, 0, 0, false);
    h.Written(HistoryChannel::Fog);
    h.Valid(HistoryChannel::Taa); h.Written(HistoryChannel::Taa);
    CHECK(h.End() == (1u << static_cast<u32>(HistoryChannel::Fog)));
}

TEST_CASE("ViewHistory: a different resolving camera is a cut [history]")
{
    // The Game view and a standalone runtime follow the scene's active camera; switching it reprojects nothing.
    ViewHistory h;
    auto render = [&h](u64 scene, u64 camera, u64 cameraScene) {
        h.Begin(scene, 0, 0, false, {}, camera, cameraScene);
        const bool valid = h.Valid(HistoryChannel::Taa);
        h.Written(HistoryChannel::Taa);
        return valid;
    };
    CHECK_FALSE(render(1, 5, 1));
    CHECK(render(1, 5, 1));
    CHECK_FALSE(render(1, 9, 1));   CHECK(h.Reasons() == HistoryReset::Cut);
    CHECK(render(1, 9, 1));

    // A scene switch: the new scene's camera arrives a render ahead of its content epoch. One reset, the Scene one.
    CHECK(render(1, 4, 2));
    CHECK_FALSE(render(2, 4, 2));   CHECK(h.Reasons() == HistoryReset::Scene);
    CHECK(render(2, 4, 2));
}
