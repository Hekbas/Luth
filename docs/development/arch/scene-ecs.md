# Scene & ECS: Architecture Details

## Overview

EnTT-based ECS with explicit two-way hierarchy, level-based parallel transform propagation, and JSON scene serialization.

## Scene

Owns the `entt::registry` and manages entity lifecycle.

**Key fields:**
- `m_Registry`: EnTT entity/component storage
- `m_RootEntities`: flat vector of parentless entities
- `m_HierarchyVersion`: incremented on structural changes (add/remove/reparent)
- `m_Environment`: scene-owned sky, exposure and height fog (`SceneEnvironment`, see Scene environment)
- `m_ContentEpoch`: bumps when the entity set is replaced wholesale (load, new, Play stop)
- `m_HistoryResetEpoch`: bumped by `RequestHistoryReset()` for a gameplay camera cut. Both epochs ride the
  RenderSnapshot so render history resets with the frame that shows the new content
- `m_HeldAssets`: `unordered_map<UUID, shared_ptr<Asset>>`, prevents GC eviction of in-use assets

**Key methods:**
- `CreateEntity(name)`: auto-adds ID, Tag, Transform, WorldTransform; adds to roots
- `DestroyEntity(entity)`: recursive children-first destruction; updates parent's Children list
- `Clear()`: releases held assets, destroys entity-by-entity (not `registry.clear()`, which can zero EnTT bucket
  counts), bumps the content and hierarchy versions, resets the environment. `ClearPreservingAssets()` does the same
  but keeps held assets and the environment (Play-mode Stop restore)
- `DuplicateEntity()`: registry snapshot of the subtree reloaded under fresh UUIDs (see Entity snapshots)
- `InstantiateModel(model, parent)`: builds an entity tree from a loaded Model (see Model instancing and reload)
- `FindEntityByUUID(uuid)`: O(n) lookup (undo/redo, subtree restore)
- `ReorderEntity()`: drag-drop reordering with reparenting
- `HoldAsset(uuid, asset)`: pins against Trim (a Material also pins its resident textures). Called each game frame by
  `CaptureSnapshot` for renderer models and materials and by PhysicsSystem for collider models and physics materials;
  released only by `ReleaseAsset`, `ReleaseAllAssets` or `Clear`
- `RequestHistoryReset()`: camera cut (see `m_HistoryResetEpoch`)

## Entity

Lightweight handle wrapper: `entt::entity` handle + `Scene*` back-reference. Copyable, not owned.

**Component API:** `AddComponent<T>()`, `AddOrReplaceComponent<T>()`, `GetComponent<T>()`, `HasComponent<T>()`,
`RemoveComponent<T>()`, `CopyComponentIfExists<T>(dest)`

**Hierarchy API:** `SetParent()`, `RemoveParent()`, `HasParent()`, `GetParent()`, `GetChildren()`, `GetRoot()`,
`IsDescendantOf()`, `IsAncestorOf()`
- Prevents self-parenting and cycles via `IsDescendantOf()` check

**Activation:** `SetActive(false)` adds the `Disabled` tag and dirties the Transform; `IsActive()` reads the tag;
`WorldTransform::ActiveInHierarchy` is recomputed during propagation (see Activation).

## Components (all in `Luth::Component` namespace)

### Core
| Component | Fields |
|-----------|--------|
| **ID** | `UUID Value` |
| **Tag** | `string Value` |
| **Parent** | `Entity Value` |
| **Children** | `vector<Entity> Value` |
| **Disabled** | empty tag: entity inactive |
| **Bone** | empty tag: skeleton-joint entity (made by `InstantiateModel`) |

### Transform
| Component | Fields |
|-----------|--------|
| **Transform** | `Position`, `Rotation` (Euler degrees), `Scale`, `LocalMatrix`, `IsDirty` |
| **WorldTransform** | `Matrix` (computed: ParentWorld × LocalMatrix), `ActiveInHierarchy`, `PassStamp` (runtime) |
| **PresentationPose** (runtime) | `World`, `Frame`: the matrix to show this frame in place of the TRS |

### Rendering
| Component | Fields |
|-----------|--------|
| **MeshRenderer** | `ModelUUID`, `MeshIndex`, `MaterialUUID`, `isSkinned` |
| **DirectionalLight** | `Color`, `Intensity` (lux), `CastShadows`, `RtOriginEpsilon`, `RtNormalEpsilon`, `VolumetricScattering` |
| **PointLight** | `Color`, `Intensity` (cd), `Range`, `Radius` (sphere light), `CastShadows`, `VolumetricScattering` |
| **SpotLight** | `Color`, `Intensity` (cd), `Range`, `InnerConeAngleDeg`, `OuterConeAngleDeg`, `Radius`, `CastShadows`, `VolumetricScattering` |
| **AreaLight** | `shape` (Rect/Disk), `Color`, `Intensity` (nits), `Width`, `Height`, `Radius`, `Range`, `CastShadows`, `VolumetricScattering` |
| **FogVolume** | `type` (Box/Sphere), `localOffset`, `localRotation`, `halfExtents` / `radius` (union), `color`, `density`, `falloffStart`, `falloffEnd`, `affectsAmbient` |
| **Wind** | `enabled`, `strengthMultiplier`, `gustMultiplier`, `detailMultiplier`, `phaseOffset`, direction override: per-entity response to the global wind field |

### Other
| Component | Fields |
|-----------|--------|
| **Camera** | `Projection` (Perspective/Orthographic), `VerticalFOV`, `NearClip`, `FarClip`, `OrthographicSize/Near/Far`, `AspectRatio`, cached `ViewMatrix`/`ProjectionMatrix` (gameplay only; rendering never reads them), `IsDirty` |
| **Animation** | `ModelUUID`, `ClipUUID`, `CurrentTime`, `Speed`, `Playing`, `LoopMode`; runtime bone-block offset, `GlobalBoneTransforms`, `AssetHandle` model/clip refs, animated bounds |
| **AnimationController** | `Layers`, `ActiveTransition`, `CurrentClipUUID`, `ApplyRootMotion`, `DefaultTransitionDuration`, `RootMotionDelta` (runtime) |
| **BoneAttachment** | `TargetEntity` (serialized as `targetUUID`), `BoneName`, `BoneIndex` (runtime), `LocalOffset`, `LocalRotation` |

Animation components are covered in `arch/animation-system.md`.

### Physics
| Component | Fields |
|-----------|--------|
| **Collider** | `type` (Box/Sphere/Capsule/ConvexHullRef/MeshRef tagged union), `localOffset`, `localRotation` |
| **RigidBody** | `motion` (Static/Kinematic/Dynamic), `motionQuality`, `layer`, `isSensor`, `mass`, `linearVelocity`, `angularVelocity`, `gravityFactor`, `linearDamping`, `angularDamping`, `materialUUID`, `startActive` |
| **CharacterController** | `maxSlopeAngleDeg`, `mass`, `maxStrength`, `characterPadding`, `predictiveContactDistance`, `penetrationRecoverySpeed`, `layer`, `gravityFactor`, `moveSpeed`, `jumpSpeed`; per-frame `desiredVelocity`/`jumpQueued`; read-back `groundState`/`currentVelocity` |
| **PhysicsBodyRuntime** (runtime-only) | `bodyId` (opaque), `shapeFingerprint`, plus the last two fixed-step poses (`prev*`/`curr*`, `posesValid`) for interpolated presentation and `inWorld` (removed from Jolt while inactive); managed by PhysicsSystem |
| **CharacterControllerRuntime** (runtime-only) | `character` (`JPH::CharacterVirtual*` observer), `fingerprint`, `prevPosition`/`currPosition`, `posesValid`; managed by PhysicsSystem |

Detailed coverage in `arch/physics.md`. RigidBody and CharacterController are mutually exclusive on the same entity.

## Scene environment (`scene/SceneEnvironment.h`)

Scene-owned lighting environment; units per `renderer/PhotometricUnits.h`.

- **`sky`**: `hdri` (UUID of an Environment `.hdr` asset; invalid = engine default), `intensity` (nits per HDRI texel
  unit), `rotationDeg` (yaw about +Y), `sunThreshold` (sun extraction; 0 keeps the HDRI as is).
- **`exposure`**: `mode` Manual (default, not written to the file) or Auto; `ev100`, the manual camera exposure and the
  value an Auto view starts from; Auto only: `minEV100`, `maxEV100`, `lowPercent`, `highPercent`, `speedUp`, `speedDown`,
  `bias`, each written to the file only where it differs from the default. See rendering-pipeline.md "Auto exposure".
- **`fog`**: height fog (`enabled`, `extinction`, `baseHeight`, `falloff`, `height`, `albedo`, `anisotropy`), rendered
  by the froxel fog and the path tracer alike.
- Reflected through `Reflect::EnvironmentType()` (dotted keys); addressable as `scene:environment.<path>`.
- Saved in the scene file root; reset by `Clear()`.
- Copied into the RenderSnapshot each game frame; the render stage never reads the Scene.

## Scene to render boundary (RenderSnapshot)

- `CaptureSnapshot(scene, LogicMemory, out)` runs at the end of the game stage, after every ECS mutation of the frame.
  It walks the registry into spans in the frame's linear allocator: meshes, point / spot / area lights, fog volumes,
  plus the directional light, the environment and the baked sky's sun. Inactive entities are skipped.
- Each mesh row captures its material slot, graph shader and the model's `Asset::Generation`; `ResolveRowModel` skips
  rows captured against a replaced model (see arch/asset-pipeline.md live reload). A skinned row takes its bone offset
  and cull sphere from the Animation on the entity or its direct parent.
- `sceneEpoch` / `historyResetEpoch` carry `GetContentEpoch()` and `GetHistoryResetEpoch()`, so render history resets
  with the frame that shows new content (see arch/rendering-pipeline.md).
- The capture also re-pins renderer models and materials (`HoldAsset`), registers materials with the renderer and
  flushes `MaterialSystem` and `BoneMatrixBuffer` on the game stage.
- Threading rule: scene mutations happen on the main thread or in the game stage; the render stage reads only the
  snapshot.

## Simulation order and modes (`scene/systems/SimulationOrder`)

`SimulationOrder::Run` is the game stage's simulation sequence, shared by App and the tests so both exercise one order:

1. TransformSystem full pass
2. (gated) PlayerControllerSystem
3. PhysicsSystem `Advance` (always; steps per `SimulationMode`)
4. (gated) AnimationSystem `Update`
5. `TransformSystem::PropagateDirty`
6. (gated) up to 4 rounds of `AnimationSystem::ResolveAttachments` + `PropagateDirty`: an attachment riding another
   attachment settles one link per round
7. `CameraSystem::Update`
8. Physics debug draw

App then runs the editor gizmos (`Gizmos::Draw`) and `CaptureSnapshot`. The render stage runs only
`RenderingSystem::Update` (which drives `LightingSystem::UpdateFor` inline). `PickingSystem::Update` runs on the main
thread after the render stage's RenderReady.

**Gameplay gate.** `m_RunGameSystems` (player, animation, attachments) is true with no editor, while Playing, for a
Paused step, and in Editing when the viewport's animation preview is on; it is cleared while the frame debugger is
Frozen. Physics always runs, so lifecycle and activation stay live in Editing.

**Simulation state.** App derives one `SimulationMode` per frame (`SimulationOrder::ResolveMode(haveEditor, playState,
stepRequested, frozen)`): Running when Playing or with no editor, Step for a step request while Paused (one fixed
physics step), Stopped otherwise and whenever the frame debugger is Frozen. Physics receives it through
`SetSimulationMode`.

**Who writes what.** Simulating systems write `Transform` (simulation or authored state) or a `PresentationPose` (the
world matrix to show this frame: physics' blend of its last two fixed steps, a bone attachment's exact bone matrix);
TransformSystem alone writes `WorldTransform`, and uses a `PresentationPose` only in the frame it was written
(`Frame == Time::GetFrameCount()`). Nothing that reads `Transform` as an input (kinematic targets, body rebuilds,
gameplay) ever sees a blended pose.

## Activation and inactive entities

- `Entity::SetActive(false)` adds the `Disabled` tag and dirties the Transform, so the next propagation recomputes
  `WorldTransform::ActiveInHierarchy` (false when the entity or any ancestor is Disabled).
- Physics removes inactive bodies from the Jolt world (`inWorld`); inactive characters take no input and are not
  simulated.
- AnimationSystem keeps an inactive entity's bone block but neither advances nor evaluates it; attachments on inactive
  entities are not resolved.
- `CameraSystem::ResolveView` takes the first `Camera` active in the hierarchy; `CaptureSnapshot` skips inactive
  meshes, lights and fog volumes.

## Systems

Static `SystemRegistry` owns a `vector<unique_ptr<ISystem>>` plus the active `Scene*`. Systems are looked up with
`GetSystem<T>()` and driven from three places: the game stage (`SimulationOrder::Run`), the render stage
(`Update<RenderingSystem>`) and the main thread after RenderReady (`Update<PickingSystem>`). Registration order has no
scheduling meaning.

### TransformSystem: Parallel Level-Based Hierarchy
1. If hierarchy version changed, rebuild level arrays via BFS from roots (a dirty pass then runs as a full one: a reparent leaves both entities clean)
2. Process levels sequentially (level 0 first, then 1, etc.)
3. Within each level, dispatch parallel jobs (group size 64)
4. Each job: recompute `LocalMatrix` if dirty → `WorldTransform = ParentWorld × Local`, or this frame's `PresentationPose`; stamp `WorldTransform::PassStamp`
5. Parents are guaranteed finalized before children (serial level ordering)
6. `PropagateDirty` walks the same levels but recomputes only entities whose `Transform` is dirty or whose parent it recomputed in the same pass (parent stamp == pass), so simulated poses reach their subtrees in the frame they were produced. `Entity::SetActive` marks the Transform dirty so `ActiveInHierarchy` follows.

### PlayerControllerSystem (stub)

Placeholder until a scripting layer lands. Walks `(CharacterController, WorldTransform)` views, skipping inactive characters; extracts forward/right from world-matrix columns; polls raw GLFW keycodes (`Input::IsKeyPressed`) for WASD/Space; calls `cc.SetDesiredVelocity()` + `cc.Jump()`. Gated by `App::m_RunGameSystems` so Editing mode stays inert. Deletes when scripts can call `SetDesiredVelocity` directly.

### PhysicsSystem

Drives `JPH::PhysicsSystem` for the active scene. EnTT signal-driven body + character lifecycle (`(Collider, RigidBody)` pairs → bodies; `(Collider Type::Capsule, CharacterController)` pairs → characters), deferred build/destroy queues, fingerprint fast-path, fixed-dt accumulator with interpolated presentation, query re-entry guard. Runs unconditionally (drains and activation stay live in Editing) and steps per the `SimulationMode` App sets. Detailed coverage in `arch/physics.md`.

### AnimationSystem

Game-stage `Update` (gated by `m_RunGameSystems`) advances playback and evaluates clips through the Animation
component's `AssetHandle` model / clip refs, uploads skin matrices, and applies root motion to `Transform`. The static
`ResolveAttachments(scene, &chained)` writes BoneAttachment poses and is callable without the system instance. Full
coverage in `arch/animation-system.md`.

### CameraSystem
The engine's camera-to-view step. `CameraSystem::ResolveView(registry, out, aspectOverride)` turns the scene's active camera (the first `Camera` whose entity is active in the hierarchy) into `CameraParams` (view = inverse(world), Y-up projection; the view pipeline applies the Vulkan flip once for every view). It is the primary view's source when no editor supplies one (App, runtime), and the editor's Game panel and the capture harness resolve through it, so they agree. `Update` runs at the end of the game stage's simulation sequence and refreshes every `Camera`'s cached `ViewMatrix`/`ProjectionMatrix` for gameplay code; rendering never reads them.

### RenderingSystem
- Narrow snapshot-to-`RenderPipeline` dispatcher: it reads the RenderSnapshot, never the registry. Graph assembly and
  graphics resources live on `RenderPipeline` in `renderer/`.
- Owns per-frame scene inputs: `FrameTargets`, `CameraParams`, `DrawList`, `FrameDebugger`, editor toggles.
- Per frame: shader-reload poll (`ShaderWatcher`), frame-debugger Frozen short-circuit (`ExecuteMinimal`), draw list
  and cull batches, one light gather, then `RecordView` for every queued view (editor Game panel, captures) and the
  scene view, each submitting its own command buffers.

### LightingSystem
- Owns `LightGatherer` (snapshot lights → the light buffer), the emissive and fog-volume gatherers.
- `UpdateFor(snapshot, ...)` runs once per frame from `RenderingSystem::Update` (its `ISystem::Update` is a no-op): a
  view-independent gather of analytic lights, emissive triangles and fog volumes. The LightSSBO upload and Set 3
  writes happen per view while the graph is built.

### PickingSystem
- Owns the single-pixel Vulkan readback from the `EntityID` target + the `RequestPick`/`HasResult`/`ConsumeResult` state.
- App runs it on the main thread after the render stage's RenderReady, so the `EntityID` target has this frame's
  contents.
- Editor panels reach it via `SystemRegistry::GetSystem<PickingSystem>()`.

- Detailed rendering architecture in `arch/rendering-pipeline.md`.

## Model instancing and reload

- **`Scene::InstantiateModel(model, parent)`** (engine side, no editor dependencies; today the editor's
  instantiate command is its only caller): a static
  model rebuilds its node graph (local transforms, one mesh on the node entity and extra meshes as children, imported
  cameras and lights as components); a skinned model gets a root (with `Animation`), one child per mesh and a
  `Bone`-tagged entity per skeleton joint.
- **`ModelReload`** (`scene/ModelReload.h`) keeps instances in step with a reload that changed a model's mesh list:
  - `MapMeshes` matches meshes by name, then by rank among equal names; `ChangesMeshes` says whether a reload needs it.
  - `Apply` moves every MeshRenderer to its mesh's new index, parks a renderer whose mesh is gone on `k_NoMesh` (draws
    nothing), and adds new meshes to each instance at their node. It returns counts (remapped, removed, added,
    unplaced). Instances are recognised by walking the hierarchy against the previous node tree; one edited by hand is
    reported (unplaced) and skipped.
  - Callers: App's reload listener (active scene, main thread before the game stage) and the editor's Play-mode Stop
    replay; the editor then marks the scene dirty and clears undo. See arch/asset-pipeline.md live reload.

## Asset links (`scene/AssetLinks`)

A scene names models, materials and textures by id. An id no asset has draws plain white in raster and in the path
tracer alike, so no raster-versus-reference gate can notice it.

- **`Load(scene)`** requests the scene's assets on every open (`App::LoadScene`, `Editor::OpenScene`).
- **`LoadAndCheck(scene, name)`** runs once nothing is loading (an import still running has not written its materials
  yet) and logs **one** error with counts: renderers with a dead material or model id, materials that name dead texture
  ids, assets that exist but could not be loaded (`AssetManager::LoadFailed`, an unreadable sky map), a dead sky. A scene a
  harness sequence swaps in is checked at once: its assets must already be resident, or the run fails for streaming. LuthShot turns it into exit
  code 5 (see arch/capture-harness.md).
- **Repair.** `PlanMaterialRepair` gives each renderer with a dead material its mesh's own material from the model
  (`ModelReload::DefaultMaterial`); a live override is never touched. The editor shows the count in a "Missing assets"
  dialog (on open, or Assets > Check Scene Links) and applies the plan as one undo step (`MaterialRelinkCommand`), not during
  Play.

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
- Not registered: `ID`, `Tag`, `Parent`, `Children`, `WorldTransform`, `PresentationPose` and the physics runtime
  components. `Bone` and `Disabled` are `HeaderOnly` entries: the entity header writes them as `bone: true` and
  `active: <bool>`.

Adding a component: declare it in `ComponentRegistry.cpp::BuildRegistry`. Serialization, snapshots, duplicate,
copy/paste and `--set` follow; add an inspector entry (`RegisterReflectedDrawer<T>()` or a custom drawer).

## Scene Serialization (JSON `.luth` format)

**File root:** `version` (2), `environment` (`EnvironmentType()`), `entities` (DFS records). Version 1 files (pre
photometric units) are converted on load (`MigrateLegacyUnits`): directional, point and spot intensities scaled by
`kLegacyUnitScale`, the scene exposed at the legacy reference EV100, sky intensity taken from the legacy render
setting, sun extraction off. Only root loads migrate; entity snapshots carry no version and are always current. File
save is a plain `ofstream` write (not atomic).

**Save:** Depth-first traversal (parents before children). Each record is the entity header (`uuid`, `tag`,
`active`, `bone`, `parent`) plus one object per registered component under its JSON key; the scene's
`environment` block is `EnvironmentType()`. nlohmann's default object sorts keys, so output is independent of
registration order. Goldens in `tests/scene/golden` hold the format byte-stable.

**Load:** Two-pass: (1) create all entities with components (entity references deferred), (2) reconstruct the
hierarchy from stored parent UUIDs and write the deferred references (BoneAttachment targets).

**In-memory:** `SaveToString` / `LoadFromString(scene, json, preserveAssets)` are the Play-mode snapshot;
`preserveAssets` clears with `ClearPreservingAssets`, so held assets survive and nothing re-streams.

**Entity snapshots:** `SerializeEntitySubtree` is the same record format for one subtree, plus trailing
`{"inbound": ...}` records for references from outside the subtree into it, so restoring a deleted skeleton
re-points the props attached to it. `Scene::DuplicateEntity` serializes the subtree, gives every record a fresh
UUID (remapping parents and in-subtree references) and loads it, so runtime state is never copied.

**Hierarchy:** parents are linked after every record exists (subtree snapshots fall back to the live scene for a
parent outside the snapshot). DFS save order keeps root and sibling order stable across a round trip.

## Play-mode snapshot

- Play: `SceneSerializer::SaveToString`. Stop: `LoadFromString(..., preserveAssets = true)`, then the model reloads
  deferred during Play are replayed through `ModelReload::Apply` (`luthien/PlayModeController.cpp`).
- `ClearPreservingAssets` keeps held assets so the restore does not re-stream; the content epoch still bumps, so render
  history resets.
- Undo and duplicate use `SerializeEntitySubtree` (the registry's persisted fields); runtime fields are never copied.
  Editor-side flow in `arch/editor.md`.
