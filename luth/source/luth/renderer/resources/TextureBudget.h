#pragma once

#include "luth/core/types/LuthTypes.h"
#include "luth/renderer/resources/Texture.h"

namespace Luth
{
    struct MemorySettings;

    // Texture side of the VRAM ledger: the live bytes of asset textures against a budget, and the load-time mip cap
    // that keeps them under it. Policy v1: a texture that would overflow skips its top mips (BCn only: their mip chain
    // is stored, so skipping is an offset into the payload) until it fits or reaches 64 px. First come, first served;
    // a deterministic level-wide cap is a follow-up. Thread-safe (atomics): textures finalize on the main thread and
    // inline from LoadImmediate callers.
    namespace TextureBudget
    {
        void Configure(const MemorySettings& settings);

        struct Plan { u32 skipMips = 0; u64 bytes = 0; };
        // Decides the mips to skip for a compressed chain and reserves its bytes. `payloadBytes` is the full chain.
        Plan Reserve(TextureFormat format, u32 width, u32 height, u32 mipLevels, u64 payloadBytes, bool compressed);
        void Release(u64 bytes);

        struct Stats
        {
            u64 vramBudgetBytes = 0, textureBudgetBytes = 0;
            u64 textureBytes = 0, texturePeakBytes = 0;
            u32 textures = 0, capped = 0, skippedMips = 0;
        };
        Stats GetStats();
    }
}
