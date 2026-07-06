# KosmicKrisp × DXVK — minimal enablement fork

Private fork of [Mesa](https://gitlab.freedesktop.org/mesa/mesa) carrying the
**minimum patch set** needed to run DXVK (Direct3D 9) on KosmicKrisp — Mesa's
Vulkan-on-Metal driver — under Wine/CrossOver on Apple Silicon.

Verified with GTA IV (D3D9) and GTA III (D3D8, via d8vk) on an M1 Max,
macOS 27, CrossOver 26.2, Metal 4.

## What's in the fork (7 commits on top of upstream `4c1d39fa98f`)

| Commit | What / why |
|---|---|
| enablement | Flat dylib exports (`vkGetInstanceProcAddr`, `vkGetDeviceProcAddr`, `vkCreateMetalSurfaceEXT`) — CrossOver's `CX_LIBVULKAN` dlopens the driver directly and probes these with `dlsym`. Advertise `geometryShader`/`fillModeNonSolid`/`VK_EXT_depth_clip_enable` (DXVK device requirements). DEVICE_LOCAL-only memory type + keep tiled images out of host-visible types (tiled Metal textures need a real `MTLHeap`; winevulkan host-imports every mappable type, and imported memory is buffer-backed). 1×1 clamp for targetless 0×0 render passes. WSI `memoryTypeIndex` mask-vs-index fix. x86_64 cross file. |
| import hardening | External-memory (host-pointer) import path: fail cleanly with `VK_ERROR_INVALID_EXTERNAL_HANDLE` instead of asserting/crashing on unusable imports. |
| `VK_EXT_map_memory_placed` | **The big one.** Wine's wow64 layer needs placed memory maps to keep driver mappings inside the 32-bit guest's address space. Without it, winevulkan falls back to eagerly host-importing all mappable memory, which exhausts the 4 GB guest VA in minutes → `allocate_virtual_memory` OOM → game crash in `Lock()`. Implemented with `mach_vm_remap` (map + unmap-with-reserve). |
| import mask | Keep all memory types in the host-pointer import mask (CrossOver imports every type). |
| env gate | `KK_ENABLE_PLACED_MAPS` gate for the above. |
| page alignment | Align allocations to the host page size (16 KB on Apple Silicon) so placed maps land on mappable boundaries. |
| lenient GIPA | Wine's win32u calls core-1.1 names (e.g. `vkGetPhysicalDeviceProperties2`) unchecked on a Vulkan 1.0 instance and jumps to whatever comes back — a strict per-apiVersion `vkGetInstanceProcAddr` returns NULL → crash at `ip=0` (black screen). Retry lookups leniently at 1.3. Also flips placed maps default-ON. |

Deliberately **not** included (kept in the full working fork): pipeline
cookbook / on-disk PSO cache, compile QoS + throttling, async pipeline-library
compilation, fixed-function blend migration, memory-budget fix, DXIL backend.
First launches recompile every shader synchronously — expect heavy stutter on
cold cache, and on very shader-heavy titles a sustained compile flood can
starve the macOS WindowServer.

## Build (arm64 host → x86_64 dylib for Rosetta wine)

```sh
meson setup build-kk-x64 --cross-file x86_64-macos-cross.txt \
  -Dbuildtype=release -Dplatforms=macos \
  -Dvulkan-drivers=kosmickrisp -Dgallium-drivers= -Dzstd=disabled
ninja -C build-kk-x64 src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib
```

Note: mesa's build-machine tools (`mesa_clc` etc.) compile native arm64; only
the driver dylib is x86_64. If meson picks wrong tools, put native ones first
in `PATH`.

## Wire into CrossOver

```sh
# point CrossOver's wined3d/vulkan at the driver (per-bottle or in the launcher):
export CX_LIBVULKAN=/path/to/libvulkan_kosmickrisp.dylib
```

Drop DXVK's 32-bit `d3d9.dll` next to the game exe (DLL override native).

### Env knobs

| Var | Default | Meaning |
|---|---|---|
| `KK_ENABLE_PLACED_MAPS` | `true` | `VK_EXT_map_memory_placed` support (the 32-bit VA fix) |

## Provenance

Extracted from a larger private working fork; each commit here was
individually field-verified against GTA IV under CrossOver 26.2.
