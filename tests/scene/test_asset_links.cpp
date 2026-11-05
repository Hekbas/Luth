// A scene's dead asset ids are counted, and a renderer whose material is gone gets its model's own material back.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetManager.h"
#include "luth/scene/AssetLinks.h"
#include "luth/scene/Components.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Scene.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Luth;

namespace
{
    struct TwoMeshModel : Model
    {
        TwoMeshModel(UUID id, std::vector<UUID> materials)
        {
            Handle = id;
            for (u32 i = 0; i < 2; ++i)
            {
                MeshInfo info;
                info.Name = "Mesh" + std::to_string(i);
                info.MaterialIndex = i;
                m_ModelInfo.Meshes.push_back(info);
            }
            m_Materials = std::move(materials);
        }
    };

    struct Published
    {
        std::vector<UUID> ids;
        UUID Add(std::shared_ptr<Asset> a) { UUID id; AssetManager::Publish(id, a); ids.push_back(id); return id; }
        ~Published()
        {
            for (UUID id : ids) AssetManager::Evict(id);
            AssetManager::ClearReloads();
            AssetManager::ReleaseRetired(~0u - 8);
        }
    };

    UUID AddRenderer(Scene& scene, UUID model, u32 mesh, UUID material)
    {
        Entity e = scene.CreateEntity("R");
        auto& mr = e.AddComponent<Component::MeshRenderer>();
        mr.ModelUUID = model;
        mr.MeshIndex = mesh;
        mr.MaterialUUID = material;
        return e.GetComponent<Component::ID>().Value;
    }

    UUID MaterialOf(Scene& scene, UUID entity)
    {
        return scene.FindEntityByUUID(entity).GetComponent<Component::MeshRenderer>().MaterialUUID;
    }
}

TEST_CASE("AssetLinks: dead ids are counted per kind, and an empty slot is not a dead one [smoke]")
{
    Published assets;
    auto textured = std::make_shared<Material>();
    textured->AddTexture({ UUID(), MapType::Diffuse });
    textured->AddTexture({ UUID(), MapType::Normal });
    const UUID good = assets.Add(std::make_shared<Material>()), tex = assets.Add(textured);
    const UUID model = assets.Add(std::make_shared<TwoMeshModel>(UUID(), std::vector<UUID>{ good, good }));

    Scene scene;
    AddRenderer(scene, model, 0, good);
    AddRenderer(scene, model, 1, UUID::Invalid());
    CHECK_FALSE(AssetLinks::Check(scene).Any());

    AddRenderer(scene, model, 0, UUID());
    AddRenderer(scene, UUID(), 0, UUID());
    AddRenderer(scene, model, 0, tex);
    AddRenderer(scene, model, 1, tex);   // a shared material counts once
    const AssetLinks::Report r = AssetLinks::Check(scene);
    CHECK(r.renderers == 6);
    CHECK(r.deadMaterials == 2);
    CHECK(r.deadModels == 1);
    CHECK(r.deadTextures == 2);
    CHECK(r.texturedMaterials == 1);
    CHECK_FALSE(r.deadSky);
    CHECK(r.Describe().find("2 of 6 renderers name a material") != std::string::npos);

    scene.GetEnvironment().sky.hdri = UUID();
    CHECK(AssetLinks::Check(scene).deadSky);
}

TEST_CASE("AssetLinks: a registered asset that cannot be loaded is reported [smoke]")
{
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "luth_links_truncated.mat";
    { std::ofstream out(file); out << "{ \"version\": 3, \"sha"; }
    const UUID broken;
    AssetDatabase::RegisterAsset(file, broken, AssetType::Material);

    Scene scene;
    AddRenderer(scene, UUID::Invalid(), 0, broken);
    const AssetLinks::Report r = AssetLinks::LoadAndCheck(scene, "test");
    CHECK(r.deadMaterials == 0);
    CHECK(r.failedLoads == 1);
    CHECK(r.Any());

    const std::filesystem::path sky = std::filesystem::temp_directory_path() / "luth_links_truncated.hdr";
    { std::ofstream out(sky); out << "nothing"; }
    const UUID skyId;
    AssetDatabase::RegisterAsset(sky, skyId, AssetType::Environment);
    scene.GetEnvironment().sky.hdri = skyId;
    CHECK(AssetLinks::Check(scene).failedLoads == 2);
    { std::ofstream out(sky); out << "#?RADIANCE"; }
    CHECK(AssetLinks::Check(scene).failedLoads == 1);

    AssetDatabase::UnregisterAsset(skyId);
    AssetDatabase::UnregisterAsset(broken);
    std::error_code ec;
    std::filesystem::remove(file, ec);
}

TEST_CASE("AssetLinks: the repair gives each renderer its own mesh's material, and undoes [smoke]")
{
    Published assets;
    const UUID m0 = assets.Add(std::make_shared<Material>()), m1 = assets.Add(std::make_shared<Material>());
    const UUID mine = assets.Add(std::make_shared<Material>());
    const UUID model = assets.Add(std::make_shared<TwoMeshModel>(UUID(), std::vector<UUID>{ m0, m1 }));
    const UUID broken = assets.Add(std::make_shared<TwoMeshModel>(UUID(), std::vector<UUID>{ UUID(), UUID() }));

    Scene scene;
    const UUID d0, d1;
    const UUID a = AddRenderer(scene, model, 0, d0), b = AddRenderer(scene, model, 1, d1);
    const UUID kept  = AddRenderer(scene, model, 0, mine);              // a live override is the user's choice
    const UUID stuck = AddRenderer(scene, broken, 0, d0);               // its model's own material is dead too
    const UUID past  = AddRenderer(scene, model, 7, d0);                // no such mesh

    const auto links = AssetLinks::PlanMaterialRepair(scene);
    CHECK(links.size() == 2);
    AssetLinks::ApplyMaterials(scene, links, /*undo*/ false);
    CHECK(MaterialOf(scene, a) == m0);
    CHECK(MaterialOf(scene, b) == m1);
    CHECK(MaterialOf(scene, kept) == mine);
    CHECK(MaterialOf(scene, stuck) == d0);
    CHECK(MaterialOf(scene, past) == d0);
    CHECK(AssetLinks::Check(scene).deadMaterials == 2);

    AssetLinks::ApplyMaterials(scene, links, /*undo*/ true);
    CHECK(MaterialOf(scene, a) == d0);
    CHECK(MaterialOf(scene, b) == d1);
}
