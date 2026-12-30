# pkg/gpu State

Living truth ledger (`<= 80` lines; check with `state-check pkg/gpu/STATE.md`).

Docs: [`AGENTS.md`](AGENTS.md) · [`gpu-platform.md`](../../docs/design/gpu-platform.md) · [`gpu-shader-compiler.md`](../../docs/design/gpu-shader-compiler.md) · [`gpu-roadmap.md`](../../docs/design/gpu-roadmap.md)

## Active Goal

Slice 1: Reshape `pkg/gpu` around opaque bindless-first handles, add compiler-integrated Blood shaders (`@vertex`/`@fragment`/`@compute`, `@grad`, `BIR -> SPIR-V 1.6`, deterministic `atomicMin` fault buffer), ship the Linux C23 Vulkan 1.3 backend (`gpu.vulkan`), and pass Twin Rung 1 against Three.js (`three/webgpu` + TSL).

## Open Defects

- `pkg/gpu/service.blood` and `pkg/gpu/handles.blood` still expose WebGPU `BindGroup` APIs and forbid `BUF_MAP_WRITE | BUF_STORAGE` (blocking ReBAR/UMA); scheduled for clean pre-1.0 replacement in Slice 1A.
- No native `gpu.vulkan` backend or compiler `BIR -> SPIR-V 1.6` emitter exists yet (`Gpu.Sim` is currently the only `gpu.Gpu` provider).

## Unverified

- Command-recording throughput curve on discrete Vulkan 1.3 hardware across: (1) direct C23 calls, (2) batched Blood `@repr(C)` command tapes, (3) multi-threaded per-worker `VkCommandPool`s, and (4) `vkCmdDrawIndexedIndirectCount` (benchmark in Slices 1 and 3).
- Runtime overhead of dev-mode SPIR-V `NaN`/`Inf`/`Slice<T>` OOB instrumentation on fragment-heavy vs. compute-bound passes.

## Budgets

- `0` steady-state heap allocations in command recording, TLSF sub-allocation, fence retirement, and hazard solving (`@budget(max_heap_allocs: 0)`).
- `<= 128 B` inline push-constant payload per draw/dispatch; `1` universal bindless + BDA `VkPipelineLayout` on Vulkan 1.3+.
- `0` `spirv-val --target-env vulkan1.3` errors and `0` `VK_LAYER_KHRONOS_validation` errors/warnings on discrete Vulkan and Mesa `llvmpipe`.
- `< 1 ms` warm `BIR -> SPIR-V 1.6` shader compilation latency; OKLab parity (`percept-check --ref`) against matched Three.js WebGPU twins.

## Ship Cutline

- [ ] Slice 1A: Reshape `pkg/gpu` (`DriverToken`, bindless handles, phantom space/color types, TLSF, hazard planner, `Gpu.Sim` parity).
- [ ] Slice 1B: `compiler/` `@vertex`/`@fragment`/`@compute` check, `@grad`, `BIR -> SPIR-V 1.6`, deterministic `atomicMin` fault pass (`spirv-val` clean).
- [ ] Slice 1C: `gpu.vulkan` Linux C23 Vulkan 1.3 backend (lazy loader, BDA, bindless table, `dynamicRendering`, `synchronization2`, timeline semaphores, offscreen PNG + Wayland/XCB, timestamps).
- [ ] Slice 1D: Twin Rung 1 (raymarched SDF + `@grad` vs. Three.js TSL via `webgpu-probe`, `pics ab`, `percept-check`) + broken-shader `NaN`/OOB diagnostic tests.
- [ ] Slice 2: Lit 3D PBR + bindless mipmapped textures + Reverse-Z + Active Diagnostic Hypothesis Replay + failure capsules (Twin Rung 2 vs. Three.js PBR).
- [ ] Slice 3: 250k+ GPU-driven indirect instances + async compute + 4-way command-recording shootout (Twin Rung 3 vs. Three.js `InstancedMesh`).
- [ ] Slice 4: `< 1 ms` live shader hot-reload + 2×2 quad / workgroup CPU tracer CLI + optional mesh/subgroup/ray-query capability extensions.
