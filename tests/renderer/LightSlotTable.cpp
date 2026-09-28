// LightSlotTable invariants: ReSTIR history stores slot indices, so a slot must name the same light for as long as
// it lives, and a freed slot must not name a different light while history can still carry it.

#include <doctest/doctest.h>

#include "luth/renderer/lighting/LightSlotTable.h"

using namespace Luth;

namespace
{
    constexpr LocalLightType P = LocalLightType::Point;
    constexpr LocalLightType S = LocalLightType::Spot;

    // One frame of the gather: every listed light acquires, then absent ones retire.
    void Frame(LightSlotTable& t, u64 frame, std::initializer_list<u32> points)
    {
        for (u32 e : points) t.Acquire(e, P, frame);
        t.Retire(frame);
    }
}

TEST_CASE("LightSlots: removing a light keeps every other light's slot [lighting]")
{
    LightSlotTable t;
    Frame(t, 0, { 10, 11, 12, 13 });
    const u32 s11 = t.Find(11, P), s12 = t.Find(12, P), s13 = t.Find(13, P);

    Frame(t, 1, { 11, 12, 13 });   // light 10 removed
    CHECK(t.Find(10, P) == LightSlotTable::k_None);
    CHECK(t.Find(11, P) == s11);
    CHECK(t.Find(12, P) == s12);
    CHECK(t.Find(13, P) == s13);
}

TEST_CASE("LightSlots: a freed slot is not reused inside the quarantine [lighting]")
{
    LightSlotTable t;
    Frame(t, 0, { 10, 11 });
    const u32 freed = t.Find(10, P);
    Frame(t, 1, { 11 });           // 10 leaves at frame 1

    for (u64 f = 2; f < 1 + LightSlotTable::k_QuarantineFrames; ++f)
    {
        Frame(t, f, { 11, 20 + u32(f) });   // a new light each frame
        CHECK(t.Find(20 + u32(f), P) != freed);
    }
    // Past the quarantine the slot is free for a newcomer.
    const u64 after = 1 + LightSlotTable::k_QuarantineFrames;
    t.Acquire(99, P, after);
    CHECK(t.Find(99, P) == freed);
}

TEST_CASE("LightSlots: a light that returns inside the quarantine gets a fresh slot [lighting]")
{
    LightSlotTable t;
    Frame(t, 0, { 10, 11 });
    const u32 old = t.Find(10, P);
    Frame(t, 1, { 11 });
    Frame(t, 2, { 10, 11 });
    CHECK(t.Find(10, P) != old);
    CHECK(t.Find(10, P) != t.Find(11, P));
}

TEST_CASE("LightSlots: point and spot on one entity are distinct, acquire is idempotent per frame [lighting]")
{
    LightSlotTable t;
    const u32 a = t.Acquire(7, P, 0);
    const u32 b = t.Acquire(7, S, 0);
    CHECK(a != b);
    CHECK(t.Acquire(7, P, 0) == a);   // a second view's gather in the same frame
    t.Retire(0);
    t.Retire(0);
    CHECK(t.Find(7, P) == a);
    CHECK(t.Find(7, S) == b);
    CHECK(t.Size() == 2);
}

TEST_CASE("LightSlots: reset forgets every slot [lighting]")
{
    LightSlotTable t;
    Frame(t, 0, { 10, 11, 12 });
    t.Reset();
    CHECK(t.Size() == 0);
    CHECK(t.Find(11, P) == LightSlotTable::k_None);
    Frame(t, 1, { 12 });
    CHECK(t.Find(12, P) == 0);
}
