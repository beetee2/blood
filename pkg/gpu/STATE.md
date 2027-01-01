# pkg/gpu State

Living truth ledger (`<= 80` lines; check with `state-check pkg/gpu/STATE.md`).

Docs: [`AGENTS.md`](AGENTS.md) · [`gpu-platform.md`](../../docs/gpu/gpu-platform.md) · [`gpu-shader-compiler.md`](../../docs/gpu/gpu-shader-compiler.md) · [`gpu-roadmap.md`](../../docs/gpu/gpu-roadmap.md)

## Active Goal

Slices 1–6 (Rung 1 + Rung 2 plumbing) complete: Blood SPIR-V v2, `@task`/`@mesh` `TaskPayloadWorkgroupEXT` + `PerPrimitiveEXT` + `draw_mesh_tasks_indirect`, `fragmentStoresAndAtomics`/`vertexPipelineStoresAndAtomics`, zero-alloc encoder `cmd_refit_tlas`, `HotMeshPipeline`, linear `Blas`/`Tlas` + `VkPipelineCache`, and resident `blood spirv-server`.

## Open Defects

- Both versions of Vice City exceed the 15% edge halo limit at 1440p (17.15% day, 20.59% night). Fork and port stills are byte-identical. See the [comparison](../../docs/gpu/upstream-port.md).

## Unverified

- The port was tested headlessly. Windowed play and motion quality need separate checks. Mesa llvmpipe covered simulation, while the RTX 3080 covered rendering.

## Port measurements

- RTX 3080, 25 real edits per target, median / p95 including the pipeline swap. Vice City asphalt took 40.86 / 43.54 ms and Neon Vortex lightning took 36.37 / 38.37 ms. Repeated unchanged reloads took 0.57 and 0.50 ms at the median.
- After rejecting an invalid edit, 64 worlds × 600 ticks reached 39,407 world frames/s for Vice City and 228,216 simulated frames/s for Neon Vortex. The validated Vice City 1440p profile averaged 6.02 ms with 120 MB peak tracked VRAM.
- Release and instrumented modules passed Vulkan 1.3 validation. The NVIDIA and Mesa rollouts had zero invariant failures, GPU faults and validation messages.

## Earlier hardware results

- `v2_hw_tests.blood` + `ext_tests.blood` + `spirv_tests.blood` (`78/78` pass): Blood BLAS/TLAS `VK_KHR_ray_query`, zero-alloc `Control.cmd_refit_tlas` (0 VRAM delta), `HotMeshPipeline` fail-closed reload, `TaskPayloadWorkgroupEXT` + `PerPrimitiveEXT` + `atomic_max_u64` `spirv-val`, `VkPipelineCache` round-trip.
- `vice-city` Rung 2 consumer (`apps/vice-city`): `2560×1440` `R64Uint` visbuf + `@task`/`@mesh` Hi-Z cull + indirect `@compute` small raster + `31 µs` encoder `cmd_refit_tlas` + 4 indirect RT shaders in **`3.11 ms`** (`321 FPS`, `119 MB` VRAM); `64×600` 100-car XPBD rollout **`87,493` world FPS** (`0` faults/val errors on RTX 3080 & `llvmpipe`).
- `shader-game` Rung 0/1 regression (`pcache_loaded: true`): `64×600` **`538,705` eff sim FPS**, warm reload `0.45–0.74 ms` (`0` faults/val errors).
- RTX 3080 1920×1080 `--dev --emit spirv` fault overhead (A/B/A/B, 120f/round): Fragment SDF `0.451 -> 0.455 ms` (`+0.8%`), PBR `0.057 -> 0.077 ms` (`+35.1%`), Twin 3 total `0.256 -> 0.267 ms` (`+4.3%`).

## Budgets

- `0` steady-state heap allocations in command recording, TLSF, fence retirement, and hazard solving (`@budget(max_heap_allocs: 0)`).
- `<= 128 B` inline push-constant payload per draw/dispatch; `1` universal bindless + BDA + TLAS (`binding 3`) `VkPipelineLayout` on Vulkan 1.3+.
- `0` `spirv-val --target-env vulkan1.3` errors and `0` `VK_LAYER_KHRONOS_validation` errors/warnings on RTX 3080 and Mesa `llvmpipe`.
- `< 50 ms` warm end-to-end shader hot-reload via resident `blood spirv-server` + persistent `VkPipelineCache` (`0.25–0.74 ms` warm hit, `32–49 ms` incremental miss); `< 1 ms` warm `BIR -> SPIR-V 1.6` for small kernels (`210–687 µs`).

## Ship Cutline

- [x] Slice 1A–1D: Pure `pkg/gpu` (`DriverToken`, bindless handles, `shader.blood`, TLSF, hazard planner, `Gpu.Sim`), `@vertex`/`@fragment`/`@compute`/`@task`/`@mesh`/`@grad`, `gpu.vulkan` Linux C23 backend, Twin 1 SDF (OKLab ΔE `0.0000`) & deterministic fault corpus (`5/5` parity).
- [x] Slice 2–3: Lit 3D PBR (`0.057 ms`, OKLab ΔE `0.0003`) + Active Diagnostic Hypothesis Replay + 250k GPU-driven indirect cull (`0.256 ms`, `250k/250k` `math.Aabb` parity, `0` val errors).
- [x] Slice 4: Live `pkg/watch` hot-reload (`0` drops), 2×2 quad & workgroup SSA tracers, `VK_EXT_mesh_shader`/Subgroups/`VK_KHR_ray_query` on RTX 3080 & `llvmpipe`.
- [x] Slice 5 (Rung 1): Blood SPIR-V v2 (`pub const`/`@spec_const`, `&&`/`||`, non-`Block` helpers, struct BDA, `f16`/`simd<f32,4>`, sized shared, 32/64-bit atomics, `VK_KHR_ray_query`), linear `Blas`/`Tlas` + `VkPipelineCache`, resident `blood spirv-server`.
- [x] Slice 6 (Rung 2 plumbing): `fragmentStoresAndAtomics` + `vertexPipelineStoresAndAtomics` + render/indirect sync2 barriers, `TaskPayloadWorkgroupEXT` + `PerPrimitiveEXT` + `draw_mesh_tasks_indirect`, zero-alloc persistent-scratch `Control.cmd_refit_tlas`, `HotMeshPipeline` (`78/78` tests + `vice-city` 1440p verified).
