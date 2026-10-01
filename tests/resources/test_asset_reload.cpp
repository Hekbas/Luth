// Asset reload without a vacancy: Publish swaps an instance under its UUID, the previous one is marked superseded
// and kept alive for the in-flight frame window, and AssetHandle re-resolves to the replacement with no lock while
// current. CPU-only asset, so no GPU is involved; the GPU readiness gate is covered by the editor smoke.

#include <doctest/doctest.h>

#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetHandle.h"

#include <memory>
#include <vector>

using namespace Luth;

namespace
{
    struct TestAsset : Asset
    {
        explicit TestAsset(int v) : Value(v) {}
        AssetType GetType() const override { return AssetType::PhysicsMaterial; }
        int Value = 0;
    };

    // Leaves the cache as it found it (no Shutdown: that would also drop the registered importers).
    struct CacheReset
    {
        std::vector<UUID> ids;
        UUID Make() { ids.push_back(UUID()); return ids.back(); }
        ~CacheReset()
        {
            for (UUID id : ids) AssetManager::Evict(id);
            AssetManager::ClearReloads();
            AssetManager::ReleaseRetired(~0u - 8);
        }
    };
}

TEST_CASE("AssetManager: Publish replaces an instance; handles follow; the old one outlives the frame window [smoke]")
{
    CacheReset reset;
    const UUID id = reset.Make();

    AssetManager::Publish(id, std::make_shared<TestAsset>(1));
    AssetHandle<TestAsset> handle(id);
    auto first = handle.Get();
    REQUIRE(first);
    CHECK(first->Value == 1);
    CHECK(first->Handle == id);

    std::weak_ptr<TestAsset> weakFirst = first;
    const TestAsset* firstPtr = first.get();
    first.reset();

    // A reload lands: the handle never sees null, and picks the new instance up on its next Get.
    AssetManager::Publish(id, std::make_shared<TestAsset>(2));
    CHECK(handle.Instance() == firstPtr);   // still the cached one until asked again
    auto second = handle.Get();
    REQUIRE(second);
    CHECK(second->Value == 2);
    CHECK(handle.Instance() != firstPtr);

    // The replaced instance is superseded but alive (Render(N-1) and frames in flight may still use it).
    REQUIRE_FALSE(weakFirst.expired());
    CHECK(weakFirst.lock()->IsSuperseded());

    // It goes once the frame window has passed.
    AssetManager::ReleaseRetired(0);
    CHECK_FALSE(weakFirst.expired());
    AssetManager::ReleaseRetired(100);
    CHECK(weakFirst.expired());
}

TEST_CASE("AssetManager: a handle pins its asset against trimming; reload requests only track resident assets [smoke]")
{
    CacheReset reset;
    const UUID held = reset.Make();
    const UUID loose = reset.Make();
    AssetManager::Publish(held, std::make_shared<TestAsset>(1));
    AssetManager::Publish(loose, std::make_shared<TestAsset>(2));

    AssetHandle<TestAsset> handle(held);
    REQUIRE(handle.Get());

    AssetManager::Trim(/*force*/ true);
    CHECK(AssetManager::IsLoaded(held));
    CHECK_FALSE(AssetManager::IsLoaded(loose));

    // A source change to a resident asset starts a reload; to an asset nobody loaded, only a re-cook.
    AssetManager::RequestReload(held);
    AssetManager::RequestReload(loose);
    CHECK(AssetManager::PendingReloads() == 1);

    // Copying an asset never copies its superseded state (an in-place reload assigns a fresh load into the live one).
    TestAsset a(5), b(6);
    a.MarkSuperseded();
    b = a;
    CHECK_FALSE(b.IsSuperseded());
    CHECK(b.Value == 5);
}

TEST_CASE("AssetManager: reload tickets drop stale loads before anything is built [smoke]")
{
    CacheReset reset;
    const UUID id = reset.Make();
    AssetManager::Publish(id, std::make_shared<TestAsset>(1));

    // Nothing pending: a plain load is a plain load; a ticketed load with no request is stale.
    CHECK(AssetManager::ClassifyUpload(reset.Make(), 0) == AssetManager::UploadClass::Plain);
    CHECK(AssetManager::ClassifyUpload(id, 7) == AssetManager::UploadClass::Drop);

    AssetManager::RequestReload(id);
    const u32 first = AssetManager::ReloadTicket(id);
    REQUIRE(first != 0);
    AssetManager::RequestReload(id);   // a second edit before the first reload landed
    const u32 second = AssetManager::ReloadTicket(id);
    CHECK(second > first);

    CHECK(AssetManager::ClassifyUpload(id, 0) == AssetManager::UploadClass::Drop);       // read the old artifact
    CHECK(AssetManager::ClassifyUpload(id, first) == AssetManager::UploadClass::Drop);   // superseded
    CHECK(AssetManager::ClassifyUpload(id, second) == AssetManager::UploadClass::Reload);
    CHECK(AssetManager::ReloadTicket(id) == 0);

    // The first load, still in flight, lands after: its ticket never matches again (tickets only go up).
    CHECK(AssetManager::ClassifyUpload(id, first) == AssetManager::UploadClass::Drop);
    AssetManager::RequestReload(id);
    CHECK(AssetManager::ReloadTicket(id) > second);
    CHECK(AssetManager::ClassifyUpload(id, first) == AssetManager::UploadClass::Drop);
}
