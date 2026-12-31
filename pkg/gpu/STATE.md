# pkg/gpu State

Living truth ledger (`<= 80` lines; check with `state-check pkg/gpu/STATE.md`).

Docs: [`AGENTS.md`](AGENTS.md) · [`gpu-platform.md`](../../docs/design/gpu-platform.md) · [`gpu-shader-compiler.md`](../../docs/design/gpu-shader-compiler.md) · [`gpu-roadmap.md`](../../docs/design/gpu-roadmap.md)

## Active Goal

Slices 1–5 (Rung 1) complete: Blood SPIR-V v2 (`pub const`/`@spec_const`, `&&`/`||`, non-`Block` helpers, typed struct BDA, `f16`/`simd<f32,4>`, sized shared, 32/64-bit atomics, full `VK_KHR_ray_query`), linear `Blas`/`Tlas` + `VkPipelineCache`, and resident `blood spirv-server` (`79/79` scrubbed tests, `0` val/lint findings).

## Open Defects

- None (`79/79` scrubbed `pkg/gpu/` + `compiler/spirv/` + `spirv_server` tests pass, `16/16` `check-examples`, `kaizen-check` pass, `0` lint findings).

## Unverified

- None. Verified receipts on RTX 3080 + Mesa `llvmpipe` (`VK_LAYER_KHRONOS_validation`, `0` errors, `0` warnings):
  - `v2_hw_tests.blood` (`4/4` pass): Blood BLAS/TLAS `VK_KHR_ray_query` (`t=2.0`, TLAS refit `t=5.0`, BLAS refit `t=4.0`, VRAM clean, fail-closed `CapabilityUnsupported`); SPIR-V v2 (`pub const`, `&&`/`||`, `Slice<Particle>` helper, `f16` BDA, `simd<f32,4>`, 512-slot shared, all 32/64-bit atomics); `VkPipelineCache` round-trip.
  - `shader-game` `--daemon` (`pcache_loaded: true`, `303,640 B`): warm `reload render` **`0.65–0.74 ms`** (`1.82–2.10 ms` `--validation`), warm `reload sim` **`0.67–0.69 ms`** (`2.43–2.52 ms` `--validation`), `neon-vortex` `256×600` rollout **`1,006,309–1,015,074` eff sim FPS** (`0` faults/val errors).
  - RTX 3080 1920×1080 `--dev --emit spirv` fault overhead (A/B/A/B, 120f/round): Fragment SDF `0.451 -> 0.455 ms` (`+0.8%`), PBR `0.057 -> 0.077 ms` (`+35.1%`), Twin 3 total `0.256 -> 0.267 ms` (`+4.3%`).

## Budgets

- `0` steady-state heap allocations in command recording, TLSF, fence retirement, and hazard solving (`@budget(max_heap_allocs: 0)`).
- `<= 128 B` inline push-constant payload per draw/dispatch; `1` universal bindless + BDA + TLAS (`binding 3`) `VkPipelineLayout` on Vulkan 1.3+.
- `0` `spirv-val --target-env vulkan1.3` errors and `0` `VK_LAYER_KHRONOS_validation` errors/warnings on RTX 3080 and Mesa `llvmpipe`.
- `< 50 ms` warm end-to-end shader hot-reload via resident `blood spirv-server` + persistent `VkPipelineCache` (`0.65–0.74 ms` warm hit, `36–49 ms` incremental miss); `< 1 ms` warm `BIR -> SPIR-V 1.6` for small kernels (`210–687 µs`).

## Ship Cutline

- [x] Slice 1A–1D: Pure `pkg/gpu` (`DriverToken`, bindless handles, `shader.blood`, TLSF, hazard planner, `Gpu.Sim`), `@vertex`/`@fragment`/`@compute`/`@task`/`@mesh`/`@grad`, `gpu.vulkan` Linux C23 backend, Twin 1 SDF (OKLab ΔE `0.0000`) & deterministic fault corpus (`5/5` parity).
- [x] Slice 2–3: Lit 3D PBR (`0.057 ms`, OKLab ΔE `0.0003`) + Active Diagnostic Hypothesis Replay + 250k GPU-driven indirect cull (`0.256 ms`, `250k/250k` `math.Aabb` parity, `0` val errors).
- [x] Slice 4: Live `pkg/watch` hot-reload (`0` drops), 2×2 quad & workgroup SSA tracers, `VK_EXT_mesh_shader`/Subgroups/`VK_KHR_ray_query` on RTX 3080 & `llvmpipe`.
- [x] Slice 5 (Rung 1): Blood SPIR-V v2 (`pub const`/`@spec_const`, `&&`/`||`, non-`Block` helpers, struct BDA, `f16`/`simd<f32,4>`, sized shared, 32/64-bit atomics, `VK_KHR_ray_query`), linear `Blas`/`Tlas` + `VkPipelineCache`, resident `blood spirv-server` (`0.65–0.74 ms` warm reload, `79/79` tests).
