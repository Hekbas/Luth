// Engine artifact keys survive a restart: an unchanged engine asset is not cooked again at the next boot, and a
// changed one is. A shader's key covers the shared modules it can import, which are not assets themselves.

#include <doctest/doctest.h>

#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/FileSystem.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

using namespace Luth;
namespace fs = std::filesystem;

namespace
{
    void Write(const fs::path& p, const std::string& text)
    {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }

    // Moves the write time without touching the size: an edit the clock's resolution cannot hide.
    void Touch(const fs::path& p) { fs::last_write_time(p, fs::last_write_time(p) + std::chrono::seconds(5)); }

    struct EngineFixture
    {
        fs::path Root   = fs::temp_directory_path() / "luth_engine_keys_test";
        fs::path Mat    = Root / "assets/physics_materials/Default.physmat";
        fs::path Shader = Root / "assets/shaders/lit.slang";
        fs::path Module = Root / "assets/shaders/common/lights.slang";

        EngineFixture()
        {
            fs::remove_all(Root);
            Write(Mat, "{}");
            Write(Shader, "import lights;");
            Write(Module, "module lights;");
            AssetManager::Init();
        }
        ~EngineFixture()
        {
            AssetDatabase::Shutdown();
            AssetManager::Shutdown();
            FileSystem::InitEngine({});
            fs::remove_all(Root);
        }

        // One process start: scan, then stand in for the cook by writing an artifact per dirty asset.
        std::vector<fs::path> Boot(bool cook = true)
        {
            AssetDatabase::Shutdown();
            FileSystem::InitEngine(Root);
            AssetDatabase::InitEngine(FileSystem::EngineAssetsPath());
            std::vector<fs::path> dirty;
            for (UUID id : AssetDatabase::GetDirtyAssets())
            {
                dirty.push_back(AssetDatabase::GetMetadata(id).Path.filename());
                if (cook) Write(AssetDatabase::GetArtifactPath(id), "artifact");
            }
            std::sort(dirty.begin(), dirty.end());
            return dirty;
        }
    };

    using Names = std::vector<fs::path>;
}

TEST_CASE("AssetDatabase: an unchanged engine asset is not cooked again at the next boot [smoke]")
{
    EngineFixture fx;
    CHECK(fx.Boot() == Names{ "Default.physmat", "lit.slang" });
    fx.Boot();   // a minted sidecar may settle the key once
    CHECK(fx.Boot() == Names{});

    Touch(fx.Mat);
    CHECK(fx.Boot() == Names{ "Default.physmat" });
    CHECK(fx.Boot() == Names{});
}

TEST_CASE("AssetDatabase: an edited shader module re-cooks the engine shaders [smoke]")
{
    EngineFixture fx;
    fx.Boot();
    fx.Boot();
    REQUIRE(fx.Boot() == Names{});

    Touch(fx.Module);
    CHECK(fx.Boot() == Names{ "lit.slang" });
    CHECK(fx.Boot() == Names{});

    Write(fx.Root / "assets/shaders/common/extra.slang", "module extra;");
    CHECK(fx.Boot() == Names{ "lit.slang" });
}

TEST_CASE("AssetDatabase: a cook that never finished is dirty at the next boot [smoke]")
{
    EngineFixture fx;
    CHECK(fx.Boot(/*cook*/ false).size() == 2);
    CHECK(fx.Boot(/*cook*/ false).size() == 2);
}

TEST_CASE("AssetDatabase: an unreadable engine key file means a full cook, not a crash [smoke]")
{
    EngineFixture fx;
    fx.Boot();
    fx.Boot();
    Write(fx.Root / "Library/State.json", "{ \"torn");
    CHECK(fx.Boot().size() == 2);
    CHECK(fx.Boot() == Names{});
}

TEST_CASE("AssetDatabase: engine keys survive a project load and unload [smoke]")
{
    EngineFixture fx;
    fx.Boot();
    fx.Boot();
    const fs::path project = fx.Root / "project";
    Write(project / "assets/physics_materials/Ice.physmat", "{}");

    FileSystem::SetProjectRoot(project);
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    CHECK(AssetDatabase::GetDirtyAssets().size() == 1);

    // Each key file holds its own root's assets only: a project's stale copy must not overrule the engine's.
    const UUID engineMat = AssetDatabase::GetUUID(FileSystem::EngineAssetsPath("physics_materials/Default.physmat"));
    REQUIRE(engineMat.IsValid());
    std::ifstream state(project / "Library/State.json");
    const std::string text{ std::istreambuf_iterator<char>(state), {} };
    CHECK(text.find(engineMat.ToString()) == std::string::npos);
    state.close();

    AssetDatabase::UnloadProject();
    CHECK(fx.Boot() == Names{});
}

TEST_CASE("AssetDatabase: a project save keeps the engine keys another process wrote [smoke]")
{
    EngineFixture fx;
    fx.Boot();
    fx.Boot();
    const fs::path engineState = fx.Root / "Library/State.json";
    const std::string theirs = "{ \"written by\": \"a capture\" }";
    Write(engineState, theirs);

    Write(fx.Root / "project/assets/physics_materials/Ice.physmat", "{}");
    FileSystem::SetProjectRoot(fx.Root / "project");
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    REQUIRE(fs::exists(fx.Root / "project/Library/State.json"));

    std::ifstream state(engineState);
    CHECK(std::string{ std::istreambuf_iterator<char>(state), {} } == theirs);
    state.close();
    AssetDatabase::UnloadProject();
}

TEST_CASE("AssetDatabase: a hot engine edit saves its own key and keeps the others in the file [smoke]")
{
    EngineFixture fx;
    fx.Boot();
    fx.Boot();
    const UUID shader = AssetDatabase::GetUUID(FileSystem::EngineAssetsPath("shaders/lit.slang"));
    REQUIRE(shader.IsValid());
    const fs::path engineState = fx.Root / "Library/State.json";
    Write(engineState, "{ \"" + shader.ToString() + "\": 42 }");   // another process cooked the shader since

    fs::create_directories(fx.Root / "project/assets");
    FileSystem::SetProjectRoot(fx.Root / "project");
    AssetDatabase::LoadProject(FileSystem::AssetsPath());
    AssetDatabase::StartWatching();
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // the watcher's first poll is its baseline
    Touch(fx.Mat);

    const UUID mat = AssetDatabase::GetUUID(FileSystem::EngineAssetsPath("physics_materials/Default.physmat"));
    std::string text;
    for (int i = 0; i < 100 && text.find(mat.ToString()) == std::string::npos; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        AssetDatabase::ProcessPendingChanges();
        std::ifstream state(engineState);
        text.assign(std::istreambuf_iterator<char>(state), {});
    }
    AssetDatabase::UnloadProject();
    CHECK(text.find(mat.ToString()) != std::string::npos);
    CHECK(text.find(shader.ToString() + "\": 42") != std::string::npos);
}
