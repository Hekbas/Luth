// Per-triangle means of an emissive map: what a triangle light emits has to be the mean of the texels a ray hit reads
// on that triangle, not the mean of the whole map.

#include <doctest/doctest.h>

#include "luth/renderer/lighting/EmissiveTriangleMeans.h"
#include "luth/renderer/resources/Model.h"

#include <limits>
#include <vector>

using namespace Luth;

namespace
{
    // Black left half, white right half.
    EmissiveTexels HalfMap(u32 size)
    {
        std::vector<u8> px(size_t(size) * size * 4, 255);
        for (u32 y = 0; y < size; ++y)
            for (u32 x = 0; x < size / 2; ++x)
                for (u32 c = 0; c < 3; ++c) px[(size_t(y) * size + x) * 4 + c] = 0;
        return EmissiveTexels(std::move(px), size, size, true);
    }
    constexpr auto k_Repeat = TextureWrapMode::Repeat;
    constexpr auto k_Clamp  = TextureWrapMode::ClampToEdge;
    constexpr auto k_Mirror = TextureWrapMode::MirroredRepeat;
}

TEST_CASE("EmissiveTexels: a triangle's mean covers its own footprint [smoke]")
{
    const EmissiveTexels map = HalfMap(256);
    // Inside one half, small and large.
    CHECK(map.TriangleMean({ 0.1f, 0.1f }, { 0.4f, 0.1f }, { 0.1f, 0.9f }, k_Repeat, k_Repeat, 128).x == doctest::Approx(0.0));
    CHECK(map.TriangleMean({ 0.6f, 0.1f }, { 0.9f, 0.1f }, { 0.6f, 0.9f }, k_Repeat, k_Repeat, 128).x == doctest::Approx(1.0));
    CHECK(map.TriangleMean({ 0.7f, 0.5f }, { 0.701f, 0.5f }, { 0.7f, 0.501f }, k_Repeat, k_Repeat, 128).x == doctest::Approx(1.0));
    // Both triangles of a quad over the whole map: the edge cuts them 3/4 and 1/4.
    CHECK(map.TriangleMean({ 0, 0 }, { 1, 0 }, { 1, 1 }, k_Clamp, k_Clamp, 128).x == doctest::Approx(0.75).epsilon(0.01));
    CHECK(map.TriangleMean({ 0, 0 }, { 1, 1 }, { 0, 1 }, k_Clamp, k_Clamp, 128).x == doctest::Approx(0.25).epsilon(0.02));
    // Few steps fall back to coarser mips, not to a sparse sample of level 0.
    CHECK(map.TriangleMean({ 0, 0 }, { 1, 0 }, { 1, 1 }, k_Clamp, k_Clamp, 16).x == doctest::Approx(0.75).epsilon(0.03));
}

TEST_CASE("EmissiveTexels: coordinates outside the unit square wrap like the sampler [smoke]")
{
    const EmissiveTexels map = HalfMap(64);
    const Vec2 a(1.1f, 0.2f), b(1.4f, 0.2f), c(1.1f, 0.8f);   // repeats onto the black half
    CHECK(map.TriangleMean(a, b, c, k_Repeat, k_Repeat, 128).x == doctest::Approx(0.0));
    CHECK(map.TriangleMean(a, b, c, k_Clamp, k_Clamp, 128).x == doctest::Approx(1.0));
    CHECK(map.TriangleMean(a, b, c, k_Mirror, k_Repeat, 128).x == doctest::Approx(1.0));
    const Vec2 shift(-3.0f, -2.0f);
    CHECK(map.TriangleMean(a + shift, b + shift, c + shift, k_Repeat, k_Repeat, 128).x == doctest::Approx(0.0));
    // Heavy tiling converges to the map's mean; broken coordinates return it.
    CHECK(map.TriangleMean({ 0, 0 }, { 400, 0 }, { 0, 400 }, k_Repeat, k_Repeat, 64).x == doctest::Approx(0.5).epsilon(0.02));
    const f32 nan = std::numeric_limits<f32>::quiet_NaN();
    CHECK(map.TriangleMean({ nan, 0 }, { 1, 0 }, { 0, 1 }, k_Repeat, k_Repeat, 64).x == doctest::Approx(0.5));
}

TEST_CASE("ComputeTriangleMeans: one mean per triangle, through the material's UV set [smoke]")
{
    MeshData mesh;
    auto vertex = [&](Vec2 uv0, Vec2 uv1) { Vertex v{}; v.TexCoord0 = uv0; v.TexCoord1 = uv1; mesh.Vertices.push_back(v); };
    vertex({ 0.1f, 0.1f }, { 0.6f, 0.1f });
    vertex({ 0.4f, 0.1f }, { 0.9f, 0.1f });
    vertex({ 0.1f, 0.4f }, { 0.6f, 0.4f });
    vertex({ 0.6f, 0.1f }, { 0.1f, 0.1f });
    vertex({ 0.9f, 0.1f }, { 0.4f, 0.1f });
    vertex({ 0.6f, 0.4f }, { 0.1f, 0.4f });
    mesh.Indices = { 0, 1, 2, 3, 4, 5, 0, 1, 99 };   // the last one names a missing vertex
    const EmissiveTexels map = HalfMap(64);

    const TriangleMeans uv0 = ComputeTriangleMeans(mesh, map, 0, k_Repeat, k_Repeat);
    REQUIRE(uv0.size() == 3);
    CHECK(uv0[0].x == doctest::Approx(0.0));
    CHECK(uv0[1].x == doctest::Approx(1.0));
    CHECK(uv0[2].x == 0.0f);
    const TriangleMeans uv1 = ComputeTriangleMeans(mesh, map, 1, k_Repeat, k_Repeat);
    CHECK(uv1[0].x == doctest::Approx(1.0));
    CHECK(uv1[1].x == doctest::Approx(0.0));
}
