# Blood Analytical-SDF World Studio (`sdf-studio`)

Interactive native Wayland/XCB Vulkan 1.3 SDF world studio built in Blood on top of `pkg/gpu`, `pkg/gpu/vulkan`, `pkg/watch`, and Blood's compiler-integrated `@grad` + `BIR -> SPIR-V 1.6` pipeline.

Every world defines just three functions in a single editable `.blood` file (`live_world.blood`):
- `@grad pub fn world_sdf(p: [f32; 3], t: f32) -> f32` — pure branchless SDF automatically differentiated by Blood's compiler into exact analytical surface normals (`gpu_grad_world_sdf`).
- `pub fn world_material(p: [f32; 3], n: [f32; 3], t: f32) -> WorldMat` — PBR albedo, roughness, metallic, and emissive.
- `pub fn world_env(t: f32) -> WorldEnv` — sun, sky zenith/horizon, atmospheric fog, and hemisphere ambient.

Save the file from any editor or terminal and `pkg/watch` recompiles `live_world.blood` -> SPIR-V 1.6 and atomically swaps the Vulkan PSO with **zero dropped frames**. If an edit has a syntax or type error, the last good world keeps rendering uninterrupted while the compiler diagnostic prints in the terminal.

## Build & Run

```sh
blood build sdf_studio.main -o /tmp/sdf-studio
/tmp/sdf-studio --preset kinetic
/tmp/sdf-studio --preset canyon
/tmp/sdf-studio --preset temple
/tmp/sdf-studio --preset cottage
/tmp/sdf-studio --world /path/to/my_world.blood
/tmp/sdf-studio --preset temple --shot /tmp/temple.png --width 1920 --height 1080
```

## Curated Worlds (`apps/sdf-studio/worlds/`)

| Key | Preset | File | Description |
|---|---|---|---|
| `1` | `kinetic` | `worlds/kinetic.blood` | Chrome gyroid torus & orbiting liquid-mercury droplets over reflective studio floor |
| `2` | `canyon` | `worlds/canyon.blood` | Sunset sandstone mesa canyon, natural arch, and floating obsidian-and-gold monolith |
| `3` | `temple` | `worlds/temple.blood` | Submerged sunlit marble colonnade rising from rippled water with bioluminescent relic |
| `4` | `cottage` | `worlds/cottage.blood` | Painterly twilight riverside stone cottage, arched footbridge, amber lanterns, and pines |

## Live Window Controls

- **Left-drag** / **`W A S D`** / **Arrow keys**: orbit camera
- **Scroll wheel** / **`Q E`**: zoom in / out
- **`Space`**: pause / resume animation time
- **`Tab`**: toggle gentle turntable orbit
- **`N`**: cycle view mode (`Lit PBR` → `Analytical @grad Normals` → `Raymarch Step Heatmap`)
- **`1`–`4`**: load preset live into `live_world.blood`
- **`R`**: reset camera framing
- **`P`**: save PNG snapshot to `/tmp/sdf-studio-snap-N.png`
- **`H`**: print controls and watched file path
- **`Esc`**: quit
