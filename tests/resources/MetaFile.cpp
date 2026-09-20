// MetaFile::Create must never re-mint the identity of an asset whose sidecar already exists: materials and
// scenes reference the UUID, so a fresh one silently orphans them.

#include <doctest/doctest.h>

#include "luth/resources/MetaFile.h"

#include <filesystem>
#include <fstream>

using namespace Luth;
namespace fs = std::filesystem;

namespace
{
    fs::path TempAsset(const char* name)
    {
        fs::path dir = fs::temp_directory_path() / "luth_metafile_test";
        fs::create_directories(dir);
        fs::path p = dir / name;
        std::ofstream(p) << "x";
        fs::remove(p.string() + ".meta");
        fs::remove(p.string() + ".meta.bad");
        return p;
    }

    void WriteMeta(const fs::path& asset, const char* body) { std::ofstream(asset.string() + ".meta") << body; }
}

TEST_CASE("MetaFile::Create keeps the UUID of a valid sidecar")
{
    const fs::path asset = TempAsset("valid.png");
    const UUID first = MetaFile::Create(asset, AssetType::Texture);
    REQUIRE(first.IsValid());
    CHECK(MetaFile::Create(asset, AssetType::Texture) == first);
}

TEST_CASE("MetaFile::Create recovers the UUID from an unreadable sidecar")
{
    const fs::path asset = TempAsset("oldversion.png");
    WriteMeta(asset, R"({ "version": 0, "uuid": "1c0199a8-b3d8-4387-b16e-78dfed128845" })");
    const UUID kept = MetaFile::Create(asset, AssetType::Texture);
    CHECK(kept == UUID::FromString("1c0199a8-b3d8-4387-b16e-78dfed128845"));

    MetaFile reread(UUID::Invalid());
    CHECK(reread.Load(asset.string() + ".meta"));
    CHECK(reread.GetUUID() == kept);
}

TEST_CASE("MetaFile::Create quarantines a sidecar with no UUID")
{
    const fs::path asset = TempAsset("garbage.png");
    WriteMeta(asset, "not json");
    const UUID minted = MetaFile::Create(asset, AssetType::Texture);
    CHECK(minted.IsValid());
    CHECK(fs::exists(asset.string() + ".meta.bad"));
}
