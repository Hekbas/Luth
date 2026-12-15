# Asset Pipeline: Architecture Details

## Overview

UUID-based asset system: sources are cooked into binary artifacts (import), artifacts are read into CPU data on worker
fibers (deserialize), and the main thread creates GPU resources (finalize). Async-first, with in-place reload and
automatic garbage collection.

## Data Flow

```
Engine boot:
  FileSystem::InitEngine(engineRoot)       sets luth/ as engine root
  AssetManager::Init()                     registers importers (the scan asks HasImporter / ImporterVersion)
  AssetDatabase::InitEngine(luth/assets/)  registers engine assets, marks stale ones dirty
  AssetManager::ImportDirty()              one async ImportJob per dirty UUID
  AssetDatabase::ClearDirtyAssets()

Project load (after the user selects a project):
  FileSystem::SetProjectRoot(projectRoot)  sets project root + assets path, creates the base folders
  AssetDatabase::LoadProject(assets/)      scan: UUIDs via .meta, stale artifacts marked dirty
  AssetManager::ImportDirty()              one fire-and-forget Low-priority ImportJob per dirty UUID
  AssetDatabase::StartWatching()

Load on demand:
  AssetManager::LoadAsync(uuid)
      ↓
  LoadJob (worker fiber)                   EnsureImported cooks if the artifact is absent;
                                           a schema mismatch forces one re-cook
      ↓
  DeserializeArtifact                      artifact → CPU data (AssetData)
      ↓
  upload queue → AssetManager::Update      main thread: FinalizeAsset creates GPU resources
      ↓
  AssetManager cache                       shared_ptr<Asset> in s_Assets

Per frame (project loaded, main thread, before stage dispatch):
  AssetManager::Update → AssetDatabase::ProcessPendingChanges → AssetManager::ImportDirty
    → AssetDatabase::ClearDirtyAssets
```

## Core Components

### AssetDatabase (Static Singleton)
- **`s_Assets`**: `unordered_map<UUID, AssetMetadata>`, the main registry
- **`s_PathToUuid`**: reverse lookup (path → UUID)
- **`s_DirtyAssets`**: assets needing import (artifact missing or its key changed)
- **`s_Bakes`**: baked texture → its input UUIDs (see Identity and bakes)
- **`InitEngine(engineAssetsRoot)`**: registers engine assets; skips `.slang` files under `common/` and `registry/`
  (import-only modules)
- **`LoadProject(projectAssetsRoot)`**: scan of project assets: collect → register (mint missing `.meta`, mark stale
  artifacts dirty) → delete orphaned `.meta` → queue stale bakes; then saves `Library/State.json`
- **`UnloadProject()`**: stops watching, drops project entries, artifact keys and bakes; engine entries stay. App runs
  it after `JobSystem::Quiesce()` (in-flight project imports and loads are dropped, see Import concurrency),
  `Renderer::WaitForGPU()` and `AssetManager::ClearReloads()`
- **`GetOrCreateUUID`** (see Identity and bakes), **`RecordBake` / `BakesUsing`** (bake graph), **`GetPathsOfType`**
  (locked snapshot backing the importer's project texture index)
- **`IngestFile` / `IngestFileAsync`**: drag-drop copy + import (see Asset types and ingest)
- **`StartWatching` / `ProcessPendingChanges` / `AddChangeCallback`**: see Change detection
- **`SuppressNextReimport(uuid)`**: editor self-write; the next Modified event for that asset is skipped
- **Artifact key**: FNV-1a over the source mtime and size, the `.meta` mtime, and the importer `Version()` when
  above 1. A shader's key also covers the shared modules (`shaders/common`, `shaders/registry`: name, mtime, size),
  which are imports and not assets, so an edit to any of them re-cooks every shader at the next scan. Keys persist per
  root, `luth/Library/State.json` and `<project>/Library/State.json`, each holding only its own assets. Files are
  written tmp + rename (an editor and a capture can share a Library); an unreadable one costs a full cook. The engine
  file is written only when an engine key changed, and only those keys, so an open editor keeps what a capture cooked. A key is
  saved before its cook runs: the stale artifact is deleted first, and an absent artifact is dirty whatever its key.

### MetaFile (`<source>.meta` JSON sidecar)
```json
{
  "version": 1,
  "uuid": "...",
  "dependencies": ["uuid1", "uuid2"],
  "type_settings": { "generate_mipmaps": true, "compression": "auto", "compression_quality": 1,
                     "wrap_mode": 0, "filter_min": 0, "filter_mag": 0, "role": 0 }
}
```
- Named `<source>.meta` (e.g. `rock.png.meta`); persists the UUID across renames/moves
- An existing sidecar always owns the UUID. A corrupt one is rewritten with its recovered UUID, or kept as
  `.meta.bad` (and a new UUID minted) when none is recoverable.
- Source files the engine writes (sidecars, `.mat`, `.physmat`, scenes) go through `FileSystem::WriteTextAtomic`: tmp +
  rename, line endings and final newline kept as they are on disk, and no write at all when the text is the same. Opening
  a project without an edit must leave the repository clean. MaterialEditor writes on the IO thread and keeps the line endings.
- `type_settings` drives importer behavior. Per-type default keys live in `MetaFile::SetDefaultTypeSettings`
  (texture: `generate_mipmaps`, `compression`, `compression_quality`, `wrap_mode`, `filter_min`, `filter_mag`; a
  source sampler adds `wrap_mode_v` (V wrap when it differs from U) and `sampler_imported`;
  model: `import_normals`, `import_tangents`, `optimize_mesh`, `scale_factor`, `up_axis`, `bake_axis_conversion`,
  `skin_mesh_transform`, `physics_bake`; shader: `hot_reload`, `optimization_level`). TextureImporter adds `role` /
  `role_inferred`; a baked map carries `bake` (its recipe).

### AssetManager (Static Singleton)
- **`s_Assets`**: `unordered_map<UUID, shared_ptr<Asset>>`, the in-memory cache
- **`s_LoadingAssets`**: `unordered_set<UUID>`, in-flight async loads
- **`s_UploadQueue`**: `vector<PendingUpload>`, data awaiting main-thread GPU creation

**Loading paths:**
| Method | Thread | Use Case |
|--------|--------|----------|
| `LoadAsync(uuid)` | Worker → main | Preferred. Non-blocking, via JobSystem |
| `LoadImmediate(uuid)` | Main | Blocking. Cooks if needed (one forced re-cook on a schema mismatch); used where the caller needs the instance now (editor instantiation, `App::LoadScene` materials) |
| `Import(uuid)` | Caller, blocking | Forced re-cook (editor Apply, `IngestFile`) |

Also `AnyLoading()` (an offline consumer waits for a fully resident scene), `Evict`, `Publish` and `RequestReload`
(see Live reload). Every async load and import job runs at `JobSystem::Priority::Low`, so it never queues ahead of a
frame stage.

**Async flow:** LoadAsync → LoadJob on worker → deserialize artifact → push to UploadQueue → Update() on main thread
creates the GPU resource → cache in s_Assets. `Update()` also drains `UploadContext::DrainPendingBinds()` every frame,
completing bindless registration for textures whose upload fence has retired (no per-texture fence wait). Finalizing a
Material queues its textures; finalizing a Model queues its clips. A BCn texture is sized against the texture budget
at finalize (`TextureBudget::Reserve` may drop its top mips).

**GC:** `Trim()` runs every 2 seconds. Evicts assets where `use_count == 1` and stale > 5 seconds. Scene holds
shared_ptrs via `HoldAsset()` to prevent eviction of in-use assets, and an `AssetHandle` pins what it holds.

**Handles.** `AssetHandle<T>` (`resources/AssetHandle.h`) is a persistent typed reference: the UUID is the identity,
the resolved instance is cached and returned with no lock while it is current, re-resolved after a reload (the old
instance is marked superseded), and a load is requested when nothing is resident. AnimationSystem holds its model and
clip through handles; per-frame consumers that resolve by UUID (renderer) keep working across reloads because the
cache entry is never vacant.

**Identity and bakes.** `AssetDatabase::GetOrCreateUUID` checks, mints (`MetaFile::Create`) and registers under one
lock; every importer site that may meet a new path uses it, so concurrent imports never mint two UUIDs for one path. A
baked map (TextureBaker) stores its recipe in its `.meta` (`bake`: kind, name, input UUIDs, factors) and lists its
inputs as dependencies. An edit to an input, or an input found newer than its bake at project scan, re-runs the recipe
on a background job under the import gate (`TextureBaker::Rebake`), without re-importing the model that first made it
(whose create-once material path would not re-bake). Bakes written before recipes are not tracked until their model
next re-bakes them.

### FileSystem (Static)
- **Dual-root architecture:**
  - `s_EngineRoot` / `s_EngineAssetsRoot`: engine assets (luth/assets/)
  - `s_ProjectRoot` / `s_AssetsRoot`: user project assets (set when a project is loaded)
- **`InitEngine(engineRoot)`**: sets engine root only
- **`SetProjectRoot(projectRoot)`**: sets project root, creates the base directory structure (`EnsureBaseStructure`:
  one folder per asset type, plus `Logs/`)
- **`HasProject()`**: whether a project is currently loaded
- **`ResolveAsset(relative)`**: searches project assets first, falls back to engine assets
- `ClassifyFileType(path)`: extension → AssetType mapping (see Asset types and ingest); `common/*.slang` modules
  classify as None (not assets)
- Type info: directory name, extension, UI color per asset type

## Live reload (reload without a vacancy)

A source change replaces a resident asset with no vacancy: the live instance keeps serving until its replacement is
ready.

- **Request.** `RequestReload(uuid)` bumps the UUID's source generation and, for a resident or loading asset, issues a
  ticket (`s_ReloadTickets`). Callers: file watcher Modified, editor Apply, a model import stamping a texture role (from
  a worker). A reload of an asset nothing has loaded only re-cooks.
- **Cook + load.** `DispatchReloads` (in `Update`) starts one ticketed `LoadJob` per request. `EnsureImported` re-cooks
  first, and cooks again if the source changed mid-import, so the load never reads a stale artifact.
- **Classification.** `ClassifyUpload` runs before anything is built: a plain load that read the pre-change artifact
  and a reload superseded by a newer request are dropped.
- **Commit.** A **Material** is assigned in place (the renderer's material slots hold that instance by UUID); a graph
  material is lowered again (`MaterialGraphCodegen::GenerateAndCompile`, posted to the main thread): shaders are keyed
  by graph structure, so a changed graph compiles a new one and constant-only edits reuse it. Other types wait in a
  publish list until `IsGpuReady` (a texture's bindless slot is assigned, a model's buffers are resident), then
  `Publish` swaps them under the same UUID, marks the old one superseded and keeps it alive 4 frames (Render(N-1) and
  frames in flight). A replacement that never reports GPU-ready publishes after 300 frames; one overtaken by a newer
  request is retired unpublished.
- **Consumers.** Each reload bumps the UUID's `Asset::Generation` (a published replacement carries its predecessor's
  count + 1). Render rows capture the model's generation, and every render-side model lookup goes through
  `ResolveRowModel`, so the one render after a model swap (its rows were captured a frame earlier) skips that model's
  rows rather than drawing a mesh index against the new topology. The TLAS and path-tracer reset hashes and the
  emissive triangle hash fold the generation in, and an emissive map's per-triangle means are recomputed when its
  texture's generation or the model instance moves. `AssetHandle<T>` re-resolves.
- **Reload listeners** (`AddReloadListener`) run on the main thread before the game stage. When a reload changes a
  model's mesh list, App applies `ModelReload::Apply` to the active scene: every renderer moves to its mesh's index in
  the new model (matched by name, then rank among equal names), a renderer whose mesh is gone draws nothing
  (`ModelReload::k_NoMesh`) and takes the mesh back if it returns, and placements new in the import (a mesh at a node)
  join each instance with the model's default material (instances are recognised by walking the hierarchy against the
  previous node tree; one renamed or regrouped by hand is reported and skipped). A renderer keeps its material. The
  editor marks the scene dirty and drops the undo history (its entries name the old indices); a reload during Play is
  replayed on the scene Stop restores.
- **Known gaps.** Scenes not open keep their old mesh indices until re-instantiated; mesh colliders keep theirs.

## Change detection

- `AssetDatabase::StartWatching` runs a `FileWatcher` on the project root and the engine assets. It ignores `.meta`
  files, any path containing `Library`, and `<project>/.luth/`; events queue in `s_PendingChanges`.
- `ProcessPendingChanges` drains the batch on the main thread (each frame, from App):
  - **Created**: registers the path (existing `.meta` wins, else minted) and marks it dirty when it has an importer.
  - **Modified**: re-keys; a self-write token (`SuppressNextReimport`) is consumed here and only refreshes the key; an
    unchanged key is ignored; otherwise the artifact is deleted, `RequestReload` is called, the asset is marked dirty,
    and every bake that used it is queued again.
  - **Deleted**: removes the artifact and the `.meta`, unregisters the UUID. A file that exists again by then was
    replaced, not deleted, and is handled as Modified.
- `.meta`-only edits are not observed (the watcher ignores `.meta`).
- Change callbacks (`AddChangeCallback`) fire after the batch, outside the database lock (also from `IngestFile`). The
  editor turns them into `AssetChangedSignal` on the MainThread bus; physics stages dirty UUIDs.
- Shader hot reload is a separate path: the renderer's `ShaderWatcher` (see arch/rendering-pipeline.md).

## Import concurrency and quiesce

Importers declare a `Version()` (part of the artifact key when above 1, so a bump re-cooks everything it made) and
whether they `WritesSourceAssets()` (ModelImporter only: extracted materials, textures and clips, role stamps in other
textures' metas). `ShaderImporter` folds the Slang release into its version, so a compiler upgrade re-cooks;
`ModelImporter` is at version 2 (small-scale node transforms, winding of mirrored baked meshes); the others are at
version 1. Artifact-format changes are handled by the serializer's version check instead (see Binary Artifact Format). `EnsureImported` is the one gate every import path goes through:

- **Per-UUID token.** `TryBeginImport` / `WaitWhileImporting`: one writer per artifact; a waiter blocks on that asset
  only (workers yield, the main thread spins). Holding the token means the import is running, never merely queued.
- **Import gate.** Source-writing imports run one at a time, after running cooks drain; a waiting writer holds new
  cooks off, so no cook reads a `.meta` a model import is about to stamp. `RunSourceWrite` runs non-importer
  source-side work (a rebake) under the same gate.
- **Source generation.** `s_SourceGeneration` counts source changes per UUID; an import overtaken by a change cooks
  again (up to 4 attempts), so a stale artifact never survives. A source stamp taken around the cook (`SourceStamp`)
  catches the same change when another process sharing the Library sees it first.
- **Read-only sources.** In a headless capture nothing is written beside the sources (see arch/capture-harness.md);
  `ImportReport::Deferred` counts what an import still owes; a `.mat` that could not be written counts too, and drops the
  model's artifact key so the next load imports it again.
- **Exceptions.** Importer exceptions are caught inside `EnsureImported`: a throw must not unwind across a fiber switch.
- **Quiesce.** During a project switch or shutdown (`JobSystem::Quiesce`), `DropForQuiesce` drops loads and imports of
  project assets; engine-asset work completes. A dropped import leaves the artifact absent, so the asset is dirty again
  when its project next loads.

## Asset types and ingest

`AssetType` is stored in every artifact header, so the enum is append-only.

| Type | Extensions | Importer | Runtime class |
|------|------------|----------|---------------|
| Model | .fbx .obj .gltf .glb .dae .blend .md5mesh | ModelImporter | `Model` |
| Texture | .png .jpg .tga | TextureImporter | `Texture` |
| Material | .mat | MaterialImporter | `Material` |
| PhysicsMaterial | .physmat | PhysicsMaterialImporter | `PhysicsMaterial` |
| Shader | .slang (not `common/`) | ShaderImporter | `Shader` |
| Animation | .anim | AnimationClipImporter | `AnimationClip` |
| Font | .ttf | none | |
| Scene | .luth | none | |
| Environment | .hdr | none (read raw by the IBL bake) | |

`IngestFile` (drag-drop) copies the source into the project's assets folder, copies a model's textures along (glTF:
its buffers and images at their relative paths; FBX/OBJ: images from the model folder and common texture subfolders
into `<model>_Textures/`), mints the `.meta` (`GetOrCreateUUID`), runs `Import` and fires the change callbacks.
`IngestFileAsync` runs the whole ingest as one Low-priority job.

## Importers

| Importer | Input | Process | Output |
|----------|-------|---------|--------|
| **TextureImporter** | .png .jpg .tga | stb decode to RGBA8; role from `.meta` (else inferred from the filename suffix and stamped); role transform (NormalDX, GlossToRoughness); BCn encode per `compression` (auto: BC7, normals BC5) with a stored mip chain, or RGBA8 / RGBA8_Srgb with runtime mips | `[AssetHeader v3][TextureHeader][mip levels]` |
| **ModelImporter** | .fbx .obj .gltf .glb .dae .blend .md5mesh | Assimp (Triangulate, FlipUVs, JoinIdenticalVertices, LimitBoneWeights, CalcTangentSpace always; GenSmoothNormals unless `import_normals` is off; OptimizeMeshes when `optimize_mesh`), axis correction, extracts embedded textures + materials as side-effect, and skinned clips as `<stem>_Animations/<clip>.anim` (first-import UUID derived from model UUID + clip name). Extracted assets live beside the model and are committed with it. Every mesh then goes through the geometry cook (below). Static models keep their node graph, cameras and lights; skinned models keep the skeleton | `[AssetHeader v8][ModelHeader][MaterialUUIDs][per mesh: name, MeshHeader, vertices, LOD 0 indices, LOD table, coarser indices][Skeleton][Clip UUIDs][Nodes][Cameras][Lights]` |
| **MaterialImporter** | .mat (JSON) | Wraps JSON in artifact | `[AssetHeader][JsonSize][JsonData]` |
| **PhysicsMaterialImporter** | .physmat (JSON) | Wraps JSON in artifact | `[AssetHeader][JsonSize][JsonData]` |
| **ShaderImporter** | .slang | Compiles via the in-process Slang session; stage read from the `[shader("...")]` attribute via reflection (the shared `common/*.slang` include modules have no entry point, so the importer skips them). Engine shaders compile without the open project's generated modules: their artifacts outlive the project, and the runtime reload compiles the material-graph variants. Slang crashes when an allocation fails, so `SlangCompiler` first checks for 256 MB of commit memory per compile in flight and otherwise fails the import with an error (the shader stays dirty for the next boot) | `[AssetHeader(v=2)][ShaderHeader{Stage,SpirVSize}][SpirV]` |
| **AnimationClipImporter** | .anim | The source is already the binary clip ModelImporter wrote; the re-cook validates and re-serializes it | `[AssetHeader v1][clip]` |

Font, Scene and Environment have no importer. Importers never touch Vulkan. They run wherever `EnsureImported` is
entered: worker fibers (ImportJob, LoadJob) or the main thread for blocking paths (LoadImmediate, Import). GPU resource
creation is main thread only.

### Texture import: roles, compression, budget

- **Role.** `TextureRole` (Color, NormalGL, NormalDX, LinearData, GlossToRoughness) comes from the `.meta` `role`, else
  is inferred from the filename suffix and stamped with `role_inferred`. A model import (`AutoDetectTextureRoles`) or a
  data-slot bind in the material editor may replace an inferred role; a user-set role is never clobbered.
- **Role transform** at import (NormalDX green flip, gloss inverted to roughness), so shaders decode one canonical
  layout.
- **Compression.** `auto` = BC7, normals BC5 (`TextureCompressor`: bc7enc / rgbcx, mip chain built at import). BC1 and
  BC4 only by explicit override. `none` keeps RGBA8 (RGBA8_Srgb for Color) with runtime blit mips.
- **sRGB by role.** Color stores an `_Srgb` format with mips built in linear light; every other role is UNORM.
- **Mip filter.** Each level is the previous one through stb's default downsampling filter, Mitchell: 0.63 of a wave at three
  quarters of the new level's limit survives, a Kaiser filter keeps 0.88. Normal maps are averaged per channel, without
  renormalising. Why that stays: [texture-detail.md](../quality/texture-detail.md).
- **Budget.** At finalize, `TextureBudget::Reserve` may skip the top mips of a BCn chain (an offset into the stored
  chain) to stay under the VRAM texture budget.

### Model import: texture resolution, bakes, side outputs

- **Extracted ids** (`.mat`, `.anim`) derive from the model's id and the file's name (`MetaFile::Derive`), whoever meets
  the file first: the import, the project scan or the watcher. Losing the files and sidecars therefore gives the same ids
  back. That holds for files first made this way; one that already had a random id keeps it in its sidecar, and loses it
  with the sidecar. A file the user moved or renamed keeps its id (a new file in its place gets another), and two models
  sharing a stem in one folder make the scan fall back to a random id. A `.mat` on disk counts as existing whether or not
  the database has registered it.
- **Textures stay in the project.** A source can name files by absolute path (FBX does), and the author's folder may
  still exist. An id minted there dies with the session, since the project scan never sees the file; the same holds
  for a project file in a format the scan does not register (`.bmp`, `.jpeg`, `.psd`). `TextureAdopter` finds the project
  file that stands for it, by content and never by name: the copy whose `.meta` records this source (`adopted_from`, a
  hash, so no author path is stored), a project texture with the same bytes, else a new copy in `<model>_Textures/`,
  suffixed when the name is taken and converted to PNG when the format needs it. A recorded copy may be edited and is
  still found; a source that changed comes in as a new copy. A file that does not decode as an image is never copied,
  and the search goes on for a usable one by name.
- **Texture resolution.** `ResolveTexturePath` (`importers/TextureResolver.h`) tries nine strategies, widening from
  exact-local (direct, filename in parent, common sibling dirs, recursive, extension swap, case-insensitive) to
  project-wide (exact filename, stem, fuzzy) through `ProjectTextureIndex`. `ConventionAutoBind` binds textures to a
  material the source exported bare, by material or model name plus a role suffix.
- **Auto-bind rule.** `ConventionAutoBind` never runs on glTF (its bindings are explicit); elsewhere it needs the
  material's name in the texture stem (the model's name stands in only for a single-material model), and every binding
  it makes is listed in `ImportReport::AutoBound`.
- **Base colour factor.** glTF multiplies it with the map. FBX and Collada connect the map in the colour's place, and a
  name-bound map was unknown to the source, so both get factor 1. An OBJ `Kd` is kept unless it is black.
- **glTF material keys.** Factors (multiplied with their maps in the decode), `KHR_materials_ior` -> `ior`,
  `_transmission` + `_volume` -> `transmission`, `thickness`, `thinWalled` (no volume = thin), `attenuation`,
  `_clearcoat` -> `clearcoat`, `clearcoat_roughness`, `_specular` -> `specular` (factor x colour luminance, above 1 when
  the colour lifts F0; the shader caps F0 at 1), `_emissive_strength`, `normalTexture.scale` -> `normal_scale`, `occlusionTexture.strength` -> `occlusion_strength`.
  Extension textures and `KHR_texture_transform` are not supported and land in the report as degraded. Spec-gloss is
  converted only for `KHR_materials_pbrSpecularGlossiness` (factor-only materials by the same solve on constants) or a
  specular map named as gloss; any other specular map is reported, never folded into the base colour.
- **glTF JSON.** `GltfSource` reads the file's JSON beside Assimp, which drops `_specular` when its factor is 0, reads a
  bare `_emissive_strength` as 0 and skips extensions it does not know. Assimp numbers materials by first use, not by
  their place in the file: `GltfSource` repeats that walk, checks it against the names, and falls back to unique names.
  Every other extension, on a material or declared by the file (anisotropy, unlit, variants), is reported as degraded.
  A file whose JSON does not parse as UTF-8 imports on Assimp's values, with a warning.
- **Emission.** glTF multiplies map and factor, and the factor defaults to 0, so a map alone emits nothing. In other
  formats the map stands in the colour's place and emits at full. The emissive map follows its UV set (0 or 1).
- **Transforms.** `DecomposeTransform` (the inverse of `ComposeTransform`) also takes scales glm calls singular (under
  0.0049 uniform) and zero-scaled axes. A transform baked into vertices (skinned models) that mirrors also swaps the
  winding and the tangent sign; unbaked meshes leave that to the instance's determinant at draw time. A clip shows
  joint x offset x vertex, where the mesh node cancels out: when only one of node and skeleton mirrors, the mesh is
  baked into the skeleton's rest pose instead of the node's space (`SkinnedMeshSpace`).
- **Samplers.** A glTF sampler is stamped into the texture's `.meta` (per-axis wrap, nearest/linear filters) once
  (`sampler_imported`; a later inspector edit survives reimport). Samplers are per image, so an image the source samples
  two ways gets a copy per extra sampler (`<stem>_s<key>` in `<model>_Textures/`).
- **Report.** `ImportReport` lists unresolved and degraded textures, and the texture ids any of the model's materials
  names that no asset has (`DeadId`); the editor's remap dialog reads it and re-runs the
  import with user-picked paths.
- **Bakes.** `TextureBaker` packs separate roughness + metalness maps into one metal-rough map, or converts
  specular-glossiness to metal-rough. Each bake writes a real PNG beside the model and its recipe (`bake`) into the
  `.meta`; `Rebake` redoes it under `RunSourceWrite` (see Identity and bakes).
- **Side outputs** beside the model: `.mat` files (create-once unless `RefreshMaterialsOnReimport`, which rewrites only files whose text changes), extracted
  textures, and `<stem>_Animations/*.anim` (skipped when `ExtractClipsAsSeparateAssets` is off).
- **Settings.** `ModelImportSettings` (`.meta` keys): scale, up axis, axis bake, skin mesh transform, recalculate
  normals, wind-deformable, cameras / lights, clip extraction, role detection, convention auto-bind, material refresh,
  physics bake.

### Geometry cook

`GeometryCook::Cook` (`resources/importers/GeometryCook.cpp`, meshoptimizer 1.3, vendored MIT) runs on every imported
mesh after the wind-deformable flag is known:

- **Order.** `meshopt_optimizeVertexCache` then `meshopt_optimizeVertexFetch` (unused vertices dropped). Attributes,
  tangents included, are untouched.
- **LODs** (rigid meshes of 32+ triangles only; skinned and wind-deformable keep LOD 0 because their BLAS is refit per
  mesh). Each level simplifies LOD 0 (not its predecessor) to half the previous target with
  `meshopt_simplifyWithAttributes` (normal weight 1), `LockBorder` (submeshes of one model share split borders: no
  cracks), `ErrorAbsolute` and `ErrorClamped` (the error is in mesh units, attribute error clamped to the positional
  scale, so the runtime scales it by the instance and projects it to pixels). Up to 4 extra levels, each capped at an
  error of 5 % of the mesh extent; the chain stops when a level removes less than 15 % of its predecessor. Errors are
  made monotone.
- **Storage.** `MeshData::Indices` stays LOD 0 (physics, the emissive gatherer and picking read full detail);
  `LodIndices` holds the coarser levels and `Lods` the `{firstIndex, indexCount, error}` table. The GPU index buffer is
  LOD 0 followed by the rest; the vertices are shared.

## Binary Artifact Format

All artifacts start with `AssetHeader { magic='LUTH', version, type }`, then type-specific headers with dimensions,
counts or sizes, then raw data. See `AssetSerializer.h` for exact layouts. Versions: Texture 3 (BCn payload + mip
count; Color role stored as an sRGB format), Model 8 (cooked order + LOD table), Shader 2 (single stage), Animation 1;
Material and PhysicsMaterial are unversioned JSON wrappers. A loader that rejects a version triggers one forced
re-import under the same UUID. Artifacts are written atomically (tmp + rename). Version history:
arch/version-glossary.md.

## Supporting Systems

### IOThread
- `IOThread` (`jobs/`) is not on the artifact load path; asset loads read on the worker fiber
- It serves fire-and-forget writes (`WriteFile`: autosave, material save, thumbnails) and callback reads (`ReadFile`:
  emissive maps for their per-triangle means); 64 callback slots

### FileWatcher
- Polling thread (1 s, recursive mtime scan, Created / Modified / Deleted)
- Two instances: AssetDatabase's (project root + engine assets; drained on the main thread by `ProcessPendingChanges`,
  see Change detection) and the renderer's `ShaderWatcher` (Modified only, shader hot reload, drained by
  `RenderingSystem::Update`)

## Directory Structure

```
luth/                        ← engine (always available)
├── assets/                  ← engine-internal assets
│   ├── fonts/
│   ├── models/
│   ├── physics_materials/
│   ├── shaders/
│   ├── styles/
│   └── workspaces/
├── Library/
│   ├── Artifacts/           ← engine artifacts keyed by UUID
│   └── State.json           ← engine artifact key map
└── source/                  ← engine source code

<project>/                   ← user project (loaded via ProjectLauncher)
├── <name>.luthproj          ← project definition file (JSON)
├── assets/                  ← project source files + .meta sidecars
│   ├── models/
│   ├── textures/
│   ├── materials/
│   ├── physics_materials/
│   ├── shaders/
│   ├── fonts/
│   ├── scenes/
│   └── animations/
├── Library/
│   ├── Artifacts/           ← binary .luth files keyed by UUID
│   ├── Generated/shaders/   ← material-graph shaders
│   ├── PipelineCache.bin
│   └── State.json           ← artifact key map
├── Logs/
└── .luth/                   ← editor state, never ingested
    ├── render.json
    ├── autosaves/
    ├── thumbnails/
    └── scene_views.json
```

## .luthproj File

```json
{
  "name": "MyProject",
  "version": "<engine version>"
}
```

`"version"` is written as the engine version that created the project. Discovered via CLI arg, drag-drop, or the
Project Launcher. The engine walks up from CWD to find the `luth/` engine root, but the project root is always
explicitly selected.
