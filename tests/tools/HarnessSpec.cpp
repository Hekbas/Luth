// A harness request that cannot run must say so: with IsActive false the normal app starts and never exits.

#include <doctest/doctest.h>

#include "luth/core/HarnessSpec.h"
#include "luth/core/diagnostics/JsonLogSink.h"
#include "luth/tools/ScreenshotHarness.h"

using namespace Luth;

TEST_CASE("HarnessSpec: --timing alone is refused, not run as the normal app [tools]")
{
    HarnessSpec s;
    s.scenePath  = "a.luth";
    s.timingPath = "t.json";
    CHECK_FALSE(s.IsActive());
    CHECK(s.RequestError() != nullptr);

    s.shotPath = "a.png";
    CHECK(s.IsActive());
    CHECK(s.RequestError() == nullptr);
}

TEST_CASE("HarnessSpec: an output without a scene is refused [tools]")
{
    HarnessSpec shot;  shot.shotPath   = "a.png";
    HarnessSpec bench; bench.benchPath = "b.json";
    CHECK(shot.RequestError() != nullptr);
    CHECK(bench.RequestError() != nullptr);
    shot.scenePath = bench.scenePath = "a.luth";
    CHECK(shot.RequestError() == nullptr);
    CHECK(bench.RequestError() == nullptr);
}

TEST_CASE("HarnessSpec: a launch with no harness output is not an error [tools]")
{
    HarnessSpec s;
    CHECK(s.RequestError() == nullptr);
    s.scenePath = "a.luth";
    CHECK(s.RequestError() == nullptr);

    // --bench records its own timings, so --timing beside it is redundant, not wrong.
    s.benchPath = "b.json"; s.timingPath = "t.json";
    CHECK(s.RequestError() == nullptr);
}

TEST_CASE("HarnessSpec: a harness run counts logged errors without --log [tools]")
{
    HarnessSpec s;
    CHECK_FALSE(s.CountsErrors());   // the normal app
    s.logPath = "l.json";
    CHECK(s.CountsErrors());

    HarnessSpec shot;
    shot.scenePath = "a.luth"; shot.shotPath = "a.png";
    CHECK(shot.CountsErrors());
}

TEST_CASE("JsonLogSink: errors are counted and flushed without a file [tools]")
{
    JsonLogSink sink;
    Log::AddSink(&sink);
    LH_CORE_WARN("JsonLogSink test: a warning");
    CHECK(sink.ErrorCount() == 0);
    LH_LOG(Shaders, error, "JsonLogSink test: an expected error");
    CHECK(sink.ErrorCount() == 1);
    CHECK(sink.Flush({}));
    LH_LOG(Shaders, error, "JsonLogSink test: after the flush");
    CHECK(sink.ErrorCount() == 1);
}

TEST_CASE("ScreenshotHarness: the camera wait counts only frames with nothing loading [tools]")
{
    ScreenshotHarness::CameraWait wait;
    for (int i = 0; i < 5000; ++i) REQUIRE_FALSE(wait.Expired(true));   // a first import outlasting 600 frames

    for (u32 i = 0; i < ScreenshotHarness::CameraWait::k_MaxFrames; ++i) REQUIRE_FALSE(wait.Expired(false));
    CHECK(wait.Expired(false));
    CHECK(wait.Expired(true));
}
