# Fiber System — Design & Vulnerability Mitigations

## Constraint
Zero OS-thread blocking in gameplay/render hot path.

## Vulnerability Mitigations

| # | Hazard | Mitigation |
|---|--------|------------|
| V1 | **Lock + Yield Inversion** — Yielding while holding a spin-lock causes convoy effects and cache destruction | Spin-locks only for < 100 cycle critical sections. Never yield under a lock. Long operations must be lock-free atomic states or dependent job chains |
| V2 | **Main Thread Starvation** — Main thread stealing heavy jobs blocks `glfwPollEvents()` | Main thread is isolated: OS poll → frame orchestration → present. Never enters worker steal loop |
| V3 | **VkCommandBuffer Thread Violation** — Implicit `WaitForCounter` migrates fiber to different OS thread, violating `VkCommandPool` affinity | RAII `RecordingScope` sets `IsRecording` in FLS. `Fiber::Yield()` asserts `IsRecording == false`. Hard crash in debug |
| V4 | **`WaitOnAddress` Lost Wakeup** — Worker calls `WaitOnAddress` after producer inserts work + wakes | One seq_cst `WorkEpoch` + `Sleepers` count. A sleeper bumps `Sleepers`, snapshots the epoch, re-scans the high queue, the ready fibers it may resume (pinned to it or unpinned) and every peer deque, then waits on the epoch. `NotifyWork` bumps the epoch and wakes only when someone sleeps: global-queue pushes wake one, parallel-for dispatches and ready fibers wake all (a ready fiber may be pinned to any worker). A lone job a worker pushes to its own deque does not wake: its pusher normally waits on it and runs it inline (V5), and waking a thief per level let a deep nested wait chain pin one fiber per level and exhaust the pool |
| V5 | **Sub-Job Context Switch Thrashing** — Forcing `SwitchToFiber` for trivial sub-jobs | Depth-limited inline execution. `InlineDepth` counter in `JobContext`, inline up to depth 4, then mandatory fiber switch |
| V6 | **GPU Stall ↔ Allocator Reset Deadlock** — GPU stalls on N-2, allocator for Frame N can't be reset | Overflow allocator tier. Frame N uses overflow page from CPU `TaggedPageAllocator` and/or GPU `GPUTaggedPageAllocator` (Onion/Garlic both halves wired post-`gpu-tagged-heap`); reclaimed via the direct `IsFrameComplete` sweep in `VulkanBackend::AcquireImage` |

## Key Design Decisions

- **Custom x86_64 MASM context switch** (post-`custom-fibers` v2.11.0) — `make_fcontext` + `jump_fcontext` over `VirtualAlloc`-backed 2 MB stacks with a low-end guard page. A pooled fiber keeps its stack for life: `Fiber::Prepare` re-arms the entry context per job (allocating only on first use), so a job costs no VirtualAlloc/VirtualFree (each free was a process-wide TLB shootdown). Replaces Win32 `CreateFiberEx`/`SwitchToFiber` so ASan can track per-fiber stack bounds (Win32 fibers expose no bounds before the first switch). ASan `start_switch_fiber` / `finish_switch_fiber` hooks paired around the asm switch in the C++ wrapper (Folly pattern).
- **Per-fiber JobContext lookup via TIB ArbitraryUserPointer** (`gs:[0x28]`) — swapped per switch by the MASM save/restore of NT_TIB fields (StackBase / StackLimit / DeallocationStack / FiberData / ArbitraryUserPointer). Replaces Win32 FLS; access via `__readgsqword(0x28)` / `__writegsqword(0x28)` intrinsics.
- **`JobContext` fields**: `InlineDepth` (u32, V5), `IsRecording` (bool, V3).
- **Worker loop order**: Ready Fibers → Global High Queue (MPMC) → Local Deque (LIFO) → Steal (FIFO) → Poll GPU → `WaitOnAddress` with generation counter (V4).
- **`WaitForCounter` policy (V5)**: If `InlineDepth < 4`, execute inline with `InlineDepth++`. If ≥ 4, `AllocateFiber()` → `SwitchTo()`. The yield path loops back after wake to re-check the busy bit — the v2.10.0 UAF was caused by `return`ing past the wake before `DecrementCounter`'s trailing `fetch_sub(1)` cleared the bit; foundation-testing (v2.11.1) carries the regression test.
