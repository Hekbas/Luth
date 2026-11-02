#include <doctest/doctest.h>

#include "luth/renderer/draw/DrawFacing.h"

using namespace Luth;

TEST_CASE("DrawFacing: an odd number of negative scale axes mirrors the instance")
{
    const Mat4 rot   = Math::Rotate(Mat4(1.0f), 0.7f, Math::Normalize(Vec3(1.0f, 2.0f, 3.0f)));
    const auto model = [&](Vec3 s) { return Math::Translate(Mat4(1.0f), Vec3(5.0f, -3.0f, 2.0f)) * rot * Math::Scale(Mat4(1.0f), s); };

    CHECK_FALSE(IsMirrored(model({ 1.0f, 1.0f, 1.0f })));
    CHECK_FALSE(IsMirrored(model({ 0.001f, 2.0f, 30.0f })));
    CHECK(IsMirrored(model({ -1.0f, 1.0f, 1.0f })));
    CHECK(IsMirrored(model({ 1.0f, -2.0f, 0.5f })));
    CHECK_FALSE(IsMirrored(model({ -1.0f, -1.0f, 1.0f })));
    CHECK(IsMirrored(model({ -0.01f, -0.01f, -0.01f })));
    CHECK_FALSE(IsMirrored(model({ 0.0f, 1.0f, 1.0f })));   // flattened: no facing, keeps the default winding
}

TEST_CASE("DrawFacing: Vulkan state per cull mode and winding")
{
    CHECK(ToVkCullMode(Material::CullMode::Back) == VK_CULL_MODE_BACK_BIT);
    CHECK(ToVkCullMode(Material::CullMode::Front) == VK_CULL_MODE_FRONT_BIT);
    CHECK(ToVkCullMode(Material::CullMode::None) == VK_CULL_MODE_NONE);
    CHECK(FrontFaceFor(false) == VK_FRONT_FACE_COUNTER_CLOCKWISE);
    CHECK(FrontFaceFor(true) == VK_FRONT_FACE_CLOCKWISE);
}
