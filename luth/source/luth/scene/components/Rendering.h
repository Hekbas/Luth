#pragma once

#include "luth/core/UUID.h"

#include <cstdint>
#include <string>

namespace Luth::Component
{
    struct MeshRenderer {
        UUID ModelUUID = UUID::Invalid();
        uint32_t MeshIndex = 0;
        UUID MaterialUUID = UUID::Invalid();
        bool isSkinned = false;

        // Tmp state for ImGui
        std::string modelNamePreview;
        std::string materialNamePreview;
    };
}
