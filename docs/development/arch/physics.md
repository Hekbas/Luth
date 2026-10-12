# Physics Architecture

## Overview

Jolt Physics 5.5.0 wrapped behind a single ECS-driven `PhysicsSystem`. Bodies are constructed lazily from `(Collider, RigidBody, Transform)` triples on the active scene; characters from `(Collider Type::Capsule, CharacterController, Transform)`. Jolt's parallel work routes through Luth's fiber scheduler via a custom `JPH::JobSystem` adapter — no semaphore-blocking kernel waits.

Four design constraints shape the whole subsystem:

1. **EnTT signal-driven lifecycle.** Body/character creation defers to the start of `PhysicsSystem::Advance` via `m_PendingBuild`. `on_construct` fires synchronously inside `AddComponent` before the caller can populate fields; queueing closes that race and dedups multi-edit churn (slider scrubs rebuild once per frame, not per pixel).
2. **Fixed-dt accumulator.** `kFixedDt = 1/60`, up to `kMaxSubSteps = 4` per render frame. Deterministic stepping that survives frame stalls without spiral-of-death.
3. **Query re-entry guard.** `m_StepInFlight` atomic asserts on any `Raycast` / `Overlap` called from inside `JPH::PhysicsSystem::Update` (including listener callbacks). Jolt's `NarrowPhaseQuery` holds body locks during broadphase mutation — re-entry would deadlock.
4. **Fingerprint fast path.** `DrainPendingBuilds` checks a content hash of structural fields before tear-down; matching fingerprints route through `Apply*Tuning` (in-place setters) instead of rebuild.

`arch/physics.md` is the reference doc. Per-effort history is kept in the local devlog.

---

## Components

All in `Luth::Component` namespace, declared in `luth/source/luth/scene/components/Physics.h`.

### Authoring

| Component | Fields | Notes |
|---|---|---|
| **Collider** | `type: {Box, Sphere, Capsule, ConvexHullRef, MeshRef}`, `localOffset`, `localRotation`, union: `boxHalfExtents` / `sphereRadius` / `capsule{radius, halfHeight}` / `meshRef{modelHi, modelLo, meshIndex}` | Tagged union, `static_assert(sizeof <= 64)`. Mesh/Convex hold a UUID into a `Model` asset. |
| **RigidBody** | `motion: {Static, Kinematic, Dynamic}`, `motionQuality: {Discrete, LinearCast}`, `layer: u8`, `isSensor: bool`, `startActive: bool`, `mass: f32`, `linearVelocity`, `angularVelocity`, `gravityFactor`, `linearDamping`, `angularDamping`, `materialUUID` | `mass <= 0` derives from `density * shape->GetVolume()` at body build. `materialUUID` invalid → `PhysicsMaterial::Default()`. |
| **CharacterController** | `maxSlopeAngleDeg`, `mass=70`, `maxStrength=100`, `characterPadding=0.02`, `predictiveContactDistance=0.1`, `penetrationRecoverySpeed=1.0`, `layer=1` (MOVING), `gravityFactor`, `moveSpeed=5`, `jumpSpeed=6`, runtime `desiredVelocity`, `jumpQueued`, read-back `groundState`, `currentVelocity` | Requires a paired `Collider Type::Capsule`. Inline API: `SetDesiredVelocity(Vec3)` / `Jump()` / `IsGrounded() const`. |

### Runtime (NOT serialized — `PhysicsSystem` writes these)

| Component | Fields | Owner |
|---|---|---|
| **PhysicsBodyRuntime** | `bodyId: u32` (opaque `JPH::BodyID`), `shapeFingerprint: u64`, `prevPosition/currPosition` + `prevRotation/currRotation` (presentation poses around the last step), `posesValid`, `inWorld` (false while the entity is inactive) | Body lives in `JPH::PhysicsSystem`; runtime is an opaque handle. |
| **CharacterControllerRuntime** | `character: JPH::CharacterVirtual*` (non-owning), `fingerprint: u64`, `prevPosition/currPosition`, `posesValid` | Heap allocation owned by `PhysicsSystem::m_CharacterMap`. |
| **GroundState** (enum) | `OnGround / OnSteepGround / NotSupported / InAir` | Mirrors `JPH::CharacterBase::EGroundState`. |

### Mutual exclusion

An entity may have RigidBody OR CharacterController, never both. `DrainPendingBuilds` warns once and drops the entity if both are present.

### Serialization

Collider, RigidBody and CharacterController are component-registry entries (`scene/reflection/ComponentRegistry.cpp`); the scene file, the inspector and the editor control channel's property access all go through them.

- Collider `type` is saved as an enum string. Union members are dotted keys (`box.halfExtents`, `sphere.radius`, `capsule.radius` / `capsule.halfHeight`, `meshRef.modelUUID` / `meshRef.meshIndex`), visible and saved only for the active type. Changing the type reseats the union with that shape's defaults.
- CharacterController `groundState` and `currentVelocity` are runtime fields: shown read-only, never saved.
- `PhysicsBodyRuntime` and `CharacterControllerRuntime` are not registered.
- Registration order is load order: Collider precedes RigidBody / CharacterController, so physics `on_construct` sees the shape.

---

## PhysicsSystem

Single ECS system, in `luth/source/luth/scene/systems/PhysicsSystem.{h,cpp}`. Owns the JPH world and all auxiliary state.

### Owned types

```
PhysicsSystem
├── m_System                : JPH::PhysicsSystem        — the Jolt world
├── m_TempAlloc             : JPH::TempAllocatorImpl    — 32 MB scratch
├── m_JobAdapter            : LuthJobSystemForJolt      — Jolt → fiber scheduler
├── m_BPLayers / m_OvBpFilter / m_LayerPairFilter       — see "Layers" below
├── m_ContactListener       : LuthContactListener       — see "Contact listener" below
├── m_Queue                 : MPMCQueue<PhysicsEvent, 4096>
├── m_ShapeCache            : Physics::ShapeCache       — see "Asset-backed shapes"
│
├── m_BodyMap               : unordered_map<entt::entity, JPH::BodyID>
├── m_CharacterMap          : unordered_map<entt::entity, JPH::CharacterVirtual*>
├── m_EntityByBodyIndex     : vector<entt::entity>(kMaxBodies) — reverse lookup for OnContactRemoved
│
├── m_PendingBuild          : vector<entt::entity>      — deferred lifecycle queue
├── m_PendingDestroy        : vector<{entity, BodyID}>
├── m_PendingCharacterDestroy : vector<{entity, CharacterVirtual*}>
│
├── m_WarnedNonCapsule / m_WarnedBothComponents : unordered_set<entt::entity> (warn-once latches)
├── m_AttachedRegistry / m_AttachedScene  (scene the signals are connected to; a change tears down)
│
├── m_StepInFlight          : atomic<bool>              — query re-entry guard
├── m_Accumulator           : f32                       — fixed-dt accumulator
├── m_Mode                  : SimulationMode  (set by App before the game stage)
├── m_DirtyAssetsLock       : SpinLock
├── m_DirtyAssetsScratch    : vector<UUID>  (hot-reload staging, under m_DirtyAssetsLock)
└── m_DebugRenderer         : PhysicsDebugRenderer  (only with JPH_DEBUG_RENDERER)
```

Constants: `kMaxBodies = 16384`, `kMaxBodyPairs = 65536`, `kMaxContactConstraints = 16384`, `kNumBodyMutexes = 0` (Jolt auto-sizes the body mutex table), `kFixedDt = 1/60`, `kMaxSubSteps = 4`.

### Per-frame update order

`SimulationOrder::Run` calls `Advance(scene, frameDt)`; `Update(scene)` forwards `Time::DeltaTime()` for `ISystem` callers.

```
PhysicsSystem::Advance(scene, frameDt)
├── EnsureSignalsConnected      — attach EnTT signals on first scene; scene-change teardown
├── EnsureChangeCallbackRegistered — AssetDatabase reimport hook (once)
├── DrainDirtyAssets             — apply reimport invalidation to fingerprints + queue
├── DrainPendingDestroys         — remove bodies; clear m_EntityByBodyIndex slots
├── DrainPendingCharacterDestroys — delete CharacterVirtual ptrs
├── DrainPendingBuilds           — RB-vs-CC dispatch; fingerprint fast-path or rebuild
├── SyncActivation              : inactive entities' bodies leave the world (re-placed at the authored pose on return)
│
├── if (m_Mode == Stopped): present the held blend (Sync*ToTransforms, alpha = acc / kFixedDt, not stepped); return
│                           (Editing, Paused, Frozen: accumulator kept)
│
├── Running: m_Accumulator += frameDt; clamp to kMaxSubSteps * kFixedDt; substeps = acc / kFixedDt
│   Step:    substeps = 1
├── if substeps > 0: SyncTransformsToBodies : Kinematic: MoveKinematic(authored target, substeps * kFixedDt)
│
├── for substep in 0..substeps:
│     (last substep) CapturePoses(prev)
│     m_StepInFlight = true
│     UpdateCharacters(kFixedDt) — character sweeps (see "Character integration")
│     m_System.Update(kFixedDt, 1, &m_TempAlloc, &m_JobAdapter)
│     m_StepInFlight = false
├── CapturePoses(curr)          : (Step: prev := curr, the step is shown outright)
│
├── SyncBodiesToTransforms      : Dynamic: simulated pose -> parent-relative Transform when a step ran; blend -> PresentationPose
└── SyncCharactersToTransforms  : same, position only
DrawDebug (SimulationOrder::Run, after the post-simulation TransformSystem pass and camera update)
```

The guard wraps **both** `UpdateCharacters` and `m_System.Update`: character sweeps hold body locks too, which is why it is set in the loop body rather than inside `Step()`.

---

## Body lifecycle

Signal-driven. EnTT `on_construct/update/destroy` for `Collider`, `RigidBody` and `CharacterController` route through `OnComponentConstructed/Updated/Destroyed`. Construct + Update push onto `m_PendingBuild`; Destroy queues both `DestroyBodyForEntity` and `DestroyCharacterForEntity` (each `m_*Map.find()` early-returns on miss, so no discriminator is needed).

### `BuildResult` dispatch

```
enum class BuildResult { Created, RetryLater, Failed };
```

Per entity in `DrainPendingBuilds`:

| Entity has | Path | Failure modes |
|---|---|---|
| RB + CC (both) | Warn-once, drop from queue | — |
| RB | Body path: fingerprint match → `ApplyRigidBodyTuning`; mismatch → destroy + `TryCreateBody` | `MeshRef + non-Static` → Failed. Asset not loaded → RetryLater (shadow-vector retry). |
| CC | Character path: fingerprint match → `ApplyCharacterTuning`; mismatch → `delete` + `TryCreateCharacter` | Non-Capsule Collider → warn-once + Failed. |
| Neither | Drop from queue (Failed at TryCreateBody) | — |

`RetryLater` swaps into `m_PendingBuild` at end-of-loop; effectively retries every Update until the asset arrives. Bounded by physics-entity count, not work amplification.

### Fingerprint inputs

| Path | `ComputeFingerprint` hashes | Tunables (NOT hashed → fast path) |
|---|---|---|
| Body (`ShapeCache::ComputeFingerprint`) | Collider type, offset, rotation, active union member; RigidBody motion, layer, sensor, motionQuality, mass, **materialUUID** | linearVelocity, angularVelocity, gravityFactor, linearDamping, angularDamping |
| Character (`ComputeCharacterFingerprint`) | Capsule radius+halfHeight, Collider offset+rotation, characterPadding, predictiveContactDistance | mass, maxStrength, maxSlope, penetrationRecoverySpeed (have JPH setters) |

Mass is structural for bodies (Jolt computes inertia from mass + shape at body-create) but tunable for characters (no inertia tensor).

### Hot-reload

`AssetDatabase::AddChangeCallback` (main thread from `ProcessPendingChanges`, or a worker fiber when an async ingest runs `IngestFile`) → push UUIDs into `m_DirtyAssetsScratch` under `SpinLock`. `DrainDirtyAssets` (game-stage fiber, start of `Advance`) snapshots, invalidates `m_ShapeCache` entries, walks `Collider` + `RigidBody` views to push affected entities. Also zeroes `runtime.shapeFingerprint` so the fast path can't short-circuit on a content-only change with the same UUID. A scene change destroys all bodies and characters and clears the cache.

**Known gap (code reading, not runtime-tested).** On a source modify the database calls `AssetManager::RequestReload` before the callbacks fire. That reload has no vacancy: the old instance keeps serving until the new one publishes in a later `AssetManager::Update`. The rebuild reads `AssetManager::GetAsset<Model>` (and `<PhysicsMaterial>`), so it can build and cache a shape from the superseded asset; physics registers no `AssetManager::AddReloadListener` to invalidate again on publish.

### Activation

`SyncActivation` runs in every mode: the body of an entity inactive in the hierarchy is removed from the Jolt world (`inWorld = false`) and its `PresentationPose` dropped. On return the body is re-placed at its authored pose and re-added (non-static bodies woken). Inactive entities are skipped by `UpdateCharacters`, body and character write-back, body debug draw and player input.

---

## Character integration

`JPH::CharacterVirtual` is **not** a JPH body — it's a query-driven swept capsule. `PhysicsSystem::m_CharacterMap` owns the heap-allocated pointers (Jolt-internal allocator via `JPH_OVERRIDE_NEW_DELETE` on `CharacterVirtualSettings` — documented exception to cornerstone #4).

### `UpdateCharacters` per substep

```cpp
const Vec3 worldGravity = Physics::FromJolt(m_System.GetGravity());
for each (CharacterController cc, CharacterControllerRuntime runtime) {
    // Compose velocity. JPH does NOT integrate gravity — caller's responsibility (CharacterVirtual.h:322).
    Vec3 v;
    v.x = cc.desiredVelocity.x;
    v.z = cc.desiredVelocity.z;
    v.y = cc.currentVelocity.y + worldGravity.y * cc.gravityFactor * dt;
    if (cc.jumpQueued && cc.IsGrounded()) v.y = cc.jumpSpeed;
    cc.jumpQueued = false;  // consume regardless (lost jump if not grounded — intentional)

    runtime.character->SetLinearVelocity(Physics::ToJolt(v));
    runtime.character->ExtendedUpdate(dt, Physics::ToJolt(worldGravity * cc.gravityFactor),
                                       ExtendedUpdateSettings{},  // defaults: StickToFloor + WalkStairs
                                       BroadPhaseLayerFilter{}, ObjectLayerFilter{},
                                       BodyFilter{}, ShapeFilter{}, m_TempAlloc);

    cc.currentVelocity = Physics::FromJolt(runtime.character->GetLinearVelocity());
    cc.groundState     = ToGroundState(runtime.character->GetGroundState());
}
```

`ExtendedUpdate` (not plain `Update`) gives default stair-walking + stick-to-floor — those are the "JPH defaults" the Tier 1 spec promised. Empty filters mean the character collides per the existing `BPLayerInterface` rules (MOVING vs STATIC/TRIGGER) with no extra filtering at Tier 1. Setting `m_TempAlloc` reuses PhysicsSystem's scratch (frees on Update return).

### Pose sync

`SyncCharactersToTransforms` writes the last step's `ch->GetPosition()` into `Transform.Position` (parent-relative) and presents the blend of the last two steps as a `PresentationPose`; the post-simulation TransformSystem pass carries both to `WorldTransform` and the children in the same frame. Character rotation is **not** driven by the sweep: user-authored `Transform.Rotation` is preserved.

### Interpolation and kinematic targets

Rendering trails the simulation by at most one fixed step and is continuous: with prev/curr the Jolt states around the last substep, the presented pose is `lerp/slerp(prev, curr, accumulator / kFixedDt)`, for dynamic and kinematic bodies and characters alike (so a body riding a platform trails it by the same fraction). The blend lives in a `PresentationPose`, never in `Transform`, which holds the simulated pose (dynamic) or the authored target (kinematic). Bodies are built, and kinematic targets read, from the authored pose under the parent's world matrix (`AuthoredWorld`), never from `WorldTransform`. A kinematic body's `MoveKinematic` dt spans the whole substep block: Jolt keeps velocity = delta / dt for every step that follows, so one step's dt overshot by the substep count.

---

## Layers

Three object layers in `luth/source/luth/physics/PhysicsLayers.h`:

| Object layer | Body kinds | Broadphase tree |
|---|---|---|
| `STATIC` (0) | Static geometry, kinematic ground | STATIC |
| `MOVING` (1) | Dynamic rigid bodies, **the character controller** | MOVING |
| `TRIGGER` (2) | Static sensor zones | TRIGGER |

Pairwise collision (`ObjectLayerPairFilterImpl`): STATIC vs MOVING ✓; MOVING vs everything ✓; TRIGGER vs MOVING only.

Dynamic sensors stay on MOVING with `RigidBody::isSensor = true` — the layer split is for broadphase pruning, not sensor flag storage.

### Query filtering

`Physics::LayerMaskFilter` (`luth/source/luth/physics/LayerMaskFilter.h`) wraps a `u32` bitmask of `1u << Layers::X` into Jolt's `BroadPhaseLayerFilter` + `ObjectLayerFilter` interfaces. Pass `0` to skip layer filtering.

---

## Asset-backed shapes (`Physics::ShapeCache`)

`luth/source/luth/physics/ShapeCache.{h,cpp}` — per-`PhysicsSystem` member (mirrors how `LuthContactListener` is owned), SpinLock-guarded `unordered_map`.

### Key

`ShapeKey { u64 modelHi, modelLo; u32 meshIdx; u8 kind }` — content-addressable, hashed via FNV-1a. The cache key is already migration-ready for a future on-disk cook (`feat/jolt-cooked-shapes` would load `JPH::Shape::SaveBinaryState` blobs keyed by the same tuple).

### Build outcome

```
BuildOutcome { shape: JPH::RefConst<JPH::Shape>, retryLater: bool }
```

`shape == nullptr` means no body this frame. `retryLater` discriminates transient miss (asset not loaded) from permanent failure (bad params, opt-out, invalid UUID). Primitives skip the map entirely — they delegate to `ShapeBuilder` inline.

### Asset path

`ConvexHullShape` from `Vertex.Position` (or `SkinnedVertex.Position` for skinned meshes — same field offset, different stride). `MeshShape` from positions + `JPH::IndexedTriangleList`, with `% 3 == 0` validation. Per-collider `RotatedTranslatedShape` wrap on non-identity offset/rotation; the cache stores the inner shape so distinct offsets share one inner hull/mesh.

### Opt-in gate

`ModelImportSettings::PhysicsBake` (`PhysicsBakeMode { None, Auto }`, default `None`, JSON `physics_bake`) on the source `Model`. `None` → `GetOrBuild` warns once per UUID and returns null. Authoring choice, not a runtime decision.

### Lifetime

`Scene::HoldAsset` pins the source `Model` while a body holds the shape — closes the AssetManager-Trim GC hazard. Same for `PhysicsMaterial`. Scene change clears the cache (project switch can recycle UUIDs).

---

## PhysicsMaterial asset

UUID-keyed asset class (`luth/source/luth/physics/PhysicsMaterial.{h,cpp}`). Three fields: `friction`, `restitution`, `density`. `Default()` constexpr fallback for invalid UUIDs. Source `.physmat` JSON, binary artifact via standard `AssetSerializer` path, Inspector via `PhysicsMaterialEditor` (three sliders + debounced auto-save).

Currently per-body via `RigidBody.materialUUID`. Future migration is per-shape on `Collider` (see [`FUTURE.md` → Physics maturity](../FUTURE.md#physics-maturity)); the character entity will inherit the material via its Collider at that point.

---

## Contact listener + events

`luth/source/luth/physics/PhysicsListeners.{h,cpp}`. Godot-pattern: cross-frame trigger-pair cache (`unordered_set<u64>` of packed BodyID pairs) under SpinLock, populated from both `OnContactAdded` AND `OnContactPersisted` (so runtime `Body::SetIsSensor` flips emit matching Enter/Exit), looked up + cleared in `OnContactRemoved`.

### Event surface

```cpp
enum class PhysicsEventType : u8 { ContactAdded, ContactRemoved, TriggerEnter, TriggerExit };
struct PhysicsEvent { type, _pad, entityA, entityB, worldPoint, worldNormal, penetrationDepth };  // 40 bytes; only ContactAdded carries manifold data
```

Listener writes to `MPMCQueue<PhysicsEvent, 4096>`. Gameplay drains via `PhysicsSystem::DrainEvents(std::span<PhysicsEvent>)` once per frame. Overflow drops the event and bumps an atomic counter (warning logged once per frame in `DrainEvents`).

### `OnContactRemoved` constraint

Jolt forbids body access in `OnContactRemoved` (the body may already be destroyed). Resolution: `m_EntityByBodyIndex` is a `vector<entt::entity>(kMaxBodies)` reverse table, indexed by `BodyID.GetIndex()`. Populated at `TryCreateBody` alongside `SetUserData`; cleared at body destroy. Listener carries a `std::span<entt::entity>` view; lock-free reads (table only mutates outside Step).

### Pair key

`u64 = (max(GetIndexAndSequenceNumber(a, b)) << 32) | min(...)`. Sorted ascending so the key is order-independent. The 8-bit sequence number in `BodyID` prevents slot-reuse collisions at realistic churn rates.

---

## Queries

`PhysicsSystem::Raycast` + `OverlapBox` / `OverlapSphere` / `OverlapCapsule` in `luth/source/luth/scene/systems/PhysicsSystem.h`. All routed through `JPH::NarrowPhaseQuery`.

| API | Result | Filter |
|---|---|---|
| `Raycast(origin, dir, maxDist, layerMask, RaycastHit&) → bool` | Out hit: entity, bodyId, fraction, distance, point, normal | `u32` layerMask |
| `OverlapBox(center, halfExtents, rot, layerMask, std::span<OverlapHit>) → u32` | Count written (clamped to span size) | u32 layerMask |
| `OverlapSphere(center, radius, …)` / `OverlapCapsule(center, radius, halfHeight, rot, …)` | Same | Same |

**Re-entry guard.** Every query asserts `!m_StepInFlight.load(acquire)` first. Calling from inside a contact callback would deadlock on body locks. World normals for raycast hits computed post-call via `BodyLockRead` + `Body::GetWorldSpaceSurfaceNormal` (Jolt's `RayCastResult` lacks normal data).

---

## Debug rendering

`DrawDebugBodies`, reached through `PhysicsSystem::DrawDebug`, which `SimulationOrder::Run` calls last (after the post-simulation TransformSystem pass and the camera update) in every mode; `Advance` never draws. Bodies out of the world (inactive entities) are skipped. Walks the EnTT `(Collider, WorldTransform, RigidBody, PhysicsBodyRuntime)` view + separate `(CharacterController, …, CharacterControllerRuntime)` view. Emits wire primitives via `Luth::DebugDraw`:

- Sphere: 3 orthogonal great circles (Unity-style, ~30× cheaper than Jolt's tessellated `DebugRendererSimple` path).
- Box: 12 edges from local ±halfExtents.
- Capsule: 2 equator circles + 4 axial seams + 4 hemisphere arcs.
- Character capsule: same as Capsule, color reflects `GroundState` (green/yellow/red/grey).

Three independent passes (Shapes / AABBs / CoM), each with Selected/All scopes. Color modes (`PhysicsDebugColorMode` in `EditorHooks.h`): `Uniform`, `ByMotionType`, `BySleepState` (mirrors Jolt's `EShapeColor::SleepColor` — static grey, kinematic green, dynamic-active yellow, sleeping red). Sensor bodies render at half alpha. Skipped entirely when no editor hook is registered (runtime build).

---

## Job system integration

`luth/source/luth/physics/LuthJobSystemForJolt.{h,cpp}` implements `JPH::JobSystem` directly (NOT `JobSystemWithBarrier` — its semaphore would block worker fibers on a kernel wait and bypass V5 entirely).

| Jolt concept | Luth mapping |
|---|---|
| `Job::Execute()` | Trampoline runs via `Luth::JobSystem::Execute(TrampolineFn, job, /*counter*/nullptr, "JoltJob", High)`. Trampoline calls `Job::Execute()`, which marks the job done and calls the barrier's `OnJobFinished`, then releases the ref taken at queue time. |
| `Barrier::WaitForJobs` | `Luth::JobSystem::WaitForCounter(&barrier->Counter, 0)`: Jolt jobs sit on the global High queue, which inline help never touches, so the fiber parks and the OS thread runs other work. |
| `Barrier::AddJob` | Increments `LuthBarrier::Counter` (an `AtomicCounter`) before `SetBarrier(this)` (increment-after-set was a race); rolls the increment back if the job already finished. |
| Stuck-wait watchdog | A dedicated `std::thread` polls every 250 ms and logs barriers waiting over 1 s, naming their pending jobs (once per stuck period). |

`m_JobAdapter` constructed with `kAdapterMaxJobs = 2048`, `kAdapterMaxBarriers = 8`.

---

## Editor integration

### Authoring

`Inspector` drawers in `luthien/source/luthien/inspectors/component_drawers/` (`ColliderDrawer.cpp`, `RigidBodyDrawer.cpp`, `CharacterControllerDrawer.cpp`) are generated from the component registry (`RegisterReflectedDrawer<T>`). Each committed edit is a `ComponentEditCommand` on `CommandHistory`; live drags and committed edits call the registry's `patch`, which fires `on_update` and queues a rebuild. The editor control channel's `property_set` patches the same way.

CharacterController drawer's `OnAdd` issues a `CompoundCommand`: if the entity lacks a Collider, add a default `Collider{ Capsule, r=0.4, hh=0.9 }` **first**, then the CharacterController (order matters — EnTT fires `on_construct` synchronously; CC-first would log a non-capsule warning before the Collider arrives).

### Viewport state

`Luth::EditorHooks` (`luth/source/luth/core/EditorHooks.h`) carries 10 physics-debug fields on `EditorViewportState` (color mode, shape/AABB/CoM toggles per Selected/All, alpha-unselected, segment count). Implemented in `Luthien` editor; engine reads via `EditorHooks::Get()->GetViewportState(out)`. Runtime build (no editor hook) gets defaults and skips debug-draw entirely.

### Play-mode gating

PhysicsSystem reads no editor state: App sets a `SimulationMode` before the game stage (`SimulationOrder::ResolveMode`). Stopped (Editing, Paused without a step, frame debugger Frozen) returns after drains and activation: bodies exist and can be debug-drawn, nothing steps, authored Transforms are not touched, and the blend it stopped on keeps being presented (no jump on pause or resume; frozen frames match the captured one). Step runs exactly one fixed step and shows its result. The accumulator only grows on Running frames, so a resumed Play does not catch up on paused wall time.

---

## `PlayerControllerSystem` (stub)

`luth/source/luth/scene/systems/PlayerControllerSystem.{h,cpp}` — placeholder until scripting lands. Walks all `(CharacterController, WorldTransform)`, polls raw GLFW keycodes (W=87/A=65/S=83/D=68/Space=32) via `Input::IsKeyPressed`, extracts forward/right from `world.Matrix` columns (`-Vec3(world.Matrix[2])` / `Vec3(world.Matrix[0])`), projects to ground plane + normalizes, multiplies by `cc.moveSpeed`, calls `cc.SetDesiredVelocity()`. Space + `IsGrounded()` → `cc.Jump()`.

Runs in `SimulationOrder::Run` between the full `TransformSystem` pass and physics, only when `runGameSystems` is set, so Editing mode stays inert. Inactive characters (`ActiveInHierarchy` false) get no input. Deletes when scripts can call `SetDesiredVelocity` directly.

---

## Cornerstone alignment

| Cornerstone | Compliance |
|---|---|
| **No `std::mutex` on hot paths** | `LuthContactListener` trigger cache + `m_DirtyAssetsScratch` use `Luth::SpinLock` (V1, sub-µs hold time). Documented deviation: `LuthJobSystemForJolt` takes `std::mutex` `m_PendingMutex` on every `AddJob` / `AddJobs` / `OnJobFinished` during each step, `m_NameMapMutex` on `CreateJob` / `FreeJob` and `m_BarriersMutex` on barrier create/destroy (watchdog bookkeeping; short holds, no yield inside). See memory.md "Sanctioned `std::mutex`". |
| **No `thread_local`** | None introduced. JobContext provides FLS where needed. |
| **No `new`/`delete` in gameplay/render** | `new JPH::CharacterVirtual(...)` routes through Jolt's `JPH_OVERRIDE_NEW_DELETE` allocator hook (documented exception). All other JPH objects are Jolt-internal allocations. |
| **No legacy Vulkan** | Debug-draw composes with the rendering subsystem's `DebugDrawSubsystem` (Dynamic Rendering pass). |
| **Editor decoupling** | `Luth.lib` has zero `luthien/...` includes. Editor reaches physics state through `Luth::EditorHooks`. |
| **Composition over duplication** | Character path mirrors body path verbatim — `m_CharacterMap` ↔ `m_BodyMap`, `TryCreateCharacter` ↔ `TryCreateBody`, `ApplyCharacterTuning` ↔ `ApplyRigidBodyTuning`. No new lifecycle mechanism introduced. |

---

## See also

- `arch/scene-ecs.md` — component/system update order
- `arch/fiber-system.md` — V1-V6 hazards, `WaitForCounter`, `AtomicCounter`
- `arch/memory.md` — `TaggedPageAllocator` (V6 wiring), debug-draw GPU lifetime
- `arch/frame-pipeline.md` — Game/Render stage isolation, GameStageFn dispatch
- `arch/editor.md` — `IEditorHooks::GetViewportState`, `PlayState`
