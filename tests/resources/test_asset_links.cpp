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

namespace
{
    std::string Bytes(const fs::path& p)
    {
        std::ifstream in(p, std::ios::binary);
        std::stringstream ss; ss << in.rdbuf();
        return ss.str();
    }

    void WriteBytes(const fs::path& p, const std::string& s)
    {
        std::ofstream out(p, std::ios::binary);
        out.write(s.data(), (std::streamsize)s.size());
    }

    // Uncompressed 4x4 images: two of them always have the same size, whatever they show.
    std::string Tga(char value)
    {
        std::string s(18, '\0');
        s[2] = 2; s[12] = 4; s[14] = 4; s[16] = 24;
        return s + std::string(4 * 4 * 3, value);
    }
    std::string Bmp(char value)
    {
        std::string s(54, '\0');
        s[0] = 'B'; s[1] = 'M'; s[2] = 102; s[10] = 54; s[14] = 40; s[18] = 4; s[22] = 4; s[26] = 1; s[28] = 24; s[34] = 48;
        return s + std::string(48, value);
    }

    fs::path BoundTexture(const fs::path& mat)
    {
        const nlohmann::json j = ReadJson(mat);
        if (j["textures"].empty()) return {};
        return AssetDatabase::GetMetadata(UUID::FromString(j["textures"][0]["uuid"].get<std::string>())).Path;
    }

    fs::path SampleModels()
    {
        return fs::path(__FILE__).parent_path().parent_path().parent_path() / "samples" / "assets" / "models";
    }
}

TEST_CASE("Asset links: a refresh that changes nothing leaves the files alone [smoke]")
{
    TempDir dir("luth_links_same_text"), out("luth_links_same_text_out");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat", plaster = dir.path / "scene_Materials" / "Plaster.mat";
    Import(src, out.path / "a.luth");
    SetImportSetting(src, "refresh_materials_on_reimport", true);

    // A git checkout on Windows: CRLF, and a hand-made file ends in a newline.
    auto Crlf = [](std::string s) {
        for (size_t i = 0; (i = s.find('\n', i)) != std::string::npos; i += 2) s.replace(i, 1, "\r\n");
        return s;
    };
    const std::string plain = Bytes(rock);
    REQUIRE(plain.find('\r') == std::string::npos);
    WriteBytes(rock, Crlf(plain));
    WriteBytes(plaster, Crlf(Bytes(plaster)) + "\r\n");
    const auto before = Snapshot(dir.path);
    Import(src, out.path / "b.luth");
    CHECK(Snapshot(dir.path) == before);   // bytes and write times

    // A real change is written, in the line endings the file had.
    nlohmann::json edited = ReadJson(rock);
    edited["color"] = { 0.1, 0.2, 0.3, 1.0 };
    WriteBytes(rock, Crlf(edited.dump(4)));
    Import(src, out.path / "c.luth");
    CHECK(Bytes(rock) == Crlf(plain));

    MetaFile meta{ UUID{} };
    REQUIRE(meta.Load(rock.string() + ".meta"));
    const auto sidecar = Snapshot(dir.path);
    CHECK(meta.Save(rock.string() + ".meta"));
    CHECK(Snapshot(dir.path) == sidecar);
}

TEST_CASE("Asset links: outside textures that share a file name each keep their own image [smoke]")
{
    TempDir dir("luth_links_same"), author("luth_links_same_author"), out("luth_links_same_out");
    fs::create_directories(author.path / "a");
    fs::create_directories(author.path / "b");
    WriteBytes(author.path / "a" / "diffuse.tga", Tga(10));
    WriteBytes(author.path / "b" / "diffuse.tga", Tga(90));
    // Another model's texture of that name, in the same folder tree.
    fs::create_directories(dir.path / "other_Textures");
    WriteBytes(dir.path / "other_Textures" / "diffuse.tga", Tga(50));
    AssetDatabase::GetOrCreateUUID(dir.path / "other_Textures" / "diffuse.tga", AssetType::Texture);

    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + (author.path / "a" / "diffuse.tga").generic_string(),
                                  "Kd 1 1 1\nmap_Kd " + (author.path / "b" / "diffuse.tga").generic_string());
    Import(src, out.path / "a.luth");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat", plaster = dir.path / "scene_Materials" / "Plaster.mat";
    const fs::path first = BoundTexture(rock), second = BoundTexture(plaster);
    CHECK(Bytes(first) == Tga(10));
    CHECK(Bytes(second) == Tga(90));

    // A refreshing reimport finds the same copies again instead of piling up new ones.
    SetImportSetting(src, "refresh_materials_on_reimport", true);
    Import(src, out.path / "a.luth");
    CHECK(BoundTexture(rock) == first);
    CHECK(BoundTexture(plaster) == second);
}

TEST_CASE("Asset links: the model's own edited copy wins over the author's file [smoke]")
{
    TempDir dir("luth_links_edit"), author("luth_links_edit_author"), out("luth_links_edit_out");
    WriteBytes(author.path / "skin.tga", Tga(10));
    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + (author.path / "skin.tga").generic_string(), "Kd 1 1 1");
    SetImportSetting(src, "refresh_materials_on_reimport", true);
    Import(src, out.path / "a.luth");
    WriteBytes(dir.path / "scene_Textures" / "skin.tga", Tga(77));
    Import(src, out.path / "a.luth");
    CHECK(Bytes(BoundTexture(dir.path / "scene_Materials" / "Rock.mat")) == Tga(77));
}

TEST_CASE("Asset links: only images come in from outside, in a format the project scan knows [smoke]")
{
    TempDir dir("luth_links_kind"), author("luth_links_kind_author"), out("luth_links_kind_out");
    WriteText(author.path / "notes.txt", "private");
    WriteText(author.path / "fake.png", "not an image");
    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + (author.path / "notes.txt").generic_string(),
                                  "Kd 1 1 1\nmap_Kd " + (author.path / "fake.png").generic_string());
    SetImportSetting(src, "convention_auto_bind", false);
    Import(src, out.path / "a.luth");
    CHECK_FALSE(fs::exists(dir.path / "scene_Textures" / "notes.txt"));
    CHECK_FALSE(fs::exists(dir.path / "scene_Textures" / "fake.png"));
    CHECK(ModelImporter::GetLastImportReport().Unresolved.size() == 2);

    // A format the scan does not register would be dead on the next launch, so it lands as one it does.
    TempDir dir2("luth_links_kind2");
    WriteBytes(author.path / "wall.bmp", Bmp(60));
    const fs::path src2 = WriteObj(dir2.path, "Kd 1 1 1\nmap_Kd " + (author.path / "wall.bmp").generic_string(), "Kd 1 1 1");
    Import(src2, out.path / "b.luth");
    const fs::path bound = BoundTexture(dir2.path / "scene_Materials" / "Rock.mat");
    CHECK(FileSystem::ClassifyFileType(bound) == AssetType::Texture);
    const Image::LoadResult8 img = Image::Load(bound);
    REQUIRE(img.valid);
    CHECK(img.width == 4);
    CHECK(img.pixels[0] == 60);
}

TEST_CASE("Asset links: a read-only import owes the clips that changed, not only the missing ones [smoke]")
{
    TempDir dir("luth_links_clips"), out("luth_links_clips_out");
    fs::copy(SampleModels() / "Walking", dir.path / "Walking", fs::copy_options::recursive);
    const fs::path src = dir.path / "Walking" / "Walking.fbx";
    AssetDatabase::GetOrCreateUUID(src, AssetType::Model);
    Import(src, out.path / "a.luth");   // every side file up to date

    ReadOnlySources ro;
    Import(src, out.path / "b.luth");
    CHECK(ModelImporter::GetLastImportReport().Deferred == 0);

    const fs::path clip = dir.path / "Walking" / "Walking_Animations" / "mixamo.com.anim";
    REQUIRE(fs::exists(clip));
    WriteBytes(clip, Bytes(clip) + "old");   // what an earlier version of the source left behind
    const auto before = Snapshot(dir.path);
    Import(src, out.path / "b.luth");
    CHECK(ModelImporter::GetLastImportReport().Deferred == 1);
    CHECK(Snapshot(dir.path) == before);
}

TEST_CASE("Asset links: the project scan gives an extracted file without a sidecar its derived id [smoke]")
{
    TempDir dir("luth_links_scan"), out("luth_links_scan_out");
    struct ProjectGuard { ~ProjectGuard() { AssetDatabase::UnloadProject(); FileSystem::ClearProject(); } } guard;
    FileSystem::SetProjectRoot(dir.path);
    const fs::path models = FileSystem::AssetsPath() / "models";
    const fs::path src = WriteObj(models, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    Import(src, out.path / "a.luth");
    const fs::path rock = models / "scene_Materials" / "Rock.mat";
    const UUID id = AssetDatabase::GetUUID(rock);
    REQUIRE(id.IsValid());

    // A clone that lost its sidecars: the scan registers the .mat before any model import runs.
    AssetDatabase::UnregisterAsset(id);
    fs::remove(rock.string() + ".meta");
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    CHECK(AssetDatabase::GetUUID(rock) == id);

    // Read-only: no sidecar can be written, and the id is still the same on every run.
    const fs::path loose = models / "loose.mat";
    fs::copy_file(rock, loose);
    ReadOnlySources ro;
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    const UUID run1 = AssetDatabase::GetUUID(loose);
    AssetDatabase::UnregisterAsset(run1);
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    CHECK(AssetDatabase::GetUUID(loose) == run1);
}

namespace
{
    // Rock and Plaster each name one texture file.
    fs::path ImportPair(const fs::path& dir, const fs::path& rock, const fs::path& plaster, const fs::path& out)
    {
        const fs::path src = WriteObj(dir, "Kd 1 1 1\nmap_Kd " + rock.generic_string(),
                                      "Kd 1 1 1\nmap_Kd " + plaster.generic_string());
        SetImportSetting(src, "refresh_materials_on_reimport", true);
        Import(src, out);
        return src;
    }

    int FirstPixel(const fs::path& p)
    {
        const Image::LoadResult8 img = Image::Load(p);
        return img.valid ? img.pixels[0] : -1;
    }
}

TEST_CASE("Asset links: project textures in an unregistered format keep their own image [smoke]")
{
    TempDir dir("luth_links_inside"), out("luth_links_inside_out");
    fs::create_directories(dir.path / "wood");
    fs::create_directories(dir.path / "metal");
    WriteBytes(dir.path / "wood" / "baseColor.bmp", Bmp(20));
    WriteBytes(dir.path / "metal" / "baseColor.bmp", Bmp(80));
    ImportPair(dir.path, "wood/baseColor.bmp", "metal/baseColor.bmp", out.path / "a.luth");
    const fs::path mats = dir.path / "scene_Materials";
    CHECK(FirstPixel(BoundTexture(mats / "Rock.mat")) == 20);
    CHECK(FirstPixel(BoundTexture(mats / "Plaster.mat")) == 80);
}

TEST_CASE("Asset links: names that only collide once converted keep their own image [smoke]")
{
    TempDir dir("luth_links_conv"), author("luth_links_conv_author"), out("luth_links_conv_out");
    std::vector<u8> px(4 * 4 * 4, 200);
    WriteBytes(author.path / "wood.bmp", Bmp(30));
    REQUIRE(Image::SavePng(author.path / "wood.png", px.data(), 4, 4, 4));
    const fs::path src = ImportPair(dir.path, author.path / "wood.bmp", author.path / "wood.png", out.path / "a.luth");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat", plaster = dir.path / "scene_Materials" / "Plaster.mat";
    const fs::path first = BoundTexture(rock), second = BoundTexture(plaster);
    CHECK(FirstPixel(first) == 30);
    CHECK(FirstPixel(second) == 200);
    Import(src, out.path / "a.luth");
    CHECK(BoundTexture(rock) == first);
    CHECK(BoundTexture(plaster) == second);
}

TEST_CASE("Asset links: a dropped model's flattened textures do not stand for another of that name [smoke]")
{
    TempDir dir("luth_links_drop"), author("luth_links_drop_author"), out("luth_links_drop_out");
    fs::create_directories(author.path / "textures" / "a");
    fs::create_directories(author.path / "textures" / "b");
    WriteBytes(author.path / "textures" / "a" / "skin.tga", Tga(11));
    WriteBytes(author.path / "textures" / "b" / "skin.tga", Tga(99));
    // What IngestFile leaves: the first file of each name, in the model's own texture folder.
    fs::create_directories(dir.path / "scene_Textures");
    WriteBytes(dir.path / "scene_Textures" / "skin.tga", Tga(11));
    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + (author.path / "textures" / "b" / "skin.tga").generic_string(), "Kd 1 1 1");
    SetImportSetting(src, "convention_auto_bind", false);
    Import(src, out.path / "a.luth");
    CHECK(Bytes(BoundTexture(dir.path / "scene_Materials" / "Rock.mat")) == Tga(99));
}

TEST_CASE("Asset links: a source texture that changed comes in again, beside the old copy [smoke]")
{
    TempDir dir("luth_links_upd"), author("luth_links_upd_author"), out("luth_links_upd_out");
    WriteBytes(author.path / "skin.tga", Tga(10));
    WriteBytes(author.path / "other.tga", Tga(50));
    const fs::path src = ImportPair(dir.path, author.path / "skin.tga", author.path / "other.tga", out.path / "a.luth");
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    WriteBytes(author.path / "skin.tga", Tga(60));
    Import(src, out.path / "a.luth");
    CHECK(Bytes(BoundTexture(rock)) == Tga(60));
    CHECK(Bytes(dir.path / "scene_Textures" / "skin.tga") == Tga(10));
}

TEST_CASE("Asset links: an outside file the engine cannot decode does not hide the project's copy [smoke]")
{
    TempDir dir("luth_links_tif"), author("luth_links_tif_author"), out("luth_links_tif_out");
    WriteBytes(author.path / "granite.tif", "II*not decoded");
    fs::create_directories(dir.path / "maps");
    WritePng(dir.path / "maps" / "granite.png");
    const fs::path src = WriteObj(dir.path, "Kd 1 1 1\nmap_Kd " + (author.path / "granite.tif").generic_string(), "Kd 1 1 1");
    Import(src, out.path / "a.luth");
    CHECK(BoundTexture(dir.path / "scene_Materials" / "Rock.mat") == dir.path / "maps" / "granite.png");
    CHECK_FALSE(ModelImporter::GetLastImportReport().HasUnresolved());
}

TEST_CASE("Asset links: a material that cannot be written is reported, not lost [smoke]")
{
    TempDir dir("luth_links_lock"), out("luth_links_lock_out");
    const fs::path src = WriteObj(dir.path, "Kd 0.8 0.8 0.8", "Kd 0.5 0.5 0.5");
    SetImportSetting(src, "convention_auto_bind", false);   // other tests registered Rock maps, which hide the colour
    const fs::path rock = dir.path / "scene_Materials" / "Rock.mat";
    Import(src, out.path / "a.luth");
    const UUID id = AssetDatabase::GetUUID(rock);
    const std::string before = Bytes(rock);
    WriteText(dir.path / "scene.mtl", "newmtl Rock\nKd 0.1 0.1 0.1\nnewmtl Plaster\nKd 0.5 0.5 0.5\n");
    SetImportSetting(src, "refresh_materials_on_reimport", true);
    {
        std::ifstream held(rock, std::ios::binary);   // another program has it open: Windows refuses the replace
        REQUIRE(held.is_open());
        Import(src, out.path / "a.luth");
    }
    CHECK(ModelImporter::GetLastImportReport().Deferred == 1);
    CHECK(Bytes(rock) == before);
    CHECK(AssetDatabase::GetUUID(rock) == id);
}
