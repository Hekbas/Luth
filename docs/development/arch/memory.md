# Memory — Allocators, Tracker, STL Gap

## Constraint

Engine hot paths must not call `new`/`delete` directly. Allocations are categorized at call sites for budget visibility.

---

## Allocators

| Allocator | Owner | Lifetime | Use case |
|-----------|-------|----------|----------|
| `LinearAllocator` | one per producer (frame slot, render stage, editor panel) | bump until `Reset()` | Single-writer scratch reset by its owner: `RenderSnapshot` spans (frame slot), render-graph nodes and transparency scratch (render stage), editor gather fragments (panel) |
| `TaggedPageAllocator` | global pool (CPU heap) | until `FreeTag(tag)` | Wired, no consumer yet (see Status below). Intended for frame-tagged data spanning fibers |
| `GPUTaggedPageAllocator` | global pool (GPU heap) | until `FreeTag(tag)` | GPU half of the Onion/Garlic split — per-frame SSBO regions (Material, Object, Indirect, Bones) released when the consuming frame completes |
| VMA (`VulkanContext`) | global | until VMA shutdown | GPU-resident buffers / images (out of CPU tracker scope; `Category::GPU` on allocate and free, plus per-class live bytes for the profiler) |

**`LinearAllocator`** ([luth/source/luth/memory/LinearAllocator.h](../../../luth/source/luth/memory/LinearAllocator.h)): page-based bump pointer. First page allocated at construction with the requested size. On overflow, allocates a new default-sized page (or `max(default, size+align)` if the request exceeds default). `Reset()` rewinds to first page without freeing pages; pages stay live for reuse next frame. Pages come from `new byte[]`. Not thread-safe: each instance has one writer at a time. Instances: `FrameContext::LogicMemory` (10 MB, the frame slot's snapshot), the `RenderingSystem` frame allocator (1 MB, reset each render-stage update, backs `RenderGraph` nodes and transparency scratch), and each editor panel's gather allocator (64 KB).

**`TaggedPageAllocator`** ([luth/source/luth/memory/TaggedPageAllocator.h](../../../luth/source/luth/memory/TaggedPageAllocator.h)) — 2 MB pages from `VirtualAlloc` (Windows), pooled in `m_FreePages`. Per-fiber `ThreadCache` (lives on `JobContext`, not `thread_local`) holds the active page + current tag, eliminating contention on the hot allocate path. `FreeTag(tag)` linearly scans `m_UsedPages` and returns matching pages to the free pool. Pages-per-tag is small (~10–20 per frame at typical use), so linear scan is fine. Hot-path lock is `Luth::SpinLock` (V1).

**Status: CPU tagged heap unused.** The heap is wired end to end (allocator pointer and `CpuCache` on every `JobContext`, `FreeTag` in the completion sweep), but no production code calls `Allocate`; only `tests/memory/test_taggedpage.cpp` does. Cross-stage CPU frame data lives in the frame-slot `LinearAllocator` instead. Whether to give it a consumer or remove it is an open decision. The GPU tagged heap below is in wide use.

**`GPUTaggedPageAllocator`** ([luth/source/luth/memory/GPUTaggedPageAllocator.h](../../../luth/source/luth/memory/GPUTaggedPageAllocator.h)): sibling to the CPU heap. 2 MB pages carved from 64 MB host-visible mapped `VkBuffer` backings (allocated via `VulkanAllocator::AllocateMappedSequentialBuffer`). Per-fiber `GPUThreadCache` on `JobContext`. Allocations exceeding `PAGE_SIZE` route through `AllocateLargeTagged`: a dedicated `VkBuffer` tagged like a page, **recycled** into an internal pool on `FreeTag` (never destroyed on reclaim: a too-early free is stale data, not an unmapped-VA fault, matching the page path), reused on a same-size alloc, destroyed (deferred through `PushDeletion`) on `FreeTagAndDestroy`, otherwise at `Shutdown`. Backing pool grows on V6 pressure (`GrowBackingPoolLocked`). `MemoryTracker` records under `Category::GPU` once per backing buffer (delegated to `VulkanAllocator`); the heap itself records only its own page metadata to avoid double-counting.

**Device-local (Garlic) path.** The page pool + `AllocateLargeTagged` above are the **Onion** half (host-visible, CPU-writes-sequentially → GPU-reads): Material / Object / Indirect / Bone / per-frame UBOs. `AllocateLargeTaggedDeviceLocal` is the **Garlic** sibling for GPU-only **read+write** buffers (ReSTIR reservoirs, the PPLL OIT node pool): host-visible memory would thrash PCIe on a discrete GPU. (The SVGF denoiser's history is GPU-only read+write too, but uses persistent VMA `VKTexture` **images**, not this buffer path: à-trous + reprojection need bilinear taps, so it follows the `restirDI` / `taaHistory` per-view-image precedent.) It allocates `DEVICE_LOCAL` non-mapped buffers via `VulkanAllocator::AllocateBuffer(..., AUTO_PREFER_DEVICE)`, recycled by tag in a pool kept **disjoint** from the host-visible large pool (a same-size host-visible buffer must never satisfy a device-local request), and is exempt from `FlushRegion` (nothing mapped). Same tag/`FreeTag` lifetime, but **persistent** consumers (per-view ping-pong retained for the view's lifetime) use a reserved tag outside the per-frame range and release it with `FreeTagAndDestroy` on resize or view release, never on the per-frame sweep. Reserved ranges: ReSTIR DI `0xFFFF0000+`, ReSTIR GI `0xFFFF8000+`, OIT node pool `0xFFFFC000+` (per-view `16 + W·H·avgLayers·20` B; also freed on a runtime layer-budget change).

**Reserved tag ranges.** Light tables `0xFFFC0000+` (64 Ki), GPU culling per-view buffers `0xFFFD0000+` (64 Ki), scene-global resources `0xFFFE0000+` (64 Ki), ReSTIR DI `0xFFFF0000+` (32 Ki), ReSTIR GI `0xFFFF8000+` (16 Ki), OIT node pool `0xFFFFC000+` (16 Ki). Each range is a `ReservedTagRange` ([luth/source/luth/memory/ReservedTagRange.h](../../../luth/source/luth/memory/ReservedTagRange.h)): a tag released after its `FreeTagAndDestroy` goes back on a free list, so reallocations recycle tags instead of counting into the next range. Device-local large buffers carry TRANSFER_SRC as well as TRANSFER_DST, so persistent buffers can be cleared and read back.

**Scene-global class.** `SceneResources` (see [rendering-pipeline.md](rendering-pipeline.md) "Persistence") owns buffers that outlive views and frames: the same device-local reserved-tag allocation, one record per name, allocated or grown only in the frame setup window before any view records, zeroed on a scene change, released with `FreeTagAndDestroy`. Tenant: the radiance cache (keys, accumulation, resolved entries; 160 MiB at the default 2^22 entries). Per-view persistent buffers (reservoirs, OIT pool) stay on `ViewResources`.

**Geometry pools.** `GeometryPool` (`renderer/backend/vulkan/GeometryPool.h`) holds model vertices (72 B `Vertex`) and
all model indices in large device-local chunks (256 MiB vertex, 128 MiB index), sub-allocated with VMA virtual blocks
counted in elements, so a range's first element is a draw's `vertexOffset` / `firstIndex` and one bind serves every
mesh in a chunk. Ranges are freed through `PushDeletion`; allocation and free take a `SpinLock` (load and unload only,
never per frame). Skinned vertex buffers (104 B) stay dedicated: raster reads the deformed buffer, not them.
The pool is not on the tagged heap because its lifetime is per asset (load/unload), not per frame or per view, and
VMA virtual blocks give element-addressed ranges. When no chunk fits a request, `AddChunk` adds one of at least the
default size; chunks are never shrunk (freed at shutdown). Chunk usage is vertex or index + `STORAGE` + device
address + AS build input, with CONCURRENT sharing because BLAS builds and the deform compute read the pool on async
compute.

**Per-view culling buffers.** `ViewResources::cull` (visibility history per `GPUScene` slot, per-item flags, the three
compacted command lists and their counts, the HZB pyramid) are device-local reserved-tag buffers like the ReSTIR
reservoirs, grown in power-of-two capacity classes and freed with `FreeTagAndDestroy`. `AllocateLargeTaggedDeviceLocal`
buffers carry `INDIRECT_BUFFER` usage for them. A host-mapped stats ring follows the clamp-stats pattern.

**VRAM ledger and budget.** `VK_EXT_memory_budget` (when present) feeds VMA's heap budgets;
`VulkanAllocator::GetDeviceLocalBudget` reports device-local usage against the OS budget and `TextureBudget`
(`renderer/resources/TextureBudget.h`) tracks asset texture bytes. `MemorySettings` (`memory.vramBudgetMB`,
`memory.textureBudgetMB`, 0 = automatic: min(9 GiB, OS budget), textures 60 % of it) set the budget; it is enforced at
load on the elastic class: a BCn texture that would overflow the texture budget skips its top mips (an offset into
the stored chain), first to a 64 px quality floor, then to one block. First come, first served (a deterministic
level-wide cap is a follow-up); usage over the VRAM budget is logged once. VMA allocation failures return null;
callers must check.

**V6 driver wiring.** Both halves of the Onion/Garlic split are driven from a single site, `VulkanBackend::AcquireImage`. It block-waits the retiring frame's cached timeline values (CPU backpressure), then runs a **direct completion sweep**: for each consuming-frame `label` that `IsFrameComplete(label)` confirms GPU-done, `FreeTag(label-1)` on both heaps; the submit labeled `L` consumed all data tagged `L-1`. **Tag rule:** allocations are tagged with the consuming frame (render-stage producers use `GetRenderFrameIndex()`; game-stage producers use `GetFrameIndex()`). The CPU heap's `FreeTag` runs in the same sweep, although nothing allocates from it yet (see Status above).

**Hazard V6** (GPU stall ↔ allocator reset deadlock — see [arch/fiber-system.md](fiber-system.md)) — both heaps absorb pressure by growing their pool: `TaggedPageAllocator` calls `VirtualAlloc` for a fresh page, `GPUTaggedPageAllocator` calls `GrowBackingPoolLocked` for a fresh 64 MB backing. Frame N gets pages even when GPU stalls on N-2.

---

## Deletion queue

`VulkanContext::PushDeletion` appends a deletor to the queue of the current frame slot (`frameIndex % 3`) under a
`SpinLock`. `AcquireImage` flushes the slot after the retiring frame's timeline wait; deletors run outside the lock
and may push again. `FlushAllDeletionQueues` runs at shutdown.

Rule: any GPU object a recorded frame may still read is destroyed through `PushDeletion`, never immediately
(geometry ranges, AS scratch, persistent buffers released on resize).

---

## Sanctioned `std::mutex`

`Luth::SpinLock` is the default (V1). `std::mutex` is allowed where the hold wraps a kernel call, the path is not
per draw or per element, or the lock belongs to a dedicated OS thread or an edge-rate pump:

- Queue submit: `m_QueueMutex` and its compute / transfer siblings in `VulkanContext` (wrap `vkQueueSubmit2`).
- `VulkanContext::m_CommandPoolMutex` (`ImmediateSubmit`), `UploadContext::m_Lock`, the bindless descriptor set lock
  (`BindTexture` / `BindSampler` and their unbinds).
- Dedicated OS threads: `IOThread`, `ShaderWatcher`, `FileWatcher`.
- Edge-rate pumps: `MainThreadPump`, `EventBus`.

Never hold one across a fiber yield, and never on a per-element path.

**Documented deviations** (hot-path `std::mutex` that the rule above does not cover):

- `AssetManager::GetAsset` locks `s_AssetMutex` and is called per mesh from `DrawListBuilder` (material lookup).
- `LuthJobSystemForJolt` takes `m_PendingMutex` on every Jolt job add and finish during each physics step,
  `m_NameMapMutex` on job create/free and `m_BarriersMutex` on barrier create/destroy (watchdog bookkeeping; short
  holds, no yield inside). see physics.md

---

## MemoryTracker

`Luth::Memory::MemoryTracker` ([luth/source/luth/memory/MemoryTracker.h](../../../luth/source/luth/memory/MemoryTracker.h)) is the in-engine runtime stats counter. Lock-free atomic counters per category, snapshot-readable from the editor for in-game UI overlays.

### Categories

| Category | Tracks |
|----------|--------|
| `General` | Default / untagged |
| `Rendering` | Vulkan wrappers, pipelines, buffers, textures (CPU side) |
| `Scene` | ECS, entities, components |
| `Jobs` | Fibers, deques, job data |
| `Resources` | AssetManager, importers, loaded asset data |
| `Editor` | ImGui, panels, editor-only |
| `FrameLinear` | `LinearAllocator` page allocations |
| `FrameTagged` | `TaggedPageAllocator` `VirtualAlloc` pages |
| `GPU` | VMA allocations (GPU-resident) — includes `GPUTaggedPageAllocator` backing buffers |

### API

```cpp
MemoryTracker::RecordAlloc(Category, size);  // hot path — atomic adds
MemoryTracker::RecordFree(Category, size);
MemoryTracker::Snapshot s = MemoryTracker::GetSnapshot();  // for UI
```

`Snapshot` is plain data: per-category `{Current, Peak, Total, Allocs, Frees}` plus `TotalCurrent`/`TotalPeak`. `Current` is signed (`i64`) so underflow bugs surface as negative values rather than silent wraparound.

---

## Tracked allocation macros

Allocations are **opt-in**. Source code declares a category at each call site via `LH_NEW` / `LH_ALLOC` / `LH_NEW_ARRAY` (and matching free macros) defined in [`MemoryMacros.h`](../../../luth/source/luth/memory/MemoryMacros.h):

```cpp
auto* ctx = LH_NEW(Memory::Category::Rendering, VulkanContext);
LH_DELETE(Memory::Category::Rendering, ctx);

void* buf = LH_ALLOC(Memory::Category::Resources, sizeBytes);
LH_FREE(Memory::Category::Resources, buf, sizeBytes);
```

Each macro records to `MemoryTracker` *and* fires `LH_PROFILE_ALLOC` / `LH_PROFILE_FREE` (Tracy memory zone — see [profiling.md](profiling.md)).

---

## STL gap (intentional)

`std::vector`, `std::unordered_map`, `std::string`, etc. allocate via the default `std::allocator` and **bypass `MemoryTracker`**. Same for third-party libraries (Assimp, ImGui, GLFW, VMA, Tracy itself).

This means the in-engine `MemoryTracker` snapshot reports **engine-boundary deliberate allocations only**. It is *not* a complete picture of process memory.

### Why we accept this

| Option considered | Rejected because |
|-------------------|------------------|
| Override global `operator new`/`delete` and assign all to `Category::General` | Third-party allocations dominate the count and have no actionable signal — pure noise, fakes the appearance of comprehensive coverage |
| Provide tracked STL allocators (`LH::Vector<T>`) and migrate every call site | Multi-week refactor across 100+ sites; some libs (EnTT internal containers) can't be replaced; cost outweighs solo-dev value |
| Accept gap, document it, capture untracked allocations via Tracy memory profiler instead | **Chosen.** Tracy's `TracyAlloc`/`TracyFree` global `operator new`/`delete` hooks (`memory/GlobalNewDelete.cpp`; Debug and Release builds, Dist has none) capture *every* allocation including STL/third-party at capture time, with full callstack. `MemoryTracker` keeps its narrow role: runtime category stats for in-engine UI |

### Coverage matrix

| Source of allocation | `MemoryTracker` | Tracy memory profiler |
|----------------------|-----------------|-----------------------|
| `LH_NEW` / `LH_ALLOC` call sites | ✅ category-tagged | ✅ category-named zone |
| `LinearAllocator` / `TaggedPageAllocator` page acquires | ✅ `FrameLinear` / `FrameTagged` | ✅ |
| VMA GPU allocations | ✅ `GPU` (allocate and free) | ✅ |
| `std::vector` / `std::string` / `std::unordered_map` growth | ❌ untracked | ✅ via global `operator new` hook |
| Third-party (Assimp, ImGui, GLFW) | ❌ untracked | ✅ via global `operator new` hook |

The Tracy column holds for Debug and Release builds only (`TRACY_ENABLE`). For *capture-time deep memory analysis*, attach Tracy. For *runtime per-category budgets visible in the editor*, use `MemoryTracker::GetSnapshot()`.

---

## When to revisit

A future epic could introduce tracked STL allocators (`LH::Vector<T>` + propagation through component arrays / asset caches) if:
- Profiling shows STL container churn dominates a hot path
- A specific subsystem needs per-call-site category breakdown beyond what Tracy callstacks provide
- The engine grows beyond solo-dev scope and team coordination requires stricter conventions

Until then, the gap is named, not hidden.
