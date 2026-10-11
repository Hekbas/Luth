// The component registry is the single description of every component: these tests hold it to that for entity
// snapshots (undo), duplication and by-name field access.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/reflection/ComponentRegistry.h"
#include "luth/scene/reflection/PropertyAccess.h"

using namespace Luth;
using namespace Luth::Component;
using namespace Luth::Reflect;

void BuildAllComponentsScene(Scene& scene);   // test_scene_golden.cpp

namespace
{
    // Every serialized component of one entity, keyed by registry JSON key.
    json ComponentState(Entity e)
    {
        json j = json::object();
        entt::registry& r = e.GetScene()->Registry();
        for (const ComponentInfo& info : ComponentRegistry::All())
        {
            if (!info.has(r, (entt::entity)e)) continue;
            j[info.name] = info.IsTag() ? json(true) : info.Save(info.get(r, (entt::entity)e));
        }
        return j;
    }

    Entity Find(Scene& s, const char* tag)
    {
        Entity out;
        s.Registry().view<Tag>().each([&](entt::entity e, const Tag& t) { if (t.Value == tag) out = { e, &s }; });
        return out;
    }
}

TEST_CASE("ComponentRegistry: every component type is registered once [scene]")
{
    CHECK(ComponentRegistry::Of<Transform>() != nullptr);
    CHECK(ComponentRegistry::Of<CharacterController>() != nullptr);
    CHECK(ComponentRegistry::Of<Bone>()->IsTag());
    CHECK(ComponentRegistry::Find("directionalLight") == ComponentRegistry::Of<DirectionalLight>());
    CHECK(ComponentRegistry::Find("Point Light") == ComponentRegistry::Of<PointLight>());
    CHECK(ComponentRegistry::Find("rigidbody") == ComponentRegistry::Of<RigidBody>());
    CHECK(ComponentRegistry::Find("NoSuchThing") == nullptr);

    // Union tags precede their members, or loading would read members under the default tag.
    for (const ComponentInfo& info : ComponentRegistry::All())
    {
        bool sawUnion = false;
        for (const FieldInfo& f : info.fields)
        {
            sawUnion |= f.Has(Union);
            if (!sawUnion) continue;
            CHECK_MESSAGE(f.key != "type", info.name << ": type after a union member");
        }
    }
}

TEST_CASE("ComponentRegistry: delete-then-undo snapshot restores every component [scene]")
{
    Scene scene;
    BuildAllComponentsScene(scene);

    Entity root = Find(scene, "Root");
    REQUIRE(root.IsValid());
    const UUID rootId = root.GetComponent<ID>().Value;

    // Capture each entity's state by UUID, destroy the subtree, restore it and compare.
    std::vector<std::pair<UUID, json>> before;
    scene.Registry().view<ID>().each([&](entt::entity e, const ID& id) {
        before.emplace_back(id.Value, ComponentState({ e, &scene }));
    });

    const json snap = SceneSerializer::SerializeEntitySubtree(root);
    scene.DestroyEntity(root);
    CHECK_FALSE(scene.FindEntityByUUID(rootId).IsValid());
    SceneSerializer::DeserializeEntitySubtree(scene, snap);

    // Prop lives outside the subtree; its attachment to the root is re-pointed through an inbound record.
    for (const auto& [id, state] : before)
    {
        Entity e = scene.FindEntityByUUID(id);
        REQUIRE(e.IsValid());
        CHECK_MESSAGE(ComponentState(e) == state, e.GetName() << " lost or changed a component");
    }

    // Covered in the fixture: a disabled child, a bone marker, an external bone-attachment target.
    CHECK(Find(scene, "Prop").GetComponent<BoneAttachment>().TargetEntity == scene.FindEntityByUUID(rootId));
    CHECK_FALSE(Find(scene, "Crate").IsActive());
    CHECK(Find(scene, "Joint").HasComponent<Bone>());
    CHECK(Find(scene, "Body").GetParent() == scene.FindEntityByUUID(rootId));
}

TEST_CASE("Scene::DuplicateEntity copies every component with fresh UUIDs [scene]")
{
    Scene scene;
    BuildAllComponentsScene(scene);
    Entity root = Find(scene, "Root");

    // An attachment inside the subtree must follow the copy.
    Entity hand = scene.CreateEntity("Hand");
    hand.SetParent(root);
    hand.AddComponent<BoneAttachment>().TargetEntity = root;
    root.GetComponent<Animation>().BoneBufferOffset = 42;   // runtime state, must not be copied

    Entity dup = scene.DuplicateEntity(root);
    REQUIRE(dup.IsValid());
    CHECK(dup != root);
    CHECK(dup.GetComponent<ID>().Value != root.GetComponent<ID>().Value);
    CHECK(dup.GetName() != root.GetName());

    json a = ComponentState(root), b = ComponentState(dup);
    CHECK(a == b);
    CHECK(dup.GetComponent<Animation>().BoneBufferOffset == UINT32_MAX);

    const auto& srcKids = root.GetComponent<Children>().Value;
    const auto& dupKids = dup.GetComponent<Children>().Value;
    REQUIRE(srcKids.size() == dupKids.size());
    for (std::size_t i = 0; i < srcKids.size(); ++i)
    {
        CHECK(dupKids[i].GetName() == srcKids[i].GetName());
        CHECK(dupKids[i].GetComponent<ID>().Value != srcKids[i].GetComponent<ID>().Value);
        CHECK(ComponentState(dupKids[i]).dump() != std::string{});
        CHECK(dupKids[i].IsActive() == srcKids[i].IsActive());
        CHECK(dupKids[i].HasComponent<Bone>() == srcKids[i].HasComponent<Bone>());
    }
    Entity dupHand = dupKids.back();
    CHECK(dupHand.GetComponent<BoneAttachment>().TargetEntity == dup);

    // An attachment that points outside the subtree keeps its target.
    Entity prop = Find(scene, "Prop");
    Entity propCopy = scene.DuplicateEntity(prop);
    CHECK(propCopy.GetComponent<BoneAttachment>().TargetEntity == root);
}

TEST_CASE("Reflection: fields read and write by key through JSON [scene]")
{
    const ComponentInfo* light = ComponentRegistry::Of<SpotLight>();
    REQUIRE(light);
    SpotLight sl;
    CHECK(light->Find("innerCone")->Set(&sl, 12.5));
    CHECK(sl.InnerConeAngleDeg == doctest::Approx(12.5f));
    CHECK(light->Find("color")->Set(&sl, json::array({ 0.1, 0.2, 0.3 })));
    CHECK(sl.Color.y == doctest::Approx(0.2f));
    CHECK_FALSE(light->Find("color")->Set(&sl, "red"));
    CHECK(light->Find("COLOR") != nullptr);

    const ComponentInfo* col = ComponentRegistry::Of<Collider>();
    Collider c;
    CHECK(col->Find("type")->Set(&c, "Capsule"));
    CHECK(c.type == Collider::Type::Capsule);
    CHECK(col->Find("capsule.halfHeight")->Set(&c, 2.0));
    CHECK(c.capsule.halfHeight == doctest::Approx(2.0f));
    CHECK(col->Find("type")->Get(&c) == "Capsule");
    CHECK_FALSE(col->Find("type")->Set(&c, "Teapot"));
    const json saved = col->Save(&c);
    CHECK(saved.contains("capsule"));
    CHECK_FALSE(saved.contains("box"));

    const ComponentInfo* dl = ComponentRegistry::Of<DirectionalLight>();
    DirectionalLight d;
    CHECK(dl->Find("shadowBias") == nullptr);      // the retired cascade fields are gone; old scenes ignore them
    CHECK(dl->Find("volumetricScattering")->Set(&d, 2.5));
    CHECK(d.VolumetricScattering == doctest::Approx(2.5f));

    // Load fallbacks of the old loader survive for records that omit a key.
    PointLight pl;
    ComponentRegistry::Of<PointLight>()->Load(&pl, json::object());
    CHECK(pl.Intensity == doctest::Approx(1.0f));
    Animation an;
    ComponentRegistry::Of<Animation>()->Load(&an, json::object());
    CHECK_FALSE(an.Playing);
}

TEST_CASE("PropertyAccess: <entity>:<Component>.<field> addresses resolve, read and write [scene]")
{
    Scene scene;
    BuildAllComponentsScene(scene);
    std::string err;

    CHECK(Reflect::ApplyAssignment(scene, "Lamp:PointLight.intensity=2500", err));
    CHECK(Find(scene, "Lamp").GetComponent<PointLight>().Intensity == doctest::Approx(2500.0f));
    CHECK(Reflect::ApplyAssignment(scene, "Lamp:spotLight.color=[0,1,0]", err));
    CHECK(Find(scene, "Lamp").GetComponent<SpotLight>().Color.y == doctest::Approx(1.0f));
    CHECK(Reflect::ApplyAssignment(scene, "FogBox:Fog Volume.type=Sphere", err));
    CHECK(Find(scene, "FogBox").GetComponent<FogVolume>().radius == doctest::Approx(2.0f));   // reseated
    CHECK(Reflect::ApplyAssignment(scene, "scene:environment.sky.rotation=90", err));
    CHECK(scene.GetEnvironment().sky.rotationDeg == doctest::Approx(90.0f));
    CHECK(Reflect::ApplyAssignment(scene, "07000000-0000-0000-0700-000000000000:RigidBody.mass=3", err));
    CHECK(Find(scene, "Crate").GetComponent<RigidBody>().mass == doctest::Approx(3.0f));

    // Whole component: partial object.
    CHECK(Reflect::ApplyAssignment(scene, "Lamp:PointLight={\"range\":5}", err));
    CHECK(Find(scene, "Lamp").GetComponent<PointLight>().Range == doctest::Approx(5.0f));
    CHECK(Find(scene, "Lamp").GetComponent<PointLight>().Intensity == doctest::Approx(2500.0f));

    Reflect::PropertyRef ref;
    REQUIRE(Reflect::Resolve(scene, "Prop:BoneAttachment.targetUUID", ref, err));
    CHECK(Reflect::GetProperty(ref) == "01000000-0000-0000-0100-000000000000");
    REQUIRE(Reflect::Resolve(scene, "Lamp:PointLight", ref, err));
    CHECK(Reflect::GetProperty(ref)["range"] == 5.0);

    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Nobody:PointLight.intensity=1", err));
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:Teapot.intensity=1", err));
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:PointLight.wattage=1", err));
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:Camera.verticalFOV=1", err));
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:PointLight.color=blue", err));
    // Inactive union members share storage with the active one and are refused.
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Crate:Collider.box.halfExtents=[1,1,1]", err));
    CHECK(Find(scene, "Crate").GetComponent<Collider>().meshRef.meshIndex == 2u);
    // Re-setting the active tag keeps the shape; a malformed vector is refused, not thrown.
    CHECK(Reflect::ApplyAssignment(scene, "Crate:Collider.type=MeshRef", err));
    CHECK(Find(scene, "Crate").GetComponent<Collider>().meshRef.meshIndex == 2u);
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:PointLight.color=[1,\"a\",3]", err));

    // Editor state includes inspector-only fields (Camera aspect), scene files do not.
    const ComponentInfo* cam = ComponentRegistry::Of<Camera>();
    Camera c;
    c.AspectRatio = 2.0f;
    CHECK(cam->SaveEditState(&c).contains("aspectRatio"));
    CHECK_FALSE(cam->Save(&c).contains("aspectRatio"));

    scene.CreateEntity("Lamp");
    CHECK_FALSE(Reflect::ApplyAssignment(scene, "Lamp:PointLight.intensity=1", err));
    CHECK(err.find("2 entities") != std::string::npos);
}

TEST_CASE("AnimationController layers: bone-mask indices are bounded, malformed input changes nothing [scene]")
{
    const FieldInfo* layers = ComponentRegistry::Of<AnimationController>()->Find("layers");
    REQUIRE(layers);
    AnimationController ctrl;

    // 0xFFFFFFFF used to wrap the mask size to 0 and write far out of bounds.
    CHECK(layers->Set(&ctrl, json::parse(R"([{ "boneMask": [4294967295, 3] }])")));
    REQUIRE(ctrl.Layers.size() == 1);
    CHECK(ctrl.Layers[0].BoneMask.size() == 4);
    CHECK(ctrl.Layers[0].BoneMask[3]);

    // A bad element (negative index, wrong type, non-object layer) rejects the value and keeps the old layers.
    CHECK_FALSE(layers->Set(&ctrl, json::parse(R"([{ "speed": 2.0 }, { "boneMask": [-1] }])")));
    CHECK_FALSE(layers->Set(&ctrl, json::parse(R"([{ "speed": "fast" }])")));
    CHECK_FALSE(layers->Set(&ctrl, json::parse(R"([7])")));
    REQUIRE(ctrl.Layers.size() == 1);
    CHECK(ctrl.Layers[0].BoneMask.size() == 4);
}
