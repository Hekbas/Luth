#pragma once

#include "luth/renderer/lighting/SkyExtraction.h"

#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/backend/vulkan/VulkanBuffer.h"

#include <vulkan/vulkan.h>
#include <filesystem>
#include <memory>
#include <vector>

namespace Luth
{
    // One texel of the environment importance table (common/env_sampling.slang EnvAliasEntry).
    struct EnvAliasEntry { f32 threshold; u32 alias; f32 prob; u32 pad; };

    // Edge of the glass energy table; mirrors common/ggx.slang (checked by tests/renderer/GlassEnergyTable.cpp).
    inline constexpr u32 k_GlassEnergySize = 33;

    struct IBLResult
    {
        std::shared_ptr<Texture>        irradianceMap;
        std::shared_ptr<Texture>        prefilteredMap;
        // Full-resolution radiance cube the prefilter is baked from. Kept for every consumer that needs the
        // sharp sky (skybox, mirror-ray misses, the path tracer); LOD 0 of the 128 px prefilter blurs it.
        std::shared_ptr<Texture>        environmentMap;
        std::shared_ptr<Texture>        brdfLut;
        std::shared_ptr<Texture>        glassEnergyLut;   // rough dielectric interface albedo (Set 0 b10)
        VkSampler                       iblSampler = VK_NULL_HANDLE;

        // Skybox resources (compiled alongside IBL)
        std::shared_ptr<VKVertexBuffer> skyboxVB;
        std::vector<u32>                skyboxVertSpv;
        std::vector<u32>                skyboxFragSpv;

        ExtractedSun                    sun;   // removed from every map above; the renderer's sun if none is authored

        // Walker alias table over an equirect downsample of the same (sun-extracted) sky; empty without an HDR.
        std::vector<EnvAliasEntry>      envTable;
        u32                             envTableW = 0, envTableH = 0;
    };

    namespace IBL
    {
        // Run IBL precomputation from an HDR equirectangular environment map.
        // Returns fallback 1x1 textures if hdrPath does not exist.
        // Caller is responsible for writing the IBL descriptors to Set 0.
        // sunThreshold: see SkyExtraction::Extract (ratio to the map's median luminance; <= 0 keeps the HDRI).
        IBLResult Precompute(const std::filesystem::path& hdrPath, f32 sunThreshold = 0.0f);
    }
}
