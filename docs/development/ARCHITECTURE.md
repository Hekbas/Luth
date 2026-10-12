# Luth Engine — Architecture Reference

> For progress tracking and upcoming work, see [`ROADMAP.md`](ROADMAP.md).

---

## Design Philosophy

1. **No OS blocking on worker threads.** Fibers yield to the scheduler; OS threads always stay busy.
2. **No `thread_local` for job state.** Fiber Local Storage (FLS) carried in `JobContext`. Documented deviation: `jobs/JobSystem.cpp` keeps three per-OS-thread `thread_local` flags (worker index, main-thread and pool-worker flags); they identify the OS thread, which a fiber switch does not change.
3. **No `std::mutex` in the hot path.** Spin-locks (< 100 cycles) or lock-free structures only. Documented deviations: per-frame asset resolution (`AssetManager::GetAsset` locks `s_AssetMutex`, called from `DrawListBuilder`; `AssetHandle<T>` is the lock-free path for new consumers) and the Jolt job adapter (`LuthJobSystemForJolt` locks on every Jolt job add and finish).
4. **No `new`/`delete` in gameplay/render.** Use `LinearAllocator` (frame) or `TaggedPageAllocator` / `GPUTaggedPageAllocator` (tagged lifetime — Onion/Garlic split).
5. **No `VkRenderPass`/`VkFramebuffer`.** Dynamic Rendering only (`vkCmdBeginRendering`).
6. **No `vkWaitForFences` on the frame path.** Timeline Semaphores; per-frame completion via `VulkanBackend::IsFrameComplete`. Documented deviation: `VulkanContext::ImmediateSubmit` fence-waits; it serves blocking one-shots outside the frame graph (init and resize transitions, IBL bakes, readbacks, captures).
7. **Pipelined execution.** Game(N) | Render(N-1) | GPU(N-2). Game and render stages run concurrently on worker fibers; handoff via `RenderSnapshot` captured at the end of the game stage. See [`arch/frame-pipeline.md`](arch/frame-pipeline.md).
8. **Main thread never runs jobs.** It owns the OS message pump, the `EventBus` and `MainThreadPump` drains, swapchain acquire, the editor UI frame, asset scheduling (`AssetManager::Update` / `ImportDirty`), the sky/IBL bake sync and picking; it dispatches the Game and Render stages and spins on their counters. Per-view submit and present run inside the render stage.

> For detailed fiber hazard analysis (V1-V6 vulnerability mitigations), see [`arch/fiber-system.md`](arch/fiber-system.md).

At any frame `T`, three stages overlap, each one frame behind the last:

```text
time ──►
              ┌──────────┬──────────┬──────────┬──────────┐
   CPU game   │ N        │ N+1      │ N+2      │ N+3      │
              ├──────────┼──────────┼──────────┼──────────┤
   CPU render │ N-1      │ N        │ N+1      │ N+2      │
              ├──────────┼──────────┼──────────┼──────────┤
   GPU exec   │ N-2      │ N-1      │ N        │ N+1      │
              └──────────┴──────────┴──────────┴──────────┘
```

Game (N) updates transforms and animation, then freezes a `RenderSnapshot` POD into the frame's arena. Render (N-1) reads the previous snapshot, builds the render graph, records per-pass command buffers in parallel, and submits. GPU (N-2) executes what was submitted before. The frame boundary is the snapshot, not shared mutable state.

---

## Build Targets

The engine and editor are separate static libs; the tool, test and sample executables link the engine alone:

| Target | Kind | Links | Contents |
|--------|------|-------|----------|
| `Luth.lib`    | StaticLib  | —             | Engine only — no ImGui panels, no editor classes |
| `Luthien.lib` | StaticLib  | Luth          | Editor — panels, inspectors, commands, style, widgets, `LuthienEditorHooks` impl |
| `Luthien.exe` | ConsoleApp | Luth, Luthien | Premake project `Runtime`, thin runtime at `runtime/`: `LuthienApp` subclass; `CreateApp()` installs editor hooks before app ctor |
| `LuthShot.exe` | ConsoleApp | Luth | Headless offscreen capture + frame-time benchmark at `tools/luthshot/`; installs no editor hooks |
| `LuthTests.exe` | ConsoleApp | Luth | doctest suite at `tests/` |
| `JobSysProof.exe` | ConsoleApp | Luth | Jolt job-adapter stress sample at `samples/physics_smoke/` |

Engine → editor calls route through the nullptr-safe `Luth::EditorHooks` interface in `luth/core/EditorHooks.h`. A runtime-only host can link `Luth.lib` alone; every engine-side hook call short-circuits when the registry is empty.

## System Hierarchy

```text
[Luth Engine — Luth.lib]
 │
 ├── [Core]
 │    ├── JobSystem .............. N:M fiber scheduler (FLS, Chase-Lev, MPMC); frame queue + capped background queue (`Priority::Low`), `Quiesce()` drain at shutdown and project switch
 │    ├── MainThreadPump ......... Worker-to-main-thread callback hop, drained once per frame
 │    ├── Memory ................. TaggedPageAllocator (CPU) + GPUTaggedPageAllocator (GPU) + LinearAllocator
 │    ├── IOThread ............... Dedicated OS thread for disk I/O
 │    ├── App .................... Two-phase init: Engine boot → Project load
 │    ├── EntryPoint, Version, FrameData, RenderSnapshot, UUID, ProjectFile, EditorHooks, ImGuiItemHooks (ImGui test-engine item hooks), DebugDraw, HarnessSpec, BuildConfig .. (core/ root)
 │    ├── types/                 LuthTypes (primitives), LuthMath (Vec/Mat/Quat aliases + `Math::` facade + Assimp/AABB/Frustum), TypeTraits (IsGLMVector/Matrix)
 │    ├── diagnostics/           Log, LogFormatters (fmt + ostream<< Vec3/Mat4), JsonLogSink, StackTrace, Profiler
 │    └── time/                  Time, Timer
 │
 ├── [Events]
 │    └── EventBus ............... Deferred queue-swap dispatch on MainThread/RenderThread buses (AppEvent, KeyEvent, MouseEvent, FileDropEvent)
 │
 ├── [Platform]
 │    ├── Window / WinWindow ..... GLFW window + Win32 dark-mode title bar
 │    ├── Input .................. Keyboard/mouse state (queries editor capture via EditorHooks)
 │    └── FileDialog ............. Native open/save dialogs
 │
 ├── [Renderer (Vulkan 1.3 + hardware RT)]
 │    ├── RenderPipeline ......... Orchestrator: holds the subsystem instances, dispatches Init/Shutdown/Update/Add*Pass in dependency order, owns SceneResources, per-view ViewResources (RT/denoise/volumetric atlases + ViewHistory), the named-texture registry and shader-reload dispatch
 │    ├── rendergraph/ ........... RenderGraph (DAG compile → barrier inject → cull → execute) + RenderResourceCache; capture side: FrameCapture, ArchivedImage, IArchiveSink, FrameEventTree, RenderGraphSnapshot
 │    ├── subsystems/ ............ Per-Set / per-feature lifecycle hosts. Raster: Global, Lighting, Geometry (+ GeometryCulling: two-pass HZB occlusion), GTAO, Transparency (sorted + OIT), PostProcess, EditorOverlays, Skinning, DebugDraw. RT: Rt (BLAS/TLAS), RtRestir (DI), RtRestirGi (GI), Reflections, PathTrace. Denoise/atmos: SvgfDenoiser (IDenoiser), Volumetric. Gate: SlangParityGuard (bindless SPIR-V codegen check)
 │    ├── GPUScene ............... Persistent per-entity GPU slots + LOD selection shared by raster draws and TLAS instances
 │    ├── SceneResources ......... Scene-global persistent GPU buffers (reserved tags, AsyncCompute-only access)
 │    ├── ViewHistory ............ Per-view history validity and reset reasons for every temporal consumer
 │    ├── RenderBackend .......... Abstract GPU API surface (acquire, per-view graphics-A / compute / graphics-B submit)
 │    ├── FrameTargets ........... SceneColor / SceneDepth / slim G-buffer (normal/roughness/motion/matID/specularF0) / EntityID / LDROutput / Selection {mask,depth}
 │    ├── DrawListBuilder ........ ECS walk → opaque/cutout/transparent buckets
 │    ├── TaaJitter / QueueRecorders / CameraParams / PhotometricUnits .. per-view Halton jitter, per-queue cmd recorders, camera POD, emitter units contract
 │    ├── Backend (backend/vulkan/) VulkanContext (RT extensions + PFN cache), VulkanBackend, TimelineSemaphore, GeometryPool (pooled model VB/IB), TlasBuilder + VulkanAccelerationStructure, UploadContext, GPUTimerPool, PipelineCache, CommandAllocatorPool, Aftermath
 │    ├── lighting/ .............. LightGatherer, LightSlotTable, EmissiveLightGatherer, FogVolumeGatherer, IBLPrecompute, SkyExtraction, LtcTable, LightTypes
 │    ├── resources/ ............. Texture, TextureBudget (VRAM ledger + load-time mip cap), Mesh, MeshLod, Model, Buffer, Skeleton, AnimationClip, BoneMatrixBuffer (Set 4)
 │    ├── material/ .............. Material, MaterialSystem (GPUMaterialData SSBO, Set 2), MaterialGraph + MaterialGraphCodegen (node graph to Slang), MaterialLayoutGuard
 │    ├── shader/ ................ Shader, ShaderCompiler, SlangCompiler, ShaderLibrary, ShaderWatcher (hot-reload service owned by RenderPipeline)
 │    ├── pipeline/ .............. PipelineManager (lazy variant creation, disk-persisted VkPipelineCache, keyed by shader+mode)
 │    ├── settings/ .............. GTAO, PostProcess, Volumetric, Restir (DI), RestirGi, Svgf, Reflections, PathTrace, EmissiveLight, Transparency, Geometry, Memory, Wind, ViewRender, HarnessRender, SlangParity; RenderSettingsIO (persistence)
 │    ├── draw/ .................. DrawCommand (GPUObjectData), DrawList
 │    ├── passes/ ................ ImGuiPass (remaining standalone pass; the rest moved into subsystems/)
 │    ├── debug/ ................. FrameDebuggerContext (preview textures + blit pass + per-draw replay-then-copy + depth archive blit)
 │    ├── FrameDebugger .......... Archive + state machine (owned by RenderingSystem); render-side infrastructure in debug/FrameDebuggerContext
 │    └── Renderer ............... High-level BeginFrame/EndFrame façade
 │
 ├── [Scene / ECS]
 │    ├── Scene, Entity, SceneSerializer, SceneEnvironment (sky + exposure), ModelReload (re-import remap)
 │    ├── components/ ............ Granular headers (Common, Transform, Camera, Rendering, Lights incl. AreaLight, FogVolume, Physics, Wind, Animation, AnimationController); Components.h umbrella preserved
 │    ├── reflection/ ............ Component registry: field metadata + JSON codec driving serialization, snapshots, inspector, --set
 │    ├── SimulationOrder ........ Game-stage sequence + SimulationMode (Stopped/Running/Step), shared by App and the tests
 │    └── SystemRegistry ......... vector<unique_ptr<ISystem>>, Update<T>() dispatch
 │         ├── TransformSystem ... Parallel level-based hierarchy propagation
 │         ├── PlayerControllerSystem .. CharacterController input stub
 │         ├── PhysicsSystem ..... Jolt step, interpolated write-back
 │         ├── AnimationSystem ... Fiber-parallel keyframe sampling, bone matrices to BoneMatrixBuffer, bone attachments; the skinning dispatch runs in SkinningSubsystem
 │         ├── CameraSystem ..... Active scene camera to view (ResolveView) for runtime, Game panel and capture; cached matrices for gameplay
 │         ├── DebugGizmos ...... Game-stage editor gizmo producer
 │         ├── LightingSystem ... Light, emissive and fog-volume gathering, called from RenderingSystem (UpdateFor)
 │         ├── RenderingSystem .. ECS→DrawList dispatcher; owns FrameTargets + CameraParams + FrameDebugger + DrawList; invokes RenderPipeline::Execute
 │         └── PickingSystem .... Mouse-pick readback from EntityID buffer; runs post-render
 │
 ├── [Physics (physics/)]
 │    └── Jolt integration: LuthJobSystemForJolt (fiber-backed JPH::JobSystem), ShapeBuilder + ShapeCache, PhysicsMaterial, layers + query, listeners/events, debug renderer
 │
 ├── [Tools (tools/)]
 │    └── ScreenshotHarness (offscreen capture), FrameBenchmark (--bench), ImageMetrics (linear-HDR scoring); driven by LuthShot
 │
 └── [Asset Pipeline (resources/)]
      ├── AssetDatabase .......... Two-phase: InitEngine() → LoadProject()
      ├── AssetManager ........... Async loading (background priority), GPU upload queue, GC, reload without vacancy (RequestReload → Publish)
      ├── AssetHandle<T> ......... Typed UUID handle, lock-free while the cached instance is current
      ├── importers/ ............. Model (+ GeometryCook LODs), Texture (+ TextureCompressor BCn, TextureBaker, TextureResolver), Shader, Material, AnimationClip, PhysicsMaterial
      ├── FileWatcher, MetaFile, AssetSerializer
      └── FileSystem ............. Dual-root: engine assets + project assets

[Luthien Editor — Luthien.lib, at luthien/source/luthien/]  (details: arch/editor.md)
 │
 ├── Editor, EditorSelection, EditorCamera, EditorSettings, EditorStyle, EditorColors, PlayModeController, Workspace, SceneViewStore, EditorAutoSave, EditorClipboard, EditorSnapshot, MultiEdit
 ├── Bootstrap.h / EditorHooks.cpp ─ InstallLuthienEditorHooks() forwards IEditorHooks → Editor::*
 ├── CommandHistory + commands/ ... Undo/redo: ICommand, entity/component/asset/vector/property commands, compound recording
 ├── ProjectLauncher ............. Startup project selector, recent projects
 ├── panels/ ..................... Scene, Game, Hierarchy, Inspector, Project, Render, MaterialGraph, FrameDebugger, Profiler, Resource, Console, History, EditorSettingsWindow, TextureRemapDialog
 ├── inspectors/ ................. MaterialEditor, ModelViewer, TextureEditor, ShaderEditor, SceneViewer, FontViewer, PhysicsMaterialEditor; ReflectedDrawer + ComponentDrawerRegistry + component_drawers/
 ├── viewport/ ................... ViewportRenderer (scene target in a panel), ViewportOverlays, GizmoController
 ├── events/ ..................... EditorSignals
 ├── control/ .................... Opt-in localhost control channel (--control-port) + UI probe; MCP bridge in tools/mcp/
 └── widgets/ .................... Luth::UI widget library (Widgets, Properties, AssetSlot, ...), Icons (semantic map → Phosphor), ImGuiUtils
```

> For pipelined frame execution details, see [`arch/frame-pipeline.md`](arch/frame-pipeline.md).

---

## Render Graph

Each frame the renderer builds a DAG of passes. A pass declares its reads and writes through a `RenderPassBuilder`; the graph solves pipeline barriers, culls unused passes, and computes resource lifetimes. Passes then execute in topological order, with command-buffer recording parallelized across worker threads.

```cpp
graph.AddPass<GeometryPassData>("GeometryPass",
    [&](GeometryPassData& data, RG::RenderPassBuilder& builder) {
        data.depthTex  = builder.WriteDepth(sceneDepth, ...);
        data.outputTex = builder.Write(sceneColor);
        data.indirect  = builder.ReadIndirectBuffer(indirectBuffer);
    },
    [=](GeometryPassData& data, RG::RenderPassContext& ctx) {
        // record draw commands on ctx.commandBuffer
    });
```

---

## Rendering — Current Baseline

| System | State |
|--------|-------|
| RenderGraph | DAG compile, barrier injection, dead-pass cull; parallel secondary recording on worker fibers, serial primary emission in pass order; graphics-A / async compute / graphics-B queue split |
| Geometry | Clustered Forward+ PBR (Olsson log-slice clusters); slim G-buffer prepass (normal RG16F / roughness R8 / motion RG16F / matID R16U / specular F0 RGBA8); pooled vertex/index chunks (`GeometryPool`), import-cooked discrete LODs |
| Shader | Slang-only stack (one compiler, reflection-driven); Cook-Torrance BRDF shared raster/RT eval via `common/brdf.slang` |
| Material | `GPUMaterialData` SSBO (Set 2), 9 bindless maps + flag bitfield, 176 B std430, JSON `.mat` |
| Shading models | Clear coat, anisotropy, dielectric transmission (IOR + GGX BTDF + Beer-Lambert), Charlie sheen, subsurface scattering (random-walk PT oracle + raster BRDF); present in both raster and path-traced paths |
| Transparency / glass | Sorted or OIT (per-pixel linked list) transparent tier after the fog composite; `transmission > 0` routes a material there in any render mode; screen-space refraction backdrop for closed glass, thin-walled panes pass unbent |
| Surface detail | Parallax occlusion mapping (tangent-space height raymarch) + UV-projected decals; authored in the node graph |
| Lighting | Clustered Forward+: 1 directional + clustered point, spot, rect and disk lights (LTC in raster, sampled exactly in ReSTIR DI and the path tracer); emissive triangles as ReSTIR area lights; stable light slots (`LightSlotTable`); per-view cluster grid + light-index SSBOs (Set 3) |
| Shadows | RT ray-query shadows with coloured glass transmittance (thin-walled and closed volume); per-view sun mask (the raster cascades were retired) |
| RT foundation | KHR ray query + acceleration structure (RT-mandatory); per-mesh BLAS per LOD (static) + skinned refit; TLAS on async compute, rebuilt only when the instance set changes, instance LOD from `GPUScene`; bindless geometry table (`instanceCustomIndex` → BDA deref) |
| RT global illumination | ReSTIR DI (Bitterli 2020) + ReSTIR GI (Ouyang 2021) — device-local reservoir reuse, reconnection Jacobian, demodulated + denoised |
| RT reflections | Stochastic GGX-VNDF specular rays from the slim G-buffer + dedicated specular denoiser; supersedes SSR |
| Denoising | SVGF (Schied 2017) — three channel-parameterized instances (DI / GI / specular) behind an `IDenoiser` interface |
| Path tracing | Reference path-traced mode (`RenderMode::PathTrace`) — rayQuery megakernel, multi-bounce NEE + GGX-VNDF lobe MIS, progressive fp32 accumulation |
| Volumetric fog | Scene height medium (closed form, shared with the path tracer); fog-owned froxel grid: ray-queried inject, temporal filter, integrate, composite + closed-form tail |
| AO | GTAO half-res compute chain (prefilter → horizon integral → bilateral denoise), Jimenez 2016 slice integral |
| GPU culling | Two-pass GPU occlusion culling per view (frustum + HZB from the early prepass depth), compacted per-bucket `vkCmdDrawIndexedIndirectCount`; `GPUObjectData` SSBO (Set 5); LOD by projected error (`GPUScene`) |
| Animation | Fiber-parallel keyframe sampling, GPU skinning via `BoneMatrixBuffer` SSBO (Set 4), SQT blending, crossfade, layered override, root motion |
| AA | TAA (Karis14 YCoCg-clip recipe) + specular AA (Tokuyoshi 2019) |
| Post-processing | HDR (RGBA16F, pre-exposed), bloom, one display transform (`common/color.slang`: scene grade, AgX look None/Punchy, Gamma 2.2 or sRGB encode, peak/paper-white parametrised), vignette, grain, CA |
| Bindless | BDA enabled; Set 1 — 16384-texture array + 32-slot sampler array (UPDATE_AFTER_BIND, partially-bound); integer material/texture indices |
| Shader system | Slang shader assets (`.slang`, staged via reflection, one artifact + UUID); `ShaderLibrary::LoadEngine` routes engine shaders through the asset pipeline; hot-reload via `FileWatcher`; SPIRV-Cross reflection |
| Frame Debugger | GPU timers, pass tree, pipeline state, per-draw replay, texture preview |
| Mipmaps | BCn: import-time mip chain stored in the artifact; uncompressed: `vkCmdBlitImage` chain; per-texture `.meta` settings; `TextureBudget` skips top mips of BCn textures to fit the VRAM budget |
| Texture compression | Import-time BCn via bc7enc/rgbcx; role-based Auto (BC7 color, BC5 normals), transfer-queue level uploads; Color role imports to `*_SRGB` (mips filtered in linear light), data roles stay UNORM |
| Scene serialization | JSON `.luth` format driven by the component registry (byte-stable goldens), native file dialogs |
| Pipeline cache | VkPipelineCache disk persistence + PipelineManager (lazy, keyed by shader+mode) |
| Skybox / IBL | Scene-owned `SceneEnvironment` sky (HDRI Environment asset, nits, yaw via `SkyDir`), sun extracted from the HDRI at bake (one sun: authored light or extracted), equirect to cubemap, irradiance, pre-filtered env, BRDF LUT, split-sum ambient |
| Persistence | `SceneResources` (scene-global persistent GPU buffers, reserved tags) + `ViewHistory` (per-view reset reasons obeyed by TAA, fog, ReSTIR, SVGF and the path tracer) |
| Units / exposure | Photometric emitters (lux, cd, nits; `PhotometricUnits.h`), per-view EV100 exposure with pre-exposure at the emitters, history rescale, one firefly clamp per path with clamped-energy stats |

> For descriptor set layout, pass order, and memory budget, see [`arch/rendering-pipeline.md`](arch/rendering-pipeline.md).

---

## Detailed Architecture References

| Area | File | When to read |
|------|------|--------------|
| Fiber system (V1-V6 mitigations) | [`arch/fiber-system.md`](arch/fiber-system.md) | Working on jobs/core |
| Memory (allocators, tracker, STL gap) | [`arch/memory.md`](arch/memory.md) | Working on allocators or memory budgets |
| Profiling (Tracy + GPUTimerPool) | [`arch/profiling.md`](arch/profiling.md) | Adding instrumentation or chasing perf |
| Vulkan validation layers | [`arch/validation-layers.md`](arch/validation-layers.md) | Vulkan setup, debug callback, build-define overrides |
| GPU crash debugging (Aftermath, device-lost) | [`arch/gpu-crash-debugging.md`](arch/gpu-crash-debugging.md) | Chasing `VK_ERROR_DEVICE_LOST` / GPU hangs |
| Version markers (V1-V6) | [`arch/version-glossary.md`](arch/version-glossary.md) | Reading `Vn` source comments — JobSystem hazards vs asset format versions |
| Rendering pipeline (descriptor sets, pass order) | [`arch/rendering-pipeline.md`](arch/rendering-pipeline.md) | Working on renderer |
| Multi-queue (async compute, queue families) | [`arch/multi-queue.md`](arch/multi-queue.md) | Working on async compute / queue submission |
| Frame pipeline (triple-buffer model) | [`arch/frame-pipeline.md`](arch/frame-pipeline.md) | Working on frame pipeline |
| Asset pipeline (importers, loading, caching) | [`arch/asset-pipeline.md`](arch/asset-pipeline.md) | Working on assets/resources |
| Scene & ECS (components, systems, serialization) | [`arch/scene-ecs.md`](arch/scene-ecs.md) | Working on scene/ECS |
| Animation (clips, skeleton, GPU skinning, blending) | [`arch/animation-system.md`](arch/animation-system.md) | Working on animation |
| Physics (Jolt integration, jobified) | [`arch/physics.md`](arch/physics.md) | Working on physics / colliders |
| Editor (panels, IEditorHooks, selection, UI) | [`arch/editor.md`](arch/editor.md) | Working on editor |
| Capture harness (LuthShot capture, benchmark, image metrics) | [`arch/capture-harness.md`](arch/capture-harness.md) | Measuring or capturing renderer output |
| Editor control channel (MCP bridge) | [`tools/mcp/README.md`](../../tools/mcp/README.md) | Driving the editor from tools |
| Quality records (measured gates per change) | [`quality/`](quality/) | Changing a measured renderer path |
