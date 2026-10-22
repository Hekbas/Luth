#pragma once

#include "luth/scene/AssetLinks.h"

namespace Luth
{
    // Shown when a scene opens with ids no asset has, and from Assets > Check Scene Links. Offers to give every
    // renderer whose material is gone its model's own material (undoable).
    class AssetLinksDialog
    {
    public:
        static void Open(const AssetLinks::Report& report);
        static void Draw();

    private:
        static inline AssetLinks::Report s_Report{};
        static inline bool s_Pending = false;   // waits for other popups (crash recovery) to close
    };
}
