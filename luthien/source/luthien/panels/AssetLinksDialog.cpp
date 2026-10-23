#include "lepch.h"
#include "luthien/panels/AssetLinksDialog.h"
#include "luthien/Editor.h"
#include "luthien/EditorColors.h"
#include "luthien/CommandHistory.h"
#include "luthien/commands/AssetLinkCommands.h"
#include "luthien/widgets/Icons.h"
#include "luth/resources/AssetManager.h"
#include "luth/scene/Scene.h"

#include <utility>

namespace Luth
{
    static constexpr const char* k_ModalId = "Missing assets";

    void AssetLinksDialog::Open(const AssetLinks::Report& report)
    {
        s_Report  = report;
        s_Pending = true;
    }

    void AssetLinksDialog::CheckWhenLoaded(const std::string& sceneName) { s_CheckScene = sceneName; }

    void AssetLinksDialog::Draw()
    {
        if (!s_CheckScene.empty() && !AssetManager::AnyLoading())
        {
            const std::string name = std::exchange(s_CheckScene, {});
            if (auto scene = Editor::GetActiveScene())
                if (const AssetLinks::Report links = AssetLinks::LoadAndCheck(*scene, name); links.Any()) Open(links);
        }

        if (s_Pending && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        {
            ImGui::OpenPopup(k_ModalId);
            s_Pending = false;
        }

        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::BeginPopupModal(k_ModalId, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

        if (!s_Report.Any())
            ImGui::TextUnformatted("Every model, material and texture this scene names exists.");
        else
        {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
            ImGui::TextColored(EditorColors::WarningYellow, ICON_WARNING "  %s.", s_Report.Describe().c_str());
            ImGui::Spacing();
            ImGui::TextUnformatted("A surface without its material draws plain white.");
            if (s_Report.deadMaterials > 0)
                ImGui::TextUnformatted("Each model still knows its own materials: relinking gives every affected object "
                                       "the one its mesh was imported with. Undo restores the scene as it was.");
            if (s_Report.deadTextures > 0)
                ImGui::TextUnformatted("Missing textures are assigned in the material inspector, or by importing the "
                                       "model again.");
            ImGui::PopTextWrapPos();
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        if (s_Report.deadMaterials > 0)
        {
            if (ImGui::Button("Relink Materials", ImVec2(150, 0)))
            {
                // Play edits a simulation copy and takes no undo steps.
                if (auto scene = Editor::GetActiveScene(); scene && !Editor::BlockedByPlay("Relink Materials"))
                {
                    auto links = AssetLinks::PlanMaterialRepair(*scene);
                    const size_t n = links.size();
                    if (n > 0) CommandHistory::Execute(std::make_unique<MaterialRelinkCommand>(scene.get(), std::move(links)));
                    LH_LOG(Editor, info, "Relinked {} of {} renderer(s) to their model's own material", n, s_Report.deadMaterials);
                    if (n < s_Report.deadMaterials)
                        LH_LOG(Editor, warn, "{} renderer(s) keep a missing material: their model is gone or has none "
                               "for that mesh", s_Report.deadMaterials - n);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
        }
        if (ImGui::Button(s_Report.Any() ? "Keep As Is" : "Close", ImVec2(110, 0))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}
