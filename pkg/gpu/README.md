# gpu

Pure Blood GPU runtime and simulation tools for applications and UI rendering. The core
package depends only on `std`, with no native bindings or ambient capabilities.
`budget_tests.blood` checks that layout, lease, ring, cache and descriptor operations
allocate no heap memory after initialization.

`Gpu.Sim` records commands and allocates backing byte vectors for testing. It checks draw
ranges and vertex buffer bindings but does not rasterize attachments or inspect index data.
Each provider scope gets a fresh issuer ID. Consuming another scope’s handle traps.

Application code interacts exclusively with `service Gpu` via `linear` host resource handles,
opaque `@repr(C)` bindless shader handles (`Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`,
`MutSlice<T>`), inline `<= 128 B` push constants, and declarative pass headers (`RenderPassDesc`,
`ComputePassDesc`). Native backends such as `gpu.vulkan` live in child packages
and use `DriverToken` to wrap and unwrap sealed `linear` handles.

## Modules

| File | Responsibility |
| --- | --- |
| `layout.blood` | Checked power-of-two alignment, `RowLayout` 2D texture pitch math, `copy_rows`, `next_cap_pow2`, and `DeviceBox` clipped device-pixel boxes. |
| `lease.blood` | Exact-fence, generational `LeaseTracker` (`ResourceId`, `Fence`) stamped with a caller-supplied tracker `epoch`, separating slot reuse from deferred release under out-of-order completion. |
| `ring.blood` | `FrameRing`: N-slot per-frame bump allocator tracking unique busy fences and idle-only growth, decoupled from GPU buffer pointers. |
| `cache.blood` | `CacheKey` (streaming domain-separated 128-bit BLAKE3), bounded `LruIndex` with optional byte budget, and 48-byte `CacheHeader` binary-cache envelope. |
| `handles.blood` | Sealed `linear` handles (`Buffer`, `Texture`, `Sampler`, `Shader`, `Pipeline`, `ComputePipeline`, `Encoder`, `ComputePass`, `RenderPass`, `CommandBuffer`), bindless shader handles (`Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`, `MutSlice<T>`), `MemoryKind`, `QueueKind`, `DeviceCaps`, `PassStats`, and `Error`. |
| `driver_token.blood` | Unforgeable `DriverToken` bridge for external GPU backend packages to wrap, borrow, and owner-checked unwrap `linear` handles and epoch-stamped `Fence` tokens. |
| `service.blood` | Capability-safe, bindless-first `service Gpu` contract with multi-queue encoders, inline push constants, indirect draws/dispatches, and timeline fences. |
| `shader.blood` | Canonical GPU shader intrinsics (GLSL.std.450 math, guarded BDA `Slice<T>`/`MutSlice<T>` loads/stores/atomics, typed bindless `tex_sample`/`storage_*`, 2×2 quad derivatives, workgroup barriers/shared memory, subgroups, `SPV_EXT_mesh_shader`, and `SPV_KHR_ray_query`) with honest CPU fallbacks. |
| `spaces.blood` | Zero-cost `@repr(transparent)` phantom-typed coordinate spaces (`Model`, `World`, `View`, `Clip`, `Ndc`, `Uv`), right-handed Reverse-Z transforms, `NormalTransform`, and `Color<Linear>` / `Color<Srgb>` / `PremulColor<Linear>` IEC 61966-2-1 color algebra. |
| `tlsf.blood` | Preallocated Two-Level Segregated Fit (`TlsfPool`) GPU slab sub-allocator with arbitrary power-of-two alignment, immediate neighbor coalescing, and double-free rejection. |
| `hazard.blood` | Preallocated `VK_KHR_synchronization2` `HazardTracker` emitting minimal RAW/WAR/WAW barriers, image layout transitions, RAR elision, and cross-queue handoffs. |
| `tape.blood` | Dense `@repr(C)` pre-allocated `CommandTape` packet encoder for zero-alloc batched FFI draw replay. |
| `diagnostic.blood` | Deterministic `@repr(C)` `FaultRecord` / `FaultBufferHeader` (`atomicMin` 64-bit `winning_key`), `FaultTable` decoder, and `schema_version: 1` JSON emitters for faults, `PassStats`, and `ReplayDiagnostic`. |
| `capsule.blood` | Self-contained failure-capsule directory writer (`target/gpu-capsules/<test>-frame-<N>-draw-<M>/`) bundling manifests, diagnostics, barriers, SPIR-V, snapshots, and PNG diffs. |
| `sim/sim.blood` (with `sim/{ops,state}.blood`) | Sealed multi-service `Gpu.Sim` layer (`provide { Gpu.Sim }` supplies both `Gpu` and `SimGpuTape`) with automatic `SIM_ISSUER_TAG`-tagged issuer IDs, synthetic BDA addresses and bindless slots, fault injection, deferred fences, device loss, and canonical `SimOp` tracing. |

## Conventions

- All alignment arguments must be non-zero powers of two (`WEBGPU_ROW_ALIGN = 256`,
  `WEBGPU_COPY_ALIGN = 4`). Invalid alignments, overflows, and non-finite coordinates fail closed
  with `.None` / `false` rather than wrapping or trapping.
- Coordinate convention is right-handed (`+X` right, `+Y` up, `-Z` forward) with Reverse-Z
  `[1.0 -> 0.0]` clip depth (`near -> 1.0`, `far -> 0.0`).
- `BUF_MAP_WRITE` and `BUF_MAP_READ` combine freely with `BUF_STORAGE`, `BUF_VERTEX`, `BUF_INDEX`,
  `BUF_UNIFORM`, `BUF_INDIRECT`, and `BUF_DEVICE_ADDR` for ReBAR / UMA zero-copy paths.
- Pass a fresh monotonic `epoch` whenever creating a new `LeaseTracker` so delayed callbacks from
  a prior incarnation sharing `device_gen` cannot retire or release new leases.
- `LeaseTracker` and `FrameRing` never assume GPU completions arrive in submission order; callers
  match exact `(epoch, device_gen, serial)` `Fence` values.
