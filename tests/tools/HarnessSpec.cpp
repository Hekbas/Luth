// A harness request that cannot run must say so: with IsActive false the normal app starts and never exits.

#include <doctest/doctest.h>

#include "luth/core/HarnessSpec.h"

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
