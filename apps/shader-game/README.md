# NEON VORTEX — All-Shader Blood Game & Agentic Hot-Reload Host (`shader-game`)

Proof-of-concept **Frozen Native Host + Hot-Reloaded All-Shader Game Cartridge** built on Blood's `pkg/gpu`, `pkg/gpu/vulkan`, `pkg/watch`, and compiler-integrated `BIR -> SPIR-V 1.6` pipeline.

100% of game simulation (player physics, twin/triple plasma cannons, Phase Dash shockwaves, 3 flocking enemy archetypes, magnetic energy orbs, 96 glowing sparks, GPU autopilot) and 100% of rendering (gravity-warped neon arena grid, anti-aliased 2D SDF silhouettes, additive bloom, ACES filmic tone mapping, crisp 7-segment vector HUD) live in editable `.blood` shaders under [`cartridge/`](cartridge/):

- [`cartridge/layout.blood`](cartridge/layout.blood) — shared VRAM state offsets & `<= 72 B` BDA push-constant ABI
- [`cartridge/sim.blood`](cartridge/sim.blood) — `@compute cs_init` + `@compute cs_tick` (multi-world batched!)
- [`cartridge/render.blood`](cartridge/render.blood) — `@vertex vs_screen` + `@fragment fs_arena`
- [`cartridge/invariants.blood`](cartridge/invariants.blood) — `@compute cs_check_invariants` (GPU-side gameplay assertion verifier)

## Build & Run

```sh
# 1. Build the frozen native host once
/tmp/blood-release build shader_game.main -o /tmp/shader-game

# 2. Play live (native Wayland / XCB Vulkan 1.3 + live pkg/watch hot-reload!)
/tmp/shader-game

# 3. Headless multi-world rollout: 64 parallel worlds x 600 ticks (38,400 game frames!) + GPU invariants + PNG
/tmp/shader-game --rollout --worlds 64 --ticks 600 --dev-faults --validation --shot /tmp/neon-vortex.png

# 4. Persistent agentic JSON-lines daemon (edit shaders -> reload -> rollout -> shot with zero restart!)
/tmp/shader-game --daemon --worlds 64 --dev-faults
```

## Live Window Controls

- **`W A S D`** / **Arrow keys**: fly starfighter
- **Mouse cursor**: aim reticle
- **Left-click** / **`Space` (held)**: fire plasma bolts (upgrades to triple-spread at `6×+` combo)
- **Right-click** / **`Shift` (held)**: invulnerable Phase Dash + AoE shockwave
- **`Tab`**: toggle live GPU Autopilot (watch the AI play while you live-edit `cartridge/sim.blood` or `cartridge/render.blood`!)
- **`R`**: reset arena (`cs_init`)
- **`P`**: save PNG snapshot to `/tmp/neon-vortex-snap-N.png`
- **`Esc`**: quit

## Agentic Daemon Protocol (`--daemon`)

Send one command per line on stdin; receive `schema_version: 1` JSON on stdout:

- `reload sim` | `reload render` | `reload invariants`
- `rollout <worlds> <ticks> <seed>`
- `shot <world_id> <out.png>`
- `quit`
