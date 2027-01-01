# gpu.vulkan

Raw Linux C23 Vulkan 1.3+ backend (`namespace gpu.vulkan`) implementing `gpu.Gpu` plus companion `Control` diagnostics, headless PNG capture via `pkg/image`, and optional live XCB/Wayland window presentation.

## Architecture

- **Lazy `dlopen` loading:** `vk_linux.c` defines `VK_NO_PROTOTYPES` and loads `libvulkan.so.1` (plus `libwayland-client.so.0` and/or `libxcb.so.1` when creating a live window) via `dlopen`. There is no hard link-time `-lvulkan`, `-lxcb`, or `-lwayland-client` requirement; headless hosts without a Vulkan 1.3 device fail cleanly with `gpu.Error.NoDevice`.
- **Universal bindless + BDA pipeline layout:** One device-wide `VkPipelineLayout` with set 0 update-after-bind descriptors (binding 0: 4096 sampled images, binding 1: 1024 storage images, binding 2: 256 samplers) and 128-byte `VK_SHADER_STAGE_ALL` inline push constants. Every buffer is allocated with `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.
- **Vulkan 1.3 core paths:** `VK_KHR_dynamic_rendering` (zero `VkRenderPass`/`VkFramebuffer`), `VK_KHR_synchronization2` automatic image-layout and memory barriers, 64-bit `VK_KHR_timeline_semaphore` multi-queue submission (`Graphics`, `AsyncCompute`, `Transfer`), and `vkCmdDrawIndexedIndirectCount`.
- **Coordinate law:** Every render pass automatically applies a negative-height Vulkan viewport flip (`y = height`, `height = -height`) so NDC `+Y` is always UP across all shaders.
- **Observability:** Per-pass `VK_QUERY_TYPE_TIMESTAMP` + `VK_QUERY_TYPE_PIPELINE_STATISTICS` census (`gpu.Gpu.last_pass_stats`), live/peak VRAM accounting (`Control.vram_stats`), `VK_LAYER_KHRONOS_validation` error/warning counters, and a built-in host-readback BDA fault buffer (`winning_key = u64.MAX`, `total_faults = 0`).

## Usage

Consumers opt into FFI in `package.blood`:

```blood
deps: [
    Dep { name: "gpu" },
    Dep { name: "gpu.vulkan", allow_ffi: true },
]
```

Wire `Sys` and `Gpu.Vulkan` at a program root or test:

```blood
provide {
    gpu.vulkan.Sys,
    gpu.vulkan.Gpu.Vulkan(gpu.vulkan.Config {
        enable_validation: true,
        prefer_software: false,
        enable_fault_buffer: true,
    }),
} {
    let caps = gpu.Gpu.caps()
    // ... allocate buffers/textures, dispatch compute, render passes, save_texture_png ...
}
```

## Environment Variables & Device Selection

| Variable | Effect |
|---|---|
| `BLOOD_GPU_VALIDATION=1` / `0` | Force-enable or disable `VK_LAYER_KHRONOS_validation` + `VK_EXT_debug_utils` messenger. |
| `BLOOD_GPU_SOFTWARE=1` / `0` | Force selecting a `VK_PHYSICAL_DEVICE_TYPE_CPU` device (Mesa `llvmpipe`) vs. preferring discrete hardware (`Config.prefer_software`). |
| `BLOOD_GPU_WSI=wayland` / `xcb` | Force native Wayland (`VK_KHR_wayland_surface` + `xdg-shell`) or XCB (`VK_KHR_xcb_surface`). Defaults to native Wayland when `WAYLAND_DISPLAY` is set, with automatic XCB fallback. |
| `VK_ICD_FILENAMES` | Standard Vulkan loader ICD override, e.g. `/usr/share/vulkan/icd.d/lvp_icd.json` for `llvmpipe` or `/usr/share/vulkan/icd.d/nvidia_icd.json` for NVIDIA. |

## Headless PNG Capture & Live Windows

Windows use FIFO by default. Set `Config.uncapped_present` to `true` to request immediate presentation, which can tear. If it is unavailable, the runtime prefers mailbox and falls back to FIFO. The runtime checks surface support on swapchain creation and recreation. Read the selected mode with `Control.window_present_mode(win)`.

- **Headless PNG capture:** `gpu.vulkan.encode_texture_png(tex)` encodes an RGBA8/BGRA8 texture (`TEX_COPY_SRC`) via `pkg/image`; `gpu.vulkan.save_texture_png(tex, path)` writes it directly to disk.
- **Live window presentation:** `Control.create_window(title, width, height)` (auto-selecting native Wayland via `libwayland-client.so.0` + `xdg-shell` when `WAYLAND_DISPLAY` is set, with XCB fallback), `window_wsi_kind(win)` (`"wayland"` or `"xcb"`), `poll_window(win)` (returns `false` on close or `Escape`), `present_texture(win, tex)` (blits onto the swapchain and presents), and `destroy_window(move win)`.

## Verification

```sh
# Strict C23 + ASan/UBSan compile check
clang -std=c23 -Wall -Wextra -Wshadow -Werror -c pkg/gpu/vulkan/vk_linux.c -o /tmp/vk_linux.o
clang -std=c23 -Wall -Wextra -Wshadow -Werror -fsanitize=address,undefined -c pkg/gpu/vulkan/vk_linux.c -o /tmp/vk_linux_asan.o

# Blood type-check, lint, and live RTX + llvmpipe validation suite
blood check pkg/gpu/vulkan/ && blood lint pkg/gpu/vulkan/
BLOOD_GPU_VALIDATION=1 blood test pkg/gpu/vulkan/
```
