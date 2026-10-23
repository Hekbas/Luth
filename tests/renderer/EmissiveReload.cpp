// A reloaded emissive model relights on the first render that captured it: the gatherer rebuilds its triangle list
// from the new geometry then, and the one render still holding rows captured against the previous instance keeps
// the cached emitters (its mesh indices may name other meshes in the new model) rather than dropping them for a
// frame. CPU-only model and material: no GPU is involved.

#include <doctest/doctest.h>

#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/lighting/EmissiveLight.h"
#include "luth/renderer/lighting/EmissiveLightGatherer.h"
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/resources/Texture.h"
#include "luth/renderer/settings/EmissiveLightSettings.h"
#include "luth/resources/AssetManager.h"

#include <memory>
#include <span>
#include <vector>

using namespace Luth;

namespace
{
    // One triangle of a given size at x = offset, and no GPU meshes.
    struct TriModel : Model
    {
        TriModel(UUID id, f32 offset, f32 size)
        {
            Handle = id;
            MeshData md;
            md.Name = "Panel";
            Vertex v{};
            v.Position = Vec3(offset, 0, 0);        md.Vertices.push_back(v);
            v.Position = Vec3(offset + size, 0, 0); md.Vertices.push_back(v);
            v.Position = Vec3(offset, size, 0);     md.Vertices.push_back(v);
            md.Indices = { 0, 1, 2 };
            m_MeshesData.push_back(md);
            CacheModelInfo();
        }
    };

    struct CacheReset
    {
        std::vector<UUID> ids;
        ~CacheReset()
        {
            for (UUID id : ids) AssetManager::Evict(id);
            AssetManager::ClearReloads();
            AssetManager::ReleaseRetired(~0u - 8);
        }
    };

    RenderSnapshot SnapshotOf(const MeshDrawSnapshot& row)
    {
        RenderSnapshot s;
        s.meshes = std::span<const MeshDrawSnapshot>(&row, 1);
        return s;
    }
}

TEST_CASE("EmissiveLightGatherer: a reloaded emissive model relights on the render that captured it [smoke]")
{
    CacheReset reset;
    const UUID modelId = UUID(), materialId = UUID();
    reset.ids = { modelId, materialId };

    auto material = std::make_shared<Material>();
    material->SetEmissiveColor(Vec3(1.0f));
    material->SetEmissiveStrength(10.0f);
    AssetManager::Publish(materialId, material);
    AssetManager::Publish(modelId, std::make_shared<TriModel>(modelId, 0.0f, 1.0f));

    MeshDrawSnapshot row;
    row.modelUUID = modelId;
    row.materialUUID = materialId;
    row.entity = 7;
    row.modelGeneration = AssetManager::GetAsset<Model>(modelId)->Generation();

    EmissiveLightGatherer gatherer;
    GatheredLights lights;
    const EmissiveLightSettings settings;
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    REQUIRE(lights.tris.size() == 1);
    CHECK(lights.tris[0].v0.x == doctest::Approx(0.0f));
    CHECK(lights.tris[0].area == doctest::Approx(0.5f));
    const u32 epoch = lights.triEpoch;

    // The model reloads with its panel moved and grown.
    AssetManager::Publish(modelId, std::make_shared<TriModel>(modelId, 5.0f, 2.0f));

    // Render(N-1) still holds the row captured before the swap: the cached emitters stay, untouched.
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    REQUIRE(lights.tris.size() == 1);
    CHECK(lights.tris[0].v0.x == doctest::Approx(0.0f));
    CHECK(lights.triEpoch == epoch);

    // The next game stage captured against the new instance: the emitter moves and its power follows the area.
    row.modelGeneration = AssetManager::GetAsset<Model>(modelId)->Generation();
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    REQUIRE(lights.tris.size() == 1);
    CHECK(lights.tris[0].v0.x == doctest::Approx(5.0f));
    CHECK(lights.tris[0].area == doctest::Approx(2.0f));
    CHECK(lights.triEpoch == epoch + 1);
    CHECK(lights.emitterEntities == std::vector<u32>{ 7 });
}

TEST_CASE("EmissiveLightGatherer: an emissive map that does not exist lights nothing [smoke]")
{
    CacheReset reset;
    const UUID modelId = UUID(), materialId = UUID();
    reset.ids = { modelId, materialId };

    auto material = std::make_shared<Material>();
    material->SetEmissiveColor(Vec3(1.0f));
    material->SetEmissiveStrength(10.0f);
    material->AddTexture({ UUID(), MapType::Emissive });   // an id no asset has
    material->RefreshDeadEmissiveMap();
    AssetManager::Publish(materialId, material);
    AssetManager::Publish(modelId, std::make_shared<TriModel>(modelId, 0.0f, 1.0f));

    MeshDrawSnapshot row;
    row.modelUUID = modelId;
    row.materialUUID = materialId;
    row.modelGeneration = AssetManager::GetAsset<Model>(modelId)->Generation();

    EmissiveLightGatherer gatherer;
    GatheredLights lights;
    gatherer.Gather(SnapshotOf(row), lights, EmissiveLightSettings{}, true);
    CHECK(lights.tris.empty());
    CHECK_FALSE(IsEmissiveLightMaterial(*material, false, false));
    // The surface agrees with its lights: no glow reaches the GPU either.
    CHECK(material->UploadData().emissive.x == 0.0f);
    CHECK(material->GetEmissiveColor().x == 1.0f);   // the authored factor is untouched
}

TEST_CASE("EmissiveLightGatherer: a static scene rebuilds neither triangles nor alias table [smoke]")
{
    CacheReset reset;
    const UUID modelId = UUID(), materialId = UUID();
    reset.ids = { modelId, materialId };
    auto material = std::make_shared<Material>();
    material->SetEmissiveColor(Vec3(1.0f));
    material->SetEmissiveStrength(10.0f);
    AssetManager::Publish(materialId, material);
    AssetManager::Publish(modelId, std::make_shared<TriModel>(modelId, 0.0f, 1.0f));
    MeshDrawSnapshot row;
    row.modelUUID = modelId;
    row.materialUUID = materialId;
    row.modelGeneration = AssetManager::GetAsset<Model>(modelId)->Generation();

    EmissiveLightGatherer gatherer;
    GatheredLights lights;
    LocalLightData lamp{};
    lamp.flags = static_cast<u32>(LocalLightType::Point);
    lamp.intensity = Vec3(3.0f);
    lights.locals.push_back(lamp);
    const EmissiveLightSettings settings;
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    REQUIRE(lights.alias.size() == 2);
    const u32 epoch = lights.tableEpoch;

    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    CHECK(lights.tableEpoch == epoch);

    // A lamp that only moves keeps the table; one that changes power changes the distribution.
    lights.locals[0].position = Vec3(4.0f);
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    CHECK(lights.tableEpoch == epoch);
    const f32 pmf = lights.alias[0].pmf;
    lights.locals[0].intensity = Vec3(30.0f);
    gatherer.Gather(SnapshotOf(row), lights, settings, true);
    CHECK(lights.tableEpoch != epoch);
    CHECK(lights.alias[0].pmf > pmf);
    CHECK(lights.triEpoch == 1);
}

TEST_CASE("EmissiveLightGatherer: texture averages decode as the GPU samples the texture's format [smoke]")
{
    // The GPU decodes an emissive map by its format (sRGB twin for Color, UNORM for a data role); the triangle-light
    // power has to average the same values, or direct and on-surface emission disagree.
    const u8 px[2 * 4] = { 128, 64, 255, 255,   0, 32, 255, 255 };
    const Vec3 color = MeanTexelRgb(px, 2, IsSrgbFormat(TextureFormat::BC7_Srgb));
    const Vec3 data  = MeanTexelRgb(px, 2, IsSrgbFormat(TextureFormat::BC7_Unorm));
    CHECK(color.x == doctest::Approx(0.5 * 0.2158605).epsilon(1e-4));   // sRGB 128 -> 0.21586 linear
    CHECK(color.z == doctest::Approx(1.0));
    CHECK(data.x == doctest::Approx(0.5 * 128.0 / 255.0));
    CHECK(data.y == doctest::Approx(0.5 * 96.0 / 255.0));
    CHECK(data.z == doctest::Approx(1.0));
}
