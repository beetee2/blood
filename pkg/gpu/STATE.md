# pkg/gpu State

Living truth ledger (`<= 80` lines; check with `state-check pkg/gpu/STATE.md`).

Docs: [`AGENTS.md`](AGENTS.md) · [`gpu-platform.md`](../../docs/design/gpu-platform.md) · [`gpu-shader-compiler.md`](../../docs/design/gpu-shader-compiler.md) · [`gpu-roadmap.md`](../../docs/design/gpu-roadmap.md)

## Active Goal

Slice 1 complete (bindless `pkg/gpu`, compiler `BIR -> SPIR-V 1.6` + `@grad` + `OpAtomicUMin` faults, Linux C23 `gpu.vulkan` 1.3, Twin Rung 1 SDF OKLab ΔE `0.0000` vs Three.js WebGPU). Next: Slice 2 lit 3D PBR + bindless mipmapped textures + Reverse-Z + Active Diagnostic Hypothesis Replay.

## Open Defects

- Warm `BIR -> SPIR-V 1.6` compile time is ~21–29 ms under `--dev` unoptimized compiler build; measure under release self-build to confirm `< 1 ms` budget.
- `gpu.DriverToken.make_fence` emits one `lex_make_constructor` lint advice (`make` vs `new`); schedule rename in Slice 2 cleanup.

## Unverified

- Command-recording throughput curve across batched Blood command tapes, multi-threaded `VkCommandPool`s, and `vkCmdDrawIndexedIndirectCount` (Slice 3).
- Runtime overhead of dev-mode SPIR-V `NaN`/`Inf`/`Slice<T>` OOB instrumentation on fragment-heavy vs. compute-bound passes.

## Budgets

- `0` steady-state heap allocations in command recording, TLSF, fence retirement, and hazard solving (`@budget(max_heap_allocs: 0)`).
- `<= 128 B` inline push-constant payload per draw/dispatch; `1` universal bindless + BDA `VkPipelineLayout` on Vulkan 1.3+.
- `0` `spirv-val --target-env vulkan1.3` errors and `0` `VK_LAYER_KHRONOS_validation` errors/warnings on RTX 3080 and Mesa `llvmpipe`.
- `< 1 ms` warm `BIR -> SPIR-V 1.6` release latency; OKLab parity (`percept-check --ref`) against matched Three.js WebGPU twins.

## Ship Cutline

- [x] Slice 1A: Reshape `pkg/gpu` (`DriverToken`, bindless handles, phantom space/color types, TLSF, hazard planner, `Gpu.Sim` parity).
- [x] Slice 1B: `compiler/` `@vertex`/`@fragment`/`@compute` check, `@grad`, `BIR -> SPIR-V 1.6`, deterministic `OpAtomicUMin` fault pass (`spirv-val` clean).
- [x] Slice 1C: `gpu.vulkan` Linux C23 Vulkan 1.3 backend (lazy loader, BDA, bindless table, `dynamicRendering`, `synchronization2`, timeline semaphores, offscreen PNG + XCB, timestamps).
- [x] Slice 1D: Twin Rung 1 (raymarched SDF + `@grad` vs. Three.js TSL: OKLab ΔE `0.0000`, `0.017 ms` CPU vs `0.48 ms` JS) + deterministic `NormalizeZero`/`SliceOob` fault corpus (5/5 byte-identical on RTX 3080 & `llvmpipe`).
- [ ] Slice 2: Lit 3D PBR + bindless mipmapped textures + Reverse-Z + Active Diagnostic Hypothesis Replay + failure capsules (Twin Rung 2 vs. Three.js PBR).
- [ ] Slice 3: 250k+ GPU-driven indirect instances + async compute + 4-way command-recording shootout (Twin Rung 3 vs. Three.js `InstancedMesh`).
- [ ] Slice 4: `< 1 ms` live shader hot-reload + 2×2 quad / workgroup CPU tracer CLI + optional mesh/subgroup/ray-query capability extensions.
