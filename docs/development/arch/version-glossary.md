# Version Markers (V1-V6): Glossary

Source comments throughout the engine reference `Vn` markers. There are **two unrelated namespaces** with the same prefix; context disambiguates them. This doc indexes the marker sites and points to the authoritative spec.

---

## Two namespaces

| Namespace | Meaning | Authoritative doc |
|-----------|---------|-------------------|
| **JobSystem hazards** | V1-V6 are *vulnerability mitigations* in the fiber scheduler design: each `Vn` is a class of bug the architecture defends against | [`arch/fiber-system.md`](fiber-system.md) |
| **Asset format versions** | V1, V2, … are *binary schema versions* of artifact files (`Library/Artifacts/<uuid>.luth`), per asset type; `AssetHeader::Version` selects the reader | [`arch/asset-pipeline.md`](asset-pipeline.md) |

Inside `jobs/`, `memory/` and `renderer/rendergraph/` a bare `Vn` means a job hazard; inside `resources/AssetSerializer.*` and the importers it means an artifact version. Outside those folders, qualify it (`V1 hazard`, `model artifact V8`).

---

## Namespace 1: JobSystem hazards

Each `Vn` is the engine's response to a known fiber-scheduling pitfall. Full detail in [`arch/fiber-system.md`](fiber-system.md). Links point at files, not lines; grep `\bV[1-6]\b` for the full list of sites.

| Hazard | One-line meaning | Where in source |
|--------|------------------|-----------------|
| **V1** | No yield under spin-lock; hot path uses `SpinLock`, never `std::mutex` | [`jobs/SpinLock.h`](../../../luth/source/luth/jobs/SpinLock.h), [`core/FrameData.h`](../../../luth/source/luth/core/FrameData.h), [`memory/TaggedPageAllocator.h`](../../../luth/source/luth/memory/TaggedPageAllocator.h), [`memory/GPUTaggedPageAllocator.h`](../../../luth/source/luth/memory/GPUTaggedPageAllocator.h), [`renderer/resources/BoneMatrixBuffer.h`](../../../luth/source/luth/renderer/resources/BoneMatrixBuffer.h), [`physics/PhysicsListeners.cpp`](../../../luth/source/luth/physics/PhysicsListeners.cpp), [`scene/systems/PhysicsSystem.h`](../../../luth/source/luth/scene/systems/PhysicsSystem.h) |
| **V2** | Main thread isolated: never steals jobs, never yields | [`core/App.cpp`](../../../luth/source/luth/core/App.cpp), [`core/App.h`](../../../luth/source/luth/core/App.h), [`jobs/JobSystem.{h,cpp}`](../../../luth/source/luth/jobs/JobSystem.cpp) |
| **V3** | RAII `RecordingScope` blocks fiber yield while a `VkCommandBuffer` is being recorded | [`jobs/JobSystem.{h,cpp}`](../../../luth/source/luth/jobs/JobSystem.h), [`jobs/Fiber.h`](../../../luth/source/luth/jobs/Fiber.h) |
| **V4** | Lost-wakeup defense: one work epoch plus a sleeper count; producers bump the epoch and wake only when a worker sleeps; queues never wake | [`jobs/JobSystem.cpp`](../../../luth/source/luth/jobs/JobSystem.cpp), [`jobs/MPMCQueue.h`](../../../luth/source/luth/jobs/MPMCQueue.h) |
| **V5** | Depth-limited inline execution: `WaitForCounter` runs work inline up to depth 4, then forces a fiber switch | [`jobs/JobSystem.{h,cpp}`](../../../luth/source/luth/jobs/JobSystem.h), [`renderer/rendergraph/RenderGraph.h`](../../../luth/source/luth/renderer/rendergraph/RenderGraph.h), [`physics/LuthJobSystemForJolt.h`](../../../luth/source/luth/physics/LuthJobSystemForJolt.h) |
| **V6** | Overflow `TaggedPageAllocator` tier: Frame N gets pages even when the GPU stalls on N-2 | [`core/FrameData.h`](../../../luth/source/luth/core/FrameData.h), [`memory/TaggedPageAllocator.h`](../../../luth/source/luth/memory/TaggedPageAllocator.h), [`memory/GPUTaggedPageAllocator.{h,cpp}`](../../../luth/source/luth/memory/GPUTaggedPageAllocator.h) |

When adding new hot-path code in `jobs/` or `renderer/rendergraph/`, comment any new construct that addresses one of these hazards as `// V<n> ...`. Don't invent V7+ without first updating `arch/fiber-system.md`.

---

## Namespace 2: Asset format versions

Every artifact (`Library/Artifacts/<uuid>.luth` under the project, or under the engine Library for engine assets) starts with an `AssetHeader` whose `Type` names the asset type and whose `Version` is that type's schema version. Defined in [`luth/source/luth/resources/AssetSerializer.{h,cpp}`](../../../luth/source/luth/resources/AssetSerializer.h).

### Version policy

- One accepted version per artifact type. A mismatch makes `Deserialize*` return false and the loader forces one re-import from source under the same UUID; there is no in-place migration.
- On any layout change, bump the type's `k*ArtifactVersion` and append a one-line `Vn:` comment beside it.
- Material and PhysicsMaterial artifacts are unversioned (header version 1, not checked); they need a version before their binary layout next changes. The `.mat` source JSON carries its own `version` field (`kMaterialVersion = 2`, `renderer/material/Material.cpp`).

### Model artifacts

| Version | Change |
|---------|--------|
| **V1** | `ModelHeader` `{MeshCount, MaterialCount}`; `MeshHeader` `{VertexCount, IndexCount, MaterialIndex}` |
| **V2** | `ModelHeader` adds `IsSkinned`, `BoneCount`, `AnimationCount`; payload appends the skeleton and inline animation clips |
| **V3** | Clip UUIDs replace inline clip data (clips are separate `.anim` assets) |
| **V4** | Static scene graph: nodes, cameras and lights appended last |
| **V5** | `MeshHeader::IsDeformable` (static wind-deformable opt-in) |
| **V6** | Vertex tangent carries a `w` handedness sign; vertex color is `Vec4` |
| **V7** | Photometric `ModelLight` |
| **V8** | Cooked geometry (meshoptimizer order) + per-mesh LOD table. **Current.** |

Only the current version loads; older artifacts are rejected and reimported from source.

### Texture artifacts

| Version | Change |
|---------|--------|
| **V2** | BCn payload + `MipLevels` (stored mip chain) |
| **V3** | Color-role textures carry an `*_Srgb` format with mips built in linear light. **Current.** |

A V2 artifact is rejected and reimported (its color textures were UNORM with gamma-space mips).

### Shader artifacts

| Version | Schema | Notes |
|---------|--------|-------|
| **V1** | Paired vertex + fragment artifacts (legacy) | **Rejected.** |
| **V2** | Single-stage shader: one source file, one artifact + UUID | Current format. |

### Animation artifacts

| Version | Schema |
|---------|--------|
| **V1** | One `AnimationClip` (`.anim` source is already this binary form). **Current**, checked on load. |

---

## Conventions for new comments

| Form | When |
|------|------|
| `// V3: ...` | Inside `jobs/`, `memory/`, `renderer/rendergraph/` (job hazard) and inside `resources/AssetSerializer.*` / importers (artifact version) |
| `// ... (V1 hazard)` / `// model artifact V8` | Anywhere else: qualify the namespace |

If a future epic introduces a third namespace (e.g. shader header schema bumps), add a section to this file before sprinkling `Vn` comments in source.
