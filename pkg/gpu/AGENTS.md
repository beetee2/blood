# pkg/gpu — unified GPU runtime & autonomous backend contract

**Start here:** read [`STATE.md`](STATE.md) first for the active slice, open defects, unverified hypotheses, budgets, and unchecked `[ ]` cutline items.

## Architecture & Plan

- **Runtime, bindless-first ABI, Vulkan 1.3 & agent observability:** [`../../docs/design/gpu-platform.md`](../../docs/design/gpu-platform.md)
- **Compiler-integrated Blood shaders, space/color types, `@grad` & `BIR -> SPIR-V 1.6`:** [`../../docs/design/gpu-shader-compiler.md`](../../docs/design/gpu-shader-compiler.md)
- **Vertical-slice implementation plan & 5-gate verification:** [`../../docs/design/gpu-roadmap.md`](../../docs/design/gpu-roadmap.md)

## Inner Loop & Verification

```sh
# Pure-Blood checks, lints, and runtime scrub tests
blood test pkg/gpu/
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/gpu/
blood check pkg/gpu/ && blood lint pkg/gpu/

# Rebuild Stage-1 compiler after touching compiler/
blood build --dev blood.drive.main -o /tmp/blood-dev

# Validate emitted SPIR-V 1.6 modules for Vulkan 1.3
spirv-val --target-env vulkan1.3 target/shader.spv

# Living truth ledger & repo hygiene gates
state-check pkg/gpu/STATE.md
./tools/kaizen-check
```

For visual slices, compare Blood+Vulkan output against the matched Three.js (`three/webgpu` + TSL) twin using `webgpu-probe`, `pics ab`, and `percept-check --ref` (never run two GPU probes concurrently).

## Key Files Today

- `pkg/gpu/package.blood` — pure Blood (`caps: []`, zero FFI; keep all C23/native bindings in child packages such as `gpu.vulkan`, following `pkg/blas/cblas/package.blood`).
- `pkg/gpu/layout.blood`, `pkg/gpu/lease.blood`, `pkg/gpu/ring.blood`, `pkg/gpu/cache.blood` — zero-alloc alignment, exact-fence generational lease tracking, N-slot frame ring, and 128-bit BLAKE3 cache primitives.
- `pkg/gpu/handles.blood`, `pkg/gpu/service.blood`, `pkg/gpu/driver_token.blood` — bindless-first handles (`Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`, `MutSlice<T>`), declarative passes, timeline fences, and unforgeable `linear` `DriverToken` bridge.
- `pkg/gpu/shader.blood`, `pkg/gpu/spaces.blood` — canonical GPU shader intrinsics (CPU + SPIR-V 1.6) and zero-cost `@repr(transparent)` phantom coordinate-space & color-encoding algebra.
- `pkg/gpu/tlsf.blood`, `pkg/gpu/hazard.blood`, `pkg/gpu/tape.blood`, `pkg/gpu/diagnostic.blood`, `pkg/gpu/capsule.blood` — zero-alloc TLSF sub-allocator, `synchronization2` hazard/barrier planner, dense command tape, fault decoder, and self-contained failure capsules.
- `pkg/gpu/sim/sim.blood` — deterministic fault-injecting `Gpu.Sim` + `SimGpuTape` multi-service layer.
- `pkg/gpu/gpu_tests.blood`, `pkg/gpu/sim_tests.blood` — unit, fuzz, and simulation tests.

## Non-Negotiable Traps & Rules

- **Handle sealing:** `linear struct` handles are sealed to `namespace gpu`. Backends wrap/unwrap `(issuer, raw)` exclusively through `DriverToken` (never expose `DriverToken` to app code).
- **128-byte push ceiling:** Shaders accept zero or one `@repr(C)` `Copy` push-constant struct (`<= 128 B`) holding opaque `Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`, and `MutSlice<T>` descriptors—no ambient globals or `BindGroup`s.
- **Zero steady-state heap allocations:** Allocation math, fence retirement, hazard/barrier solving, and command recording carry `@budget(max_heap_allocs: 0)`.
- **Lazy Vulkan loading:** Use `#define VK_NO_PROTOTYPES` and lazy `dlopen("libvulkan.so.1")` (matching `pkg/ui/android/host/vulkan_android.c`). Compile C23 with `-std=c23 -Wall -Wextra -Wshadow -Werror` and validate under ASan/UBSan + `VK_LAYER_KHRONOS_validation`.
- **Deterministic fault reporting:** Dev-mode shader traps select the primary fault via `atomicMin` on `(draw_id, stage, z, y, x)` (plus `atomicAdd` total count) so parallel warp races still yield reproducible primary diagnostics.
- **Repo hygiene:** Mark exports `pub` and hidden items `priv`. Register every new compiler file in `compiler/package.blood`. Add a package row in `pkg/README.md` for every new child `package.blood`. Respect `tools/folder-shape-ratchet.tsv` (fold 3+ `prefix_*.blood` files into a plain subfolder). Never write `unsafe` in `.blood`.
