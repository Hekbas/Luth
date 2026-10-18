// DeformPlan: when a wind-deformable BLAS may skip its deform, refit and TLAS rebuild.

#include <doctest/doctest.h>

#include "luth/renderer/DeformPlan.h"

using namespace Luth;

namespace
{
    // One render frame with one vote per instance sharing the BLAS; returns whether it deforms.
    bool Frame(DeformPlan& p, u32 frame, std::initializer_list<bool> votes, u32 epoch = 0)
    {
        for (bool v : votes) p.Vote(frame, v);
        p.Settle(frame, epoch);
        p.Settle(frame, epoch);   // idempotent: a second planner in the frame changes nothing
        return p.Deforms(frame);
    }
}

TEST_CASE("DeformPlan: a static pose deforms once per region, then settles [deform]")
{
    DeformPlan p;
    CHECK(Frame(p, 10, { true }));
    CHECK(Frame(p, 11, { true }));
    CHECK_FALSE(Frame(p, 12, { true }));
    CHECK_FALSE(Frame(p, 13, { true }));
}

TEST_CASE("DeformPlan: wind on deforms every frame, wind off settles again after two [deform]")
{
    DeformPlan p;
    Frame(p, 0, { true }); Frame(p, 1, { true });
    CHECK_FALSE(Frame(p, 2, { true }));
    CHECK(Frame(p, 3, { false }));
    CHECK(Frame(p, 4, { false }));
    CHECK(Frame(p, 5, { true }));
    CHECK(Frame(p, 6, { true }));
    CHECK_FALSE(Frame(p, 7, { true }));
}

TEST_CASE("DeformPlan: one moving instance keeps a shared BLAS deforming [deform]")
{
    DeformPlan p;
    for (u32 f = 0; f < 6; ++f) CHECK(Frame(p, f, { true, false, true }));
    CHECK(Frame(p, 6, { true, true, true }));
    CHECK(Frame(p, 7, { true, true, true }));
    CHECK_FALSE(Frame(p, 8, { true, true, true }));
}

TEST_CASE("DeformPlan: a frame the plan did not reach deforms [deform]")
{
    DeformPlan p;
    Frame(p, 0, { true }); Frame(p, 1, { true });
    CHECK_FALSE(Frame(p, 2, { true }));
    CHECK(p.Deforms(3));                 // no vote, no settle
    p.Vote(4, true);
    CHECK(p.Deforms(4));                 // voted but not settled
    p.Settle(4, 0);
    CHECK_FALSE(p.Deforms(4));
}

TEST_CASE("DeformPlan: a deform shader reload resets a settled pose [deform]")
{
    DeformPlan p;
    Frame(p, 0, { true }); Frame(p, 1, { true });
    CHECK_FALSE(Frame(p, 2, { true }));
    CHECK(Frame(p, 3, { true }, 1));
    CHECK(Frame(p, 4, { true }, 1));
    CHECK_FALSE(Frame(p, 5, { true }, 1));
}
