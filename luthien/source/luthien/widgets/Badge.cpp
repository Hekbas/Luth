#include "lepch.h"
#include "luthien/widgets/Badge.h"

#include "luthien/EditorColors.h"

namespace Luth::UI
{
    void CornerBadge(const char* label, const char* desc, const ImVec2 bounds[2])
    {
        const ImVec2 pad(6.0f, 3.0f), text = ImGui::CalcTextSize(label);
        const float  margin = 8.0f;
        const ImVec2 max(bounds[1].x - margin, bounds[1].y - margin);
        const ImVec2 min(max.x - text.x - 2.0f * pad.x, max.y - text.y - 2.0f * pad.y);
        if (min.x < bounds[0].x || min.y < bounds[0].y) return;

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(min, max, IM_COL32(20, 20, 20, 190), 4.0f);
        dl->AddText(ImVec2(min.x + pad.x, min.y + pad.y), ImGui::GetColorU32(EditorColors::WarningYellow), label);

        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(min, max))
        {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
            ImGui::TextUnformatted(desc);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }
}
