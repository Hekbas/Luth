#pragma once

#include "luth/core/types/LuthMath.h"
#include "luth/renderer/material/Material.h"

#include <vulkan/vulkan.h>

namespace Luth
{
    constexpr VkCullModeFlags ToVkCullMode(Material::CullMode mode)
    {
        switch (mode)
        {
            case Material::CullMode::Front: return VK_CULL_MODE_FRONT_BIT;
            case Material::CullMode::None:  return VK_CULL_MODE_NONE;
            default:                        return VK_CULL_MODE_BACK_BIT;
        }
    }

    // A negative determinant turns every triangle of the instance inside out on screen.
    inline bool IsMirrored(const Mat4& model)
    {
        return Math::Dot(Math::Cross(Vec3(model[0]), Vec3(model[1])), Vec3(model[2])) < 0.0f;
    }

    constexpr VkFrontFace FrontFaceFor(bool mirrored)
    {
        return mirrored ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }

    // Per-draw facing for pipelines built with PipelineConfig::dynamicFacing.
    // invariant: every pass that draws an instance sets the same facing, or the EQUAL depth tests drop its pixels.
    inline void SetDrawFacing(VkCommandBuffer cmd, Material::CullMode cullMode, bool mirrored)
    {
        vkCmdSetCullMode(cmd, ToVkCullMode(cullMode));
        vkCmdSetFrontFace(cmd, FrontFaceFor(mirrored));
    }
}
