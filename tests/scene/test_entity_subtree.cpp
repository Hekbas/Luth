// Entity subtree snapshots back the editor's delete / duplicate / instantiate undo. They must round-trip
// every component the scene file format knows about; a hand-copied subset used to drop fog volumes,
// colliders and wind on delete-then-undo.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"   // Entity.h uses LH_CORE_ASSERT without the engine PCH
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/SceneSerializer.h"

using namespace Luth;
using namespace Luth::Component;

TEST_CASE("SceneSerializer: entity subtree round-trips fog, collider, wind and children [smoke]")
{
    Scene scene;
    Entity root = scene.CreateEntity("Root");
    auto& fog = root.AddComponent<FogVolume>();
    fog.density = 0.37f;
    auto& col = root.AddComponent<Collider>();
    col.type = Collider::Type::Sphere;
    auto& wind = root.AddComponent<Wind>();
    wind.strengthMultiplier = 2.5f;

    Entity child = scene.CreateEntity("Child");
    child.SetParent(root);
    child.AddComponent<PointLight>().Intensity = 7.0f;

    const UUID rootId  = root.GetComponent<ID>().Value;
    const UUID childId = child.GetComponent<ID>().Value;

    const nlohmann::json snap = SceneSerializer::SerializeEntitySubtree(root);
    REQUIRE(snap.is_array());
    CHECK(snap.size() == 2);

    scene.DestroyEntity(child);
    scene.DestroyEntity(root);
    CHECK_FALSE(scene.FindEntityByUUID(rootId).IsValid());

    SceneSerializer::DeserializeEntitySubtree(scene, snap);

    Entity r = scene.FindEntityByUUID(rootId);
    Entity c = scene.FindEntityByUUID(childId);
    REQUIRE(r.IsValid());
    REQUIRE(c.IsValid());
    REQUIRE(r.HasComponent<FogVolume>());
    CHECK(r.GetComponent<FogVolume>().density == doctest::Approx(0.37f));
    REQUIRE(r.HasComponent<Collider>());
    CHECK(r.GetComponent<Collider>().type == Collider::Type::Sphere);
    REQUIRE(r.HasComponent<Wind>());
    CHECK(r.GetComponent<Wind>().strengthMultiplier == doctest::Approx(2.5f));
    REQUIRE(c.HasComponent<PointLight>());
    CHECK(c.GetComponent<PointLight>().Intensity == doctest::Approx(7.0f));
    CHECK(c.GetParent() == r);
}
