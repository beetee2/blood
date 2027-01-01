# Blood GPU Runtime & Autonomous Backend Architecture

Status: normative

This specification defines Blood's single, backend-independent GPU runtime (`pkg/gpu`), its autonomous native backend contract (starting with Linux Vulkan 1.3+ in `gpu.vulkan`), and its agent-first observability and replay architecture.

Companion normative docs:

- Compiler-integrated Blood shaders and `BIR -> SPIR-V 1.6`: [`gpu-shader-compiler.md`](gpu-shader-compiler.md)
- Vertical-slice agent execution plan and 5-gate verification: [`gpu-roadmap.md`](gpu-roadmap.md)

## 1. Core Mandate & Design Laws

- **One public API, autonomous backends:** Application and library code imports `pkg/gpu` (`caps: []`, zero FFI) and describes what to allocate, draw, or dispatch using typed, opaque bindless-first handles and declarative pass headers. Backends never leak API-specific setup (no `VkRenderPass`, `VkDescriptorSet`, `VkImageMemoryBarrier2`, `ID3D12RootSignature`, or `MTLArgumentEncoder` in user code).
- **Agent-first observability law:** *Every operation is observable, every failure is reproducible, and every optimization is measurable autonomously by an agent without a GUI debugger.* Black screens, silent NaNs, and opaque hangs are treated as bugs in the runtime diagnostics.
- **Brains in Blood, brawn in native C23 / Objective-C (measure everything):**
  - Pure Blood owns `linear` resource lifetimes, TLSF sub-allocation math, generational fence retirement (`pkg/gpu/lease.blood`), per-frame bump rings (`pkg/gpu/ring.blood`), binary PSO caching (`pkg/gpu/cache.blood`), pass scheduling, and hazard/barrier planning—all checked under `@budget(max_heap_allocs: 0)` on steady-state hot paths.
  - Thin native shims own raw platform API calls: C23 (`-std=c23 -Wall -Wextra -Wshadow -Werror`, verified under ASan/UBSan) for Vulkan (`gpu.vulkan`) and future D3D12, Objective-C (ARC) for future Metal 3, and JS/Wasm bindings for future WebGPU. There is no arbitrary LOC ratio between Blood and native code; whenever Blood and native paths compete on a hotspot, hardware benchmarks decide.
- **Zero hidden allocations or back-compat:** Pre-1.0 Blood carries no shims, legacy wrappers, or deprecated APIs. Steady-state recording, sub-allocation, fence retirement, and barrier synthesis perform zero heap allocations.

## 2. Reshaping `pkg/gpu` (Pre-1.0 Cutover)

`pkg/gpu` currently has zero in-repo consumers, so the redesign replaces its WebGPU-shaped surface directly rather than layering over it.

### Kept unchanged (or extended in place)

- `pkg/gpu/layout.blood` — checked power-of-two alignment, `RowLayout` 2D pitch math, `copy_rows`, `next_cap_pow2`, `DeviceBox`.
- `pkg/gpu/lease.blood` — exact-fence generational `LeaseTracker` (`ResourceId`, `Fence`) stamped with a monotonic tracker `epoch`.
- `pkg/gpu/ring.blood` — N-slot per-frame bump allocator (`FrameRing`) with idle-only growth and out-of-order exact-fence release.
- `pkg/gpu/cache.blood` — streaming domain-separated 128-bit BLAKE3 `CacheKey`, bounded `LruIndex`, and 48-byte `CacheHeader` envelope.
- `pkg/gpu/sim/sim.blood` — multi-service `Gpu.Sim` + `SimGpuTape` fault-injecting deterministic test layer (retargeted to the reshaped `Gpu` service contract).

### Replaced cleanly

- `pkg/gpu/handles.blood`:
  - Lift WebGPU's `BUF_MAP_WRITE` / `BUF_MAP_READ` mutual exclusivity in `BufferDesc.validate` so ReBAR (`DEVICE_LOCAL | HOST_VISIBLE`) and unified-memory zero-copy writes work natively.
  - Replace `MemoryHint` with `MemoryKind`:
    - `DeviceLocal` — fastest VRAM (or UMA private pool).
    - `HostUpload` — persistently mapped write-combined/ReBAR upload memory.
    - `HostReadback` — cached host-visible memory for timestamps, fault buffers, histograms, and PNG readback.
    - `TransientTile` — backend may place in tile/memoryless storage (e.g., Apple Silicon TBDR `.memoryless` depth/MSAA) or alias within a TLSF frame pool.
  - Add opaque `@repr(C)` `Copy` shader-visible handles (`Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`, `MutSlice<T>`) alongside `linear` host-owned resource handles (`Buffer`, `Texture`, `Sampler`, `Shader`, `Pipeline`, `ComputePipeline`, `Encoder`, `RenderPass`, `ComputePass`, `CommandBuffer`).
- `pkg/gpu/service.blood`:
  - Delete `BindGroupBuilder`, `BindGroup`, `begin_bind_group`, `bind_buffer`, `bind_texture`, `build_bind_group`, `discard_bind_group`, `destroy_bind_group`, `set_compute_bind_group`, and `set_render_bind_group`.
  - Replace with:
    - Universal `<= 128 B` inline push-constant payload per draw/dispatch.
    - Declarative `RenderPassDesc` / `ComputePassDesc` headers (attachments, `LoadOp.{Load, Clear, DontCare}`, `StoreOp.{Store, DontCare}`, optional `Depth32Float` Reverse-Z attachment, optional dynamic descriptor-pool access hint).
    - Multi-queue timeline operations (`QueueKind.{Graphics, AsyncCompute, Transfer}`) returning monotonic 64-bit `Fence` values.
    - Indirect execution (`draw_indirect`, `draw_indexed_indirect`, `draw_indexed_indirect_count`, `dispatch_indirect`) and capability-queried modern extensions (mesh shaders, subgroups, ray queries).

### Unforgeable `linear` Handle Bridge (`DriverToken`)

Blood seals construction and destructuring of `linear struct` values to their declaring package and namespace. Backend child packages (`gpu.vulkan`, and future `gpu.metal`, `gpu.d3d12`, `gpu.webgpu`) cannot forge `Buffer`, `Texture`, or `Encoder` handles directly.

`pkg/gpu` exposes a narrow `DriverToken` bridge for backend layers:

- Constructing a backend scope mints a unique `issuer: u64` via `std.sync.next_unique_id()` (high bit reserved for `Gpu.Sim` so simulation and hardware scopes never collide).
- `DriverToken` provides checked wrap/unwrap methods that pair `(issuer, raw)` inside `linear` handles and trap immediately if a handle is passed into a different `Gpu` provider scope.
- External application code only ever sees the opaque `linear` handles and cannot obtain a `DriverToken`.

## 3. Opaque Bindless-First Resource Model & Backend Lowering

Every shader receives its resources through a single `@repr(C)` `Copy` push-constant struct of at most **128 bytes** (`MAX_PUSH_BYTES = 128`), which fits the fast inline constant path on all target hardware (Vulkan guaranteed `maxPushConstantsSize`, D3D12 32-DWORD root constants, Metal `setBytes`).

Shader-visible handle types (all `@repr(C)` and `Copy`):

- `Tex2d` — opaque sampled 2D texture handle (32-bit index/ID).
- `StorageTex2d` — opaque read/write storage image handle (32-bit index/ID).
- `SamplerId` — opaque sampler handle (32-bit index/ID).
- `Slice<T>` — immutable typed GPU buffer slice (64-bit GPU virtual address + element count/metadata; compact 16-byte layout `{ addr: u64, count: u32, flags: u32 }` or 16-byte `{ addr: u64, len: u64 }` matched byte-for-byte with `pkg/abi/shader_decl.blood`).
- `MutSlice<T>` — mutable typed GPU buffer slice with identical binary layout and distinct write-access semantics in static shader reflection.

### Autonomous lowering per backend

| Backend | Handle lowering | Memory & binding strategy |
|---|---|---|
| **Vulkan 1.3+ (`gpu.vulkan`)** | `u32` slot in one global update-after-bind descriptor table (`VK_EXT_descriptor_indexing`, optional `VK_EXT_descriptor_buffer` fast path); `Slice<T>`/`MutSlice<T>` as `VK_KHR_buffer_device_address` (`PhysicalStorageBuffer64`). | **One** universal `VkPipelineLayout` across the entire device. Zero descriptor-set churn per draw. |
| **Metal 3+ (future `gpu.metal`)** | Metal 3 argument-buffer slots + 64-bit GPU buffer addresses. | Untracked `MTLHeap` sub-allocation, `MTLSharedEvent` timelines, automatic `.memoryless` tile storage for `TransientTile` attachments on TBDR GPUs. |
| **D3D12 SM 6.6+ (future `gpu.d3d12`)** | `ResourceDescriptorHeap[]` / `SamplerDescriptorHeap[]` indices + 64-bit root GPU VAs. | Placed resources inside TLSF `ID3D12Heap`s, 32-DWORD root constants, Enhanced Barriers. |
| **WebGPU / constrained mobile (future `gpu.webgpu`)** | Joint compiler + runtime reflection lowers *statically referenced* push-struct handles into conventional slotted bindings automatically. | Fails closed with `Error.CapabilityUnsupported` if a shader requires unbounded dynamic descriptor indexing that the device lacks. |

Note: Unsupported extensions (e.g., mesh shaders or ray queries on older hardware, or unbounded dynamic indexing on WebGPU) must fail closed with an explicit `Error.CapabilityUnsupported` naming the missing capability—never silently emulate with degraded performance.

## 4. Joint Compiler ↔ Runtime Automatic Synchronization

Because the compiler analyzes every shader entry point (see [`gpu-shader-compiler.md`](gpu-shader-compiler.md)), it emits a compact `ShaderAccessSummary` alongside the SPIR-V module:

- Which push-struct fields (`Tex2d`, `StorageTex2d`, `Slice<T>`, `MutSlice<T>`) are read, written, or accessed atomically.
- Which pipeline stages perform each access (`Vertex`, `Fragment`, `Compute`, `Task`, `Mesh`).
- Whether the shader uses unbounded dynamic descriptor indexing (requiring an explicit pool-access hint on the enclosing pass header).

The Blood runtime hazard tracker consumes `ShaderAccessSummary` plus the declarative pass header (`LoadOp`/`StoreOp`/attachments) and maintains per-resource `(last_queue, last_stage_mask, last_access_mask, image_layout)` state:

- Synthesizes minimal batched `VK_KHR_synchronization2` barriers (`VkMemoryBarrier2`, `VkBufferMemoryBarrier2`, `VkImageMemoryBarrier2`) before passes and between dependent compute/graphics/transfer steps.
- Uses `VK_KHR_dynamic_rendering` (`vkCmdBeginRendering` / `vkCmdEndRendering`) with zero `VkRenderPass` or `VkFramebuffer` objects.
- Eliminates redundant transitions inside a pass and tracks `QueueKind.{Graphics, AsyncCompute, Transfer}` ownership transfers through monotonic 64-bit `Fence` values (`VK_KHR_timeline_semaphore`).
- All barrier-solver scratch buffers are pre-allocated and cleared/reused per frame so steady-state solving runs under `@budget(max_heap_allocs: 0)`.

## 5. Command Recording & Submission Shootout Architecture

No single command-recording pattern is assumed fastest across all draw counts and hardware. Slice 3 empirically benchmarked all four recording paths on discrete Vulkan 1.3 hardware (**NVIDIA GeForce RTX 3080**, `1920x1080` Reverse-Z `Depth32Float`, unit octahedra, identical `vs_instance`/`fs_instance`, pixel-for-pixel verified at `100` draws with `0 B` diff and `0` validation errors):

| Draw Count | Path 1: Direct C23 (`draw_indexed`) CPU / GPU | Path 2: Dense Blood `CommandTape` CPU / GPU | Path 3: 8-Worker MT `VkCommandPool`s CPU / GPU | Path 4a: GPU Indirect (`N` draws) CPU / GPU | Path 4b: GPU Cull + Compact (`drawCount=1`) CPU / GPU | Empirical Winner |
|---:|---:|---:|---:|---:|---:|---|
| **`100`** | `0.031` / `0.019 ms` | **`0.025` / `0.018 ms`** | `0.131` / `0.049 ms` | `0.038` / `0.022 ms` | `0.045` / `0.023 ms` | **Path 2 (`CommandTape`)** — 24% lower CPU than Direct C23; amortizes FFI & mutex with zero thread overhead. |
| **`10,000`** | `0.351` / `0.476 ms` | `0.274` / `0.476 ms` | `0.175` / `0.510 ms` | **`0.030` / `0.109 ms`** | **`0.077` / `0.046 ms`** | **Path 4 (`IndirectCount`)** — 11.7× faster CPU & 4.4× faster GPU than Direct (Path 3 wins CPU-only passes by 2.0× over Direct / 1.57× over Tape). |
| **`250,000`** | `8.449` / `11.684 ms` | `6.700` / `11.875 ms` | `1.320` / `11.777 ms` | **`0.085` / `2.236 ms`** | **`0.051` / `0.258 ms`** | **Path 4 (`IndirectCount`)** — 99× faster CPU (Path 4a) and 166× faster CPU / 45× faster GPU when frustum-culled + compacted (Path 4b, `93,660` visible). |

### Locked-in workload-threshold dispatch policy

1. **Default CPU-driven passes (`< ~4,000` draws):** Use **Path 2 (Dense Blood `@repr(C)` `CommandTape` + single-FFI `Control.replay_render_tape`)**. It runs strictly under `@budget(max_heap_allocs: 0)` and beats per-draw Direct C23 by ~24–28% across every tier by collapsing `N` FFI/mutex crossings into one tight replay loop.
2. **Large non-indirect CPU-driven passes (`>= ~4,000` discrete draws that cannot be GPU-generated):** Use **Path 3 (`Control.submit_mt_draws_depth` with per-worker `VkCommandPool` secondary CBs)**. Thread + pool setup (~`0.11 ms`) amortizes past ~4k draws and yields `1.57×–5.1×` CPU speedup over single-threaded recording (`6.4×` over Direct C23 at `250k`).
3. **High-count instanced/culled workloads (`>= ~1,000` objects or any frustum/LOD-culled scene):** Use **Path 4 (`AsyncCompute` cull/compaction -> `VK_KHR_timeline_semaphore` -> `vkCmdDrawIndexedIndirectCount`)**. Constant `O(1)` CPU cost (`0.03–0.08 ms`) and dramatic GPU front-end savings (`2.24 ms` for 250k discrete indirect draws; `0.258 ms` when compacted into 1 instanced indirect draw).

## 6. Raw Linux Vulkan 1.3+ Backend (`gpu.vulkan`)

`gpu.vulkan` is a dedicated FFI child package following the `pkg/blas/cblas/package.blood` pattern (keeping `pkg/gpu` pure Blood with `caps: []` and zero FFI).

### Target layout

```text
pkg/gpu/
  AGENTS.md                  # package-local agent entrypoint (live)
  STATE.md                   # living truth ledger <= 80 lines (live)
  README.md                  # package overview (live)
  package.blood              # pure Blood, caps: [] (live)
  layout.blood               # kept
  lease.blood                # kept
  ring.blood                 # kept
  cache.blood                # kept
  handles.blood              # reshaped (Slice 1A)
  service.blood              # reshaped (Slice 1A)
  driver_token.blood         # unforgeable linear bridge (Slice 1A)
  spaces.blood               # phantom coordinate/color types (Slice 1A)
  tlsf.blood                 # pure-Blood TLSF sub-allocator (Slice 1A)
  hazard.blood               # sync2 barrier & layout planner (Slice 1A)
  tape.blood                 # dense @repr(C) command tape (Slice 1A/3)
  diagnostic.blood           # fault decoder, replay & capsule schema (Slice 1D/2)
  sim/                       # retargeted Gpu.Sim + SimGpuTape
  vulkan/
    package.blood            # name: "gpu.vulkan", ffi: linux Link (Slice 1C)
    README.md
    vk_linux.c               # thin C23 VK_NO_PROTOTYPES dispatch shim
    vk_linux.h               # @repr(C) ABI matching Blood descriptors
    vulkan.blood             # Blood layer Gpu.Vulkan over DriverToken + TLSF + hazard
    vulkan_tests.blood       # live RTX/discrete + llvmpipe + validation tests
```

### Key C23 & Vulkan 1.3 rules

- **Lazy loader (no link-time `-lvulkan` requirement):** Follow `pkg/ui/android/host/vulkan_android.c` — define `VK_NO_PROTOTYPES`, load `libvulkan.so.1` via `dlopen`, and resolve instance/device function pointers via `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr`. Headless hosts without Vulkan fail cleanly with `Error.NoDevice`.
- **Required Vulkan 1.3 baseline features:** `bufferDeviceAddress`, `descriptorIndexing` (update-after-bind, runtime descriptor array, partially bound, nonuniform indexing), `scalarBlockLayout`, `dynamicRendering`, `synchronization2`, `timelineSemaphore`, `shaderInt64` (for 64-bit BDA arithmetic), and `drawIndirectCount` (optional queryable: `VK_EXT_descriptor_buffer`, `VK_EXT_mesh_shader`, `VK_KHR_ray_query`, subgroup operations).
- **Memory slabs:** Pure-Blood TLSF sub-allocator (`tlsf.blood`) partitions large `VkDeviceMemory` allocations (created with `VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT`), prefers ReBAR (`DEVICE_LOCAL | HOST_VISIBLE`) for hot upload buffers when available, and falls back to `FrameRing` staging + async transfer queue copies.
- **Coordinate law & presentation:** Supports headless offscreen render + `HostReadback` PNG capture (via `pkg/image/README.md`) plus `VK_KHR_wayland_surface` and `VK_KHR_xcb_surface`. The backend automatically applies a negative-height Vulkan viewport flip so NDC `+Y` is always up and Reverse-Z `[1.0 -> 0.0]` depth matches the engine coordinate law across all future backends.
- **Validation & sanitizers:** C23 compiles with `-std=c23 -Wall -Wextra -Wshadow -Werror` and is tested under ASan/UBSan. Dev/test runs enable `VK_LAYER_KHRONOS_validation` (including synchronization validation) configured to fail immediately on any error or warning.

## 7. "RenderDoc for Agents" — Observability, Replay & Failure Capsules

This subsystem is a core deliverable, not an afterthought. Every diagnostic distinguishes **observed hardware facts** from **verified root causes** (never guess blindly).

### 7.1 Deterministic GPU fault buffer (dev/test builds)

When fault instrumentation is enabled (default in dev/test builds), the runtime binds one host-readback BDA fault buffer. Faulting shader invocations pack a monotonic 64-bit key `(draw_id, stage, z, y, x)` and execute:

1. `atomicAdd` on `total_faults` (exact count of all faults in the submission).
2. `atomicMin` on `winning_key` (selects a reproducible primary fault regardless of warp scheduling order).
3. Record `{ shader_id, site_id, stage, invocation_xyz, fault_kind, operand_bits }` into a 16-slot per-site ring table.

Caveat documented honestly in diagnostics: GPU invocations execute in unspecified parallel order, so the 16-slot secondary ring may vary between runs, while `winning_key` guarantees deterministic primary fault selection across runs for the same inputs.

After `wait_fence`, the Blood fault decoder maps `(shader_id, site_id)` using the compiler's fault-site table to structured JSON with exact source file, line, column, stage, invocation coordinate, fault kind (`NaN`, `Inf`, `DivByZero`, `NormalizeZero`, `NegPow`, `NegSqrt`, `SliceOob`), and raw operand bit patterns.

### 7.2 Hardware census & active diagnostic hypothesis replay

In inspection/test mode, each pass records:

- `VK_QUERY_TYPE_TIMESTAMP` start/end ticks (converted to nanoseconds via `timestampPeriod`).
- `VK_QUERY_TYPE_PIPELINE_STATISTICS` (input assembly vertices/primitives, vertex invocations, clipping invocations/primitives, fragment invocations, compute invocations).
- Compact output target census (min/max luminance, zero-alpha coverage, non-zero pixel count, `NaN`/`Inf` pixel count).

Pipeline statistics alone cannot prove *why* surviving primitives vanished (e.g., backface cull vs. zero-area vs. offscreen). Whenever an expected render yields zero visible samples or unexpected blank output, **Active Diagnostic Hypothesis Replay** automatically re-runs the failing draw selectively (zero cost on healthy frames):

1. Re-run with `CullMode.None` -> delta from `0` to `>0` visible samples proves **backface winding mismatch**.
2. Re-run with `DepthCompare.Always` (depth write off) -> proves **depth-test / Reverse-Z rejection**.
3. Re-run with a constant-color fragment override -> proves **shading produced black / zero-alpha / NaN** rather than rasterization kill.
4. Capture min/max clip-space `(x, y, z, w)` and wireframe pass -> proves **frustum clipping or behind-camera (`w <= 0`)**.

Example structured diagnostic emitted on failure:

```json
{
  "schema_version": 1,
  "frame": 42,
  "pass": "geometry",
  "draw": 17,
  "shader": "terrain.blood",
  "observed_facts": {
    "vertices": 36000,
    "input_primitives": 12000,
    "clipping_primitives": 12000,
    "fragment_invocations": 0,
    "visible_samples": 0,
    "fault_count": 0
  },
  "replay_probes": {
    "cull_none_visible_samples": 48200,
    "depth_always_visible_samples": 0,
    "solid_color_visible_samples": 0
  },
  "verified_cause": "backface_culled",
  "replay_capsule": "target/gpu-capsules/frame-0042-draw-0017/"
}
```

### 7.3 Self-contained failure capsules

Every failing automated rendering test writes a self-contained replay capsule directory so a fresh agent with zero prior conversation history can reproduce and diagnose the failure standalone:

```text
target/gpu-capsules/<test>-frame-<N>-draw-<M>/
  manifest.json        # schema_version: 1, device caps, flags, timings, verdict
  diagnostic.json      # observed_facts, replay_probes, verified_cause, fault records
  barriers.json        # synthesized sync2 barriers and queue timeline events
  commands.bin         # recorded command tape / pass stream
  pipeline.json        # push layout, cull/depth/blend state, attachment formats
  shaders/             # Blood shader source(s), SPIR-V binaries, fault-site tables
  buffers/             # snapshotted push data and referenced GPU slice payloads
  expected.png         # independent reference image (when available)
  actual.png           # rendered frame output
  diff.png             # pixel/OKLab diff image
```

Capsule dumps stay strictly in ignored `target/` or temp test directories and are never committed to Git.
