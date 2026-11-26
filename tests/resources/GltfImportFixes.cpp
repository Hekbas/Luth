// glTF import: node transforms that glm::decompose rejects, rotated roots, mirrored skinned meshes, and the material
// values Assimp drops or defaults differently from the specification.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"   // Entity.h uses LH_CORE_ASSERT without the engine PCH
#include "luth/renderer/material/Material.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetSerializer.h"
#include "luth/resources/Image.h"
#include "luth/resources/importers/ModelImporter.h"
#include "luth/scene/Components.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Scene.h"

#include <nlohmann/json.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Luth;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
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

    // Accumulates typed arrays into one .bin with a bufferView and an accessor each.
    struct GltfBuffer
    {
        std::vector<u8> bytes;
        json views = json::array(), accessors = json::array();

        template<class T>
        int Add(const std::vector<T>& data, int componentType, const char* type, int components)
        {
            while (bytes.size() % 4) bytes.push_back(0);
            const size_t size = data.size() * sizeof(T);
            views.push_back({ { "buffer", 0 }, { "byteOffset", bytes.size() }, { "byteLength", size } });
            bytes.resize(bytes.size() + size);
            std::memcpy(bytes.data() + bytes.size() - size, data.data(), size);
            json a = { { "bufferView", views.size() - 1 }, { "componentType", componentType },
                       { "count", data.size() / components }, { "type", type } };
            accessors.push_back(a);
            return (int)accessors.size() - 1;
        }
    };

    // A triangle facing +Z with UVs whose tangent basis is right-handed (U along +X, V along +Y in glTF's flipped V).
    struct Tri { int pos, nrm, uv, idx; };
    Tri AddTriangle(GltfBuffer& b)
    {
        Tri t;
        t.pos = b.Add<f32>({ 0, 0, 0,  1, 0, 0,  0, 1, 0 }, 5126, "VEC3", 3);
        b.accessors.back()["min"] = { 0, 0, 0 };
        b.accessors.back()["max"] = { 1, 1, 0 };
        t.nrm = b.Add<f32>({ 0, 0, 1,  0, 0, 1,  0, 0, 1 }, 5126, "VEC3", 3);
        t.uv  = b.Add<f32>({ 0, 1,  1, 1,  0, 0 }, 5126, "VEC2", 2);
        t.idx = b.Add<u16>({ 0, 1, 2 }, 5123, "SCALAR", 1);
        return t;
    }

    json Primitive(const Tri& t, int material = -1)
    {
        json p = { { "attributes", { { "POSITION", t.pos }, { "NORMAL", t.nrm }, { "TEXCOORD_0", t.uv } } },
                   { "indices", t.idx } };
        if (material >= 0) p["material"] = material;
        return p;
    }

    fs::path WriteGltf(const fs::path& dir, const char* stem, const GltfBuffer& b, json g)
    {
        const std::string bin = std::string(stem) + ".bin";
        std::ofstream(dir / bin, std::ios::binary).write((const char*)b.bytes.data(), b.bytes.size());
        g["asset"]       = { { "version", "2.0" } };
        g["buffers"]     = json::array({ { { "uri", bin }, { "byteLength", b.bytes.size() } } });
        g["bufferViews"] = b.views;
        g["accessors"]   = b.accessors;
        g["scene"]       = 0;
        const fs::path src = dir / (std::string(stem) + ".gltf");
        std::ofstream(src) << g.dump(2);
        return src;
    }

    ModelAssetData ImportModel(const fs::path& src)
    {
        AssetDatabase::GetOrCreateUUID(src, AssetType::Model);
        ModelImporter importer;
        const fs::path out = src.parent_path() / (src.stem().string() + ".luth");
        REQUIRE(importer.Import(src, out));
        ModelAssetData data;
        REQUIRE(AssetSerializer::DeserializeModel(out, data));
        return data;
    }

    json ReadMat(const fs::path& src, const std::string& name)
    {
        std::ifstream in(src.parent_path() / (src.stem().string() + "_Materials") / (name + ".mat"));
        REQUIRE(in.good());
        return json::parse(in);
    }

    // One mesh per material, referenced by the scene in `order`: Assimp numbers materials by first use.
    fs::path WriteMaterials(const fs::path& dir, const char* stem, const json& materials, const std::vector<int>& order,
                            json extra = json::object())
    {
        GltfBuffer b;
        const Tri t = AddTriangle(b);
        json g = std::move(extra);
        g["materials"] = materials;
        g["meshes"] = json::array();
        g["nodes"]  = json::array();
        json roots  = json::array();
        for (int m : order)
        {
            g["meshes"].push_back({ { "primitives", json::array({ Primitive(t, m) }) } });
            g["nodes"].push_back({ { "mesh", g["meshes"].size() - 1 } });
            roots.push_back(g["nodes"].size() - 1);
        }
        g["scenes"] = json::array({ { { "nodes", roots } } });
        return WriteGltf(dir, stem, b, g);
    }

    void CheckSameMatrix(const Mat4& a, const Mat4& b, f32 eps)
    {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
            {
                CAPTURE(c); CAPTURE(r);
                CHECK(std::abs(a[c][r] - b[c][r]) <= eps);
            }
    }

    bool HasDegraded(const std::string& needle)
    {
        for (const auto& d : ModelImporter::GetLastImportReport().Degraded)
            if (d.Reason.find(needle) != std::string::npos) return true;
        return false;
    }
}

TEST_CASE("Transform: decompose rebuilds rotated, tiny, mirrored and flattened matrices [smoke]")
{
    const Quat q = Math::Normalize(Quat(0.8f, 0.3f, -0.4f, 0.35f));
    for (const Vec3 s : { Vec3(1.0f), Vec3(2.0f, 0.5f, 3.0f), Vec3(0.0001f), Vec3(1e-6f), Vec3(1.0f, 1e-5f, 1e-4f),
                          Vec3(-0.001f, 0.001f, 0.001f), Vec3(1.0f, 0.0f, 1.0f), Vec3(0.0f, 0.0f, 2.0f), Vec3(0.0f) })
    {
        CAPTURE(s.x); CAPTURE(s.y); CAPTURE(s.z);
        const Mat4 m = ComposeTransform(Vec3(1.0f, -2.0f, 3.0f), q, s);
        Vec3 t, scale; Quat r;
        DecomposeTransform(m, t, r, scale);
        const f32 size = Math::Max(Math::Abs(s.x), Math::Max(Math::Abs(s.y), Math::Abs(s.z)));
        Mat4 a = ComposeTransform(t, r, scale), b = m;
        CHECK(Math::Length(Vec3(a[3]) - Vec3(b[3])) <= 1e-5f);
        a[3] = b[3] = Vec4(0.0f);
        CheckSameMatrix(a, b, 1e-5f * size);
    }

    // Collapsed axes leave the rotation open: an unrotated matrix must not gain one.
    for (const Vec3 s : { Vec3(0.0f), Vec3(0.0f, 0.0f, 2.0f), Vec3(3.0f, 0.0f, 0.0f), Vec3(1.0f, 0.0f, 1.0f) })
    {
        CAPTURE(s.x); CAPTURE(s.y); CAPTURE(s.z);
        Vec3 t, scale; Quat r;
        DecomposeTransform(Math::Scale(Mat4(1.0f), s), t, r, scale);
        CHECK(std::abs(r.w) == doctest::Approx(1.0f));
    }
}

TEST_CASE("Model import: a node scaled below 0.0049 keeps its transform [smoke]")
{
    TempDir dir("luth_gltf_fixes_scale");
    GltfBuffer b;
    const Tri t = AddTriangle(b);
    const json g = {
        { "meshes", json::array({ { { "primitives", json::array({ Primitive(t) }) } } }) },
        { "nodes", json::array({ { { "name", "Root" }, { "children", { 1, 2 } } },
                                 { { "name", "Tiny" }, { "mesh", 0 }, { "scale", { 0.0001, 0.0001, 0.0001 } },
                                   { "translation", { 1, 2, 3 } } },
                                 { { "name", "Plain" }, { "mesh", 0 } } }) },
        { "scenes", json::array({ { { "nodes", { 0 } } } }) },
    };
    const ModelAssetData m = ImportModel(WriteGltf(dir.path, "scale", b, g));
    bool found = false;
    for (const ModelNode& n : m.Nodes)
        if (n.Name == "Tiny")
        {
            found = true;
            CHECK(n.Scale.x == doctest::Approx(0.0001f).epsilon(0.001));
            CHECK(n.Scale.z == doctest::Approx(0.0001f).epsilon(0.001));
            CHECK(n.Translation.y == doctest::Approx(2.0f));
        }
    CHECK(found);
}

TEST_CASE("Scene: instantiating a model folds a skipped root without inverting its child's rotation [smoke]")
{
    struct TreeModel : Model
    {
        explicit TreeModel(std::vector<ModelNode> nodes)
        {
            Handle = UUID();
            SetSceneGraph(std::move(nodes), {}, {});
            m_ModelInfo.Meshes.resize(1);
        }
    };
    ModelNode root, child;
    root.Name = "Root";
    root.ParentIndex = -1;
    root.Rotation = Math::Normalize(Quat(0.9f, 0.1f, 0.4f, 0.0f));
    child.Name = "Body";
    child.ParentIndex = 0;
    child.MeshIndices = { 0 };
    child.Rotation = Math::Normalize(Quat(0.7f, 0.0f, 0.2f, 0.5f));
    child.Translation = Vec3(1.0f, 2.0f, 3.0f);
    child.Scale = Vec3(2.0f);
    const Mat4 want = ComposeTransform(root.Translation, root.Rotation, root.Scale)
                    * ComposeTransform(child.Translation, child.Rotation, child.Scale);

    Scene scene;
    Entity e = scene.InstantiateModel(std::make_shared<TreeModel>(std::vector<ModelNode>{ root, child }), {});
    REQUIRE(e.IsValid());
    const auto& tr = e.GetComponent<Component::Transform>();
    CheckSameMatrix(ComposeTransform(tr.Position, Quat(Math::Radians(tr.Rotation)), tr.Scale), want, 1e-4f);
}

TEST_CASE("Model import: skinned meshes under a mirror face outwards, at bind pose and animated [smoke]")
{
    // glTF ignores the node of a skinned mesh: a clip shows joint x inverse bind x vertex, so only a mirror the skeleton
    // carries may stay in the mesh.
    struct Case { const char* name; f32 mesh, armature, ibm; };
    const Case cases[] = {
        { "plain",        1.0f,  1.0f,  1.0f },
        { "mesh_node",   -1.0f,  1.0f,  1.0f },   // cancels
        { "both",        -1.0f, -1.0f,  1.0f },   // mirrored
        { "in_bind",     -1.0f, -1.0f, -1.0f },   // mirrored joints, undone by their inverse bind
        { "armature",     1.0f, -1.0f,  1.0f },   // mirrored by the skeleton alone
    };
    TempDir dir("luth_gltf_fixes_mirror");
    f32 reference = 0.0f;   // the plain import fixes the engine's V convention
    for (const Case& c : cases)
    {
        CAPTURE(c.name);
        GltfBuffer b;
        const Tri t = AddTriangle(b);
        const int joints  = b.Add<u8>({ 0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0 }, 5121, "VEC4", 4);
        const int weights = b.Add<f32>({ 1, 0, 0, 0,  1, 0, 0, 0,  1, 0, 0, 0 }, 5126, "VEC4", 4);
        const int ibm     = b.Add<f32>({ c.ibm, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 }, 5126, "MAT4", 16);
        json prim = Primitive(t);
        prim["attributes"]["JOINTS_0"]  = joints;
        prim["attributes"]["WEIGHTS_0"] = weights;
        const json g = {
            { "meshes", json::array({ { { "primitives", json::array({ prim }) } } }) },
            { "nodes", json::array({ { { "name", "Root" }, { "children", { 1, 2 } } },
                                     { { "name", "Skinned" }, { "mesh", 0 }, { "skin", 0 }, { "scale", { c.mesh, 1, 1 } } },
                                     { { "name", "Armature" }, { "children", { 3 } }, { "scale", { c.armature, 1, 1 } } },
                                     { { "name", "Joint" } } }) },
            { "skins", json::array({ { { "joints", { 3 } }, { "inverseBindMatrices", ibm } } }) },
            { "scenes", json::array({ { { "nodes", { 0 } } } }) },
        };
        const ModelAssetData m = ImportModel(WriteGltf(dir.path, c.name, b, g));
        REQUIRE(m.IsSkinned);
        REQUIRE(m.Meshes.size() == 1);
        const MeshData& mesh = m.Meshes[0];
        REQUIRE(mesh.SkinnedVertices.size() == 3);
        REQUIRE(mesh.Indices.size() == 3);
        const i32 joint = m.SkeletonData.FindBone("Joint");
        REQUIRE(joint >= 0);

        // A clip that holds the file's own joint pose.
        const Mat4 jointWorld = Math::Scale(Mat4(1.0f), Vec3(c.armature, 1.0f, 1.0f));
        const Mat4 animated = jointWorld * m.SkeletonData.Bones[joint].InverseBindPose;
        for (const Mat4& skin : { Mat4(1.0f), animated })
        {
            CAPTURE(skin[0][0]);
            Vec3 p[3], n[3], tan[3]; Vec2 uv[3]; f32 sign = 0.0f;
            for (int i = 0; i < 3; ++i)
            {
                const SkinnedVertex& v = mesh.SkinnedVertices[mesh.Indices[i]];
                p[i] = Vec3(skin * Vec4(v.Position, 1.0f));
                n[i] = ConvertToNormalMatrix(skin) * v.Normal;
                tan[i] = Mat3(skin) * Vec3(v.Tangent);
                uv[i] = v.TexCoord0;
                sign = v.Tangent.w;
            }
            CHECK(Math::Dot(Math::Cross(p[1] - p[0], p[2] - p[0]), n[0]) > 0.0f);

            const Vec3 e1 = p[1] - p[0], e2 = p[2] - p[0];
            const Vec2 d1 = uv[1] - uv[0], d2 = uv[2] - uv[0];
            const f32 det = d1.x * d2.y - d2.x * d1.y;
            const Vec3 dPdU = (e1 * d2.y - e2 * d1.y) * (1.0f / det), dPdV = (e2 * d1.x - e1 * d2.x) * (1.0f / det);
            CHECK(Math::Dot(tan[0], dPdU) > 0.0f);
            const f32 side = Math::Dot(Math::Cross(n[0], tan[0]) * sign, dPdV);
            if (reference == 0.0f) reference = side;
            REQUIRE(reference != 0.0f);
            CHECK(side * reference > 0.0f);

            // Both poses show what glTF defines: joint x inverse bind x vertex.
            f32 farthest = 0.0f;
            for (const Vec3& q : p) farthest = std::abs(q.x) > std::abs(farthest) ? q.x : farthest;
            CHECK(farthest == doctest::Approx(c.armature * c.ibm));
        }
    }
}

TEST_CASE("Material import: specular factor 0 and specular colours above 1 survive [smoke]")
{
    TempDir dir("luth_gltf_fixes_specular");
    auto spec = [](const char* name, json ext) {
        json m = { { "extensions", { { "KHR_materials_specular", std::move(ext) } } } };
        if (*name) m["name"] = name;
        return m;
    };
    // Two unnamed materials, and a scene that uses the array out of order: only the traversal order tells them apart.
    const json materials = {
        spec("FactorZero", { { "specularFactor", 0.0 } }),
        spec("Default", json::object()),
        spec("Hdr", { { "specularColorFactor", { 25.0, 25.0, 25.0 } } }),
        spec("HdrHalf", { { "specularFactor", 0.5 }, { "specularColorFactor", { 4.0, 4.0, 4.0 } } }),
        spec("HdrSaturated", { { "specularFactor", 0.5 }, { "specularColorFactor", { 50.0, 50.0, 50.0 } } }),
        spec("", { { "specularFactor", 0.0 } }),
        spec("", { { "specularFactor", 0.25 } }),
        { { "name", "Unused" } },
    };
    const fs::path src = WriteMaterials(dir.path, "spec", materials, { 6, 3, 0, 5, 2, 1, 4 },
                                        { { "extensionsUsed", { "KHR_materials_specular" } } });
    ImportModel(src);

    CHECK(ReadMat(src, "FactorZero").value("specular", 1.0f) == 0.0f);
    CHECK(ReadMat(src, "Default").value("specular", 1.0f) == 1.0f);
    CHECK(ReadMat(src, "Hdr").value("specular", 1.0f) == doctest::Approx(25.0f));
    CHECK(ReadMat(src, "HdrHalf").value("specular", 1.0f) == doctest::Approx(2.0f));
    CHECK(ReadMat(src, "HdrSaturated").value("specular", 1.0f) == doctest::Approx(12.5f));   // min(F0 x colour, 1) x factor
    CHECK(ReadMat(src, "Material_0").value("specular", 1.0f) == doctest::Approx(0.25f));   // first used
    CHECK(ReadMat(src, "Material_3").value("specular", 1.0f) == 0.0f);

    Material loaded;
    loaded.Deserialize(ReadMat(src, "Hdr"));
    CHECK(loaded.GetSpecular() == doctest::Approx(25.0f));
}

TEST_CASE("Material import: values Assimp read survive a file whose JSON a strict parser rejects [smoke]")
{
    TempDir dir("luth_gltf_fixes_latin1");
    const json materials = {
        { { "name", "Lamp" }, { "emissiveFactor", { 1, 1, 1 } },
          { "extensions", { { "KHR_materials_emissive_strength", { { "emissiveStrength", 10.0 } } },
                            { "KHR_materials_specular", { { "specularFactor", 0.5 } } } } } },
        { { "name", "Plain" }, { "emissiveFactor", { 1, 1, 1 } } },
    };
    const fs::path src = WriteMaterials(dir.path, "latin1", materials, { 0, 1 }, { { "extensionsUsed",
        { "KHR_materials_emissive_strength", "KHR_materials_specular" } }, { "extras", { { "author", "@@" } } } });
    std::string text;
    {
        std::ifstream in(src, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    REQUIRE(text.find("@@") != std::string::npos);
    text.replace(text.find("@@"), 2, "\xE9\xE8");   // Latin-1, not UTF-8
    { std::ofstream(src, std::ios::binary) << text; }
    ImportModel(src);

    CHECK(ReadMat(src, "Lamp").value("specular", 1.0f) == doctest::Approx(0.5f));
    CHECK(ReadMat(src, "Lamp")["emissive"][3].get<f32>()
          == doctest::Approx(10.0f * ReadMat(src, "Plain")["emissive"][3].get<f32>()));
}

TEST_CASE("Material import: emissive defaults and UV set follow glTF [smoke]")
{
    TempDir dir("luth_gltf_fixes_emissive");
    {
        std::vector<u8> px(4 * 4 * 4, 255);
        REQUIRE(Image::SavePng(dir.path / "glow.png", px.data(), 4, 4, 4));
    }
    const json materials = {
        { { "name", "TextureOnly" }, { "emissiveTexture", { { "index", 0 } } } },
        { { "name", "SecondUv" }, { "emissiveFactor", { 1, 1, 1 } }, { "emissiveTexture", { { "index", 0 }, { "texCoord", 1 } } } },
        { { "name", "BareStrength" }, { "emissiveFactor", { 1, 1, 1 } },
          { "extensions", { { "KHR_materials_emissive_strength", json::object() } } } },
    };
    const fs::path src = WriteMaterials(dir.path, "emissive", materials, { 0, 1, 2 }, {
        { "extensionsUsed", { "KHR_materials_emissive_strength" } },
        { "images", json::array({ { { "uri", "glow.png" } } }) },
        { "textures", json::array({ { { "source", 0 } } }) } });
    ImportModel(src);

    // glTF's emissiveFactor defaults to 0, so a texture alone emits nothing.
    Material off;
    off.Deserialize(ReadMat(src, "TextureOnly"));
    CHECK(Math::Length(off.GetEmissiveColor()) == 0.0f);

    CHECK(ReadMat(src, "SecondUv")["textures"][0]["uv"].get<int>() == 1);
    Material second, first;
    second.Deserialize(ReadMat(src, "SecondUv"));
    first.Deserialize(ReadMat(src, "TextureOnly"));
    second.UpdateGPUData();
    first.UpdateGPUData();
    CHECK(((second.GetGPUData().flags >> 26) & 3u) == 1u);   // material.slang UV_SHIFT_EMISSIVE
    CHECK(((first.GetGPUData().flags >> 26) & 3u) == 0u);

    // emissiveStrength defaults to 1 inside the extension.
    CHECK(ReadMat(src, "BareStrength")["emissive"][3].get<f32>() > 0.0f);
}

TEST_CASE("Model import: glTF extensions the engine drops are reported [smoke]")
{
    TempDir dir("luth_gltf_fixes_ext");
    const json materials = {
        { { "name", "Brushed" }, { "extensions", { { "KHR_materials_anisotropy", { { "anisotropyStrength", 0.8 } } } } } },
        { { "name", "Flat" }, { "extensions", { { "KHR_materials_unlit", json::object() } } } },
        { { "name", "Plain" }, { "extensions", { { "KHR_materials_ior", { { "ior", 1.4 } } } } } },
    };
    const fs::path src = WriteMaterials(dir.path, "ext", materials, { 0, 1, 2 }, { { "extensionsUsed",
        { "KHR_materials_anisotropy", "KHR_materials_unlit", "KHR_materials_ior", "KHR_materials_variants" } } });
    ImportModel(src);

    CHECK(HasDegraded("KHR_materials_anisotropy"));
    CHECK(HasDegraded("KHR_materials_unlit"));
    CHECK(HasDegraded("KHR_materials_variants"));   // declared by the file, not tied to a material
    CHECK_FALSE(HasDegraded("KHR_materials_ior"));

    ImportModel(src);   // the .mat files exist now and are kept: the report must not depend on writing them
    CHECK(HasDegraded("KHR_materials_anisotropy"));
    CHECK(HasDegraded("KHR_materials_unlit"));
}
