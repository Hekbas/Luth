#pragma once

#include "luthien/commands/ICommand.h"
#include "luth/scene/AssetLinks.h"

#include <utility>
#include <vector>

namespace Luth
{
    // Gives renderers whose material is gone their model's own material, as one undo step.
    class MaterialRelinkCommand : public ICommand
    {
    public:
        MaterialRelinkCommand(Scene* scene, std::vector<AssetLinks::Relink> links)
            : m_Scene(scene), m_Links(std::move(links)) {}

        void Execute() override { AssetLinks::ApplyMaterials(*m_Scene, m_Links, /*undo=*/false); }
        void Undo()    override { AssetLinks::ApplyMaterials(*m_Scene, m_Links, /*undo=*/true); }
        const char* GetName() const override { return "Relink Missing Materials"; }

    private:
        Scene* m_Scene;
        std::vector<AssetLinks::Relink> m_Links;
    };
}
