# Asset Pipeline — Architecture Details

## Overview

UUID-based asset system with two-stage loading (import → deserialize), async-first design, and automatic garbage collection.

## Data Flow

```
Engine Boot (Phase 1):
  FileSystem::InitEngine(engineRoot)  — sets luth/ as engine root
  AssetDatabase::InitEngine(luth/assets/) — registers engine shaders, fonts
  AssetManager::Init()

Project Load (Phase 2, after user selects a project):
  FileSystem::SetProjectRoot(projectRoot) — sets project root + assets path
  AssetDatabase::LoadProject(assets/) — crawls project assets/, assigns UUIDs via .meta
      ↓
  Importer::Import() — source → binary artifact (Library/Artifacts/{uuid}.luth)
      ↓
  AssetSerializer::Deserialize() — artifact → CPU data (AssetData*)
      ↓
  GPU Resource Creation — Texture::Create(), Model::Create(), etc. (main thread only)
      ↓
  AssetManager cache — shared_ptr<Asset> in s_Assets map
```

## Core Components

### AssetDatabase (Static Singleton)
- **`s_Assets`** — `unordered_map<UUID, AssetMetadata>` — main registry
- **`s_PathToUuid`** — reverse lookup (path → UUID)
- **`s_DirtyAssets`** — assets needing reimport (stale artifact hash)
- **`InitEngine(engineAssetsRoot)`** — Phase 1: registers engine-internal assets (shaders, fonts)
- **`LoadProject(projectAssetsRoot)`** — Phase 2: 3-phase scan of project assets (collect → register → cleanup orphaned .meta)
- **`UnloadProject()`** — removes project assets from registry, keeps engine assets intact
- Hash: XOR of file modification time + size, persisted in `Library/State.json`

### MetaFile (.asset.meta JSON sidecar)
```json
{
  "version": 1,
  "uuid": "...",
  "dependencies": ["uuid1", "uuid2"],
  "type_settings": { "generate_mipmaps": true, "wrap_mode": 0, ... }
}
```
- Created alongside each source asset
- Persists UUID across renames/moves
- `type_settings` drives importer behavior (texture filters, mipmap generation, etc.)

### AssetManager (Static Singleton)
- **`s_Assets`** — `unordered_map<UUID, shared_ptr<Asset>>` — in-memory cache
- **`s_LoadingAssets`** — `unordered_set<UUID>` — in-flight async loads
- **`s_UploadQueue`** — `vector<PendingUpload>` — data awaiting main-thread GPU creation

**Loading paths:**
| Method | Thread | Use Case |
|--------|--------|----------|
| `LoadAsync(uuid)` | Worker → main | Preferred. Non-blocking, via JobSystem |
| `LoadImmediate(uuid)` | Main | Editor-only. Blocking, for instant interaction |

**Async flow:** LoadAsync → LoadJob on worker → deserialize artifact → push to UploadQueue → Update() on main thread creates GPU resource → cache in s_Assets. For textures, `Update()` also drains `UploadContext::DrainPendingBinds()` every frame (post-`texture-async-uploads` v2.8.14) — completes the bindless registration for textures whose `VKTexture` ctor submitted an upload but whose fence has now retired. Decouples descriptor-write from upload-completion, eliminating the per-texture `vkWaitForFences` stall that previously dominated `AssetManager::Update`.

**GC:** `Trim()` runs every 2 seconds. Evicts assets where `use_count == 1` and stale > 5 seconds. Scene holds shared_ptrs via `HoldAsset()` to prevent eviction of in-use assets, and an `AssetHandle` pins what it holds.

**Handles.** `AssetHandle<T>` (`resources/AssetHandle.h`) is a persistent typed reference: the UUID is the identity, the resolved instance is cached and returned with no lock while it is current, re-resolved after a reload (the old instance is marked superseded), and a load is requested when nothing is resident. AnimationSystem holds its model and clip through handles; per-frame consumers that resolve by UUID (renderer) keep working across reloads because the cache entry is never vacant.

**Reload without a vacancy.** A source change to a resident (or loading) asset calls `RequestReload(uuid)` (file watcher, editor Apply, a model import stamping a texture role) instead of evicting it. The live instance keeps serving; a reload load carrying a ticket re-cooks if needed and loads; `Update` drops any load whose ticket is stale before it creates anything (a plain load that read the pre-change artifact, a reload superseded by a newer change). A **Material** is then assigned in place (the renderer's material slots hold that instance by UUID). Other types wait in a publish list until their GPU uploads retire (a texture's bindless slot is assigned, a model's buffers are resident), then `Publish` swaps them under the same UUID, marks the old one superseded and keeps it alive 4 frames (Render(N-1) and frames in flight). A reloaded graph material is lowered again (`MaterialGraphCodegen::GenerateAndCompile`): shaders are keyed by graph structure, so a changed graph compiles a new one and constant-only edits reuse it. Each reload bumps the UUID's `Asset::Generation` (a published replacement carries its predecessor's count + 1). Render rows capture the model's generation, and every render-side model lookup goes through `ResolveRowModel`, so the one render after a model swap (its rows were captured a frame earlier) skips that model's rows rather than drawing a mesh index against the new topology; the TLAS and path-tracer reset hashes and the emissive triangle hash fold the generation in, and emissive texture averages are re-read when their texture's generation moves. Reload listeners (`AddReloadListener`) run on the main thread before the game stage. When a reload changes a model's mesh list, App applies `ModelReload::Apply` to the active scene: every renderer moves to its mesh's index in the new model (matched by name, then rank among equal names), a renderer whose mesh is gone draws nothing (`ModelReload::k_NoMesh`) and takes the mesh back if it returns, and placements new in the import (a mesh at a node) join each instance with the model's default material (instances are recognised by walking the hierarchy against the previous node tree; one renamed or regrouped by hand is reported and skipped). A renderer keeps its material. The editor marks the scene dirty and drops the undo history (its entries name the old indices); a reload during Play is replayed on the scene Stop restores. Known gaps: scenes not open keep their old mesh indices until re-instantiated; mesh colliders keep theirs.

**Identity and bakes.** `AssetDatabase::GetOrCreateUUID` checks, mints (`MetaFile::Create`) and registers under one lock; every importer site that may meet a new path uses it, so concurrent imports never mint two UUIDs for one path. A baked map (TextureBaker) stores its recipe in its `.meta` (`bake`: kind, name, input UUIDs, factors) and lists its inputs as dependencies. An edit to an input, or an input found newer than its bake at project scan, re-runs the recipe on a background job under the import gate (`TextureBaker::Rebake`), without re-importing the model that first made it (whose create-once material path would not re-bake). Bakes written before recipes are not tracked until their model next re-bakes them.

**Cook ordering.** Importers declare a `Version()` (part of the artifact key when above 1, so a bump re-cooks everything it made) and whether they `WritesSourceAssets()` (ModelImporter: extracted materials, textures and clips, role stamps in other textures' metas). `EnsureImported`, the one gate every import path goes through, runs source-writing imports one at a time, waits for running cooks to drain before one starts and holds new cooks off while it runs, so no cook reads a `.meta` a model import is about to stamp. A source change that lands while its import runs bumps a per-UUID generation and the import cooks again, so a stale artifact never survives.

### FileSystem (Static)
- **Dual-root architecture:**
  - `s_EngineRoot` / `s_EngineAssetsRoot` — engine shaders, fonts (luth/assets/)
  - `s_ProjectRoot` / `s_AssetsRoot` — user project assets (set when project is loaded)
- **`InitEngine(engineRoot)`** — Phase 1: sets engine root only
- **`SetProjectRoot(projectRoot)`** — Phase 2: sets project root, creates base directory structure
- **`HasProject()`** — returns whether a project is currently loaded
- **`ResolveAsset(relative)`** — searches project assets first, falls back to engine assets
- `ClassifyFileType(path)` — extension → AssetType mapping
- Type info: directory name, extension, UI color per asset type

## Importers

| Importer | Input | Process | Output |
|----------|-------|---------|--------|
| **TextureImporter** | .png/.jpg/.tga | stb_image → RGBA8 pixels, reads .meta settings | `[AssetHeader][TextureHeader][pixels]` |
| **ModelImporter** | .fbx/.obj/.gltf/.dae | Assimp (triangulate, normals, tangents, flip UVs), axis correction, extracts embedded textures + materials as side-effect, and skinned clips as `<stem>_Animations/<clip>.anim` (first-import UUID derived from model UUID + clip name). Extracted assets live beside the model and are committed with it. Every mesh then goes through the geometry cook (below) | `[AssetHeader][ModelHeader][MaterialUUIDs][Meshes]` |
| **MaterialImporter** | .mat (JSON) | Wraps JSON in artifact | `[AssetHeader][JsonSize][JsonData]` |
| **ShaderImporter** | .slang | Compiles via the in-process Slang session; stage read from the `[shader("...")]` attribute via reflection (the shared `common/*.slang` include modules have no entry point, so the importer skips them) | `[AssetHeader(v=2)][ShaderHeader{Stage,SpirVSize}][SpirV]` |

All importers run on worker threads (no Vulkan access). GPU resource creation happens on main thread only.

### Geometry cook

`GeometryCook::Cook` (`resources/importers/GeometryCook.cpp`, meshoptimizer 1.3, vendored MIT) runs on every imported
mesh after the wind-deformable flag is known:

- **Order.** `meshopt_optimizeVertexCache` then `meshopt_optimizeVertexFetch` (unused vertices dropped). Attributes,
  tangents included, are untouched.
- **LODs** (rigid meshes of 32+ triangles only; skinned and wind-deformable keep LOD 0 because their BLAS is refit per
  mesh). Each level simplifies LOD 0 (not its predecessor) to half the previous target with
  `meshopt_simplifyWithAttributes` (normal weight 1), `LockBorder` (submeshes of one model share split borders: no
  cracks), `ErrorAbsolute` and `ErrorClamped` (the error is in mesh units, attribute error clamped to the positional
  scale, so the runtime scales it by the instance and projects it to pixels). Up to 4 extra levels; the chain stops at
  less than 15 % reduction or 5 % of the mesh extent. Errors are made monotone.
- **Storage.** `MeshData::Indices` stays LOD 0 (physics, the emissive gatherer and picking read full detail);
  `LodIndices` holds the coarser levels and `Lods` the `{firstIndex, indexCount, error}` table. The GPU index buffer is
  LOD 0 followed by the rest; the vertices are shared.

## Binary Artifact Format

All artifacts start with `AssetHeader { magic='LUTH', version, type }`. Most assets use `version=1`; Model is `version=8` (V8: cooked order + LOD table after each mesh's indices; older
versions are rejected and re-imported under the same UUID); Shader uses `version=2` (single-stage: V1 paired `.vert+.frag` artifacts are rejected on load and re-imported). Type-specific headers follow with dimensions, counts, or sizes, then raw data. See `AssetSerializer.h` for exact layouts.

## Supporting Systems

### IOThread
- Dedicated OS thread for blocking file I/O
- Pre-allocated ring of 64 callback slots (no malloc in hot path)
- Request → read file → dispatch IOCallbackJob to JobSystem

### FileWatcher
- Dedicated OS thread, polls every ~1 second
- Detects file creation/modification/deletion via mtime comparison
- Callbacks trigger a re-cook and an in-place reload (`AssetManager::RequestReload`) or shader hot-reload

## Directory Structure

```
luth/                        ← engine (always available)
├── assets/                  ← engine-internal assets
│   ├── shaders/             ← PBR, shadow, post-processing shaders
│   └── fonts/               ← editor fonts + icons
└── source/                  ← engine source code

<project>/                   ← user project (loaded via ProjectLauncher)
├── <name>.luthproj          ← project definition file (JSON)
├── assets/                  ← project source files + .meta sidecars
│   ├── models/
│   ├── textures/
│   ├── materials/
│   ├── scenes/
│   └── shaders/
└── Library/
    ├── Artifacts/           ← binary .luth files keyed by UUID
    └── State.json           ← artifact hash map
```

## .luthproj File

```json
{
  "name": "MyProject",
  "version": "0.1"
}
```

Discovered via CLI arg, drag-drop, or the Project Launcher. The engine walks up from CWD to find the `luth/` engine root, but the project root is always explicitly selected.
