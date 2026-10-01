# Scene & ECS — Architecture Details

## Overview

EnTT-based ECS with explicit two-way hierarchy, level-based parallel transform propagation, and JSON scene serialization.

## Scene

Owns the `entt::registry` and manages entity lifecycle.

**Key fields:**
- `m_Registry` — EnTT entity/component storage
- `m_RootEntities` — flat vector of parentless entities
- `m_HierarchyVersion` — incremented on structural changes (add/remove/reparent)
- `m_HeldAssets` — `map<UUID, shared_ptr<Asset>>` — prevents GC eviction of in-use assets

**Key methods:**
- `CreateEntity(name)` — auto-adds ID, Tag, Transform, WorldTransform; adds to roots
- `DestroyEntity(entity)` — recursive children-first destruction; updates parent's Children list
- `Clear()` — entity-by-entity destruction (not `registry.clear()`) to preserve EnTT bucket structures
- `DuplicateEntity()`: registry snapshot of the subtree reloaded under fresh UUIDs (see Entity snapshots)
- `ReorderEntity()` — drag-drop reordering with reparenting
- `HoldAsset(uuid, asset)` — keeps asset alive; transitively holds Material's texture dependencies

## Entity

Lightweight handle wrapper: `entt::entity` handle + `Scene*` back-reference. Copyable, not owned.

**Component API:** `AddComponent<T>()`, `GetComponent<T>()`, `HasComponent<T>()`, `RemoveComponent<T>()`

**Hierarchy API:** `SetParent()`, `GetParent()`, `GetChildren()`, `IsDescendantOf()`, `IsAncestorOf()`
- Prevents self-parenting and cycles via `IsDescendantOf()` check

## Components (all in `Luth::Component` namespace)

### Core
| Component | Fields |
|-----------|--------|
| **ID** | `UUID m_ID` |
| **Tag** | `string m_Tag` |
| **Parent** | `Entity m_Parent` |
| **Children** | `vector<Entity> m_Children` |

### Transform
| Component | Fields |
|-----------|--------|
| **Transform** | `Position`, `Rotation` (Euler degrees), `Scale`, `LocalMatrix`, `IsDirty` |
| **WorldTransform** | `Matrix` (computed: ParentWorld × LocalMatrix) |

### Rendering
| Component | Fields |
|-----------|--------|
| **MeshRenderer** | `ModelUUID`, `MeshIndex`, `MaterialUUID`, `isSkinned` |
| **DirectionalLight** | `Color`, `Intensity`, `CastShadows`, RT epsilons, `VolumetricScattering` |
| **PointLight** | `Color`, `Intensity`, `Range` |

### Other
| Component | Fields |
|-----------|--------|
| **Camera** | `ProjectionType` (Perspective/Ortho), `FOV`, `Near/Far`, `AspectRatio`, `ViewMatrix`, `ProjectionMatrix`, `IsDirty` |
| **Animation** | `ModelUUID`, `AnimationIndex` |

### Physics
| Component | Fields |
|-----------|--------|
| **Collider** | `type` (Box/Sphere/Capsule/ConvexHullRef/MeshRef tagged union), `localOffset`, `localRotation` |
| **RigidBody** | `motion` (Static/Kinematic/Dynamic), `motionQuality`, `layer`, `isSensor`, `mass`, `linearVelocity`, `angularVelocity`, `gravityFactor`, `linearDamping`, `angularDamping`, `materialUUID` |
| **CharacterController** | `maxSlopeAngleDeg`, `mass`, `maxStrength`, `characterPadding`, `predictiveContactDistance`, `penetrationRecoverySpeed`, `layer`, `gravityFactor`, `moveSpeed`, `jumpSpeed`; per-frame `desiredVelocity`/`jumpQueued`; read-back `groundState`/`currentVelocity` |
| **PhysicsBodyRuntime** (runtime-only) | `bodyId` (opaque), `shapeFingerprint` — managed by PhysicsSystem |
| **CharacterControllerRuntime** (runtime-only) | `character` (`JPH::CharacterVirtual*` observer), `fingerprint` — managed by PhysicsSystem |

Detailed coverage in `arch/physics.md`. RigidBody and CharacterController are mutually exclusive on the same entity.

## Systems

Static `SystemRegistry` class (renamed from `Systems` in arch-cleanup v1.6.0) holds a `vector<unique_ptr<ISystem>>`. Per-system dispatch via `SystemRegistry::Update<T>()` (called explicitly from `App::Run` for each registered system).

**Update order (game stage, `SimulationOrder::Run`):** TransformSystem full pass → (gated by `m_RunGameSystems`) PlayerControllerSystem → PhysicsSystem (always; steps per `SimulationMode`) → (gated) AnimationSystem → `TransformSystem::PropagateDirty` → (gated) `AnimationSystem::ResolveAttachments` → `PropagateDirty` again when an attachment moved → physics debug draw → `CaptureSnapshot`. Render stage: CameraSystem → LightingSystem → RenderingSystem → PickingSystem. (Camera state feeds RenderingSystem from App via `CameraParams`; `LightingSystem` is registered for lookup but its `Update` is a no-op: `RenderingSystem::Update` drives it inline via `UpdateFor`.)

**Who writes what.** Simulating systems write `Transform` (simulation or authored state) or a `PresentationPose` (the world matrix to show this frame: physics' blend of its last two fixed steps, a bone attachment's exact bone matrix); TransformSystem alone writes `WorldTransform`, and uses a `PresentationPose` only in the frame it was written (`Frame == Time::GetFrameCount()`). Nothing that reads `Transform` as an input (kinematic targets, body rebuilds, gameplay) ever sees a blended pose.

**Simulation state.** App derives one `SimulationMode` per frame (`SimulationOrder::ResolveMode`): Running when Playing or with no editor, Step for a step request while Paused (one fixed physics step), Stopped otherwise and whenever the frame debugger is Frozen (which also clears `m_RunGameSystems`). Inactive entities (Disabled, or under a Disabled ancestor) leave the Jolt world, their characters take no input and are not simulated, and AnimationSystem neither advances nor evaluates them (their bone block is kept).

### TransformSystem — Parallel Level-Based Hierarchy
1. If hierarchy version changed, rebuild level arrays via BFS from roots (a dirty pass then runs as a full one: a reparent leaves both entities clean)
2. Process levels sequentially (level 0 first, then 1, etc.)
3. Within each level, dispatch parallel jobs (group size 64)
4. Each job: recompute `LocalMatrix` if dirty → `WorldTransform = ParentWorld × Local`, or this frame's `PresentationPose`; stamp `WorldTransform::PassStamp`
5. Parents are guaranteed finalized before children (serial level ordering)
6. `PropagateDirty` walks the same levels but recomputes only entities whose `Transform` is dirty or whose parent it recomputed in the same pass (parent stamp == pass), so simulated poses reach their subtrees in the frame they were produced. `Entity::SetActive` marks the Transform dirty so `ActiveInHierarchy` follows.

### PlayerControllerSystem (stub since v2.10.3)

Placeholder until a scripting layer lands. Walks `(CharacterController, WorldTransform)` views; extracts forward/right from world-matrix columns; polls raw GLFW keycodes (`Input::IsKeyPressed`) for WASD/Space; calls `cc.SetDesiredVelocity()` + `cc.Jump()`. Gated by `App::m_RunGameSystems` so Editing mode stays inert. Deletes when scripts can call `SetDesiredVelocity` directly.

### PhysicsSystem (since v2.10.0)

Drives `JPH::PhysicsSystem` for the active scene. EnTT signal-driven body + character lifecycle (`(Collider, RigidBody)` pairs → bodies; `(Collider Type::Capsule, CharacterController)` pairs → characters), deferred build/destroy queues, fingerprint fast-path, fixed-dt accumulator with interpolated presentation, query re-entry guard. Runs unconditionally (drains and activation stay live in Editing) and steps per the `SimulationMode` App sets. Detailed coverage in `arch/physics.md`.

### CameraSystem
The engine's camera-to-view step. `CameraSystem::ResolveView(registry, out, aspectOverride)` turns the scene's active camera (the first `Camera` whose entity is active in the hierarchy) into `CameraParams` (view = inverse(world), Y-up projection; the view pipeline applies the Vulkan flip once for every view). It is the primary view's source when no editor supplies one (App, runtime), and the editor's Game panel and the capture harness resolve through it, so they agree. `Update` runs at the end of the game stage's simulation sequence and refreshes every `Camera`'s cached `ViewMatrix`/`ProjectionMatrix` for gameplay code; rendering never reads them.

### RenderingSystem (ECS-glue layer since arch-renderer-split v1.7.0; slimmed further in rendering-system-slim v2.6.0)
- ~200 LOC; narrow ECS→DrawList dispatcher. Graph assembly + graphics resources live on `RenderPipeline` in `renderer/`.
- Owns per-frame scene inputs: `FrameTargets`, `CameraParams`, `DrawList`, `FrameDebugger`, editor toggles.
- Calls `LightingSystem::UpdateFor` then `RenderPipeline::Execute` each frame.

### LightingSystem (since rendering-system-slim v2.6.0)
- Owns `LightGatherer` (ECS → the light buffer), the emissive and fog-volume gatherers.
- `UpdateFor(snapshot, ...)` is invoked from `RenderingSystem::Update` (its `ISystem::Update` is a no-op); `RenderingSystem` then hands the outputs to `RenderPipeline::UploadLightUBO` + `UpdateGlobalUniforms`.

### PickingSystem (since rendering-system-slim v2.6.0)
- Owns the single-pixel Vulkan readback from the `EntityID` target + the `RequestPick`/`HasResult`/`ConsumeResult` state.
- Registered last in the update order so the `EntityID` target has valid contents when it reads.
- Editor panels reach it via `SystemRegistry::GetSystem<PickingSystem>()`.

- Detailed rendering architecture in `arch/rendering-pipeline.md`.

## Component Registry (`scene/reflection/`)

Every component is described once, at runtime, and everything that walks components reads that description:
scene files, entity snapshots (undo, duplicate, model instantiate, play mode), the inspector, copy/paste,
LuthShot `--set` and the editor control channel.

- **`Reflection.h`:** `FieldInfo` (JSON key, label, `FieldType`, flags, range, enum names, asset type,
  `visibleIf`, load default, `onSet`) and `TypeInfo` (ordered fields + `Save`/`Load`/`Snapshot`). Fields are
  declared with `TypeBuilder<C>::Field<&C::member>("key", "Label")`, which deduces the type and builds typed
  get/set through a per-type JSON `Codec`; `Property<T>(key, getter, setter)` covers members with no stable
  pointer (anonymous-struct union members, split UUIDs); `Custom` takes raw JSON (animation layers).
- **Flags:** `Serialize`, `Edit`, `ReadOnly`, `Color` (scene-linear Vec3), `Euler` (quat edited in degrees),
  `EnumString` (stored by name), `OmitInvalid`, `Union` (`visibleIf` also gates serialization: inactive
  union members are neither written nor read), `Runtime` (read-back state, never serialized).
- **`ComponentRegistry`:** one `ComponentInfo` per component (type name, JSON key, label, type-erased
  `has/get/emplace/remove/patch`, `emplaceFromJson`, `postLoad` legacy migration). Registration order is load
  order: a union's tag before its members, Animation before AnimationController, Collider before the bodies.
  Built on first use (function-local static) and immutable, so any thread reads it without a lock.
- **Load** builds a default `T`, applies the record and then `emplace_or_replace`s it, so EnTT `on_construct`
  listeners (PhysicsSystem) always see loaded values. A missing key keeps the struct default, or an explicit
  `LoadDefault` where the historical loader used a different fallback (unmigrated light intensity 1.0,
  `playing` false).
- **`patch`** sets `IsDirty` when the component has one and fires `registry.patch<T>` (physics rebuilds).
- **`ComponentRegistry::Apply`** writes a partial JSON object onto a live component (editor undo, paste,
  tools); **`PropertyAccess`** resolves `<entity>:<Component>.<field.path>` and `scene:environment.<path>`.
- Not registered: `ID`, `Tag`, `Parent`, `Children`, `WorldTransform` (entity header / derived) and the
  physics runtime components. `Bone` and `Disabled` are registered as header tags (`bone`, `active` keys).

Adding a component: declare it in `ComponentRegistry.cpp::BuildRegistry`. Serialization, snapshots, duplicate,
copy/paste and `--set` follow; add an inspector entry (`RegisterReflectedDrawer<T>()` or a custom drawer).

## Scene Serialization (JSON `.luth` format)

**Save:** Depth-first traversal (parents before children). Each record is the entity header (`uuid`, `tag`,
`active`, `bone`, `parent`) plus one object per registered component under its JSON key; the scene's
`environment` block is `EnvironmentType()`. nlohmann's default object sorts keys, so output is independent of
registration order. Goldens in `tests/scene/golden` hold the format byte-stable.

**Load:** Two-pass: (1) create all entities with components (entity references deferred), (2) reconstruct the
hierarchy from stored parent UUIDs and write the deferred references (BoneAttachment targets).

**Entity snapshots:** `SerializeEntitySubtree` is the same record format for one subtree, plus trailing
`{"inbound": ...}` records for references from outside the subtree into it, so restoring a deleted skeleton
re-points the props attached to it. `Scene::DuplicateEntity` serializes the subtree, gives every record a fresh
UUID (remapping parents and in-subtree references) and loads it, so runtime state is never copied.

**Hierarchy preservation:** DFS order ensures parent exists in UUID lookup map before child references it.
