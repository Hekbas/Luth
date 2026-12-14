// Scene files must stay byte-stable across serializer rewrites. The goldens under tests/scene/golden were
// written by the hand-written serializer that predates the component registry; set LUTH_WRITE_GOLDEN=1 to
// regenerate them only when the format changes on purpose (and bump the scene version with a migration).

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/SceneSerializer.h"
#include "luth/scene/reflection/ComponentRegistry.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace Luth;
using namespace Luth::Component;
namespace fs = std::filesystem;

namespace
{
    fs::path SourceDir() { return fs::path(__FILE__).parent_path(); }
    fs::path GoldenDir() { return SourceDir() / "golden"; }
    fs::path SampleScenes() { return SourceDir().parent_path().parent_path() / "samples" / "assets" / "scenes"; }

    std::string ReadText(const fs::path& p)
    {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

    void WriteText(const fs::path& p, const std::string& s)
    {
        fs::create_directories(p.parent_path());
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << s;
    }

    bool WritingGoldens()
    {
#pragma warning(suppress : 4996)
        const char* v = std::getenv("LUTH_WRITE_GOLDEN");
        return v && v[0] == '1';
    }

    void CheckGolden(const std::string& name, const std::string& text)
    {
        const fs::path p = GoldenDir() / name;
        if (WritingGoldens()) { WriteText(p, text); return; }
        REQUIRE_MESSAGE(fs::exists(p), "missing golden " << p.string());
        const std::string golden = ReadText(p);
        CHECK_MESSAGE(text == golden, "re-save of " << name << " differs from its golden");
    }

    UUID Id(u64 hi, u64 lo) { return UUID(hi, lo); }
}

// Every component and field with a non-default value, so a key the registry forgets or renames shows up.
void BuildAllComponentsScene(Scene& scene)
{
    Entity root = scene.CreateEntity("Root");
    root.GetComponent<ID>().Value = Id(1, 1);
    auto& t = root.GetComponent<Transform>();
    t.Position = { 1.5f, -2.0f, 3.25f };
    t.Rotation = { 10.0f, 20.0f, 30.0f };
    t.Scale    = { 2.0f, 2.0f, 0.5f };

    auto& cam = root.AddComponent<Camera>();
    cam.Projection = Camera::ProjectionType::Orthographic;
    cam.VerticalFOV = 60.0f; cam.NearClip = 0.1f; cam.FarClip = 500.0f;
    cam.OrthographicSize = 7.0f; cam.OrthographicNear = -2.0f; cam.OrthographicFar = 3.0f;

    auto& mr = root.AddComponent<MeshRenderer>();
    mr.ModelUUID = Id(2, 2); mr.MeshIndex = 3; mr.MaterialUUID = Id(3, 3); mr.isSkinned = true;

    auto& anim = root.AddComponent<Animation>();
    anim.ModelUUID = Id(2, 2); anim.ClipUUID = Id(4, 4); anim.Speed = 1.25f;
    anim.LoopMode = AnimationLoopMode::All; anim.Playing = true;

    auto& ctrl = root.AddComponent<AnimationController>();
    ctrl.CurrentClipUUID = Id(4, 4); ctrl.ApplyRootMotion = true; ctrl.DefaultTransitionDuration = 0.35f;
    BlendLayer base; base.ClipUUID = Id(4, 4); base.Speed = 0.9f; base.Weight = 1.0f; base.Loop = false;
    BlendLayer upper; upper.ClipUUID = Id(5, 5); upper.Weight = 0.5f; upper.BoneMask = { false, true, true, false, true };
    ctrl.Layers = { base, upper };

    auto& dl = root.AddComponent<DirectionalLight>();
    dl.Color = { 1.0f, 0.9f, 0.8f }; dl.Intensity = 110000.0f; dl.CastShadows = false;
    dl.RtOriginEpsilon = 0.002f; dl.RtNormalEpsilon = 0.04f; dl.VolumetricScattering = 0.5f;

    auto& fog = root.AddComponent<FogVolume>();
    fog.type = FogVolume::Type::Sphere; fog.radius = 4.5f; fog.localOffset = { 0.0f, 1.0f, 0.0f };
    fog.localRotation = Quat(0.9238795f, 0.0f, 0.3826834f, 0.0f);
    fog.color = { 0.5f, 0.6f, 0.7f }; fog.density = 0.3f; fog.falloffStart = 0.2f; fog.falloffEnd = 0.8f;
    fog.affectsAmbient = false;

    auto& wind = root.AddComponent<Wind>();
    wind.enabled = false; wind.strengthMultiplier = 2.0f; wind.phaseOffset = 0.25f; wind.gustMultiplier = 0.5f;
    wind.detailMultiplier = 1.5f; wind.useDirectionOverride = true; wind.directionOverride = { 0.0f, 0.0f, 1.0f };
    wind.overrideIsWorldSpace = false;

    Entity body = scene.CreateEntity("Body");
    body.GetComponent<ID>().Value = Id(6, 6);
    body.SetParent(root);
    auto& col = body.AddComponent<Collider>();
    col.type = Collider::Type::Capsule; col.capsule.radius = 0.3f; col.capsule.halfHeight = 0.9f;
    col.localOffset = { 0.0f, 0.9f, 0.0f };
    auto& cc = body.AddComponent<CharacterController>();
    cc.maxSlopeAngleDeg = 50.0f; cc.mass = 80.0f; cc.maxStrength = 120.0f; cc.characterPadding = 0.03f;
    cc.predictiveContactDistance = 0.15f; cc.penetrationRecoverySpeed = 0.8f; cc.layer = 2;
    cc.gravityFactor = 0.9f; cc.moveSpeed = 6.0f; cc.jumpSpeed = 7.0f;

    Entity crate = scene.CreateEntity("Crate");
    crate.GetComponent<ID>().Value = Id(7, 7);
    crate.SetParent(root);
    crate.SetActive(false);
    auto& c2 = crate.AddComponent<Collider>();
    c2.type = Collider::Type::MeshRef; c2.meshRef.modelHi = 8; c2.meshRef.modelLo = 9; c2.meshRef.meshIndex = 2;
    auto& rb = crate.AddComponent<RigidBody>();
    rb.motion = RigidBody::Motion::Kinematic; rb.motionQuality = RigidBody::Quality::LinearCast; rb.layer = 3;
    rb.isSensor = true; rb.startActive = false; rb.mass = 12.0f; rb.linearVelocity = { 1.0f, 0.0f, 0.0f };
    rb.angularVelocity = { 0.0f, 2.0f, 0.0f }; rb.gravityFactor = 0.5f; rb.linearDamping = 0.1f;
    rb.angularDamping = 0.2f; rb.materialUUID = Id(10, 10);

    Entity lamp = scene.CreateEntity("Lamp");
    lamp.GetComponent<ID>().Value = Id(11, 11);
    auto& pl = lamp.AddComponent<PointLight>();
    pl.Color = { 1.0f, 0.5f, 0.25f }; pl.Intensity = 800.0f; pl.Range = 12.0f;
    auto& sl = lamp.AddComponent<SpotLight>();
    sl.Color = { 0.2f, 0.4f, 1.0f }; sl.Intensity = 1500.0f; sl.Range = 30.0f;
    sl.InnerConeAngleDeg = 15.0f; sl.OuterConeAngleDeg = 35.0f;

    Entity joint = scene.CreateEntity("Joint");
    joint.GetComponent<ID>().Value = Id(12, 12);
    joint.SetParent(root);
    scene.Registry().emplace<Bone>((entt::entity)joint);

    Entity prop = scene.CreateEntity("Prop");
    prop.GetComponent<ID>().Value = Id(13, 13);
    auto& ba = prop.AddComponent<BoneAttachment>();
    ba.TargetEntity = root; ba.BoneName = "hand_r"; ba.LocalOffset = { 0.1f, 0.0f, 0.0f };
    ba.LocalRotation = { 0.0f, 90.0f, 0.0f };

    Entity fogBox = scene.CreateEntity("FogBox");
    fogBox.GetComponent<ID>().Value = Id(14, 14);
    fogBox.AddComponent<FogVolume>().halfExtents = { 3.0f, 1.0f, 2.0f };

    SceneEnvironment& env = scene.GetEnvironment();
    env.sky.hdri = Id(15, 15); env.sky.intensity = 30000.0f; env.sky.rotationDeg = 45.0f;
    env.sky.sunThreshold = 32.0f; env.exposure.ev100 = 13.5f;
    env.exposure.mode = SceneEnvironment::Exposure::Mode::Auto; env.exposure.minEV100 = -2.0f; env.exposure.maxEV100 = 15.0f;
    env.exposure.lowPercent = 20.0f; env.exposure.highPercent = 95.0f; env.exposure.speedUp = 2.0f;
    env.exposure.speedDown = 0.5f; env.exposure.bias = 0.25f;
    env.fog.enabled = true; env.fog.extinction = 0.03f; env.fog.baseHeight = -2.0f; env.fog.falloff = 0.1f;
    env.fog.height = 40.0f; env.fog.albedo = { 0.9f, 0.85f, 0.8f }; env.fog.anisotropy = 0.7f;
}

TEST_CASE("SceneSerializer: all-components fixture matches its golden [scene]")
{
    Scene scene;
    BuildAllComponentsScene(scene);
    const std::string saved = SceneSerializer::SaveToString(scene);
    CheckGolden("all_components.luth", saved);

    // Load + save must reproduce the same bytes.
    Scene reloaded;
    REQUIRE(SceneSerializer::LoadFromString(reloaded, saved));
    CHECK(SceneSerializer::SaveToString(reloaded) == saved);
}

// A Manual scene is written as before auto exposure existed; editor state names the mode, or undo could not leave Auto.
TEST_CASE("SceneSerializer: the exposure mode is omitted only from Manual scene files [scene]")
{
    const Reflect::TypeInfo& type = Reflect::EnvironmentType();
    SceneEnvironment env;
    env.exposure.speedUp = 9.0f;
    CHECK_FALSE(type.Save(&env)["exposure"].contains("mode"));
    CHECK(type.Save(&env)["exposure"]["speedUp"] == 9.0f);   // a Manual scene keeps the Auto tuning it was given
    CHECK_FALSE(type.Save(&env)["exposure"].contains("speedDown"));
    const Reflect::json manual = type.Save(&env, Reflect::ComponentInfo::k_EditState);
    CHECK(manual["exposure"]["mode"] == "Manual");

    env.exposure.mode = SceneEnvironment::Exposure::Mode::Auto;
    const Reflect::json saved = type.Save(&env);
    CHECK(saved["exposure"]["mode"] == "Auto");
    CHECK(saved["exposure"]["speedUp"] == 9.0f);
    type.Load(&env, manual, /*applyDefaults=*/false, Reflect::ComponentInfo::k_EditState);
    CHECK_FALSE(env.exposure.IsAuto());

    SceneEnvironment loaded;
    type.Load(&loaded, saved);
    CHECK(loaded.exposure.IsAuto());
    CHECK(loaded.exposure.speedUp == 9.0f);
    type.Load(&loaded, Reflect::json::object());
    CHECK_FALSE(loaded.exposure.IsAuto());
}

// Records that omit keys take the old loader's fallbacks (which differ from struct defaults in places).
TEST_CASE("SceneSerializer: sparse and legacy records load the historical fallbacks [scene]")
{
    Scene scene;
    REQUIRE(SceneSerializer::LoadFromString(scene, ReadText(GoldenDir() / "sparse_input.luth")));
    CheckGolden("sparse_output.luth", SceneSerializer::SaveToString(scene));
}

TEST_CASE("SceneSerializer: sample scenes re-save byte-identical to their goldens [scene]")
{
    REQUIRE(fs::exists(SampleScenes()));
    u32 count = 0;
    for (const auto& entry : fs::directory_iterator(SampleScenes()))
    {
        if (entry.path().extension() != ".luth") continue;
        Scene scene;
        REQUIRE(SceneSerializer::LoadFromString(scene, ReadText(entry.path())));
        CheckGolden("samples/" + entry.path().filename().string(), SceneSerializer::SaveToString(scene));
        ++count;
    }
    CHECK(count > 10);
}
