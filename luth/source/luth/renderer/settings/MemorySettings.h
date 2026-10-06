#pragma once

#include "luth/core/types/LuthTypes.h"

namespace Luth
{
    // VRAM budget (decision 10: the whole level stays resident, so the budget is enforced at load, not streamed).
    // 0 = automatic: the VRAM budget is min(9 GiB, the OS device-local budget) and textures may take 60 % of it.
    // Textures are the elastic class: one that would overflow loads with its top mips skipped (TextureBudget).
    struct MemorySettings
    {
        u32 vramBudgetMB    = 0;
        u32 textureBudgetMB = 0;
    };
}
