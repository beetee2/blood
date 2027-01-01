# Compiler-Integrated Blood Shaders & BIR-to-SPIR-V Specification

Status: normative

This specification defines Blood's single-grammar, compiler-integrated GPU shader model (`@vertex`, `@fragment`, `@compute`), its compile-time coordinate-space and color-encoding safety types, analytical forward-mode auto-differentiation, `BIR -> SPIR-V 1.6` lowering, deterministic fault instrumentation, and CPU reference execution.

Companion normative docs:

- Unified GPU runtime, Vulkan 1.3 backend, and agent observability: [`gpu-platform.md`](gpu-platform.md)
- Vertical-slice agent execution plan and 5-gate verification: [`gpu-roadmap.md`](gpu-roadmap.md)

## 1. Why Day-1 Compiler Integration Works (Bootstrap Isolation)

The stock seed in `.github/release/seed.json` predates the shader attributes. First run `tools/stage-bootstrap-ws.sh /tmp/blood-bootstrap` from the repository with a fresh destination. The script copies the compiler and its dependencies from `tools/bootstrap-members.txt`, including `pkg/lz4`. Build `blood.drive.main` there using the pinned seed and its standard store. Use that compiler to build a matching standard store and work on the full checkout, including the GPU benchmarks. Use a fresh workspace store for `load --stage-only .`. With an existing published workspace, use `blood check` in its place. See the [port measurements](upstream-port.md) for both games.

```sh
# ROOT, SEED and OUT are absolute paths. SEED contains blood and std-store.
export BLOOD_CACHE_DIR="$(mktemp -d /tmp/blood-cache.XXXXXXXX)"
cd /tmp/blood-bootstrap
BLOOD_TOOLCHAIN=local BLOOD_STD_STORE="$SEED/std-store" "$SEED/blood" build blood.drive.main -o "$OUT/blood"
cd "$ROOT"
export BLOOD_TOOLCHAIN=local
BLOOD_STD_STORE=0 "$OUT/blood" build --std-store "$OUT/std-store"
export BLOOD_STD_STORE="$OUT/std-store"
"$OUT/blood" load --stage-only .
"$OUT/blood" build shader_game.main -o "$OUT/shader-game"
"$OUT/blood" build vice_city_host.main -o "$OUT/vice-city"
```

### Shader compilation and reload

Use `blood build --emit spirv ENTRY -o OUT.spv` for a one-shot build. Add `--dev` for fault instrumentation. Both this path and `blood spirv-server --stdio` use the upstream K2 build and closed-program linker. The server accepts one JSON object per line with `cmd` set to `ping`, `compile`, or `quit`. A compile request specifies `cwd`, `entry`, `out`, and `dev`. Relative outputs resolve against the request directory. The optional Unix socket mode (`--socket PATH`) creates a private socket and refuses to replace an existing path.

An unchanged workspace can reuse the last successful module. A cache hit verifies the bytes at the requested path and repairs mismatches, including access and fault metadata. Measure source edits separately from these hits. On a hit, `bir_spv_us` describes the original compile. Scalar rotations and wrapping shifts reduce the shift count modulo the integer width, and unsupported binary operations fail emission.

### Design constraints

- Implementing `@vertex`, `@fragment`, and `@compute(X, Y, Z)` and the `BIR -> SPIR-V 1.6` emitter directly inside `compiler/` (written in seed-compatible Blood) lets Stage-1 compile GPU shaders across `pkg/gpu`, showcase apps, benchmarks, and tests on Day 1—zero duplicate lexer, parser, generic monomorphizer, or borrow/type checker.
- Shaders use **100% canonical Blood syntax**. When agents author 100% of both host and shader code, a bespoke `.bsh` dialect creates cross-language hallucination drift, whereas canonical Blood lets agents pass type checking on the first try and share pure math functions verbatim between CPU and GPU.
- **Modularity requirement:** Keep the typed Shader SSA optimizer and binary SPIR-V encoder cleanly factored as a reusable internal stage so live hot-reload tooling (via `pkg/watch`) can re-emit validated SPIR-V in under 1 ms without running a full native host link.
- Relationship to `pkg/shader/README.md`: Existing `pkg/shader` remains the pure-Blood WGSL-subset interpreter/MSL emitter for `pkg/ui`/web shader cards until cross-platform backends converge onto the shared Shader SSA IR in later slices.

## 2. Canonical Shader Surface & Legal GPU Subset

### 2.1 Entry-point attributes & bindings

- `@compute(X, Y, Z)` — compute kernel with compile-time constant workgroup dimensions `X, Y, Z >= 1`.
- `@vertex` — vertex shader returning a typed output struct containing `@builtin(clip_pos)` (`simd<f32, 4>` or `Point<Clip>`) and optional `@location(N)` interpolants.
- `@fragment` — fragment shader taking the matching `@location(N)` interpolants (and optional `@builtin(frag_coord)`) and returning `Color<Linear>` / `PremulColor<Linear>` (or a multiple-render-target struct of `@location(N)` outputs).
- **Zero ambient resource globals:** Every shader entry point receives its resources explicitly through zero or one `@repr(C)` `Copy` push-constant struct parameter (`<= 128 B`), matching host layout byte-for-byte via `compiler/codegen/layout.blood` and `pkg/abi/shader_decl.blood`.
- Built-in inputs use typed attribute annotations (`@builtin(global_id)`, `@builtin(local_id)`, `@builtin(workgroup_id)`, `@builtin(vertex_id)`, `@builtin(instance_id)`, `@builtin(frag_coord)`).

### 2.2 Enforced GPU subset (checked over `compiler/cfg/` and `compiler/bir/`)

Every function transitively reachable from a `@vertex`, `@fragment`, or `@compute` entry point must satisfy:

| Category | Allowed | Hard-rejected (with GPU diagnostic naming the fix) |
|---|---|---|
| **Types** | `bool`, `i32`, `u32`, `i64`, `u64`, `f16`, `f32`, `simd<T, N>`, fixed arrays `[T; N]`, `@repr(C)` / `@repr(transparent)` `Copy` structs, fieldless `@repr(u32)` / `@repr(i32)` enums, `pkg/gpu` opaque handles/slices (`Tex2d`, `StorageTex2d`, `SamplerId`, `Slice<T>`, `MutSlice<T>`). | `str`, `Vec`, `Box`, `Map`, `Set`, heap-owning enums, `linear` handles inside shaders, `dyn` trait objects, function pointers, unsized host slices (`[T]`). |
| **Effects & allocation** | Pure computation, GPU intrinsics (sampling, atomics, barriers, derivatives). Implicit `@budget(max_heap_allocs: 0)` applies automatically. | `needs { std.sys.* }`, `std.os.Libc`, heap allocations, `fails` error unwinding, `defer` unwind handlers. |
| **Control flow** | `if`/`else`, `match`, `for`/`while`/`loop` with structured exits (`break`/`continue`/`return`) lowering cleanly to `OpSelectionMerge` / `OpLoopMerge`. | Direct or mutual recursion, irreducible gotos, escaping closures stored in locals/fields. |
| **Arithmetic** | Explicit checked/wrapping modes; vector lane ops on `simd<T, N>`; explicit math methods (no struct operator overloading). | Silent truncation or implicit matrix multiplication order on raw matrices. |

Note: Blood intentionally forbids arithmetic operator overloading on user structs. For shader readability and bug elimination, that is a feature when paired with Section 3's phantom-typed space/color APIs.

## 3. Compile-Time Coordinate-Space & Color-Encoding Type System

Raw matrices such as `Mat4.mul_vec4` in `pkg/math/mat.blood` accept any `Vec4` in any multiplication order, allowing agents to silently flip `Model -> World -> View -> Clip` or transform a normal with a non-orthogonal matrix.

`pkg/gpu` defines zero-cost `@repr(transparent)` phantom-typed wrappers (shared verbatim on CPU and GPU, erasing to raw `f32` / `simd<f32, 4>` / 4x4 matrices in SPIR-V with zero extra instructions):

- **Coordinate space marker structs:** `Model`, `World`, `View`, `Clip`, `Ndc`, `Uv` (plus any user-defined zero-sized marker struct).
- **Geometric values:**
  - `Point<S>` — affine position (`w = 1`, affected by translation).
  - `Direction<S>` — free vector (`w = 0`, ignores translation).
  - `UnitDir<S>` — normalized direction constructor-gated by safe normalize.
  - `Normal<S>` — surface covector (cannot be mapped by a general `Transform<A, B>`; requires `NormalTransform<A, B>` derived from inverse-transpose).
- **Typed transforms:**
  - `Transform<From, To>` composes strictly left-to-right via `ab.then(bc) -> Transform<A, C>` (`world_to_view.then(view_to_clip)` compiles; `view_to_clip.then(world_to_view)` fails typechecking).
  - `xf.map_point(p: Point<From>) -> Point<To>`
  - `xf.map_dir(d: Direction<From>) -> Direction<To>`
  - `nxf.map_normal(n: Normal<From>) -> Normal<To>`
- **Color & alpha types:**
  - `Color<Linear>` (straight linear RGB/RGBA)
  - `Color<Srgb>` (gamma-encoded sRGB)
  - `PremulColor<Linear>` (premultiplied linear RGBA)
  - Lighting, BRDF, and blending functions accept only `Linear` values; `Color<Srgb>` requires explicit `.to_linear()`, and final swapchain/encoding steps require explicit `.to_srgb()`.
- **Locked engine coordinate convention:** Right-handed (`+X` right, `+Y` up, `-Z` forward), Reverse-Z `[1.0 -> 0.0]` `Depth32Float` depth range. `gpu.vulkan` handles the negative-height viewport Y-flip transparently so shaders never sprinkle `-y` hacks.

## 4. Analytical Forward-Mode Auto-Differentiation (`@grad` / `@jacobian`)

A forward-mode dual-number transformation pass operates directly on the typed Shader SSA IR for pure scalar and vector shader functions:

- `@grad(fn_sym)` / `gpu.grad` transforms `fn(x: vec3) -> f32` into a function returning `(value, gradient)` (e.g., exact analytical normals from any procedural SDF `fn sdf(p: Point<World>) -> f32`).
- `@jacobian(fn_sym)` computes partial derivatives for 2D/3D procedural surfaces, tangents, curvature, and analytical ray-differential texture filter footprints.
- Compiles down to straight-line FMA instructions in SPIR-V—eliminating 4-tap finite-difference epsilon tuning and 2×2 quad-derivative stair-stepping artifacts.
- Rejects side-effecting calls (writes, atomics, barriers) and loops with non-differentiable integer state transitions cleanly with a compiler diagnostic naming the offending expression.

## 5. BIR → Typed Shader SSA → Binary SPIR-V 1.6 Pipeline

### Target environment & capabilities

- **SPIR-V 1.6** targeting **Vulkan 1.3** (`spirv-val --target-env vulkan1.3`).
- Core capabilities: `Shader`, `PhysicalStorageBufferAddresses`, `RuntimeDescriptorArray`, `ShaderNonUniform`, `Int64`, `Float16` (when used), `ImageQuery`, `DrawParameters` (when `@builtin(vertex_id)` / `@builtin(instance_id)` used).
- Memory model: `OpMemoryModel PhysicalStorageBuffer64 Vulkan`.
- Execution modes: `OriginUpperLeft` for fragment shaders; explicit `LocalSize` for compute shaders.

### Exact layout agreement (zero offset drift)

- All host↔shader `@repr(C)` structs use **scalar block layout** (`VK_EXT_scalar_block_layout`, core in Vulkan 1.2+), matching Blood's layout computation in `compiler/codegen/layout.blood` and `pkg/abi/shader_decl.blood` byte-for-byte.
- Push-constant struct size is statically asserted `<= 128` bytes at compile time; exceeding 128 bytes is a compile error instructing the author to move bulk parameters into a `Slice<T>` buffer.
- `Offset`, `ArrayStride`, and `MatrixStride` decorations are emitted directly from the compiler's canonical layout table, never recomputed heuristically.

### Companion compile-time outputs per entry point

1. **Binary SPIR-V `[u32]` word array** + deterministic 128-bit BLAKE3 `CacheKey` (`pkg/gpu/cache.blood`).
2. **Static `ShaderAccessSummary`** (push-struct field index, handle kind, read/write/atomic flags, shader stage mask, dynamic-pool flag).
3. **`OpLine` debug annotations + compact fault-site table** (`site_id -> { file, line, col, op_kind }`).

### Dev-mode deterministic fault instrumentation pass

Optional lowering pass (enabled by default in dev/test builds, stripped cleanly in release builds) that instruments:

- Floating-point division, `sqrt`, `inverseSqrt`, `pow`, `log`, `normalize`, and final fragment color writes for `NaN` / `Inf` (and zero-length `normalize(0)`).
- `Slice<T>.get(i)` and `MutSlice<T>.set(i, v)` for `i >= slice.count` out-of-bounds access.
- On trap: packs `(draw_id, stage, z, y, x)` into a `u64` key, increments `total_faults` via `OpAtomicIAdd`, competes via `OpAtomicUMin` on `winning_key`, and records payload + raw operand bits into the mapped fault buffer (see Section 7.1 of [`gpu-platform.md`](gpu-platform.md)).

### Compiler module layout (planned)

```text
compiler/
  spirv/
    ssa.blood          # typed Shader SSA IR, structured CFG, validation
    autodiff.blood     # forward-mode dual-number @grad / @jacobian pass
    fault_inst.blood   # optional dev-mode NaN / Inf / Slice OOB instrumentation
    reflect.blood      # static ShaderAccessSummary + push-layout verification
    encode.blood       # pure-Blood binary SPIR-V 1.6 word emitter
    lower_bir.blood    # BIR -> Shader SSA lowering + GPU subset legality gate
    spirv_tests.blood  # unit tests piped through spirv-val --target-env vulkan1.3
```

Note: Every new file under `compiler/` must be registered in its batch inside `compiler/package.blood` in load order. To respect `tools/folder-shape-ratchet.tsv`, avoid placing 3+ loose `prefix_*.blood` files in any existing directory.

## 6. CPU Reference Execution & Quad / Workgroup Tracer

Because shaders are real Blood functions:

- **Direct CPU testing & fuzzing:** Call shader functions directly inside `blood test`, `blood test --fuzz`, and `blood test --trace` (producing deterministic `bt1_` replay tokens) with zero separate interpreter that can silently drift from the language semantics.
- **2×2 quad fragment tracing (`trace_pixel(x, y)`):** Fragment shaders using screen-space derivatives (`dpdx`, `dpdy`, `fwidth`) step all 4 lanes of the enclosing 2×2 pixel quad simultaneously so finite-difference derivative behavior matches GPU quad hardware.
- **Workgroup compute tracing (`trace_workgroup(x, y, z)`):** Compute shaders using workgroup shared memory or `workgroup_barrier()` step one workgroup across explicit barrier epochs, dumping per-binding local values as JSON.
- **Honest numerical comparison rules:** CPU and GPU hardware differ in FMA contraction, transcendental approximations, and fast-math rounding. Cross-engine checks compare using explicit ULP tolerances (scalar kernels) or OKLab / `image.diff` tolerances (rendered frames), never raw bitwise equality on transcendentals.
- **Independent visual reference mandate:** CPU execution and SPIR-V emission share the same authored Blood math, so a math mistake produces identical wrong pixels on both. Every visual slice must also compare against an independent reference implementation (matched Three.js `three/webgpu` scenes via `webgpu-probe`, `pics`, and `percept-check`; see [`gpu-roadmap.md`](gpu-roadmap.md)).
