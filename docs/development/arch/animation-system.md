# Animation System Architecture

## Overview

Skeletal animation pipeline for the Luth engine. CPU-side keyframe evaluation on job-system fibers; bone matrices are staged into a per-frame GPU region; a compute deform pass writes post-skin vertices that the raster passes and the RT BLAS refit both read. Designed around the fiber-based job system and the pipelined frame (game stage N, render stage N-1).

## Data Model

### Skeleton (`renderer/resources/Skeleton.h`)

```
Skeleton
├── Bones[]           : BoneInfo array in topological order (parent before child)
│   ├── Name          : Bone name (matches Assimp node name)
│   ├── ParentIndex   : Index into Bones[], -1 for root
│   ├── InverseBindPose : mat4, inverse of the bind-pose global, recomputed from the LocalBindPose chain
│   │                     (RecomputeInverseBindPoses) so skin[i] = I at bind pose
│   └── LocalBindPose : mat4, true T-pose local, reconstructed from mOffsetMatrix
│                       (aiNode::mTransformation only for structural nodes without one)
└── BoneNameToIndex   : Fast name→index lookup
```

Constants: `MAX_BONES = 256`, `MAX_BONES_PER_VERTEX = 4`

### AnimationClip (`renderer/resources/AnimationClip.h`)

```
AnimationClip : Asset (AssetType::Animation)
├── Name, Duration (ticks), TicksPerSecond
├── HasRootMotion     : Root bone has translation keyframes
├── Tracks[]          : One BoneTrack per animated bone
│   ├── BoneIndex     : Index into Skeleton::Bones
│   ├── Positions[]   : VectorKey { Time, Vec3 }
│   ├── Rotations[]   : QuatKey { Time, Quat }
│   └── Scales[]      : VectorKey { Time, Vec3 }
└── Events[]          : AnimationEvent { Time, Name }
```

Separate vectors per channel allow independent keyframe counts and efficient binary search.

Clips are first-class assets (`.anim`, `AssetType::Animation`); see Clip assets and LoopMode. The Model holds only their UUIDs (`Model::GetAnimationClipUUIDs`), and entities reference clips by UUID. Tracks are keyed by bone index, so a clip drives another rig only when its bone order matches.

### Vertex Formats (`renderer/resources/Model.h`)

| Format | Size | Usage |
|--------|------|-------|
| `Vertex` | 72 bytes | Static meshes (pos + normal + uv0 + uv1 + tangent xyzw + color rgba) |
| `SkinnedVertex` | 104 bytes | Skinned meshes (same prefix, byte-identical, + IVec4 BoneIDs + Vec4 BoneWeights) |

Both sizes and the shared prefix are locked by `static_assert` (`renderer/backend/vulkan/VulkanAccelerationStructure.cpp`). Skinned vertices stay in dedicated buffers; static vertices go to the pooled `GeometryPool`.

`MeshData::IsSkinned` flag selects which vertex vector is populated.

### Data Flow

```
FBX/glTF source file
  ↓ ModelImporter (Assimp + aiProcess_LimitBoneWeights)
  ├── Load ModelImportSettings from .meta (scale, axis, mesh transform mode)
  ├── ExtractSkeleton(): BFS from root, topological order, mesh-space correction
  ├── RecomputeInverseBindPoses()
  ├── ExtractAnimationClips(): keyframes copied per channel, written as .anim assets
  ├── ProcessNode() / ProcessSkinnedMesh(): bakes mesh node transform into vertices, bone weights normalized
  └── GeometryCook::Cook() on every mesh
  ↓
ModelAssetData { Meshes, Materials, Skeleton, AnimationClipUUIDs, IsSkinned }
  ↓ AssetSerializer::SerializeModel(): current model artifact version only
  ↓
Binary artifact (.luth); an older version fails to load and is reimported from source
  ↓ AssetSerializer::DeserializeModel()
  ↓
Model::Create(): ProcessMeshData() uploads skinned vertices to a dedicated buffer and builds a
                 deformable BLAS that owns the deformed vertex buffer
```

### Key Design Decisions

- **Axis correction for skinned models**: Applied to skeleton root's LocalBindPose, NOT per-vertex. Prevents double-application when bone transforms propagate through hierarchy.
- **Mesh transform baking**: `ProcessSkinnedMesh()` bakes the accumulated mesh-node transform into vertices so they match the skeleton's coordinate space.
- **FBX export-pose fix**: `ExtractSkeleton()` reconstructs true T-pose from `mOffsetMatrix` (inverse bind pose), bypassing `mTransformation` which stores the timeline frame at export time, not the bind pose.
- **Mesh-space correction**: `ComputeMeshSpaceCorrection()` detects DCC-baked rotations on mesh nodes that `mOffsetMatrix` (mesh-local space) doesn't account for. Applied during skeleton reconstruction to lift bone poses into engine space. Gated by `ModelImportSettings::MeshTransformMode` (Auto/Bake/Identity).
- **Per-asset import settings**: `ModelImportSettings` struct stored in `.meta` files. Controls geometry flags (normals, tangents, optimize), scale factor, axis override, and skinning mesh-transform mode. Editor exposes all settings with Apply+reimport flow.
- **Binary format versioning**: one model artifact version is accepted; a stale artifact fails to load and is reimported from source (arch/version-glossary.md). Skeleton presence is `ModelHeader::IsSkinned` + `BoneCount`.

## Clip assets and LoopMode

- ModelImporter extracts each source clip to `<stem>_Animations/<name>.anim` beside the model when `ExtractClipsAsSeparateAssets` is on (default); turning it off skips clip extraction entirely.
- A clip's UUID is derived from the model's UUID and the clip name on first import (`GetOrCreateUUID` keeps an existing one), so reimports and fresh imports of the same model agree on every clip's identity.
- The `.anim` file is already the binary artifact; `AnimationClipImporter` validates and re-serializes it.
- Finalizing a Model queues `LoadAsync` for its clips.
- `Animation::LoopMode` (`AnimationLoopMode { Off, One, All }`): One wraps, All advances to the next clip UUID in the model's list, Off clamps and clears `Playing`.

## GPU Skinning Pipeline

### BoneMatrixBuffer (`renderer/resources/BoneMatrixBuffer.h/.cpp`)

Static singleton: a slot allocator (128 entity blocks × `MAX_BONES`) plus CPU staging.

- Game-stage fibers write disjoint ranges via `UploadBones(base, matrices, count)` into `m_CpuScratch`; `AllocateBlock` / `FreeBlock` are the only operations under the SpinLock.
- `Update()` (game stage, called from `CaptureSnapshot`) allocates a fresh region from `GPUTaggedPageAllocator` holding the current and the previous frame's bones (2 × 2 MB), copies the staging in, flushes, and rewrites the game frame's descriptor slot (one set per `MAX_FRAMES_IN_FLIGHT`, `UPDATE_AFTER_BIND`). See arch/memory.md.
- Bind sites pass the render frame's slot to `GetDescriptorSet(slot)`: game writes K, render reads K-1.
- `bones[boneOffset + i]` is this frame; `bones[boneOffset + PREV_BLOCK_OFFSET + i]` the previous frame.
- Stage flags: VERTEX | COMPUTE. Both staging buffers start as identity, so skinned meshes render in bind pose before the first upload.

### Descriptor Sets

Raster geometry pipelines share six sets:

```
Set 0: Global
Set 1: Bindless textures
Set 2: MaterialSystem
Set 3: Lighting
Set 4: BoneMatrixBuffer
Set 5: Geometry object SSBO (GPUObjectData)
```

Transparency appends Set 6. The skinning compute pipeline binds the same bone layout at set 0.

### Per-object skinning data

Per-object skinning data lives in `GPUObjectData` (Set 5, 192 B): `boneOffset`, `prevBoneOffset`, and the deformed-buffer addresses for the current and previous frame (`deformedBdaCurr` / `deformedBdaPrev`). The skinned geometry passes read the deformed buffer, and motion vectors read its previous-frame region; `prevBoneOffset` is filled but no shader reads it today. `ObjectPushConstants` keeps `boneOffset` for the single-draw paths (editor overlays, frame-debugger replay); static meshes pass 0.

### Deformation seam (`SkinningSubsystem`)

- `AddDeformPass` is the first graphics-queue render-graph pass each frame. It dispatches `skinning.slang` per skinned mesh (64 vertices per group) and `deform.slang` for wind-deformable static meshes.
- Output: the interleaved 72 B `Vertex` layout, in the deformed buffer owned by the mesh's deformable BLAS. The buffer has two regions (current and previous frame, alternating by frame parity). Meshes whose BLAS is not yet deformable are skipped.
- One source for raster (by vertex index) and RT (BLAS refit + geometry table): raster == RT.
- A hand-rolled global barrier covers vertex / fragment / acceleration-structure / compute reads on the graphics queue; cross-queue consumers ride the timeline semaphores (see arch/multi-queue.md).

### Shader Variants

| Shader | Stage | Purpose |
|--------|-------|---------|
| `skinning.slang` | compute | LBS from the `SkinnedVertex` buffer and Set 0 bones; writes the deformed `Vertex` layout |
| `deform.slang` | compute | Global wind on static wind-deformable meshes; same output |
| `pbr_skinned.slang` | vertex | Forward PBR; reads the deformed buffer |
| `depthPrepass_skinned.slang` | vertex | Depth prepass; reads the deformed buffer |
| `slim_gbuffer_skinned.slang` | vertex | Slim G-buffer; reads the deformed buffer (current + previous region for motion vectors) |
| `selectionMask_skinned.slang` | vertex | Editor selection mask; skins from Set 4 bones itself |

No raster shadow-map pipelines exist (sun and local-light shadows are ray traced).

### Linear Blend Skinning (LBS)

`assets/shaders/skinning.slang`: LBS over 4 influences; a negative bone id means no bone; a zero skin diagonal means an unweighted vertex, which passes through rigidly. Normal and tangent use mat3(skin), tangent `w` passes through.

### Pipeline Selection

Per draw, `isDeformed` (skinned or wind-deformable) picks the deformed-buffer variant in each pass: depth prepass, slim G-buffer (opaque and cutout), forward (`GeometrySubsystem::m_GeoPipelineManager` / `m_GeoSkinnedPipelineManager`), wireframe overlay, and transparency (sorted and OIT pipeline managers, each with a skinned twin).

### Bone Block Allocation

Bone blocks are owned per-entity by the `Animation` component (`BoneBufferOffset`). AnimationSystem allocates blocks on first update via `BoneMatrixBuffer::AllocateBlock()` and frees them when entities are removed. `CaptureSnapshot` resolves each skinned MeshRenderer's bone offset from the Animation on the entity or its direct parent into the snapshot row (and the cull sphere from `AnimatedLocalAABB`); render-side code never touches the ECS. Two entities sharing the same model get independent bone blocks and animate independently.

## Runtime Evaluation

### Place in the game stage

- `SimulationOrder::Run`: TransformSystem full pass, player input, physics, animation, `PropagateDirty`, `ResolveAttachments` (up to 4 chained passes), camera, physics debug draw (see arch/scene-ecs.md).
- Animation writes only `Transform` / `PresentationPose`; TransformSystem alone writes `WorldTransform`.
- Gate: `runGameSystems`: Playing, Paused + Step, Editing with the viewport's animation preview on; never while the frame debugger is Frozen.
- AnimationSystem reads `Time::DeltaTime()`, not the `frameDt` passed to `Run` (physics uses `frameDt`); App passes `Time::DeltaTime()`, so they differ only for callers that pass their own dt.

### AnimationSystem (`scene/systems/AnimationSystem.h/.cpp`)

Inactive entities keep their bone block but skip advance and evaluation. Update loop:

1. **Collect** entities with `<Animation, WorldTransform>`
2. **Detect removals**: free bone blocks for entities no longer in the view
3. **Allocate** bone blocks for new entities (`BoneMatrixBuffer::AllocateBlock()`), then drop inactive entities
4. **Advance time**: single-clip entities: `CurrentTime += dt * Speed`; LoopMode One wraps, All moves to the model's next clip, Off clamps and stops. Controller entities: advance each layer independently, advance transition, sync `Animation.CurrentTime` from base layer (see Blending & Root Motion)
5. **Dispatch evaluation jobs**: `JobSystem::Dispatch(entityCount, 1, EvaluateAnimJob)`, one entity per fiber. Branches to `EvaluateBlended()` if `AnimationController` present, else single-clip path
6. **Fire animation events**: pass after jobs complete, on the game-stage fiber
7. **Apply root motion**: for entities with `AnimationController::ApplyRootMotion`

Bone attachments resolve outside `Update`: see Bone Attachments.

### Keyframe Sampling

Per-entity job (`EvaluateAnimJob`):

1. Convert time to ticks: `tickTime = CurrentTime * TicksPerSecond`
2. For each bone: use `LocalBindPose` as default, override with animated tracks
3. Binary search for surrounding keyframes (`FindKeyIndex`: linear for <32 keys, binary otherwise)
4. Interpolate: `Math::Mix` for position/scale, `Math::Slerp` for rotation
5. Compose: `localTransform = T * R * S`

### Hierarchy Propagation

Single forward pass (bones stored in topological order by the importer's BFS extraction):

```
for i in 0..boneCount:
    global[i] = (parent >= 0) ? global[parent] * local[i] : local[i]
```

### Skin Matrix Computation + Upload

```
skin[i] = global[i] * inverseBindPose[i]
BoneMatrixBuffer::UploadBones(offset, skinMatrices, boneCount)
```

Global bone transforms are also persisted on the Animation component for use by bone attachments and the bone gizmos.

### Animated AABB

Computed per-entity during evaluation:

1. `AnimatedLocalAABB`: union over every mesh of the model of its bind box (`MeshData::BindPoseAABB`) under each bone's skin matrix. Conservative, since a skinned vertex is a convex mix of those images.
2. `AnimatedAABB`: the world-space box of `AnimatedLocalAABB` through the entity's WorldTransform.

`AnimatedLocalAABB` feeds the instance cull sphere (`CaptureSnapshot`). The `AABB` struct (`core/types/LuthMath.h`) provides `Expand`, `Center`, `Extents`, `IsValid` helpers. Bind-pose AABBs are computed from vertex positions during mesh import (both static and skinned paths) and reconstructed from vertex data on binary deserialization.

### Animation Events

Events are `AnimationEvent { f32 Time; std::string Name; }` stored on `AnimationClip::Events`.

During time advancement, `PreviousTime` is captured before advancing `CurrentTime`. After all evaluation jobs complete, a single-threaded pass checks each event:

- **Normal forward** (`prev <= curr`): fire if `evtSec > prev && evtSec <= curr`
- **Loop wrap-around** (`prev > curr`): fire if `evtSec > prev || evtSec <= curr`

Callbacks are invoked via `Animation::OnAnimEvent` (`std::function<void(entt::entity, const std::string&)>`). The pass runs after the evaluation jobs join, so a callback may modify the ECS.

Events are not imported (Assimp doesn't expose event data natively) and have no authoring UI; set them at runtime.

### Bone Attachments

`BoneAttachment` component:

```
struct BoneAttachment {
    Entity TargetEntity;       // Entity with Animation component
    i32 BoneIndex = -1;        // Resolved at runtime
    std::string BoneName;      // Serialized; resolved via Skeleton::FindBone
    Vec3 LocalOffset;          // Translation offset in bone space
    Vec3 LocalRotation;        // Euler degrees offset in bone space
    std::weak_ptr<const Model> ResolvedSkeleton;   // runtime: the model BoneIndex was resolved against
};
```

Attachment pass (`AnimationSystem::ResolveAttachments`, static, game stage, after the post-simulation TransformSystem pass so the owner's world pose includes this frame's physics and root motion):

1. Lazy resolve `BoneName → BoneIndex` via `Skeleton::FindBone()`; it re-resolves whenever the target's Model instance changes (reload), since bone order may differ
2. Compute `boneWorld = targetWorldTransform * globalBoneTransforms[boneIndex]`
3. Apply local offset: `finalMatrix = boneWorld * ComposeTransform(offset, rotation, 1)`
4. Present `finalMatrix` exactly as a `PresentationPose` (a TRS cannot hold the shear of a scaled, rotated parent) and write the parent-relative TRS to `Transform` (dirty); a second `PropagateDirty` carries the attachment and its children in the same frame. An attachment riding another attachment settles one link per resolve-and-propagate pass (up to 4)

Serialized through the component registry (`TargetEntity` as `targetUUID`), linked after every record of the load exists, like parent links.

### Asset handles and live reload

- `Animation::ModelRef` / `ClipRef` (`AssetHandle`) re-resolve after a reload and pin the assets against Trim.
- Controller layers and transitions resolve clips each frame through `Require<T>()`, which requests `LoadAsync` for a missing clip.
- BoneAttachment re-resolves `BoneName` on a model swap (above).
- `ModelReload::Apply` (App's reload listener) updates instantiated hierarchies in place, including the flat skinned layout (mesh children under the Animation root). See arch/asset-pipeline.md.

### Memory Layout

Intermediate arrays per evaluation job: `localTransforms`, `globalTransforms`, `skinMatrices`: 3 × `vector<Mat4>` allocated on heap per entity. At MAX_BONES=256: 3 × 256 × 64 = 48KB per entity. Acceptable for small entity counts; future optimization could use LinearAllocator.

`GlobalBoneTransforms` persisted on Animation component: 256 × 64 = 16KB per animated entity (up to 2MB at 128 max entities).

## Editor Integration

### Animation Inspector (`luthien/inspectors/component_drawers/AnimationDrawer.cpp`)

Registered through the ComponentDrawerRegistry:

- **Model auto-sync**: Copies `ModelUUID` from sibling MeshRenderer if unset
- **Clip**: asset field on `ClipUUID` (any `.anim`)
- **Transport**: Play/Pause/Stop buttons, Speed slider (0–5), a LoopMode cycle button (Off/One/All)
- **Timeline scrubber**: 0→duration, sets `CurrentTime` for manual scrubbing when paused
- **Frame counter**: `time * ticksPerSecond` display
- **Show Bones**: Toggles `EditorSettings::bonesSelected`

### Model Instantiation (`Scene::InstantiateModel`)

The engine-side `Scene::InstantiateModel` (called from `luthien/commands/AssetCommands.cpp`) builds the full entity hierarchy for skinned models:

```
Model (Animation comp)
├── Mesh1 (MeshRenderer comp)
├── Mesh2 (MeshRenderer comp)
└── RootBone (Bone tag)
    ├── ChildBone1 (Bone tag)
    │   └── GrandchildBone (Bone tag)
    └── ChildBone2 (Bone tag)
```

Animation component lives on the root entity only. MeshRenderer children reference the parent's bone block during rendering.

### Parent-Child Architecture

- **AnimationSystem** queries `<Animation, WorldTransform>` (no MeshRenderer required on root)
- **CaptureSnapshot** resolves each skinned MeshRenderer's bone offset from the Animation on the entity or its direct parent (see Bone Block Allocation)

### Bone Gizmos (`scene/systems/DebugGizmos.cpp`)

`Gizmos::DrawBones` (game stage, DebugDraw lines and joint crosses) draws `GlobalBoneTransforms` for the selected entity or its Animation parent (`CameraParams::bonesSelected`) or for every skeleton (`bonesAll`).

### Assimp FBX Intermediate Nodes

`ModelImporter::ExtractSkeleton()` marks nodes targeted by animation channels as relevant, in addition to nodes referenced by bone inverse-bind-pose data. This handles Assimp's FBX decomposition nodes (`$AssimpFbx$_Translation`, `$AssimpFbx$_PreRotation`, etc.) which are targeted by animation channels but are not actual bone nodes.

## Blending & Root Motion

### AnimationController Component (`scene/components/AnimationController.h`)

Additive overlay on the `Animation` component. Entities with only `Animation` continue using the single-clip evaluation path unchanged.

```
AnimationController
├── Layers[]              : BlendLayer array, [0] = base layer
│   ├── ClipUUID          : Which animation clip to play
│   ├── CurrentTime       : Playback position (seconds)
│   ├── Speed, Loop       : Per-layer playback settings
│   ├── Weight            : Blend weight (0-1), base layer always 1.0
│   └── BoneMask[]        : Per-bone enable flags (empty = all bones)
├── ActiveTransition      : Optional crossfade state
│   ├── FromClipUUID, ToClipUUID : Clips being blended
│   ├── Duration, Elapsed : Transition timing
│   └── FromTime/Speed/Loop : From-clip playback state
├── CurrentClipUUID       : Currently active clip
├── ApplyRootMotion       : Extract root bone delta and apply to Transform
├── DefaultTransitionDuration : Default crossfade length
└── RootMotionDelta       : Runtime: per-frame root motion (written by job, read after the join)
```

API: `Play(clipUUID, transitionDuration = -1)` (crossfade to a clip; -1 uses the default duration), `SetLayerClip(layer, clip, weight)`, `SetBoneMask(layer, mask)`.

### SQT Intermediate Format

Blending happens in Scale-Quaternion-Translation (SQT) space via `BonePose`:

```cpp
struct BonePose {
    Vec3 Position;
    Quat Rotation;
    Vec3 Scale;
};
```

`Math::Mix` for position/scale, `Math::Slerp` for rotation. Avoids matrix interpolation artifacts. Final Mat4 composed once after all blending via `ComposeTransform`.

### Blended Evaluation Flow

When `AnimationController` is present, `EvaluateBlended()` replaces the single-clip path:

1. **Crossfade** (if `ActiveTransition` active):
   - Sample "from" clip at `FromTime` → fromPoses
   - Sample "to" clip at base layer time → toPoses
   - `alpha = Elapsed / Duration`
   - `BlendPoses(fromPoses, toPoses, alpha)` → basePoses
   - Both clips continue advancing during crossfade

2. **No transition**: Sample base layer clip → basePoses

3. **Layered override** (layers 1+):
   - For each layer with weight > 0:
   - Sample layer clip → layerPoses
   - `BlendPoses(basePoses, layerPoses, layer.Weight, layer.BoneMask)` → basePoses
   - Masked-out bones are not affected

4. **Root motion extraction** (if `ApplyRootMotion && HasRootMotion`):
   - Compute root bone (index 0) position delta between previous and current time
   - Handle loop wrap boundary (two-segment delta)
   - Write XZ delta to `ctrl.RootMotionDelta` (Y stays on bone for vertical bob)
   - Zero root bone XZ translation to prevent double-movement

5. **Convert + propagate**: `PosesToLocalTransforms` → `PropagateAndUpload` (shared with single-clip path)

### Root Motion Application

After all evaluation jobs complete, at the end of `Update`:

```
For each entity with AnimationController where ApplyRootMotion:
    delta = Quat(transform.Rotation) * RootMotionDelta
    transform.Position += delta
    transform.IsDirty = true
```

The delta is computed in model space by the job, rotated by the entity's `Transform` rotation and added to `Transform.Position` (both parent-relative); the post-simulation `PropagateDirty` moves the hierarchy this frame.

### Time Advancement

When `AnimationController` is present, the single-clip `Animation` time advancement is skipped. Instead:

- Each `BlendLayer.CurrentTime` advances independently (`dt * layer.Speed`, loop/clamp)
- `ActiveTransition.Elapsed` advances, `FromTime` advances with `FromSpeed`
- When `Elapsed >= Duration`, transition completes (reset to `nullopt`)
- `Animation.CurrentTime` and `ClipUUID` mirror the base layer for event detection and the inspector

### Serialization

Serialized via the component registry (`scene/reflection/ComponentRegistry.cpp`):

- **Animation**: `modelUUID`, `clipUUID`, `speed`, `loopMode`, `playing`.
- **AnimationController**: `currentClipUUID`, `applyRootMotion`, `defaultTransitionDuration`, `layers[]` {`clipUUID`, `speed`, `weight`, `loop`, `boneMask` as the enabled bone indices}.
- Pre-UUID index fields (`animationIndex`, `currentClipIndex`, per-layer `clipIndex`) and the old `loop` flag are migrated on load (PostLoad).
- Runtime state (`ActiveTransition`, `RootMotionDelta`, layer `CurrentTime`) resets on load.

### Editor Integration

`luthien/inspectors/component_drawers/AnimationControllerDrawer.cpp`:
- Current clip, root motion checkbox, transition duration slider
- Per-layer: clip, weight slider, speed slider, loop checkbox
- Override layers (1+): bone mask tree with per-bone checkboxes, All/None/Clear buttons
- Add/Remove layer controls
- Can be added only when `Animation` is present (`CanAdd`); copy/paste omits `BoneMask` (bone indices are skeleton-specific)
