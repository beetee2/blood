// C23 ABI contract between `pkg/gpu/vulkan/vk_linux.c` and `pkg/gpu/vulkan/vulkan.blood`.
//
// All handles are opaque 64-bit integers (`0` = invalid/null). All descriptor and query structs
// match Blood `@repr(C)` `Copy` structs field-for-field with zero implicit padding ambiguity.
#ifndef BLOOD_VK_LINUX_H
#define BLOOD_VK_LINUX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Error codes matching `gpu.Error` (0 = success).
enum {
    BLOOD_VK_OK = 0,
    BLOOD_VK_ERR_NO_DEVICE = 1,
    BLOOD_VK_ERR_DEVICE_LOST = 2,
    BLOOD_VK_ERR_OUT_OF_MEMORY = 3,
    BLOOD_VK_ERR_INVALID_DESC = 4,
    BLOOD_VK_ERR_INVALID_USAGE = 5,
    BLOOD_VK_ERR_OUT_OF_BOUNDS = 6,
    BLOOD_VK_ERR_UNALIGNED = 7,
    BLOOD_VK_ERR_INVALID_SHADER = 8,
    BLOOD_VK_ERR_INVALID_PIPELINE = 9,
    BLOOD_VK_ERR_INVALID_HANDLE = 10,
    BLOOD_VK_ERR_ENCODER_FAILED = 11,
    BLOOD_VK_ERR_SUBMIT_FAILED = 12,
    BLOOD_VK_ERR_PUSH_TOO_LARGE = 13,
    BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED = 14,
};

// `gpu.BufferUsage` bitmask constants.
enum {
    BLOOD_VK_BUF_MAP_READ    = 0x0001u,
    BLOOD_VK_BUF_MAP_WRITE   = 0x0002u,
    BLOOD_VK_BUF_COPY_SRC    = 0x0004u,
    BLOOD_VK_BUF_COPY_DST    = 0x0008u,
    BLOOD_VK_BUF_INDEX       = 0x0010u,
    BLOOD_VK_BUF_VERTEX      = 0x0020u,
    BLOOD_VK_BUF_UNIFORM     = 0x0040u,
    BLOOD_VK_BUF_STORAGE     = 0x0080u,
    BLOOD_VK_BUF_INDIRECT    = 0x0100u,
    BLOOD_VK_BUF_DEVICE_ADDR = 0x0200u,
    BLOOD_VK_BUF_ACCEL_INPUT = 0x0400u,
};

// `gpu.TextureUsage` bitmask constants.
enum {
    BLOOD_VK_TEX_COPY_SRC          = 0x0001u,
    BLOOD_VK_TEX_COPY_DST          = 0x0002u,
    BLOOD_VK_TEX_SAMPLED           = 0x0004u,
    BLOOD_VK_TEX_STORAGE           = 0x0008u,
    BLOOD_VK_TEX_RENDER_ATTACHMENT = 0x0010u,
};

// `gpu.TextureFormat` discriminants.
enum {
    BLOOD_VK_FMT_R8_UNORM         = 0u,
    BLOOD_VK_FMT_RG8_UINT         = 1u,
    BLOOD_VK_FMT_R16_FLOAT        = 2u,
    BLOOD_VK_FMT_RGBA8_UNORM      = 3u,
    BLOOD_VK_FMT_RGBA8_UNORM_SRGB = 4u,
    BLOOD_VK_FMT_BGRA8_UNORM      = 5u,
    BLOOD_VK_FMT_BGRA8_UNORM_SRGB = 6u,
    BLOOD_VK_FMT_RGBA16_FLOAT     = 7u,
    BLOOD_VK_FMT_RGBA32_FLOAT     = 8u,
    BLOOD_VK_FMT_DEPTH32_FLOAT    = 9u,
};

// `gpu.MemoryKind` discriminants.
enum {
    BLOOD_VK_MEM_DEVICE_LOCAL   = 0u,
    BLOOD_VK_MEM_HOST_UPLOAD    = 1u,
    BLOOD_VK_MEM_HOST_READBACK  = 2u,
    BLOOD_VK_MEM_TRANSIENT_TILE = 3u,
};

// `gpu.QueueKind` discriminants.
enum {
    BLOOD_VK_QUEUE_GRAPHICS      = 0u,
    BLOOD_VK_QUEUE_ASYNC_COMPUTE = 1u,
    BLOOD_VK_QUEUE_TRANSFER      = 2u,
};

// `gpu.LoadOp`, `gpu.StoreOp`, `gpu.IndexFormat`, `gpu.CullMode`, `gpu.CompareOp`,
// `gpu.FilterMode`, `gpu.AddressMode` discriminants.
enum { BLOOD_VK_LOAD_LOAD = 0u, BLOOD_VK_LOAD_CLEAR = 1u, BLOOD_VK_LOAD_DONT_CARE = 2u };
enum { BLOOD_VK_STORE_STORE = 0u, BLOOD_VK_STORE_DONT_CARE = 1u };
enum { BLOOD_VK_INDEX_U16 = 0u, BLOOD_VK_INDEX_U32 = 1u };
enum { BLOOD_VK_CULL_NONE = 0u, BLOOD_VK_CULL_FRONT = 1u, BLOOD_VK_CULL_BACK = 2u };
enum {
    BLOOD_VK_CMP_NEVER = 0u, BLOOD_VK_CMP_LESS = 1u, BLOOD_VK_CMP_EQUAL = 2u,
    BLOOD_VK_CMP_LESS_EQUAL = 3u, BLOOD_VK_CMP_GREATER = 4u, BLOOD_VK_CMP_NOT_EQUAL = 5u,
    BLOOD_VK_CMP_GREATER_EQUAL = 6u, BLOOD_VK_CMP_ALWAYS = 7u,
};
enum { BLOOD_VK_FILTER_NEAREST = 0u, BLOOD_VK_FILTER_LINEAR = 1u };
enum { BLOOD_VK_ADDR_CLAMP_TO_EDGE = 0u, BLOOD_VK_ADDR_REPEAT = 1u, BLOOD_VK_ADDR_MIRRORED_REPEAT = 2u };

#define BLOOD_VK_INVALID_SLOT              0xFFFFFFFFu
#define BLOOD_VK_MAX_PUSH_BYTES            128u
#define BLOOD_VK_FAULT_RING_SLOTS          16u
#define BLOOD_VK_TAPE_OFFSET_ZERO_SENTINEL 0xFFFFFFFFu

// `gpu.TapePacket` opcodes matching `pkg/gpu/tape.blood`.
enum {
    BLOOD_VK_TAPE_OP_SET_PIPELINE                = 1u,
    BLOOD_VK_TAPE_OP_PUSH_CONSTANTS              = 2u,
    BLOOD_VK_TAPE_OP_SET_INDEX_BUF               = 3u,
    BLOOD_VK_TAPE_OP_DRAW                        = 4u,
    BLOOD_VK_TAPE_OP_DRAW_INDEXED                = 5u,
    BLOOD_VK_TAPE_OP_DRAW_INDEXED_INDIRECT       = 6u,
    BLOOD_VK_TAPE_OP_DRAW_INDEXED_INDIRECT_COUNT = 7u,
};

// Matches `gpu.TapePacket` (32 B) in `pkg/gpu/tape.blood` byte-for-byte.
typedef struct BloodVkTapePacket {
    uint32_t op;
    uint32_t a;
    uint32_t b;
    uint32_t c;
    uint32_t d;
    uint32_t e;
    uint32_t handle_lo;
    uint32_t handle_hi;
} BloodVkTapePacket;

typedef struct BloodVkConfig {
    uint32_t enable_validation;
    uint32_t prefer_software;
    uint32_t enable_fault_buffer;
    uint32_t enable_mesh_shader;
    uint32_t enable_subgroups;
    uint32_t enable_ray_query;
} BloodVkConfig;

typedef struct BloodVkCaps {
    uint32_t shader_int64;
    uint32_t float16;
    uint32_t scalar_block_layout;
    uint32_t buffer_device_address;
    uint32_t descriptor_indexing;
    uint32_t descriptor_buffer;
    uint32_t dynamic_rendering;
    uint32_t synchronization2;
    uint32_t timeline_semaphore;
    uint32_t draw_indirect_count;
    uint32_t mesh_shader;
    uint32_t subgroups;
    uint32_t ray_query;
    uint32_t rebar_host_visible_device_local;
    float    timestamp_period_ns;
    uint32_t max_push_bytes;
} BloodVkCaps;

typedef struct BloodVkVramStats {
    uint64_t live_bytes;
    uint64_t peak_bytes;
    uint64_t buffer_bytes;
    uint64_t texture_bytes;
} BloodVkVramStats;

typedef struct BloodVkPassStats {
    uint64_t gpu_ns;
    uint64_t input_vertices;
    uint64_t input_primitives;
    uint64_t vertex_invocations;
    uint64_t clipping_invocations;
    uint64_t clipping_primitives;
    uint64_t fragment_invocations;
    uint64_t compute_invocations;
} BloodVkPassStats;

// Matches `gpu.FaultRecord` (48 B) in `pkg/gpu/diagnostic.blood` byte-for-byte.
typedef struct BloodVkFaultRecord {
    uint64_t key;
    uint32_t shader_id;
    uint32_t site_id;
    uint32_t stage;
    uint32_t fault_kind;
    uint32_t invocation_x;
    uint32_t invocation_y;
    uint32_t invocation_z;
    uint32_t operand_a_bits;
    uint32_t operand_b_bits;
    uint32_t _pad;
} BloodVkFaultRecord;

// Matches `gpu.FaultBufferHeader` (64 B) in `pkg/gpu/diagnostic.blood` byte-for-byte.
typedef struct BloodVkFaultHeader {
    uint32_t total_faults;
    uint32_t ring_write_cursor;
    uint64_t winning_key;
    BloodVkFaultRecord primary;
} BloodVkFaultHeader;

typedef struct BloodVkRenderPipelineDesc {
    uint32_t color_format;
    uint32_t has_depth;
    uint32_t depth_format;
    uint32_t vertex_stride;
    uint32_t push_bytes;
    uint32_t cull;
    uint32_t depth_write;
    uint32_t depth_compare;
    uint32_t alpha_blend;
    uint32_t samples;
    uint32_t wireframe;
    uint32_t pad0;
} BloodVkRenderPipelineDesc;

typedef struct BloodVkRenderPassDesc {
    uint32_t load_op;
    uint32_t store_op;
    float    clear_r;
    float    clear_g;
    float    clear_b;
    float    clear_a;
    uint32_t depth_load_op;
    uint32_t depth_store_op;
    float    depth_clear;
    uint32_t dynamic_descriptor_pool;
} BloodVkRenderPassDesc;

typedef struct BloodVkSamplerDesc {
    uint32_t min_filter;
    uint32_t mag_filter;
    uint32_t mip_filter;
    uint32_t address_u;
    uint32_t address_v;
    uint32_t max_anisotropy;
} BloodVkSamplerDesc;

typedef struct BloodVkBlasDesc {
    uint64_t vertex_addr;
    uint32_t vertex_count;
    uint32_t vertex_stride;
    uint64_t index_addr;
    uint32_t index_count;
    uint32_t opaque;
    uint32_t allow_update;
    uint32_t _pad;
} BloodVkBlasDesc;

typedef struct BloodVkTlasInstance {
    uint64_t blas_addr;
    float    transform[12];
    uint32_t custom_index;
    uint32_t mask;
    uint32_t flags;
    uint32_t _pad;
} BloodVkTlasInstance;

// Matches `RawMtDrawDesc` (112 B) in `pkg/gpu/vulkan/vulkan.blood` byte-for-byte.
typedef struct BloodVkMtDrawDesc {
    uint64_t              color_tex;
    uint64_t              depth_tex;
    uint64_t              pipeline;
    uint64_t              index_buf;
    uint64_t              index_offset;
    uint32_t              index_format;
    uint32_t              count_per_draw;
    uint32_t              first_index;
    int32_t               base_vertex;
    uint32_t              draw_count;
    uint32_t              worker_count;
    uint32_t              push_stride;
    uint32_t              first_instance_base;
    BloodVkRenderPassDesc pass;
} BloodVkMtDrawDesc;

// --- Device lifecycle & queries ---
int32_t  blood_vk_create_device(const BloodVkConfig *cfg, uint64_t *out_dev);
void     blood_vk_destroy_device(uint64_t dev);
uint64_t blood_vk_device_gen(uint64_t dev);
int32_t  blood_vk_get_caps(uint64_t dev, BloodVkCaps *out_caps);
int32_t  blood_vk_vram_stats(uint64_t dev, BloodVkVramStats *out_stats);
uint64_t blood_vk_validation_errors(uint64_t dev);
uint64_t blood_vk_validation_warnings(uint64_t dev);
int32_t  blood_vk_device_name(uint64_t dev, uint8_t *out_buf, size_t out_len, uint64_t *out_written);
uint32_t blood_vk_subgroup_size(uint64_t dev);
uint32_t blood_vk_subgroup_ops_mask(uint64_t dev);

// --- Built-in BDA fault buffer (64 B header + 16 * 48 B ring = 832 B) ---
uint64_t blood_vk_fault_buffer_addr(uint64_t dev);
int32_t  blood_vk_fault_buffer_reset(uint64_t dev);
int32_t  blood_vk_fault_buffer_read(uint64_t dev, BloodVkFaultHeader *out_header);

// --- Buffers ---
int32_t blood_vk_create_buffer(
    uint64_t dev,
    uint64_t size,
    uint32_t usage,
    uint32_t memory_kind,
    uint64_t *out_handle,
    uint64_t *out_device_addr
);
void    blood_vk_destroy_buffer(uint64_t dev, uint64_t buf_handle);
int32_t blood_vk_write_buffer(uint64_t dev, uint64_t buf_handle, uint64_t offset, const uint8_t *data, size_t len);
int32_t blood_vk_read_buffer(uint64_t dev, uint64_t buf_handle, uint64_t offset, uint8_t *dst, size_t len, uint64_t *out_read);

// --- Textures & Samplers ---
int32_t blood_vk_create_texture(
    uint64_t dev,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t usage,
    uint32_t memory_kind,
    uint32_t mip_levels,
    uint32_t samples,
    uint64_t *out_handle,
    uint32_t *out_sampled_slot,
    uint32_t *out_storage_slot
);
void    blood_vk_destroy_texture(uint64_t dev, uint64_t tex_handle);
int32_t blood_vk_generate_mipmaps(uint64_t dev, uint64_t tex_handle);

int32_t blood_vk_create_sampler(
    uint64_t dev,
    const BloodVkSamplerDesc *desc,
    uint64_t *out_handle,
    uint32_t *out_slot
);
void    blood_vk_destroy_sampler(uint64_t dev, uint64_t sampler_handle);

// --- Shaders & Pipelines ---
int32_t blood_vk_pipeline_cache_load(uint64_t dev, const uint8_t *data, size_t len);
int32_t blood_vk_pipeline_cache_save(uint64_t dev, uint8_t *out_buf, size_t out_cap, uint64_t *out_written);

// --- Hardware Ray Tracing (BLAS / TLAS, VK_KHR_acceleration_structure) ---
int32_t blood_vk_build_blas(
    uint64_t dev,
    const BloodVkBlasDesc *desc,
    uint64_t *out_handle,
    uint64_t *out_device_addr
);
int32_t blood_vk_refit_blas(uint64_t dev, uint64_t blas_handle, const BloodVkBlasDesc *desc);
void    blood_vk_destroy_blas(uint64_t dev, uint64_t blas_handle);

int32_t blood_vk_build_tlas(
    uint64_t dev,
    const BloodVkTlasInstance *instances,
    size_t instance_count,
    uint32_t allow_update,
    uint64_t *out_handle,
    uint64_t *out_device_addr,
    uint32_t *out_slot
);
int32_t blood_vk_refit_tlas(
    uint64_t dev,
    uint64_t tlas_handle,
    const BloodVkTlasInstance *instances,
    size_t instance_count
);
int32_t blood_vk_cmd_refit_tlas(
    uint64_t dev,
    uint64_t enc,
    uint64_t tlas_handle,
    uint64_t instance_buf,
    uint64_t instance_offset,
    uint32_t instance_count
);
void    blood_vk_destroy_tlas(uint64_t dev, uint64_t tlas_handle);

int32_t blood_vk_compile_shader(uint64_t dev, const uint8_t *spirv_bytes, size_t spirv_len, uint64_t *out_handle);
void    blood_vk_destroy_shader(uint64_t dev, uint64_t shader_handle);

int32_t blood_vk_create_compute_pipeline(
    uint64_t dev,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
);
int32_t blood_vk_create_subgroup_compute_pipeline(
    uint64_t dev,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
);
int32_t blood_vk_create_ray_query_compute_pipeline(
    uint64_t dev,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
);
void    blood_vk_destroy_compute_pipeline(uint64_t dev, uint64_t pipe_handle);

int32_t blood_vk_create_render_pipeline(
    uint64_t dev,
    uint64_t vs_shader,
    const uint8_t *vs_entry,
    size_t vs_entry_len,
    uint64_t fs_shader,
    const uint8_t *fs_entry,
    size_t fs_entry_len,
    const BloodVkRenderPipelineDesc *desc,
    uint64_t *out_handle
);
int32_t blood_vk_create_mesh_pipeline(
    uint64_t dev,
    uint64_t task_shader,
    const uint8_t *task_entry,
    size_t task_entry_len,
    uint64_t mesh_shader,
    const uint8_t *mesh_entry,
    size_t mesh_entry_len,
    uint64_t fs_shader,
    const uint8_t *fs_entry,
    size_t fs_entry_len,
    const BloodVkRenderPipelineDesc *desc,
    uint64_t *out_handle
);
void    blood_vk_destroy_render_pipeline(uint64_t dev, uint64_t pipe_handle);

// --- Encoders & Copies ---
int32_t blood_vk_begin_encoder(uint64_t dev, uint32_t queue_kind, uint64_t *out_enc);
int32_t blood_vk_copy_buffer(uint64_t dev, uint64_t enc, uint64_t src_buf, uint64_t src_off, uint64_t dst_buf, uint64_t dst_off, uint64_t len);
int32_t blood_vk_copy_buf_to_tex(
    uint64_t dev, uint64_t enc,
    uint64_t src_buf, uint64_t src_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr,
    uint64_t dst_tex
);
int32_t blood_vk_copy_buf_to_tex_mip(
    uint64_t dev, uint64_t enc,
    uint64_t src_buf, uint64_t src_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr,
    uint64_t dst_tex, uint32_t mip_level
);
int32_t blood_vk_copy_tex_to_buf(
    uint64_t dev, uint64_t enc,
    uint64_t src_tex,
    uint64_t dst_buf, uint64_t dst_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr
);
int32_t blood_vk_copy_tex_mip_to_buf(
    uint64_t dev, uint64_t enc,
    uint64_t src_tex, uint32_t mip_level,
    uint64_t dst_buf, uint64_t dst_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr
);
int32_t blood_vk_finish_encoder(uint64_t dev, uint64_t enc, uint64_t *out_cmd);
void    blood_vk_discard_encoder(uint64_t dev, uint64_t enc);
void    blood_vk_discard_commands(uint64_t dev, uint64_t cmd);

// --- Compute Pass ---
int32_t blood_vk_begin_compute(uint64_t dev, uint64_t enc, uint32_t dynamic_descriptor_pool);
int32_t blood_vk_set_compute_pipeline(uint64_t dev, uint64_t enc, uint64_t pipe);
int32_t blood_vk_push_compute_constants(uint64_t dev, uint64_t enc, const uint8_t *bytes, size_t len);
int32_t blood_vk_dispatch(uint64_t dev, uint64_t enc, uint32_t x, uint32_t y, uint32_t z);
int32_t blood_vk_dispatch_indirect(uint64_t dev, uint64_t enc, uint64_t indirect_buf, uint64_t offset);
int32_t blood_vk_end_compute(uint64_t dev, uint64_t enc);

// --- Render Pass (Dynamic Rendering + negative-height viewport Y-flip) ---
int32_t blood_vk_begin_render(uint64_t dev, uint64_t enc, uint64_t color_tex, uint64_t depth_tex, const BloodVkRenderPassDesc *desc);
int32_t blood_vk_set_render_pipeline(uint64_t dev, uint64_t enc, uint64_t pipe);
int32_t blood_vk_push_render_constants(uint64_t dev, uint64_t enc, const uint8_t *bytes, size_t len);
int32_t blood_vk_set_vertex_buffer(uint64_t dev, uint64_t enc, uint32_t slot, uint64_t buf, uint64_t offset, uint64_t size);
int32_t blood_vk_set_index_buffer(uint64_t dev, uint64_t enc, uint64_t buf, uint32_t index_format, uint64_t offset, uint64_t size);
int32_t blood_vk_set_scissor(uint64_t dev, uint64_t enc, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int32_t blood_vk_draw(uint64_t dev, uint64_t enc, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance);
int32_t blood_vk_draw_indexed(uint64_t dev, uint64_t enc, uint32_t indices, uint32_t instances, uint32_t first_index, int32_t base_vertex, uint32_t first_instance);
int32_t blood_vk_draw_indirect(uint64_t dev, uint64_t enc, uint64_t indirect_buf, uint64_t offset, uint32_t draw_count, uint32_t stride);
int32_t blood_vk_draw_indexed_indirect(uint64_t dev, uint64_t enc, uint64_t indirect_buf, uint64_t offset, uint32_t draw_count, uint32_t stride);
int32_t blood_vk_draw_indexed_indirect_count(
    uint64_t dev, uint64_t enc,
    uint64_t indirect_buf, uint64_t offset,
    uint64_t count_buf, uint64_t count_offset,
    uint32_t max_draw_count, uint32_t stride
);
int32_t blood_vk_draw_mesh_tasks(uint64_t dev, uint64_t enc, uint32_t x, uint32_t y, uint32_t z);
int32_t blood_vk_draw_mesh_tasks_indirect(
    uint64_t dev,
    uint64_t enc,
    uint64_t indirect_buf,
    uint64_t offset,
    uint32_t draw_count,
    uint32_t stride
);
int32_t blood_vk_replay_render_tape(
    uint64_t dev,
    uint64_t enc,
    const BloodVkTapePacket *packets,
    size_t packet_count,
    const uint8_t *push_arena,
    size_t push_arena_len
);
int32_t blood_vk_submit_mt_draws(
    uint64_t dev,
    const BloodVkMtDrawDesc *desc,
    const uint8_t *push_data,
    size_t push_data_len,
    const uint64_t *wait_serials,
    size_t wait_count,
    uint64_t *out_serial,
    uint64_t *out_cpu_record_submit_ns
);
int32_t blood_vk_end_render(uint64_t dev, uint64_t enc);

// --- Submission, Timeline Fences & Pass Stats ---
int32_t blood_vk_submit(uint64_t dev, uint64_t cmd, const uint64_t *wait_serials, size_t wait_count, uint64_t *out_serial);
int32_t blood_vk_poll_fence(uint64_t dev, uint64_t serial, uint32_t *out_done);
int32_t blood_vk_wait_fence(uint64_t dev, uint64_t serial);
int32_t blood_vk_last_pass_stats(uint64_t dev, BloodVkPassStats *out_stats);

// Live window input snapshot polled via `blood_vk_window_poll_input`.
typedef struct BloodVkWindowInput {
    uint32_t width;
    uint32_t height;
    float    mouse_x;
    float    mouse_y;
    float    drag_dx;
    float    drag_dy;
    float    wheel_y;
    uint32_t buttons;
    uint32_t keys_held;
    uint32_t keys_pressed;
    uint32_t focused;
    uint32_t fullscreen;
} BloodVkWindowInput;

// --- Live Linux Window Presentation (lazy dlopen libxcb.so.1 / libwayland-client.so.0) ---
int32_t blood_vk_window_create(
    uint64_t dev,
    const uint8_t *title,
    size_t title_len,
    uint32_t width,
    uint32_t height,
    uint32_t uncapped,
    uint64_t *out_win
);
// Returns 1 while open, 0 when closed or Escape pressed.
int32_t blood_vk_window_poll(uint64_t win);
// Reads accumulated mouse drag/scroll, held movement keys, edge-triggered hotkeys, and live dimensions.
int32_t blood_vk_window_poll_input(uint64_t win, BloodVkWindowInput *out_input);
// Returns 1 when queued on Wayland. The compositor confirms via a subsequent input snapshot.
int32_t blood_vk_window_request_fullscreen(uint64_t win, uint32_t enabled);
// Updates the live Wayland or XCB window title string.
void    blood_vk_window_set_title(uint64_t win, const uint8_t *title, size_t title_len);
// Returns 2 for native Wayland (`VK_KHR_wayland_surface`), 1 for XCB (`VK_KHR_xcb_surface`), 0 if invalid.
int32_t blood_vk_window_wsi_kind(uint64_t win);
// Current VkPresentModeKHR, or -1 for an invalid window.
int32_t blood_vk_window_present_mode(uint64_t win);
int32_t blood_vk_window_present_texture(uint64_t dev, uint64_t win, uint64_t tex_handle);
void    blood_vk_window_destroy(uint64_t dev, uint64_t win);

#ifdef __cplusplus
}
#endif

#endif // BLOOD_VK_LINUX_H
