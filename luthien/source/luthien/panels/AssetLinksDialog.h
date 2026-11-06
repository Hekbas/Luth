#pragma once

#include "luth/scene/AssetLinks.h"

#include <string>

namespace Luth
{
    // Shown when a scene opens with ids no asset has, and from Assets > Check Scene Links. Offers to give every
    // renderer whose material is gone its model's own material (undoable).
    class AssetLinksDialog
    {
    public:
        static void Open(const AssetLinks::Report& report);
        // Checks the active scene once nothing is loading (a model still importing has not made its materials yet)
        // and opens on a dead link.
        static void CheckWhenLoaded(const std::string& sceneName);
        static void Draw();

    private:
        static inline AssetLinks::Report s_Report{};
        static inline std::string s_CheckScene;   // waiting to be checked
        static inline bool s_Pending = false;   // waits for other popups (crash recovery) to close
    };
}
