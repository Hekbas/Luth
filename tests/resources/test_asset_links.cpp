// Asset links survive a reimport: material ids never change, a file the database has not registered yet is not
// overwritten, textures outside the project are brought in, and what stays unresolved reaches the import report.

#include <doctest/doctest.h>

#include "luth/renderer/material/Material.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/FileSystem.h"
#include "luth/resources/Image.h"
#include "luth/resources/MetaFile.h"
#include "luth/resources/importers/ModelImporter.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace Luth;
namespace fs = std::filesystem;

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

    nlohmann::json ReadJson(const fs::path& p) { std::ifstream in(p); return nlohmann::json::parse(in); }
    void WriteText(const fs::path& p, const std::string& s) { std::ofstream out(p); out << s; }
    void WritePng(const fs::path& p)
    {
        std::vector<u8> px(4 * 4 * 4, 128);
        REQUIRE(Image::SavePng(p, px.data(), 4, 4, 4));
    }

    // Two triangles on materials Rock and Plaster, whose .mtl bodies the test writes.
    fs::path WriteObj(const fs::path& dir, const std::string& rock, const std::string& plaster)
    {
        WriteText(dir / "scene.mtl", "newmtl Rock\n" + rock + "\nnewmtl Plaster\n" + plaster + "\n");
        WriteText(dir / "scene.obj", "mtllib scene.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 0 1\n"
                                     "usemtl Rock\nf 1/1 2/2 3/3\nusemtl Plaster\nf 2/2 4/1 3/3\n");
        AssetDatabase::GetOrCreateUUID(dir / "scene.obj", AssetType::Model);
        return dir / "scene.obj";
    }

    void Import(const fs::path& src, const fs::path& out)
    {
        ModelImporter importer;
        REQUIRE(importer.Import(src, out));
    }

    void SetImportSetting(const fs::path& src, const char* key, bool on)
    {
        MetaFile meta{ UUID{} };
        REQUIRE(meta.Load(src.string() + ".meta"));
        meta.GetTypeSettings()[key] = on;
        REQUIRE(meta.Save(src.string() + ".meta"));
    }

    std::map<std::string, std::string> Snapshot(const fs::path& root)
    {
        std::map<std::string, std::string> files;
        for (const auto& e : fs::recursive_directory_iterator(root))
        {
            std::string body = "<dir>";
            if (e.is_regular_file())
            {
                std::ifstream in(e.path(), std::ios::binary);
                std::stringstream ss; ss << in.rdbuf();
                body = std::to_string(e.last_write_time().time_since_epoch().count()) + ss.str();
            }
            files[e.path().string()] = body;
        }
        return files;
    }

    struct ReadOnlySources
    {
        ReadOnlySources()  { AssetDatabase::SetSourcesReadOnly(true); }
        ~ReadOnlySources() { AssetDatabase::SetSourcesReadOnly(false); }
    };
}

TEST_CASE("Asset links: a reimport gives the same material ids when the files and sidecars are gone [smoke]")
{
    TempDir dir("luth_links_ids"), out("luth_links_ids_out");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    Import(src, out.path / "a.luth");
    const UUID id = AssetDatabase::GetUUID(rock);
    REQUIRE(id.IsValid());

    fs::remove_all(dir.path / "scene_Materials");
    AssetDatabase::UnregisterAsset(id);
    Import(src, out.path / "a.luth");
    CHECK(AssetDatabase::GetUUID(rock) == id);

    // A material the user moved keeps the id; the one the reimport makes in its place cannot share it.
    const fs::path moved = dir.path / "MyRock.mat";
    fs::rename(rock, moved);
    fs::rename(rock.string() + ".meta", moved.string() + ".meta");
    AssetDatabase::UnregisterAsset(id);
    AssetDatabase::RegisterAsset(moved, id, AssetType::Material);
    Import(src, out.path / "a.luth");
    CHECK(AssetDatabase::GetUUID(rock).IsValid());
    CHECK(AssetDatabase::GetUUID(rock) != id);
}

TEST_CASE("Asset links: a material the database has not registered yet is not overwritten [smoke]")
{
    TempDir dir("luth_links_keep"), out("luth_links_keep_out");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    Import(src, out.path / "a.luth");
    const UUID id = AssetDatabase::GetUUID(rock);
    nlohmann::json edited = ReadJson(rock);
    edited["color"] = { 0.1, 0.2, 0.3, 1.0 };
    WriteText(rock, edited.dump(4));

    // The state a closing app, or a folder dropped into a running one, hands the importer.
    AssetDatabase::UnregisterAsset(id);
    Import(src, out.path / "a.luth");
    CHECK(ReadJson(rock)["color"][0].get<f32>() == doctest::Approx(0.1f));
    CHECK(AssetDatabase::GetUUID(rock) == id);
}

TEST_CASE("Asset links: a base colour map is not multiplied by a black factor [smoke]")
{
    TempDir dir("luth_links_black"), out("luth_links_black_out");
    WritePng(dir.path / "bound.png");
    WritePng(dir.path / "Plaster_diff.png");
    const fs::path src = WriteObj(dir.path, "Kd 0 0 0\nmap_Kd bound.png", "Kd 0.25 0.25 0.25");
    Import(src, out.path / "a.luth");
    const nlohmann::json rock = ReadJson(dir.path / "scene_Materials" / "Rock.mat");
    REQUIRE(rock["textures"].size() == 1);
    CHECK(rock["color"] == nlohmann::json({ 1.0f, 1.0f, 1.0f, 1.0f }));

    // Bound by name: the source knew nothing of the map, so its factor says nothing about it.
    const nlohmann::json plaster = ReadJson(dir.path / "scene_Materials" / "Plaster.mat");
    REQUIRE(plaster["textures"].size() == 1);
    CHECK(plaster["color"] == nlohmann::json({ 1.0f, 1.0f, 1.0f, 1.0f }));
}

TEST_CASE("Asset links: an OBJ tint on its own map survives [smoke]")
{
    TempDir dir("luth_links_tint"), out("luth_links_tint_out");
    WritePng(dir.path / "bound.png");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.1 0.1\nmap_Kd bound.png", "Kd 0 0 0");
    SetImportSetting(src, "convention_auto_bind", false);   // other tests registered a Plaster map
    Import(src, out.path / "a.luth");
    CHECK(ReadJson(dir.path / "scene_Materials" / "Rock.mat")["color"][1].get<f32>()
          == doctest::Approx(Image::SrgbToLinear(0.1f)).epsilon(1e-3));
    CHECK(ReadJson(dir.path / "scene_Materials" / "Plaster.mat")["color"][0].get<f32>() == 0.0f);   // no map: black is black
}

TEST_CASE("Asset links: a texture outside the project is copied in, never referenced in place [smoke]")
{
    TempDir dir("luth_links_ext"), author("luth_links_author"), out("luth_links_ext_out");
    const fs::path outside = author.path / "falcon_color.png";
    WritePng(outside);
    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + outside.generic_string(), "Kd 0.5 0.5 0.5");
    Import(src, out.path / "a.luth");

    const nlohmann::json rock = ReadJson(dir.path / "scene_Materials" / "Rock.mat");
    REQUIRE(rock["textures"].size() == 1);
    const UUID tex = UUID::FromString(rock["textures"][0]["uuid"].get<std::string>());
    CHECK(AssetDatabase::GetMetadata(tex).Path == dir.path / "scene_Textures" / "falcon_color.png");
    CHECK(fs::exists(dir.path / "scene_Textures" / "falcon_color.png.meta"));
    CHECK_FALSE(fs::exists(outside.string() + ".meta"));

    // The project's own copy wins over the author's, wherever it sits under the model.
    TempDir dir2("luth_links_ext2");
    fs::create_directories(dir2.path / "MF_Textures");
    WritePng(dir2.path / "MF_Textures" / "falcon_color.png");
    const fs::path src2 = WriteObj(dir2.path, "Kd 1 1 1\nmap_Kd " + outside.generic_string(), "Kd 0.5 0.5 0.5");
    Import(src2, out.path / "b.luth");
    const nlohmann::json rock2 = ReadJson(dir2.path / "scene_Materials" / "Rock.mat");
    REQUIRE(rock2["textures"].size() == 1);
    CHECK(AssetDatabase::GetMetadata(UUID::FromString(rock2["textures"][0]["uuid"].get<std::string>())).Path
          == dir2.path / "MF_Textures" / "falcon_color.png");
}

TEST_CASE("Asset links: a kept material's dead texture id reaches the import report [smoke]")
{
    TempDir dir("luth_links_dead"), out("luth_links_dead_out");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    Import(src, out.path / "a.luth");
    CHECK_FALSE(ModelImporter::GetLastImportReport().HasUnresolved());
    const u32 serial = ModelImporter::GetLastImportReport().Serial;

    const UUID dead;
    nlohmann::json m = ReadJson(rock);
    m["textures"].push_back({ { "type", (int)MapType::Normal }, { "uuid", dead.ToString() }, { "uv", 0 }, { "useTexture", true } });
    WriteText(rock, m.dump(4));
    Import(src, out.path / "a.luth");
    const ImportReport report = ModelImporter::GetLastImportReport();
    REQUIRE(report.Unresolved.size() == 1);
    CHECK(report.Unresolved[0].MaterialName == "Rock");
    CHECK(report.Unresolved[0].Type == MapType::Normal);
    CHECK(report.Unresolved[0].DeadId == dead);
    CHECK(report.Serial != serial);   // a second import of the same model is news
}

TEST_CASE("Asset links: with read-only sources an import writes nothing beside them [smoke]")
{
    TempDir dir("luth_links_ro"), out("luth_links_ro_out");
    WritePng(dir.path / "bound.png");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8\nmap_Kd bound.png", "Kd 0.5 0.5 0.5");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    Import(src, out.path / "a.luth");
    const UUID id = AssetDatabase::GetUUID(rock);
    SetImportSetting(src, "refresh_materials_on_reimport", true);
    nlohmann::json edited = ReadJson(rock);
    edited["color"] = { 0.1, 0.2, 0.3, 1.0 };
    WriteText(rock, edited.dump(4));

    ReadOnlySources ro;
    const auto before = Snapshot(dir.path);
    Import(src, out.path / "b.luth");
    CHECK(fs::exists(out.path / "b.luth"));          // the artifact still cooks
    CHECK(Snapshot(dir.path) == before);
    CHECK(AssetDatabase::GetUUID(rock) == id);
    CHECK(ModelImporter::GetLastImportReport().Deferred > 0);   // both refreshes wait for a writable import

    // Never imported: no materials to point at, said out loud, and nothing written.
    TempDir fresh("luth_links_ro_fresh");
    const fs::path src2 = WriteObj(fresh.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    CHECK_FALSE(fs::exists(src2.string() + ".meta"));
    const auto before2 = Snapshot(fresh.path);
    Import(src2, out.path / "c.luth");
    CHECK(Snapshot(fresh.path) == before2);
    CHECK(ModelImporter::GetLastImportReport().Deferred > 0);
}
