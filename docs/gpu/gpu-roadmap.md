# Blood GPU & Shader Platform — Agent Implementation Plan

Status: normative

Ordered vertical-slice execution plan for building Blood's unified GPU runtime ([`gpu-platform.md`](gpu-platform.md)) and compiler-integrated Blood shader pipeline ([`gpu-shader-compiler.md`](gpu-shader-compiler.md)) on Linux Vulkan 1.3+ first, structured so single agents or parallel subagent swarms can execute autonomously.

## 1. How Agents Pick Up Work

1. **Read state first:** Open `pkg/gpu/STATE.md` (active slice, open defects, unverified items, budgets, unchecked `[ ]` cutline items) and `pkg/gpu/AGENTS.md`.
2. **Claim one track or vertical slice:** Check whether the active slice needs a compiler rebuild (`blood build --dev blood.drive.main -o /tmp/blood-stage1`). Use `/tmp/blood-stage1` for all compilation of packages using new `@vertex`/`@fragment`/`@compute` attributes.
3. **Follow repo invariants:**
   - Keep `pkg/gpu` pure Blood (`caps: []`, zero FFI); isolate Linux Vulkan C23 in child package `gpu.vulkan` following `pkg/blas/cblas/package.blood`.
   - Register every new file under `compiler/` in `compiler/package.blood`.
   - Add a package row in `pkg/README.md` whenever creating a new `package.blood` under `pkg/`.
   - Mark every exported item/field `pub` and every hidden item/field `priv`.
   - Respect `tools/folder-shape-ratchet.tsv` (put 3+ sibling files into a plain subfolder instead of `prefix_*.blood` loose files).
   - Zero `unsafe` in `.blood`; zero unrequested back-compat shims or dead enums.
4. **Verify all 5 gates** before flipping a cutline item `[x]` in `pkg/gpu/STATE.md`.
5. **Close cleanly:** Run `state-check pkg/gpu/STATE.md` and `blood-dev kaizen --strict` before committing.

## 2. The 5 Mandatory Verification Gates

Every slice must pass all five independent gates—no single gate can certify another:

| Gate | Purpose | Commands / Artifacts |
|---|---|---|
| **1. Host, ownership & hygiene** | Host safety, zero leaks, zero hot-path allocs, repo rules | `blood check`, `blood lint`, `@budget(max_heap_allocs: 0)` tests, `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`, `state-check pkg/gpu/STATE.md`, `blood-dev kaizen --strict` |
| **2. SPIR-V & native API validation** | GPU IR legality, C23 cleanliness, Vulkan sync correctness | `spirv-val --target-env vulkan1.3` on every emitted module; `clang -std=c23 -Wall -Wextra -Wshadow -Werror` + `--asan`/`--ubsan` on C23; `VK_LAYER_KHRONOS_validation` abort-on-error on both discrete Vulkan hardware and Mesa `llvmpipe` |
| **3. CPU reference & broken-shader corpus** | Shader semantics and diagnostic honesty | ULP / `image.diff` tolerance parity between CPU Blood execution and Vulkan GPU output, **plus** intentionally broken shaders/draws asserting exact JSON diagnostics (`shader_nan`, `slice_oob`, `backface_culled`, `behind_camera`, `depth_rejected`) and failure capsule creation |
| **4. Independent visual reference (Three.js twin)** | Catch shared math bugs between Blood CPU and Blood GPU | Matched Three.js (`three/webgpu` + TSL) scene at identical `1920x1080` (`dpr=1`), camera, geometry, and lighting profiled in Chrome via `webgpu-probe` -> `pics ab` contact sheet + `percept-check --ref` OKLab parity gate |
| **5. Native hardware benchmarks** | Honest performance tracking | Hardware `VK_QUERY_TYPE_TIMESTAMP` pass ms/frame, CPU encode/submit ms/frame (`blood bench` / `blood profile`), shader compile latency (`µs`), and live/peak VRAM compared against `webgpu-probe` JSON receipts |

Note: Never run two GPU probes/benchmarks simultaneously—contention invalidates timestamps.

## 3. Vertical Slices & Parallel Subagent Workstreams

### Slice 1 — End-to-End Foundation + Twin Rung 1 (Raymarched SDF with Analytical `@grad`)

**Goal:** First real pixels on Linux Vulkan 1.3 from a canonical Blood `@compute`/`@vertex`/`@fragment` shader with zero manual barriers, zero bind groups, deterministic `NaN`/OOB fault reporting, and a verified side-by-side match against Three.js WebGPU/TSL.

#### Parallel tracks

##### Track 1A — Reshape `pkg/gpu` & Phantom Space/Color Algebra (`caps: []`, pure Blood)

```text
pkg/gpu/handles.blood        # lift MAP_WRITE/MAP_READ ban; MemoryKind; Tex2d/Slice<T>/MutSlice<T>
pkg/gpu/service.blood        # replace BindGroup API with bindless push <=128B, dynamic passes, timelines
pkg/gpu/driver_token.blood   # linear DriverToken wrap/unwrap bridge for backend child packages
pkg/gpu/spaces.blood         # Point/Direction/UnitDir/Normal/Transform<From,To>/Color<Linear|Srgb>
pkg/gpu/tlsf.blood           # pure-Blood TLSF sub-allocator (@budget(max_heap_allocs: 0))
pkg/gpu/hazard.blood         # static+dynamic access -> sync2 barrier/layout planner
pkg/gpu/diagnostic.blood     # fault record types, decoder, JSON schema_version: 1 emitter
pkg/gpu/sim/                 # retarget Gpu.Sim + SimGpuTape to reshaped Gpu service
pkg/gpu/gpu_tests.blood      # retarget + TLSF fuzz + hazard solver + space compile-fail tests
pkg/gpu/sim_tests.blood      # retarget + fault-injection + cross-scope DriverToken trap tests
```

- Exit: `blood check pkg/gpu/ && blood lint pkg/gpu/ && BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/gpu/`.

##### Track 1B — `compiler/` Shader Attributes, `@grad` & `BIR -> SPIR-V 1.6`

Register new compiler files in `compiler/package.blood`:

```text
compiler/syntax/             # parse @vertex, @fragment, @compute(X,Y,Z), @builtin, @location, @grad
compiler/resolve/            # resolve shader entry-point & attribute bindings
compiler/check/              # enforce <=128B push struct, Copy/fixed-size types, no ambient globals
compiler/spirv/ssa.blood     # typed Shader SSA IR + structured CFG validation
compiler/spirv/autodiff.blood    # forward-mode dual-number @grad / @jacobian
compiler/spirv/fault_inst.blood  # dev-mode NaN/Inf/normalize(0)/Slice OOB via OpAtomicUMin
compiler/spirv/reflect.blood     # static ShaderAccessSummary + scalar layout Offset/Stride
compiler/spirv/encode.blood      # binary SPIR-V 1.6 word emitter (PhysicalStorageBuffer64)
compiler/spirv/lower_bir.blood   # BIR -> Shader SSA lowering
compiler/spirv/spirv_tests.blood # emit & validate every test module via spirv-val --target-env vulkan1.3
```

- Exit: `/tmp/blood-stage1` builds cleanly; all `spirv_tests.blood` modules pass `spirv-val --target-env vulkan1.3`.

##### Track 1C — Raw Linux Vulkan 1.3 Backend (`gpu.vulkan`)

Also add a `gpu.vulkan` row to `pkg/README.md`:

```text
pkg/gpu/vulkan/package.blood     # name: "gpu.vulkan", linux Link (dl/m), no hard -lvulkan
pkg/gpu/vulkan/README.md         # setup, validation flags, headless + Wayland/XCB usage
pkg/gpu/vulkan/vk_linux.h        # @repr(C) descriptors matching Blood ABI
pkg/gpu/vulkan/vk_linux.c        # C23 VK_NO_PROTOTYPES dlopen loader, dynamicRendering, sync2, BDA
pkg/gpu/vulkan/vulkan.blood      # Gpu.Vulkan layer wiring DriverToken, TLSF, FrameRing, hazard planner
pkg/gpu/vulkan/vulkan_tests.blood # headless offscreen + llvmpipe + validation + timestamps + fault buf
```

- Required features: `bufferDeviceAddress`, `descriptorIndexing` (update-after-bind), `scalarBlockLayout`, `dynamicRendering`, `synchronization2`, `timelineSemaphore`, `VK_QUERY_TYPE_TIMESTAMP`, `VK_QUERY_TYPE_PIPELINE_STATISTICS`, negative-height viewport Y-flip, headless PNG readback via `pkg/image`, plus Wayland/XCB swapchain.
- Exit: Zero `VK_LAYER_KHRONOS_validation` errors/warnings on discrete Vulkan and `llvmpipe`; ASan/UBSan clean; `clang -std=c23 -Wall -Wextra -Wshadow -Werror` clean.

##### Track 1D — Twin Rung 1 Showcase & Broken-Shader Fault Corpus

Example standalone showcase layout:

```text
bench/gpu/twin-01-sdf/
  blood/                     # animated raymarched SDF shader using @grad normals + soft shadows
  three/                     # matched Three.js three/webgpu + TSL raymarcher (1920x1080, dpr=1)
  fault-corpus/              # intentional normalize(0) NaN shader + Slice<T> OOB shader
```

- Exit:
  - `pics ab` contact sheet and `percept-check --ref` OKLab parity pass between Blood+Vulkan and Three.js TSL.
  - `image.diff` matches Blood CPU execution vs. Vulkan GPU output within explicit tolerance.
  - Both fault-corpus shaders trigger deterministic JSON diagnostics naming exact file, line, column, invocation `(x, y, z)`, and fault kind across repeated runs.
  - Hardware JSON benchmark receipt saved comparing GPU pass ms, CPU submit ms, shader compile latency (`µs`), and peak VRAM.

---

### Slice 2 — Lit 3D PBR Geometry, Bindless Textures, Active Diagnostic Replay & Failure Capsules (Twin Rung 2)

**Goal:** Real 3D textured meshes, zero manual descriptor sets, automatic upload/layout barriers, and full "RenderDoc for agents" blank-frame diagnosis.

- **Tracks:**
  - **2A (Geometry & Bindless Textures):** Vertex/index `Slice<T>` BDA pulls, mipmapped bindless `Tex2d` + `SamplerId`, async transfer-queue staging uploads via `FrameRing`, Reverse-Z `Depth32Float` (`1.0` clear, `GreaterEqual`), Cook-Torrance GGX / OpenPBR shading strictly typed in `Color<Linear>`.
  - **2B (Active Diagnostic Hypothesis Replay + Failure Capsules):** Implement the 4-probe replay pass (`CullMode.None`, `DepthCompare.Always`, constant-color override, wireframe/clip-space bounds) and self-contained failure capsule dumper under `target/gpu-capsules/`.
  - **2C (Broken-Draw Corpus & Compile-Fail Suite):** Intentionally broken test cases asserting verified JSON causes for `backface_culled`, `behind_camera`, `depth_rejected`, and `constant_black_or_zero_alpha`, plus compile-fail tests for `Color<Srgb>` passed to lighting and reversed `Transform<From, To>.then(...)`.
  - **2D (Twin Rung 2):** Matched Three.js `MeshStandardNodeMaterial` scene (`1920x1080`, identical camera/IBL/textures/lights) verified via all 5 gates.

---

### Slice 3 — 250,000+ GPU-Driven Indirect Instances, Async Compute & Command-Recording Shootout (Twin Rung 3)

**Goal:** Push Vulkan hardware limits with GPU-driven rendering and settle the command-recording architecture empirically with hardware numbers.

- **Tracks:**
  - **3A (Compute Simulation & Culling):** Compute physics integration + frustum/AABB culling (parity-tested against `pkg/math/geom.blood`) feeding `vkCmdDrawIndexedIndirectCount` across an `AsyncCompute` → `Graphics` timeline semaphore handoff.
  - **3B (4-Way Command-Recording Shootout):** Benchmark identical workloads at `100`, `10,000`, and `250,000` draws across:
    1. Direct native C23 recording calls.
    2. Batched Blood `@repr(C)` command tapes (planned `tape.blood` in `pkg/gpu`).
    3. Multi-threaded `std.tasks` workers with per-worker `VkCommandPool`s.
    4. GPU-driven indirect execution (`vkCmdDrawIndexedIndirectCount`).
    Lock in the measured winner(s) in `pkg/gpu/STATE.md` and `gpu-platform.md`.
  - **3C (Twin Rung 3):** Compare against Three.js `InstancedMesh` / WebGPU compute via `webgpu-probe` (`GPU_BOUND` vs. `CPU_JS_BOUND` verdict, draw calls, pass ms, CPU submit ms, peak VRAM).

---

### Slice 4 — Sub-Millisecond Live Hot-Reload, 2×2 Quad / Workgroup CPU Tracer CLI & Hardware Extensions (Twin Rung 4)

**Goal:** Peak agent/developer iteration velocity and opt-in modern Vulkan extensions behind capability checks.

- **Tracks:**
  - **4A (Live Hot-Reload):** File-watched (`pkg/watch`) incremental `BIR -> SPIR-V` re-emission and atomic PSO swap targeting `< 1 ms` warm compile with zero dropped frames; preserve previous good PSO and emit JSON diagnostic on compile error.
  - **4B (CPU Quad & Workgroup Tracer CLI):** Single-pixel `trace_pixel(x, y)` stepping a 2×2 pixel quad (for exact `dpdx`/`dpdy`/`fwidth`) and `trace_workgroup(x, y, z)` stepping barrier epochs, emitting JSON of every local binding at each source line.
  - **4C (Capability-Queried Hardware Extensions):** Expose opt-in `VK_EXT_mesh_shader` task/mesh pipelines, subgroup reductions, and `VK_KHR_ray_query` behind explicit capability queries (failing closed with `Error.CapabilityUnsupported` when absent).

---

### Slice 5 — Future Cross-Platform Expansion (Deferred Until Linux/Vulkan Clears Slices 1–4)

Add autonomous backends behind the unchanged `pkg/gpu` public contract and shared Shader SSA IR:

- `gpu.metal` — Metal 3 Objective-C (ARC) backend, untracked `MTLHeap`, `.memoryless` TBDR transient targets, MSL 3.x emitter (`metallib`).
- `gpu.d3d12` — D3D12 SM 6.6+ C23 backend, `ResourceDescriptorHeap[]`, Enhanced Barriers, HLSL scalar-layout emitter + DXC (`DXIL`).
- `gpu.webgpu` — WebGPU backend with static slotted-binding lowering from `ShaderAccessSummary` (explicit `Error.CapabilityUnsupported` on unbounded dynamic indexing) and WGSL emitter.

## 4. Verification Quick Reference

```sh
# 1. Build Stage-1 compiler after editing compiler/
blood build --dev blood.drive.main -o /tmp/blood-stage1

# 2. Pure-Blood checks, lints, and runtime scrub tests
blood check pkg/gpu/ && blood lint pkg/gpu/
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/gpu/

# 3. Validate generated SPIR-V modules
spirv-val --target-env vulkan1.3 target/shader.spv

# 4. Repo hygiene & living truth ledger
state-check pkg/gpu/STATE.md
blood-dev kaizen --strict

# 5. Twin visual & perf comparison (never run two GPU probes concurrently)
webgpu-probe http://127.0.0.1:5173/ --size 1920x1080 --warm 5 --measure 6 \
  --shot /tmp/three.png --json /tmp/three.json
pics ab /tmp/three.png /tmp/blood.png --out /tmp/ab.png
percept-check /tmp/blood.png --ref /tmp/three.png
```
