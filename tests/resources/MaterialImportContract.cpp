// Material import contract: what a source file says about a material reaches the .mat (glTF factors, extension
// keys, samplers, normal scale, occlusion strength), legacy .mat files keep rendering as before, nothing is bound
// that the source did not bind, and texture roles read from CamelCase and unseparated names.

#include <doctest/doctest.h>

#include "luth/renderer/material/Material.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/Image.h"
#include "luth/resources/MetaFile.h"
#include "luth/resources/importers/ModelImporter.h"
#include "luth/resources/importers/TextureImporter.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>

using namespace Luth;
namespace fs = std::filesystem;

namespace
{
    nlohmann::json ReadJson(const fs::path& p)
    {
        std::ifstream in(p);
        return nlohmann::json::parse(in);
    }

    void WritePng(const fs::path& p)
    {
        std::vector<u8> px(4 * 4 * 4, 128);
        REQUIRE(Image::SavePng(p, px.data(), 4, 4, 4));
    }

    // One triangle (positions + UVs) as a base64 data URI: 3 x vec3 + 3 x vec2 + 3 x u16 (padded to 4).
    const char* kTriBuffer =
        "data:application/octet-stream;base64,"
        "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAABAAIAAAA=";

    // A glTF scene with one mesh per material; the materials carry the keys under test.
    std::string GltfWithMaterials(const nlohmann::json& materials, const nlohmann::json& extra)
    {
        nlohmann::json g = {
            { "asset", { { "version", "2.0" } } },
            { "extensionsUsed", { "KHR_materials_transmission", "KHR_materials_volume", "KHR_materials_ior",
                                  "KHR_materials_clearcoat", "KHR_materials_specular" } },
            { "buffers", { { { "uri", kTriBuffer }, { "byteLength", 68 } } } },
            { "bufferViews", { { { "buffer", 0 }, { "byteOffset", 0 },  { "byteLength", 36 } },
                               { { "buffer", 0 }, { "byteOffset", 36 }, { "byteLength", 24 } },
                               { { "buffer", 0 }, { "byteOffset", 60 }, { "byteLength", 6 } } } },
            { "accessors", { { { "bufferView", 0 }, { "componentType", 5126 }, { "count", 3 }, { "type", "VEC3" },
                               { "min", { 0, 0, 0 } }, { "max", { 1, 1, 0 } } },
                             { { "bufferView", 1 }, { "componentType", 5126 }, { "count", 3 }, { "type", "VEC2" } },
                             { { "bufferView", 2 }, { "componentType", 5123 }, { "count", 3 }, { "type", "SCALAR" } } } },
            { "materials", materials },
        };
        nlohmann::json meshes = nlohmann::json::array(), nodes = nlohmann::json::array(), roots = nlohmann::json::array();
        for (size_t i = 0; i < materials.size(); ++i)
        {
            meshes.push_back({ { "primitives", { { { "attributes", { { "POSITION", 0 }, { "TEXCOORD_0", 1 } } },
                                                   { "indices", 2 }, { "material", (int)i } } } } });
            nodes.push_back({ { "mesh", (int)i } });
            roots.push_back((int)i);
        }
        g["meshes"] = meshes;
        g["nodes"] = nodes;
        g["scenes"] = { { { "nodes", roots } } };
        g["scene"] = 0;
        for (auto& [k, v] : extra.items()) g[k] = v;
        return g.dump(2);
    }

    struct TempDir
    {
        fs::path path;
        explicit TempDir(const char* name) : path(fs::temp_directory_path() / name)
        {
            fs::remove_all(path);
            fs::create_directories(path);
        }
        ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    };

    fs::path ImportModel(const fs::path& src)
    {
        AssetDatabase::GetOrCreateUUID(src, AssetType::Model);
        ModelImporter importer;
        const fs::path out = src.parent_path() / "out.luth";
        REQUIRE(importer.Import(src, out));
        return src.parent_path() / (src.stem().string() + "_Materials");
    }
}

TEST_CASE("Material import: texture roles from CamelCase, unseparated and UE-style names [smoke]")
{
    auto role = [](const char* name) { return TextureImporter::InferRoleFromName(fs::path(name)); };
    // The Head scene's maps: no separator before the suffix.
    CHECK(role("face1AO.png")        == TextureRole::LinearData);
    CHECK(role("face1metallic.png")  == TextureRole::LinearData);
    CHECK(role("face1roughness.png") == TextureRole::LinearData);
    CHECK(role("face1Normal.png")    == TextureRole::NormalGL);
    CHECK(role("face1Color.png")     == TextureRole::Color);
    // UE-style upper-case suffixes.
    CHECK(role("Falcon_Body_METALLIC.png")  == TextureRole::LinearData);
    CHECK(role("Falcon_Body_ROUGHNESS.png") == TextureRole::LinearData);
    CHECK(role("Falcon_Body_NORMAL.png")    == TextureRole::NormalGL);
    CHECK(role("Falcon_Body_COLOR.png")     == TextureRole::Color);
    CHECK(role("T_Rock_ORM.png")            == TextureRole::LinearData);
    CHECK(role("RockNormalDX.png")          == TextureRole::NormalDX);
    CHECK(role("rock_normal_dx.png")        == TextureRole::NormalDX);
    CHECK(role("T_Rock_MetalRough.png")     == TextureRole::LinearData);
    CHECK(role("bistro_wall_ddna.png")      == TextureRole::NormalGL);
    // Separated short suffixes keep working; trailing resolution and index tokens are skipped.
    CHECK(role("brick_n_4k.png")  == TextureRole::NormalGL);
    CHECK(role("brick_r_01.png")  == TextureRole::LinearData);
    CHECK(role("wood_gloss.png")  == TextureRole::GlossToRoughness);
    // An albedo named after its subject is not a data map.
    CHECK(role("RustyMetal.png")  == TextureRole::Color);
    CHECK(role("albedo.png")      == TextureRole::Color);
    CHECK(role("StoneRough.png")  == TextureRole::Color);
}

TEST_CASE("Material import: legacy metal-rough maps keep their look, new files multiply [smoke]")
{
    TempDir dir("luth_material_contract_legacy");
    WritePng(dir.path / "legacy_mr.png");
    const UUID mr = AssetDatabase::GetOrCreateUUID(dir.path / "legacy_mr.png", AssetType::Texture);
    nlohmann::json j = {
        { "version", 2 }, { "shader", UUID::Invalid().ToString() }, { "metalness", 0.0f }, { "roughness", 0.5f },
        { "textures", { { { "type", (int)MapType::Metalness }, { "uuid", mr.ToString() }, { "uv", 0 }, { "useTexture", true } } } },
    };
    Material legacy;
    legacy.Deserialize(j);
    CHECK(legacy.GetMetalness() == 1.0f);   // v2 read the texel alone: factor 1 renders the same
    CHECK(legacy.GetRoughness() == 1.0f);

    // A map that is not an asset (missing file) never sampled: the factors were what rendered, so they stay.
    nlohmann::json missing = j;
    missing["textures"][0]["uuid"] = UUID().ToString();
    Material gone;
    gone.Deserialize(missing);
    CHECK(gone.GetMetalness() == 0.0f);
    CHECK(gone.GetRoughness() == 0.5f);

    j["version"] = 3;
    Material current;
    current.Deserialize(j);
    CHECK(current.GetMetalness() == 0.0f);  // v3 keeps the authored factor (glTF multiply)
    CHECK(current.GetRoughness() == 0.5f);

    nlohmann::json noMap = { { "version", 2 }, { "shader", UUID::Invalid().ToString() }, { "metalness", 0.3f },
                             { "roughness", 0.7f }, { "textures", nlohmann::json::array() } };
    Material factorsOnly;
    factorsOnly.Deserialize(noMap);
    CHECK(factorsOnly.GetMetalness() == doctest::Approx(0.3f));
    CHECK(factorsOnly.GetRoughness() == doctest::Approx(0.7f));

    // normal_scale / occlusion_strength: default 1 when absent, round-trip when set.
    CHECK(factorsOnly.GetNormalScale() == 1.0f);
    CHECK(factorsOnly.GetOcclusionStrength() == 1.0f);
    factorsOnly.SetNormalScale(0.3f);
    factorsOnly.SetOcclusionStrength(0.5f);
    nlohmann::json out;
    factorsOnly.Serialize(out);
    CHECK(out["version"].get<int>() == 3);
    CHECK(out["normal_scale"].get<float>() == doctest::Approx(0.3f));
    CHECK(out["occlusion_strength"].get<float>() == doctest::Approx(0.5f));
    Material back;
    back.Deserialize(out);
    CHECK(back.GetNormalScale() == doctest::Approx(0.3f));
    CHECK(back.GetMetalness() == doctest::Approx(0.3f));
}

TEST_CASE("Material: stable mips is off by default, round-trips and reaches the shader flags [smoke]")
{
    Material plain;
    nlohmann::json j;
    plain.Serialize(j);
    CHECK_FALSE(j.contains("stableMips"));   // files of materials that do not use it stay byte-stable
    plain.UpdateGPUData();
    CHECK((plain.UploadData().flags & (1u << 28)) == 0u);

    plain.SetStableMips(true);
    plain.Serialize(j);
    Material back;
    back.Deserialize(j);
    CHECK(back.GetStableMips());
    back.UpdateGPUData();
    CHECK((back.UploadData().flags & (1u << 28)) != 0u);
    j.erase("stableMips");
    back.Deserialize(j);
    CHECK_FALSE(back.GetStableMips());       // a reused Material does not inherit it
}

TEST_CASE("Material import: glTF extensions, normal scale, occlusion strength and samplers reach the .mat [smoke]")
{
    TempDir dir("luth_material_contract_gltf");
    WritePng(dir.path / "nrm.png");
    WritePng(dir.path / "occ.png");
    WritePng(dir.path / "mr.png");
    WritePng(dir.path / "base.png");
    // A decoy that an untextured material's name-based auto-bind used to grab (Bistro glass got beam textures).
    WritePng(dir.path / "contract_glass_diff.png");
    AssetDatabase::GetOrCreateUUID(dir.path / "contract_glass_diff.png", AssetType::Texture);

    const nlohmann::json materials = {
        { { "name", "Glass" },
          { "pbrMetallicRoughness", { { "baseColorFactor", { 1, 1, 1, 1 } }, { "metallicFactor", 0.0 }, { "roughnessFactor", 0.1 } } },
          { "extensions", {
              { "KHR_materials_transmission", { { "transmissionFactor", 0.9 } } },
              { "KHR_materials_volume", { { "thicknessFactor", 0.25 }, { "attenuationDistance", 2.0 },
                                          { "attenuationColor", { 0.5, 0.8, 1.0 } } } },
              { "KHR_materials_ior", { { "ior", 1.33 } } },
              { "KHR_materials_specular", { { "specularFactor", 0.2 } } },
              { "KHR_materials_clearcoat", { { "clearcoatFactor", 0.7 }, { "clearcoatRoughnessFactor", 0.2 } } } } } },
        { { "name", "Textured" },
          { "pbrMetallicRoughness", { { "baseColorTexture", { { "index", 3 } } },
                                      { "metallicRoughnessTexture", { { "index", 2 } } },
                                      { "metallicFactor", 0.5 }, { "roughnessFactor", 0.25 } } },
          { "normalTexture", { { "index", 0 }, { "scale", 0.3 } } },
          { "occlusionTexture", { { "index", 1 }, { "strength", 0.6 } } } },
        // Same image as Textured's base colour, default sampler: samplers are per image, so it gets a copy.
        { { "name", "SameImageRepeat" }, { "pbrMetallicRoughness", { { "baseColorTexture", { { "index", 4 } } } } } },
    };
    const nlohmann::json extra = {
        { "images",   { { { "uri", "nrm.png" } }, { { "uri", "occ.png" } }, { { "uri", "mr.png" } }, { { "uri", "base.png" } } } },
        { "samplers", { { { "wrapS", 33071 }, { "wrapT", 33648 }, { "magFilter", 9728 }, { "minFilter", 9984 } } } },
        { "textures", { { { "source", 0 } }, { { "source", 1 } }, { { "source", 2 } }, { { "source", 3 }, { "sampler", 0 } },
                        { { "source", 3 } } } },
    };
    const fs::path src = dir.path / "contract.gltf";
    { std::ofstream(src) << GltfWithMaterials(materials, extra); }

    const fs::path mats = ImportModel(src);

    const nlohmann::json glass = ReadJson(mats / "Glass.mat");
    CHECK(glass["transmission"].get<float>() == doctest::Approx(0.9f));
    CHECK(glass["thickness"].get<float>() == doctest::Approx(0.25f));
    CHECK(glass["thinWalled"].get<bool>() == false);
    CHECK(glass["attenuation"][3].get<float>() == doctest::Approx(2.0f));
    CHECK(glass["attenuation"][0].get<float>() == doctest::Approx(0.5f));
    CHECK(glass["ior"].get<float>() == doctest::Approx(1.33f));
    CHECK(glass["specular"].get<float>() == doctest::Approx(0.2f));
    CHECK(glass["clearcoat"].get<float>() == doctest::Approx(0.7f));
    CHECK(glass["clearcoat_roughness"].get<float>() == doctest::Approx(0.2f));
    CHECK(glass["textures"].empty());   // untextured in the source: no auto-bind on glTF

    const nlohmann::json tex = ReadJson(mats / "Textured.mat");
    CHECK(tex["metalness"].get<float>() == doctest::Approx(0.5f));   // glTF factors kept: they multiply the map
    CHECK(tex["roughness"].get<float>() == doctest::Approx(0.25f));
    CHECK(tex["normal_scale"].get<float>() == doctest::Approx(0.3f));
    Material loaded;   // through the loader too: a fresh import must not trip the legacy factor migration
    loaded.Deserialize(tex);
    CHECK(loaded.GetMetalness() == doctest::Approx(0.5f));
    CHECK(loaded.GetRoughness() == doctest::Approx(0.25f));
    CHECK(loaded.GetNormalScale() == doctest::Approx(0.3f));
    CHECK(loaded.GetOcclusionStrength() == doctest::Approx(0.6f));
    CHECK(tex["occlusion_strength"].get<float>() == doctest::Approx(0.6f));

    // Sampler 0 (clamp S, mirror T, nearest) on the base colour image only.
    MetaFile base(UUID::Invalid());
    REQUIRE(base.Load(dir.path / "base.png.meta"));
    const auto& ts = base.GetTypeSettings();
    CHECK(ts["wrap_mode"].get<int>()   == (int)TextureWrapMode::ClampToEdge);
    CHECK(ts["wrap_mode_v"].get<int>() == (int)TextureWrapMode::MirroredRepeat);
    CHECK(ts["filter_min"].get<int>()  == (int)TextureFilterMode::Nearest);
    CHECK(ts["filter_mag"].get<int>()  == (int)TextureFilterMode::Nearest);
    MetaFile nrm(UUID::Invalid());
    REQUIRE(nrm.Load(dir.path / "nrm.png.meta"));
    CHECK_FALSE(nrm.GetTypeSettings().contains("sampler_imported"));   // default sampler writes nothing

    const nlohmann::json same = ReadJson(mats / "SameImageRepeat.mat");
    REQUIRE(same["textures"].size() == 1);
    const fs::path copy = AssetDatabase::GetMetadata(UUID::FromString(same["textures"][0]["uuid"].get<std::string>())).Path;
    CHECK(copy.parent_path().filename() == "contract_Textures");
    CHECK(copy.stem().string().rfind("base_s", 0) == 0);
    CHECK(fs::exists(copy));
}

TEST_CASE("Material import: glTF spec-gloss without maps solves the factors; a specular map is not spec-gloss [smoke]")
{
    TempDir dir("luth_material_contract_specgloss");
    WritePng(dir.path / "spec.png");
    const nlohmann::json materials = {
        { { "name", "SgFactor" },
          { "extensions", { { "KHR_materials_pbrSpecularGlossiness", {
              { "diffuseFactor", { 0.5, 0.5, 0.5, 1.0 } }, { "specularFactor", { 0.04, 0.04, 0.04 } },
              { "glossinessFactor", 0.8 } } } } } },
        { { "name", "SpecLevel" },
          { "extensions", { { "KHR_materials_specular", { { "specularFactor", 0.5 }, { "specularTexture", { { "index", 0 } } } } } } } },
    };
    const nlohmann::json extra = {
        { "extensionsUsed", { "KHR_materials_pbrSpecularGlossiness", "KHR_materials_specular" } },
        { "images", { { { "uri", "spec.png" } } } },
        { "textures", { { { "source", 0 } } } },
    };
    const fs::path src = dir.path / "sg.gltf";
    { std::ofstream(src) << GltfWithMaterials(materials, extra); }
    const fs::path mats = ImportModel(src);

    const nlohmann::json sg = ReadJson(mats / "SgFactor.mat");
    CHECK(sg["metalness"].get<float>() == doctest::Approx(0.0f));   // dielectric specular: no metal
    CHECK(sg["roughness"].get<float>() == doctest::Approx(0.2f));
    CHECK(sg["color"][0].get<float>() == doctest::Approx(0.5f).epsilon(0.02));

    // A KHR_materials_specular texture must not be baked into the base colour as spec-gloss.
    const nlohmann::json lvl = ReadJson(mats / "SpecLevel.mat");
    CHECK(lvl["specular"].get<float>() == doctest::Approx(0.5f));
    CHECK(lvl["textures"].empty());
    CHECK_FALSE(fs::exists(dir.path / "sg_Textures" / "SpecLevel_baseColor_baked.png"));
}

TEST_CASE("Material import: OBJ auto-bind needs the material's name and is reported [smoke]")
{
    TempDir dir("luth_material_contract_obj");
    WritePng(dir.path / "Rock_diff.png");
    WritePng(dir.path / "scene_diff.png");   // the model's name: two materials, so not a stand-in for either
    AssetDatabase::GetOrCreateUUID(dir.path / "Rock_diff.png", AssetType::Texture);
    AssetDatabase::GetOrCreateUUID(dir.path / "scene_diff.png", AssetType::Texture);
    {
        std::ofstream mtl(dir.path / "scene.mtl");
        mtl << "newmtl Rock\nKd 0.8 0.8 0.8\nnewmtl Plaster\nKd 0.5 0.5 0.5\n";
        std::ofstream obj(dir.path / "scene.obj");
        obj << "mtllib scene.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 0 1\n"
               "usemtl Rock\nf 1/1 2/2 3/3\nusemtl Plaster\nf 2/2 4/1 3/3\n";
    }
    const fs::path mats = ImportModel(dir.path / "scene.obj");

    const nlohmann::json rock = ReadJson(mats / "Rock.mat");
    REQUIRE(rock["textures"].size() == 1);
    CHECK(rock["textures"][0]["uuid"].get<std::string>() == AssetDatabase::GetUUID(dir.path / "Rock_diff.png").ToString());
    CHECK(ReadJson(mats / "Plaster.mat")["textures"].empty());

    const ImportReport report = ModelImporter::GetLastImportReport();
    REQUIRE(report.AutoBound.size() == 1);
    CHECK(report.AutoBound[0].MaterialName == "Rock");
    CHECK(report.AutoBound[0].TexturePath.filename() == "Rock_diff.png");
}
