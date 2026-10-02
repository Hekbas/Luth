// AssetDatabase identity and bake bookkeeping: one UUID per path however many importers race to mint it, and a
// baked map's inputs lead to it so an edited input re-runs the bake's recipe.

#include <doctest/doctest.h>

#include "luth/resources/AssetDatabase.h"
#include "luth/resources/Image.h"
#include "luth/resources/importers/TextureBaker.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace Luth;
namespace fs = std::filesystem;

TEST_CASE("AssetDatabase: concurrent GetOrCreateUUID mints exactly one UUID per path [stress]")
{
    const fs::path dir = fs::temp_directory_path() / "luth_getorcreate_test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    for (u32 round = 0; round < 20; ++round)
    {
        const fs::path tex = dir / ("tex" + std::to_string(round) + ".png");
        { std::ofstream(tex, std::ios::binary) << "png"; }

        constexpr u32 threads = 8;
        std::vector<UUID> got(threads, UUID::Invalid());
        std::atomic<u32> ready{ 0 };
        std::vector<std::thread> pool;
        for (u32 t = 0; t < threads; ++t)
            pool.emplace_back([&, t] {
                ready.fetch_add(1);
                while (ready.load() < threads) {}   // release all together
                got[t] = AssetDatabase::GetOrCreateUUID(tex, AssetType::Texture);
            });
        for (auto& th : pool) th.join();

        REQUIRE(got[0].IsValid());
        for (const UUID& u : got) CHECK(u == got[0]);
        CHECK(AssetDatabase::GetUUID(tex) == got[0]);
        CHECK(fs::exists(tex.string() + ".meta"));
        CHECK_FALSE(fs::exists(tex.string() + ".meta.bad"));
        AssetDatabase::UnregisterAsset(got[0]);
    }
    fs::remove_all(dir);
}

TEST_CASE("AssetDatabase: a baked map's inputs lead to it, and a rebake follows an edited input [smoke]")
{
    const fs::path dir = fs::temp_directory_path() / "luth_rebake_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto writeGray = [](const fs::path& p, u8 v) {
        std::vector<u8> px(4 * 4 * 4, v);
        for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
        REQUIRE(Image::SavePng(p, px.data(), 4, 4, 4));
    };
    const fs::path rough = dir / "mat_roughness.png", metal = dir / "mat_metallic.png", plain = dir / "plain.png";
    writeGray(rough, 100);
    writeGray(metal, 50);
    writeGray(plain, 10);
    const UUID roughId = AssetDatabase::GetOrCreateUUID(rough, AssetType::Texture);
    const UUID metalId = AssetDatabase::GetOrCreateUUID(metal, AssetType::Texture);
    const UUID plainId = AssetDatabase::GetOrCreateUUID(plain, AssetType::Texture);

    const UUID baked = TextureBaker::BakeMetalRough(dir, "mat", rough, roughId, metal, metalId);
    REQUIRE(baked.IsValid());
    const fs::path bakedPath = AssetDatabase::GetMetadata(baked).Path;
    auto pixel = [&](u32 channel) { return Image::Load(bakedPath).pixels[channel]; };
    CHECK(pixel(1) == 100);   // G = roughness
    CHECK(pixel(2) == 50);    // B = metallic

    CHECK(AssetDatabase::BakesUsing(roughId) == std::vector<UUID>{ baked });
    CHECK(AssetDatabase::BakesUsing(metalId) == std::vector<UUID>{ baked });
    CHECK(AssetDatabase::BakesUsing(plainId).empty());

    // The input changes; the recipe in the baked map's .meta redoes the bake from the inputs alone.
    writeGray(rough, 200);
    REQUIRE(TextureBaker::Rebake(baked));
    CHECK(pixel(1) == 200);
    CHECK(pixel(2) == 50);

    // A map with no recipe cannot be rebaked.
    CHECK_FALSE(TextureBaker::Rebake(plainId));

    for (UUID id : { roughId, metalId, plainId, baked }) AssetDatabase::UnregisterAsset(id);
    fs::remove_all(dir);
}
