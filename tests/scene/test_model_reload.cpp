// A model reload that reorders, drops or adds meshes: the scene's renderers follow it in place (ModelReload), and
// the render stage never draws a row captured against the previous instance with the new one (ResolveRowModel,
// keyed by Asset::Generation). CPU-only models: no GPU is involved.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"   // Entity.h uses LH_CORE_ASSERT without the engine PCH
#include "luth/core/RenderSnapshot.h"
#include "luth/renderer/resources/Model.h"
#include "luth/resources/AssetManager.h"
#include "luth/scene/Components.h"
#include "luth/scene/Entity.h"
#include "luth/scene/ModelReload.h"
#include "luth/scene/Scene.h"

#include <memory>
#include <string>
#include <vector>

using namespace Luth;
using namespace Luth::Component;

namespace
{
    struct MeshSpec { std::string name; u32 material; };

    // A model with mesh names, material slots and a node tree, and no GPU meshes.
    struct FakeModel : Model
    {
        FakeModel(UUID id, const std::vector<MeshSpec>& meshes, std::vector<UUID> materials,
                  std::vector<ModelNode> nodes)
        {
            Handle = id;
            for (const auto& m : meshes)
            {
                MeshInfo info;
                info.Name = m.name;
                info.MaterialIndex = m.material;
                m_ModelInfo.Meshes.push_back(info);
            }
            m_Materials = std::move(materials);
            SetSceneGraph(std::move(nodes), {}, {});
        }
    };

    ModelNode Node(const std::string& name, i32 parent, std::vector<u32> meshes, Vec3 at = Vec3(0.0f))
    {
        ModelNode n;
        n.Name = name;
        n.ParentIndex = parent;
        n.MeshIndices = std::move(meshes);
        n.Translation = at;
        return n;
    }

    Entity Child(Entity e, const std::string& name)
    {
        for (Entity c : e.GetChildren())
            if (c.GetComponent<Tag>().Value == name) return c;
        return {};
    }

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
}

TEST_CASE("ModelReload: meshes match by name, then by rank among equal names [smoke]")
{
    using V = std::vector<std::string>;
    CHECK(ModelReload::MapMeshes(V{ "a", "b", "c" }, V{ "c", "a", "b" }) == std::vector<i32>{ 1, 2, 0 });
    CHECK(ModelReload::MapMeshes(V{ "a", "b", "c" }, V{ "a", "c" }) == std::vector<i32>{ 0, -1, 1 });
    CHECK(ModelReload::MapMeshes(V{ "a" }, V{ "new", "a" }) == std::vector<i32>{ 1 });
    // Unnamed or duplicated meshes keep their order among themselves.
    CHECK(ModelReload::MapMeshes(V{ "", "x", "", "x" }, V{ "x", "", "", "x" }) == std::vector<i32>{ 1, 0, 2, 3 });
    CHECK(ModelReload::MapMeshes(V{ "", "" }, V{ "" }) == std::vector<i32>{ 0, -1 });
}

TEST_CASE("ModelReload: instances follow a reorder, a removed mesh and an added one in place [smoke]")
{
    const UUID id = UUID();
    const UUID matBody = UUID(), matWheel = UUID(), matSpoiler = UUID(), custom = UUID();

    // Car (Body) -> Wheel (Wheel)
    auto prev = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 }, { "Wheel", 1 } },
        std::vector<UUID>{ matBody, matWheel },
        std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("Wheel", 0, { 1 }) });

    Scene scene;
    Entity a = scene.InstantiateModel(prev, {});
    Entity b = scene.InstantiateModel(prev, {});
    REQUIRE(a);
    REQUIRE(b);
    Entity wheelB = Child(b, "Wheel");
    REQUIRE(wheelB);
    wheelB.GetComponent<MeshRenderer>().MaterialUUID = custom;   // an override survives the reload

    // Reordered (Wheel first), plus a Spoiler on a new node under Car.
    auto next = std::make_shared<FakeModel>(id,
        std::vector<MeshSpec>{ { "Wheel", 1 }, { "Body", 0 }, { "Spoiler", 2 } },
        std::vector<UUID>{ matBody, matWheel, matSpoiler },
        std::vector<ModelNode>{ Node("Car", -1, { 1 }), Node("Wheel", 0, { 0 }),
                                Node("Spoiler", 0, { 2 }, Vec3(0, 1, 0)) });

    const auto r = ModelReload::Apply(scene, id, *prev, *next);
    CHECK(r.remapped == 4);
    CHECK(r.removed == 0);
    CHECK(r.added == 2);
    CHECK(r.unplaced == 0);

    for (Entity car : { a, b })
    {
        CHECK(car.GetComponent<MeshRenderer>().MeshIndex == 1);
        CHECK(car.GetComponent<MeshRenderer>().MaterialUUID == matBody);
        Entity wheel = Child(car, "Wheel");
        REQUIRE(wheel);
        CHECK(wheel.GetComponent<MeshRenderer>().MeshIndex == 0);
        Entity spoiler = Child(car, "Spoiler");
        REQUIRE(spoiler);
        const auto& mr = spoiler.GetComponent<MeshRenderer>();
        CHECK(mr.ModelUUID == id);
        CHECK(mr.MeshIndex == 2);
        CHECK(mr.MaterialUUID == matSpoiler);
        CHECK(spoiler.GetComponent<Transform>().Position.y == doctest::Approx(1.0f));
    }
    CHECK(Child(a, "Wheel").GetComponent<MeshRenderer>().MaterialUUID == matWheel);
    CHECK(wheelB.GetComponent<MeshRenderer>().MaterialUUID == custom);

    // The wheel is dropped: its renderers draw nothing, the rest keep their meshes.
    auto noWheel = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 }, { "Spoiler", 2 } },
        std::vector<UUID>{ matBody, matWheel, matSpoiler },
        std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("Spoiler", 0, { 1 }, Vec3(0, 1, 0)) });
    const auto r2 = ModelReload::Apply(scene, id, *next, *noWheel);
    CHECK(r2.removed == 2);
    CHECK(r2.added == 0);
    CHECK(wheelB.GetComponent<MeshRenderer>().MeshIndex == ModelReload::k_NoMesh);
    CHECK(b.GetComponent<MeshRenderer>().MeshIndex == 0);
    CHECK(Child(b, "Spoiler").GetComponent<MeshRenderer>().MeshIndex == 1);

    // Same mesh list: nothing to do.
    const auto r3 = ModelReload::Apply(scene, id, *noWheel, *noWheel);
    CHECK(r3.remapped + r3.removed + r3.added == 0);
}

TEST_CASE("ModelReload: a renamed hierarchy takes no new meshes, and says so [smoke]")
{
    const UUID id = UUID();
    auto prev = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 } }, std::vector<UUID>{},
        std::vector<ModelNode>{ Node("Car", -1, { 0 }) });
    Scene scene;
    Entity car = scene.InstantiateModel(prev, {});
    REQUIRE(car);
    car.GetComponent<Tag>().Value = "My car";   // the user renamed it: no longer recognisably the model's node

    auto next = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 }, { "Door", 0 } },
        std::vector<UUID>{}, std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("Door", 0, { 1 }) });
    const auto r = ModelReload::Apply(scene, id, *prev, *next);
    CHECK(r.added == 0);
    CHECK(r.unplaced == 1);
    CHECK(car.GetChildren().empty());
    CHECK(car.GetComponent<MeshRenderer>().MeshIndex == 0);
}

TEST_CASE("ModelReload: a mesh that comes back returns to the renderer it left [smoke]")
{
    const UUID id = UUID();
    auto both = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 }, { "Wheel", 0 } },
        std::vector<UUID>{}, std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("Wheel", 0, { 1 }) });
    auto bodyOnly = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 } }, std::vector<UUID>{},
        std::vector<ModelNode>{ Node("Car", -1, { 0 }) });
    Scene scene;
    Entity car = scene.InstantiateModel(both, {});
    Entity wheel = Child(car, "Wheel");
    REQUIRE(wheel);

    CHECK(ModelReload::Apply(scene, id, *both, *bodyOnly).removed == 1);
    CHECK(wheel.GetComponent<MeshRenderer>().MeshIndex == ModelReload::k_NoMesh);

    // Undone in the DCC tool and re-imported: the emptied renderer takes the mesh back, no twin appears.
    const auto r = ModelReload::Apply(scene, id, *bodyOnly, *both);
    CHECK(r.added == 1);
    CHECK(car.GetChildren().size() == 1);
    CHECK(wheel.GetComponent<MeshRenderer>().MeshIndex == 1);
}

TEST_CASE("ModelReload: same-named siblings and nodes without meshes keep their own entities [smoke]")
{
    const UUID id = UUID();
    // Root -> Node (A), Node (B), Lamp (no mesh)
    auto prev = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "A", 0 }, { "B", 0 } }, std::vector<UUID>{},
        std::vector<ModelNode>{ Node("Root", -1, {}), Node("", 0, { 0 }), Node("", 0, { 1 }), Node("Lamp", 0, {}) });
    Scene scene;
    Entity root = scene.InstantiateModel(prev, {});
    REQUIRE(root);
    REQUIRE(root.GetChildren().size() == 3);
    std::vector<Entity> nodes;
    for (Entity c : root.GetChildren()) if (c.GetComponent<Tag>().Value == "Node") nodes.push_back(c);
    REQUIRE(nodes.size() == 2);
    Entity second = nodes[1];
    Entity lamp = Child(root, "Lamp");
    REQUIRE(lamp);

    // A bulb mesh on the lamp and a second mesh on the second unnamed node.
    auto next = std::make_shared<FakeModel>(id,
        std::vector<MeshSpec>{ { "A", 0 }, { "B", 0 }, { "Bulb", 0 }, { "Extra", 0 } }, std::vector<UUID>{},
        std::vector<ModelNode>{ Node("Root", -1, {}), Node("", 0, { 0 }), Node("", 0, { 1, 3 }),
                                Node("Lamp", 0, { 2 }) });
    const auto r = ModelReload::Apply(scene, id, *prev, *next);
    CHECK(r.added == 2);
    CHECK(r.unplaced == 0);
    CHECK(root.GetChildren().size() == 3);   // no second "Lamp" or "Node"
    REQUIRE(lamp.HasComponent<MeshRenderer>());
    CHECK(lamp.GetComponent<MeshRenderer>().MeshIndex == 2);
    Entity extra = Child(second, "Extra");
    REQUIRE(extra);
    CHECK(extra.GetComponent<MeshRenderer>().MeshIndex == 3);
    CHECK(Child(nodes[0], "Extra") == Entity{});
}

TEST_CASE("ModelReload: new placements land at every node; renderers keep their material [smoke]")
{
    const UUID id = UUID();
    const UUID matA = UUID(), matB = UUID(), matBolt = UUID();
    // Car (Body) -> WheelL (Wheel)
    auto prev = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "Body", 0 }, { "Wheel", 0 } },
        std::vector<UUID>{ matA }, std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("WheelL", 0, { 1 }) });
    Scene scene;
    Entity car = scene.InstantiateModel(prev, {});
    Entity wheelL = Child(car, "WheelL");
    REQUIRE(wheelL);

    // A second wheel node reusing the wheel mesh, and a bolt mesh on both wheels; the import also re-slots the
    // default material.
    auto next = std::make_shared<FakeModel>(id,
        std::vector<MeshSpec>{ { "Body", 1 }, { "Wheel", 1 }, { "Bolt", 2 } }, std::vector<UUID>{ matA, matB, matBolt },
        std::vector<ModelNode>{ Node("Car", -1, { 0 }), Node("WheelL", 0, { 1, 2 }), Node("WheelR", 0, { 1, 2 }) });
    const auto r = ModelReload::Apply(scene, id, *prev, *next);
    CHECK(r.added == 3);   // WheelR's wheel and bolt, WheelL's bolt
    CHECK(r.unplaced == 0);
    CHECK(car.GetComponent<MeshRenderer>().MaterialUUID == matA);   // kept, not the new default
    CHECK(wheelL.GetComponent<MeshRenderer>().MeshIndex == 1);
    Entity boltL = Child(wheelL, "Bolt");
    REQUIRE(boltL);
    CHECK(boltL.GetComponent<MeshRenderer>().MeshIndex == 2);
    CHECK(boltL.GetComponent<MeshRenderer>().MaterialUUID == matBolt);
    Entity wheelR = Child(car, "WheelR");
    REQUIRE(wheelR);
    REQUIRE(Child(wheelR, "Wheel"));
    CHECK(Child(wheelR, "Wheel").GetComponent<MeshRenderer>().MeshIndex == 1);
    REQUIRE(Child(wheelR, "Bolt"));
    CHECK(Child(wheelR, "Bolt").GetComponent<MeshRenderer>().MeshIndex == 2);
}

TEST_CASE("ResolveRowModel: a row captured before a model reload is not drawn with the replacement [smoke]")
{
    CacheReset reset;
    const UUID id = UUID();
    reset.ids.push_back(id);

    std::vector<std::pair<std::shared_ptr<Asset>, std::shared_ptr<Asset>>> seen;
    struct Listener
    {
        u32 id = 0;
        ~Listener() { AssetManager::RemoveReloadListener(id); }   // a failed REQUIRE must not leave it registered
    } listener;
    listener.id = AssetManager::AddReloadListener(
        [&](UUID u, const std::shared_ptr<Asset>& p, const std::shared_ptr<Asset>& n) {
            if (u == id) seen.push_back({ p, n });
        });

    auto first = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "A", 0 } }, std::vector<UUID>{},
                                             std::vector<ModelNode>{});
    AssetManager::Publish(id, first);
    CHECK(first->Generation() == 0);
    CHECK(seen.empty());   // a first publish is no reload

    MeshDrawSnapshot row;
    row.modelUUID = id;
    row.modelGeneration = first->Generation();
    CHECK(ResolveRowModel(row) == first);

    // Render(N-1) still holds the row captured against `first` when the reload lands.
    auto second = std::make_shared<FakeModel>(id, std::vector<MeshSpec>{ { "B", 0 }, { "A", 0 } },
                                              std::vector<UUID>{},
                                              std::vector<ModelNode>{});
    AssetManager::Publish(id, second);
    CHECK(second->Generation() == 1);
    CHECK(ResolveRowModel(row) == nullptr);
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].first == first);
    CHECK(seen[0].second == second);

    // The next game stage captures against the new instance.
    row.modelGeneration = second->Generation();
    CHECK(ResolveRowModel(row) == second);

    AssetManager::RemoveReloadListener(listener.id);
    AssetManager::Publish(id, std::make_shared<FakeModel>(id, std::vector<MeshSpec>{}, std::vector<UUID>{},
                                                          std::vector<ModelNode>{}));
    CHECK(seen.size() == 1);
}
