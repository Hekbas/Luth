#include "luthpch.h"
#include "luth/renderer/resources/TextureBudget.h"
#include "luth/renderer/settings/MemorySettings.h"
#include "luth/renderer/backend/vulkan/VulkanAllocator.h"

#include <atomic>

namespace Luth::TextureBudget
{
    namespace
    {
        constexpr u64 k_MiB = 1ull << 20;
        constexpr u32 k_MinCapDim = 64;
        std::atomic<u64> s_VramBudget{ 0 }, s_TextureBudget{ 0 };
        std::atomic<u64> s_Bytes{ 0 }, s_Peak{ 0 };
        std::atomic<u32> s_Textures{ 0 }, s_Capped{ 0 }, s_Skipped{ 0 };
    }

    void Configure(const MemorySettings& settings)
    {
        u64 vram = u64(settings.vramBudgetMB) * k_MiB;
        if (vram == 0)
        {
            const u64 os = VulkanAllocator::GetDeviceLocalBudget().budget;
            vram = std::min<u64>(9216ull * k_MiB, os > 0 ? os : 9216ull * k_MiB);
        }
        const u64 tex = settings.textureBudgetMB ? u64(settings.textureBudgetMB) * k_MiB : vram * 6 / 10;
        s_VramBudget.store(vram, std::memory_order_relaxed);
        s_TextureBudget.store(tex, std::memory_order_relaxed);
    }

    Plan Reserve(TextureFormat format, u32 width, u32 height, u32 mipLevels, u64 payloadBytes, bool compressed)
    {
        Plan p;
        p.bytes = payloadBytes;
        const u64 budget = s_TextureBudget.load(std::memory_order_relaxed);
        const u64 used   = s_Bytes.load(std::memory_order_relaxed);
        if (compressed && budget > 0)
        {
            // Drop whole top levels while the chain would overflow: first down to a quality floor, then, if the budget
            // is still exceeded, down to one block, so the budget holds (to a few bytes per texture) even when full.
            for (const u32 floorDim : { k_MinCapDim, 4u })
                while (used + p.bytes > budget && p.skipMips + 1 < mipLevels
                       && std::max(width >> (p.skipMips + 1), height >> (p.skipMips + 1)) >= floorDim)
                {
                    p.bytes -= TextureLevelBytes(format, std::max(1u, width >> p.skipMips), std::max(1u, height >> p.skipMips));
                    ++p.skipMips;
                }
        }
        const u64 now = s_Bytes.fetch_add(p.bytes, std::memory_order_relaxed) + p.bytes;
        u64 peak = s_Peak.load(std::memory_order_relaxed);
        while (now > peak && !s_Peak.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {}
        s_Textures.fetch_add(1, std::memory_order_relaxed);
        if (p.skipMips > 0)
        {
            s_Capped.fetch_add(1, std::memory_order_relaxed);
            s_Skipped.fetch_add(p.skipMips, std::memory_order_relaxed);
        }
        return p;
    }

    void Release(u64 bytes)
    {
        if (bytes == 0) return;
        s_Bytes.fetch_sub(bytes, std::memory_order_relaxed);
        s_Textures.fetch_sub(1, std::memory_order_relaxed);
    }

    Stats GetStats()
    {
        Stats s;
        s.vramBudgetBytes    = s_VramBudget.load(std::memory_order_relaxed);
        s.textureBudgetBytes = s_TextureBudget.load(std::memory_order_relaxed);
        s.textureBytes       = s_Bytes.load(std::memory_order_relaxed);
        s.texturePeakBytes   = s_Peak.load(std::memory_order_relaxed);
        s.textures           = s_Textures.load(std::memory_order_relaxed);
        s.capped             = s_Capped.load(std::memory_order_relaxed);
        s.skippedMips        = s_Skipped.load(std::memory_order_relaxed);
        return s;
    }
}
