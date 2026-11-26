#pragma once

#include <imgui.h>

namespace Luth::UI
{
    // Small pill in the bottom-right corner of a drawn image (bounds in screen space), `desc` as its tooltip. Draw-list
    // only: it takes no click, so picking and gizmos under it keep working.
    void CornerBadge(const char* label, const char* desc, const ImVec2 bounds[2]);
}
