// Simulation order: transforms propagate after simulation, physics presentation is interpolated between fixed
// steps, kinematic bodies land on their targets whatever the substep count, and one SimulationMode plus the
// Disabled state govern what moves. Each case fails on the pre-change order or physics loop.

#include <doctest/doctest.h>

#include "luth/core/diagnostics/Log.h"   // Entity.h uses LH_CORE_ASSERT without the engine PCH
#include "luth/scene/Scene.h"
#include "luth/scene/Entity.h"
#include "luth/scene/Components.h"
#include "luth/scene/systems/TransformSystem.h"
#include "luth/scene/systems/AnimationSystem.h"
#include "luth/scene/systems/PhysicsSystem.h"
#include "luth/scene/systems/SimulationOrder.h"
#include "luth/scene/systems/CameraSystem.h"
#include "luth/core/time/Time.h"
#include "support/JobSystemFixture.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/RegisterTypes.h>

#include <cmath>
#include <memory>
#include <random>

using namespace Luth;
using namespace Luth::Component;

namespace
{
    bool Near(const Vec3& a, const Vec3& b, f32 eps = 1e-4f)
    {
        return std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps;
    }

    Vec3 WorldPos(Entity e) { return Vec3(e.GetComponent<WorldTransform>().Matrix[3]); }

    struct JoltFixture : LuthTests::JobSystemFixture
    {
        JoltFixture() : JobSystemFixture(4)
        {
            JPH::RegisterDefaultAllocator();
            JPH::Factory::sInstance = new JPH::Factory();
            JPH::RegisterTypes();
            physics = std::make_unique<PhysicsSystem>();
            physics->Advance(scene.get(), 0.0f);   // attaches the scene's component signals before bodies are added
        }
        ~JoltFixture()
        {
            physics.reset();
            scene.reset();
            JPH::UnregisterTypes();
            delete JPH::Factory::sInstance;
            JPH::Factory::sInstance = nullptr;
        }

        Entity Body(const char* name, RigidBody::Motion motion, const Vec3& pos)
        {
            Entity e = scene->CreateEntity(name);
            e.GetComponent<Transform>().Position = pos;
            auto& col = e.AddComponent<Collider>();
            col.type = Collider::Type::Box;
            col.boxHalfExtents = Vec3(0.5f);
            auto& rb = e.AddComponent<RigidBody>();
            rb.motion = motion;
            rb.gravityFactor = 0.0f;
            rb.linearDamping = 0.0f;
            rb.angularDamping = 0.0f;
            return e;
        }

        // One game stage, in App's order. The frame count advances like App's, so a presentation pose counts only
        // in the frame it was written.
        void Frame(f32 dt)
        {
            Time::Tick();
            SimulationOrder::Systems systems;
            systems.transforms = &transforms;
            systems.physics = physics.get();
            SimulationOrder::Run(scene.get(), systems, /*runGameSystems*/ true, dt);
        }

        std::unique_ptr<Scene> scene = std::make_unique<Scene>();
        TransformSystem transforms;
        std::unique_ptr<PhysicsSystem> physics;
    };
}

TEST_CASE_FIXTURE(LuthTests::JobSystemFixture, "TransformSystem: a dirty pass carries a moved parent to its subtree only [smoke]")
{
    Scene scene;
    Entity root = scene.CreateEntity("Root");
    Entity child = scene.CreateEntity("Child");
    child.SetParent(root);
    child.GetComponent<Transform>().Position = Vec3(1, 0, 0);
    Entity other = scene.CreateEntity("Other");
    other.GetComponent<Transform>().Position = Vec3(0, 5, 0);

    TransformSystem ts;
    ts.Update(&scene);
    const u32 otherStamp = other.GetComponent<WorldTransform>().PassStamp;

    // A simulation phase moves the root's local transform after the full pass.
    auto& t = root.GetComponent<Transform>();
    t.Position = Vec3(10, 0, 0);
    t.IsDirty = true;
    ts.PropagateDirty(&scene);

    CHECK(Near(WorldPos(root), Vec3(10, 0, 0)));
    CHECK(Near(WorldPos(child), Vec3(11, 0, 0)));                       // same frame, not the next one
    CHECK(other.GetComponent<WorldTransform>().PassStamp == otherStamp);  // untouched subtree not recomputed
    CHECK(Near(WorldPos(other), Vec3(0, 5, 0)));
}

TEST_CASE_FIXTURE(LuthTests::JobSystemFixture, "Bone attachments land on the posed bone, children follow in the same frame [smoke]")
{
    Scene scene;
    Entity character = scene.CreateEntity("Character");
    character.GetComponent<Transform>().Position = Vec3(0, 0, 3);
    auto& anim = character.AddComponent<Animation>();
    anim.GlobalBoneTransforms = { Mat4(1.0f), Math::Translate(Mat4(1.0f), Vec3(0, 2, 0)) };

    // The attachment sits under a rotated, offset parent, and carries a child of its own.
    Entity holder = scene.CreateEntity("Holder");
    holder.GetComponent<Transform>().Position = Vec3(-4, 0, 0);
    holder.GetComponent<Transform>().Rotation = Vec3(0, 90, 0);
    Entity sword = scene.CreateEntity("Sword");
    sword.SetParent(holder);
    auto& att = sword.AddComponent<BoneAttachment>();
    att.TargetEntity = character;
    att.BoneIndex = 1;
    att.LocalOffset = Vec3(0.5f, 0, 0);
    Entity gem = scene.CreateEntity("Gem");
    gem.SetParent(sword);
    gem.GetComponent<Transform>().Position = Vec3(0, 0.25f, 0);

    TransformSystem ts;
    SimulationOrder::Systems systems;
    systems.transforms = &ts;
    Time::Tick();
    SimulationOrder::Run(&scene, systems, /*runGameSystems*/ true, 0.0f);
    CHECK(Near(WorldPos(sword), Vec3(0.5f, 2, 3)));
    CHECK(Near(WorldPos(gem), Vec3(0.5f, 2.25f, 3)));

    // Root motion moves the character: the next frame's attachment and its child follow in that same frame.
    character.GetComponent<Transform>().Position = Vec3(1, 0, 3);
    character.GetComponent<Transform>().IsDirty = true;
    Time::Tick();
    SimulationOrder::Run(&scene, systems, /*runGameSystems*/ true, 0.0f);

    // bone world = character (1,0,3) * bone (0,2,0) * offset (0.5,0,0)
    CHECK(Near(WorldPos(sword), Vec3(1.5f, 2, 3)));
    CHECK(Near(WorldPos(gem), Vec3(1.5f, 2.25f, 3)));
    // The Transform holds the same pose relative to the rotated holder, so it rebuilds it once the pose lapses
    // (a frame in which attachments do not run).
    const Mat4 holderWorld = holder.GetComponent<WorldTransform>().Matrix;
    CHECK(Near(Vec3(holderWorld * Vec4(sword.GetComponent<Transform>().Position, 1.0f)), Vec3(1.5f, 2, 3)));
    Time::Tick();
    SimulationOrder::Run(&scene, systems, /*runGameSystems*/ false, 0.0f);
    CHECK(Near(WorldPos(sword), Vec3(1.5f, 2, 3), 1e-3f));
    CHECK(Near(WorldPos(gem), Vec3(1.5f, 2.25f, 3), 1e-3f));
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: rendered motion is the blend of the last two fixed steps [stress]")
{
    Entity box = Body("Mover", RigidBody::Motion::Dynamic, Vec3(0));
    box.GetComponent<RigidBody>().linearVelocity = Vec3(6, 0, 0);
    Frame(0.0f);   // builds the body (deferred build), no time passes

    const f32 h = PhysicsSystem::FixedStep();
    std::mt19937 rng(7);
    std::uniform_real_distribution<f32> dist(0.2f * h, 1.9f * h);
    double t = 0.0;
    u32 checked = 0;
    for (u32 i = 0; i < 200; ++i)
    {
        const f32 dt = dist(rng);
        t += dt;
        Frame(dt);
        if (t < h) continue;   // nothing to blend before the first step
        // The presented (world) pose trails the simulation by one fixed step: x = v (t - h), continuous. A
        // stepped presentation would give v h floor(t / h) and miss by up to v h = 0.1. The Transform keeps the
        // simulated pose: the last step, v h floor(t / h).
        const f32 shown = WorldPos(box).x;
        const f32 simulated = box.GetComponent<Transform>().Position.x;
        INFO("shown=" << shown << " sim=" << simulated << " t=" << t);
        CHECK(std::abs(shown - 6.0f * f32(t - h)) < 2e-3f);
        CHECK(std::abs(simulated - 6.0f * h * std::floor(f32(t / h) + 1e-4f)) < 2e-3f);
        ++checked;
    }
    CHECK(checked > 150);
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: a kinematic body reaches its target once per frame whatever the substeps [smoke]")
{
    Entity platform = Body("Platform", RigidBody::Motion::Kinematic, Vec3(0));
    Frame(0.0f);

    const f32 h = PhysicsSystem::FixedStep();
    auto& t = platform.GetComponent<Transform>();
    t.Position = Vec3(1, 0, 0);
    t.IsDirty = true;
    Frame(3.0f * h + 1e-4f);   // three substeps in one frame

    // Probe where the box is now (kinematic bodies are Transform-driven, so their Transform says nothing).
    Physics::RaycastHit hit{};
    REQUIRE(physics->Raycast(Vec3(1, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));
    CHECK(std::abs(hit.worldPoint.x - 1.0f) < 1e-3f);
    CHECK(std::abs(hit.worldPoint.y - 0.5f) < 1e-3f);                 // top face of the box centred on x = 1
    CHECK_FALSE(physics->Raycast(Vec3(3, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));   // overshoot would put it at 3
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: Stopped holds everything still, Step advances exactly one fixed step [smoke]")
{
    Entity box = Body("Mover", RigidBody::Motion::Dynamic, Vec3(0));
    box.GetComponent<RigidBody>().linearVelocity = Vec3(6, 0, 0);
    Frame(0.0f);

    const f32 h = PhysicsSystem::FixedStep();
    physics->SetSimulationMode(SimulationMode::Stopped);
    for (u32 i = 0; i < 10; ++i) Frame(h);
    CHECK(Near(box.GetComponent<Transform>().Position, Vec3(0)));

    physics->SetSimulationMode(SimulationMode::Step);
    Frame(0.001f);   // the frame time does not matter
    CHECK(std::abs(box.GetComponent<Transform>().Position.x - 6.0f * h) < 1e-4f);

    physics->SetSimulationMode(SimulationMode::Stopped);
    Frame(h);
    CHECK(std::abs(box.GetComponent<Transform>().Position.x - 6.0f * h) < 1e-4f);

    // Resuming must not blend back toward the pre-step pose.
    physics->SetSimulationMode(SimulationMode::Running);
    Frame(0.25f * h);
    CHECK(box.GetComponent<Transform>().Position.x >= 6.0f * h - 1e-4f);
    CHECK(WorldPos(box).x >= 6.0f * h - 1e-4f);
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: a disabled entity leaves the world and returns when re-enabled [smoke]")
{
    Entity floor = Body("Floor", RigidBody::Motion::Static, Vec3(0));
    Frame(0.0f);

    Physics::RaycastHit hit{};
    REQUIRE(physics->Raycast(Vec3(0, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));

    scene->Registry().emplace<Disabled>(floor);
    Frame(PhysicsSystem::FixedStep());
    CHECK_FALSE(physics->Raycast(Vec3(0, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));
    CHECK_FALSE(floor.GetComponent<PhysicsBodyRuntime>().inWorld);

    scene->Registry().remove<Disabled>(floor);
    Frame(PhysicsSystem::FixedStep());
    CHECK(physics->Raycast(Vec3(0, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));

    // Destroying a body while it is out of the world.
    scene->Registry().emplace<Disabled>(floor);
    Frame(PhysicsSystem::FixedStep());
    scene->DestroyEntity(floor);
    Frame(PhysicsSystem::FixedStep());
}

TEST_CASE("SimulationOrder: play state, step request and the frame debugger map to one mode [smoke]")
{
    using SimulationOrder::ResolveMode;
    CHECK(ResolveMode(false, PlayState::Editing, false, false) == SimulationMode::Running);   // runtime, no editor
    CHECK(ResolveMode(true, PlayState::Playing, false, false) == SimulationMode::Running);
    CHECK(ResolveMode(true, PlayState::Paused, false, false) == SimulationMode::Stopped);
    CHECK(ResolveMode(true, PlayState::Paused, true, false) == SimulationMode::Step);
    CHECK(ResolveMode(true, PlayState::Editing, true, false) == SimulationMode::Stopped);
    CHECK(ResolveMode(true, PlayState::Playing, false, true) == SimulationMode::Stopped);     // Frozen wins
    CHECK(ResolveMode(false, PlayState::Editing, false, true) == SimulationMode::Stopped);
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: a re-enabled kinematic body rejoins at its target, not with a sweep [smoke]")
{
    Entity platform = Body("Platform", RigidBody::Motion::Kinematic, Vec3(0));
    Frame(0.0f);

    scene->Registry().emplace<Disabled>(platform);
    Frame(PhysicsSystem::FixedStep());
    auto& t = platform.GetComponent<Transform>();
    t.Position = Vec3(5, 0, 0);
    t.IsDirty = true;
    Frame(PhysicsSystem::FixedStep());

    scene->Registry().remove<Disabled>(platform);
    platform.GetComponent<Transform>().IsDirty = true;
    Frame(PhysicsSystem::FixedStep());

    Physics::RaycastHit hit{};
    REQUIRE(physics->Raycast(Vec3(5, 5, 0), Vec3(0, -1, 0), 10.0f, ~0u, hit));
    CHECK(std::abs(hit.worldPoint.x - 5.0f) < 1e-3f);
    CHECK(physics->GetSimulationMode() == SimulationMode::Running);
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: a parented dynamic body is shown and stored relative to its parent [smoke]")
{
    Entity root = scene->CreateEntity("Root");
    root.GetComponent<Transform>().Position = Vec3(10, 0, 0);
    root.GetComponent<Transform>().Rotation = Vec3(0, 90, 0);
    Frame(0.0f);   // the parent's world matrix exists before the body is built

    Entity box = Body("Child", RigidBody::Motion::Dynamic, Vec3(0, 0, -2));   // local: 2 m along the root's -Z
    box.SetParent(root);
    Frame(0.0f);

    // World pose = root * local. Body at rest: shown and stored poses agree with the authored one.
    const Vec3 expected = Vec3(root.GetComponent<WorldTransform>().Matrix * Vec4(0, 0, -2, 1));
    for (u32 i = 0; i < 10; ++i) Frame(PhysicsSystem::FixedStep());
    CHECK(Near(WorldPos(box), expected, 1e-3f));
    CHECK(Near(box.GetComponent<Transform>().Position, Vec3(0, 0, -2), 1e-3f));
}

TEST_CASE_FIXTURE(LuthTests::JobSystemFixture, "CameraSystem: the active scene camera resolves to the view every consumer uses [smoke]")
{
    Scene scene;
    Entity off = scene.CreateEntity("Disabled Camera");
    off.AddComponent<Camera>();
    off.GetComponent<Transform>().Position = Vec3(0, 0, 50);
    scene.Registry().emplace<Disabled>(off);

    Entity cam = scene.CreateEntity("Camera");
    auto& c = cam.AddComponent<Camera>();
    c.VerticalFOV = 60.0f;
    c.AspectRatio = 2.0f;
    cam.GetComponent<Transform>().Position = Vec3(1, 2, 3);

    TransformSystem ts;
    ts.Update(&scene);

    CameraParams view;
    f32 aspect = 0.0f;
    REQUIRE(CameraSystem::ResolveView(scene.Registry(), view, 0.0f, &aspect));
    CHECK(aspect == 2.0f);                                    // authored aspect unless overridden
    CHECK(Near(view.position, Vec3(1, 2, 3)));                // the disabled camera is skipped
    CHECK(Near(Vec3(view.view * Vec4(1, 2, 3, 1)), Vec3(0))); // view = inverse(world)
    CHECK(view.projection[1][1] > 0.0f);                      // Y-up: the view pipeline flips once

    REQUIRE(CameraSystem::ResolveView(scene.Registry(), view, 1.5f, &aspect));
    CHECK(aspect == 1.5f);

    scene.Registry().emplace<Disabled>(cam);
    ts.Update(&scene);
    CHECK_FALSE(CameraSystem::ResolveView(scene.Registry(), view));
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: a rotated body keeps its authored orientation in Jolt and on screen [smoke]")
{
    // A long, thin ramp tilted 30 degrees about X: a sign error in the rotation would tilt it the other way.
    Entity ramp = scene->CreateEntity("Ramp");
    ramp.GetComponent<Transform>().Rotation = Vec3(30, 0, 0);
    auto& col = ramp.AddComponent<Collider>();
    col.type = Collider::Type::Box;
    col.boxHalfExtents = Vec3(0.5f, 0.05f, 4.0f);
    auto& rb = ramp.AddComponent<RigidBody>();
    rb.motion = RigidBody::Motion::Dynamic;
    rb.gravityFactor = 0.0f;
    Frame(0.0f);

    // Where the +Z end of the ramp sits under the authored rotation.
    const Vec3 expectedEnd = Vec3(Math::ToMat4(Quat(Math::Radians(Vec3(30, 0, 0)))) * Vec4(0, 0, 3.9f, 1));
    Physics::RaycastHit hit{};
    REQUIRE(physics->Raycast(Vec3(0, expectedEnd.y + 2.0f, expectedEnd.z), Vec3(0, -1, 0), 4.0f, ~0u, hit));
    CHECK(std::abs(hit.worldPoint.y - expectedEnd.y) < 0.15f);

    for (u32 i = 0; i < 5; ++i) Frame(PhysicsSystem::FixedStep());
    CHECK(Near(ramp.GetComponent<Transform>().Rotation, Vec3(30, 0, 0), 1e-2f));
    const Vec3 shownEnd = Vec3(ramp.GetComponent<WorldTransform>().Matrix * Vec4(0, 0, 3.9f, 1));
    CHECK(Near(shownEnd, expectedEnd, 1e-2f));
}

TEST_CASE_FIXTURE(JoltFixture, "Physics: pausing holds the presented pose instead of jumping to the last step [smoke]")
{
    Entity box = Body("Mover", RigidBody::Motion::Dynamic, Vec3(0));
    box.GetComponent<RigidBody>().linearVelocity = Vec3(6, 0, 0);
    Frame(0.0f);
    const f32 h = PhysicsSystem::FixedStep();
    Frame(1.5f * h);   // one step, half a step left over: shown halfway between the steps
    const f32 shown = WorldPos(box).x;
    CHECK(std::abs(shown - 3.0f * h) < 1e-3f);

    physics->SetSimulationMode(SimulationMode::Stopped);
    for (u32 i = 0; i < 3; ++i)
    {
        Frame(h);
        CHECK(std::abs(WorldPos(box).x - shown) < 1e-5f);
    }
}
