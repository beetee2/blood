# pkg/gpu State

Living truth ledger (`<= 80` lines; check with `state-check pkg/gpu/STATE.md`).

Docs: [`AGENTS.md`](AGENTS.md) · [`gpu-platform.md`](../../docs/design/gpu-platform.md) · [`gpu-shader-compiler.md`](../../docs/design/gpu-shader-compiler.md) · [`gpu-roadmap.md`](../../docs/design/gpu-roadmap.md)

## Active Goal

Slices 1–4 complete (`twin-01-sdf`, `twin-02-pbr`, `twin-03-instances`, `twin-04-tools`): `pkg/watch` hot-reload (`76 µs` `BIR -> SPIR-V`, `0` dropped frames), 2×2 quad & workgroup CPU SSA tracers (`schema_version: 1`), and capability-queried mesh/subgroup/ray-query extensions on RTX 3080 & `llvmpipe` (`67/67` scrubbed + validated tests, `0` lint findings, `0` validation errors).

## Open Defects

- None (`make_fence` lint fixed; release warm `BIR -> SPIR-V` verified at `2–3 µs` in-process and `70–81 µs` incremental CLI, well under the `< 1 ms` budget).

## Unverified

- Runtime overhead of dev-mode SPIR-V `NaN`/`Inf`/`Slice<T>` OOB instrumentation on fragment-heavy vs. compute-bound passes.

## Budgets

- `0` steady-state heap allocations in command recording, TLSF, fence retirement, and hazard solving (`@budget(max_heap_allocs: 0)`).
- `<= 128 B` inline push-constant payload per draw/dispatch; `1` universal bindless + BDA `VkPipelineLayout` on Vulkan 1.3+.
- `0` `spirv-val --target-env vulkan1.3` errors and `0` `VK_LAYER_KHRONOS_validation` errors/warnings on RTX 3080 and Mesa `llvmpipe`.
- `< 1 ms` warm `BIR -> SPIR-V 1.6` release latency (`3 µs` in-process, `70–81 µs` incremental CLI); OKLab parity (`percept-check --ref`) against matched Three.js WebGPU twins.

## Ship Cutline

- [x] Slice 1A: Reshape `pkg/gpu` (`DriverToken`, bindless handles, phantom space/color types, TLSF, hazard planner, `Gpu.Sim` parity).
- [x] Slice 1B: `compiler/` `@vertex`/`@fragment`/`@compute` check, `@grad`, `BIR -> SPIR-V 1.6`, deterministic `OpAtomicUMin` fault pass (`spirv-val` clean).
- [x] Slice 1C: `gpu.vulkan` Linux C23 Vulkan 1.3 backend (lazy loader, BDA, bindless table, `dynamicRendering`, `synchronization2`, timeline semaphores, offscreen PNG + XCB, timestamps).
- [x] Slice 1D: Twin Rung 1 (raymarched SDF + `@grad` vs. Three.js TSL: OKLab ΔE `0.0000`, `0.017 ms` CPU vs `0.48 ms` JS) + deterministic `NormalizeZero`/`SliceOob` fault corpus (5/5 byte-identical on RTX 3080 & `llvmpipe`).
- [x] Slice 2: Lit 3D PBR + bindless mipmapped textures + Reverse-Z + Active Diagnostic Hypothesis Replay + failure capsules (Twin Rung 2 vs. Three.js PBR: OKLab ΔE `0.0003`, `0.055 ms` GPU vs `0.360 ms`, `0.019 ms` CPU vs `1.30 ms` JS, `17.8 MB` vs `32.5 MB` VRAM, `0` validation errors on RTX 3080 & `llvmpipe`).
- [x] Slice 3: 250k GPU-driven indirect instances + `AsyncCompute` sync + exact `math.Aabb` cull parity (`250k/250k`) + 4-way shootout (`100` -> `CommandTape` `0.025 ms`, `10k`/`250k` -> `IndirectCount` `0.030`/`0.051 ms` CPU; Twin 3 vs Three.js: OKLab ΔE `0.0000`, `0.258` vs `1.30 ms` GPU, `0.033` vs `1.08 ms` CPU, `20.7` vs `27.0 MB` VRAM, `0` val errors).
- [x] Slice 4: `< 1 ms` live `pkg/watch` shader hot-reload (`76 µs` `BIR -> SPIR-V`, `0` dropped frames) + 2×2 quad / workgroup CPU SSA tracer CLI (`schema_version: 1`, byte-identical) + capability-queried `VK_EXT_mesh_shader`/Subgroups/`VK_KHR_ray_query` on RTX 3080 & `llvmpipe` (`0` val errors, fail-closed `CapabilityUnsupported`).
