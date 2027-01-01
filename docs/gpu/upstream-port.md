# Shader compiler port and edit benchmarks

This port combines the shader fork at `8fdd488fb` with upstream Blood `d2ac4406e`. The baseline uses the installed Shader World release compiler and hosts. Both builds use the Shader World cartridges at `144c86c`. Build the compiler, standard store, and matching hosts together using the [bootstrap instructions](gpu-shader-compiler.md#1-why-day-1-compiler-integration-works-bootstrap-isolation).

## Build and reload behavior

The CLI and server both use K2 to collect the selected entry point and its dependencies, then link BIR with its nominal type keys. The SPIR-V path omits the native runtime and refuses missing bodies. For body edits and unchanged builds, the compiler resolves local entries from the verified layered index without decoding every declaration in the standard library. Edits that add or remove declarations and lookups missing from the local catalog fall back to the full workspace path. The compiler compares output bytes before writing and publishes the SPIR-V module after its metadata.

The thin JSON-lines server uses a workspace lease on each edited build. Each unchanged-source hit checks the contents of the requested module, access summary and fault table. A successful hit restores missing or displaced artifacts, including a replacement module of the same byte count. A trace request bypasses this shortcut.

The standalone command is `blood build --emit spirv ENTRY -o FILE.spv`. The game hosts use `blood spirv-server --stdio`. Socket clients can use `--socket PATH` with a fresh path. Shader code, the game protocol and the host push-constant layout need no migration. Compiler clients using the SSA types should drop the redundant `Spirv` type prefix in `compiler.spirv` and handle `ShaderError` from layout, encoding, instrumentation and trace APIs.

## Measuring a real edit

The two targets were `neon_vortex.fs_arena` in `render.blood` and `vice_city.cs_mat_asphalt` in `mat_asphalt.blood`. On the former, each save changed the lightning amplitude multiplier. On the latter, it changed the body of `asphalt_wetness()`. Measured values ran from `0.113f32` to `0.137f32` for lightning and `0.33f32` to `0.57f32` for wetness. Each series used three warm-up edits followed by 25 distinct measured edits. The source value changed on each edit and every measured module had a distinct digest. Every output passed `spirv-val --target-env vulkan1.3`.

For the live test, start each host with `--daemon --worlds 64`. Vice City used `--width 2560 --height 1440 --seed 2500 --night`. After each save send `reload render` or `reload asphalt`, time until the JSON reply, then issue an unchanged reload. The first pass primes the GPU pipeline cache. The second pass repeats the sequence in the same process, requiring `cache_hit: false` for edits and `true` for repeats. The wall time includes source synchronization and pipeline replacement. The source write precedes the timer. The compiler interval includes BIR lowering. The timed daemons ran without Vulkan validation or fault instrumentation. All GPU tests ran serially on a GeForce RTX 3080 with an Intel Core i9-10900KF.

### Live reload

Times are in milliseconds. Each column gives the median except the warm edit column, which also reports the nearest-rank 95th percentile. The first pass includes pipeline creation and can benefit from driver caches. The repeat column measures a reload with unchanged source after the warm edit.

| Shader | Build | First pass | Warm edit / p95 | Compiler | BIR to SPIR-V | Pipeline swap | Repeat |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Vice City asphalt | Fork | 67.27 | 56.60 / 60.89 | 49.28 | 5.44 | 0.71 | 0.62 |
| Vice City asphalt | Port | 52.48 | 40.86 / 43.54 | 33.48 | 5.63 | 0.71 | 0.57 |
| Neon Vortex lightning | Fork | 58.11 | 50.98 / 60.44 | 43.85 | 2.87 | 0.39 | 0.53 |
| Neon Vortex lightning | Port | 42.66 | 36.37 / 38.37 | 29.11 | 2.98 | 0.39 | 0.50 |

Median warm edit latency fell 27.8% on asphalt and 28.7% on lightning. The gain came mainly from compiler work outside SPIR-V lowering. Both warm edit p95 values were below 50 ms on this run.

### Compiler in isolation

The same source changes ran in separate temporary directories using the hosts' staged shader sources. Sources, output and compiler caches were on tmpfs. The four paths ran in shuffled order per edit (seed 84), with a matching standard store for each compiler. The CLI started a new process per build. The server stayed resident. Every changed server output matched its CLI counterpart byte for byte. The times below include process launch or the stdio request and response, in milliseconds.

| Shader | Build | CLI edit / p95 | CLI repeat | Server edit / p95 | Server repeat |
| --- | --- | ---: | ---: | ---: | ---: |
| Vice City asphalt | Fork | 35.07 / 45.43 | 25.91 | 27.70 / 36.02 | 0.27 |
| Vice City asphalt | Port | 26.54 / 28.91 | 20.06 | 23.02 / 26.47 | 0.26 |
| Neon Vortex lightning | Fork | 30.96 / 32.42 | 20.94 | 23.71 / 24.81 | 0.28 |
| Neon Vortex lightning | Port | 24.79 / 26.12 | 15.35 | 21.65 / 22.89 | 0.27 |

Both standalone paths improved at the median and p95 in this run. With 25 changes, the p95 is the second slowest edit.

## Game checks

After recovery from a rejected edit, the two 64-world, 600-tick rollouts with seed 2500 had matching gameplay counters. Neon Vortex ran at 223,435 simulated frames/s on the fork and 228,216 on the port. Vice City ran at 40,137 and 39,407 world frames/s respectively (4.01 and 3.94 million vehicle steps/s).

One separate 20-frame Vice City profile at 1440p with validation enabled averaged 8.21 ms on the fork and 6.02 ms on the port. The summed GPU passes took 4.20 and 2.71 ms respectively. Both reported 120 MB peak tracked VRAM and a sampled process peak of 201 MiB. The separate profile rollouts reached 40,757 and 45,987 world frames/s, reversing the order of the recovery runs. The short samples do not establish a change in gameplay speed.

### Validation

Scalar rotations now preserve the bit pattern and wrapping shifts reduce shift counts modulo the word width. Unsupported binary operations fail emission. The compiler smoke test uses `i.rotate_left(7u32)` and checks for both logical shifts and a bitwise OR in the disassembly. The server test replaces a shader with a different valid module of the same length, deletes the access summary, and overwrites the fault table with same-size junk. Both stdio and Unix socket requests restored all three files. Seven warm builds, including changes to declarations and switches between release and development modes, matched fresh compiler output byte for byte.

All five Neon Vortex release modules and ten Vice City release modules were unchanged byte for byte. Each of the remaining seven Vice City modules gained three bitwise masks and three constants for the corrected wrapping shifts.

The release and instrumented runs each compiled 5 Neon Vortex and 17 Vice City modules for Vulkan 1.3. On the RTX 3080 both games completed 64 worlds × 600 ticks with zero invariant failures, GPU faults, validation errors or warnings. On Mesa llvmpipe, 16 worlds × 60 ticks passed with fault instrumentation and validation. Vice City used the compute path on llvmpipe. Invalid edits returned a JSON error with the original source location and left the active pipeline generation and module unchanged. Restoring the shader and running another 64-world rollout worked in the same process.

The 1280 × 720 Neon Vortex and 2560 × 1440 Vice City stills matched the fork byte for byte. Neon Vortex passed the image checks. Both versions of Vice City exceeded the existing 15% edge halo limit, at 17.15% by day and 20.59% for the seed 2500 night shot. The reference difference was zero in all three comparisons. These are single-frame checks. Windowed play, motion and flicker were outside these headless checks.

### Repository checks

The release and development compilers built and the workspace passed `blood check`. The compiler, CLI, codec, ingest, signature and documentation suites passed 613 cases. The GPU, gamepad and audio suite passed 73 cases, and the 16 examples passed 52 tests. The guide test now checks for 20 topics, including the newly separated `ui` and `tui` entries.

The read-only CLI identity and SPIR-V server fixtures passed on a complete run but failed when regrouped during an incremental run. With `BLOOD_TEST_COHORT=0` and a cache outside the checkout, Blood reran 173 cases in isolation and reused 440 valid verdicts. All passed. The cause of the intermittent failures in grouped tests remains unconfirmed.

The standard library and compiler lint comparison against `d2ac4406e` reported zero new warnings or advice in 36 changed files. Full-workspace `blood lint` still exited 1 with 442 warnings and 21,911 advisory findings. Of the warnings, 440 were in files unchanged from upstream. The two in `compiler/drive/cli_parse_tests.blood` concern existing empty catch blocks in the read-only store test. No warning was emitted for the SPIR-V compiler, server, GPU runtime, game hosts or GPU benchmarks.
