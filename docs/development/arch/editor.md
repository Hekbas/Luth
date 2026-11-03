# Editor — Architecture Details

## Overview

ImGui-based editor with modular panel architecture, docking layout, asset drag-drop, and ImGuizmo gizmos. Renders as an ImGui pass at the end of the render graph.

Editor code lives in its own static library `Luthien.lib` at `luthien/source/luthien/`. The engine (`Luth.lib`) has no `luthien/...` includes: it reaches the editor only through the `IEditorHooks` interface.

## Editor Integration via `IEditorHooks`

The engine calls into the editor through a nullptr-safe hook registry declared in `luth/core/EditorHooks.h`:

```cpp
namespace Luth::EditorHooks {
    void Register(IEditorHooks* hooks);
    IEditorHooks* Get();  // nullptr in runtime-only builds
}
```

### Hook surface

| Method | Called from | Purpose |
|---|---|---|
| `Init(Window*)` + `SetActiveScene(scene)` / `Shutdown()` | `App::App` / `App::Close` | Editor lifecycle |
| `BeginFrame()` / `Render()` / `EndFrame()` | `App::Run` | Per-frame ImGui pump |
| `OnFrameRendered()` | `App::Run`, after the render stage (the picking readback point) | Control-channel frame captures and shader reloads |
| `WantCaptureKeyboard()` / `WantCaptureMouse()` | `Input::IsKeyPressed` / mouse polling | Gates input when ImGui has focus |
| `GetPlayState() -> PlayState` | `App::Run` | Feeds `SimulationOrder::ResolveMode`; systems never read editor state themselves |
| `ConsumeStepRequest() -> bool` | `App::Run` | Frame-step in Paused mode (one-shot) |
| `GetViewportState(EditorViewportState&)` | `App::Run` (game-stage prep); `PhysicsSystem` (debug draw toggles) | Snapshot editor camera, selection, overlay and debug toggles |
| `OnProjectChanged()` | `App::LoadProject` | Reload panels, refresh project-aware state |
| `SaveSettings()` | `App::LoadProject`, before unloading the old project | Persist editor + render settings |
| `RequestClose()` / `ConsumeQuitRequest()` | `App::OnWindowClose` / `App::Run` | Defer window close behind the unsaved-changes prompt |
| `GetProjectCurrentDir()` | `App::OnFileDrop` | Drop target folder for file ingestion |
| `OnFrameDebuggerNotice(string)` | `FrameDebuggerContext` | Logs an Editor-channel notice (shows in the Console panel) |
| `ShowProjectLauncher()`, `HasPendingProject()`, `ConsumePendingProject()`, `AddRecentProject(...)`, `HideProjectLauncher()`, `SetPendingProject(path)` | `App::App`, `App::Run`, `App::LoadProject`, `App::OnFileDrop` | Pending-project handoff and recents |

`LuthienEditorHooks` in `luthien/source/luthien/EditorHooks.cpp` implements the interface by forwarding each call to `Editor`, `ProjectLauncher`, `EditorSelection` and `PlayModeController` (play state and step requests); `GetViewportState` also reads `ScenePanel`'s `EditorCamera` and `EditorSettings`. `runtime/source/LuthienApp.cpp::CreateApp` calls `InstallLuthienEditorHooks(argc, argv)` (which also parses `--control-port`) *before* `App::App()` runs, so the hook is live from the first engine call onward.

A runtime-only build that skips linking `Luthien.lib` leaves the registry empty and every engine-side `if (auto* h = EditorHooks::Get())` short-circuits cleanly.

### `PlayState`

```cpp
enum class PlayState { Editing, Playing, Paused };
```

The engine reads this per-frame and computes `m_RunGameSystems` — gameplay systems (`AnimationSystem`, `PlayerControllerSystem`) only tick when the result is true:

```
m_RunGameSystems = !haveEditor
                || (playState == Playing)
                || (playState == Paused && stepThisFrame)
                || (playState == Editing && viewState.previewAnimationInEditor);
```

The frame debugger's Frozen state also clears `m_RunGameSystems`. App then derives one `SimulationMode` per
frame (`SimulationOrder::ResolveMode`) and pushes it to physics with `PhysicsSystem::SetSimulationMode`:

| `SimulationMode` | When |
|---|---|
| `Stopped` | Editing, Paused without a step request, or the frame debugger is Frozen |
| `Step` | Paused with a step request: exactly one fixed physics step |
| `Running` | Playing, or no editor registered |

Physics obeys the mode and reads no editor state itself. In `Stopped` bodies still exist, debug draw still
renders and lifecycle queues still drain (colliders can be authored without entering Play), but the
simulation does not advance. See [scene-ecs.md](scene-ecs.md) and [physics.md](physics.md).

### `EditorViewportState`

Per-frame snapshot of editor-owned view state, filled by `GetViewportState` and copied into `CameraParams` by
`App::Run`: the editor camera (`view`, `projection`, `position`, `nearZ`, `farZ`, and `historyReset` on a
camera cut from `EditorCamera::ConsumeCut`), selected entities (outline + gizmo), outline and grid params,
in-world gizmo scopes (lights, cameras, bounds, bones, fog, wind; Selected/All) and palette,
`previewAnimationInEditor`, and physics debug toggles (shapes/AABBs/CoM per Selected/All scope + color mode +
alpha + segment count). Default-constructed in a runtime build (no camera, empty selection).

## Core (Editor.h/.cpp)

**Lifecycle:** `Init(Window*)` → `BeginFrame()` → `Render()` → `EndFrame()` → `Shutdown()`

- Creates ImGui context with GLFW + Vulkan backends
- Enables docking and viewports
- Loads fonts (main + Phosphor icons; Regular merged into main, standalone Regular/Fill weights)
- Creates and registers all panels

**Two-phase startup:**
- Phase 1: Editor initializes with ImGui + panels. No project needed. ProjectPanel shows "No project loaded".
- Phase 2: When a project is loaded via `Editor::OnProjectChanged()`, panels refresh, settings reload, and the editor enters normal operation.

**Scene management:** `NewScene()`, `OpenScene(path)`, `SaveScene()`, `SaveSceneAs()`
- Dirty flag follows commands: `CommandHistory` calls `MarkDirty()` on Execute, Push, Undo, Redo and
  EndCompound, and `Editor::Init` subscribes to `HierarchyChangedSignal` (published by every entity command)
  for the same. Scene loads bypass commands and stay clean
- Scene-replacing actions go through `RunWithUnsavedCheck` (Save / Don't Save / Cancel modal)
- `BlockedByPlay` refuses save, open and project switch while Playing or Paused (the scene in memory is
  simulation state)
- Window close goes through `RequestClose` so the unsaved prompt can run first; `ConsumeQuitRequest` reports
  the answer to `App::Run`
- Keyboard shortcuts: Ctrl+N/O/S, Ctrl+Shift+S; Ctrl+D duplicates the primary selection; Delete (Hierarchy
  focused or Scene viewport focused/hovered) removes the whole selection as one undo (`DeleteSelectedEntities`)

**Project management:** `ShowProjectLauncher()`, `OnProjectChanged()`
- File menu: Open Project, Project Launcher
- `OnProjectChanged()`: clears the thumbnail cache, reloads editor settings and per-scene camera poses
  (`<project>/.luth/scene_views.json`), refreshes the Project and Hierarchy panels, reopens the project's last
  scene, re-resolves the skybox and publishes `ProjectChangedSignal`

**Frame integration:** `App::Run()` calls `EditorHooks::Get()->BeginFrame()`, then `OnUpdate()` (app override), then `EditorHooks::Get()->Render()` and `EndFrame()`. The hook impl forwards each to the corresponding `Editor::*` static. ImGui draw data is consumed by `RenderPipeline::AddImGuiPass()` in the render graph. `ImGui::UpdatePlatformWindows` / `RenderPlatformWindowsDefault` run inside `Editor::EndFrame` when viewports are enabled.

**ImGui Vulkan entry points:** the `imgui` project is built with `IMGUI_IMPL_VULKAN_NO_PROTOTYPES`, so the backend takes its Vulkan functions from `LoadImGuiVulkanFunction` (`Editor.cpp`). Two are replaced: `vkQueueSubmit` and `vkQueuePresentKHR` go through `VulkanContext::Submit` / `Present`, because popped-out windows use the engine's graphics queue and must take its mutex. The backend's `vkQueueWaitIdle` / `vkDeviceWaitIdle` (window resize, close, shutdown) still bypass it; they run on the main thread while no stage is submitting. The submit also widens the acquire wait to `ALL_COMMANDS`: the pinned 1.91.8 backend transitions a popped-out window's image from `TOP_OF_PIPE`, which its `COLOR_ATTACHMENT_OUTPUT` wait does not gate. Upstream has since changed the barrier; after an ImGui upgrade the widening can go, the mutex routing must stay.

## Widget library (`luthien/widgets/`)

`Luth::UI` wrappers over ImGui, umbrella include `widgets/Widgets.h`. Panels prefer these over raw ImGui.

**Property widgets** for the inspector (2-column layout, `widgets/Properties.h`):
- `Property(label, T&)`: text, bool, int, float, Vec2/Vec3/Vec4 with colored axis buttons
- Every property widget returns `EditState { changed, committed, itemId }`. `committed` is true on
  deactivate-after-edit, so a drag records one undo per release; `itemId` keys `ConsumeItemPreEdit<T>` to
  recover the pre-edit value.
- `PropertyColor()` for display colours (editor chrome, grid); `PropertyColorLinear()` for scene-linear
  colours (albedo, lights, emissive), stored linear and shown and picked in sRGB
- `PropertyAsset(label, UUID&, AssetType)` (`widgets/AssetSlot.h`): asset slot with drag-drop acceptance +
  type validation

**Texture rendering:** `GetTextureID(texture)` (`widgets/TexturePreview.h`) creates and caches `VkDescriptorSet` via `ImGui_ImplVulkan_AddTexture`. Uses weak_ptr tracking for auto-cleanup.

## Selection System (EditorSelection.h)

Static singleton holding a multi-selection set: `s_SelectedEntities` (vector; primary = last added), `s_SelectedResource`, `s_Version`. Mutators (`SelectEntity` replace / `AddEntity` / `ToggleEntity` / `RemoveEntity` / `ClearSelection`) bump the version and publish `SelectionChangedSignal`.
- HierarchyPanel: Ctrl-click toggles, Shift-click selects the span to the anchor in visible-row order
- ProjectPanel sets resource selection
- InspectorPanel edits the primary; with 2+ selected, edits fan across the set via the `MultiEdit` broadcast context (per-member edits + Reset/Remove/Add/Active; combos primary-only)
- ScenePanel: a plain viewport click selects a model's root first, then the exact clicked part once that model is active (Ctrl/Shift extend/toggle the exact entity); gizmo transforms the whole selection about the active (primary) pivot as one compound undo (root-filtered); LMB-drag marquee select picks entities by screen-projected origin (Shift adds / Ctrl toggles); batch delete (`EntityDestroyMultipleCommand`) removes the whole selection as one undo

## Command System (`commands/ICommand.h`, `CommandHistory.h`)

**Undo/redo** via command pattern. `CommandHistory` is a static singleton with undo/redo stacks (max 100 entries). `ICommand` and `CompoundCommand` live in `commands/ICommand.h`; `commands/Commands.h` is the umbrella include.

**Execution flow:** `CommandHistory::Execute(cmd)` → `cmd->Execute()` → push to undo stack, clear redo stack. Supports merge (consecutive drags coalesce) and compound grouping (`BeginCompound`/`EndCompound`). `Execute` returns the command as stored (the merge target when it merged), or nullptr when blocked.

- `Push(cmd)` records an edit an inspector already applied live, without running `Execute` again.
- An inspector with a debounced record (the material inspector) registers `SetPendingEditFlush`; it runs
  before Undo/Redo and at shutdown, so a half-recorded edit is never undone past and never lost.
- `PlayModeController` sets `SetBlocked(true)` during Play: Execute, Undo, Redo and compound grouping become
  no-ops, so edits cannot dirty the scene the snapshot restore will replace.

**Entity resolution:** All commands store `UUID`, never raw `entt::entity`. Entities are resolved via `Scene::FindEntityByUUID()` at execution time. This is critical because EnTT recycles entity handles — an entity destroyed and recreated (via undo of delete) gets a new handle but keeps its UUID.

**Command types** (grouped by file under `commands/`):

| File | Commands |
|---|---|
| `ComponentPropertyCommand.h` | `ComponentPropertyCommand` (pointer-to-member) |
| `ComponentEditCommand.h` | `ComponentEditCommand` (registry JSON before/after), `EnvironmentEditCommand` (scene environment, Render panel and control channel) |
| `ComponentCommands.h` | `ComponentAdd`, `ComponentRemove`, `ComponentReset`, `ComponentReplace`, `ComponentSnapshot` |
| `EntityCommands.h` | `GizmoTransform`, `EntityCreate`, `EntityDestroy` (JSON subtree snapshot), `EntityDestroyMultiple`, `EntityRename`, `EntityActive`, `EntityReparent`, `EntityReorder`, `EntityDuplicate` |
| `AssetCommands.h` | `MaterialSnapshot`, `ModelInstantiate` |
| `VectorCommands.h` | `VectorElementProperty`, `VectorInsert`, `VectorErase` |
| `ICommand.h` | `CompoundCommand` |

**Shortcuts:** Ctrl+Z (undo), Ctrl+Y / Ctrl+Shift+Z (redo).

## Play mode, autosave and scene persistence

- **`PlayModeController`** owns the transport state. `EnterPlay` serializes the active scene to an in-memory
  JSON string and blocks `CommandHistory` (history itself survives Play: commands resolve by UUID). `Stop`
  restores the snapshot with `SceneSerializer::LoadFromString(preserveAssets=true)`, so assets are not
  re-resolved, restores the pre-Play dirty flag and clears the selection. `Pause` / `Resume` / `RequestStep`
  drive Paused mode; every transition publishes `PlayStateChangedSignal`.
- A model reload that changes a mesh list during Play is deferred (`DeferModelReload`) and replayed on the
  restored scene at Stop; if that remaps meshes, history is cleared and the scene marked dirty.
- The ScenePanel toolbar owns Play/Pause/Stop/Step and the render-mode buttons (Wireframe, Shaded Wireframe,
  Unlit, Lit, Path Trace).
- **`EditorAutoSave`** writes interval backups (`autoSaveIntervalSec`, default 60) to
  `<project>/.luth/autosaves/<stem>-<TS>.luth`, never the canonical scene, and only while Editing; it never
  clears the dirty flag. `File > Autosave Now` bypasses the interval. Opening a scene scans for a newer
  autosave and raises a recovery modal.
- **`SceneViewStore`** keeps the editor camera pose per scene, keyed by scene UUID, in
  `<project>/.luth/scene_views.json`. Written through on scene save, switch and shutdown; restored after a
  scene loads.
- **`EditorClipboard`** is the single-slot Copy/Paste Component clipboard (see InspectorPanel).

## Control channel (`luthien/control/`)

Opt-in automation endpoint so a tool (the MCP server in `tools/mcp/`) can drive a warm editor. Off unless
`Luthien.exe --control-port <port>` (parsed by `InstallLuthienEditorHooks(argc, argv)`).

- **Transport:** `ControlServer` binds 127.0.0.1 only and refuses non-loopback peers; newline-delimited JSON-RPC
  2.0, one client at a time. Its own OS thread does `select`/`recv`/`send` (the IOThread precedent: blocking IO
  off the fiber pool); requests and replies cross to the main thread through two `MPMCQueue`s, so the main thread
  only `TryPop`s and never waits. A full request queue (256 deep) is answered -32001 "request queue full" by
  the socket thread; a second client or a non-loopback peer gets -32000 "busy or not loopback" and is closed.
  A reply to a client that disconnected is dropped by generation.
- **Guards:** the first line from a client must be a JSON object, else the client is dropped (a web page can
  reach 127.0.0.1, but only by speaking HTTP). A line over 1 MiB drops the client; sends time out after 2 s;
  `select` waits at most 5 ms. `entity.delete`, `entity.duplicate`, `editor.undo` and `editor.redo` are
  refused during Play. Handler exceptions become JSON-RPC errors; none escapes `Dispatch`.
- **Execution:** `ControlChannel::OnEditorFrame` (end of `Editor::BeginFrame`, before any stage dispatch, where
  menus already edit the scene) drains up to 32 requests a frame. `OnFrameRendered`
  (`IEditorHooks::OnFrameRendered`, after the render stage finished, the picking/LuthShot capture point) runs
  frame captures (`ScreenshotHarness::ReadLdrTarget/ReadHdrTarget`) and shader reloads. Work that spans frames is
  deferred with a frame count and replies when done.
- **Edits are commands:** `property.set` records a `ComponentEditCommand`, entity delete/duplicate use the entity
  commands, so Ctrl+Z (or `editor.undo`) treats tool edits like inspector edits. Scene loads honour the dirty
  flag: refused, `force`d, or `prompt` (raises the real Unsaved Changes modal).
- **UI introspection:** ImGui is built with `IMGUI_ENABLE_TEST_ENGINE`; its item hooks resolve to
  `luth/core/ImGuiItemHooks` (so every executable links) and forward to `UiProbe`, which records each frame's
  labelled items (window, label or hidden `##id`, rect, checked/open) only while a client is connected.
  `ui.click` activates the item with `ImGui::ActivateItemByID` (the navigation activation path); right and
  double clicks are synthesized ImGui mouse events at the item's centre over the next frames, for context menus
  and double-click handlers. No OS input or pixel matching is involved either way. Panels report `IsOpen/IsVisible/IsFocused/IsDocked`; the layout is ImGui's window list plus
  `SaveIniSettingsToMemory`; `ui.screenshot` captures the main window's client area through Windows.Graphics.Capture (`control/WindowCapture.cpp`), which reads the composed window and so works occluded or with the display asleep; `PrintWindow(PW_RENDERFULLCONTENT)` is the fallback and returns white for an occluded Vulkan flip-model window.
- **Logs:** an `ILogSink` ring (4096 entries, SpinLock) with sequence numbers for incremental reads.

Method list and registration: `tools/mcp/README.md`.

### MCP bridge (`tools/mcp/luth_mcp.py`)

- A stdio MCP server, Python 3 standard library only, holding one TCP client to the editor's
  `--control-port`.
- Registered through the repo-root `.mcp.json` as `luth-editor`. Environment: `LUTH_CONTROL_PORT` (default
  47800), `LUTH_EDITOR` (editor executable, default the Debug `Luthien.exe` of the checkout),
  `LUTH_CONTROL_TIMEOUT` (seconds per call, default 120).
- `editor_launch` starts Luthien with `--control-port` (and an optional project) when no editor answers
  `ping`, then waits for it to come up.
- Tool names mirror the channel methods (`scene_load` -> `scene.load`); the full table is in
  `tools/mcp/README.md`.
- Division of labour: the control channel is for live iteration against a warm editor and for editor smoke
  tests; LuthShot stays the cold-start, reproducible capture gate (see [capture-harness.md](capture-harness.md)).

## Workspaces

Named editor layouts. Each workspace pairs an ImGui dock-state file (`<name>.ini`) with a per-panel visibility set (sidecar `<name>.workspace.json`). User-created workspaces live in `layouts/` under the editor's working directory (`runtime/layouts/` when launched from `runtime/`), not per project; the built-in `Default` ships at `luth/assets/workspaces/Default.{ini,workspace.json}` (read-only; a built-in shadows a user copy of the same name).

**API (static on `Editor`):** `LoadWorkspace(name)` · `SaveWorkspaceAs(name)` · `RenameWorkspace(old, new)` · `DeleteWorkspace(name)` · `ResetWorkspaceToBuiltin()` (reloads the active name; the built-in wins) · `GetWorkspaces() -> vector<WorkspaceInfo>` (`name`, `builtin`).

**Persistence flow:** `Editor::Shutdown` calls the private `SaveActiveWorkspaceSidecar` after `SaveSettings` so live `panel->m_Open` flips persist into the sidecar (built-in active = no-op; built-ins are read-only); a workspace switch saves it too. Active workspace name persists in `EditorSettings`. `s_NeedActiveWorkspaceLoad` applies the active workspace at the end of the first Render only on a fresh install (no `imgui.ini`); otherwise ImGui restores the user's live layout and the workspace is not re-applied.

**UI surfaces:** `Window > <panel name>` toggles `m_Open` per panel (separate from per-frame `m_Visible`). `Window > Workspaces` lists workspaces (built-ins tagged) and offers Save Current As, Rename Current, Delete Current (Rename and Delete disabled when the active one is built-in) and Reset to Built-in.

**Signals:** `WorkspaceChangedSignal` on `BusType::MainThread` (no in-tree subscribers yet — future-proof hook).

## Panel lifecycle: Gather / Draw

Every panel derives from `Panel` (`Editor.h`) and splits its frame into a worker half and an ImGui half:

| Hook | Thread | Rule |
|---|---|---|
| `OnInit()` | main | once after construction; subscribe to signals here |
| `OnGather(EditorSnapshotBuilder&)` | worker fiber | no ImGui, no Vulkan; fills the panel's snapshot fragment |
| `OnDraw(const EditorSnapshot&)` | main | the only place ImGui calls are legal; reads the frozen snapshot |
| `OnEvent(const EditorSignal&)` | main | `EventBus` drain between frames; panel-state mutations |
| `OnShutdown()` | main | editor teardown |

- **Gather:** `Editor::Render` dispatches one `Editor.Gather` job (`Priority::High`, so it never waits behind
  background imports) per panel that is open, visible and not crashed, then waits on the counter. The
  fragments assemble single-threaded into one `EditorSnapshot`, which every `OnDraw` reads.
- **Scratch memory:** each panel owns a 64 KiB `LinearAllocator m_GatherAlloc`, reset before every gather;
  panel-lifetime data uses `LH_NEW(Memory::Category::Editor, ...)` instead.
- **Visibility:** panels open their window through `BeginWindow`, which records `m_Visible`, `m_Focused` and
  `m_Docked`. An invisible panel (collapsed, hidden tab) skips gather, so it is one frame stale when it
  reappears. `m_Open` is the persistent user choice (Window menu, close button); `m_Visible` is per-frame
  ImGui state.
- **Error boundary:** `GatherJobThunk` and `DrawPanelGuarded` catch any exception from `OnGather` / `OnDraw`,
  log it with a stack trace and bump `m_CrashStreak`. Three strikes mark the panel crashed: it is replaced by
  a placeholder window with a manual Reset button, so one broken panel cannot take the editor down.
- While the `ProjectLauncher` is visible it replaces the whole panel pass (no gather, no panel draw).

## Panels

### ScenePanel: 3D Viewport
- Displays `RenderingSystem::GetSceneColor()` texture
- **Editor Camera:** Orbit, pan, zoom, flythrough (WASD), entity tracking (F/Shift+F)
- **ImGuizmo gizmos:** Translate/Rotate/Scale with Ctrl-snap
- Per-instance resize callback (`ViewportRenderer::SetOnResize`) — resizes `RenderingSystem` + `EditorCamera`

### HierarchyPanel: Entity Tree
- Hierarchical tree view with expand/collapse
- Search filter (substring match)
- Drag-drop: reparent entities, drop models from ProjectPanel
- Context menu: create entity, delete, rename (F2)
- Deferred action queue to safely modify scene during iteration

### InspectorPanel: Properties
- **Entity mode:** every component with a registered drawer, in `RegisterComponentDrawers` order
  (user-visible; do not alphabetize), plus the Add Component button. Debug builds add ID, Parent, Children
  and WorldTransform drawers first.
- **Resource mode:** `MaterialEditor`, `ModelViewer`, `TextureEditor`, `ShaderEditor`,
  `PhysicsMaterialEditor`, `SceneViewer`, `FontViewer` (`luthien/inspectors/`)
- `ComponentDrawerRegistry` holds one drawer per component. Most are `RegisterReflectedDrawer<T>()`:
  `DrawReflectedFields` draws the component's registry fields (type-matched widgets, ranges, enum combos,
  asset slots, `visibleIf`, read-only read-back) and records each committed edit as one
  `ComponentEditCommand` (the component's JSON before and after; a no-op edit records nothing; with
  multi-edit only the edited field is broadcast). Drags apply live and patch the component, so physics and
  lights preview. Transform, MeshRenderer, Animation, AnimationController and BoneAttachment keep
  hand-written bodies, as do the debug-only drawers.
- Multi-edit: `MultiEditScope` sets the broadcast targets (UUIDs of the rest of the selection) for the drawer
  loop; commands built inside it also apply to those targets and keep each target's own old state for undo.
- Copy/Paste Component default to the registry JSON for every drawer. `EditorClipboard` is a single slot
  tagged with the component type (last copy wins; Paste only offers a matching type).
- The same registry feeds the control channel `property.*` methods and LuthShot `--set` (see
  [scene-ecs.md](scene-ecs.md)).

### Material Inspector (MaterialEditor)

`luthien/inspectors/MaterialEditor.cpp` draws the resource-mode inspector for `Material` assets. It runs on the **single primary** material (outside `MultiEditScope`), so every control is a plain setter + `MarkDirty()`; a debounced tail snapshots JSON and pushes one `MaterialSnapshotCommand` per edit burst (undo), then autosaves. A pinned 3D preview footer orbits the live material.

**Section taxonomy (top to bottom):**

| Section | Contents |
|---|---|
| Surface Settings | render mode, cutoff (Cutout), blend factors (Transparent/Fade), face cull |
| Base | Albedo, Mask Map, Normal, Height, Occlusion, Emissive, Decal (map rows) + Specular, IOR (scalars) |
| Clear Coat / Anisotropy / Transmission / Sheen / Subsurface | feature-gated groups (below) |
| Parameters | graph-exposed named nodes (graph materials only) |
| Advanced | raw material-set shader uniforms; hidden unless a custom shader declares any |

**Feature gating: the weight is the single source of truth.** Optional lobes live in checkbox-in-header groups (`UI::BeginCollapsingHeader(label, bool* enabled, ...)`). A feature is *active* when its representative weight is nonzero **or** force-revealed this session (`m_RevealMask`, a per-material transient bit set reset on material switch). Checking the header seeds a visible default (so the lobe both appears and renders); unchecking zeroes it. Nothing persists an enable flag: the shader's contract is "nonzero weight = lobe on, zero = fast path" (`brdf.slang`), so a persisted bit would be a second source of truth the GPU can't see. The transient reveal only lets the user author up from zero without the group collapsing mid-edit.

**Mask Map (packed metallic-roughness).** One texture slot bound to `MapType::Metalness` feeds `GPUMaterialData::metalRoughIndex` (glTF packs both channels). While that map is bound and enabled the shader **replaces** the scalars (`material.slang`: roughness = G, metallic = B), so the inspector hides the Metallic/Roughness sliders and shows the channel mapping instead of two dead controls. There is no separate roughness texture slot: `MapType::Roughness` feeds no GPU index. A legacy `.mat` that stored a roughness texture round-trips harmlessly (it was already unsampled) and is not auto-migrated onto the packed slot, since a standalone roughness map is not glTF-packed.

### MaterialGraphPanel: Node Material Editor
- Node canvas (ImGuizmo `GraphEditor`) over the selected material's `MaterialGraph`
- Structural edits (link add/remove) re-emit the material's fragment shader through `MaterialGraphCodegen`,
  live in the viewport
- Const/Remap value edits flow to per-material data with no recompile
- The left pane edits the selected node and can expose it as a named Inspector parameter (the material
  inspector's Parameters section)

### ProjectPanel: Asset Browser
- **Left:** Directory tree (recursive folders)
- **Right:** File grid with type-based icons and thumbnails
- Drag-drop source: sends `ASSET_UUID` payload
- Context menu: create folder/material, delete, rename
- Search: real-time recursive case-insensitive
- Guards against no-project state: shows "No project loaded" placeholder when `FileSystem::HasProject()` is false

### ProjectLauncher: Startup Project Selector
- ImGui overlay, shown when no project is auto-discovered on startup
- Also accessible via `File > Project Launcher...`
- **Header:** Luth logo + "Projects" title + "Add" (open existing) + "+ New" (create) buttons
- **Recent projects:** Stored in `%APPDATA%/Luth/recent_projects.json`, max 10 entries
- **Project rows:** Name, relative time ("7 hours ago"), version, path
- **New Project dialog:** Name + location, creates directory structure + `.luthproj`
- **Interaction:** Double-click a project to open it. Right-click to remove from list.
- **Pending mechanism:** Sets a pending path consumed by `App::LoadProject()` in the main loop
- **Drag-drop:** `.luthproj` files dropped on the editor window trigger a project switch

### RenderPanel: Render Settings
- Six tabs, ordered by pipeline stage: **Lighting** (GTAO, ReSTIR DI, ReSTIR GI, RT reflections, emissive
  lights), **Denoise** (SVGF), **Environment** (sky and exposure, volumetric fog, wind), **Post FX** (OIT,
  anti-aliasing, bloom, display transform, lens), **Path Tracing** (path tracer, convergence), **Geometry**
  (culling and LOD, memory)
- Search box filters section titles across all tabs and renders matches flat
- Bloom: threshold, intensity, radius. Display transform: AgX / AgX Punchy look, transfer, paper white and
  display peak nits, exposure compensation, contrast, saturation. Lens: vignette, grain, chromatic aberration
- Edits the live `RenderingSystem` settings (`GetPostProcessSettings()` and friends); sky and exposure edits
  record an `EnvironmentEditCommand`, so they undo like component edits
- Active tab persists in `EditorSettings`

### ProfilerPanel: Performance
- Pinned header: CPU/GPU frame bars, frame graph, percentiles, CPU-/GPU-bound badge, render stats
- **CPU** tab: worker occupancy, fiber pool, queues, stage split
- **Memory** tab: per-category CPU memory, GPU memory (VMA)
- **GPU** tab: passes by GPU time (with pipeline-stats overdraw), barriers, Slang parity
- Stats cached at 10 Hz

### FrameDebuggerPanel: Render Graph
- Pass tree with per-pass GPU timing
- Event slider for pass selection
- Pipeline state table, resource list, texture preview
- Reads `RenderGraphSnapshot` captured each frame

### ResourcePanel: Asset Database Inspector
- Table: Name, Type, UUID, Reference Count
- Type filters (checkboxes) + search

### HistoryPanel: Undo/Redo Debug
- Timeline-style visualization of undo/redo stacks
- Per-command type icons, expandable compound commands
- Undo/Redo/Clear buttons with stack size counters

### ConsolePanel: Log Viewer
- Implements `ILogSink`: sink callback (any thread) enqueues `LogEntrySignal` on the main `EventBus`; handler appends to a capped deque (1024)
- Level filter (trace/info/warn/error) + case-insensitive search + auto-scroll
- No list clipper: wrapped rows have variable height and filter-skipped rows break its height probe; the
  1024-entry cap bounds the cost

### GamePanel: Runtime View
- Dedicated camera-driven viewport rendering the scene's active camera via `CameraSystem::ResolveView` (first
  `Camera` whose entity is active in the hierarchy; the same source a runtime and the capture harness use)
- Letterbox + no overlays (no gizmo, no outline), matching what a built runtime would show
- Uses `RenderView` + `ViewResources` cache; per-instance resize callback replaces the old global `RenderResizeEvent`

### EditorSettingsWindow: Preferences (not a `Panel`)
- Standalone window opened from `Edit > Preferences`, centered on engine window
- Unity-style two-pane: left section list with resizable splitter, right scrollable body
- Top-right search filters rows across all sections
- Commits trigger `SaveSettings` + `ApplyPersistence` so camera/skybox propagate live

### AssetLinksDialog: Missing Assets
- Modal when a scene opens with ids no asset has (see arch/scene-ecs.md "Asset links"); Assets > Check Scene Links
  opens it on demand
- "Relink Materials" gives every renderer with a dead material its model's own one (`MaterialRelinkCommand`, undoable)

### TextureRemapDialog: Asset Import Helper
- Modal triggered by `ImportReport` when textures stay unresolved, texture ids a kept material names but no asset has
  included; every import publishes a new report (`Serial`), so a second import of one model shows again
- A file picked outside the project is copied into `<model>_Textures/`
- Per-texture combo of detected candidates + browse fallback
- Commits write to the model's `.meta` and trigger a reimport
