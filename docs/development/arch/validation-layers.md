# Vulkan Validation Layers

## Policy

Validation layers are **enabled by default in Debug**, **disabled by default in Release/Dist**, with a build-define override. Owned entirely by `VulkanContext` ([luth/source/luth/renderer/backend/vulkan/VulkanContext.{h,cpp}](../../../luth/source/luth/renderer/backend/vulkan/VulkanContext.h)).

---

## Enable / disable

### Build-config defaults

| Config | `LUTH_BUILD_*` define | `m_EnableValidationLayers` |
|--------|-----------------------|----------------------------|
| Debug     | `LUTH_BUILD_DEBUG`   | `true`  |
| DebugASan | `LUTH_BUILD_DEBUG`   | `true`  |
| Release   | `LUTH_BUILD_RELEASE` | `false` |
| Dist      | `LUTH_BUILD_DIST`    | `false` |

### Build-define override

Define `LUTH_ENABLE_VALIDATION` to force the value, regardless of build config:

| Compile flag | Effect |
|--------------|--------|
| `-DLUTH_ENABLE_VALIDATION=1` | Validation forced **on** (use to validate a Release build) |
| `-DLUTH_ENABLE_VALIDATION=0` | Validation forced **off** (use to disable in Debug for a perf-sensitive capture) |
| (undefined) | `BuildConfig.h` selects 1 under `LUTH_BUILD_DEBUG`, else 0 |

`LUTH_ENABLE_VALIDATION` is always defined by [`BuildConfig.h`](../../../luth/source/luth/core/BuildConfig.h)
(1 in Debug, 0 in Release/Dist, overridable per-config in premake), so the member is a single branchless line in
[`VulkanContext.h`](../../../luth/source/luth/renderer/backend/vulkan/VulkanContext.h):

```cpp
bool m_EnableValidationLayers = (LUTH_ENABLE_VALIDATION != 0);
```

Engine code never tests `_DEBUG` / `NDEBUG` directly — those are toolchain artifacts (see `BuildConfig.h`).

---

## Runtime override — `LUTH_VALIDATION`

The `LUTH_VALIDATION` **environment variable** overrides the build default in *any* build (no recompile) and
selects which feature tiers run — the mechanism for diagnosing **release-only** GPU faults. Unset honors the
build-config default above; `off`/`0`/`none` forces validation off even in Debug; any other value forces it
on. The default tier is `core` + sync-val + best-practices; **GPU-AV is opt-in only** (it perturbs submit
timing and can mask races). `ResolveValidationConfig()` parses it before `vkCreateInstance`.

Full toolkit — tiers, GPU checkpoints, Nsight Aftermath, and the device-lost playbook — is the normative
[arch/gpu-crash-debugging.md](gpu-crash-debugging.md). Validation is layer 1 of three.

---

## Layer requested

Single layer: `VK_LAYER_KHRONOS_validation` (the Khronos meta-layer that bundles all validation features).

`CreateInstance` calls `CheckValidationLayerSupport()` ([VulkanContext.cpp](../../../luth/source/luth/renderer/backend/vulkan/VulkanContext.cpp)) right after `ResolveValidationConfig()`; it enumerates `vkEnumerateInstanceLayerProperties` and verifies the layer is present **before** instance creation. If requested but missing (e.g. Vulkan SDK not installed on the dev machine), `m_EnableValidationLayers` is forced to `false` and a Renderer-channel error is logged. Instance creation continues without validation rather than crashing.

---

## Debug messenger

When validation is enabled, `SetupDebugMessenger()` registers a `VkDebugUtilsMessengerEXT` via `vkCreateDebugUtilsMessengerEXT` (loaded with `vkGetInstanceProcAddr`).

`CreateInstance` also chains the same create-info (`PopulateDebugMessengerCreateInfo`) into the instance `pNext`. That temporary messenger covers `vkCreateInstance` / `vkDestroyInstance`, which the persistent one cannot.

### Severity filter

Listens for: `VERBOSE | WARNING | ERROR` (skips `INFO`, which is too chatty).

### Message types

`GENERAL | VALIDATION | PERFORMANCE` — all three categories.

### Callback routing

`DebugCallback()` in [`VulkanContext.cpp`](../../../luth/source/luth/renderer/backend/vulkan/VulkanContext.cpp) maps Vulkan severity to engine log levels (Renderer channel, prefixed `Validation Layer:`) and counts errors:

| Vulkan severity | Engine log |
|-----------------|------------|
| `ERROR_BIT_EXT` | `LH_LOG(Renderer, error)` + error counter |
| `WARNING_BIT_EXT` | `LH_LOG(Renderer, warn)` |
| `VERBOSE_BIT_EXT` (and below) | dropped |

Returns `VK_FALSE` so Vulkan continues normal execution after the callback (the standard pattern — returning `VK_TRUE` aborts the call that triggered the message, which is reserved for layer-development scenarios).

### Error counter

`VulkanContext::ValidationErrorCount()` returns the number of ERROR messages since process start (a relaxed atomic,
readable from any thread). A LuthShot run with any is void: it exits with code 3, counted after `Close` so
teardown errors count too (see [capture-harness.md](capture-harness.md)). The count is also reported in the
`--bench` JSON (`validationErrors`) and over the editor control channel (`validation.count`).

### Cleanup

`Shutdown()` calls `vkDestroyDebugUtilsMessengerEXT` (loaded the same way) before `vkDestroyInstance`. Skipped when validation is disabled.

---

## When to override

| Scenario | Action |
|----------|--------|
| Profiling a Release build and want to confirm no validation errors | `LUTH_VALIDATION=1` for a one-off run (no rebuild); `-DLUTH_ENABLE_VALIDATION=1` only to change the config's default |
| Investigating a crash where validation noise is hiding the real issue | `-DLUTH_ENABLE_VALIDATION=0` in Debug |
| Capturing a Tracy frame with no validation overhead | `LUTH_VALIDATION=off`, or use a Release build |
| Distributing the engine | Dist build — validation is auto-off |

---

## Notes

- No `VK_LAYER_LUNARG_*` or `VK_LAYER_GOOGLE_*` layers are requested. The Khronos meta-layer covers everything LunarG/GOOGLE used to provide separately.
- Loader path: ensure the Vulkan SDK is installed on the dev machine — `VK_LAYER_KHRONOS_validation` ships with the SDK, not with the runtime drivers.
- The callback writes to the engine log stream (Renderer channel), so validation messages flow through the same sinks as normal engine logging (Console panel, file sink).
- Per-message-id suppression is **not** implemented. If a known false-positive becomes noisy, add a filter in `DebugCallback` keyed on `pCallbackData->pMessageIdName`.
