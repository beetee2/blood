// Raw Linux C23 Vulkan 1.3+ backend for `pkg/gpu/vulkan`.
//
// - Lazy `dlopen("libvulkan.so.1")` with `VK_NO_PROTOTYPES` (zero link-time `-lvulkan`).
// - Universal single bindless + BDA `VkPipelineLayout` (set 0: 4096 sampled, 1024 storage,
//   256 samplers; 128 B `VK_SHADER_STAGE_ALL` push constants).
// - Vulkan 1.3 `dynamicRendering`, `synchronization2`, 64-bit `timelineSemaphore`,
//   `bufferDeviceAddress`, `scalarBlockLayout`, `drawIndirectCount`, `shaderInt64`.
// - Negative-height Vulkan viewport Y-flip so NDC +Y is always UP across all shaders.
// - Automatic `VK_KHR_synchronization2` image layout and memory barriers.
// - Hardware `VK_QUERY_TYPE_TIMESTAMP` + `VK_QUERY_TYPE_PIPELINE_STATISTICS` census.
// - Built-in host-readback BDA fault buffer (`winning_key = UINT64_MAX`, `total_faults = 0`).
// - Lazy `dlopen("libxcb.so.1")` / `dlopen("libwayland-client.so.0")` live window presentation.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "vk_linux.h"

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

// Verify C ABI sizes shared with `vulkan.blood` and `pkg/gpu/tape.blood`.
static_assert(sizeof(BloodVkConfig) == 24u, "BloodVkConfig size");
static_assert(sizeof(BloodVkWindowInput) == 48u, "BloodVkWindowInput size");
static_assert(sizeof(BloodVkCaps) == 64u, "BloodVkCaps size");
static_assert(sizeof(BloodVkVramStats) == 32u, "BloodVkVramStats size");
static_assert(sizeof(BloodVkPassStats) == 64u, "BloodVkPassStats size");
static_assert(sizeof(BloodVkFaultRecord) == 48u, "BloodVkFaultRecord size");
static_assert(sizeof(BloodVkFaultHeader) == 64u, "BloodVkFaultHeader size");
static_assert(offsetof(BloodVkFaultHeader, total_faults) == 0u, "FaultHeader.total_faults offset");
static_assert(offsetof(BloodVkFaultHeader, ring_write_cursor) == 4u, "FaultHeader.ring_write_cursor offset");
static_assert(offsetof(BloodVkFaultHeader, winning_key) == 8u, "FaultHeader.winning_key offset");
static_assert(offsetof(BloodVkFaultHeader, primary) == 16u, "FaultHeader.primary offset");
static_assert(offsetof(BloodVkFaultRecord, key) == 0u, "FaultRecord.key offset");
static_assert(offsetof(BloodVkFaultRecord, shader_id) == 8u, "FaultRecord.shader_id offset");
static_assert(offsetof(BloodVkFaultRecord, operand_b_bits) == 40u, "FaultRecord.operand_b_bits offset");
static_assert(sizeof(BloodVkRenderPipelineDesc) == 48u, "BloodVkRenderPipelineDesc size");
static_assert(sizeof(BloodVkRenderPassDesc) == 40u, "BloodVkRenderPassDesc size");
static_assert(sizeof(BloodVkSamplerDesc) == 24u, "BloodVkSamplerDesc size");
static_assert(sizeof(BloodVkTapePacket) == 32u, "BloodVkTapePacket size");
static_assert(offsetof(BloodVkTapePacket, op) == 0u, "TapePacket.op offset");
static_assert(offsetof(BloodVkTapePacket, handle_lo) == 24u, "TapePacket.handle_lo offset");
static_assert(offsetof(BloodVkTapePacket, handle_hi) == 28u, "TapePacket.handle_hi offset");
static_assert(sizeof(BloodVkMtDrawDesc) == 112u, "BloodVkMtDrawDesc size");
static_assert(offsetof(BloodVkMtDrawDesc, pass) == 72u, "MtDrawDesc.pass offset");
static_assert(sizeof(BloodVkBlasDesc) == 40u, "BloodVkBlasDesc size");
static_assert(sizeof(BloodVkTlasInstance) == 72u, "BloodVkTlasInstance size");

// ---------------------------------------------------------------------------
// Minimal self-contained XCB + Wayland + Vulkan surface ABI definitions so
// headless Linux builds compile with zero `-lxcb`/`-lwayland-client` or `-dev`
// header dependencies.
// ---------------------------------------------------------------------------

typedef struct xcb_connection_t xcb_connection_t;
typedef uint32_t xcb_window_t;
typedef uint32_t xcb_visualid_t;
typedef uint32_t xcb_atom_t;
typedef uint32_t xcb_colormap_t;
typedef uint8_t  xcb_keycode_t;

typedef struct xcb_void_cookie_t {
    unsigned int sequence;
} xcb_void_cookie_t;

typedef struct xcb_intern_atom_cookie_t {
    unsigned int sequence;
} xcb_intern_atom_cookie_t;

typedef struct xcb_intern_atom_reply_t {
    uint8_t    response_type;
    uint8_t    pad0;
    uint16_t   sequence;
    uint32_t   length;
    xcb_atom_t atom;
} xcb_intern_atom_reply_t;

typedef struct xcb_screen_t {
    xcb_window_t   root;
    xcb_colormap_t default_colormap;
    uint32_t       white_pixel;
    uint32_t       black_pixel;
    uint32_t       current_input_masks;
    uint16_t       width_in_pixels;
    uint16_t       height_in_pixels;
    uint16_t       width_in_millimeters;
    uint16_t       height_in_millimeters;
    uint16_t       min_installed_maps;
    uint16_t       max_installed_maps;
    xcb_visualid_t root_visual;
    uint8_t        backing_stores;
    uint8_t        save_unders;
    uint8_t        root_depth;
    uint8_t        allowed_depths_len;
} xcb_screen_t;

typedef struct xcb_screen_iterator_t {
    xcb_screen_t *data;
    int           rem;
    int           index;
} xcb_screen_iterator_t;

typedef struct xcb_setup_t xcb_setup_t;

typedef struct xcb_generic_event_t {
    uint8_t  response_type;
    uint8_t  pad0;
    uint16_t sequence;
    uint32_t pad[7];
    uint32_t full_sequence;
} xcb_generic_event_t;

typedef struct xcb_key_press_event_t {
    uint8_t       response_type;
    xcb_keycode_t detail;
    uint16_t      sequence;
    uint32_t      time;
    xcb_window_t  root;
    xcb_window_t  event;
    xcb_window_t  child;
    int16_t       root_x;
    int16_t       root_y;
    int16_t       event_x;
    int16_t       event_y;
    uint16_t      state;
    uint8_t       same_screen;
    uint8_t       pad0;
} xcb_key_press_event_t;

typedef struct xcb_client_message_event_t {
    uint8_t      response_type;
    uint8_t      format;
    uint16_t     sequence;
    xcb_window_t window;
    xcb_atom_t   type;
    union {
        uint8_t  data8[20];
        uint16_t data16[10];
        uint32_t data32[5];
    } data;
} xcb_client_message_event_t;

typedef struct xcb_configure_notify_event_t {
    uint8_t      response_type;
    uint8_t      pad0;
    uint16_t     sequence;
    xcb_window_t event;
    xcb_window_t window;
    xcb_window_t above_sibling;
    int16_t      x;
    int16_t      y;
    uint16_t     width;
    uint16_t     height;
    uint16_t     border_width;
    uint8_t      override_redirect;
    uint8_t      pad1;
} xcb_configure_notify_event_t;

enum {
    BLOOD_XCB_COPY_FROM_PARENT          = 0u,
    BLOOD_XCB_WINDOW_CLASS_INPUT_OUTPUT = 1u,
    BLOOD_XCB_CW_BACK_PIXEL             = 2u,
    BLOOD_XCB_CW_EVENT_MASK             = 2048u,
    BLOOD_XCB_EVENT_MASK_KEY_PRESS      = 1u,
    BLOOD_XCB_EVENT_MASK_KEY_RELEASE    = 2u,
    BLOOD_XCB_EVENT_MASK_BUTTON_PRESS   = 4u,
    BLOOD_XCB_EVENT_MASK_BUTTON_RELEASE = 8u,
    BLOOD_XCB_EVENT_MASK_POINTER_MOTION = 64u,
    BLOOD_XCB_EVENT_MASK_STRUCTURE      = 131072u,
    BLOOD_XCB_EVENT_MASK_FOCUS_CHANGE   = 2097152u,
    BLOOD_XCB_PROP_MODE_REPLACE         = 0u,
    BLOOD_XCB_ATOM_STRING               = 31u,
    BLOOD_XCB_ATOM_WM_NAME              = 39u,
    BLOOD_XCB_ATOM_ATOM                 = 4u,
    BLOOD_XCB_KEY_PRESS                 = 2u,
    BLOOD_XCB_KEY_RELEASE               = 3u,
    BLOOD_XCB_BUTTON_PRESS              = 4u,
    BLOOD_XCB_BUTTON_RELEASE            = 5u,
    BLOOD_XCB_MOTION_NOTIFY             = 6u,
    BLOOD_XCB_FOCUS_IN                  = 9u,
    BLOOD_XCB_FOCUS_OUT                 = 10u,
    BLOOD_XCB_CONFIGURE_NOTIFY          = 22u,
    BLOOD_XCB_CLIENT_MESSAGE            = 33u,
};

typedef VkFlags VkXcbSurfaceCreateFlagsKHR;
typedef struct BloodVkXcbSurfaceCreateInfoKHR {
    VkStructureType            sType;
    const void                *pNext;
    VkXcbSurfaceCreateFlagsKHR flags;
    xcb_connection_t          *connection;
    xcb_window_t               window;
} BloodVkXcbSurfaceCreateInfoKHR;

typedef VkResult (VKAPI_PTR *PFN_blood_vkCreateXcbSurfaceKHR)(
    VkInstance instance,
    const BloodVkXcbSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface
);

struct wl_display;
struct wl_surface;
typedef VkFlags VkWaylandSurfaceCreateFlagsKHR;
typedef struct BloodVkWaylandSurfaceCreateInfoKHR {
    VkStructureType                sType;
    const void                    *pNext;
    VkWaylandSurfaceCreateFlagsKHR flags;
    struct wl_display             *display;
    struct wl_surface             *surface;
} BloodVkWaylandSurfaceCreateInfoKHR;

typedef VkResult (VKAPI_PTR *PFN_blood_vkCreateWaylandSurfaceKHR)(
    VkInstance instance,
    const BloodVkWaylandSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSurfaceKHR *pSurface
);

// ---------------------------------------------------------------------------
// Vulkan dispatch tables (VK_NO_PROTOTYPES)
// ---------------------------------------------------------------------------

#define BLOOD_VK_GLOBAL_FNS(X) \
    X(EnumerateInstanceVersion) \
    X(EnumerateInstanceLayerProperties) \
    X(EnumerateInstanceExtensionProperties) \
    X(CreateInstance)

#define BLOOD_VK_INSTANCE_FNS(X) \
    X(DestroyInstance) \
    X(GetDeviceProcAddr) \
    X(EnumeratePhysicalDevices) \
    X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceFormatProperties) \
    X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(EnumerateDeviceExtensionProperties) \
    X(CreateDevice)

#define BLOOD_VK_DEVICE_FNS(X) \
    X(DestroyDevice) \
    X(DeviceWaitIdle) \
    X(GetDeviceQueue) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) \
    X(GetBufferDeviceAddress) \
    X(CreateImage) \
    X(DestroyImage) \
    X(GetImageMemoryRequirements) \
    X(BindImageMemory) \
    X(CreateImageView) \
    X(DestroyImageView) \
    X(CreateSampler) \
    X(DestroySampler) \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(MapMemory) \
    X(UnmapMemory) \
    X(FlushMappedMemoryRanges) \
    X(InvalidateMappedMemoryRanges) \
    X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) \
    X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) \
    X(CreatePipelineCache) \
    X(DestroyPipelineCache) \
    X(GetPipelineCacheData) \
    X(MergePipelineCaches) \
    X(CreateShaderModule) \
    X(DestroyShaderModule) \
    X(CreateComputePipelines) \
    X(CreateGraphicsPipelines) \
    X(DestroyPipeline) \
    X(CreateCommandPool) \
    X(DestroyCommandPool) \
    X(ResetCommandPool) \
    X(AllocateCommandBuffers) \
    X(FreeCommandBuffers) \
    X(BeginCommandBuffer) \
    X(EndCommandBuffer) \
    X(CmdExecuteCommands) \
    X(CreateSemaphore) \
    X(DestroySemaphore) \
    X(GetSemaphoreCounterValue) \
    X(WaitSemaphores) \
    X(QueueSubmit2) \
    X(CreateQueryPool) \
    X(DestroyQueryPool) \
    X(GetQueryPoolResults) \
    X(CmdResetQueryPool) \
    X(CmdWriteTimestamp2) \
    X(CmdBeginQuery) \
    X(CmdEndQuery) \
    X(CmdPipelineBarrier2) \
    X(CmdCopyBuffer) \
    X(CmdCopyBufferToImage) \
    X(CmdCopyImageToBuffer) \
    X(CmdBlitImage) \
    X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) \
    X(CmdPushConstants) \
    X(CmdDispatch) \
    X(CmdDispatchIndirect) \
    X(CmdBeginRendering) \
    X(CmdEndRendering) \
    X(CmdSetViewport) \
    X(CmdSetScissor) \
    X(CmdBindVertexBuffers) \
    X(CmdBindIndexBuffer) \
    X(CmdDraw) \
    X(CmdDrawIndexed) \
    X(CmdDrawIndirect) \
    X(CmdDrawIndexedIndirect) \
    X(CmdDrawIndexedIndirectCount)

typedef struct BloodVkDispatch {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
#define BLOOD_VK_FIELD(s) PFN_vk##s s;
    BLOOD_VK_GLOBAL_FNS(BLOOD_VK_FIELD)
    BLOOD_VK_INSTANCE_FNS(BLOOD_VK_FIELD)
    BLOOD_VK_DEVICE_FNS(BLOOD_VK_FIELD)
#undef BLOOD_VK_FIELD
    // Optional extension entry points
    PFN_vkCreateDebugUtilsMessengerEXT  CreateDebugUtilsMessengerEXT;
    PFN_vkDestroyDebugUtilsMessengerEXT DestroyDebugUtilsMessengerEXT;
    PFN_vkDestroySurfaceKHR             DestroySurfaceKHR;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR      GetPhysicalDeviceSurfaceSupportKHR;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR      GetPhysicalDeviceSurfaceFormatsKHR;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR GetPhysicalDeviceSurfacePresentModesKHR;
    PFN_blood_vkCreateXcbSurfaceKHR     CreateXcbSurfaceKHR;
    PFN_blood_vkCreateWaylandSurfaceKHR CreateWaylandSurfaceKHR;
    PFN_vkCreateSwapchainKHR            CreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR           DestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR         GetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR           AcquireNextImageKHR;
    PFN_vkQueuePresentKHR               QueuePresentKHR;
    PFN_vkCmdDrawMeshTasksEXT           CmdDrawMeshTasksEXT;
    PFN_vkCmdDrawMeshTasksIndirectEXT   CmdDrawMeshTasksIndirectEXT;
    PFN_vkCreateAccelerationStructureKHR          CreateAccelerationStructureKHR;
    PFN_vkDestroyAccelerationStructureKHR         DestroyAccelerationStructureKHR;
    PFN_vkGetAccelerationStructureBuildSizesKHR   GetAccelerationStructureBuildSizesKHR;
    PFN_vkGetAccelerationStructureDeviceAddressKHR GetAccelerationStructureDeviceAddressKHR;
    PFN_vkCmdBuildAccelerationStructuresKHR       CmdBuildAccelerationStructuresKHR;
} BloodVkDispatch;

// ---------------------------------------------------------------------------
// Internal resource records & generational handle tables
// ---------------------------------------------------------------------------

#define BLOOD_VK_MAX_SAMPLED_SLOTS 4096u
#define BLOOD_VK_MAX_STORAGE_SLOTS 1024u
#define BLOOD_VK_MAX_SAMPLER_SLOTS 256u
#define BLOOD_VK_MAX_TLAS_SLOTS    64u

typedef struct BloodVkFaultBufferMem {
    BloodVkFaultHeader header;
    BloodVkFaultRecord ring[BLOOD_VK_FAULT_RING_SLOTS];
} BloodVkFaultBufferMem;

static_assert(sizeof(BloodVkFaultBufferMem) == 64u + 16u * 48u, "BloodVkFaultBufferMem must be 832 bytes");
static_assert(offsetof(BloodVkFaultBufferMem, ring) == 64u, "FaultBufferMem.ring offset");
static_assert(sizeof(VkAccelerationStructureInstanceKHR) == 64u, "VkAccelerationStructureInstanceKHR must be 64 bytes");
static_assert(offsetof(VkAccelerationStructureInstanceKHR, accelerationStructureReference) == 56u, "VkASInstance ref offset");

typedef struct BloodVkBuffer {
    uint32_t       gen;
    bool           alive;
    VkBuffer       buffer;
    VkDeviceMemory memory;
    uint64_t       size;
    uint64_t       alloc_bytes;
    uint64_t       device_addr;
    uint32_t       usage;
    uint32_t       memory_kind;
    void          *mapped;
    bool           host_coherent;
} BloodVkBuffer;

typedef struct BloodVkTexture {
    uint32_t              gen;
    bool                  alive;
    VkImage               image;
    VkDeviceMemory        memory;
    VkImageView           view;
    VkImageView           att_view;
    VkFormat              vk_format;
    VkImageAspectFlags    aspect;
    uint32_t              width;
    uint32_t              height;
    uint32_t              format;
    uint32_t              usage;
    uint32_t              mip_levels;
    uint32_t              samples;
    uint64_t              alloc_bytes;
    uint32_t              sampled_slot;
    uint32_t              storage_slot;
    VkImageLayout         layout;
    VkPipelineStageFlags2 last_stage;
    VkAccessFlags2        last_access;
} BloodVkTexture;

typedef struct BloodVkSampler {
    uint32_t  gen;
    bool      alive;
    VkSampler sampler;
    uint32_t  slot;
} BloodVkSampler;

typedef struct BloodVkBlas {
    uint32_t                     gen;
    bool                         alive;
    VkAccelerationStructureKHR   as;
    VkBuffer                     buffer;
    VkDeviceMemory               memory;
    uint64_t                     alloc_bytes;
    uint64_t                     device_addr;
    uint32_t                     primitive_count;
    VkBuildAccelerationStructureFlagsKHR build_flags;
    bool                         opaque;
    bool                         allow_update;
} BloodVkBlas;

typedef struct BloodVkTlas {
    uint32_t                     gen;
    bool                         alive;
    VkAccelerationStructureKHR   as;
    VkBuffer                     buffer;
    VkDeviceMemory               memory;
    uint64_t                     alloc_bytes;
    uint64_t                     device_addr;
    VkBuffer                     scratch_buffer;
    VkDeviceMemory               scratch_memory;
    uint64_t                     scratch_alloc_bytes;
    uint64_t                     scratch_aligned_addr;
    uint32_t                     slot;
    uint32_t                     instance_count;
    VkBuildAccelerationStructureFlagsKHR build_flags;
    bool                         allow_update;
} BloodVkTlas;

typedef struct BloodVkShader {
    uint32_t       gen;
    bool           alive;
    VkShaderModule module;
} BloodVkShader;

typedef struct BloodVkPipeline {
    uint32_t   gen;
    bool       alive;
    bool       is_compute;
    bool       is_mesh;
    VkPipeline pipeline;
    uint32_t   push_bytes;
    uint32_t   color_format;
    bool       has_depth;
    uint32_t   depth_format;
    uint32_t   samples;
} BloodVkPipeline;

enum {
    BLOOD_ENC_OPEN = 0,
    BLOOD_ENC_COMPUTE = 1,
    BLOOD_ENC_RENDER = 2,
    BLOOD_ENC_FINISHED = 3,
    BLOOD_ENC_SUBMITTED = 4,
};

typedef struct BloodVkEncoder {
    uint32_t        gen;
    bool            alive;
    uint32_t        state;
    uint32_t        queue_kind;
    uint32_t        queue_family;
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkQueryPool     ts_pool;
    VkQueryPool     stats_pool;
    uint32_t        stats_count; // 0, 1 (compute-only), or 7 (graphics+compute)
    bool            ts_written;
    bool            stats_written;
    bool            stats_active;
    bool            has_pipe;
    uint32_t        render_width;
    uint32_t        render_height;
    uint64_t        render_color_handle;
    uint64_t        render_depth_handle;
    uint64_t        submit_serial;
    VkCommandPool  *sec_pools;
    uint32_t        sec_pool_count;
} BloodVkEncoder;

typedef struct BloodVkSlotPool {
    uint32_t *free_stack;
    uint32_t  free_top;
    uint32_t  next_fresh;
    uint32_t  capacity;
} BloodVkSlotPool;

typedef struct BloodVkDevice {
    pthread_mutex_t mu;
    void           *vk_lib;
    BloodVkDispatch vk;
    VkInstance      instance;
    VkDebugUtilsMessengerEXT debug_messenger;
    VkPhysicalDevice phys_device;
    VkDevice         device;
    uint64_t         device_gen;
    bool             device_lost;

    char             device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    BloodVkCaps      caps;
    VkPhysicalDeviceMemoryProperties mem_props;
    bool             has_pipeline_stats;
    bool             has_inherited_queries;
    bool             has_fill_mode_non_solid;
    bool             has_anisotropy;
    bool             has_frag_stores_atomics;
    bool             has_vert_stores_atomics;
    float            max_sampler_anisotropy;
    bool             has_swapchain_ext;
    bool             has_xcb_surface_ext;
    bool             has_wayland_surface_ext;
    uint32_t         subgroup_size;
    uint32_t         subgroup_ops_mask;
    uint32_t         subgroup_stages_mask;
    bool             has_task_shader;
    bool             has_int64_atomics;
    bool             has_storage_buf_16;
    bool             has_push_16;
    bool             has_tlas_update_after_bind;
    uint32_t         as_scratch_align;

    uint32_t gfx_family;
    uint32_t compute_family;
    uint32_t transfer_family;
    uint32_t unique_families[3];
    uint32_t unique_family_count;
    bool     family_has_ts[3];       // indexed by QueueKind (0=gfx, 1=compute, 2=transfer)
    uint32_t family_stats_mode[3];   // 0=none, 1=compute-only, 7=graphics+compute
    VkQueue  queues[3];              // indexed by QueueKind

    VkDescriptorSetLayout bindless_set_layout;
    VkDescriptorPool      bindless_pool;
    VkDescriptorSet       bindless_set;
    VkPipelineLayout      pipeline_layout;
    VkPipelineCache       pipeline_cache;
    BloodVkSlotPool       sampled_slots;
    BloodVkSlotPool       storage_slots;
    BloodVkSlotPool       sampler_slots;
    BloodVkSlotPool       tlas_slots;

    VkSemaphore timeline_sem;
    uint64_t    next_timeline_value;

    // Built-in host-readback BDA fault buffer
    VkBuffer       fault_buf;
    VkDeviceMemory fault_mem;
    void          *fault_mapped;
    uint64_t       fault_addr;
    uint64_t       fault_alloc_bytes;
    bool           fault_coherent;

    // Validation counters (atomic because messenger callback can fire from any thread)
    _Atomic uint64_t validation_errors;
    _Atomic uint64_t validation_warnings;

    // VRAM accounting
    BloodVkVramStats vram;
    BloodVkPassStats last_stats;

    // Resource tables
    BloodVkBuffer   *buffers;
    uint32_t         buffers_cap;
    BloodVkTexture  *textures;
    uint32_t         textures_cap;
    BloodVkSampler  *samplers;
    uint32_t         samplers_cap;
    BloodVkShader   *shaders;
    uint32_t         shaders_cap;
    BloodVkPipeline *pipelines;
    uint32_t         pipelines_cap;
    BloodVkEncoder  *encoders;
    uint32_t         encoders_cap;
    BloodVkBlas     *blases;
    uint32_t         blases_cap;
    BloodVkTlas     *tlases;
    uint32_t         tlases_cap;
} BloodVkDevice;

// ---------------------------------------------------------------------------
// Handle packing helpers
// ---------------------------------------------------------------------------

static inline uint64_t pack_handle(uint32_t slot, uint32_t gen) {
    return ((uint64_t)gen << 32u) | (uint64_t)(slot + 1u);
}

static inline bool unpack_handle(uint64_t h, uint32_t *out_slot, uint32_t *out_gen) {
    if (h == 0u) return false;
    uint32_t low = (uint32_t)(h & 0xFFFFFFFFu);
    if (low == 0u) return false;
    *out_slot = low - 1u;
    *out_gen = (uint32_t)(h >> 32u);
    return true;
}

static inline BloodVkDevice *dev_from_u64(uint64_t dev_h) {
    return (BloodVkDevice *)(uintptr_t)dev_h;
}

static inline uint32_t next_gen(uint32_t g) {
    uint32_t n = g + 1u;
    return n == 0u ? 1u : n;
}

static bool slot_pool_init(BloodVkSlotPool *p, uint32_t capacity) {
    p->free_stack = (uint32_t *)calloc(capacity, sizeof(uint32_t));
    if (!p->free_stack) return false;
    p->free_top = 0u;
    p->next_fresh = 0u;
    p->capacity = capacity;
    return true;
}

static void slot_pool_destroy(BloodVkSlotPool *p) {
    free(p->free_stack);
    p->free_stack = nullptr;
    p->free_top = 0u;
    p->next_fresh = 0u;
    p->capacity = 0u;
}

static uint32_t slot_pool_alloc(BloodVkSlotPool *p) {
    if (p->free_top > 0u) {
        return p->free_stack[--p->free_top];
    }
    if (p->next_fresh < p->capacity) {
        return p->next_fresh++;
    }
    return BLOOD_VK_INVALID_SLOT;
}

static void slot_pool_free(BloodVkSlotPool *p, uint32_t slot) {
    if (slot == BLOOD_VK_INVALID_SLOT || slot >= p->capacity) return;
    if (p->free_top < p->capacity) {
        p->free_stack[p->free_top++] = slot;
    }
}

static void vram_add_buffer(BloodVkDevice *dev, uint64_t bytes) {
    dev->vram.buffer_bytes += bytes;
    dev->vram.live_bytes += bytes;
    if (dev->vram.live_bytes > dev->vram.peak_bytes) {
        dev->vram.peak_bytes = dev->vram.live_bytes;
    }
}

static void vram_sub_buffer(BloodVkDevice *dev, uint64_t bytes) {
    dev->vram.buffer_bytes = (dev->vram.buffer_bytes >= bytes) ? (dev->vram.buffer_bytes - bytes) : 0u;
    dev->vram.live_bytes = (dev->vram.live_bytes >= bytes) ? (dev->vram.live_bytes - bytes) : 0u;
}

static void vram_add_texture(BloodVkDevice *dev, uint64_t bytes) {
    dev->vram.texture_bytes += bytes;
    dev->vram.live_bytes += bytes;
    if (dev->vram.live_bytes > dev->vram.peak_bytes) {
        dev->vram.peak_bytes = dev->vram.live_bytes;
    }
}

static void vram_sub_texture(BloodVkDevice *dev, uint64_t bytes) {
    dev->vram.texture_bytes = (dev->vram.texture_bytes >= bytes) ? (dev->vram.texture_bytes - bytes) : 0u;
    dev->vram.live_bytes = (dev->vram.live_bytes >= bytes) ? (dev->vram.live_bytes - bytes) : 0u;
}

// ---------------------------------------------------------------------------
// Format & Enum conversions
// ---------------------------------------------------------------------------

static bool map_texture_format(uint32_t fmt, VkFormat *out_vk, VkImageAspectFlags *out_aspect) {
    *out_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    switch (fmt) {
        case BLOOD_VK_FMT_R8_UNORM:         *out_vk = VK_FORMAT_R8_UNORM; return true;
        case BLOOD_VK_FMT_RG8_UINT:         *out_vk = VK_FORMAT_R8G8_UINT; return true;
        case BLOOD_VK_FMT_R16_FLOAT:        *out_vk = VK_FORMAT_R16_SFLOAT; return true;
        case BLOOD_VK_FMT_RGBA8_UNORM:      *out_vk = VK_FORMAT_R8G8B8A8_UNORM; return true;
        case BLOOD_VK_FMT_RGBA8_UNORM_SRGB: *out_vk = VK_FORMAT_R8G8B8A8_SRGB; return true;
        case BLOOD_VK_FMT_BGRA8_UNORM:      *out_vk = VK_FORMAT_B8G8R8A8_UNORM; return true;
        case BLOOD_VK_FMT_BGRA8_UNORM_SRGB: *out_vk = VK_FORMAT_B8G8R8A8_SRGB; return true;
        case BLOOD_VK_FMT_RGBA16_FLOAT:     *out_vk = VK_FORMAT_R16G16B16A16_SFLOAT; return true;
        case BLOOD_VK_FMT_RGBA32_FLOAT:     *out_vk = VK_FORMAT_R32G32B32A32_SFLOAT; return true;
        case BLOOD_VK_FMT_DEPTH32_FLOAT:
            *out_vk = VK_FORMAT_D32_SFLOAT;
            *out_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            return true;
        default:
            return false;
    }
}

static VkAttachmentLoadOp map_load_op(uint32_t op) {
    switch (op) {
        case BLOOD_VK_LOAD_LOAD:      return VK_ATTACHMENT_LOAD_OP_LOAD;
        case BLOOD_VK_LOAD_CLEAR:     return VK_ATTACHMENT_LOAD_OP_CLEAR;
        default:                      return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
}

static VkAttachmentStoreOp map_store_op(uint32_t op) {
    return (op == BLOOD_VK_STORE_STORE) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
}

static VkCullModeFlags map_cull_mode(uint32_t cull) {
    switch (cull) {
        case BLOOD_VK_CULL_FRONT: return VK_CULL_MODE_FRONT_BIT;
        case BLOOD_VK_CULL_BACK:  return VK_CULL_MODE_BACK_BIT;
        default:                  return VK_CULL_MODE_NONE;
    }
}

static VkCompareOp map_compare_op(uint32_t cmp) {
    switch (cmp) {
        case BLOOD_VK_CMP_NEVER:         return VK_COMPARE_OP_NEVER;
        case BLOOD_VK_CMP_LESS:          return VK_COMPARE_OP_LESS;
        case BLOOD_VK_CMP_EQUAL:         return VK_COMPARE_OP_EQUAL;
        case BLOOD_VK_CMP_LESS_EQUAL:    return VK_COMPARE_OP_LESS_OR_EQUAL;
        case BLOOD_VK_CMP_GREATER:       return VK_COMPARE_OP_GREATER;
        case BLOOD_VK_CMP_NOT_EQUAL:     return VK_COMPARE_OP_NOT_EQUAL;
        case BLOOD_VK_CMP_GREATER_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default:                         return VK_COMPARE_OP_ALWAYS;
    }
}

static VkFilter map_filter(uint32_t f) {
    return (f == BLOOD_VK_FILTER_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

static VkSamplerMipmapMode map_mip_filter(uint32_t f) {
    return (f == BLOOD_VK_FILTER_NEAREST) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
}

static VkSamplerAddressMode map_address_mode(uint32_t a) {
    switch (a) {
        case BLOOD_VK_ADDR_CLAMP_TO_EDGE:   return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case BLOOD_VK_ADDR_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default:                            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static int32_t map_vk_result(BloodVkDevice *dev, VkResult res, int32_t fallback_err) {
    if (res == VK_SUCCESS) return BLOOD_VK_OK;
    if (res == VK_ERROR_DEVICE_LOST) {
        if (dev) dev->device_lost = true;
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (res == VK_ERROR_OUT_OF_HOST_MEMORY || res == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    return fallback_err;
}

// ---------------------------------------------------------------------------
// Memory type selection
// ---------------------------------------------------------------------------

static bool find_mem_type(
    const VkPhysicalDeviceMemoryProperties *props,
    uint32_t type_bits,
    VkMemoryPropertyFlags required,
    VkMemoryPropertyFlags forbidden,
    uint32_t *out_idx
) {
    for (uint32_t i = 0u; i < props->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) == 0u) continue;
        VkMemoryPropertyFlags f = props->memoryTypes[i].propertyFlags;
        if ((f & required) == required && (f & forbidden) == 0u) {
            *out_idx = i;
            return true;
        }
    }
    return false;
}

static bool select_buffer_memory(
    const BloodVkDevice *dev,
    uint32_t type_bits,
    uint32_t memory_kind,
    uint32_t usage,
    uint32_t *out_idx,
    bool *out_host_visible,
    bool *out_coherent
) {
    const VkPhysicalDeviceMemoryProperties *mp = &dev->mem_props;
    uint32_t idx = 0u;
    bool found = false;
    bool want_map = (usage & (BLOOD_VK_BUF_MAP_WRITE | BLOOD_VK_BUF_MAP_READ)) != 0u;

    if (memory_kind == BLOOD_VK_MEM_HOST_READBACK) {
        found = find_mem_type(mp, type_bits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u, &idx);
        if (!found) {
            found = find_mem_type(mp, type_bits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, &idx);
        }
        if (!found) {
            found = find_mem_type(mp, type_bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u, &idx);
        }
    } else if (memory_kind == BLOOD_VK_MEM_HOST_UPLOAD) {
        // Prefer ReBAR (DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT) when available.
        found = find_mem_type(mp, type_bits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, &idx);
        if (!found) {
            found = find_mem_type(mp, type_bits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, &idx);
        }
        if (!found) {
            found = find_mem_type(mp, type_bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u, &idx);
        }
    } else {
        // DeviceLocal or TransientTile
        if (want_map) {
            // ReBAR / UMA fast path when caller combines MAP_WRITE/MAP_READ with DeviceLocal
            found = find_mem_type(mp, type_bits,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, &idx);
        }
        if (!found) {
            // Prefer pure DEVICE_LOCAL (non-host-visible) so we preserve small BAR apertures
            found = find_mem_type(mp, type_bits,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &idx);
        }
        if (!found) {
            found = find_mem_type(mp, type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, &idx);
        }
        if (!found) {
            found = find_mem_type(mp, type_bits, 0u, 0u, &idx);
        }
    }

    if (!found) return false;
    VkMemoryPropertyFlags flags = mp->memoryTypes[idx].propertyFlags;
    *out_idx = idx;
    *out_host_visible = (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u;
    *out_coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
    return true;
}

// ---------------------------------------------------------------------------
// Debug Utils validation messenger
// ---------------------------------------------------------------------------

static VKAPI_ATTR VkBool32 VKAPI_CALL blood_vk_debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT *cb_data,
    void *user_data
) {
    BloodVkDevice *dev = (BloodVkDevice *)user_data;
    const char *msg = (cb_data && cb_data->pMessage) ? cb_data->pMessage : "(no message)";
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0u) {
        if (dev) atomic_fetch_add_explicit(&dev->validation_errors, 1u, memory_order_relaxed);
        fprintf(stderr, "[gpu.vulkan ERROR] %s\n", msg);
    } else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0u &&
               (type & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        if (dev) atomic_fetch_add_explicit(&dev->validation_warnings, 1u, memory_order_relaxed);
        fprintf(stderr, "[gpu.vulkan WARNING] %s\n", msg);
    }
    return VK_FALSE;
}

// ---------------------------------------------------------------------------
// Generic table slot lookup / growth helpers
// ---------------------------------------------------------------------------

#define BLOOD_TABLE_LOOKUP(arr, cap, handle, out_ptr) \
    do { \
        uint32_t _s = 0u, _g = 0u; \
        if (!unpack_handle((handle), &_s, &_g) || _s >= (cap) || !(arr)[_s].alive || (arr)[_s].gen != _g) { \
            (out_ptr) = nullptr; \
        } else { \
            (out_ptr) = &(arr)[_s]; \
        } \
    } while (0)

#define BLOOD_TABLE_ALLOC(arr, cap, elem_type, out_slot, ok) \
    do { \
        (ok) = false; \
        for (uint32_t _i = 0u; _i < (cap); _i++) { \
            if (!(arr)[_i].alive) { \
                (out_slot) = _i; \
                (ok) = true; \
                break; \
            } \
        } \
        if (!(ok)) { \
            uint32_t _new_cap = (cap) == 0u ? 32u : (cap) * 2u; \
            elem_type *_new_arr = (elem_type *)realloc((arr), (size_t)_new_cap * sizeof(elem_type)); \
            if (_new_arr) { \
                memset(_new_arr + (cap), 0, (size_t)(_new_cap - (cap)) * sizeof(elem_type)); \
                (out_slot) = (cap); \
                (arr) = _new_arr; \
                (cap) = _new_cap; \
                (ok) = true; \
            } \
        } \
    } while (0)

// ---------------------------------------------------------------------------
// Synchronization2 barrier helpers
// ---------------------------------------------------------------------------

static void vk_memory_barrier(
    BloodVkDevice *dev,
    VkCommandBuffer cmd,
    VkPipelineStageFlags2 src_stage,
    VkAccessFlags2 src_access,
    VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access
) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &mb,
    };
    dev->vk.CmdPipelineBarrier2(cmd, &dep);
}

static bool encoder_is_transfer_only(const BloodVkDevice *dev, const BloodVkEncoder *enc) {
    return enc->queue_kind == BLOOD_VK_QUEUE_TRANSFER &&
           dev->transfer_family != dev->gfx_family &&
           dev->transfer_family != dev->compute_family;
}

static void vk_transition_texture_ex(
    BloodVkDevice *dev,
    VkCommandBuffer cmd,
    BloodVkTexture *tex,
    VkImageLayout new_layout,
    VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access,
    bool transfer_only_queue
) {
    VkImageLayout old_layout = tex->layout;
    VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    VkAccessFlags2 src_access = VK_ACCESS_2_NONE;
    if (old_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        if (transfer_only_queue) {
            const VkPipelineStageFlags2 xfer_stages =
                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT |
                VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                VK_PIPELINE_STAGE_2_COPY_BIT |
                VK_PIPELINE_STAGE_2_BLIT_BIT |
                VK_PIPELINE_STAGE_2_CLEAR_BIT |
                VK_PIPELINE_STAGE_2_RESOLVE_BIT |
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            const VkAccessFlags2 xfer_access =
                VK_ACCESS_2_TRANSFER_READ_BIT |
                VK_ACCESS_2_TRANSFER_WRITE_BIT |
                VK_ACCESS_2_MEMORY_READ_BIT |
                VK_ACCESS_2_MEMORY_WRITE_BIT;
            src_stage = (tex->last_stage & xfer_stages);
            src_access = (tex->last_access & xfer_access);
            if (src_stage == 0u) {
                src_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
                src_access = VK_ACCESS_2_NONE;
            }
        } else {
            src_stage = tex->last_stage ? tex->last_stage : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            src_access = tex->last_access;
        }
    }
    VkImageMemoryBarrier2 imb = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex->image,
        .subresourceRange = {
            .aspectMask = tex->aspect,
            .baseMipLevel = 0u,
            .levelCount = tex->mip_levels,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1u,
        .pImageMemoryBarriers = &imb,
    };
    dev->vk.CmdPipelineBarrier2(cmd, &dep);
    tex->layout = new_layout;
    tex->last_stage = dst_stage;
    tex->last_access = dst_access;
}

static void vk_transition_texture(
    BloodVkDevice *dev,
    VkCommandBuffer cmd,
    BloodVkTexture *tex,
    VkImageLayout new_layout,
    VkPipelineStageFlags2 dst_stage,
    VkAccessFlags2 dst_access
) {
    vk_transition_texture_ex(dev, cmd, tex, new_layout, dst_stage, dst_access, false);
}

// ---------------------------------------------------------------------------
// Encoder teardown & completed submission harvesting
// ---------------------------------------------------------------------------

static void harvest_encoder_stats(BloodVkDevice *dev, BloodVkEncoder *enc) {
    BloodVkPassStats st = {0};
    bool got_any = false;

    if (enc->ts_written && enc->ts_pool != VK_NULL_HANDLE) {
        uint64_t ts[2] = {0u, 0u};
        VkResult r = dev->vk.GetQueryPoolResults(
            dev->device, enc->ts_pool, 0u, 2u, sizeof(ts), ts, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT
        );
        if (r == VK_SUCCESS && ts[1] >= ts[0]) {
            double delta = (double)(ts[1] - ts[0]) * (double)dev->caps.timestamp_period_ns;
            st.gpu_ns = (delta >= 0.0) ? (uint64_t)delta : 0u;
            got_any = true;
        }
    }

    if (enc->stats_written && enc->stats_pool != VK_NULL_HANDLE && enc->stats_count > 0u) {
        uint64_t vals[7] = {0};
        VkResult r = dev->vk.GetQueryPoolResults(
            dev->device, enc->stats_pool, 0u, 1u,
            (size_t)enc->stats_count * sizeof(uint64_t), vals,
            (size_t)enc->stats_count * sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT
        );
        if (r == VK_SUCCESS) {
            if (enc->stats_count == 1u) {
                st.compute_invocations = vals[0];
            } else if (enc->stats_count == 7u) {
                st.input_vertices = vals[0];
                st.input_primitives = vals[1];
                st.vertex_invocations = vals[2];
                st.clipping_invocations = vals[3];
                st.clipping_primitives = vals[4];
                st.fragment_invocations = vals[5];
                st.compute_invocations = vals[6];
            }
            got_any = true;
        }
    }

    if (got_any) {
        dev->last_stats = st;
    }
}

static void destroy_encoder_slot(BloodVkDevice *dev, BloodVkEncoder *enc) {
    if (!enc->alive) return;
    if (enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.DestroyQueryPool(dev->device, enc->stats_pool, nullptr);
    }
    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.DestroyQueryPool(dev->device, enc->ts_pool, nullptr);
    }
    if (enc->sec_pools) {
        for (uint32_t i = 0u; i < enc->sec_pool_count; i++) {
            if (enc->sec_pools[i] != VK_NULL_HANDLE) {
                dev->vk.DestroyCommandPool(dev->device, enc->sec_pools[i], nullptr);
            }
        }
        free(enc->sec_pools);
    }
    if (enc->pool != VK_NULL_HANDLE) {
        dev->vk.DestroyCommandPool(dev->device, enc->pool, nullptr);
    }
    uint32_t g = next_gen(enc->gen);
    memset(enc, 0, sizeof(*enc));
    enc->gen = g;
}

static void reclaim_completed_encoders_locked(BloodVkDevice *dev, uint64_t completed_val) {
    for (uint32_t i = 0u; i < dev->encoders_cap; i++) {
        BloodVkEncoder *enc = &dev->encoders[i];
        if (enc->alive && enc->state == BLOOD_ENC_SUBMITTED && enc->submit_serial <= completed_val) {
            harvest_encoder_stats(dev, enc);
            destroy_encoder_slot(dev, enc);
        }
    }
}

// ---------------------------------------------------------------------------
// Extension & Layer discovery helpers
// ---------------------------------------------------------------------------

static bool has_instance_layer(const VkLayerProperties *layers, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; i++) {
        if (strcmp(layers[i].layerName, name) == 0) return true;
    }
    return false;
}

static bool has_extension(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static bool env_flag_override(const char *env_name, bool default_val) {
    const char *v = getenv(env_name);
    if (!v || v[0] == '\0') return default_val;
    if (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "TRUE") == 0) return true;
    if (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 || strcmp(v, "FALSE") == 0) return false;
    return default_val;
}

// ---------------------------------------------------------------------------
// Device creation & teardown
// ---------------------------------------------------------------------------

static bool create_fault_buffer(BloodVkDevice *dev) {
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(BloodVkFaultBufferMem),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = (dev->unique_family_count >= 2u) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = (dev->unique_family_count >= 2u) ? dev->unique_family_count : 0u,
        .pQueueFamilyIndices = (dev->unique_family_count >= 2u) ? dev->unique_families : nullptr,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (dev->vk.CreateBuffer(dev->device, &bci, nullptr, &buf) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr = {0};
    dev->vk.GetBufferMemoryRequirements(dev->device, buf, &mr);

    uint32_t mem_idx = 0u;
    bool host_vis = false;
    bool coherent = false;
    if (!select_buffer_memory(dev, mr.memoryTypeBits, BLOOD_VK_MEM_HOST_READBACK,
                              BLOOD_VK_BUF_MAP_READ | BLOOD_VK_BUF_MAP_WRITE | BLOOD_VK_BUF_STORAGE,
                              &mem_idx, &host_vis, &coherent) || !host_vis) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return false;
    }

    VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags_info,
        .allocationSize = mr.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (dev->vk.AllocateMemory(dev->device, &mai, nullptr, &mem) != VK_SUCCESS) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return false;
    }
    if (dev->vk.BindBufferMemory(dev->device, buf, mem, 0u) != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return false;
    }
    void *mapped = nullptr;
    if (dev->vk.MapMemory(dev->device, mem, 0u, sizeof(BloodVkFaultBufferMem), 0u, &mapped) != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return false;
    }

    VkBufferDeviceAddressInfo bda_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buf,
    };
    uint64_t addr = dev->vk.GetBufferDeviceAddress(dev->device, &bda_info);
    if (addr == 0u) {
        dev->vk.UnmapMemory(dev->device, mem);
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return false;
    }

    dev->fault_buf = buf;
    dev->fault_mem = mem;
    dev->fault_mapped = mapped;
    dev->fault_addr = addr;
    dev->fault_alloc_bytes = mr.size;
    dev->fault_coherent = coherent;
    vram_add_buffer(dev, mr.size);

    BloodVkFaultBufferMem *fb = (BloodVkFaultBufferMem *)mapped;
    memset(fb, 0, sizeof(*fb));
    fb->header.winning_key = UINT64_MAX;
    fb->header.primary.key = UINT64_MAX;
    for (uint32_t i = 0u; i < BLOOD_VK_FAULT_RING_SLOTS; i++) {
        fb->ring[i].key = UINT64_MAX;
    }
    if (!coherent) {
        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = mem,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        dev->vk.FlushMappedMemoryRanges(dev->device, 1u, &rng);
    }
    return true;
}

static bool create_bindless_layout(BloodVkDevice *dev) {
    uint32_t sampled_count = BLOOD_VK_MAX_SAMPLED_SLOTS;
    uint32_t storage_count = BLOOD_VK_MAX_STORAGE_SLOTS;
    uint32_t sampler_count = BLOOD_VK_MAX_SAMPLER_SLOTS;
    uint32_t tlas_count    = BLOOD_VK_MAX_TLAS_SLOTS;
    bool use_tlas = (dev->caps.ray_query != 0u);

    if (!slot_pool_init(&dev->sampled_slots, sampled_count) ||
        !slot_pool_init(&dev->storage_slots, storage_count) ||
        !slot_pool_init(&dev->sampler_slots, sampler_count) ||
        (use_tlas && !slot_pool_init(&dev->tlas_slots, tlas_count))) {
        return false;
    }

    VkDescriptorSetLayoutBinding bindings[4] = {
        {
            .binding = 0u,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = sampled_count,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
        {
            .binding = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = storage_count,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
        {
            .binding = 2u,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
            .descriptorCount = sampler_count,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
        {
            .binding = 3u,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            .descriptorCount = tlas_count,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
    };
    VkDescriptorBindingFlags tlas_bflags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        (dev->has_tlas_update_after_bind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0u);
    VkDescriptorBindingFlags bflags[4] = {
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        tlas_bflags,
    };
    uint32_t binding_count = use_tlas ? 4u : 3u;
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = binding_count,
        .pBindingFlags = bflags,
    };
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = binding_count,
        .pBindings = bindings,
    };
    if (dev->vk.CreateDescriptorSetLayout(dev->device, &dsl_ci, nullptr, &dev->bindless_set_layout) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorPoolSize pool_sizes[4] = {
        { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,              .descriptorCount = sampled_count },
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,              .descriptorCount = storage_count },
        { .type = VK_DESCRIPTOR_TYPE_SAMPLER,                    .descriptorCount = sampler_count },
        { .type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .descriptorCount = tlas_count },
    };
    VkDescriptorPoolCreateInfo dp_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1u,
        .poolSizeCount = binding_count,
        .pPoolSizes = pool_sizes,
    };
    if (dev->vk.CreateDescriptorPool(dev->device, &dp_ci, nullptr, &dev->bindless_pool) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorSetAllocateInfo ds_ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dev->bindless_pool,
        .descriptorSetCount = 1u,
        .pSetLayouts = &dev->bindless_set_layout,
    };
    if (dev->vk.AllocateDescriptorSets(dev->device, &ds_ai, &dev->bindless_set) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pc_range = {
        .stageFlags = VK_SHADER_STAGE_ALL,
        .offset = 0u,
        .size = BLOOD_VK_MAX_PUSH_BYTES,
    };
    VkPipelineLayoutCreateInfo pl_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1u,
        .pSetLayouts = &dev->bindless_set_layout,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    };
    if (dev->vk.CreatePipelineLayout(dev->device, &pl_ci, nullptr, &dev->pipeline_layout) != VK_SUCCESS) {
        return false;
    }
    return true;
}

int32_t blood_vk_create_device(const BloodVkConfig *cfg, uint64_t *out_dev) {
    if (!cfg || !out_dev) return BLOOD_VK_ERR_INVALID_DESC;
    *out_dev = 0u;

    BloodVkDevice *dev = (BloodVkDevice *)calloc(1u, sizeof(BloodVkDevice));
    if (!dev) return BLOOD_VK_ERR_OUT_OF_MEMORY;
    pthread_mutex_init(&dev->mu, nullptr);
    dev->device_gen = 1u;

    dev->vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!dev->vk_lib) {
        dev->vk_lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!dev->vk_lib) {
        pthread_mutex_destroy(&dev->mu);
        free(dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

    dev->vk.GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(dev->vk_lib, "vkGetInstanceProcAddr");
    if (!dev->vk.GetInstanceProcAddr) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

#define LOAD_GLOBAL(s) \
    dev->vk.s = (PFN_vk##s)dev->vk.GetInstanceProcAddr(VK_NULL_HANDLE, "vk" #s); \
    if (!dev->vk.s) { blood_vk_destroy_device((uint64_t)(uintptr_t)dev); return BLOOD_VK_ERR_NO_DEVICE; }
    BLOOD_VK_GLOBAL_FNS(LOAD_GLOBAL)
#undef LOAD_GLOBAL

    uint32_t api_ver = 0u;
    if (dev->vk.EnumerateInstanceVersion(&api_ver) != VK_SUCCESS || api_ver < VK_API_VERSION_1_3) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

    bool want_validation = env_flag_override("BLOOD_GPU_VALIDATION", cfg->enable_validation != 0u);
    bool want_software = env_flag_override("BLOOD_GPU_SOFTWARE", cfg->prefer_software != 0u);

    uint32_t layer_count = 0u;
    dev->vk.EnumerateInstanceLayerProperties(&layer_count, nullptr);
    VkLayerProperties *layers = layer_count ? (VkLayerProperties *)calloc(layer_count, sizeof(VkLayerProperties)) : nullptr;
    if (layer_count && layers) {
        dev->vk.EnumerateInstanceLayerProperties(&layer_count, layers);
    }

    uint32_t ext_count = 0u;
    dev->vk.EnumerateInstanceExtensionProperties(nullptr, &ext_count, nullptr);
    VkExtensionProperties *exts = ext_count ? (VkExtensionProperties *)calloc(ext_count, sizeof(VkExtensionProperties)) : nullptr;
    if (ext_count && exts) {
        dev->vk.EnumerateInstanceExtensionProperties(nullptr, &ext_count, exts);
    }

    const char *enabled_layers[2];
    uint32_t enabled_layer_count = 0u;
    const char *enabled_exts[8];
    uint32_t enabled_ext_count = 0u;

    bool use_validation = want_validation &&
        layers && has_instance_layer(layers, layer_count, "VK_LAYER_KHRONOS_validation");
    bool use_debug_utils = use_validation &&
        exts && has_extension(exts, ext_count, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    if (use_validation) {
        enabled_layers[enabled_layer_count++] = "VK_LAYER_KHRONOS_validation";
    }
    if (use_debug_utils) {
        enabled_exts[enabled_ext_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    }
    bool has_surface = exts && has_extension(exts, ext_count, "VK_KHR_surface");
    if (has_surface) {
        enabled_exts[enabled_ext_count++] = "VK_KHR_surface";
        if (has_extension(exts, ext_count, "VK_KHR_xcb_surface")) {
            enabled_exts[enabled_ext_count++] = "VK_KHR_xcb_surface";
            dev->has_xcb_surface_ext = true;
        }
        if (has_extension(exts, ext_count, "VK_KHR_wayland_surface")) {
            enabled_exts[enabled_ext_count++] = "VK_KHR_wayland_surface";
            dev->has_wayland_surface_ext = true;
        }
    }
    free(layers);
    free(exts);

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "blood-gpu",
        .applicationVersion = VK_MAKE_VERSION(0, 1, 0),
        .pEngineName = "blood-gpu.vulkan",
        .engineVersion = VK_MAKE_VERSION(0, 1, 0),
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkDebugUtilsMessengerCreateInfoEXT dbg_ci = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = blood_vk_debug_callback,
        .pUserData = dev,
    };
    VkInstanceCreateInfo inst_ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = use_debug_utils ? &dbg_ci : nullptr,
        .pApplicationInfo = &app_info,
        .enabledLayerCount = enabled_layer_count,
        .ppEnabledLayerNames = enabled_layers,
        .enabledExtensionCount = enabled_ext_count,
        .ppEnabledExtensionNames = enabled_exts,
    };
    if (dev->vk.CreateInstance(&inst_ci, nullptr, &dev->instance) != VK_SUCCESS) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

#define LOAD_INST(s) \
    dev->vk.s = (PFN_vk##s)dev->vk.GetInstanceProcAddr(dev->instance, "vk" #s); \
    if (!dev->vk.s) { blood_vk_destroy_device((uint64_t)(uintptr_t)dev); return BLOOD_VK_ERR_NO_DEVICE; }
    BLOOD_VK_INSTANCE_FNS(LOAD_INST)
#undef LOAD_INST

    if (use_debug_utils) {
        dev->vk.CreateDebugUtilsMessengerEXT = (PFN_vkCreateDebugUtilsMessengerEXT)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkCreateDebugUtilsMessengerEXT");
        dev->vk.DestroyDebugUtilsMessengerEXT = (PFN_vkDestroyDebugUtilsMessengerEXT)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (dev->vk.CreateDebugUtilsMessengerEXT) {
            dev->vk.CreateDebugUtilsMessengerEXT(dev->instance, &dbg_ci, nullptr, &dev->debug_messenger);
        }
    }
    if (has_surface) {
        dev->vk.DestroySurfaceKHR = (PFN_vkDestroySurfaceKHR)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkDestroySurfaceKHR");
        dev->vk.GetPhysicalDeviceSurfaceSupportKHR = (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkGetPhysicalDeviceSurfaceSupportKHR");
        dev->vk.GetPhysicalDeviceSurfaceCapabilitiesKHR = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        dev->vk.GetPhysicalDeviceSurfaceFormatsKHR = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        dev->vk.GetPhysicalDeviceSurfacePresentModesKHR = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
            dev->vk.GetInstanceProcAddr(dev->instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (dev->has_xcb_surface_ext) {
            dev->vk.CreateXcbSurfaceKHR = (PFN_blood_vkCreateXcbSurfaceKHR)
                dev->vk.GetInstanceProcAddr(dev->instance, "vkCreateXcbSurfaceKHR");
        }
        if (dev->has_wayland_surface_ext) {
            dev->vk.CreateWaylandSurfaceKHR = (PFN_blood_vkCreateWaylandSurfaceKHR)
                dev->vk.GetInstanceProcAddr(dev->instance, "vkCreateWaylandSurfaceKHR");
        }
    }

    // Enumerate & score physical devices
    uint32_t pd_count = 0u;
    if (dev->vk.EnumeratePhysicalDevices(dev->instance, &pd_count, nullptr) != VK_SUCCESS || pd_count == 0u) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }
    VkPhysicalDevice *pds = (VkPhysicalDevice *)calloc(pd_count, sizeof(VkPhysicalDevice));
    if (!pds) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    dev->vk.EnumeratePhysicalDevices(dev->instance, &pd_count, pds);

    VkPhysicalDevice best_pd = VK_NULL_HANDLE;
    int32_t best_score = -1;
    bool best_pipeline_stats = false;
    bool best_inherited_queries = false;
    bool best_fill_non_solid = false;
    bool best_anisotropy = false;
    bool best_frag_stores_atomics = false;
    bool best_vert_stores_atomics = false;
    float best_max_anisotropy = 1.0f;
    bool best_float16 = false;
    bool best_swapchain = false;
    bool best_vk_mem_model = false;
    bool best_vk_mem_model_dev_scope = false;
    bool best_int64_atomics = false;
    bool best_storage_buf_16 = false;
    bool best_push_16 = false;
    bool best_maintenance4 = false;
    uint32_t best_subgroup_size = 0u;
    uint32_t best_subgroup_ops = 0u;
    uint32_t best_subgroup_stages = 0u;
    bool best_enable_mesh = false;
    bool best_task_shader = false;
    bool best_mesh_queries = false;
    bool best_enable_ray_query = false;
    bool best_tlas_update_after_bind = false;
    uint32_t best_as_scratch_align = 256u;
    BloodVkCaps best_caps = {0};
    char best_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = {0};

    for (uint32_t i = 0u; i < pd_count; i++) {
        VkPhysicalDevice pd = pds[i];
        VkPhysicalDeviceSubgroupProperties sub_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
        };
        VkPhysicalDeviceProperties2 props2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &sub_props,
        };
        dev->vk.GetPhysicalDeviceProperties2(pd, &props2);
        const VkPhysicalDeviceProperties *p = &props2.properties;
        if (p->apiVersion < VK_API_VERSION_1_3) continue;

        VkPhysicalDeviceVulkan13Features f13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        };
        VkPhysicalDeviceVulkan12Features f12 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .pNext = &f13,
        };
        VkPhysicalDeviceVulkan11Features f11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
            .pNext = &f12,
        };
        VkPhysicalDeviceFeatures2 f2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &f11,
        };
        dev->vk.GetPhysicalDeviceFeatures2(pd, &f2);

        bool baseline_ok =
            f2.features.shaderInt64 &&
            f12.bufferDeviceAddress &&
            f12.descriptorIndexing &&
            f12.shaderSampledImageArrayNonUniformIndexing &&
            f12.shaderStorageImageArrayNonUniformIndexing &&
            f12.descriptorBindingSampledImageUpdateAfterBind &&
            f12.descriptorBindingStorageImageUpdateAfterBind &&
            f12.descriptorBindingPartiallyBound &&
            f12.descriptorBindingVariableDescriptorCount &&
            f12.runtimeDescriptorArray &&
            f12.scalarBlockLayout &&
            f12.timelineSemaphore &&
            f12.drawIndirectCount &&
            f13.dynamicRendering &&
            f13.synchronization2;
        if (!baseline_ok) continue;

        // Check queue families for graphics support
        uint32_t qf_count = 0u;
        dev->vk.GetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
        if (qf_count == 0u) continue;
        VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
        if (!qfs) continue;
        dev->vk.GetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs);
        bool has_gfx = false;
        for (uint32_t q = 0u; q < qf_count; q++) {
            if ((qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u && qfs[q].queueCount > 0u) {
                has_gfx = true;
                break;
            }
        }
        free(qfs);
        if (!has_gfx) continue;

        int32_t score = 0;
        if (want_software) {
            if (p->deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
            score = 1000;
        } else {
            switch (p->deviceType) {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   score = 1000; break;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: score = 500;  break;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    score = 200;  break;
                case VK_PHYSICAL_DEVICE_TYPE_OTHER:          score = 100;  break;
                case VK_PHYSICAL_DEVICE_TYPE_CPU:            score = 50;   break;
                default:                                     score = 10;   break;
            }
        }

        if (score > best_score) {
            best_score = score;
            best_pd = pd;
            best_pipeline_stats = (f2.features.pipelineStatisticsQuery == VK_TRUE);
            best_inherited_queries = (f2.features.inheritedQueries == VK_TRUE);
            best_fill_non_solid = (f2.features.fillModeNonSolid == VK_TRUE);
            best_anisotropy = (f2.features.samplerAnisotropy == VK_TRUE);
            best_frag_stores_atomics = (f2.features.fragmentStoresAndAtomics == VK_TRUE);
            best_vert_stores_atomics = (f2.features.vertexPipelineStoresAndAtomics == VK_TRUE);
            best_max_anisotropy = (p->limits.maxSamplerAnisotropy >= 1.0f) ? p->limits.maxSamplerAnisotropy : 1.0f;
            best_float16 = (f12.shaderFloat16 == VK_TRUE);
            best_vk_mem_model = (f12.vulkanMemoryModel == VK_TRUE);
            best_vk_mem_model_dev_scope = (f12.vulkanMemoryModelDeviceScope == VK_TRUE);
            best_int64_atomics = (f12.shaderBufferInt64Atomics == VK_TRUE);
            best_storage_buf_16 = (f11.storageBuffer16BitAccess == VK_TRUE);
            best_push_16 = (f11.storagePushConstant16 == VK_TRUE);
            best_maintenance4 = (f13.maintenance4 == VK_TRUE);
            memcpy(best_name, p->deviceName, sizeof(best_name));

            // Query device extensions for optional capabilities
            uint32_t de_count = 0u;
            dev->vk.EnumerateDeviceExtensionProperties(pd, nullptr, &de_count, nullptr);
            VkExtensionProperties *dexts = de_count ? (VkExtensionProperties *)calloc(de_count, sizeof(VkExtensionProperties)) : nullptr;
            if (de_count && dexts) {
                dev->vk.EnumerateDeviceExtensionProperties(pd, nullptr, &de_count, dexts);
            }
            bool has_desc_buf = dexts && has_extension(dexts, de_count, "VK_EXT_descriptor_buffer");
            bool has_mesh_ext = dexts && has_extension(dexts, de_count, VK_EXT_MESH_SHADER_EXTENSION_NAME);
            bool has_ray_q_exts = dexts &&
                has_extension(dexts, de_count, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                has_extension(dexts, de_count, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                has_extension(dexts, de_count, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            best_swapchain = dexts && has_extension(dexts, de_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            free(dexts);

            // Query optional extension feature structs only when advertised by the physical device
            VkPhysicalDeviceMeshShaderFeaturesEXT mesh_feat = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
            };
            VkPhysicalDeviceAccelerationStructureFeaturesKHR as_feat = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
            };
            VkPhysicalDeviceRayQueryFeaturesKHR rq_feat = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
            };
            if (has_mesh_ext || has_ray_q_exts) {
                VkPhysicalDeviceFeatures2 ext_f2 = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                };
                void **tail = &ext_f2.pNext;
                if (has_mesh_ext) {
                    *tail = &mesh_feat;
                    tail = &mesh_feat.pNext;
                }
                if (has_ray_q_exts) {
                    *tail = &as_feat;
                    tail = &as_feat.pNext;
                    *tail = &rq_feat;
                    tail = &rq_feat.pNext;
                }
                dev->vk.GetPhysicalDeviceFeatures2(pd, &ext_f2);
            }

            const VkSubgroupFeatureFlags req_sub_ops =
                VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
            bool sub_hw_ok = (sub_props.subgroupSize > 0u) &&
                ((sub_props.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u) &&
                ((sub_props.supportedOperations & req_sub_ops) == req_sub_ops);
            bool sub_enabled = (cfg->enable_subgroups != 0u) && sub_hw_ok;
            bool mesh_enabled = (cfg->enable_mesh_shader != 0u) && has_mesh_ext &&
                (mesh_feat.meshShader == VK_TRUE);
            bool rq_enabled = (cfg->enable_ray_query != 0u) && has_ray_q_exts &&
                (rq_feat.rayQuery == VK_TRUE) && (as_feat.accelerationStructure == VK_TRUE);

            best_subgroup_size = sub_props.subgroupSize;
            best_subgroup_ops = (uint32_t)sub_props.supportedOperations;
            best_subgroup_stages = (uint32_t)sub_props.supportedStages;
            best_enable_mesh = mesh_enabled;
            best_task_shader = mesh_enabled && (mesh_feat.taskShader == VK_TRUE);
            best_mesh_queries = mesh_enabled && (mesh_feat.meshShaderQueries == VK_TRUE);
            best_enable_ray_query = rq_enabled;
            best_tlas_update_after_bind = rq_enabled &&
                (as_feat.descriptorBindingAccelerationStructureUpdateAfterBind == VK_TRUE);
            best_as_scratch_align = 256u;
            if (rq_enabled) {
                VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
                };
                VkPhysicalDeviceProperties2 as_p2 = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                    .pNext = &as_props,
                };
                dev->vk.GetPhysicalDeviceProperties2(pd, &as_p2);
                if (as_props.minAccelerationStructureScratchOffsetAlignment > 0u) {
                    best_as_scratch_align = as_props.minAccelerationStructureScratchOffsetAlignment;
                }
            }

            // Check ReBAR / UMA host-visible device-local memory
            VkPhysicalDeviceMemoryProperties mp = {0};
            dev->vk.GetPhysicalDeviceMemoryProperties(pd, &mp);
            bool has_rebar = false;
            const VkMemoryPropertyFlags rebar_flags =
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            for (uint32_t m = 0u; m < mp.memoryTypeCount; m++) {
                if ((mp.memoryTypes[m].propertyFlags & rebar_flags) == rebar_flags) {
                    has_rebar = true;
                    break;
                }
            }

            best_caps = (BloodVkCaps){
                .shader_int64 = 1u,
                .float16 = best_float16 ? 1u : 0u,
                .scalar_block_layout = 1u,
                .buffer_device_address = 1u,
                .descriptor_indexing = 1u,
                .descriptor_buffer = has_desc_buf ? 1u : 0u,
                .dynamic_rendering = 1u,
                .synchronization2 = 1u,
                .timeline_semaphore = 1u,
                .draw_indirect_count = 1u,
                .mesh_shader = mesh_enabled ? 1u : 0u,
                .subgroups = sub_enabled ? 1u : 0u,
                .ray_query = rq_enabled ? 1u : 0u,
                .rebar_host_visible_device_local = has_rebar ? 1u : 0u,
                .timestamp_period_ns = p->limits.timestampPeriod,
                .max_push_bytes = (p->limits.maxPushConstantsSize < BLOOD_VK_MAX_PUSH_BYTES)
                                  ? p->limits.maxPushConstantsSize : BLOOD_VK_MAX_PUSH_BYTES,
            };
        }
    }
    free(pds);

    if (best_pd == VK_NULL_HANDLE) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

    dev->phys_device = best_pd;
    dev->caps = best_caps;
    dev->has_pipeline_stats = best_pipeline_stats;
    dev->has_inherited_queries = best_inherited_queries;
    dev->has_fill_mode_non_solid = best_fill_non_solid;
    dev->has_anisotropy = best_anisotropy;
    dev->has_frag_stores_atomics = best_frag_stores_atomics;
    dev->has_vert_stores_atomics = best_vert_stores_atomics;
    dev->max_sampler_anisotropy = best_max_anisotropy;
    dev->has_swapchain_ext = best_swapchain;
    dev->subgroup_size = best_subgroup_size;
    dev->subgroup_ops_mask = best_subgroup_ops;
    dev->subgroup_stages_mask = best_subgroup_stages;
    dev->has_task_shader = best_task_shader;
    dev->has_int64_atomics = best_int64_atomics;
    dev->has_storage_buf_16 = best_storage_buf_16;
    dev->has_push_16 = best_push_16;
    dev->has_tlas_update_after_bind = best_tlas_update_after_bind;
    dev->as_scratch_align = best_as_scratch_align;
    memcpy(dev->device_name, best_name, sizeof(dev->device_name));
    dev->vk.GetPhysicalDeviceMemoryProperties(best_pd, &dev->mem_props);

    // Resolve Graphics, AsyncCompute, and Transfer queue families
    uint32_t qf_count = 0u;
    dev->vk.GetPhysicalDeviceQueueFamilyProperties(best_pd, &qf_count, nullptr);
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
    if (!qfs) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    dev->vk.GetPhysicalDeviceQueueFamilyProperties(best_pd, &qf_count, qfs);

    uint32_t gfx_fam = UINT32_MAX;
    uint32_t comp_fam = UINT32_MAX;
    uint32_t xfer_fam = UINT32_MAX;
    for (uint32_t q = 0u; q < qf_count; q++) {
        VkQueueFlags fl = qfs[q].queueFlags;
        if (qfs[q].queueCount == 0u) continue;
        if (gfx_fam == UINT32_MAX && (fl & VK_QUEUE_GRAPHICS_BIT) != 0u) {
            gfx_fam = q;
        }
        if (comp_fam == UINT32_MAX && (fl & VK_QUEUE_COMPUTE_BIT) != 0u && (fl & VK_QUEUE_GRAPHICS_BIT) == 0u) {
            comp_fam = q;
        }
        if (xfer_fam == UINT32_MAX && (fl & VK_QUEUE_TRANSFER_BIT) != 0u &&
            (fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0u) {
            xfer_fam = q;
        }
    }
    if (comp_fam == UINT32_MAX) comp_fam = gfx_fam;
    if (xfer_fam == UINT32_MAX) xfer_fam = gfx_fam;

    dev->gfx_family = gfx_fam;
    dev->compute_family = comp_fam;
    dev->transfer_family = xfer_fam;

    uint32_t fams[3] = { gfx_fam, comp_fam, xfer_fam };
    for (uint32_t k = 0u; k < 3u; k++) {
        uint32_t f = fams[k];
        dev->family_has_ts[k] = (qfs[f].timestampValidBits > 0u);
        if (!dev->has_pipeline_stats) {
            dev->family_stats_mode[k] = 0u;
        } else if ((qfs[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u) {
            dev->family_stats_mode[k] = 7u;
        } else if ((qfs[f].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0u) {
            dev->family_stats_mode[k] = 1u;
        } else {
            dev->family_stats_mode[k] = 0u;
        }

        bool dup = false;
        for (uint32_t u = 0u; u < dev->unique_family_count; u++) {
            if (dev->unique_families[u] == f) { dup = true; break; }
        }
        if (!dup) {
            dev->unique_families[dev->unique_family_count++] = f;
        }
    }
    free(qfs);

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_cis[3] = {0};
    for (uint32_t u = 0u; u < dev->unique_family_count; u++) {
        q_cis[u] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = dev->unique_families[u],
            .queueCount = 1u,
            .pQueuePriorities = &q_prio,
        };
    }

    VkPhysicalDeviceVulkan13Features en_f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
        .maintenance4 = best_maintenance4 ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan12Features en_f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &en_f13,
        .drawIndirectCount = VK_TRUE,
        .shaderFloat16 = best_float16 ? VK_TRUE : VK_FALSE,
        .descriptorIndexing = VK_TRUE,
        .shaderSampledImageArrayNonUniformIndexing = VK_TRUE,
        .shaderStorageImageArrayNonUniformIndexing = VK_TRUE,
        .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
        .descriptorBindingStorageImageUpdateAfterBind = VK_TRUE,
        .descriptorBindingPartiallyBound = VK_TRUE,
        .descriptorBindingVariableDescriptorCount = VK_TRUE,
        .runtimeDescriptorArray = VK_TRUE,
        .scalarBlockLayout = VK_TRUE,
        .timelineSemaphore = VK_TRUE,
        .bufferDeviceAddress = VK_TRUE,
        .vulkanMemoryModel = best_vk_mem_model ? VK_TRUE : VK_FALSE,
        .vulkanMemoryModelDeviceScope = best_vk_mem_model_dev_scope ? VK_TRUE : VK_FALSE,
        .shaderBufferInt64Atomics = best_int64_atomics ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan11Features en_f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &en_f12,
        .storageBuffer16BitAccess = best_storage_buf_16 ? VK_TRUE : VK_FALSE,
        .storagePushConstant16 = best_push_16 ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceFeatures2 en_f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &en_f11,
        .features = {
            .fillModeNonSolid = best_fill_non_solid ? VK_TRUE : VK_FALSE,
            .samplerAnisotropy = best_anisotropy ? VK_TRUE : VK_FALSE,
            .inheritedQueries = best_inherited_queries ? VK_TRUE : VK_FALSE,
            .pipelineStatisticsQuery = best_pipeline_stats ? VK_TRUE : VK_FALSE,
            .vertexPipelineStoresAndAtomics = best_vert_stores_atomics ? VK_TRUE : VK_FALSE,
            .fragmentStoresAndAtomics = best_frag_stores_atomics ? VK_TRUE : VK_FALSE,
            .shaderInt64 = VK_TRUE,
        },
    };

    VkPhysicalDeviceMeshShaderFeaturesEXT en_mesh = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
        .taskShader = best_task_shader ? VK_TRUE : VK_FALSE,
        .meshShader = best_enable_mesh ? VK_TRUE : VK_FALSE,
        .meshShaderQueries = best_mesh_queries ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR en_as = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .accelerationStructure = best_enable_ray_query ? VK_TRUE : VK_FALSE,
        .descriptorBindingAccelerationStructureUpdateAfterBind = best_tlas_update_after_bind ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR en_rq = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
        .rayQuery = best_enable_ray_query ? VK_TRUE : VK_FALSE,
    };

    const char *dev_exts[8];
    uint32_t dev_ext_count = 0u;
    void **feat_tail = &en_f13.pNext;
    if (dev->has_swapchain_ext) {
        dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    }
    if (best_enable_mesh) {
        dev_exts[dev_ext_count++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
        *feat_tail = &en_mesh;
        feat_tail = &en_mesh.pNext;
    }
    if (best_enable_ray_query) {
        dev_exts[dev_ext_count++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
        dev_exts[dev_ext_count++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
        dev_exts[dev_ext_count++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
        *feat_tail = &en_as;
        feat_tail = &en_as.pNext;
        *feat_tail = &en_rq;
        feat_tail = &en_rq.pNext;
    }

    VkDeviceCreateInfo dev_ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &en_f2,
        .queueCreateInfoCount = dev->unique_family_count,
        .pQueueCreateInfos = q_cis,
        .enabledExtensionCount = dev_ext_count,
        .ppEnabledExtensionNames = dev_exts,
    };
    if (dev->vk.CreateDevice(best_pd, &dev_ci, nullptr, &dev->device) != VK_SUCCESS) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_NO_DEVICE;
    }

#define LOAD_DEV(s) \
    dev->vk.s = (PFN_vk##s)dev->vk.GetDeviceProcAddr(dev->device, "vk" #s); \
    if (!dev->vk.s) { blood_vk_destroy_device((uint64_t)(uintptr_t)dev); return BLOOD_VK_ERR_NO_DEVICE; }
    BLOOD_VK_DEVICE_FNS(LOAD_DEV)
#undef LOAD_DEV

    if (dev->has_swapchain_ext) {
        dev->vk.CreateSwapchainKHR = (PFN_vkCreateSwapchainKHR)dev->vk.GetDeviceProcAddr(dev->device, "vkCreateSwapchainKHR");
        dev->vk.DestroySwapchainKHR = (PFN_vkDestroySwapchainKHR)dev->vk.GetDeviceProcAddr(dev->device, "vkDestroySwapchainKHR");
        dev->vk.GetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR)dev->vk.GetDeviceProcAddr(dev->device, "vkGetSwapchainImagesKHR");
        dev->vk.AcquireNextImageKHR = (PFN_vkAcquireNextImageKHR)dev->vk.GetDeviceProcAddr(dev->device, "vkAcquireNextImageKHR");
        dev->vk.QueuePresentKHR = (PFN_vkQueuePresentKHR)dev->vk.GetDeviceProcAddr(dev->device, "vkQueuePresentKHR");
    }
    if (best_enable_mesh) {
        dev->vk.CmdDrawMeshTasksEXT = (PFN_vkCmdDrawMeshTasksEXT)dev->vk.GetDeviceProcAddr(dev->device, "vkCmdDrawMeshTasksEXT");
        dev->vk.CmdDrawMeshTasksIndirectEXT = (PFN_vkCmdDrawMeshTasksIndirectEXT)dev->vk.GetDeviceProcAddr(dev->device, "vkCmdDrawMeshTasksIndirectEXT");
        if (!dev->vk.CmdDrawMeshTasksEXT) {
            dev->caps.mesh_shader = 0u;
            dev->has_task_shader = false;
        }
    }
    if (best_enable_ray_query) {
        dev->vk.CreateAccelerationStructureKHR = (PFN_vkCreateAccelerationStructureKHR)
            dev->vk.GetDeviceProcAddr(dev->device, "vkCreateAccelerationStructureKHR");
        dev->vk.DestroyAccelerationStructureKHR = (PFN_vkDestroyAccelerationStructureKHR)
            dev->vk.GetDeviceProcAddr(dev->device, "vkDestroyAccelerationStructureKHR");
        dev->vk.GetAccelerationStructureBuildSizesKHR = (PFN_vkGetAccelerationStructureBuildSizesKHR)
            dev->vk.GetDeviceProcAddr(dev->device, "vkGetAccelerationStructureBuildSizesKHR");
        dev->vk.GetAccelerationStructureDeviceAddressKHR = (PFN_vkGetAccelerationStructureDeviceAddressKHR)
            dev->vk.GetDeviceProcAddr(dev->device, "vkGetAccelerationStructureDeviceAddressKHR");
        dev->vk.CmdBuildAccelerationStructuresKHR = (PFN_vkCmdBuildAccelerationStructuresKHR)
            dev->vk.GetDeviceProcAddr(dev->device, "vkCmdBuildAccelerationStructuresKHR");
        if (!dev->vk.CreateAccelerationStructureKHR ||
            !dev->vk.DestroyAccelerationStructureKHR ||
            !dev->vk.GetAccelerationStructureBuildSizesKHR ||
            !dev->vk.GetAccelerationStructureDeviceAddressKHR ||
            !dev->vk.CmdBuildAccelerationStructuresKHR) {
            dev->caps.ray_query = 0u;
        }
    }

    dev->vk.GetDeviceQueue(dev->device, dev->gfx_family, 0u, &dev->queues[BLOOD_VK_QUEUE_GRAPHICS]);
    dev->vk.GetDeviceQueue(dev->device, dev->compute_family, 0u, &dev->queues[BLOOD_VK_QUEUE_ASYNC_COMPUTE]);
    dev->vk.GetDeviceQueue(dev->device, dev->transfer_family, 0u, &dev->queues[BLOOD_VK_QUEUE_TRANSFER]);

    VkSemaphoreTypeCreateInfo sem_type_ci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0u,
    };
    VkSemaphoreCreateInfo sem_ci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &sem_type_ci,
    };
    if (dev->vk.CreateSemaphore(dev->device, &sem_ci, nullptr, &dev->timeline_sem) != VK_SUCCESS) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    dev->next_timeline_value = 0u;

    VkPipelineCacheCreateInfo pcci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
    };
    if (dev->vk.CreatePipelineCache(dev->device, &pcci, nullptr, &dev->pipeline_cache) != VK_SUCCESS) {
        dev->pipeline_cache = VK_NULL_HANDLE;
    }

    if (!create_bindless_layout(dev)) {
        blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    if (cfg->enable_fault_buffer != 0u) {
        if (!create_fault_buffer(dev)) {
            blood_vk_destroy_device((uint64_t)(uintptr_t)dev);
            return BLOOD_VK_ERR_OUT_OF_MEMORY;
        }
    }

    *out_dev = (uint64_t)(uintptr_t)dev;
    return BLOOD_VK_OK;
}

void blood_vk_destroy_device(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;

    if (dev->device != VK_NULL_HANDLE && dev->vk.DeviceWaitIdle) {
        dev->vk.DeviceWaitIdle(dev->device);
    }

    // Destroy any remaining tracked resources cleanly
    for (uint32_t i = 0u; i < dev->encoders_cap; i++) {
        if (dev->encoders[i].alive) destroy_encoder_slot(dev, &dev->encoders[i]);
    }
    free(dev->encoders);

    for (uint32_t i = 0u; i < dev->pipelines_cap; i++) {
        if (dev->pipelines[i].alive && dev->pipelines[i].pipeline != VK_NULL_HANDLE) {
            dev->vk.DestroyPipeline(dev->device, dev->pipelines[i].pipeline, nullptr);
        }
    }
    free(dev->pipelines);

    for (uint32_t i = 0u; i < dev->shaders_cap; i++) {
        if (dev->shaders[i].alive && dev->shaders[i].module != VK_NULL_HANDLE) {
            dev->vk.DestroyShaderModule(dev->device, dev->shaders[i].module, nullptr);
        }
    }
    free(dev->shaders);

    for (uint32_t i = 0u; i < dev->samplers_cap; i++) {
        if (dev->samplers[i].alive && dev->samplers[i].sampler != VK_NULL_HANDLE) {
            dev->vk.DestroySampler(dev->device, dev->samplers[i].sampler, nullptr);
        }
    }
    free(dev->samplers);

    for (uint32_t i = 0u; i < dev->textures_cap; i++) {
        BloodVkTexture *t = &dev->textures[i];
        if (!t->alive) continue;
        if (t->att_view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, t->att_view, nullptr);
        if (t->view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, t->view, nullptr);
        if (t->image != VK_NULL_HANDLE) dev->vk.DestroyImage(dev->device, t->image, nullptr);
        if (t->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, t->memory, nullptr);
    }
    free(dev->textures);

    for (uint32_t i = 0u; i < dev->tlases_cap; i++) {
        BloodVkTlas *t = &dev->tlases[i];
        if (!t->alive) continue;
        if (t->as != VK_NULL_HANDLE && dev->vk.DestroyAccelerationStructureKHR) {
            dev->vk.DestroyAccelerationStructureKHR(dev->device, t->as, nullptr);
        }
        if (t->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, t->buffer, nullptr);
        if (t->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, t->memory, nullptr);
        if (t->scratch_buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, t->scratch_buffer, nullptr);
        if (t->scratch_memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, t->scratch_memory, nullptr);
    }
    free(dev->tlases);

    for (uint32_t i = 0u; i < dev->blases_cap; i++) {
        BloodVkBlas *b = &dev->blases[i];
        if (!b->alive) continue;
        if (b->as != VK_NULL_HANDLE && dev->vk.DestroyAccelerationStructureKHR) {
            dev->vk.DestroyAccelerationStructureKHR(dev->device, b->as, nullptr);
        }
        if (b->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, b->buffer, nullptr);
        if (b->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, b->memory, nullptr);
    }
    free(dev->blases);

    for (uint32_t i = 0u; i < dev->buffers_cap; i++) {
        BloodVkBuffer *b = &dev->buffers[i];
        if (!b->alive) continue;
        if (b->mapped && b->memory != VK_NULL_HANDLE) dev->vk.UnmapMemory(dev->device, b->memory);
        if (b->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, b->buffer, nullptr);
        if (b->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, b->memory, nullptr);
    }
    free(dev->buffers);

    if (dev->device != VK_NULL_HANDLE) {
        if (dev->fault_mapped && dev->fault_mem != VK_NULL_HANDLE) {
            dev->vk.UnmapMemory(dev->device, dev->fault_mem);
        }
        if (dev->fault_buf != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, dev->fault_buf, nullptr);
        if (dev->fault_mem != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, dev->fault_mem, nullptr);
        if (dev->pipeline_cache != VK_NULL_HANDLE) dev->vk.DestroyPipelineCache(dev->device, dev->pipeline_cache, nullptr);
        if (dev->pipeline_layout != VK_NULL_HANDLE) dev->vk.DestroyPipelineLayout(dev->device, dev->pipeline_layout, nullptr);
        if (dev->bindless_pool != VK_NULL_HANDLE) dev->vk.DestroyDescriptorPool(dev->device, dev->bindless_pool, nullptr);
        if (dev->bindless_set_layout != VK_NULL_HANDLE) dev->vk.DestroyDescriptorSetLayout(dev->device, dev->bindless_set_layout, nullptr);
        if (dev->timeline_sem != VK_NULL_HANDLE) dev->vk.DestroySemaphore(dev->device, dev->timeline_sem, nullptr);
        if (dev->vk.DestroyDevice) dev->vk.DestroyDevice(dev->device, nullptr);
    }

    slot_pool_destroy(&dev->sampled_slots);
    slot_pool_destroy(&dev->storage_slots);
    slot_pool_destroy(&dev->sampler_slots);
    slot_pool_destroy(&dev->tlas_slots);

    if (dev->instance != VK_NULL_HANDLE) {
        if (dev->debug_messenger != VK_NULL_HANDLE && dev->vk.DestroyDebugUtilsMessengerEXT) {
            dev->vk.DestroyDebugUtilsMessengerEXT(dev->instance, dev->debug_messenger, nullptr);
        }
        if (dev->vk.DestroyInstance) dev->vk.DestroyInstance(dev->instance, nullptr);
    }

    if (dev->vk_lib) {
        dlclose(dev->vk_lib);
    }
    pthread_mutex_destroy(&dev->mu);
    free(dev);
}

uint64_t blood_vk_device_gen(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    pthread_mutex_lock(&dev->mu);
    uint64_t g = dev->device_gen;
    pthread_mutex_unlock(&dev->mu);
    return g;
}

int32_t blood_vk_get_caps(uint64_t dev_h, BloodVkCaps *out_caps) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_caps) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    *out_caps = dev->caps;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_vram_stats(uint64_t dev_h, BloodVkVramStats *out_stats) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_stats) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    *out_stats = dev->vram;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

uint64_t blood_vk_validation_errors(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    return atomic_load_explicit(&dev->validation_errors, memory_order_relaxed);
}

uint64_t blood_vk_validation_warnings(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    return atomic_load_explicit(&dev->validation_warnings, memory_order_relaxed);
}

int32_t blood_vk_device_name(uint64_t dev_h, uint8_t *out_buf, size_t out_len, uint64_t *out_written) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_written) return BLOOD_VK_ERR_INVALID_HANDLE;
    size_t n = strlen(dev->device_name);
    if (out_buf && out_len > 0u) {
        size_t cp = n < out_len ? n : out_len;
        memcpy(out_buf, dev->device_name, cp);
        *out_written = (uint64_t)cp;
    } else {
        *out_written = 0u;
    }
    return BLOOD_VK_OK;
}

uint32_t blood_vk_subgroup_size(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    return dev->subgroup_size;
}

uint32_t blood_vk_subgroup_ops_mask(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    return dev->subgroup_ops_mask;
}

// ---------------------------------------------------------------------------
// Built-in BDA fault buffer
// ---------------------------------------------------------------------------

uint64_t blood_vk_fault_buffer_addr(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return 0u;
    return dev->fault_addr;
}

int32_t blood_vk_fault_buffer_reset(uint64_t dev_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!dev->fault_mapped) return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;

    pthread_mutex_lock(&dev->mu);
    BloodVkFaultBufferMem *fb = (BloodVkFaultBufferMem *)dev->fault_mapped;
    memset(fb, 0, sizeof(*fb));
    fb->header.winning_key = UINT64_MAX;
    fb->header.primary.key = UINT64_MAX;
    for (uint32_t i = 0u; i < BLOOD_VK_FAULT_RING_SLOTS; i++) {
        fb->ring[i].key = UINT64_MAX;
    }
    if (!dev->fault_coherent) {
        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = dev->fault_mem,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        dev->vk.FlushMappedMemoryRanges(dev->device, 1u, &rng);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_fault_buffer_read(uint64_t dev_h, BloodVkFaultHeader *out_header) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_header) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!dev->fault_mapped) return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;

    pthread_mutex_lock(&dev->mu);
    if (!dev->fault_coherent) {
        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = dev->fault_mem,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        dev->vk.InvalidateMappedMemoryRanges(dev->device, 1u, &rng);
    }
    const BloodVkFaultBufferMem *fb = (const BloodVkFaultBufferMem *)dev->fault_mapped;
    *out_header = fb->header;
    // If multiple warp lanes simultaneously won `OpAtomicUMin`, a losing lane's non-atomic store
    // to `primary` can land after the true minimum's store; recover the exact `winning_key`
    // record from the disjoint 16-slot secondary ring when present.
    if (out_header->total_faults > 0u &&
        out_header->winning_key != UINT64_MAX &&
        out_header->primary.key != out_header->winning_key) {
        for (uint32_t s = 0u; s < BLOOD_VK_FAULT_RING_SLOTS; s++) {
            if (fb->ring[s].key == out_header->winning_key) {
                out_header->primary = fb->ring[s];
                break;
            }
        }
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

// ---------------------------------------------------------------------------
// One-shot staging copy helper for pure DeviceLocal buffers
// ---------------------------------------------------------------------------

static int32_t staging_transfer_locked(
    BloodVkDevice *dev,
    VkBuffer target_buf,
    uint64_t target_off,
    void *host_ptr,
    size_t len,
    bool is_upload
) {
    VkBufferCreateInfo sb_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)len,
        .usage = is_upload ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer sbuf = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateBuffer(dev->device, &sb_ci, nullptr, &sbuf);
    if (vr != VK_SUCCESS) return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);

    VkMemoryRequirements mr = {0};
    dev->vk.GetBufferMemoryRequirements(dev->device, sbuf, &mr);
    uint32_t mem_idx = 0u;
    bool host_vis = false;
    bool coherent = false;
    uint32_t mk = is_upload ? BLOOD_VK_MEM_HOST_UPLOAD : BLOOD_VK_MEM_HOST_READBACK;
    if (!select_buffer_memory(dev, mr.memoryTypeBits, mk,
                              BLOOD_VK_BUF_MAP_WRITE | BLOOD_VK_BUF_MAP_READ,
                              &mem_idx, &host_vis, &coherent) || !host_vis) {
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory smem = VK_NULL_HANDLE;
    vr = dev->vk.AllocateMemory(dev->device, &mai, nullptr, &smem);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }
    vr = dev->vk.BindBufferMemory(dev->device, sbuf, smem, 0u);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, smem, nullptr);
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }

    void *mapped = nullptr;
    vr = dev->vk.MapMemory(dev->device, smem, 0u, (VkDeviceSize)len, 0u, &mapped);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, smem, nullptr);
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }

    if (is_upload) {
        memcpy(mapped, host_ptr, len);
        if (!coherent) {
            VkMappedMemoryRange rng = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = smem,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            dev->vk.FlushMappedMemoryRanges(dev->device, 1u, &rng);
        }
    }

    uint32_t q_fam = dev->transfer_family;
    VkQueue q = dev->queues[BLOOD_VK_QUEUE_TRANSFER];
    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = q_fam,
    };
    VkCommandPool cpool = VK_NULL_HANDLE;
    vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &cpool);
    if (vr != VK_SUCCESS) {
        dev->vk.UnmapMemory(dev->device, smem);
        dev->vk.FreeMemory(dev->device, smem, nullptr);
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
    }

    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vr = dev->vk.AllocateCommandBuffers(dev->device, &cb_ai, &cb);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        dev->vk.UnmapMemory(dev->device, smem);
        dev->vk.FreeMemory(dev->device, smem, nullptr);
        dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    dev->vk.BeginCommandBuffer(cb, &bi);
    if (!is_upload) {
        vk_memory_barrier(dev, cb,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    VkBufferCopy region = {
        .srcOffset = is_upload ? 0u : target_off,
        .dstOffset = is_upload ? target_off : 0u,
        .size = (VkDeviceSize)len,
    };
    dev->vk.CmdCopyBuffer(cb, is_upload ? sbuf : target_buf, is_upload ? target_buf : sbuf, 1u, &region);
    if (is_upload) {
        vk_memory_barrier(dev, cb,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    } else {
        vk_memory_barrier(dev, cb,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    }
    dev->vk.EndCommandBuffer(cb);

    uint64_t wait_val = dev->next_timeline_value;
    uint64_t sig_val = ++dev->next_timeline_value;

    VkSemaphoreSubmitInfo wait_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = wait_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSemaphoreSubmitInfo sig_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = sig_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkCommandBufferSubmitInfo cb_si = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cb,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = (wait_val > 0u) ? 1u : 0u,
        .pWaitSemaphoreInfos = (wait_val > 0u) ? &wait_si : nullptr,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cb_si,
        .signalSemaphoreInfoCount = 1u,
        .pSignalSemaphoreInfos = &sig_si,
    };
    vr = dev->vk.QueueSubmit2(q, 1u, &sub, VK_NULL_HANDLE);
    if (vr == VK_SUCCESS) {
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &dev->timeline_sem,
            .pValues = &sig_val,
        };
        vr = dev->vk.WaitSemaphores(dev->device, &wi, UINT64_MAX);
    }

    if (vr == VK_SUCCESS && !is_upload) {
        if (!coherent) {
            VkMappedMemoryRange rng = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = smem,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            dev->vk.InvalidateMappedMemoryRanges(dev->device, 1u, &rng);
        }
        memcpy(host_ptr, mapped, len);
    }

    dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
    dev->vk.UnmapMemory(dev->device, smem);
    dev->vk.FreeMemory(dev->device, smem, nullptr);
    dev->vk.DestroyBuffer(dev->device, sbuf, nullptr);
    return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
}

// ---------------------------------------------------------------------------
// Buffers
// ---------------------------------------------------------------------------

int32_t blood_vk_create_buffer(
    uint64_t dev_h,
    uint64_t size,
    uint32_t usage,
    uint32_t memory_kind,
    uint64_t *out_handle,
    uint64_t *out_device_addr
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_handle || !out_device_addr) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (size == 0u || usage == 0u) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    VkBufferUsageFlags vk_usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if ((usage & BLOOD_VK_BUF_COPY_SRC) != 0u || (usage & BLOOD_VK_BUF_MAP_READ) != 0u) {
        vk_usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    if ((usage & BLOOD_VK_BUF_COPY_DST) != 0u || (usage & BLOOD_VK_BUF_MAP_WRITE) != 0u) {
        vk_usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    }
    if ((usage & BLOOD_VK_BUF_INDEX) != 0u)    vk_usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if ((usage & BLOOD_VK_BUF_VERTEX) != 0u)   vk_usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if ((usage & BLOOD_VK_BUF_UNIFORM) != 0u)  vk_usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if ((usage & BLOOD_VK_BUF_STORAGE) != 0u)  vk_usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if ((usage & BLOOD_VK_BUF_INDIRECT) != 0u) vk_usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if ((usage & BLOOD_VK_BUF_ACCEL_INPUT) != 0u) {
        if (dev->caps.ray_query == 0u) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
        }
        vk_usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    }

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)size,
        .usage = vk_usage,
        .sharingMode = (dev->unique_family_count >= 2u) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = (dev->unique_family_count >= 2u) ? dev->unique_family_count : 0u,
        .pQueueFamilyIndices = (dev->unique_family_count >= 2u) ? dev->unique_families : nullptr,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateBuffer(dev->device, &bci, nullptr, &buf);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkMemoryRequirements mr = {0};
    dev->vk.GetBufferMemoryRequirements(dev->device, buf, &mr);

    uint32_t mem_idx = 0u;
    bool host_vis = false;
    bool coherent = false;
    if (!select_buffer_memory(dev, mr.memoryTypeBits, memory_kind, usage, &mem_idx, &host_vis, &coherent)) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags_info,
        .allocationSize = mr.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    vr = dev->vk.AllocateMemory(dev->device, &mai, nullptr, &mem);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    vr = dev->vk.BindBufferMemory(dev->device, buf, mem, 0u);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    void *mapped = nullptr;
    if (host_vis) {
        vr = dev->vk.MapMemory(dev->device, mem, 0u, (VkDeviceSize)size, 0u, &mapped);
        if (vr != VK_SUCCESS) {
            dev->vk.FreeMemory(dev->device, mem, nullptr);
            dev->vk.DestroyBuffer(dev->device, buf, nullptr);
            int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
            pthread_mutex_unlock(&dev->mu);
            return err;
        }
    }

    VkBufferDeviceAddressInfo bda_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buf,
    };
    uint64_t addr = dev->vk.GetBufferDeviceAddress(dev->device, &bda_info);

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->buffers, dev->buffers_cap, BloodVkBuffer, slot, ok);
    if (!ok) {
        if (mapped) dev->vk.UnmapMemory(dev->device, mem);
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    BloodVkBuffer *rec = &dev->buffers[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkBuffer){
        .gen = g,
        .alive = true,
        .buffer = buf,
        .memory = mem,
        .size = size,
        .alloc_bytes = mr.size,
        .device_addr = addr,
        .usage = usage,
        .memory_kind = memory_kind,
        .mapped = mapped,
        .host_coherent = coherent,
    };
    vram_add_buffer(dev, mr.size);

    *out_handle = pack_handle(slot, g);
    *out_device_addr = addr;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_buffer(uint64_t dev_h, uint64_t buf_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkBuffer *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_handle, rec);
    if (rec) {
        if (rec->mapped && rec->memory != VK_NULL_HANDLE) {
            dev->vk.UnmapMemory(dev->device, rec->memory);
        }
        if (rec->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, rec->buffer, nullptr);
        if (rec->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, rec->memory, nullptr);
        vram_sub_buffer(dev, rec->alloc_bytes);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

int32_t blood_vk_write_buffer(uint64_t dev_h, uint64_t buf_handle, uint64_t offset, const uint8_t *data, size_t len) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (len & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    BloodVkBuffer *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_handle, rec);
    if (!rec) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((rec->usage & (BLOOD_VK_BUF_COPY_DST | BLOOD_VK_BUF_MAP_WRITE)) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (offset > rec->size || (uint64_t)len > rec->size - offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    if (len == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_OK;
    }

    int32_t rc = BLOOD_VK_OK;
    if (rec->mapped) {
        memcpy((uint8_t *)rec->mapped + offset, data, len);
        if (!rec->host_coherent) {
            VkMappedMemoryRange rng = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = rec->memory,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            dev->vk.FlushMappedMemoryRanges(dev->device, 1u, &rng);
        }
    } else {
        rc = staging_transfer_locked(dev, rec->buffer, offset, (void *)data, len, true);
    }
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

int32_t blood_vk_read_buffer(uint64_t dev_h, uint64_t buf_handle, uint64_t offset, uint8_t *dst, size_t len, uint64_t *out_read) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_read) return BLOOD_VK_ERR_INVALID_HANDLE;
    *out_read = 0u;
    if ((offset & 3u) != 0u || (len & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    BloodVkBuffer *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_handle, rec);
    if (!rec) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((rec->usage & (BLOOD_VK_BUF_MAP_READ | BLOOD_VK_BUF_COPY_SRC)) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (offset > rec->size || (uint64_t)len > rec->size - offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    if (len == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_OK;
    }

    int32_t rc = BLOOD_VK_OK;
    if (rec->mapped) {
        if (!rec->host_coherent) {
            VkMappedMemoryRange rng = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = rec->memory,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            dev->vk.InvalidateMappedMemoryRanges(dev->device, 1u, &rng);
        }
        memcpy(dst, (const uint8_t *)rec->mapped + offset, len);
    } else {
        rc = staging_transfer_locked(dev, rec->buffer, offset, dst, len, false);
    }
    if (rc == BLOOD_VK_OK) *out_read = (uint64_t)len;
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

// ---------------------------------------------------------------------------
// Textures & Samplers (auto-registered into global bindless table)
// ---------------------------------------------------------------------------

int32_t blood_vk_create_texture(
    uint64_t dev_h,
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
) {
    (void)memory_kind;
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_handle || !out_sampled_slot || !out_storage_slot) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (width == 0u || height == 0u || mip_levels == 0u || (samples != 1u && samples != 4u)) {
        return BLOOD_VK_ERR_INVALID_DESC;
    }

    VkFormat vk_fmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (!map_texture_format(format, &vk_fmt, &aspect)) {
        return BLOOD_VK_ERR_INVALID_DESC;
    }

    VkImageUsageFlags vk_usage = 0u;
    if ((usage & BLOOD_VK_TEX_COPY_SRC) != 0u) vk_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if ((usage & BLOOD_VK_TEX_COPY_DST) != 0u) vk_usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((usage & BLOOD_VK_TEX_SAMPLED) != 0u)  vk_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((usage & BLOOD_VK_TEX_STORAGE) != 0u)  vk_usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if ((usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) != 0u) {
        vk_usage |= (aspect == VK_IMAGE_ASPECT_DEPTH_BIT)
            ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
            : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (vk_usage == 0u) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vk_fmt,
        .extent = { width, height, 1u },
        .mipLevels = mip_levels,
        .arrayLayers = 1u,
        .samples = (samples == 4u) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = vk_usage,
        .sharingMode = (dev->unique_family_count >= 2u) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = (dev->unique_family_count >= 2u) ? dev->unique_family_count : 0u,
        .pQueueFamilyIndices = (dev->unique_family_count >= 2u) ? dev->unique_families : nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateImage(dev->device, &ici, nullptr, &img);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkMemoryRequirements mr = {0};
    dev->vk.GetImageMemoryRequirements(dev->device, img, &mr);
    uint32_t mem_idx = 0u;
    if (!find_mem_type(&dev->mem_props, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, &mem_idx) &&
        !find_mem_type(&dev->mem_props, mr.memoryTypeBits, 0u, 0u, &mem_idx)) {
        dev->vk.DestroyImage(dev->device, img, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    vr = dev->vk.AllocateMemory(dev->device, &mai, nullptr, &mem);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyImage(dev->device, img, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    vr = dev->vk.BindImageMemory(dev->device, img, mem, 0u);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyImage(dev->device, img, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = vk_fmt,
        .subresourceRange = {
            .aspectMask = aspect,
            .baseMipLevel = 0u,
            .levelCount = mip_levels,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
    };
    VkImageView view = VK_NULL_HANDLE;
    vr = dev->vk.CreateImageView(dev->device, &ivci, nullptr, &view);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyImage(dev->device, img, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkImageView att_view = VK_NULL_HANDLE;
    if (mip_levels > 1u && (usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) != 0u) {
        VkImageViewCreateInfo att_ci = ivci;
        att_ci.subresourceRange.levelCount = 1u;
        vr = dev->vk.CreateImageView(dev->device, &att_ci, nullptr, &att_view);
        if (vr != VK_SUCCESS) {
            dev->vk.DestroyImageView(dev->device, view, nullptr);
            dev->vk.FreeMemory(dev->device, mem, nullptr);
            dev->vk.DestroyImage(dev->device, img, nullptr);
            int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
            pthread_mutex_unlock(&dev->mu);
            return err;
        }
    }

    uint32_t sampled_slot = BLOOD_VK_INVALID_SLOT;
    uint32_t storage_slot = BLOOD_VK_INVALID_SLOT;

    if ((usage & BLOOD_VK_TEX_SAMPLED) != 0u) {
        sampled_slot = slot_pool_alloc(&dev->sampled_slots);
        if (sampled_slot == BLOOD_VK_INVALID_SLOT) {
            if (att_view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, att_view, nullptr);
            dev->vk.DestroyImageView(dev->device, view, nullptr);
            dev->vk.FreeMemory(dev->device, mem, nullptr);
            dev->vk.DestroyImage(dev->device, img, nullptr);
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_OUT_OF_MEMORY;
        }
        VkDescriptorImageInfo di = {
            .imageView = view,
            .imageLayout = ((usage & BLOOD_VK_TEX_STORAGE) != 0u)
                ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkWriteDescriptorSet w = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = dev->bindless_set,
            .dstBinding = 0u,
            .dstArrayElement = sampled_slot,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = &di,
        };
        dev->vk.UpdateDescriptorSets(dev->device, 1u, &w, 0u, nullptr);
    }

    if ((usage & BLOOD_VK_TEX_STORAGE) != 0u) {
        storage_slot = slot_pool_alloc(&dev->storage_slots);
        if (storage_slot == BLOOD_VK_INVALID_SLOT) {
            slot_pool_free(&dev->sampled_slots, sampled_slot);
            if (att_view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, att_view, nullptr);
            dev->vk.DestroyImageView(dev->device, view, nullptr);
            dev->vk.FreeMemory(dev->device, mem, nullptr);
            dev->vk.DestroyImage(dev->device, img, nullptr);
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_OUT_OF_MEMORY;
        }
        VkDescriptorImageInfo di = {
            .imageView = view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkWriteDescriptorSet w = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = dev->bindless_set,
            .dstBinding = 1u,
            .dstArrayElement = storage_slot,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &di,
        };
        dev->vk.UpdateDescriptorSets(dev->device, 1u, &w, 0u, nullptr);
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->textures, dev->textures_cap, BloodVkTexture, slot, ok);
    if (!ok) {
        slot_pool_free(&dev->sampled_slots, sampled_slot);
        slot_pool_free(&dev->storage_slots, storage_slot);
        if (att_view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, att_view, nullptr);
        dev->vk.DestroyImageView(dev->device, view, nullptr);
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyImage(dev->device, img, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    BloodVkTexture *rec = &dev->textures[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkTexture){
        .gen = g,
        .alive = true,
        .image = img,
        .memory = mem,
        .view = view,
        .att_view = att_view,
        .vk_format = vk_fmt,
        .aspect = aspect,
        .width = width,
        .height = height,
        .format = format,
        .usage = usage,
        .mip_levels = mip_levels,
        .samples = samples,
        .alloc_bytes = mr.size,
        .sampled_slot = sampled_slot,
        .storage_slot = storage_slot,
        .layout = VK_IMAGE_LAYOUT_UNDEFINED,
        .last_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
        .last_access = VK_ACCESS_2_NONE,
    };
    vram_add_texture(dev, mr.size);

    *out_handle = pack_handle(slot, g);
    *out_sampled_slot = sampled_slot;
    *out_storage_slot = storage_slot;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_texture(uint64_t dev_h, uint64_t tex_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkTexture *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, tex_handle, rec);
    if (rec) {
        slot_pool_free(&dev->sampled_slots, rec->sampled_slot);
        slot_pool_free(&dev->storage_slots, rec->storage_slot);
        if (rec->att_view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, rec->att_view, nullptr);
        if (rec->view != VK_NULL_HANDLE) dev->vk.DestroyImageView(dev->device, rec->view, nullptr);
        if (rec->image != VK_NULL_HANDLE) dev->vk.DestroyImage(dev->device, rec->image, nullptr);
        if (rec->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, rec->memory, nullptr);
        vram_sub_texture(dev, rec->alloc_bytes);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

int32_t blood_vk_generate_mipmaps(uint64_t dev_h, uint64_t tex_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    BloodVkTexture *tex = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, tex_handle, tex);
    if (!tex) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (tex->aspect != VK_IMAGE_ASPECT_COLOR_BIT || tex->samples != 1u ||
        (tex->usage & BLOOD_VK_TEX_COPY_SRC) == 0u ||
        (tex->usage & BLOOD_VK_TEX_COPY_DST) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (tex->mip_levels <= 1u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_OK;
    }

    VkFormatProperties fprops = {0};
    dev->vk.GetPhysicalDeviceFormatProperties(dev->phys_device, tex->vk_format, &fprops);
    const VkFormatFeatureFlags need_blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((fprops.optimalTilingFeatures & need_blit) != need_blit) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    VkFilter filter = ((fprops.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u)
        ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = dev->gfx_family,
    };
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &cpool);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vr = dev->vk.AllocateCommandBuffers(dev->device, &cb_ai, &cb);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vr = dev->vk.BeginCommandBuffer(cb, &bi);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkImageLayout old_layout = tex->layout;
    VkPipelineStageFlags2 src_stage = (old_layout == VK_IMAGE_LAYOUT_UNDEFINED)
        ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT
        : (tex->last_stage ? tex->last_stage : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    VkAccessFlags2 src_access = (old_layout == VK_IMAGE_LAYOUT_UNDEFINED)
        ? VK_ACCESS_2_NONE : tex->last_access;

    VkImageLayout final_layout = ((tex->usage & BLOOD_VK_TEX_STORAGE) != 0u)
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAccessFlags2 final_access = ((tex->usage & BLOOD_VK_TEX_STORAGE) != 0u)
        ? (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)
        : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

    // Transition mip 0 -> TRANSFER_SRC_OPTIMAL (preserving mip 0) and mips 1..N-1 -> TRANSFER_DST_OPTIMAL.
    VkImageMemoryBarrier2 init_barriers[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = old_layout,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = tex->image,
            .subresourceRange = { tex->aspect, 0u, 1u, 0u, 1u },
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = tex->image,
            .subresourceRange = { tex->aspect, 1u, tex->mip_levels - 1u, 0u, 1u },
        },
    };
    VkDependencyInfo init_dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 2u,
        .pImageMemoryBarriers = init_barriers,
    };
    dev->vk.CmdPipelineBarrier2(cb, &init_dep);

    int32_t mip_w = (int32_t)tex->width;
    int32_t mip_h = (int32_t)tex->height;
    for (uint32_t i = 1u; i < tex->mip_levels; i++) {
        int32_t next_w = (mip_w > 1) ? (mip_w / 2) : 1;
        int32_t next_h = (mip_h > 1) ? (mip_h / 2) : 1;
        VkImageBlit blit = {
            .srcSubresource = { tex->aspect, i - 1u, 0u, 1u },
            .srcOffsets = { { 0, 0, 0 }, { mip_w, mip_h, 1 } },
            .dstSubresource = { tex->aspect, i, 0u, 1u },
            .dstOffsets = { { 0, 0, 0 }, { next_w, next_h, 1 } },
        };
        dev->vk.CmdBlitImage(
            cb,
            tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            tex->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1u, &blit, filter
        );

        bool is_last = (i + 1u == tex->mip_levels);
        VkImageMemoryBarrier2 step_barriers[2] = {
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .dstAccessMask = final_access,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = final_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = tex->image,
                .subresourceRange = { tex->aspect, i - 1u, 1u, 0u, 1u },
            },
            {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = is_last ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_BLIT_BIT,
                .dstAccessMask = is_last ? final_access : VK_ACCESS_2_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = is_last ? final_layout : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = tex->image,
                .subresourceRange = { tex->aspect, i, 1u, 0u, 1u },
            },
        };
        VkDependencyInfo step_dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 2u,
            .pImageMemoryBarriers = step_barriers,
        };
        dev->vk.CmdPipelineBarrier2(cb, &step_dep);
        mip_w = next_w;
        mip_h = next_h;
    }

    vr = dev->vk.EndCommandBuffer(cb);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint64_t wait_val = dev->next_timeline_value;
    uint64_t sig_val = ++dev->next_timeline_value;
    VkSemaphoreSubmitInfo wait_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = wait_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSemaphoreSubmitInfo sig_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = sig_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkCommandBufferSubmitInfo cb_si = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cb,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = (wait_val > 0u) ? 1u : 0u,
        .pWaitSemaphoreInfos = (wait_val > 0u) ? &wait_si : nullptr,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cb_si,
        .signalSemaphoreInfoCount = 1u,
        .pSignalSemaphoreInfos = &sig_si,
    };
    vr = dev->vk.QueueSubmit2(dev->queues[BLOOD_VK_QUEUE_GRAPHICS], 1u, &sub, VK_NULL_HANDLE);
    if (vr == VK_SUCCESS) {
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &dev->timeline_sem,
            .pValues = &sig_val,
        };
        vr = dev->vk.WaitSemaphores(dev->device, &wi, UINT64_MAX);
    }

    dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
    if (vr == VK_SUCCESS) {
        tex->layout = final_layout;
        tex->last_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        tex->last_access = final_access;
    }
    int32_t rc = map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

int32_t blood_vk_create_sampler(
    uint64_t dev_h,
    const BloodVkSamplerDesc *desc,
    uint64_t *out_handle,
    uint32_t *out_slot
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc || !out_handle || !out_slot) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (desc->max_anisotropy == 0u || desc->max_anisotropy > 16u) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    bool use_aniso = (desc->max_anisotropy > 1u && dev->has_anisotropy);
    float max_aniso = (float)desc->max_anisotropy;
    if (max_aniso > dev->max_sampler_anisotropy) max_aniso = dev->max_sampler_anisotropy;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = map_filter(desc->mag_filter),
        .minFilter = map_filter(desc->min_filter),
        .mipmapMode = map_mip_filter(desc->mip_filter),
        .addressModeU = map_address_mode(desc->address_u),
        .addressModeV = map_address_mode(desc->address_v),
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .anisotropyEnable = use_aniso ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = use_aniso ? max_aniso : 1.0f,
        .maxLod = VK_LOD_CLAMP_NONE,
    };
    VkSampler samp = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateSampler(dev->device, &sci, nullptr, &samp);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t bind_slot = slot_pool_alloc(&dev->sampler_slots);
    if (bind_slot == BLOOD_VK_INVALID_SLOT) {
        dev->vk.DestroySampler(dev->device, samp, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    VkDescriptorImageInfo di = { .sampler = samp };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = dev->bindless_set,
        .dstBinding = 2u,
        .dstArrayElement = bind_slot,
        .descriptorCount = 1u,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = &di,
    };
    dev->vk.UpdateDescriptorSets(dev->device, 1u, &w, 0u, nullptr);

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->samplers, dev->samplers_cap, BloodVkSampler, slot, ok);
    if (!ok) {
        slot_pool_free(&dev->sampler_slots, bind_slot);
        dev->vk.DestroySampler(dev->device, samp, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkSampler *rec = &dev->samplers[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkSampler){ .gen = g, .alive = true, .sampler = samp, .slot = bind_slot };

    *out_handle = pack_handle(slot, g);
    *out_slot = bind_slot;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_sampler(uint64_t dev_h, uint64_t sampler_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkSampler *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->samplers, dev->samplers_cap, sampler_handle, rec);
    if (rec) {
        slot_pool_free(&dev->sampler_slots, rec->slot);
        if (rec->sampler != VK_NULL_HANDLE) dev->vk.DestroySampler(dev->device, rec->sampler, nullptr);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

// ---------------------------------------------------------------------------
// Persistent VkPipelineCache & Hardware Ray Tracing (BLAS / TLAS)
// ---------------------------------------------------------------------------

int32_t blood_vk_pipeline_cache_load(uint64_t dev_h, const uint8_t *data, size_t len) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!data || len == 0u) return BLOOD_VK_OK;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->pipeline_cache == VK_NULL_HANDLE) {
        VkPipelineCacheCreateInfo empty_ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        if (dev->vk.CreatePipelineCache(dev->device, &empty_ci, nullptr, &dev->pipeline_cache) != VK_SUCCESS) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_OUT_OF_MEMORY;
        }
    }
    VkPipelineCacheCreateInfo tmp_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = len,
        .pInitialData = data,
    };
    VkPipelineCache tmp = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreatePipelineCache(dev->device, &tmp_ci, nullptr, &tmp);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_INVALID_DESC);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    vr = dev->vk.MergePipelineCaches(dev->device, dev->pipeline_cache, 1u, &tmp);
    dev->vk.DestroyPipelineCache(dev->device, tmp, nullptr);
    int32_t rc = (vr == VK_SUCCESS) ? BLOOD_VK_OK : map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

int32_t blood_vk_pipeline_cache_save(
    uint64_t dev_h,
    uint8_t *out_buf,
    size_t out_cap,
    uint64_t *out_written
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_written) return BLOOD_VK_ERR_INVALID_HANDLE;
    *out_written = 0u;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->pipeline_cache == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_OK;
    }
    size_t sz = 0u;
    VkResult vr = dev->vk.GetPipelineCacheData(dev->device, dev->pipeline_cache, &sz, nullptr);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    *out_written = (uint64_t)sz;
    if (!out_buf || out_cap == 0u || sz == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_OK;
    }
    if (out_cap < sz) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    size_t copied = sz;
    vr = dev->vk.GetPipelineCacheData(dev->device, dev->pipeline_cache, &copied, out_buf);
    if (vr != VK_SUCCESS && vr != VK_INCOMPLETE) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    *out_written = (uint64_t)copied;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

static int32_t alloc_as_internal_buffer_locked(
    BloodVkDevice *dev,
    uint64_t size,
    VkBufferUsageFlags vk_usage,
    uint32_t memory_kind,
    uint32_t blood_usage,
    VkBuffer *out_buf,
    VkDeviceMemory *out_mem,
    uint64_t *out_alloc_bytes,
    uint64_t *out_addr,
    void **out_mapped,
    bool *out_coherent
) {
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)(size > 0u ? size : 16u),
        .usage = vk_usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = (dev->unique_family_count >= 2u) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = (dev->unique_family_count >= 2u) ? dev->unique_family_count : 0u,
        .pQueueFamilyIndices = (dev->unique_family_count >= 2u) ? dev->unique_families : nullptr,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateBuffer(dev->device, &bci, nullptr, &buf);
    if (vr != VK_SUCCESS) return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);

    VkMemoryRequirements mr = {0};
    dev->vk.GetBufferMemoryRequirements(dev->device, buf, &mr);

    uint32_t mem_idx = 0u;
    bool host_vis = false;
    bool coherent = false;
    if (!select_buffer_memory(dev, mr.memoryTypeBits, memory_kind, blood_usage, &mem_idx, &host_vis, &coherent)) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    if (out_mapped && !host_vis) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags_info,
        .allocationSize = mr.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    vr = dev->vk.AllocateMemory(dev->device, &mai, nullptr, &mem);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }
    vr = dev->vk.BindBufferMemory(dev->device, buf, mem, 0u);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }

    void *mapped = nullptr;
    if (out_mapped) {
        vr = dev->vk.MapMemory(dev->device, mem, 0u, (VkDeviceSize)(size > 0u ? size : 16u), 0u, &mapped);
        if (vr != VK_SUCCESS) {
            dev->vk.FreeMemory(dev->device, mem, nullptr);
            dev->vk.DestroyBuffer(dev->device, buf, nullptr);
            return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        }
    }

    VkBufferDeviceAddressInfo bda_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buf,
    };
    uint64_t addr = dev->vk.GetBufferDeviceAddress(dev->device, &bda_info);
    if (addr == 0u) {
        if (mapped) dev->vk.UnmapMemory(dev->device, mem);
        dev->vk.FreeMemory(dev->device, mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, buf, nullptr);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    *out_buf = buf;
    *out_mem = mem;
    if (out_alloc_bytes) *out_alloc_bytes = mr.size;
    *out_addr = addr;
    if (out_mapped) *out_mapped = mapped;
    if (out_coherent) *out_coherent = coherent;
    return BLOOD_VK_OK;
}

static int32_t submit_as_build_locked(
    BloodVkDevice *dev,
    const VkAccelerationStructureBuildGeometryInfoKHR *build_info,
    const VkAccelerationStructureBuildRangeInfoKHR *range_info,
    uint64_t scratch_size
) {
    uint64_t align = (dev->as_scratch_align > 0u) ? (uint64_t)dev->as_scratch_align : 256u;
    uint64_t alloc_scratch = (scratch_size > 0u ? scratch_size : align) + align;

    VkBuffer scratch_buf = VK_NULL_HANDLE;
    VkDeviceMemory scratch_mem = VK_NULL_HANDLE;
    uint64_t scratch_addr = 0u;
    int32_t arc = alloc_as_internal_buffer_locked(
        dev, alloc_scratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        BLOOD_VK_MEM_DEVICE_LOCAL, BLOOD_VK_BUF_STORAGE,
        &scratch_buf, &scratch_mem, nullptr, &scratch_addr, nullptr, nullptr
    );
    if (arc != BLOOD_VK_OK) return arc;

    uint64_t aligned_scratch = (scratch_addr + (align - 1u)) & ~(align - 1u);
    VkAccelerationStructureBuildGeometryInfoKHR run_info = *build_info;
    run_info.scratchData.deviceAddress = aligned_scratch;

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = dev->gfx_family,
    };
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &cpool);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, scratch_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, scratch_buf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    }

    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vr = dev->vk.AllocateCommandBuffers(dev->device, &cb_ai, &cb);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        dev->vk.FreeMemory(dev->device, scratch_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, scratch_buf, nullptr);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vr = dev->vk.BeginCommandBuffer(cb, &bi);
    if (vr == VK_SUCCESS) {
        VkMemoryBarrier2 pre_mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                             VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                             VK_ACCESS_2_SHADER_READ_BIT,
        };
        VkDependencyInfo pre_dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &pre_mb,
        };
        dev->vk.CmdPipelineBarrier2(cb, &pre_dep);

        const VkAccelerationStructureBuildRangeInfoKHR *range_ptr = range_info;
        dev->vk.CmdBuildAccelerationStructuresKHR(cb, 1u, &run_info, &range_ptr);

        VkMemoryBarrier2 post_mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                             VK_ACCESS_2_SHADER_READ_BIT,
        };
        VkDependencyInfo post_dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_mb,
        };
        dev->vk.CmdPipelineBarrier2(cb, &post_dep);

        vr = dev->vk.EndCommandBuffer(cb);
    }

    if (vr == VK_SUCCESS) {
        uint64_t wait_val = dev->next_timeline_value;
        uint64_t sig_val = ++dev->next_timeline_value;
        VkSemaphoreSubmitInfo wait_si = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = dev->timeline_sem,
            .value = wait_val,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        VkSemaphoreSubmitInfo sig_si = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = dev->timeline_sem,
            .value = sig_val,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        VkCommandBufferSubmitInfo cb_si = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = cb,
        };
        VkSubmitInfo2 sub = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = (wait_val > 0u) ? 1u : 0u,
            .pWaitSemaphoreInfos = (wait_val > 0u) ? &wait_si : nullptr,
            .commandBufferInfoCount = 1u,
            .pCommandBufferInfos = &cb_si,
            .signalSemaphoreInfoCount = 1u,
            .pSignalSemaphoreInfos = &sig_si,
        };
        vr = dev->vk.QueueSubmit2(dev->queues[BLOOD_VK_QUEUE_GRAPHICS], 1u, &sub, VK_NULL_HANDLE);
        if (vr == VK_SUCCESS) {
            VkSemaphoreWaitInfo wi = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                .semaphoreCount = 1u,
                .pSemaphores = &dev->timeline_sem,
                .pValues = &sig_val,
            };
            vr = dev->vk.WaitSemaphores(dev->device, &wi, UINT64_MAX);
        }
    }

    dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
    dev->vk.FreeMemory(dev->device, scratch_mem, nullptr);
    dev->vk.DestroyBuffer(dev->device, scratch_buf, nullptr);
    return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
}

static bool fill_blas_geom(
    const BloodVkBlasDesc *desc,
    VkAccelerationStructureGeometryKHR *out_geom,
    uint32_t *out_prim_count
) {
    if (!desc || desc->vertex_addr == 0u || desc->vertex_count < 3u) return false;
    if (desc->vertex_stride < 12u || (desc->vertex_stride & 3u) != 0u) return false;
    uint32_t prim_count = 0u;
    if (desc->index_count > 0u) {
        if (desc->index_addr == 0u || (desc->index_count % 3u) != 0u) return false;
        prim_count = desc->index_count / 3u;
    } else {
        if ((desc->vertex_count % 3u) != 0u) return false;
        prim_count = desc->vertex_count / 3u;
    }
    if (prim_count == 0u) return false;

    *out_geom = (VkAccelerationStructureGeometryKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = (desc->opaque != 0u) ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0u,
        .geometry = {
            .triangles = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
                .vertexData = { .deviceAddress = desc->vertex_addr },
                .vertexStride = (VkDeviceSize)desc->vertex_stride,
                .maxVertex = desc->vertex_count - 1u,
                .indexType = (desc->index_count > 0u) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_NONE_KHR,
                .indexData = { .deviceAddress = (desc->index_count > 0u) ? desc->index_addr : 0u },
            },
        },
    };
    *out_prim_count = prim_count;
    return true;
}

int32_t blood_vk_build_blas(
    uint64_t dev_h,
    const BloodVkBlasDesc *desc,
    uint64_t *out_handle,
    uint64_t *out_device_addr
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc || !out_handle || !out_device_addr) return BLOOD_VK_ERR_INVALID_HANDLE;
    VkAccelerationStructureGeometryKHR geom = {0};
    uint32_t prim_count = 0u;
    if (!fill_blas_geom(desc, &geom, &prim_count)) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.ray_query == 0u || !dev->vk.CreateAccelerationStructureKHR) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkBuildAccelerationStructureFlagsKHR build_flags =
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
        ((desc->allow_update != 0u) ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR : 0u);
    VkAccelerationStructureBuildGeometryInfoKHR build_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = build_flags,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1u,
        .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    dev->vk.GetAccelerationStructureBuildSizesKHR(
        dev->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &build_info, &prim_count, &sizes
    );

    VkBuffer as_buf = VK_NULL_HANDLE;
    VkDeviceMemory as_mem = VK_NULL_HANDLE;
    uint64_t as_alloc_bytes = 0u;
    uint64_t as_buf_addr = 0u;
    int32_t rc = alloc_as_internal_buffer_locked(
        dev, sizes.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
        BLOOD_VK_MEM_DEVICE_LOCAL, BLOOD_VK_BUF_STORAGE,
        &as_buf, &as_mem, &as_alloc_bytes, &as_buf_addr, nullptr, nullptr
    );
    if (rc != BLOOD_VK_OK) {
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    VkAccelerationStructureCreateInfoKHR asci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = as_buf,
        .offset = 0u,
        .size = sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    VkAccelerationStructureKHR as = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateAccelerationStructureKHR(dev->device, &asci, nullptr, &as);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    build_info.dstAccelerationStructure = as;
    VkAccelerationStructureBuildRangeInfoKHR range_info = {
        .primitiveCount = prim_count,
        .primitiveOffset = 0u,
        .firstVertex = 0u,
        .transformOffset = 0u,
    };
    rc = submit_as_build_locked(dev, &build_info, &range_info, sizes.buildScratchSize);
    if (rc != BLOOD_VK_OK) {
        dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    VkAccelerationStructureDeviceAddressInfoKHR addr_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = as,
    };
    uint64_t as_addr = dev->vk.GetAccelerationStructureDeviceAddressKHR(dev->device, &addr_info);

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->blases, dev->blases_cap, BloodVkBlas, slot, ok);
    if (!ok) {
        dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkBlas *rec = &dev->blases[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkBlas){
        .gen = g,
        .alive = true,
        .as = as,
        .buffer = as_buf,
        .memory = as_mem,
        .alloc_bytes = as_alloc_bytes,
        .device_addr = as_addr,
        .primitive_count = prim_count,
        .build_flags = build_flags,
        .opaque = (desc->opaque != 0u),
        .allow_update = (desc->allow_update != 0u),
    };
    vram_add_buffer(dev, as_alloc_bytes);
    *out_handle = pack_handle(slot, g);
    *out_device_addr = as_addr;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_refit_blas(uint64_t dev_h, uint64_t blas_handle, const BloodVkBlasDesc *desc) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc) return BLOOD_VK_ERR_INVALID_HANDLE;
    VkAccelerationStructureGeometryKHR geom = {0};
    uint32_t prim_count = 0u;
    if (!fill_blas_geom(desc, &geom, &prim_count)) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.ray_query == 0u || !dev->vk.CmdBuildAccelerationStructuresKHR) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkBlas *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->blases, dev->blases_cap, blas_handle, rec);
    if (!rec) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!rec->allow_update) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (prim_count != rec->primitive_count || ((desc->opaque != 0u) != rec->opaque)) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_DESC;
    }

    VkAccelerationStructureBuildGeometryInfoKHR build_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = rec->build_flags,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR,
        .srcAccelerationStructure = rec->as,
        .dstAccelerationStructure = rec->as,
        .geometryCount = 1u,
        .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    dev->vk.GetAccelerationStructureBuildSizesKHR(
        dev->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &build_info, &prim_count, &sizes
    );
    VkAccelerationStructureBuildRangeInfoKHR range_info = {
        .primitiveCount = prim_count,
    };
    uint64_t scratch_sz = (sizes.updateScratchSize > 0u) ? sizes.updateScratchSize : sizes.buildScratchSize;
    int32_t rc = submit_as_build_locked(dev, &build_info, &range_info, scratch_sz);
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

void blood_vk_destroy_blas(uint64_t dev_h, uint64_t blas_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkBlas *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->blases, dev->blases_cap, blas_handle, rec);
    if (rec) {
        if (rec->as != VK_NULL_HANDLE && dev->vk.DestroyAccelerationStructureKHR) {
            dev->vk.DestroyAccelerationStructureKHR(dev->device, rec->as, nullptr);
        }
        if (rec->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, rec->buffer, nullptr);
        if (rec->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, rec->memory, nullptr);
        vram_sub_buffer(dev, rec->alloc_bytes);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

static int32_t upload_tlas_instances_locked(
    BloodVkDevice *dev,
    const BloodVkTlasInstance *instances,
    size_t instance_count,
    VkBuffer *out_buf,
    VkDeviceMemory *out_mem,
    uint64_t *out_addr
) {
    size_t alloc_count = (instance_count > 0u) ? instance_count : 1u;
    uint64_t bytes = (uint64_t)alloc_count * (uint64_t)sizeof(VkAccelerationStructureInstanceKHR);
    void *mapped = nullptr;
    bool coherent = false;
    int32_t rc = alloc_as_internal_buffer_locked(
        dev, bytes,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        BLOOD_VK_MEM_HOST_UPLOAD,
        BLOOD_VK_BUF_MAP_WRITE | BLOOD_VK_BUF_STORAGE,
        out_buf, out_mem, nullptr, out_addr, &mapped, &coherent
    );
    if (rc != BLOOD_VK_OK) return rc;

    memset(mapped, 0, (size_t)bytes);
    VkAccelerationStructureInstanceKHR *dst = (VkAccelerationStructureInstanceKHR *)mapped;
    for (size_t i = 0u; i < instance_count; i++) {
        const BloodVkTlasInstance *src = &instances[i];
        VkAccelerationStructureInstanceKHR inst = {0};
        for (uint32_t r = 0u; r < 3u; r++) {
            for (uint32_t c = 0u; c < 4u; c++) {
                inst.transform.matrix[r][c] = src->transform[r * 4u + c];
            }
        }
        inst.instanceCustomIndex = src->custom_index & 0x00FFFFFFu;
        inst.mask = src->mask & 0xFFu;
        inst.instanceShaderBindingTableRecordOffset = 0u;
        inst.flags = src->flags & 0xFFu;
        inst.accelerationStructureReference = src->blas_addr;
        dst[i] = inst;
    }
    if (!coherent) {
        VkMappedMemoryRange rng = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = *out_mem,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        dev->vk.FlushMappedMemoryRanges(dev->device, 1u, &rng);
    }
    dev->vk.UnmapMemory(dev->device, *out_mem);
    return BLOOD_VK_OK;
}

int32_t blood_vk_build_tlas(
    uint64_t dev_h,
    const BloodVkTlasInstance *instances,
    size_t instance_count,
    uint32_t allow_update,
    uint64_t *out_handle,
    uint64_t *out_device_addr,
    uint32_t *out_slot
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_handle || !out_device_addr || !out_slot) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (instance_count > 0u && !instances) return BLOOD_VK_ERR_INVALID_DESC;
    if (instance_count > (size_t)UINT32_MAX) return BLOOD_VK_ERR_INVALID_DESC;
    for (size_t i = 0u; i < instance_count; i++) {
        if (instances[i].blas_addr == 0u || instances[i].custom_index > 0x00FFFFFFu) {
            return BLOOD_VK_ERR_INVALID_DESC;
        }
    }

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.ray_query == 0u || !dev->vk.CreateAccelerationStructureKHR) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkBuffer inst_buf = VK_NULL_HANDLE;
    VkDeviceMemory inst_mem = VK_NULL_HANDLE;
    uint64_t inst_addr = 0u;
    int32_t rc = upload_tlas_instances_locked(dev, instances, instance_count, &inst_buf, &inst_mem, &inst_addr);
    if (rc != BLOOD_VK_OK) {
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    uint32_t prim_count = (uint32_t)instance_count;
    VkAccelerationStructureGeometryKHR geom = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry = {
            .instances = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                .arrayOfPointers = VK_FALSE,
                .data = { .deviceAddress = inst_addr },
            },
        },
    };
    VkBuildAccelerationStructureFlagsKHR build_flags =
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
        ((allow_update != 0u) ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR : 0u);
    VkAccelerationStructureBuildGeometryInfoKHR build_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = build_flags,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1u,
        .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    dev->vk.GetAccelerationStructureBuildSizesKHR(
        dev->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &build_info, &prim_count, &sizes
    );

    VkBuffer as_buf = VK_NULL_HANDLE;
    VkDeviceMemory as_mem = VK_NULL_HANDLE;
    uint64_t as_alloc_bytes = 0u;
    uint64_t as_buf_addr = 0u;
    rc = alloc_as_internal_buffer_locked(
        dev, sizes.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
        BLOOD_VK_MEM_DEVICE_LOCAL, BLOOD_VK_BUF_STORAGE,
        &as_buf, &as_mem, &as_alloc_bytes, &as_buf_addr, nullptr, nullptr
    );
    if (rc != BLOOD_VK_OK) {
        dev->vk.FreeMemory(dev->device, inst_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, inst_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    VkAccelerationStructureCreateInfoKHR asci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = as_buf,
        .offset = 0u,
        .size = sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    };
    VkAccelerationStructureKHR as = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateAccelerationStructureKHR(dev->device, &asci, nullptr, &as);
    if (vr != VK_SUCCESS) {
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        dev->vk.FreeMemory(dev->device, inst_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, inst_buf, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    build_info.dstAccelerationStructure = as;
    VkAccelerationStructureBuildRangeInfoKHR range_info = {
        .primitiveCount = prim_count,
    };
    rc = submit_as_build_locked(dev, &build_info, &range_info, sizes.buildScratchSize);
    dev->vk.FreeMemory(dev->device, inst_mem, nullptr);
    dev->vk.DestroyBuffer(dev->device, inst_buf, nullptr);
    if (rc != BLOOD_VK_OK) {
        dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    uint32_t bind_slot = slot_pool_alloc(&dev->tlas_slots);
    if (bind_slot == BLOOD_VK_INVALID_SLOT) {
        dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    // Pre-allocate persistent aligned update scratch buffer when `allow_update` is enabled so
    // `blood_vk_cmd_refit_tlas` performs 0 per-frame heap or VkDeviceMemory allocations.
    VkBuffer scratch_buf = VK_NULL_HANDLE;
    VkDeviceMemory scratch_mem = VK_NULL_HANDLE;
    uint64_t scratch_alloc_bytes = 0u;
    uint64_t scratch_aligned_addr = 0u;
    if (allow_update != 0u) {
        uint64_t align = (dev->as_scratch_align > 0u) ? (uint64_t)dev->as_scratch_align : 256u;
        uint64_t need_scratch = (sizes.updateScratchSize > sizes.buildScratchSize)
            ? sizes.updateScratchSize : sizes.buildScratchSize;
        uint64_t alloc_scratch = (need_scratch > 0u ? need_scratch : align) + align;
        uint64_t scratch_raw_addr = 0u;
        rc = alloc_as_internal_buffer_locked(
            dev, alloc_scratch, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            BLOOD_VK_MEM_DEVICE_LOCAL, BLOOD_VK_BUF_STORAGE,
            &scratch_buf, &scratch_mem, &scratch_alloc_bytes, &scratch_raw_addr, nullptr, nullptr
        );
        if (rc != BLOOD_VK_OK) {
            slot_pool_free(&dev->tlas_slots, bind_slot);
            dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
            dev->vk.FreeMemory(dev->device, as_mem, nullptr);
            dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
            pthread_mutex_unlock(&dev->mu);
            return rc;
        }
        scratch_aligned_addr = (scratch_raw_addr + (align - 1u)) & ~(align - 1u);
    }

    VkWriteDescriptorSetAccelerationStructureKHR as_w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &as,
    };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = &as_w,
        .dstSet = dev->bindless_set,
        .dstBinding = 3u,
        .dstArrayElement = bind_slot,
        .descriptorCount = 1u,
        .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
    };
    dev->vk.UpdateDescriptorSets(dev->device, 1u, &w, 0u, nullptr);

    VkAccelerationStructureDeviceAddressInfoKHR addr_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = as,
    };
    uint64_t as_addr = dev->vk.GetAccelerationStructureDeviceAddressKHR(dev->device, &addr_info);

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->tlases, dev->tlases_cap, BloodVkTlas, slot, ok);
    if (!ok) {
        slot_pool_free(&dev->tlas_slots, bind_slot);
        if (scratch_buf != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, scratch_buf, nullptr);
        if (scratch_mem != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, scratch_mem, nullptr);
        dev->vk.DestroyAccelerationStructureKHR(dev->device, as, nullptr);
        dev->vk.FreeMemory(dev->device, as_mem, nullptr);
        dev->vk.DestroyBuffer(dev->device, as_buf, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkTlas *rec = &dev->tlases[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkTlas){
        .gen = g,
        .alive = true,
        .as = as,
        .buffer = as_buf,
        .memory = as_mem,
        .alloc_bytes = as_alloc_bytes,
        .device_addr = as_addr,
        .scratch_buffer = scratch_buf,
        .scratch_memory = scratch_mem,
        .scratch_alloc_bytes = scratch_alloc_bytes,
        .scratch_aligned_addr = scratch_aligned_addr,
        .slot = bind_slot,
        .instance_count = prim_count,
        .build_flags = build_flags,
        .allow_update = (allow_update != 0u),
    };
    vram_add_buffer(dev, as_alloc_bytes + scratch_alloc_bytes);
    *out_handle = pack_handle(slot, g);
    *out_device_addr = as_addr;
    *out_slot = bind_slot;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_refit_tlas(
    uint64_t dev_h,
    uint64_t tlas_handle,
    const BloodVkTlasInstance *instances,
    size_t instance_count
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (instance_count > 0u && !instances) return BLOOD_VK_ERR_INVALID_DESC;
    if (instance_count > (size_t)UINT32_MAX) return BLOOD_VK_ERR_INVALID_DESC;
    for (size_t i = 0u; i < instance_count; i++) {
        if (instances[i].blas_addr == 0u || instances[i].custom_index > 0x00FFFFFFu) {
            return BLOOD_VK_ERR_INVALID_DESC;
        }
    }

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.ray_query == 0u || !dev->vk.CmdBuildAccelerationStructuresKHR) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkTlas *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->tlases, dev->tlases_cap, tlas_handle, rec);
    if (!rec) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!rec->allow_update) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if ((uint32_t)instance_count != rec->instance_count) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_DESC;
    }

    VkBuffer inst_buf = VK_NULL_HANDLE;
    VkDeviceMemory inst_mem = VK_NULL_HANDLE;
    uint64_t inst_addr = 0u;
    int32_t rc = upload_tlas_instances_locked(dev, instances, instance_count, &inst_buf, &inst_mem, &inst_addr);
    if (rc != BLOOD_VK_OK) {
        pthread_mutex_unlock(&dev->mu);
        return rc;
    }

    uint32_t prim_count = (uint32_t)instance_count;
    VkAccelerationStructureGeometryKHR geom = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry = {
            .instances = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                .arrayOfPointers = VK_FALSE,
                .data = { .deviceAddress = inst_addr },
            },
        },
    };
    VkAccelerationStructureBuildGeometryInfoKHR build_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = rec->build_flags,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR,
        .srcAccelerationStructure = rec->as,
        .dstAccelerationStructure = rec->as,
        .geometryCount = 1u,
        .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    dev->vk.GetAccelerationStructureBuildSizesKHR(
        dev->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &build_info, &prim_count, &sizes
    );
    VkAccelerationStructureBuildRangeInfoKHR range_info = {
        .primitiveCount = prim_count,
    };
    uint64_t scratch_sz = (sizes.updateScratchSize > 0u) ? sizes.updateScratchSize : sizes.buildScratchSize;
    rc = submit_as_build_locked(dev, &build_info, &range_info, scratch_sz);
    dev->vk.FreeMemory(dev->device, inst_mem, nullptr);
    dev->vk.DestroyBuffer(dev->device, inst_buf, nullptr);
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

int32_t blood_vk_cmd_refit_tlas(
    uint64_t dev_h,
    uint64_t enc_h,
    uint64_t tlas_handle,
    uint64_t instance_buf_handle,
    uint64_t instance_offset,
    uint32_t instance_count
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((instance_offset & 15u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.ray_query == 0u || !dev->vk.CmdBuildAccelerationStructuresKHR) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkEncoder *enc = nullptr;
    BloodVkTlas *rec = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->tlases, dev->tlases_cap, tlas_handle, rec);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, instance_buf_handle, ibuf);
    if (!enc || enc->state != BLOOD_ENC_OPEN || !rec || !ibuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (enc->queue_kind == BLOOD_VK_QUEUE_TRANSFER &&
        dev->transfer_family != dev->gfx_family &&
        dev->transfer_family != dev->compute_family) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (!rec->allow_update || rec->scratch_aligned_addr == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_ACCEL_INPUT) == 0u || ibuf->device_addr == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (instance_count != rec->instance_count) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_DESC;
    }
    uint64_t inst_bytes = (uint64_t)instance_count * (uint64_t)sizeof(VkAccelerationStructureInstanceKHR);
    if (instance_offset > ibuf->size || inst_bytes > ibuf->size - instance_offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    uint64_t inst_addr = ibuf->device_addr + instance_offset;
    if ((inst_addr & 15u) != 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_UNALIGNED;
    }

    VkMemoryBarrier2 pre_mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                         VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                         VK_ACCESS_2_SHADER_READ_BIT,
    };
    VkDependencyInfo pre_dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &pre_mb,
    };
    dev->vk.CmdPipelineBarrier2(enc->cmd, &pre_dep);

    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(enc->cmd, enc->ts_pool, 0u, 2u);
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, enc->ts_pool, 0u);
    }

    VkAccelerationStructureGeometryKHR geom = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry = {
            .instances = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                .arrayOfPointers = VK_FALSE,
                .data = { .deviceAddress = inst_addr },
            },
        },
    };
    VkAccelerationStructureBuildGeometryInfoKHR build_info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = rec->build_flags,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR,
        .srcAccelerationStructure = rec->as,
        .dstAccelerationStructure = rec->as,
        .geometryCount = 1u,
        .pGeometries = &geom,
        .scratchData = { .deviceAddress = rec->scratch_aligned_addr },
    };
    VkAccelerationStructureBuildRangeInfoKHR range_info = {
        .primitiveCount = instance_count,
    };
    const VkAccelerationStructureBuildRangeInfoKHR *range_ptr = &range_info;
    dev->vk.CmdBuildAccelerationStructuresKHR(enc->cmd, 1u, &build_info, &range_ptr);

    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, enc->ts_pool, 1u);
        enc->ts_written = true;
    }

    VkMemoryBarrier2 post_mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        .srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                         VK_ACCESS_2_SHADER_READ_BIT |
                         VK_ACCESS_2_MEMORY_READ_BIT |
                         VK_ACCESS_2_MEMORY_WRITE_BIT,
    };
    VkDependencyInfo post_dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &post_mb,
    };
    dev->vk.CmdPipelineBarrier2(enc->cmd, &post_dep);

    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_tlas(uint64_t dev_h, uint64_t tlas_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkTlas *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->tlases, dev->tlases_cap, tlas_handle, rec);
    if (rec) {
        slot_pool_free(&dev->tlas_slots, rec->slot);
        if (rec->as != VK_NULL_HANDLE && dev->vk.DestroyAccelerationStructureKHR) {
            dev->vk.DestroyAccelerationStructureKHR(dev->device, rec->as, nullptr);
        }
        if (rec->buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, rec->buffer, nullptr);
        if (rec->memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, rec->memory, nullptr);
        if (rec->scratch_buffer != VK_NULL_HANDLE) dev->vk.DestroyBuffer(dev->device, rec->scratch_buffer, nullptr);
        if (rec->scratch_memory != VK_NULL_HANDLE) dev->vk.FreeMemory(dev->device, rec->scratch_memory, nullptr);
        vram_sub_buffer(dev, rec->alloc_bytes + rec->scratch_alloc_bytes);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

// ---------------------------------------------------------------------------
// Shaders & Pipelines
// ---------------------------------------------------------------------------

int32_t blood_vk_compile_shader(uint64_t dev_h, const uint8_t *spirv_bytes, size_t spirv_len, uint64_t *out_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_handle) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!spirv_bytes || spirv_len < 20u || (spirv_len & 3u) != 0u) return BLOOD_VK_ERR_INVALID_SHADER;

    uint32_t magic = 0u;
    memcpy(&magic, spirv_bytes, sizeof(magic));
    if (magic != 0x07230203u) return BLOOD_VK_ERR_INVALID_SHADER;

    // Copy to aligned u32 buffer in case caller slice isn't 4-byte aligned.
    uint32_t *words = (uint32_t *)malloc(spirv_len);
    if (!words) return BLOOD_VK_ERR_OUT_OF_MEMORY;
    memcpy(words, spirv_bytes, spirv_len);

    // Structural SPIR-V header & instruction-framing sanity check so corrupt/truncated blobs
    // fail cleanly with INVALID_SHADER before reaching Vulkan validation layers.
    size_t word_total = spirv_len / 4u;
    if (words[3] == 0u || words[4] != 0u) {
        free(words);
        return BLOOD_VK_ERR_INVALID_SHADER;
    }
    size_t pc = 5u;
    bool uses_mesh_cap = false;
    bool uses_ray_query_cap = false;
    bool uses_float16_cap = false;
    bool uses_int64_atomics_cap = false;
    bool uses_storage_buf_16_cap = false;
    bool uses_push_16_cap = false;
    while (pc < word_total) {
        uint32_t hdr = words[pc];
        uint32_t wc = hdr >> 16u;
        uint32_t op = hdr & 0xFFFFu;
        if (wc == 0u || pc + wc > word_total) {
            free(words);
            return BLOOD_VK_ERR_INVALID_SHADER;
        }
        // OpCapability (17): fail closed before vkCreateShaderModule when optional cap is disabled
        if (op == 17u && wc == 2u) {
            uint32_t cap = words[pc + 1u];
            if (cap == 9u)    uses_float16_cap = true;        // SpvCapabilityFloat16
            if (cap == 12u)   uses_int64_atomics_cap = true;  // SpvCapabilityInt64Atomics
            if (cap == 4433u) uses_storage_buf_16_cap = true; // SpvCapabilityStorageBuffer16BitAccess
            if (cap == 4435u) uses_push_16_cap = true;        // SpvCapabilityStoragePushConstant16
            if (cap == 5283u) uses_mesh_cap = true;           // SpvCapabilityMeshShadingEXT
            if (cap == 4472u) uses_ray_query_cap = true;      // SpvCapabilityRayQueryKHR
        }
        pc += wc;
    }

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        free(words);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if ((uses_mesh_cap && dev->caps.mesh_shader == 0u) ||
        (uses_ray_query_cap && dev->caps.ray_query == 0u) ||
        (uses_float16_cap && dev->caps.float16 == 0u) ||
        (uses_int64_atomics_cap && !dev->has_int64_atomics) ||
        (uses_storage_buf_16_cap && !dev->has_storage_buf_16) ||
        (uses_push_16_cap && !dev->has_push_16)) {
        pthread_mutex_unlock(&dev->mu);
        free(words);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spirv_len,
        .pCode = words,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateShaderModule(dev->device, &smci, nullptr, &mod);
    free(words);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_INVALID_SHADER);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->shaders, dev->shaders_cap, BloodVkShader, slot, ok);
    if (!ok) {
        dev->vk.DestroyShaderModule(dev->device, mod, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkShader *rec = &dev->shaders[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkShader){ .gen = g, .alive = true, .module = mod };
    *out_handle = pack_handle(slot, g);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_shader(uint64_t dev_h, uint64_t shader_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkShader *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, shader_handle, rec);
    if (rec) {
        if (rec->module != VK_NULL_HANDLE) dev->vk.DestroyShaderModule(dev->device, rec->module, nullptr);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

enum {
    BLOOD_COMP_CAP_NONE = 0u,
    BLOOD_COMP_CAP_SUBGROUPS = 1u,
    BLOOD_COMP_CAP_RAY_QUERY = 2u,
};

static int32_t create_compute_pipeline_impl(
    uint64_t dev_h,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint32_t req_cap,
    uint64_t *out_handle
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_handle) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!entry_name || entry_len == 0u || entry_len >= 256u) return BLOOD_VK_ERR_INVALID_PIPELINE;
    if (push_bytes > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((push_bytes & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    char entry_cstr[256];
    memcpy(entry_cstr, entry_name, entry_len);
    entry_cstr[entry_len] = '\0';

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (req_cap == BLOOD_COMP_CAP_SUBGROUPS && dev->caps.subgroups == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    if (req_cap == BLOOD_COMP_CAP_RAY_QUERY && dev->caps.ray_query == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkShader *sh = nullptr;
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, shader_handle, sh);
    if (!sh) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sh->module,
            .pName = entry_cstr,
        },
        .layout = dev->pipeline_layout,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateComputePipelines(dev->device, dev->pipeline_cache, 1u, &cpci, nullptr, &pipe);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_INVALID_PIPELINE);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->pipelines, dev->pipelines_cap, BloodVkPipeline, slot, ok);
    if (!ok) {
        dev->vk.DestroyPipeline(dev->device, pipe, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkPipeline *rec = &dev->pipelines[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkPipeline){
        .gen = g,
        .alive = true,
        .is_compute = true,
        .is_mesh = false,
        .pipeline = pipe,
        .push_bytes = push_bytes,
    };
    *out_handle = pack_handle(slot, g);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_create_compute_pipeline(
    uint64_t dev_h,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
) {
    return create_compute_pipeline_impl(dev_h, shader_handle, entry_name, entry_len, push_bytes, BLOOD_COMP_CAP_NONE, out_handle);
}

int32_t blood_vk_create_subgroup_compute_pipeline(
    uint64_t dev_h,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
) {
    return create_compute_pipeline_impl(dev_h, shader_handle, entry_name, entry_len, push_bytes, BLOOD_COMP_CAP_SUBGROUPS, out_handle);
}

int32_t blood_vk_create_ray_query_compute_pipeline(
    uint64_t dev_h,
    uint64_t shader_handle,
    const uint8_t *entry_name,
    size_t entry_len,
    uint32_t push_bytes,
    uint64_t *out_handle
) {
    return create_compute_pipeline_impl(dev_h, shader_handle, entry_name, entry_len, push_bytes, BLOOD_COMP_CAP_RAY_QUERY, out_handle);
}

void blood_vk_destroy_compute_pipeline(uint64_t dev_h, uint64_t pipe_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkPipeline *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, pipe_handle, rec);
    if (rec && rec->is_compute) {
        if (rec->pipeline != VK_NULL_HANDLE) dev->vk.DestroyPipeline(dev->device, rec->pipeline, nullptr);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

int32_t blood_vk_create_render_pipeline(
    uint64_t dev_h,
    uint64_t vs_shader,
    const uint8_t *vs_entry,
    size_t vs_entry_len,
    uint64_t fs_shader,
    const uint8_t *fs_entry,
    size_t fs_entry_len,
    const BloodVkRenderPipelineDesc *desc,
    uint64_t *out_handle
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc || !out_handle) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!vs_entry || vs_entry_len == 0u || vs_entry_len >= 256u ||
        !fs_entry || fs_entry_len == 0u || fs_entry_len >= 256u) {
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (desc->push_bytes > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((desc->push_bytes & 3u) != 0u || (desc->vertex_stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    VkFormat color_fmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags color_aspect = 0u;
    if (!map_texture_format(desc->color_format, &color_fmt, &color_aspect) ||
        color_aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        return BLOOD_VK_ERR_INVALID_DESC;
    }
    VkFormat depth_fmt = VK_FORMAT_UNDEFINED;
    if (desc->has_depth != 0u) {
        VkImageAspectFlags depth_aspect = 0u;
        if (!map_texture_format(desc->depth_format, &depth_fmt, &depth_aspect) ||
            depth_aspect != VK_IMAGE_ASPECT_DEPTH_BIT) {
            return BLOOD_VK_ERR_INVALID_DESC;
        }
    }

    char vs_cstr[256], fs_cstr[256];
    memcpy(vs_cstr, vs_entry, vs_entry_len);
    vs_cstr[vs_entry_len] = '\0';
    memcpy(fs_cstr, fs_entry, fs_entry_len);
    fs_cstr[fs_entry_len] = '\0';

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (desc->wireframe != 0u && !dev->has_fill_mode_non_solid) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    BloodVkShader *vsh = nullptr;
    BloodVkShader *fsh = nullptr;
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, vs_shader, vsh);
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, fs_shader, fsh);
    if (!vsh || !fsh) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vsh->module,
            .pName = vs_cstr,
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fsh->module,
            .pName = fs_cstr,
        },
    };

    VkVertexInputBindingDescription vib = {
        .binding = 0u,
        .stride = desc->vertex_stride,
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkPipelineVertexInputStateCreateInfo vi_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = (desc->vertex_stride > 0u) ? 1u : 0u,
        .pVertexBindingDescriptions = (desc->vertex_stride > 0u) ? &vib : nullptr,
    };

    VkPipelineInputAssemblyStateCreateInfo ia_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };

    VkPipelineViewportStateCreateInfo vp_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1u,
        .scissorCount = 1u,
    };

    VkPipelineRasterizationStateCreateInfo rs_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = (desc->wireframe != 0u) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
        .cullMode = map_cull_mode(desc->cull),
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f,
    };

    VkPipelineMultisampleStateCreateInfo ms_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (desc->samples == 4u) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
    };

    bool depth_test = (desc->has_depth != 0u) &&
        (desc->depth_write != 0u || desc->depth_compare != BLOOD_VK_CMP_ALWAYS);
    VkPipelineDepthStencilStateCreateInfo ds_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (desc->has_depth != 0u && desc->depth_write != 0u) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = map_compare_op(desc->depth_compare),
    };

    VkPipelineColorBlendAttachmentState cb_att = {
        .blendEnable = (desc->alpha_blend != 0u) ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1u,
        .pAttachments = &cb_att,
    };

    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2u,
        .pDynamicStates = dyn_states,
    };

    VkPipelineRenderingCreateInfo rend_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_fmt,
        .depthAttachmentFormat = (desc->has_depth != 0u) ? depth_fmt : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
    };

    VkGraphicsPipelineCreateInfo gp_ci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rend_ci,
        .stageCount = 2u,
        .pStages = stages,
        .pVertexInputState = &vi_ci,
        .pInputAssemblyState = &ia_ci,
        .pViewportState = &vp_ci,
        .pRasterizationState = &rs_ci,
        .pMultisampleState = &ms_ci,
        .pDepthStencilState = &ds_ci,
        .pColorBlendState = &cb_ci,
        .pDynamicState = &dyn_ci,
        .layout = dev->pipeline_layout,
        .renderPass = VK_NULL_HANDLE,
    };

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateGraphicsPipelines(dev->device, dev->pipeline_cache, 1u, &gp_ci, nullptr, &pipe);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_INVALID_PIPELINE);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->pipelines, dev->pipelines_cap, BloodVkPipeline, slot, ok);
    if (!ok) {
        dev->vk.DestroyPipeline(dev->device, pipe, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkPipeline *rec = &dev->pipelines[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkPipeline){
        .gen = g,
        .alive = true,
        .is_compute = false,
        .pipeline = pipe,
        .push_bytes = desc->push_bytes,
        .color_format = desc->color_format,
        .has_depth = (desc->has_depth != 0u),
        .depth_format = desc->depth_format,
        .samples = desc->samples,
    };
    *out_handle = pack_handle(slot, g);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_create_mesh_pipeline(
    uint64_t dev_h,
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
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc || !out_handle) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (!mesh_entry || mesh_entry_len == 0u || mesh_entry_len >= 256u ||
        !fs_entry || fs_entry_len == 0u || fs_entry_len >= 256u) {
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (task_shader != 0u && (!task_entry || task_entry_len == 0u || task_entry_len >= 256u)) {
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (desc->push_bytes > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((desc->push_bytes & 3u) != 0u || (desc->vertex_stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    VkFormat color_fmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags color_aspect = 0u;
    if (!map_texture_format(desc->color_format, &color_fmt, &color_aspect) ||
        color_aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        return BLOOD_VK_ERR_INVALID_DESC;
    }
    VkFormat depth_fmt = VK_FORMAT_UNDEFINED;
    if (desc->has_depth != 0u) {
        VkImageAspectFlags depth_aspect = 0u;
        if (!map_texture_format(desc->depth_format, &depth_fmt, &depth_aspect) ||
            depth_aspect != VK_IMAGE_ASPECT_DEPTH_BIT) {
            return BLOOD_VK_ERR_INVALID_DESC;
        }
    }

    char task_cstr[256], mesh_cstr[256], fs_cstr[256];
    if (task_shader != 0u) {
        memcpy(task_cstr, task_entry, task_entry_len);
        task_cstr[task_entry_len] = '\0';
    } else {
        task_cstr[0] = '\0';
    }
    memcpy(mesh_cstr, mesh_entry, mesh_entry_len);
    mesh_cstr[mesh_entry_len] = '\0';
    memcpy(fs_cstr, fs_entry, fs_entry_len);
    fs_cstr[fs_entry_len] = '\0';

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    if (dev->caps.mesh_shader == 0u || !dev->vk.CmdDrawMeshTasksEXT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    if (task_shader != 0u && !dev->has_task_shader) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    if (desc->wireframe != 0u && !dev->has_fill_mode_non_solid) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    BloodVkShader *tsh = nullptr;
    BloodVkShader *msh = nullptr;
    BloodVkShader *fsh = nullptr;
    if (task_shader != 0u) {
        BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, task_shader, tsh);
        if (!tsh) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_INVALID_HANDLE;
        }
    }
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, mesh_shader, msh);
    BLOOD_TABLE_LOOKUP(dev->shaders, dev->shaders_cap, fs_shader, fsh);
    if (!msh || !fsh) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    VkPipelineShaderStageCreateInfo stages[3] = {0};
    uint32_t stage_count = 0u;
    if (tsh) {
        stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_TASK_BIT_EXT,
            .module = tsh->module,
            .pName = task_cstr,
        };
    }
    stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_MESH_BIT_EXT,
        .module = msh->module,
        .pName = mesh_cstr,
    };
    stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
        .module = fsh->module,
        .pName = fs_cstr,
    };

    VkPipelineViewportStateCreateInfo vp_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1u,
        .scissorCount = 1u,
    };

    VkPipelineRasterizationStateCreateInfo rs_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = (desc->wireframe != 0u) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
        .cullMode = map_cull_mode(desc->cull),
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f,
    };

    VkPipelineMultisampleStateCreateInfo ms_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (desc->samples == 4u) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
    };

    bool depth_test = (desc->has_depth != 0u) &&
        (desc->depth_write != 0u || desc->depth_compare != BLOOD_VK_CMP_ALWAYS);
    VkPipelineDepthStencilStateCreateInfo ds_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (desc->has_depth != 0u && desc->depth_write != 0u) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = map_compare_op(desc->depth_compare),
    };

    VkPipelineColorBlendAttachmentState cb_att = {
        .blendEnable = (desc->alpha_blend != 0u) ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1u,
        .pAttachments = &cb_att,
    };

    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2u,
        .pDynamicStates = dyn_states,
    };

    VkPipelineRenderingCreateInfo rend_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_fmt,
        .depthAttachmentFormat = (desc->has_depth != 0u) ? depth_fmt : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
    };

    VkGraphicsPipelineCreateInfo gp_ci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rend_ci,
        .stageCount = stage_count,
        .pStages = stages,
        .pVertexInputState = nullptr,
        .pInputAssemblyState = nullptr,
        .pViewportState = &vp_ci,
        .pRasterizationState = &rs_ci,
        .pMultisampleState = &ms_ci,
        .pDepthStencilState = &ds_ci,
        .pColorBlendState = &cb_ci,
        .pDynamicState = &dyn_ci,
        .layout = dev->pipeline_layout,
        .renderPass = VK_NULL_HANDLE,
    };

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateGraphicsPipelines(dev->device, dev->pipeline_cache, 1u, &gp_ci, nullptr, &pipe);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_INVALID_PIPELINE);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->pipelines, dev->pipelines_cap, BloodVkPipeline, slot, ok);
    if (!ok) {
        dev->vk.DestroyPipeline(dev->device, pipe, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }
    BloodVkPipeline *rec = &dev->pipelines[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkPipeline){
        .gen = g,
        .alive = true,
        .is_compute = false,
        .is_mesh = true,
        .pipeline = pipe,
        .push_bytes = desc->push_bytes,
        .color_format = desc->color_format,
        .has_depth = (desc->has_depth != 0u),
        .depth_format = desc->depth_format,
        .samples = desc->samples,
    };
    *out_handle = pack_handle(slot, g);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_destroy_render_pipeline(uint64_t dev_h, uint64_t pipe_handle) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkPipeline *rec = nullptr;
    BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, pipe_handle, rec);
    if (rec && !rec->is_compute) {
        if (rec->pipeline != VK_NULL_HANDLE) dev->vk.DestroyPipeline(dev->device, rec->pipeline, nullptr);
        uint32_t g = next_gen(rec->gen);
        memset(rec, 0, sizeof(*rec));
        rec->gen = g;
    }
    pthread_mutex_unlock(&dev->mu);
}

// ---------------------------------------------------------------------------
// Encoders & Copies
// ---------------------------------------------------------------------------

int32_t blood_vk_begin_encoder(uint64_t dev_h, uint32_t queue_kind, uint64_t *out_enc) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_enc) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (queue_kind > BLOOD_VK_QUEUE_TRANSFER) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    // Reclaim any already-completed submissions opportunistically
    uint64_t done_val = 0u;
    if (dev->vk.GetSemaphoreCounterValue(dev->device, dev->timeline_sem, &done_val) == VK_SUCCESS) {
        reclaim_completed_encoders_locked(dev, done_val);
    }

    uint32_t q_fam = (queue_kind == BLOOD_VK_QUEUE_GRAPHICS) ? dev->gfx_family
                   : (queue_kind == BLOOD_VK_QUEUE_ASYNC_COMPUTE) ? dev->compute_family
                   : dev->transfer_family;

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = q_fam,
    };
    VkCommandPool cpool = VK_NULL_HANDLE;
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &cpool);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vr = dev->vk.AllocateCommandBuffers(dev->device, &cb_ai, &cmd);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vr = dev->vk.BeginCommandBuffer(cmd, &bi);
    if (vr != VK_SUCCESS) {
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    VkQueryPool ts_pool = VK_NULL_HANDLE;
    if (dev->family_has_ts[queue_kind]) {
        VkQueryPoolCreateInfo qp_ci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = 2u,
        };
        dev->vk.CreateQueryPool(dev->device, &qp_ci, nullptr, &ts_pool);
    }

    VkQueryPool stats_pool = VK_NULL_HANDLE;
    uint32_t stats_count = dev->family_stats_mode[queue_kind];
    if (stats_count > 0u) {
        VkQueryPipelineStatisticFlags pflags = (stats_count == 1u)
            ? VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT
            : (VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
               VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
               VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
               VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
               VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
               VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
               VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT);
        VkQueryPoolCreateInfo sq_ci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS,
            .queryCount = 1u,
            .pipelineStatistics = pflags,
        };
        if (dev->vk.CreateQueryPool(dev->device, &sq_ci, nullptr, &stats_pool) != VK_SUCCESS) {
            stats_pool = VK_NULL_HANDLE;
            stats_count = 0u;
        }
    }

    uint32_t slot = 0u;
    bool ok = false;
    BLOOD_TABLE_ALLOC(dev->encoders, dev->encoders_cap, BloodVkEncoder, slot, ok);
    if (!ok) {
        if (stats_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, stats_pool, nullptr);
        if (ts_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, ts_pool, nullptr);
        dev->vk.DestroyCommandPool(dev->device, cpool, nullptr);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    BloodVkEncoder *rec = &dev->encoders[slot];
    uint32_t g = next_gen(rec->gen);
    *rec = (BloodVkEncoder){
        .gen = g,
        .alive = true,
        .state = BLOOD_ENC_OPEN,
        .queue_kind = queue_kind,
        .queue_family = q_fam,
        .pool = cpool,
        .cmd = cmd,
        .ts_pool = ts_pool,
        .stats_pool = stats_pool,
        .stats_count = stats_count,
    };
    *out_enc = pack_handle(slot, g);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_copy_buffer(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t src_h, uint64_t src_off,
    uint64_t dst_h, uint64_t dst_off,
    uint64_t len
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((src_off & 3u) != 0u || (dst_off & 3u) != 0u || (len & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *src = nullptr;
    BloodVkBuffer *dst = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, src_h, src);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, dst_h, dst);
    if (!enc || enc->state != BLOOD_ENC_OPEN || !src || !dst) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((src->usage & BLOOD_VK_BUF_COPY_SRC) == 0u || (dst->usage & BLOOD_VK_BUF_COPY_DST) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (src_off > src->size || len > src->size - src_off ||
        dst_off > dst->size || len > dst->size - dst_off) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    if (len > 0u) {
        vk_memory_barrier(dev, enc->cmd,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferCopy reg = { .srcOffset = src_off, .dstOffset = dst_off, .size = len };
        dev->vk.CmdCopyBuffer(enc->cmd, src->buffer, dst->buffer, 1u, &reg);
        vk_memory_barrier(dev, enc->cmd,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

static uint32_t mip_extent_dim(uint32_t base, uint32_t level) {
    if (level >= 32u) return 1u;
    uint32_t d = base >> level;
    return d > 0u ? d : 1u;
}

int32_t blood_vk_copy_buf_to_tex_mip(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t src_h, uint64_t src_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr,
    uint64_t dst_h, uint32_t mip_level
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((src_off & 3u) != 0u || bpp == 0u || (aligned_bpr % bpp) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *src = nullptr;
    BloodVkTexture *dst = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, src_h, src);
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, dst_h, dst);
    if (!enc || enc->state != BLOOD_ENC_OPEN || !src || !dst) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((src->usage & BLOOD_VK_BUF_COPY_SRC) == 0u || (dst->usage & BLOOD_VK_TEX_COPY_DST) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (mip_level >= dst->mip_levels ||
        width != mip_extent_dim(dst->width, mip_level) ||
        height != mip_extent_dim(dst->height, mip_level)) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    uint64_t total_bytes = aligned_bpr * (uint64_t)height;
    if (src_off > src->size || total_bytes > src->size - src_off) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }

    bool xfer_only = encoder_is_transfer_only(dev, enc);
    vk_transition_texture_ex(dev, enc->cmd, dst,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, xfer_only);

    uint32_t row_texels = (uint32_t)(aligned_bpr / (uint64_t)bpp);
    VkBufferImageCopy reg = {
        .bufferOffset = src_off,
        .bufferRowLength = (row_texels == width) ? 0u : row_texels,
        .bufferImageHeight = 0u,
        .imageSubresource = {
            .aspectMask = dst->aspect,
            .mipLevel = mip_level,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1u },
    };
    dev->vk.CmdCopyBufferToImage(enc->cmd, src->buffer, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &reg);

    // Transition immediately to shader-ready layout if sampled/storage so bindless shaders need zero manual barriers.
    // On dedicated Transfer-only queues, shader access flags are illegal; use NONE/NONE and rely on timeline semaphore sync.
    if ((dst->usage & BLOOD_VK_TEX_STORAGE) != 0u) {
        vk_transition_texture_ex(dev, enc->cmd, dst,
            VK_IMAGE_LAYOUT_GENERAL,
            xfer_only ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            xfer_only ? VK_ACCESS_2_NONE : (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            xfer_only);
    } else if ((dst->usage & BLOOD_VK_TEX_SAMPLED) != 0u) {
        vk_transition_texture_ex(dev, enc->cmd, dst,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            xfer_only ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            xfer_only ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            xfer_only);
    }

    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_copy_buf_to_tex(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t src_h, uint64_t src_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr,
    uint64_t dst_h
) {
    return blood_vk_copy_buf_to_tex_mip(dev_h, enc_h, src_h, src_off, width, height, bpp, aligned_bpr, dst_h, 0u);
}

int32_t blood_vk_copy_tex_mip_to_buf(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t src_h, uint32_t mip_level,
    uint64_t dst_h, uint64_t dst_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((dst_off & 3u) != 0u || bpp == 0u || (aligned_bpr % bpp) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkTexture *src = nullptr;
    BloodVkBuffer *dst = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, src_h, src);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, dst_h, dst);
    if (!enc || enc->state != BLOOD_ENC_OPEN || !src || !dst) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((src->usage & BLOOD_VK_TEX_COPY_SRC) == 0u || (dst->usage & BLOOD_VK_BUF_COPY_DST) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (mip_level >= src->mip_levels ||
        width != mip_extent_dim(src->width, mip_level) ||
        height != mip_extent_dim(src->height, mip_level)) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    uint64_t total_bytes = aligned_bpr * (uint64_t)height;
    if (dst_off > dst->size || total_bytes > dst->size - dst_off) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }

    bool xfer_only = encoder_is_transfer_only(dev, enc);
    vk_transition_texture_ex(dev, enc->cmd, src,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, xfer_only);

    uint32_t row_texels = (uint32_t)(aligned_bpr / (uint64_t)bpp);
    VkBufferImageCopy reg = {
        .bufferOffset = dst_off,
        .bufferRowLength = (row_texels == width) ? 0u : row_texels,
        .bufferImageHeight = 0u,
        .imageSubresource = {
            .aspectMask = src->aspect,
            .mipLevel = mip_level,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1u },
    };
    dev->vk.CmdCopyImageToBuffer(enc->cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buffer, 1u, &reg);

    vk_memory_barrier(dev, enc->cmd,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_HOST_READ_BIT);

    if ((src->usage & BLOOD_VK_TEX_STORAGE) != 0u) {
        vk_transition_texture_ex(dev, enc->cmd, src,
            VK_IMAGE_LAYOUT_GENERAL,
            xfer_only ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            xfer_only ? VK_ACCESS_2_NONE : (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            xfer_only);
    } else if ((src->usage & BLOOD_VK_TEX_SAMPLED) != 0u) {
        vk_transition_texture_ex(dev, enc->cmd, src,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            xfer_only ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            xfer_only ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            xfer_only);
    }

    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_copy_tex_to_buf(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t src_h,
    uint64_t dst_h, uint64_t dst_off,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t aligned_bpr
) {
    return blood_vk_copy_tex_mip_to_buf(dev_h, enc_h, src_h, 0u, dst_h, dst_off, width, height, bpp, aligned_bpr);
}

int32_t blood_vk_finish_encoder(uint64_t dev_h, uint64_t enc_h, uint64_t *out_cmd) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_cmd) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_OPEN) {
        if (enc) destroy_encoder_slot(dev, enc);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    VkResult vr = dev->vk.EndCommandBuffer(enc->cmd);
    if (vr != VK_SUCCESS) {
        destroy_encoder_slot(dev, enc);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    enc->state = BLOOD_ENC_FINISHED;
    *out_cmd = enc_h;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

void blood_vk_discard_encoder(uint64_t dev_h, uint64_t enc_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (enc && enc->state != BLOOD_ENC_SUBMITTED) {
        destroy_encoder_slot(dev, enc);
    }
    pthread_mutex_unlock(&dev->mu);
}

void blood_vk_discard_commands(uint64_t dev_h, uint64_t cmd_h) {
    blood_vk_discard_encoder(dev_h, cmd_h);
}

// ---------------------------------------------------------------------------
// Compute Pass
// ---------------------------------------------------------------------------

int32_t blood_vk_begin_compute(uint64_t dev_h, uint64_t enc_h, uint32_t dynamic_descriptor_pool) {
    (void)dynamic_descriptor_pool;
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_OPEN) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (enc->queue_kind == BLOOD_VK_QUEUE_TRANSFER && dev->transfer_family != dev->gfx_family && dev->transfer_family != dev->compute_family) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }

    // Ensure any live storage images are in GENERAL layout before compute begins
    bool compute_only = (enc->queue_kind == BLOOD_VK_QUEUE_ASYNC_COMPUTE && dev->compute_family != dev->gfx_family);
    for (uint32_t i = 0u; i < dev->textures_cap; i++) {
        BloodVkTexture *t = &dev->textures[i];
        if (t->alive && (t->usage & BLOOD_VK_TEX_STORAGE) != 0u && t->layout != VK_IMAGE_LAYOUT_GENERAL) {
            if (compute_only) {
                t->last_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
                t->last_access = VK_ACCESS_2_NONE;
            }
            vk_transition_texture(dev, enc->cmd, t,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        }
    }

    vk_memory_barrier(dev, enc->cmd,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);

    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(enc->cmd, enc->ts_pool, 0u, 2u);
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, enc->ts_pool, 0u);
    }
    if (enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(enc->cmd, enc->stats_pool, 0u, 1u);
        dev->vk.CmdBeginQuery(enc->cmd, enc->stats_pool, 0u, 0u);
    }

    dev->vk.CmdBindDescriptorSets(
        enc->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dev->pipeline_layout,
        0u, 1u, &dev->bindless_set, 0u, nullptr
    );
    enc->state = BLOOD_ENC_COMPUTE;
    enc->has_pipe = false;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_set_compute_pipeline(uint64_t dev_h, uint64_t enc_h, uint64_t pipe_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkPipeline *pipe = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, pipe_h, pipe);
    if (!enc || enc->state != BLOOD_ENC_COMPUTE || !pipe || !pipe->is_compute) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    dev->vk.CmdBindPipeline(enc->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe->pipeline);
    enc->has_pipe = true;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_push_compute_constants(uint64_t dev_h, uint64_t enc_h, const uint8_t *bytes, size_t len) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (len > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((len & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_COMPUTE) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (len > 0u) {
        dev->vk.CmdPushConstants(enc->cmd, dev->pipeline_layout, VK_SHADER_STAGE_ALL, 0u, (uint32_t)len, bytes);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_dispatch(uint64_t dev_h, uint64_t enc_h, uint32_t x, uint32_t y, uint32_t z) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_COMPUTE) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (x > 0u && y > 0u && z > 0u) {
        dev->vk.CmdDispatch(enc->cmd, x, y, z);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_dispatch_indirect(uint64_t dev_h, uint64_t enc_h, uint64_t indirect_h, uint64_t offset) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, indirect_h, ibuf);
    if (!enc || enc->state != BLOOD_ENC_COMPUTE || !ibuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (offset > ibuf->size || 12u > ibuf->size - offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    dev->vk.CmdDispatchIndirect(enc->cmd, ibuf->buffer, offset);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_end_compute(uint64_t dev_h, uint64_t enc_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_COMPUTE) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdEndQuery(enc->cmd, enc->stats_pool, 0u);
        enc->stats_written = true;
    }
    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, enc->ts_pool, 1u);
        enc->ts_written = true;
    }
    vk_memory_barrier(dev, enc->cmd,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);

    enc->state = BLOOD_ENC_OPEN;
    enc->has_pipe = false;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

// ---------------------------------------------------------------------------
// Render Pass (Vulkan 1.3 Dynamic Rendering + Negative-Height Y-Flip)
// ---------------------------------------------------------------------------

int32_t blood_vk_begin_render(
    uint64_t dev_h,
    uint64_t enc_h,
    uint64_t color_h,
    uint64_t depth_h,
    const BloodVkRenderPassDesc *desc
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkTexture *color = nullptr;
    BloodVkTexture *depth = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, color_h, color);
    if (depth_h != 0u) {
        BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, depth_h, depth);
        if (!depth) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_INVALID_HANDLE;
        }
    }
    if (!enc || enc->state != BLOOD_ENC_OPEN || !color) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (enc->queue_kind != BLOOD_VK_QUEUE_GRAPHICS) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if ((color->usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) == 0u || color->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (depth) {
        if ((depth->usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) == 0u ||
            depth->aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
            depth->width != color->width || depth->height != color->height ||
            depth->samples != color->samples) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_INVALID_USAGE;
        }
    }

    vk_transition_texture(dev, enc->cmd, color,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    if (depth) {
        vk_transition_texture(dev, enc->cmd, depth,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    }

    // Ensure prior compute/transfer writes (indirect draw buffers, count buffers, BDA storage)
    // are visible to indirect draw fetch, index input, and vertex/mesh/fragment stages.
    VkPipelineStageFlags2 render_dst_stages =
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
        VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (dev->caps.mesh_shader != 0u) {
        render_dst_stages |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
        if (dev->has_task_shader) {
            render_dst_stages |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
        }
    }
    vk_memory_barrier(dev, enc->cmd,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        VK_ACCESS_2_MEMORY_WRITE_BIT,
        render_dst_stages,
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
        VK_ACCESS_2_INDEX_READ_BIT |
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
        VK_ACCESS_2_SHADER_READ_BIT |
        VK_ACCESS_2_MEMORY_READ_BIT |
        VK_ACCESS_2_MEMORY_WRITE_BIT);

    // Queries must be reset and timestamps written OUTSIDE dynamic rendering.
    // Pipeline-statistics queries begin INSIDE dynamic rendering so mesh-shader draws can end
    // incompatible vertex/IA statistics queries cleanly before `vkCmdDrawMeshTasksEXT`.
    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(enc->cmd, enc->ts_pool, 0u, 2u);
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, enc->ts_pool, 0u);
    }
    if (enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(enc->cmd, enc->stats_pool, 0u, 1u);
    }

    VkRenderingAttachmentInfo color_att = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = (color->att_view != VK_NULL_HANDLE) ? color->att_view : color->view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = map_load_op(desc->load_op),
        .storeOp = map_store_op(desc->store_op),
        .clearValue = { .color = { .float32 = { desc->clear_r, desc->clear_g, desc->clear_b, desc->clear_a } } },
    };
    VkRenderingAttachmentInfo depth_att = {0};
    if (depth) {
        depth_att = (VkRenderingAttachmentInfo){
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = (depth->att_view != VK_NULL_HANDLE) ? depth->att_view : depth->view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = map_load_op(desc->depth_load_op),
            .storeOp = map_store_op(desc->depth_store_op),
            .clearValue = { .depthStencil = { .depth = desc->depth_clear, .stencil = 0u } },
        };
    }

    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { .offset = { 0, 0 }, .extent = { color->width, color->height } },
        .layerCount = 1u,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &color_att,
        .pDepthAttachment = depth ? &depth_att : nullptr,
    };
    dev->vk.CmdBeginRendering(enc->cmd, &ri);
    if (enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdBeginQuery(enc->cmd, enc->stats_pool, 0u, 0u);
        enc->stats_active = true;
    }

    // Coordinate law: negative-height Vulkan viewport Y-flip so NDC +Y is UP across all shaders.
    VkViewport vp = {
        .x = 0.0f,
        .y = (float)color->height,
        .width = (float)color->width,
        .height = -(float)color->height,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    dev->vk.CmdSetViewport(enc->cmd, 0u, 1u, &vp);
    VkRect2D sc = { .offset = { 0, 0 }, .extent = { color->width, color->height } };
    dev->vk.CmdSetScissor(enc->cmd, 0u, 1u, &sc);

    dev->vk.CmdBindDescriptorSets(
        enc->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipeline_layout,
        0u, 1u, &dev->bindless_set, 0u, nullptr
    );

    enc->state = BLOOD_ENC_RENDER;
    enc->has_pipe = false;
    enc->render_width = color->width;
    enc->render_height = color->height;
    enc->render_color_handle = color_h;
    enc->render_depth_handle = depth_h;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_set_render_pipeline(uint64_t dev_h, uint64_t enc_h, uint64_t pipe_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkPipeline *pipe = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, pipe_h, pipe);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !pipe || pipe->is_compute) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    BloodVkTexture *color = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, enc->render_color_handle, color);
    if (!color || pipe->color_format != color->format || pipe->samples != color->samples ||
        pipe->has_depth != (enc->render_depth_handle != 0u)) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    dev->vk.CmdBindPipeline(enc->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
    enc->has_pipe = true;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_push_render_constants(uint64_t dev_h, uint64_t enc_h, const uint8_t *bytes, size_t len) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (len > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((len & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (len > 0u) {
        dev->vk.CmdPushConstants(enc->cmd, dev->pipeline_layout, VK_SHADER_STAGE_ALL, 0u, (uint32_t)len, bytes);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_set_vertex_buffer(uint64_t dev_h, uint64_t enc_h, uint32_t slot, uint64_t buf_h, uint64_t offset, uint64_t size) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (size & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *buf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_h, buf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !buf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((buf->usage & BLOOD_VK_BUF_VERTEX) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (offset > buf->size || size > buf->size - offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    VkDeviceSize vk_off = (VkDeviceSize)offset;
    dev->vk.CmdBindVertexBuffers(enc->cmd, slot, 1u, &buf->buffer, &vk_off);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_set_index_buffer(uint64_t dev_h, uint64_t enc_h, uint64_t buf_h, uint32_t index_format, uint64_t offset, uint64_t size) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    uint64_t elem_sz = (index_format == BLOOD_VK_INDEX_U16) ? 2u : 4u;
    if ((offset % elem_sz) != 0u || (size % elem_sz) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *buf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_h, buf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !buf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((buf->usage & BLOOD_VK_BUF_INDEX) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (offset > buf->size || size > buf->size - offset) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    VkIndexType it = (index_format == BLOOD_VK_INDEX_U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    dev->vk.CmdBindIndexBuffer(enc->cmd, buf->buffer, (VkDeviceSize)offset, it);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_set_scissor(uint64_t dev_h, uint64_t enc_h, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (x + w > enc->render_width || y + h > enc->render_height) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_BOUNDS;
    }
    VkRect2D sc = { .offset = { (int32_t)x, (int32_t)y }, .extent = { w, h } };
    dev->vk.CmdSetScissor(enc->cmd, 0u, 1u, &sc);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw(uint64_t dev_h, uint64_t enc_h, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (vertices > 0u && instances > 0u) {
        dev->vk.CmdDraw(enc->cmd, vertices, instances, first_vertex, first_instance);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_indexed(
    uint64_t dev_h, uint64_t enc_h,
    uint32_t indices, uint32_t instances,
    uint32_t first_index, int32_t base_vertex, uint32_t first_instance
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (indices > 0u && instances > 0u) {
        dev->vk.CmdDrawIndexed(enc->cmd, indices, instances, first_index, base_vertex, first_instance);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_indirect(uint64_t dev_h, uint64_t enc_h, uint64_t indirect_h, uint64_t offset, uint32_t draw_count, uint32_t stride) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, indirect_h, ibuf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !ibuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (draw_count > 0u) {
        dev->vk.CmdDrawIndirect(enc->cmd, ibuf->buffer, (VkDeviceSize)offset, draw_count, stride);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_indexed_indirect(uint64_t dev_h, uint64_t enc_h, uint64_t indirect_h, uint64_t offset, uint32_t draw_count, uint32_t stride) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, indirect_h, ibuf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !ibuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (draw_count > 0u) {
        dev->vk.CmdDrawIndexedIndirect(enc->cmd, ibuf->buffer, (VkDeviceSize)offset, draw_count, stride);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_indexed_indirect_count(
    uint64_t dev_h, uint64_t enc_h,
    uint64_t indirect_h, uint64_t offset,
    uint64_t count_h, uint64_t count_offset,
    uint32_t max_draw_count, uint32_t stride
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (count_offset & 3u) != 0u || (stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BloodVkBuffer *cbuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, indirect_h, ibuf);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, count_h, cbuf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !ibuf || !cbuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u || (cbuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (max_draw_count > 0u) {
        dev->vk.CmdDrawIndexedIndirectCount(
            enc->cmd, ibuf->buffer, (VkDeviceSize)offset,
            cbuf->buffer, (VkDeviceSize)count_offset,
            max_draw_count, stride
        );
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_mesh_tasks(uint64_t dev_h, uint64_t enc_h, uint32_t x, uint32_t y, uint32_t z) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    if (dev->caps.mesh_shader == 0u || !dev->vk.CmdDrawMeshTasksEXT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (x > 0u && y > 0u && z > 0u) {
        // VUID-vkCmdDrawMeshTasksEXT-pipelineStatistics-07076: end vertex/IA pipeline-statistics
        // queries before dispatching mesh tasks.
        if (enc->stats_active && enc->stats_pool != VK_NULL_HANDLE) {
            dev->vk.CmdEndQuery(enc->cmd, enc->stats_pool, 0u);
            enc->stats_active = false;
            enc->stats_written = true;
        }
        dev->vk.CmdDrawMeshTasksEXT(enc->cmd, x, y, z);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_draw_mesh_tasks_indirect(
    uint64_t dev_h,
    uint64_t enc_h,
    uint64_t indirect_h,
    uint64_t offset,
    uint32_t draw_count,
    uint32_t stride
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if ((offset & 3u) != 0u || (stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    pthread_mutex_lock(&dev->mu);
    if (dev->caps.mesh_shader == 0u || !dev->vk.CmdDrawMeshTasksIndirectEXT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }
    BloodVkEncoder *enc = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, indirect_h, ibuf);
    if (!enc || enc->state != BLOOD_ENC_RENDER || !ibuf) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if (!enc->has_pipe) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (draw_count > 0u) {
        if (enc->stats_active && enc->stats_pool != VK_NULL_HANDLE) {
            dev->vk.CmdEndQuery(enc->cmd, enc->stats_pool, 0u);
            enc->stats_active = false;
            enc->stats_written = true;
        }
        dev->vk.CmdDrawMeshTasksIndirectEXT(enc->cmd, ibuf->buffer, (VkDeviceSize)offset, draw_count, stride);
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

static inline uint64_t tape_unpack_u64(uint32_t lo, uint32_t hi) {
    return ((uint64_t)hi << 32u) | (uint64_t)lo;
}

static uint64_t mono_now_ns(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int32_t blood_vk_replay_render_tape(
    uint64_t dev_h,
    uint64_t enc_h,
    const BloodVkTapePacket *packets,
    size_t packet_count,
    const uint8_t *push_arena,
    size_t push_arena_len
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    if (packet_count == 0u) return BLOOD_VK_OK;
    if (!packets) return BLOOD_VK_ERR_INVALID_DESC;
    if (push_arena_len > 0u && !push_arena) return BLOOD_VK_ERR_INVALID_DESC;

    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    BloodVkTexture *color = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, enc->render_color_handle, color);
    if (!color) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    VkCommandBuffer cmd = enc->cmd;
    VkPipelineLayout layout = dev->pipeline_layout;
    bool has_depth = (enc->render_depth_handle != 0u);
    int32_t rc = BLOOD_VK_OK;

    for (size_t i = 0u; i < packet_count; i++) {
        const BloodVkTapePacket *pkt = &packets[i];
        switch (pkt->op) {
            case BLOOD_VK_TAPE_OP_SET_PIPELINE: {
                uint64_t pipe_h = tape_unpack_u64(pkt->handle_lo, pkt->handle_hi);
                BloodVkPipeline *pipe = nullptr;
                BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, pipe_h, pipe);
                if (!pipe || pipe->is_compute) { rc = BLOOD_VK_ERR_INVALID_HANDLE; goto done; }
                if (pipe->color_format != color->format || pipe->samples != color->samples || pipe->has_depth != has_depth) {
                    rc = BLOOD_VK_ERR_INVALID_PIPELINE;
                    goto done;
                }
                dev->vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
                enc->has_pipe = true;
                break;
            }
            case BLOOD_VK_TAPE_OP_PUSH_CONSTANTS: {
                uint32_t off = pkt->a;
                uint32_t len = pkt->b;
                if (len > BLOOD_VK_MAX_PUSH_BYTES) { rc = BLOOD_VK_ERR_PUSH_TOO_LARGE; goto done; }
                if ((len & 3u) != 0u) { rc = BLOOD_VK_ERR_UNALIGNED; goto done; }
                if ((size_t)off > push_arena_len || (size_t)len > push_arena_len - (size_t)off) {
                    rc = BLOOD_VK_ERR_OUT_OF_BOUNDS;
                    goto done;
                }
                if (len > 0u) {
                    dev->vk.CmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0u, len, push_arena + off);
                }
                break;
            }
            case BLOOD_VK_TAPE_OP_SET_INDEX_BUF: {
                uint64_t buf_h = tape_unpack_u64(pkt->handle_lo, pkt->handle_hi);
                uint32_t idx_fmt = pkt->a;
                uint64_t off = tape_unpack_u64(pkt->b, pkt->c);
                uint64_t sz = tape_unpack_u64(pkt->d, pkt->e);
                uint64_t elem_sz = (idx_fmt == BLOOD_VK_INDEX_U16) ? 2u : 4u;
                if ((off % elem_sz) != 0u || (sz % elem_sz) != 0u) { rc = BLOOD_VK_ERR_UNALIGNED; goto done; }
                BloodVkBuffer *buf = nullptr;
                BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, buf_h, buf);
                if (!buf) { rc = BLOOD_VK_ERR_INVALID_HANDLE; goto done; }
                if ((buf->usage & BLOOD_VK_BUF_INDEX) == 0u) { rc = BLOOD_VK_ERR_INVALID_USAGE; goto done; }
                if (off > buf->size || sz > buf->size - off) { rc = BLOOD_VK_ERR_OUT_OF_BOUNDS; goto done; }
                VkIndexType it = (idx_fmt == BLOOD_VK_INDEX_U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
                dev->vk.CmdBindIndexBuffer(cmd, buf->buffer, (VkDeviceSize)off, it);
                break;
            }
            case BLOOD_VK_TAPE_OP_DRAW: {
                if (!enc->has_pipe) { rc = BLOOD_VK_ERR_INVALID_PIPELINE; goto done; }
                if (pkt->a > 0u && pkt->b > 0u) {
                    dev->vk.CmdDraw(cmd, pkt->a, pkt->b, pkt->c, pkt->d);
                }
                break;
            }
            case BLOOD_VK_TAPE_OP_DRAW_INDEXED: {
                if (!enc->has_pipe) { rc = BLOOD_VK_ERR_INVALID_PIPELINE; goto done; }
                if (pkt->a > 0u && pkt->b > 0u) {
                    dev->vk.CmdDrawIndexed(cmd, pkt->a, pkt->b, pkt->c, (int32_t)pkt->d, pkt->e);
                }
                break;
            }
            case BLOOD_VK_TAPE_OP_DRAW_INDEXED_INDIRECT: {
                if (!enc->has_pipe) { rc = BLOOD_VK_ERR_INVALID_PIPELINE; goto done; }
                uint64_t ibuf_h = tape_unpack_u64(pkt->handle_lo, pkt->handle_hi);
                uint64_t off = tape_unpack_u64(pkt->a, pkt->b);
                uint32_t dcnt = pkt->c;
                uint32_t stride = pkt->d;
                if ((off & 3u) != 0u || (stride & 3u) != 0u) { rc = BLOOD_VK_ERR_UNALIGNED; goto done; }
                BloodVkBuffer *ibuf = nullptr;
                BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, ibuf_h, ibuf);
                if (!ibuf) { rc = BLOOD_VK_ERR_INVALID_HANDLE; goto done; }
                if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) { rc = BLOOD_VK_ERR_INVALID_USAGE; goto done; }
                if (dcnt > 0u) {
                    dev->vk.CmdDrawIndexedIndirect(cmd, ibuf->buffer, (VkDeviceSize)off, dcnt, stride);
                }
                break;
            }
            case BLOOD_VK_TAPE_OP_DRAW_INDEXED_INDIRECT_COUNT: {
                if (!enc->has_pipe) { rc = BLOOD_VK_ERR_INVALID_PIPELINE; goto done; }
                uint64_t ibuf_h = tape_unpack_u64(pkt->handle_lo, pkt->handle_hi);
                uint64_t cbuf_h = tape_unpack_u64(pkt->a, pkt->b);
                uint32_t max_dcnt = pkt->c;
                uint32_t stride = pkt->d;
                uint64_t off = 0u;
                uint64_t coff = 0u;
                if (pkt->e != BLOOD_VK_TAPE_OFFSET_ZERO_SENTINEL) {
                    if ((size_t)pkt->e > push_arena_len || 16u > push_arena_len - (size_t)pkt->e) {
                        rc = BLOOD_VK_ERR_OUT_OF_BOUNDS;
                        goto done;
                    }
                    memcpy(&off, push_arena + pkt->e, 8u);
                    memcpy(&coff, push_arena + pkt->e + 8u, 8u);
                }
                if ((off & 3u) != 0u || (coff & 3u) != 0u || (stride & 3u) != 0u) {
                    rc = BLOOD_VK_ERR_UNALIGNED;
                    goto done;
                }
                BloodVkBuffer *ibuf = nullptr;
                BloodVkBuffer *cbuf = nullptr;
                BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, ibuf_h, ibuf);
                BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, cbuf_h, cbuf);
                if (!ibuf || !cbuf) { rc = BLOOD_VK_ERR_INVALID_HANDLE; goto done; }
                if ((ibuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u || (cbuf->usage & BLOOD_VK_BUF_INDIRECT) == 0u) {
                    rc = BLOOD_VK_ERR_INVALID_USAGE;
                    goto done;
                }
                if (max_dcnt > 0u) {
                    dev->vk.CmdDrawIndexedIndirectCount(
                        cmd, ibuf->buffer, (VkDeviceSize)off,
                        cbuf->buffer, (VkDeviceSize)coff,
                        max_dcnt, stride
                    );
                }
                break;
            }
            default:
                rc = BLOOD_VK_ERR_INVALID_DESC;
                goto done;
        }
    }

done:
    pthread_mutex_unlock(&dev->mu);
    return rc;
}

// ---------------------------------------------------------------------------
// Multi-Threaded Per-Worker VkCommandPool Secondary Command Buffer Recording
// ---------------------------------------------------------------------------

typedef struct BloodVkMtWorker {
    const BloodVkDevice          *dev;
    VkPipeline                    vk_pipe;
    VkBuffer                      vk_ibuf;
    VkIndexType                   vk_itype;
    VkDeviceSize                  index_offset;
    VkFormat                      color_vk_fmt;
    VkFormat                      depth_vk_fmt;
    VkSampleCountFlagBits         sample_bits;
    VkQueryPipelineStatisticFlags stats_flags;
    uint32_t                      render_width;
    uint32_t                      render_height;
    uint32_t                      count_per_draw;
    uint32_t                      first_index;
    int32_t                       base_vertex;
    uint32_t                      first_instance_base;
    uint32_t                      start_draw;
    uint32_t                      end_draw;
    uint32_t                      push_stride;
    bool                          shared_push;
    const uint8_t                *push_data;

    VkCommandPool                 pool;
    VkCommandBuffer               cmd;
    int32_t                       err;
} BloodVkMtWorker;

static void *mt_worker_record(void *arg) {
    BloodVkMtWorker *w = (BloodVkMtWorker *)arg;
    const BloodVkDevice *dev = w->dev;

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = dev->gfx_family,
    };
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &w->pool);
    if (vr != VK_SUCCESS) {
        w->err = BLOOD_VK_ERR_ENCODER_FAILED;
        return nullptr;
    }

    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = w->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
        .commandBufferCount = 1u,
    };
    vr = dev->vk.AllocateCommandBuffers(dev->device, &cb_ai, &w->cmd);
    if (vr != VK_SUCCESS) {
        w->err = BLOOD_VK_ERR_ENCODER_FAILED;
        return nullptr;
    }

    VkCommandBufferInheritanceRenderingInfo inh_rend = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
        .flags = 0u,
        .viewMask = 0u,
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &w->color_vk_fmt,
        .depthAttachmentFormat = w->depth_vk_fmt,
        .stencilAttachmentFormat = VK_FORMAT_UNDEFINED,
        .rasterizationSamples = w->sample_bits,
    };
    VkCommandBufferInheritanceInfo inh = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
        .pNext = &inh_rend,
        .renderPass = VK_NULL_HANDLE,
        .subpass = 0u,
        .framebuffer = VK_NULL_HANDLE,
        .occlusionQueryEnable = VK_FALSE,
        .queryFlags = 0u,
        .pipelineStatistics = w->stats_flags,
    };
    VkCommandBufferBeginInfo sbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT |
                 VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
        .pInheritanceInfo = &inh,
    };
    vr = dev->vk.BeginCommandBuffer(w->cmd, &sbi);
    if (vr != VK_SUCCESS) {
        w->err = BLOOD_VK_ERR_ENCODER_FAILED;
        return nullptr;
    }

    VkCommandBuffer cb = w->cmd;
    VkViewport vp = {
        .x = 0.0f,
        .y = (float)w->render_height,
        .width = (float)w->render_width,
        .height = -(float)w->render_height,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    dev->vk.CmdSetViewport(cb, 0u, 1u, &vp);
    VkRect2D sc = { .offset = { 0, 0 }, .extent = { w->render_width, w->render_height } };
    dev->vk.CmdSetScissor(cb, 0u, 1u, &sc);
    dev->vk.CmdBindDescriptorSets(
        cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipeline_layout,
        0u, 1u, &dev->bindless_set, 0u, nullptr
    );
    dev->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, w->vk_pipe);

    if (w->vk_ibuf != VK_NULL_HANDLE) {
        dev->vk.CmdBindIndexBuffer(cb, w->vk_ibuf, w->index_offset, w->vk_itype);
    }
    if (w->push_stride > 0u && w->shared_push) {
        dev->vk.CmdPushConstants(cb, dev->pipeline_layout, VK_SHADER_STAGE_ALL, 0u, w->push_stride, w->push_data);
    }

    for (uint32_t d = w->start_draw; d < w->end_draw; d++) {
        if (w->push_stride > 0u && !w->shared_push) {
            dev->vk.CmdPushConstants(
                cb, dev->pipeline_layout, VK_SHADER_STAGE_ALL,
                0u, w->push_stride, w->push_data + (size_t)d * (size_t)w->push_stride
            );
        }
        if (w->count_per_draw > 0u) {
            if (w->vk_ibuf != VK_NULL_HANDLE) {
                dev->vk.CmdDrawIndexed(
                    cb, w->count_per_draw, 1u, w->first_index, w->base_vertex,
                    w->first_instance_base + d
                );
            } else {
                dev->vk.CmdDraw(cb, w->count_per_draw, 1u, 0u, w->first_instance_base + d);
            }
        }
    }

    vr = dev->vk.EndCommandBuffer(cb);
    w->err = (vr == VK_SUCCESS) ? BLOOD_VK_OK : BLOOD_VK_ERR_ENCODER_FAILED;
    return nullptr;
}

int32_t blood_vk_submit_mt_draws(
    uint64_t dev_h,
    const BloodVkMtDrawDesc *desc,
    const uint8_t *push_data,
    size_t push_data_len,
    const uint64_t *wait_serials,
    size_t wait_count,
    uint64_t *out_serial,
    uint64_t *out_cpu_record_submit_ns
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !desc || !out_serial || !out_cpu_record_submit_ns) return BLOOD_VK_ERR_INVALID_HANDLE;
    *out_serial = 0u;
    *out_cpu_record_submit_ns = 0u;

    if (desc->push_stride > BLOOD_VK_MAX_PUSH_BYTES) return BLOOD_VK_ERR_PUSH_TOO_LARGE;
    if ((desc->push_stride & 3u) != 0u) return BLOOD_VK_ERR_UNALIGNED;

    bool shared_push = false;
    if (desc->push_stride > 0u && desc->draw_count > 0u) {
        if (!push_data) return BLOOD_VK_ERR_INVALID_DESC;
        size_t per_draw_need = (size_t)desc->draw_count * (size_t)desc->push_stride;
        if (push_data_len >= per_draw_need) {
            shared_push = false;
        } else if (push_data_len == (size_t)desc->push_stride) {
            shared_push = true;
        } else {
            return BLOOD_VK_ERR_OUT_OF_BOUNDS;
        }
    }

    uint64_t t0 = mono_now_ns();

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    uint64_t done_val = 0u;
    if (dev->vk.GetSemaphoreCounterValue(dev->device, dev->timeline_sem, &done_val) == VK_SUCCESS) {
        reclaim_completed_encoders_locked(dev, done_val);
    }

    BloodVkTexture *color = nullptr;
    BloodVkTexture *depth = nullptr;
    BloodVkPipeline *pipe = nullptr;
    BloodVkBuffer *ibuf = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, desc->color_tex, color);
    if (desc->depth_tex != 0u) {
        BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, desc->depth_tex, depth);
        if (!depth) { pthread_mutex_unlock(&dev->mu); return BLOOD_VK_ERR_INVALID_HANDLE; }
    }
    BLOOD_TABLE_LOOKUP(dev->pipelines, dev->pipelines_cap, desc->pipeline, pipe);
    if (desc->index_buf != 0u) {
        BLOOD_TABLE_LOOKUP(dev->buffers, dev->buffers_cap, desc->index_buf, ibuf);
        if (!ibuf) { pthread_mutex_unlock(&dev->mu); return BLOOD_VK_ERR_INVALID_HANDLE; }
    }
    if (!color || !pipe || pipe->is_compute) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }
    if ((color->usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) == 0u || color->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_USAGE;
    }
    if (depth) {
        if ((depth->usage & BLOOD_VK_TEX_RENDER_ATTACHMENT) == 0u ||
            depth->aspect != VK_IMAGE_ASPECT_DEPTH_BIT ||
            depth->width != color->width || depth->height != color->height ||
            depth->samples != color->samples) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_INVALID_USAGE;
        }
    }
    if (pipe->color_format != color->format || pipe->samples != color->samples ||
        pipe->has_depth != (depth != nullptr)) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_PIPELINE;
    }
    if (ibuf) {
        uint64_t elem_sz = (desc->index_format == BLOOD_VK_INDEX_U16) ? 2u : 4u;
        if ((ibuf->usage & BLOOD_VK_BUF_INDEX) == 0u) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_INVALID_USAGE;
        }
        if ((desc->index_offset % elem_sz) != 0u) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_UNALIGNED;
        }
        if (desc->index_offset > ibuf->size) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_ERR_OUT_OF_BOUNDS;
        }
    }

    VkPipeline vk_pipe = pipe->pipeline;
    VkBuffer vk_ibuf = ibuf ? ibuf->buffer : VK_NULL_HANDLE;
    VkIndexType vk_itype = (desc->index_format == BLOOD_VK_INDEX_U16) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    VkFormat color_vk_fmt = color->vk_format;
    VkFormat depth_vk_fmt = depth ? depth->vk_format : VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits sample_bits = (color->samples == 4u) ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
    uint32_t render_w = color->width;
    uint32_t render_h = color->height;
    bool use_stats = dev->has_inherited_queries && (dev->family_stats_mode[BLOOD_VK_QUEUE_GRAPHICS] == 7u);
    VkQueryPipelineStatisticFlags stats_flags = use_stats ? (
        VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT
    ) : 0u;

    uint32_t nw = desc->worker_count;
    if (nw == 0u) nw = 1u;
    if (nw > 16u) nw = 16u;
    if (desc->draw_count == 0u) {
        nw = 0u;
    } else if (nw > desc->draw_count) {
        nw = desc->draw_count;
    }

    pthread_mutex_unlock(&dev->mu);

    // Record secondary command buffers across `nw` independent worker pools with zero lock contention.
    BloodVkMtWorker workers[16] = {0};
    pthread_t threads[16] = {0};
    bool spawned[16] = {0};
    VkCommandBuffer sec_cmds[16] = {0};

    if (nw > 0u) {
        uint32_t base_per = desc->draw_count / nw;
        uint32_t rem = desc->draw_count % nw;
        uint32_t cursor = 0u;
        for (uint32_t wi = 0u; wi < nw; wi++) {
            uint32_t cnt = base_per + ((wi < rem) ? 1u : 0u);
            workers[wi] = (BloodVkMtWorker){
                .dev = dev,
                .vk_pipe = vk_pipe,
                .vk_ibuf = vk_ibuf,
                .vk_itype = vk_itype,
                .index_offset = (VkDeviceSize)desc->index_offset,
                .color_vk_fmt = color_vk_fmt,
                .depth_vk_fmt = depth_vk_fmt,
                .sample_bits = sample_bits,
                .stats_flags = stats_flags,
                .render_width = render_w,
                .render_height = render_h,
                .count_per_draw = desc->count_per_draw,
                .first_index = desc->first_index,
                .base_vertex = desc->base_vertex,
                .first_instance_base = desc->first_instance_base,
                .start_draw = cursor,
                .end_draw = cursor + cnt,
                .push_stride = desc->push_stride,
                .shared_push = shared_push,
                .push_data = push_data,
                .pool = VK_NULL_HANDLE,
                .cmd = VK_NULL_HANDLE,
                .err = BLOOD_VK_OK,
            };
            cursor += cnt;
        }
        for (uint32_t wi = 1u; wi < nw; wi++) {
            if (pthread_create(&threads[wi], nullptr, mt_worker_record, &workers[wi]) == 0) {
                spawned[wi] = true;
            } else {
                mt_worker_record(&workers[wi]);
            }
        }
        mt_worker_record(&workers[0]);
        for (uint32_t wi = 1u; wi < nw; wi++) {
            if (spawned[wi]) pthread_join(threads[wi], nullptr);
        }

        int32_t worker_err = BLOOD_VK_OK;
        for (uint32_t wi = 0u; wi < nw; wi++) {
            if (workers[wi].err != BLOOD_VK_OK && worker_err == BLOOD_VK_OK) {
                worker_err = workers[wi].err;
            }
            sec_cmds[wi] = workers[wi].cmd;
        }
        if (worker_err != BLOOD_VK_OK) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (workers[wi].pool != VK_NULL_HANDLE) {
                    dev->vk.DestroyCommandPool(dev->device, workers[wi].pool, nullptr);
                }
            }
            return worker_err;
        }
    }

    VkCommandPool *sec_pools_heap = nullptr;
    if (nw > 0u) {
        sec_pools_heap = (VkCommandPool *)calloc(nw, sizeof(VkCommandPool));
        if (!sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (workers[wi].pool != VK_NULL_HANDLE) {
                    dev->vk.DestroyCommandPool(dev->device, workers[wi].pool, nullptr);
                }
            }
            return BLOOD_VK_ERR_OUT_OF_MEMORY;
        }
        for (uint32_t wi = 0u; wi < nw; wi++) {
            sec_pools_heap[wi] = workers[wi].pool;
        }
    }

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        return BLOOD_VK_ERR_DEVICE_LOST;
    }

    color = nullptr;
    depth = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, desc->color_tex, color);
    if (desc->depth_tex != 0u) {
        BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, desc->depth_tex, depth);
    }
    if (!color || (desc->depth_tex != 0u && !depth)) {
        pthread_mutex_unlock(&dev->mu);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    VkCommandPool prim_pool = VK_NULL_HANDLE;
    VkCommandBuffer prim_cmd = VK_NULL_HANDLE;
    VkQueryPool ts_pool = VK_NULL_HANDLE;
    VkQueryPool stats_pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pcp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = dev->gfx_family,
    };
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &pcp_ci, nullptr, &prim_pool);
    if (vr == VK_SUCCESS) {
        VkCommandBufferAllocateInfo pcb_ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = prim_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1u,
        };
        vr = dev->vk.AllocateCommandBuffers(dev->device, &pcb_ai, &prim_cmd);
    }
    if (vr == VK_SUCCESS) {
        VkCommandBufferBeginInfo pbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        vr = dev->vk.BeginCommandBuffer(prim_cmd, &pbi);
    }
    if (vr != VK_SUCCESS) {
        if (prim_pool != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, prim_pool, nullptr);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    if (dev->family_has_ts[BLOOD_VK_QUEUE_GRAPHICS]) {
        VkQueryPoolCreateInfo qp_ci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = 2u,
        };
        dev->vk.CreateQueryPool(dev->device, &qp_ci, nullptr, &ts_pool);
    }
    if (use_stats) {
        VkQueryPoolCreateInfo sq_ci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS,
            .queryCount = 1u,
            .pipelineStatistics = stats_flags,
        };
        dev->vk.CreateQueryPool(dev->device, &sq_ci, nullptr, &stats_pool);
    }

    vk_transition_texture(dev, prim_cmd, color,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    if (depth) {
        vk_transition_texture(dev, prim_cmd, depth,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    }

    vk_memory_barrier(dev, prim_cmd,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT |
        VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
        VK_ACCESS_2_INDEX_READ_BIT |
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
        VK_ACCESS_2_SHADER_READ_BIT |
        VK_ACCESS_2_MEMORY_READ_BIT |
        VK_ACCESS_2_MEMORY_WRITE_BIT);

    if (ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(prim_cmd, ts_pool, 0u, 2u);
        dev->vk.CmdWriteTimestamp2(prim_cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts_pool, 0u);
    }
    if (stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdResetQueryPool(prim_cmd, stats_pool, 0u, 1u);
        dev->vk.CmdBeginQuery(prim_cmd, stats_pool, 0u, 0u);
    }

    VkRenderingAttachmentInfo color_att = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = (color->att_view != VK_NULL_HANDLE) ? color->att_view : color->view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = map_load_op(desc->pass.load_op),
        .storeOp = map_store_op(desc->pass.store_op),
        .clearValue = { .color = { .float32 = { desc->pass.clear_r, desc->pass.clear_g, desc->pass.clear_b, desc->pass.clear_a } } },
    };
    VkRenderingAttachmentInfo depth_att = {0};
    if (depth) {
        depth_att = (VkRenderingAttachmentInfo){
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = (depth->att_view != VK_NULL_HANDLE) ? depth->att_view : depth->view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = map_load_op(desc->pass.depth_load_op),
            .storeOp = map_store_op(desc->pass.depth_store_op),
            .clearValue = { .depthStencil = { .depth = desc->pass.depth_clear, .stencil = 0u } },
        };
    }

    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .flags = (nw > 0u) ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0u,
        .renderArea = { .offset = { 0, 0 }, .extent = { color->width, color->height } },
        .layerCount = 1u,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &color_att,
        .pDepthAttachment = depth ? &depth_att : nullptr,
    };
    dev->vk.CmdBeginRendering(prim_cmd, &ri);
    if (nw > 0u) {
        dev->vk.CmdExecuteCommands(prim_cmd, nw, sec_cmds);
    }
    dev->vk.CmdEndRendering(prim_cmd);

    bool stats_written = false;
    bool ts_written = false;
    if (stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdEndQuery(prim_cmd, stats_pool, 0u);
        stats_written = true;
    }
    if (ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdWriteTimestamp2(prim_cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts_pool, 1u);
        ts_written = true;
    }

    color->last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    color->last_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    if ((color->usage & BLOOD_VK_TEX_SAMPLED) != 0u && (color->usage & BLOOD_VK_TEX_STORAGE) == 0u) {
        vk_transition_texture(dev, prim_cmd, color,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    if (depth) {
        depth->last_stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        depth->last_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        if ((depth->usage & BLOOD_VK_TEX_SAMPLED) != 0u) {
            vk_transition_texture(dev, prim_cmd, depth,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    }

    vr = dev->vk.EndCommandBuffer(prim_cmd);
    if (vr != VK_SUCCESS) {
        if (stats_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, stats_pool, nullptr);
        if (ts_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, ts_pool, nullptr);
        dev->vk.DestroyCommandPool(dev->device, prim_pool, nullptr);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_ENCODER_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    uint32_t eslot = 0u;
    bool eok = false;
    BLOOD_TABLE_ALLOC(dev->encoders, dev->encoders_cap, BloodVkEncoder, eslot, eok);
    if (!eok) {
        if (stats_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, stats_pool, nullptr);
        if (ts_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, ts_pool, nullptr);
        dev->vk.DestroyCommandPool(dev->device, prim_pool, nullptr);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    uint64_t max_wait = 0u;
    for (size_t i = 0u; i < wait_count; i++) {
        if (wait_serials && wait_serials[i] > max_wait) max_wait = wait_serials[i];
    }
    uint64_t sig_val = ++dev->next_timeline_value;

    VkSemaphoreSubmitInfo wait_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = max_wait,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSemaphoreSubmitInfo sig_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = sig_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkCommandBufferSubmitInfo cb_si = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = prim_cmd,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = (max_wait > 0u) ? 1u : 0u,
        .pWaitSemaphoreInfos = (max_wait > 0u) ? &wait_si : nullptr,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cb_si,
        .signalSemaphoreInfoCount = 1u,
        .pSignalSemaphoreInfos = &sig_si,
    };

    vr = dev->vk.QueueSubmit2(dev->queues[BLOOD_VK_QUEUE_GRAPHICS], 1u, &sub, VK_NULL_HANDLE);
    if (vr != VK_SUCCESS) {
        if (stats_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, stats_pool, nullptr);
        if (ts_pool != VK_NULL_HANDLE) dev->vk.DestroyQueryPool(dev->device, ts_pool, nullptr);
        dev->vk.DestroyCommandPool(dev->device, prim_pool, nullptr);
        if (sec_pools_heap) {
            for (uint32_t wi = 0u; wi < nw; wi++) {
                if (sec_pools_heap[wi] != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, sec_pools_heap[wi], nullptr);
            }
            free(sec_pools_heap);
        }
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    BloodVkEncoder *rec = &dev->encoders[eslot];
    uint32_t egen = next_gen(rec->gen);
    *rec = (BloodVkEncoder){
        .gen = egen,
        .alive = true,
        .state = BLOOD_ENC_SUBMITTED,
        .queue_kind = BLOOD_VK_QUEUE_GRAPHICS,
        .queue_family = dev->gfx_family,
        .pool = prim_pool,
        .cmd = prim_cmd,
        .ts_pool = ts_pool,
        .stats_pool = stats_pool,
        .stats_count = use_stats ? 7u : 0u,
        .ts_written = ts_written,
        .stats_written = stats_written,
        .submit_serial = sig_val,
        .sec_pools = sec_pools_heap,
        .sec_pool_count = nw,
    };

    uint64_t t1 = mono_now_ns();
    *out_serial = sig_val;
    *out_cpu_record_submit_ns = (t1 >= t0) ? (t1 - t0) : 0u;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_end_render(uint64_t dev_h, uint64_t enc_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, enc_h, enc);
    if (!enc || enc->state != BLOOD_ENC_RENDER) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    if (enc->stats_active && enc->stats_pool != VK_NULL_HANDLE) {
        dev->vk.CmdEndQuery(enc->cmd, enc->stats_pool, 0u);
        enc->stats_active = false;
        enc->stats_written = true;
    }

    dev->vk.CmdEndRendering(enc->cmd);

    if (enc->ts_pool != VK_NULL_HANDLE) {
        dev->vk.CmdWriteTimestamp2(enc->cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, enc->ts_pool, 1u);
        enc->ts_written = true;
    }

    // Update color attachment layout cleanly for downstream bindless sampling if TEX_SAMPLED is set
    BloodVkTexture *color = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, enc->render_color_handle, color);
    if (color) {
        color->last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        color->last_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        if ((color->usage & BLOOD_VK_TEX_SAMPLED) != 0u && (color->usage & BLOOD_VK_TEX_STORAGE) == 0u) {
            vk_transition_texture(dev, enc->cmd, color,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    }
    if (enc->render_depth_handle != 0u) {
        BloodVkTexture *depth = nullptr;
        BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, enc->render_depth_handle, depth);
        if (depth) {
            depth->last_stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            depth->last_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            if ((depth->usage & BLOOD_VK_TEX_SAMPLED) != 0u) {
                vk_transition_texture(dev, enc->cmd, depth,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
        }
    }

    // Make fragment/task/mesh BDA stores & atomics visible to downstream compute, copies, and host reads.
    vk_memory_barrier(dev, enc->cmd,
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
        VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);

    enc->state = BLOOD_ENC_OPEN;
    enc->has_pipe = false;
    enc->render_color_handle = 0u;
    enc->render_depth_handle = 0u;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

// ---------------------------------------------------------------------------
// Submission, Timeline Fences & Pass Stats
// ---------------------------------------------------------------------------

int32_t blood_vk_submit(
    uint64_t dev_h,
    uint64_t cmd_h,
    const uint64_t *wait_serials,
    size_t wait_count,
    uint64_t *out_serial
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_serial) return BLOOD_VK_ERR_INVALID_HANDLE;
    *out_serial = 0u;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    BloodVkEncoder *enc = nullptr;
    BLOOD_TABLE_LOOKUP(dev->encoders, dev->encoders_cap, cmd_h, enc);
    if (!enc || enc->state != BLOOD_ENC_FINISHED) {
        if (enc && enc->state != BLOOD_ENC_SUBMITTED) destroy_encoder_slot(dev, enc);
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    uint64_t max_wait = 0u;
    for (size_t i = 0u; i < wait_count; i++) {
        if (wait_serials && wait_serials[i] > max_wait) max_wait = wait_serials[i];
    }

    uint64_t sig_val = ++dev->next_timeline_value;

    VkSemaphoreSubmitInfo wait_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = max_wait,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkSemaphoreSubmitInfo sig_si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = dev->timeline_sem,
        .value = sig_val,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkCommandBufferSubmitInfo cb_si = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = enc->cmd,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = (max_wait > 0u) ? 1u : 0u,
        .pWaitSemaphoreInfos = (max_wait > 0u) ? &wait_si : nullptr,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cb_si,
        .signalSemaphoreInfoCount = 1u,
        .pSignalSemaphoreInfos = &sig_si,
    };

    VkQueue q = dev->queues[enc->queue_kind];
    VkResult vr = dev->vk.QueueSubmit2(q, 1u, &sub, VK_NULL_HANDLE);
    if (vr != VK_SUCCESS) {
        destroy_encoder_slot(dev, enc);
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }

    enc->state = BLOOD_ENC_SUBMITTED;
    enc->submit_serial = sig_val;
    *out_serial = sig_val;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_poll_fence(uint64_t dev_h, uint64_t serial, uint32_t *out_done) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_done) return BLOOD_VK_ERR_INVALID_HANDLE;
    *out_done = 0u;
    if (serial == 0u) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    uint64_t cur = 0u;
    VkResult vr = dev->vk.GetSemaphoreCounterValue(dev->device, dev->timeline_sem, &cur);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_DEVICE_LOST);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    if (cur >= serial) {
        reclaim_completed_encoders_locked(dev, cur);
        *out_done = 1u;
    }
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_wait_fence(uint64_t dev_h, uint64_t serial) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || serial == 0u) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    if (dev->device_lost) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_DEVICE_LOST;
    }
    VkDevice vk_dev = dev->device;
    VkSemaphore sem = dev->timeline_sem;
    PFN_vkWaitSemaphores wait_fn = dev->vk.WaitSemaphores;
    pthread_mutex_unlock(&dev->mu);

    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1u,
        .pSemaphores = &sem,
        .pValues = &serial,
    };
    VkResult vr = wait_fn(vk_dev, &wi, UINT64_MAX);

    pthread_mutex_lock(&dev->mu);
    if (vr != VK_SUCCESS) {
        int32_t err = map_vk_result(dev, vr, BLOOD_VK_ERR_DEVICE_LOST);
        pthread_mutex_unlock(&dev->mu);
        return err;
    }
    uint64_t cur = serial;
    dev->vk.GetSemaphoreCounterValue(dev->device, dev->timeline_sem, &cur);
    reclaim_completed_encoders_locked(dev, cur);
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

int32_t blood_vk_last_pass_stats(uint64_t dev_h, BloodVkPassStats *out_stats) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_stats) return BLOOD_VK_ERR_INVALID_HANDLE;
    pthread_mutex_lock(&dev->mu);
    *out_stats = dev->last_stats;
    pthread_mutex_unlock(&dev->mu);
    return BLOOD_VK_OK;
}

// ---------------------------------------------------------------------------
// Live Linux Window Presentation (lazy dlopen libwayland-client.so.0 / libxcb.so.1 + VK_KHR_swapchain)
// ---------------------------------------------------------------------------

// Minimal self-contained Wayland client ABI definitions (`<wayland-util.h>` / `<wayland-client-core.h>`)
// so headless Linux builds compile with zero `-lwayland-client` or `-dev` header dependencies.
struct wl_proxy;
struct wl_registry;
struct wl_compositor;
struct wl_seat;
struct wl_pointer;
struct wl_keyboard;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;

struct blood_wl_array {
    size_t size;
    size_t alloc;
    void  *data;
};

struct blood_wl_interface;
struct blood_wl_message {
    const char                       *name;
    const char                       *signature;
    const struct blood_wl_interface **types;
};

struct blood_wl_interface {
    const char                     *name;
    int                             version;
    int                             method_count;
    const struct blood_wl_message  *methods;
    int                             event_count;
    const struct blood_wl_message  *events;
};

typedef struct wl_display *(*PFN_wl_display_connect)(const char *name);
typedef void (*PFN_wl_display_disconnect)(struct wl_display *display);
typedef int (*PFN_wl_display_roundtrip)(struct wl_display *display);
typedef int (*PFN_wl_display_dispatch_pending)(struct wl_display *display);
typedef int (*PFN_wl_display_prepare_read)(struct wl_display *display);
typedef int (*PFN_wl_display_read_events)(struct wl_display *display);
typedef void (*PFN_wl_display_cancel_read)(struct wl_display *display);
typedef int (*PFN_wl_display_flush)(struct wl_display *display);
typedef int (*PFN_wl_display_get_fd)(struct wl_display *display);
typedef struct wl_proxy *(*PFN_wl_proxy_marshal_flags)(
    struct wl_proxy *proxy,
    uint32_t opcode,
    const struct blood_wl_interface *interface,
    uint32_t version,
    uint32_t flags,
    ...
);
typedef int (*PFN_wl_proxy_add_listener)(
    struct wl_proxy *proxy,
    void (**implementation)(void),
    void *data
);
typedef void (*PFN_wl_proxy_destroy)(struct wl_proxy *proxy);
typedef uint32_t (*PFN_wl_proxy_get_version)(struct wl_proxy *proxy);

typedef struct BloodVkWlFns {
    PFN_wl_display_connect          display_connect;
    PFN_wl_display_disconnect       display_disconnect;
    PFN_wl_display_roundtrip        display_roundtrip;
    PFN_wl_display_dispatch_pending display_dispatch_pending;
    PFN_wl_display_prepare_read     display_prepare_read;
    PFN_wl_display_read_events      display_read_events;
    PFN_wl_display_cancel_read      display_cancel_read;
    PFN_wl_display_flush            display_flush;
    PFN_wl_display_get_fd           display_get_fd;
    PFN_wl_proxy_marshal_flags      proxy_marshal_flags;
    PFN_wl_proxy_add_listener       proxy_add_listener;
    PFN_wl_proxy_destroy            proxy_destroy;
    PFN_wl_proxy_get_version        proxy_get_version;
    const struct blood_wl_interface *registry_iface;
    const struct blood_wl_interface *compositor_iface;
    const struct blood_wl_interface *surface_iface;
    const struct blood_wl_interface *seat_iface;
    const struct blood_wl_interface *pointer_iface;
    const struct blood_wl_interface *keyboard_iface;
} BloodVkWlFns;

enum {
    BLOOD_WL_DISPLAY_GET_REGISTRY        = 1u,
    BLOOD_WL_REGISTRY_BIND               = 0u,
    BLOOD_WL_COMPOSITOR_CREATE_SURFACE   = 0u,
    BLOOD_WL_SURFACE_DESTROY             = 0u,
    BLOOD_WL_SURFACE_COMMIT              = 6u,
    BLOOD_WL_SEAT_GET_POINTER            = 0u,
    BLOOD_WL_SEAT_GET_KEYBOARD           = 1u,
    BLOOD_WL_SEAT_CAP_POINTER            = 1u,
    BLOOD_WL_SEAT_CAP_KEYBOARD           = 2u,
    BLOOD_WL_POINTER_RELEASE             = 1u,
    BLOOD_WL_KEYBOARD_RELEASE            = 0u,
    BLOOD_WL_MARSHAL_FLAG_DESTROY        = 1u,
    BLOOD_XDG_WM_BASE_DESTROY            = 0u,
    BLOOD_XDG_WM_BASE_GET_XDG_SURFACE    = 2u,
    BLOOD_XDG_WM_BASE_PONG               = 3u,
    BLOOD_XDG_SURFACE_DESTROY            = 0u,
    BLOOD_XDG_SURFACE_GET_TOPLEVEL       = 1u,
    BLOOD_XDG_SURFACE_ACK_CONFIGURE      = 4u,
    BLOOD_XDG_TOPLEVEL_DESTROY           = 0u,
    BLOOD_XDG_TOPLEVEL_SET_TITLE         = 2u,
    BLOOD_XDG_TOPLEVEL_SET_APP_ID        = 3u,
    BLOOD_XDG_TOPLEVEL_SET_FULLSCREEN    = 11u,
    BLOOD_XDG_TOPLEVEL_UNSET_FULLSCREEN  = 12u,
    BLOOD_XDG_TOPLEVEL_STATE_FULLSCREEN  = 2u,
    BLOOD_EVDEV_KEY_ESC                  = 1u,
    BLOOD_EVDEV_KEY_1                    = 2u,
    BLOOD_EVDEV_KEY_2                    = 3u,
    BLOOD_EVDEV_KEY_3                    = 4u,
    BLOOD_EVDEV_KEY_4                    = 5u,
    BLOOD_EVDEV_KEY_TAB                  = 15u,
    BLOOD_EVDEV_KEY_Q                    = 16u,
    BLOOD_EVDEV_KEY_W                    = 17u,
    BLOOD_EVDEV_KEY_E                    = 18u,
    BLOOD_EVDEV_KEY_R                    = 19u,
    BLOOD_EVDEV_KEY_P                    = 25u,
    BLOOD_EVDEV_KEY_A                    = 30u,
    BLOOD_EVDEV_KEY_S                    = 31u,
    BLOOD_EVDEV_KEY_D                    = 32u,
    BLOOD_EVDEV_KEY_H                    = 35u,
    BLOOD_EVDEV_KEY_LSHIFT               = 42u,
    BLOOD_EVDEV_KEY_N                    = 49u,
    BLOOD_EVDEV_KEY_RSHIFT               = 54u,
    BLOOD_EVDEV_KEY_SPACE                = 57u,
    BLOOD_EVDEV_KEY_F11                  = 87u,
    BLOOD_EVDEV_KEY_UP                   = 103u,
    BLOOD_EVDEV_KEY_LEFT                 = 105u,
    BLOOD_EVDEV_KEY_RIGHT                = 106u,
    BLOOD_EVDEV_KEY_DOWN                 = 108u,
    BLOOD_EVDEV_BTN_LEFT                 = 0x110u,
    BLOOD_EVDEV_BTN_RIGHT                = 0x111u,
    BLOOD_EVDEV_BTN_MIDDLE               = 0x112u,
    // Blood `WindowInput` bitmasks (shared across Wayland + XCB)
    BLOOD_WIN_KEY_W                      = 1u << 0u,
    BLOOD_WIN_KEY_S                      = 1u << 1u,
    BLOOD_WIN_KEY_A                      = 1u << 2u,
    BLOOD_WIN_KEY_D                      = 1u << 3u,
    BLOOD_WIN_KEY_Q                      = 1u << 4u,
    BLOOD_WIN_KEY_E                      = 1u << 5u,
    BLOOD_WIN_KEY_UP                     = 1u << 6u,
    BLOOD_WIN_KEY_DOWN                   = 1u << 7u,
    BLOOD_WIN_KEY_LEFT                   = 1u << 8u,
    BLOOD_WIN_KEY_RIGHT                  = 1u << 9u,
    BLOOD_WIN_KEY_SPACE                  = 1u << 10u,
    BLOOD_WIN_KEY_SHIFT                  = 1u << 11u,
    BLOOD_WIN_PRESS_SPACE                = 1u << 0u,
    BLOOD_WIN_PRESS_R                    = 1u << 1u,
    BLOOD_WIN_PRESS_P                    = 1u << 2u,
    BLOOD_WIN_PRESS_TAB                  = 1u << 3u,
    BLOOD_WIN_PRESS_N                    = 1u << 4u,
    BLOOD_WIN_PRESS_H                    = 1u << 5u,
    BLOOD_WIN_PRESS_1                    = 1u << 6u,
    BLOOD_WIN_PRESS_2                    = 1u << 7u,
    BLOOD_WIN_PRESS_3                    = 1u << 8u,
    BLOOD_WIN_PRESS_4                    = 1u << 9u,
    BLOOD_WIN_PRESS_F11                  = 1u << 10u,
};

typedef enum BloodVkWsiKind {
    BLOOD_WSI_NONE    = 0,
    BLOOD_WSI_XCB     = 1,
    BLOOD_WSI_WAYLAND = 2,
} BloodVkWsiKind;

typedef xcb_connection_t *(*PFN_xcb_connect)(const char *displayname, int *screenp);
typedef void (*PFN_xcb_disconnect)(xcb_connection_t *c);
typedef int (*PFN_xcb_connection_has_error)(xcb_connection_t *c);
typedef const xcb_setup_t *(*PFN_xcb_get_setup)(xcb_connection_t *c);
typedef xcb_screen_iterator_t (*PFN_xcb_setup_roots_iterator)(const xcb_setup_t *R);
typedef uint32_t (*PFN_xcb_generate_id)(xcb_connection_t *c);
typedef xcb_void_cookie_t (*PFN_xcb_create_window)(
    xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent,
    int16_t x, int16_t y, uint16_t width, uint16_t height, uint16_t border_width,
    uint16_t _class, xcb_visualid_t visual, uint32_t value_mask, const void *value_list
);
typedef xcb_void_cookie_t (*PFN_xcb_destroy_window)(xcb_connection_t *c, xcb_window_t window);
typedef xcb_void_cookie_t (*PFN_xcb_map_window)(xcb_connection_t *c, xcb_window_t window);
typedef xcb_void_cookie_t (*PFN_xcb_change_property)(
    xcb_connection_t *c, uint8_t mode, xcb_window_t window,
    xcb_atom_t property, xcb_atom_t type, uint8_t format,
    uint32_t data_len, const void *data
);
typedef xcb_intern_atom_cookie_t (*PFN_xcb_intern_atom)(
    xcb_connection_t *c, uint8_t only_if_exists, uint16_t name_len, const char *name
);
typedef xcb_intern_atom_reply_t *(*PFN_xcb_intern_atom_reply)(
    xcb_connection_t *c, xcb_intern_atom_cookie_t cookie, void **e
);
typedef int (*PFN_xcb_flush)(xcb_connection_t *c);
typedef xcb_generic_event_t *(*PFN_xcb_poll_for_event)(xcb_connection_t *c);

typedef struct BloodVkXcbFns {
    PFN_xcb_connect              connect;
    PFN_xcb_disconnect           disconnect;
    PFN_xcb_connection_has_error connection_has_error;
    PFN_xcb_get_setup            get_setup;
    PFN_xcb_setup_roots_iterator setup_roots_iterator;
    PFN_xcb_generate_id          generate_id;
    PFN_xcb_create_window        create_window;
    PFN_xcb_destroy_window       destroy_window;
    PFN_xcb_map_window           map_window;
    PFN_xcb_change_property      change_property;
    PFN_xcb_intern_atom          intern_atom;
    PFN_xcb_intern_atom_reply    intern_atom_reply;
    PFN_xcb_flush                flush;
    PFN_xcb_poll_for_event       poll_for_event;
} BloodVkXcbFns;

typedef struct BloodVkWindow {
    BloodVkWsiKind     wsi;

    // XCB backend state
    void              *xcb_lib;
    BloodVkXcbFns      xcb;
    xcb_connection_t  *conn;
    xcb_window_t       win_id;
    xcb_atom_t         wm_delete;

    // Wayland backend state
    void              *wl_lib;
    BloodVkWlFns       wl;
    struct wl_display    *wl_display;
    struct wl_registry   *wl_registry;
    struct wl_compositor *wl_compositor;
    struct wl_surface    *wl_surface;
    struct wl_seat       *wl_seat;
    struct wl_pointer    *wl_pointer;
    struct wl_keyboard   *wl_keyboard;
    struct xdg_wm_base   *xdg_wm_base;
    struct xdg_surface   *xdg_surface;
    struct xdg_toplevel  *xdg_toplevel;
    bool               wl_configured;
    uint32_t           wl_cfg_width;
    uint32_t           wl_cfg_height;
    VkExtent2D         pending_size;
    VkExtent2D         windowed_size;
    bool               pending_fullscreen;

    bool               open;
    bool               focused;
    bool               fullscreen;
    float              mouse_x;
    float              mouse_y;
    float              drag_dx;
    float              drag_dy;
    float              wheel_y;
    uint32_t           buttons;
    uint32_t           keys_held;
    uint32_t           keys_pressed;
    bool               pointer_inside;

    VkSurfaceKHR       surface;
    VkSwapchainKHR     swapchain;
    bool               uncapped;
    VkPresentModeKHR   present_mode;
    VkFormat           swap_format;
    VkColorSpaceKHR    swap_color_space;
    VkExtent2D         extent;
    uint32_t           image_count;
    VkImage           *images;
    VkSemaphore        img_avail;
    VkSemaphore       *render_done_sems;
    VkCommandPool      present_pool;
    VkCommandBuffer    present_cmd;
} BloodVkWindow;

// Self-contained `xdg-shell` stable v1..v5 interface tables (populated once with `wl_surface_interface`).
static const struct blood_wl_interface g_blood_xdg_surface_iface;
static const struct blood_wl_interface g_blood_xdg_toplevel_iface;
static const struct blood_wl_interface *g_blood_xdg_null_types[4] = { nullptr, nullptr, nullptr, nullptr };
static const struct blood_wl_interface *g_blood_xdg_get_surface_types[2] = { &g_blood_xdg_surface_iface, nullptr };
static const struct blood_wl_interface *g_blood_xdg_get_toplevel_types[1] = { &g_blood_xdg_toplevel_iface };
static const struct blood_wl_interface *g_blood_xdg_parent_types[1] = { &g_blood_xdg_toplevel_iface };
static pthread_mutex_t g_blood_xdg_types_mu = PTHREAD_MUTEX_INITIALIZER;

static const struct blood_wl_message g_blood_xdg_wm_base_requests[4] = {
    { "destroy", "", g_blood_xdg_null_types },
    { "create_positioner", "n", g_blood_xdg_null_types },
    { "get_xdg_surface", "no", g_blood_xdg_get_surface_types },
    { "pong", "u", g_blood_xdg_null_types },
};
static const struct blood_wl_message g_blood_xdg_wm_base_events[1] = {
    { "ping", "u", g_blood_xdg_null_types },
};
static const struct blood_wl_interface g_blood_xdg_wm_base_iface = {
    "xdg_wm_base", 5,
    4, g_blood_xdg_wm_base_requests,
    1, g_blood_xdg_wm_base_events,
};

static const struct blood_wl_message g_blood_xdg_surface_requests[5] = {
    { "destroy", "", g_blood_xdg_null_types },
    { "get_toplevel", "n", g_blood_xdg_get_toplevel_types },
    { "get_popup", "n?oo", g_blood_xdg_null_types },
    { "set_window_geometry", "iiii", g_blood_xdg_null_types },
    { "ack_configure", "u", g_blood_xdg_null_types },
};
static const struct blood_wl_message g_blood_xdg_surface_events[1] = {
    { "configure", "u", g_blood_xdg_null_types },
};
static const struct blood_wl_interface g_blood_xdg_surface_iface = {
    "xdg_surface", 5,
    5, g_blood_xdg_surface_requests,
    1, g_blood_xdg_surface_events,
};

static const struct blood_wl_message g_blood_xdg_toplevel_requests[14] = {
    { "destroy", "", g_blood_xdg_null_types },
    { "set_parent", "?o", g_blood_xdg_parent_types },
    { "set_title", "s", g_blood_xdg_null_types },
    { "set_app_id", "s", g_blood_xdg_null_types },
    { "show_window_menu", "ouii", g_blood_xdg_null_types },
    { "move", "ou", g_blood_xdg_null_types },
    { "resize", "ouu", g_blood_xdg_null_types },
    { "set_max_size", "ii", g_blood_xdg_null_types },
    { "set_min_size", "ii", g_blood_xdg_null_types },
    { "set_maximized", "", g_blood_xdg_null_types },
    { "unset_maximized", "", g_blood_xdg_null_types },
    { "set_fullscreen", "?o", g_blood_xdg_null_types },
    { "unset_fullscreen", "", g_blood_xdg_null_types },
    { "set_minimized", "", g_blood_xdg_null_types },
};
static const struct blood_wl_message g_blood_xdg_toplevel_events[4] = {
    { "configure", "iia", g_blood_xdg_null_types },
    { "close", "", g_blood_xdg_null_types },
    { "configure_bounds", "4ii", g_blood_xdg_null_types },
    { "wm_capabilities", "5a", g_blood_xdg_null_types },
};
static const struct blood_wl_interface g_blood_xdg_toplevel_iface = {
    "xdg_toplevel", 5,
    14, g_blood_xdg_toplevel_requests,
    4, g_blood_xdg_toplevel_events,
};

static void blood_window_set_focus(BloodVkWindow *w, bool focused) {
    if (!w) return;
    w->focused = focused;
    if (!focused) {
        w->keys_held = 0u;
        w->keys_pressed = 0u;
        w->buttons = 0u;
    }
}

static void blood_window_apply_evdev_key(BloodVkWindow *w, uint32_t key, bool pressed) {
    if (!w) return;
    if (key == BLOOD_EVDEV_KEY_ESC && pressed) {
        w->open = false;
        return;
    }
    uint32_t held_bit = 0u;
    switch (key) {
        case BLOOD_EVDEV_KEY_W:     held_bit = BLOOD_WIN_KEY_W; break;
        case BLOOD_EVDEV_KEY_S:     held_bit = BLOOD_WIN_KEY_S; break;
        case BLOOD_EVDEV_KEY_A:     held_bit = BLOOD_WIN_KEY_A; break;
        case BLOOD_EVDEV_KEY_D:     held_bit = BLOOD_WIN_KEY_D; break;
        case BLOOD_EVDEV_KEY_Q:     held_bit = BLOOD_WIN_KEY_Q; break;
        case BLOOD_EVDEV_KEY_E:     held_bit = BLOOD_WIN_KEY_E; break;
        case BLOOD_EVDEV_KEY_UP:    held_bit = BLOOD_WIN_KEY_UP; break;
        case BLOOD_EVDEV_KEY_DOWN:  held_bit = BLOOD_WIN_KEY_DOWN; break;
        case BLOOD_EVDEV_KEY_LEFT:   held_bit = BLOOD_WIN_KEY_LEFT; break;
        case BLOOD_EVDEV_KEY_RIGHT:  held_bit = BLOOD_WIN_KEY_RIGHT; break;
        case BLOOD_EVDEV_KEY_SPACE:  held_bit = BLOOD_WIN_KEY_SPACE; break;
        case BLOOD_EVDEV_KEY_LSHIFT:
        case BLOOD_EVDEV_KEY_RSHIFT: held_bit = BLOOD_WIN_KEY_SHIFT; break;
        default: break;
    }
    if (held_bit != 0u) {
        if (pressed) w->keys_held |= held_bit;
        else w->keys_held &= ~held_bit;
    }
    if (pressed) {
        switch (key) {
            case BLOOD_EVDEV_KEY_SPACE: w->keys_pressed |= BLOOD_WIN_PRESS_SPACE; break;
            case BLOOD_EVDEV_KEY_R:     w->keys_pressed |= BLOOD_WIN_PRESS_R; break;
            case BLOOD_EVDEV_KEY_P:     w->keys_pressed |= BLOOD_WIN_PRESS_P; break;
            case BLOOD_EVDEV_KEY_TAB:   w->keys_pressed |= BLOOD_WIN_PRESS_TAB; break;
            case BLOOD_EVDEV_KEY_N:     w->keys_pressed |= BLOOD_WIN_PRESS_N; break;
            case BLOOD_EVDEV_KEY_H:     w->keys_pressed |= BLOOD_WIN_PRESS_H; break;
            case BLOOD_EVDEV_KEY_1:     w->keys_pressed |= BLOOD_WIN_PRESS_1; break;
            case BLOOD_EVDEV_KEY_2:     w->keys_pressed |= BLOOD_WIN_PRESS_2; break;
            case BLOOD_EVDEV_KEY_3:     w->keys_pressed |= BLOOD_WIN_PRESS_3; break;
            case BLOOD_EVDEV_KEY_4:     w->keys_pressed |= BLOOD_WIN_PRESS_4; break;
            case BLOOD_EVDEV_KEY_F11:   w->keys_pressed |= BLOOD_WIN_PRESS_F11; break;
            default: break;
        }
    }
}

static void blood_wl_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surf, int32_t sx, int32_t sy) {
    (void)ptr; (void)serial; (void)surf;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w) return;
    w->mouse_x = (float)sx / 256.0f;
    w->mouse_y = (float)sy / 256.0f;
    w->pointer_inside = true;
}
static void blood_wl_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surf) {
    (void)ptr; (void)serial; (void)surf;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w) return;
    w->pointer_inside = false;
    w->buttons = 0u;
}
static void blood_wl_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time_ms, int32_t sx, int32_t sy) {
    (void)ptr; (void)time_ms;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w) return;
    float nx = (float)sx / 256.0f;
    float ny = (float)sy / 256.0f;
    if ((w->buttons & 1u) != 0u) {
        w->drag_dx += nx - w->mouse_x;
        w->drag_dy += ny - w->mouse_y;
    }
    w->mouse_x = nx;
    w->mouse_y = ny;
}
static void blood_wl_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial, uint32_t time_ms, uint32_t button, uint32_t state) {
    (void)ptr; (void)serial; (void)time_ms;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w) return;
    uint32_t mask = 0u;
    if (button == BLOOD_EVDEV_BTN_LEFT) mask = 1u;
    else if (button == BLOOD_EVDEV_BTN_RIGHT) mask = 2u;
    else if (button == BLOOD_EVDEV_BTN_MIDDLE) mask = 4u;
    if (mask != 0u) {
        if (state == 1u) w->buttons |= mask;
        else w->buttons &= ~mask;
    }
}
static void blood_wl_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time_ms, uint32_t axis, int32_t value) {
    (void)ptr; (void)time_ms;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (w && axis == 0u) {
        w->wheel_y += (float)value / 256.0f;
    }
}
static void blood_wl_ptr_frame(void *data, struct wl_pointer *ptr) {
    (void)data; (void)ptr;
}
static void blood_wl_ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t src) {
    (void)data; (void)ptr; (void)src;
}
static void blood_wl_ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time_ms, uint32_t axis) {
    (void)data; (void)ptr; (void)time_ms; (void)axis;
}
static void blood_wl_ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t discrete) {
    (void)data; (void)ptr; (void)axis; (void)discrete;
}

typedef struct BloodWlPointerListener {
    void (*enter)(void *, struct wl_pointer *, uint32_t, struct wl_surface *, int32_t, int32_t);
    void (*leave)(void *, struct wl_pointer *, uint32_t, struct wl_surface *);
    void (*motion)(void *, struct wl_pointer *, uint32_t, int32_t, int32_t);
    void (*button)(void *, struct wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*axis)(void *, struct wl_pointer *, uint32_t, uint32_t, int32_t);
    void (*frame)(void *, struct wl_pointer *);
    void (*axis_source)(void *, struct wl_pointer *, uint32_t);
    void (*axis_stop)(void *, struct wl_pointer *, uint32_t, uint32_t);
    void (*axis_discrete)(void *, struct wl_pointer *, uint32_t, int32_t);
} BloodWlPointerListener;

static const BloodWlPointerListener g_blood_wl_ptr_listener = {
    .enter         = blood_wl_ptr_enter,
    .leave         = blood_wl_ptr_leave,
    .motion        = blood_wl_ptr_motion,
    .button        = blood_wl_ptr_button,
    .axis          = blood_wl_ptr_axis,
    .frame         = blood_wl_ptr_frame,
    .axis_source   = blood_wl_ptr_axis_source,
    .axis_stop     = blood_wl_ptr_axis_stop,
    .axis_discrete = blood_wl_ptr_axis_discrete,
};

static void blood_wl_kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t fmt, int32_t fd, uint32_t sz) {
    (void)data; (void)kbd; (void)fmt; (void)sz;
    if (fd >= 0) close(fd);
}
static void blood_wl_kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial, struct wl_surface *surf, struct blood_wl_array *keys) {
    (void)kbd; (void)serial; (void)surf; (void)keys;
    blood_window_set_focus(data, true);
}
static void blood_wl_kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial, struct wl_surface *surf) {
    (void)kbd; (void)serial; (void)surf;
    blood_window_set_focus(data, false);
}
static void blood_wl_kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t time_ms, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time_ms;
    BloodVkWindow *w = (BloodVkWindow *)data;
    blood_window_apply_evdev_key(w, key, state == 1u);
}
static void blood_wl_kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp) {
    (void)data; (void)kbd; (void)serial; (void)dep; (void)lat; (void)lck; (void)grp;
}
static void blood_wl_kbd_repeat(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay) {
    (void)data; (void)kbd; (void)rate; (void)delay;
}

typedef struct BloodWlKeyboardListener {
    void (*keymap)(void *, struct wl_keyboard *, uint32_t, int32_t, uint32_t);
    void (*enter)(void *, struct wl_keyboard *, uint32_t, struct wl_surface *, struct blood_wl_array *);
    void (*leave)(void *, struct wl_keyboard *, uint32_t, struct wl_surface *);
    void (*key)(void *, struct wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*modifiers)(void *, struct wl_keyboard *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*repeat_info)(void *, struct wl_keyboard *, int32_t, int32_t);
} BloodWlKeyboardListener;

static const BloodWlKeyboardListener g_blood_wl_kbd_listener = {
    .keymap      = blood_wl_kbd_keymap,
    .enter       = blood_wl_kbd_enter,
    .leave       = blood_wl_kbd_leave,
    .key         = blood_wl_kbd_key,
    .modifiers   = blood_wl_kbd_modifiers,
    .repeat_info = blood_wl_kbd_repeat,
};

static void blood_wl_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w || !seat) return;
    uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)seat);
    if ((caps & BLOOD_WL_SEAT_CAP_POINTER) != 0u && !w->wl_pointer && w->wl.pointer_iface) {
        uint32_t pver = (ver < 5u) ? ver : 5u;
        w->wl_pointer = (struct wl_pointer *)w->wl.proxy_marshal_flags(
            (struct wl_proxy *)seat, BLOOD_WL_SEAT_GET_POINTER,
            w->wl.pointer_iface, pver, 0u, nullptr
        );
        if (w->wl_pointer) {
            w->wl.proxy_add_listener(
                (struct wl_proxy *)w->wl_pointer,
                (void (**)(void))(uintptr_t)&g_blood_wl_ptr_listener,
                w
            );
        }
    }
    if ((caps & BLOOD_WL_SEAT_CAP_KEYBOARD) != 0u && !w->wl_keyboard) {
        w->wl_keyboard = (struct wl_keyboard *)w->wl.proxy_marshal_flags(
            (struct wl_proxy *)seat, BLOOD_WL_SEAT_GET_KEYBOARD,
            w->wl.keyboard_iface, ver, 0u, nullptr
        );
        if (w->wl_keyboard) {
            w->wl.proxy_add_listener(
                (struct wl_proxy *)w->wl_keyboard,
                (void (**)(void))(uintptr_t)&g_blood_wl_kbd_listener,
                w
            );
        }
    }
}
static void blood_wl_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

typedef struct BloodWlSeatListener {
    void (*capabilities)(void *, struct wl_seat *, uint32_t);
    void (*name)(void *, struct wl_seat *, const char *);
} BloodWlSeatListener;

static const BloodWlSeatListener g_blood_wl_seat_listener = {
    .capabilities = blood_wl_seat_caps,
    .name         = blood_wl_seat_name,
};

static void blood_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w || !wm_base) return;
    uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)wm_base);
    w->wl.proxy_marshal_flags((struct wl_proxy *)wm_base, BLOOD_XDG_WM_BASE_PONG, nullptr, ver, 0u, serial);
}

typedef struct BloodXdgWmBaseListener {
    void (*ping)(void *, struct xdg_wm_base *, uint32_t);
} BloodXdgWmBaseListener;

static const BloodXdgWmBaseListener g_blood_xdg_wm_base_listener = {
    .ping = blood_xdg_wm_base_ping,
};

static void blood_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w || !xs) return;
    uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)xs);
    w->wl.proxy_marshal_flags((struct wl_proxy *)xs, BLOOD_XDG_SURFACE_ACK_CONFIGURE, nullptr, ver, 0u, serial);
    // Apply size and state together. Zero dimensions leave the choice to the client.
    if (w->pending_fullscreen && !w->fullscreen) {
        w->windowed_size = (VkExtent2D){ w->wl_cfg_width, w->wl_cfg_height };
    } else if (!w->pending_fullscreen && w->fullscreen) {
        w->wl_cfg_width = w->windowed_size.width;
        w->wl_cfg_height = w->windowed_size.height;
    }
    w->fullscreen = w->pending_fullscreen;
    if (w->pending_size.width) w->wl_cfg_width = w->pending_size.width;
    if (w->pending_size.height) w->wl_cfg_height = w->pending_size.height;
    w->wl_configured = true;
}

typedef struct BloodXdgSurfaceListener {
    void (*configure)(void *, struct xdg_surface *, uint32_t);
} BloodXdgSurfaceListener;

static const BloodXdgSurfaceListener g_blood_xdg_surface_listener = {
    .configure = blood_xdg_surface_configure,
};

static void blood_xdg_toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t width, int32_t height, struct blood_wl_array *states) {
    (void)tl;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w) return;
    w->pending_size.width = width > 0 ? (uint32_t)width : 0u;
    w->pending_size.height = height > 0 ? (uint32_t)height : 0u;
    w->pending_fullscreen = false;
    if (states && states->data) {
        const uint32_t *items = states->data;
        for (size_t i = 0; i < states->size / sizeof(*items); i++) {
            if (items[i] == BLOOD_XDG_TOPLEVEL_STATE_FULLSCREEN) w->pending_fullscreen = true;
        }
    }
}
static void blood_xdg_toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (w) w->open = false;
}
static void blood_xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t width, int32_t height) {
    (void)data; (void)tl; (void)width; (void)height;
}
static void blood_xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl, struct blood_wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

typedef struct BloodXdgToplevelListener {
    void (*configure)(void *, struct xdg_toplevel *, int32_t, int32_t, struct blood_wl_array *);
    void (*close)(void *, struct xdg_toplevel *);
    void (*configure_bounds)(void *, struct xdg_toplevel *, int32_t, int32_t);
    void (*wm_capabilities)(void *, struct xdg_toplevel *, struct blood_wl_array *);
} BloodXdgToplevelListener;

static const BloodXdgToplevelListener g_blood_xdg_toplevel_listener = {
    .configure        = blood_xdg_toplevel_configure,
    .close            = blood_xdg_toplevel_close,
    .configure_bounds = blood_xdg_toplevel_configure_bounds,
    .wm_capabilities  = blood_xdg_toplevel_wm_capabilities,
};

static void blood_wl_registry_global(
    void *data,
    struct wl_registry *reg,
    uint32_t name,
    const char *iface_name,
    uint32_t version
) {
    BloodVkWindow *w = (BloodVkWindow *)data;
    if (!w || !reg || !iface_name) return;
    if (strcmp(iface_name, "wl_compositor") == 0 && !w->wl_compositor) {
        uint32_t bind_ver = (version < 4u) ? version : 4u;
        w->wl_compositor = (struct wl_compositor *)w->wl.proxy_marshal_flags(
            (struct wl_proxy *)reg, BLOOD_WL_REGISTRY_BIND,
            w->wl.compositor_iface, bind_ver, 0u,
            name, w->wl.compositor_iface->name, bind_ver, nullptr
        );
    } else if (strcmp(iface_name, "xdg_wm_base") == 0 && !w->xdg_wm_base) {
        uint32_t bind_ver = (version < 2u) ? version : 2u;
        w->xdg_wm_base = (struct xdg_wm_base *)w->wl.proxy_marshal_flags(
            (struct wl_proxy *)reg, BLOOD_WL_REGISTRY_BIND,
            &g_blood_xdg_wm_base_iface, bind_ver, 0u,
            name, g_blood_xdg_wm_base_iface.name, bind_ver, nullptr
        );
        if (w->xdg_wm_base) {
            w->wl.proxy_add_listener(
                (struct wl_proxy *)w->xdg_wm_base,
                (void (**)(void))(uintptr_t)&g_blood_xdg_wm_base_listener,
                w
            );
        }
    } else if (strcmp(iface_name, "wl_seat") == 0 && !w->wl_seat) {
        uint32_t bind_ver = (version < 5u) ? version : 5u;
        w->wl_seat = (struct wl_seat *)w->wl.proxy_marshal_flags(
            (struct wl_proxy *)reg, BLOOD_WL_REGISTRY_BIND,
            w->wl.seat_iface, bind_ver, 0u,
            name, w->wl.seat_iface->name, bind_ver, nullptr
        );
        if (w->wl_seat) {
            w->wl.proxy_add_listener(
                (struct wl_proxy *)w->wl_seat,
                (void (**)(void))(uintptr_t)&g_blood_wl_seat_listener,
                w
            );
        }
    }
}

static void blood_wl_registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

typedef struct BloodWlRegistryListener {
    void (*global)(void *, struct wl_registry *, uint32_t, const char *, uint32_t);
    void (*global_remove)(void *, struct wl_registry *, uint32_t);
} BloodWlRegistryListener;

static const BloodWlRegistryListener g_blood_wl_registry_listener = {
    .global        = blood_wl_registry_global,
    .global_remove = blood_wl_registry_global_remove,
};

static bool load_wayland(BloodVkWindow *w) {
    w->wl_lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!w->wl_lib) return false;
#define WL_SYM(fn) \
    w->wl.fn = (PFN_wl_##fn)dlsym(w->wl_lib, "wl_" #fn); \
    if (!w->wl.fn) return false;
    WL_SYM(display_connect)
    WL_SYM(display_disconnect)
    WL_SYM(display_roundtrip)
    WL_SYM(display_dispatch_pending)
    WL_SYM(display_prepare_read)
    WL_SYM(display_read_events)
    WL_SYM(display_cancel_read)
    WL_SYM(display_flush)
    WL_SYM(display_get_fd)
    WL_SYM(proxy_marshal_flags)
    WL_SYM(proxy_add_listener)
    WL_SYM(proxy_destroy)
    WL_SYM(proxy_get_version)
#undef WL_SYM
    w->wl.registry_iface   = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_registry_interface");
    w->wl.compositor_iface = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_compositor_interface");
    w->wl.surface_iface    = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_surface_interface");
    w->wl.seat_iface       = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_seat_interface");
    w->wl.pointer_iface    = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_pointer_interface");
    w->wl.keyboard_iface   = (const struct blood_wl_interface *)dlsym(w->wl_lib, "wl_keyboard_interface");
    if (!w->wl.registry_iface || !w->wl.compositor_iface || !w->wl.surface_iface ||
        !w->wl.seat_iface || !w->wl.keyboard_iface) {
        return false;
    }
    pthread_mutex_lock(&g_blood_xdg_types_mu);
    g_blood_xdg_get_surface_types[1] = w->wl.surface_iface;
    pthread_mutex_unlock(&g_blood_xdg_types_mu);
    return true;
}

static bool load_xcb(BloodVkWindow *w) {
    w->xcb_lib = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!w->xcb_lib) return false;
#define XCB_SYM(fn) \
    w->xcb.fn = (PFN_xcb_##fn)dlsym(w->xcb_lib, "xcb_" #fn); \
    if (!w->xcb.fn) return false;
    XCB_SYM(connect)
    XCB_SYM(disconnect)
    XCB_SYM(connection_has_error)
    XCB_SYM(get_setup)
    XCB_SYM(setup_roots_iterator)
    XCB_SYM(generate_id)
    XCB_SYM(create_window)
    XCB_SYM(destroy_window)
    XCB_SYM(map_window)
    XCB_SYM(change_property)
    XCB_SYM(intern_atom)
    XCB_SYM(intern_atom_reply)
    XCB_SYM(flush)
    XCB_SYM(poll_for_event)
#undef XCB_SYM
    return true;
}

static void cleanup_wayland_window_handles(BloodVkWindow *w) {
    if (w->xdg_toplevel && w->wl.proxy_marshal_flags) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_toplevel);
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_toplevel, BLOOD_XDG_TOPLEVEL_DESTROY, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        w->xdg_toplevel = nullptr;
    }
    if (w->xdg_surface && w->wl.proxy_marshal_flags) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_surface);
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_surface, BLOOD_XDG_SURFACE_DESTROY, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        w->xdg_surface = nullptr;
    }
    if (w->wl_surface && w->wl.proxy_marshal_flags) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_surface);
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->wl_surface, BLOOD_WL_SURFACE_DESTROY, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        w->wl_surface = nullptr;
    }
    if (w->wl_pointer && w->wl.proxy_destroy) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_pointer);
        if (ver >= 3u && w->wl.proxy_marshal_flags) {
            w->wl.proxy_marshal_flags((struct wl_proxy *)w->wl_pointer, BLOOD_WL_POINTER_RELEASE, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        } else {
            w->wl.proxy_destroy((struct wl_proxy *)w->wl_pointer);
        }
        w->wl_pointer = nullptr;
    }
    if (w->wl_keyboard && w->wl.proxy_destroy) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_keyboard);
        if (ver >= 3u && w->wl.proxy_marshal_flags) {
            w->wl.proxy_marshal_flags((struct wl_proxy *)w->wl_keyboard, BLOOD_WL_KEYBOARD_RELEASE, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        } else {
            w->wl.proxy_destroy((struct wl_proxy *)w->wl_keyboard);
        }
        w->wl_keyboard = nullptr;
    }
    if (w->wl_seat && w->wl.proxy_destroy) {
        w->wl.proxy_destroy((struct wl_proxy *)w->wl_seat);
        w->wl_seat = nullptr;
    }
    if (w->xdg_wm_base && w->wl.proxy_marshal_flags) {
        uint32_t ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_wm_base);
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_wm_base, BLOOD_XDG_WM_BASE_DESTROY, nullptr, ver, BLOOD_WL_MARSHAL_FLAG_DESTROY);
        w->xdg_wm_base = nullptr;
    }
    if (w->wl_compositor && w->wl.proxy_destroy) {
        w->wl.proxy_destroy((struct wl_proxy *)w->wl_compositor);
        w->wl_compositor = nullptr;
    }
    if (w->wl_registry && w->wl.proxy_destroy) {
        w->wl.proxy_destroy((struct wl_proxy *)w->wl_registry);
        w->wl_registry = nullptr;
    }
    if (w->wl_display && w->wl.display_disconnect) {
        w->wl.display_disconnect(w->wl_display);
        w->wl_display = nullptr;
    }
    if (w->wl_lib) {
        dlclose(w->wl_lib);
        w->wl_lib = nullptr;
    }
}

static bool init_wayland_window(
    BloodVkDevice *dev,
    BloodVkWindow *w,
    const uint8_t *title,
    size_t title_len,
    uint32_t width,
    uint32_t height
) {
    if (!dev->has_wayland_surface_ext || !dev->vk.CreateWaylandSurfaceKHR) return false;
    if (!load_wayland(w)) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    w->wl_display = w->wl.display_connect(nullptr);
    if (!w->wl_display) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    uint32_t disp_ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_display);
    w->wl_registry = (struct wl_registry *)w->wl.proxy_marshal_flags(
        (struct wl_proxy *)w->wl_display, BLOOD_WL_DISPLAY_GET_REGISTRY,
        w->wl.registry_iface, disp_ver, 0u, nullptr
    );
    if (!w->wl_registry) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    w->wl.proxy_add_listener(
        (struct wl_proxy *)w->wl_registry,
        (void (**)(void))(uintptr_t)&g_blood_wl_registry_listener,
        w
    );
    if (w->wl.display_roundtrip(w->wl_display) < 0 || !w->wl_compositor || !w->xdg_wm_base) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    // Second roundtrip completes initial `wl_seat` capability advertisement -> `wl_keyboard`.
    if (w->wl_seat) {
        w->wl.display_roundtrip(w->wl_display);
    }

    uint32_t comp_ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_compositor);
    w->wl_surface = (struct wl_surface *)w->wl.proxy_marshal_flags(
        (struct wl_proxy *)w->wl_compositor, BLOOD_WL_COMPOSITOR_CREATE_SURFACE,
        w->wl.surface_iface, comp_ver, 0u, nullptr
    );
    if (!w->wl_surface) {
        cleanup_wayland_window_handles(w);
        return false;
    }

    uint32_t wm_ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_wm_base);
    w->xdg_surface = (struct xdg_surface *)w->wl.proxy_marshal_flags(
        (struct wl_proxy *)w->xdg_wm_base, BLOOD_XDG_WM_BASE_GET_XDG_SURFACE,
        &g_blood_xdg_surface_iface, wm_ver, 0u, nullptr, w->wl_surface
    );
    if (!w->xdg_surface) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    w->wl.proxy_add_listener(
        (struct wl_proxy *)w->xdg_surface,
        (void (**)(void))(uintptr_t)&g_blood_xdg_surface_listener,
        w
    );

    uint32_t xs_ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_surface);
    w->xdg_toplevel = (struct xdg_toplevel *)w->wl.proxy_marshal_flags(
        (struct wl_proxy *)w->xdg_surface, BLOOD_XDG_SURFACE_GET_TOPLEVEL,
        &g_blood_xdg_toplevel_iface, xs_ver, 0u, nullptr
    );
    if (!w->xdg_toplevel) {
        cleanup_wayland_window_handles(w);
        return false;
    }
    w->wl.proxy_add_listener(
        (struct wl_proxy *)w->xdg_toplevel,
        (void (**)(void))(uintptr_t)&g_blood_xdg_toplevel_listener,
        w
    );

    uint32_t tl_ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_toplevel);
    char title_buf[256];
    if (title && title_len > 0u) {
        size_t copy_n = (title_len < sizeof(title_buf) - 1u) ? title_len : (sizeof(title_buf) - 1u);
        memcpy(title_buf, title, copy_n);
        title_buf[copy_n] = '\0';
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_toplevel, BLOOD_XDG_TOPLEVEL_SET_TITLE, nullptr, tl_ver, 0u, title_buf);
    }
    w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_toplevel, BLOOD_XDG_TOPLEVEL_SET_APP_ID, nullptr, tl_ver, 0u, "blood-gpu");

    // Initial commit triggers compositor `xdg_surface.configure` before swapchain attachment.
    uint32_t surf_ver = w->wl.proxy_get_version((struct wl_proxy *)w->wl_surface);
    w->wl.proxy_marshal_flags((struct wl_proxy *)w->wl_surface, BLOOD_WL_SURFACE_COMMIT, nullptr, surf_ver, 0u);
    w->wl_cfg_width = width;
    w->wl_cfg_height = height;
    w->wl.display_roundtrip(w->wl_display);
    w->wsi = BLOOD_WSI_WAYLAND;
    return true;
}

static bool init_xcb_window(
    BloodVkDevice *dev,
    BloodVkWindow *w,
    const uint8_t *title,
    size_t title_len,
    uint32_t width,
    uint32_t height
) {
    if (!dev->has_xcb_surface_ext || !dev->vk.CreateXcbSurfaceKHR) return false;
    if (!load_xcb(w)) return false;

    int screen_num = 0;
    w->conn = w->xcb.connect(nullptr, &screen_num);
    if (!w->conn || w->xcb.connection_has_error(w->conn)) {
        return false;
    }

    const xcb_setup_t *setup = w->xcb.get_setup(w->conn);
    xcb_screen_iterator_t iter = w->xcb.setup_roots_iterator(setup);
    xcb_screen_t *screen = iter.data;
    if (!screen) return false;

    w->win_id = w->xcb.generate_id(w->conn);
    uint32_t mask = BLOOD_XCB_CW_BACK_PIXEL | BLOOD_XCB_CW_EVENT_MASK;
    uint32_t vals[2] = {
        screen->black_pixel,
        BLOOD_XCB_EVENT_MASK_KEY_PRESS
            | BLOOD_XCB_EVENT_MASK_KEY_RELEASE
            | BLOOD_XCB_EVENT_MASK_BUTTON_PRESS
            | BLOOD_XCB_EVENT_MASK_BUTTON_RELEASE
            | BLOOD_XCB_EVENT_MASK_POINTER_MOTION
            | BLOOD_XCB_EVENT_MASK_FOCUS_CHANGE
            | BLOOD_XCB_EVENT_MASK_STRUCTURE,
    };
    w->xcb.create_window(
        w->conn, BLOOD_XCB_COPY_FROM_PARENT, w->win_id, screen->root,
        0, 0, (uint16_t)width, (uint16_t)height, 0u,
        BLOOD_XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, vals
    );

    if (title && title_len > 0u) {
        w->xcb.change_property(
            w->conn, BLOOD_XCB_PROP_MODE_REPLACE, w->win_id,
            BLOOD_XCB_ATOM_WM_NAME, BLOOD_XCB_ATOM_STRING, 8u,
            (uint32_t)title_len, title
        );
    }

    xcb_intern_atom_cookie_t c_proto = w->xcb.intern_atom(w->conn, 1u, 12u, "WM_PROTOCOLS");
    xcb_intern_atom_cookie_t c_del = w->xcb.intern_atom(w->conn, 0u, 16u, "WM_DELETE_WINDOW");
    xcb_intern_atom_reply_t *r_proto = w->xcb.intern_atom_reply(w->conn, c_proto, nullptr);
    xcb_intern_atom_reply_t *r_del = w->xcb.intern_atom_reply(w->conn, c_del, nullptr);
    if (r_proto && r_del) {
        w->wm_delete = r_del->atom;
        w->xcb.change_property(
            w->conn, BLOOD_XCB_PROP_MODE_REPLACE, w->win_id,
            r_proto->atom, BLOOD_XCB_ATOM_ATOM, 32u, 1u, &w->wm_delete
        );
    }
    free(r_proto);
    free(r_del);

    w->xcb.map_window(w->conn, w->win_id);
    w->xcb.flush(w->conn);
    w->wl_cfg_width = width;
    w->wl_cfg_height = height;
    w->wsi = BLOOD_WSI_XCB;
    return true;
}

// Surface support can differ between displays, Wayland and XCB on one device.
// Enumerate at swapchain creation only. FIFO is the portable fallback.
static VkPresentModeKHR window_present_mode(BloodVkDevice *dev, const BloodVkWindow *w) {
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR query = dev->vk.GetPhysicalDeviceSurfacePresentModesKHR;
    uint32_t count = 0u;
    if (!w->uncapped || !query || query(dev->phys_device, w->surface, &count, nullptr) != VK_SUCCESS ||
        count == 0u) return VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR *modes = calloc(count, sizeof(*modes));
    if (!modes) return VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (query(dev->phys_device, w->surface, &count, modes) == VK_SUCCESS) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                break;
            }
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
    }
    free(modes);
    return mode;
}

static bool recreate_window_swapchain_locked(
    BloodVkDevice *dev,
    BloodVkWindow *w,
    uint32_t want_w,
    uint32_t want_h
) {
    if (!dev || !w || w->surface == VK_NULL_HANDLE) return false;
    if (w->swapchain != VK_NULL_HANDLE) {
        dev->vk.DeviceWaitIdle(dev->device);
    }

    VkSurfaceCapabilitiesKHR scaps = {0};
    dev->vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(dev->phys_device, w->surface, &scaps);

    VkExtent2D ext = { want_w, want_h };
    if (scaps.currentExtent.width != UINT32_MAX && scaps.currentExtent.width > 0u && scaps.currentExtent.height > 0u) {
        ext = scaps.currentExtent;
    } else {
        if (ext.width < scaps.minImageExtent.width) ext.width = scaps.minImageExtent.width;
        if (ext.width > scaps.maxImageExtent.width && scaps.maxImageExtent.width > 0u) ext.width = scaps.maxImageExtent.width;
        if (ext.height < scaps.minImageExtent.height) ext.height = scaps.minImageExtent.height;
        if (ext.height > scaps.maxImageExtent.height && scaps.maxImageExtent.height > 0u) ext.height = scaps.maxImageExtent.height;
    }
    if (ext.width == 0u || ext.height == 0u) return false;

    uint32_t img_cnt = scaps.minImageCount + 1u;
    if (scaps.maxImageCount > 0u && img_cnt > scaps.maxImageCount) img_cnt = scaps.maxImageCount;

    VkCompositeAlphaFlagBitsKHR comp_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) == 0u) {
        if ((scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) != 0u) {
            comp_alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        } else if ((scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) != 0u) {
            comp_alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
        } else if ((scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0u) {
            comp_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
    }

    VkSwapchainKHR old_sw = w->swapchain;
    VkSwapchainCreateInfoKHR sw_ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = w->surface,
        .minImageCount = img_cnt,
        .imageFormat = w->swap_format,
        .imageColorSpace = w->swap_color_space,
        .imageExtent = ext,
        .imageArrayLayers = 1u,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = scaps.currentTransform,
        .compositeAlpha = comp_alpha,
        .presentMode = window_present_mode(dev, w),
        .clipped = VK_TRUE,
        .oldSwapchain = old_sw,
    };
    VkSwapchainKHR new_sw = VK_NULL_HANDLE;
    if (dev->vk.CreateSwapchainKHR(dev->device, &sw_ci, nullptr, &new_sw) != VK_SUCCESS) {
        return false;
    }

    uint32_t new_cnt = 0u;
    dev->vk.GetSwapchainImagesKHR(dev->device, new_sw, &new_cnt, nullptr);
    VkImage *new_imgs = (VkImage *)calloc(new_cnt, sizeof(VkImage));
    VkSemaphore *new_sems = (VkSemaphore *)calloc(new_cnt, sizeof(VkSemaphore));
    if (!new_imgs || !new_sems) {
        free(new_imgs);
        free(new_sems);
        dev->vk.DestroySwapchainKHR(dev->device, new_sw, nullptr);
        return false;
    }
    dev->vk.GetSwapchainImagesKHR(dev->device, new_sw, &new_cnt, new_imgs);
    VkSemaphoreCreateInfo bin_sem_ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0u; i < new_cnt; i++) {
        if (dev->vk.CreateSemaphore(dev->device, &bin_sem_ci, nullptr, &new_sems[i]) != VK_SUCCESS) {
            for (uint32_t j = 0u; j < i; j++) dev->vk.DestroySemaphore(dev->device, new_sems[j], nullptr);
            free(new_imgs);
            free(new_sems);
            dev->vk.DestroySwapchainKHR(dev->device, new_sw, nullptr);
            return false;
        }
    }

    if (w->render_done_sems) {
        for (uint32_t i = 0u; i < w->image_count; i++) {
            if (w->render_done_sems[i] != VK_NULL_HANDLE) {
                dev->vk.DestroySemaphore(dev->device, w->render_done_sems[i], nullptr);
            }
        }
        free(w->render_done_sems);
    }
    free(w->images);
    if (old_sw != VK_NULL_HANDLE) {
        dev->vk.DestroySwapchainKHR(dev->device, old_sw, nullptr);
    }

    w->swapchain = new_sw;
    w->present_mode = sw_ci.presentMode;
    w->extent = ext;
    w->wl_cfg_width = ext.width;
    w->wl_cfg_height = ext.height;
    w->image_count = new_cnt;
    w->images = new_imgs;
    w->render_done_sems = new_sems;
    return true;
}

int32_t blood_vk_window_create(
    uint64_t dev_h,
    const uint8_t *title,
    size_t title_len,
    uint32_t width,
    uint32_t height,
    uint32_t uncapped,
    uint64_t *out_win
) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    if (!dev || !out_win || width == 0u || height == 0u) return BLOOD_VK_ERR_INVALID_DESC;
    *out_win = 0u;

    if (!dev->has_swapchain_ext || !dev->vk.CreateSwapchainKHR) {
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    bool can_wl = dev->has_wayland_surface_ext && dev->vk.CreateWaylandSurfaceKHR != nullptr;
    bool can_xcb = dev->has_xcb_surface_ext && dev->vk.CreateXcbSurfaceKHR != nullptr;
    if (!can_wl && !can_xcb) {
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    const char *wsi_env = getenv("BLOOD_GPU_WSI");
    bool force_wl = wsi_env && strcmp(wsi_env, "wayland") == 0;
    bool force_xcb = wsi_env && strcmp(wsi_env, "xcb") == 0;
    const char *wl_disp_env = getenv("WAYLAND_DISPLAY");
    bool prefer_wl = force_wl || (!force_xcb && wl_disp_env && wl_disp_env[0] != '\0');

    BloodVkWindow *w = (BloodVkWindow *)calloc(1u, sizeof(BloodVkWindow));
    if (!w) return BLOOD_VK_ERR_OUT_OF_MEMORY;
    w->uncapped = uncapped != 0u;

    bool win_ok = false;
    if (prefer_wl && can_wl) {
        win_ok = init_wayland_window(dev, w, title, title_len, width, height);
    }
    if (!win_ok && !force_wl && can_xcb) {
        win_ok = init_xcb_window(dev, w, title, title_len, width, height);
    }
    if (!win_ok) {
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return BLOOD_VK_ERR_NO_DEVICE;
    }
    w->open = true;

    pthread_mutex_lock(&dev->mu);

    VkResult surf_res = VK_ERROR_EXTENSION_NOT_PRESENT;
    if (w->wsi == BLOOD_WSI_WAYLAND) {
        BloodVkWaylandSurfaceCreateInfoKHR sci = {
            .sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
            .display = w->wl_display,
            .surface = w->wl_surface,
        };
        surf_res = dev->vk.CreateWaylandSurfaceKHR(dev->instance, &sci, nullptr, &w->surface);
    } else {
        BloodVkXcbSurfaceCreateInfoKHR sci = {
            .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
            .connection = w->conn,
            .window = w->win_id,
        };
        surf_res = dev->vk.CreateXcbSurfaceKHR(dev->instance, &sci, nullptr, &w->surface);
    }
    if (surf_res != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->mu);
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkBool32 supported = VK_FALSE;
    dev->vk.GetPhysicalDeviceSurfaceSupportKHR(dev->phys_device, dev->gfx_family, w->surface, &supported);
    if (!supported) {
        pthread_mutex_unlock(&dev->mu);
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkSurfaceCapabilitiesKHR scaps = {0};
    dev->vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(dev->phys_device, w->surface, &scaps);

    uint32_t fmt_count = 0u;
    dev->vk.GetPhysicalDeviceSurfaceFormatsKHR(dev->phys_device, w->surface, &fmt_count, nullptr);
    VkSurfaceFormatKHR chosen = { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    if (fmt_count > 0u) {
        VkSurfaceFormatKHR *fmts = (VkSurfaceFormatKHR *)calloc(fmt_count, sizeof(VkSurfaceFormatKHR));
        if (fmts) {
            dev->vk.GetPhysicalDeviceSurfaceFormatsKHR(dev->phys_device, w->surface, &fmt_count, fmts);
            chosen = fmts[0];
            for (uint32_t i = 0u; i < fmt_count; i++) {
                if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
                    chosen = fmts[i];
                    break;
                }
            }
            free(fmts);
        }
    }

    w->swap_format = chosen.format;
    w->swap_color_space = chosen.colorSpace;

    uint32_t want_w = (w->wl_cfg_width > 0u) ? w->wl_cfg_width : width;
    uint32_t want_h = (w->wl_cfg_height > 0u) ? w->wl_cfg_height : height;
    if (!recreate_window_swapchain_locked(dev, w, want_w, want_h)) {
        pthread_mutex_unlock(&dev->mu);
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return BLOOD_VK_ERR_CAPABILITY_UNSUPPORTED;
    }

    VkSemaphoreCreateInfo bin_sem_ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (dev->vk.CreateSemaphore(dev->device, &bin_sem_ci, nullptr, &w->img_avail) != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->mu);
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return BLOOD_VK_ERR_OUT_OF_MEMORY;
    }

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = dev->gfx_family,
    };
    VkResult vr = dev->vk.CreateCommandPool(dev->device, &cp_ci, nullptr, &w->present_pool);
    if (vr == VK_SUCCESS) {
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = w->present_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1u,
        };
        vr = dev->vk.AllocateCommandBuffers(dev->device, &ai, &w->present_cmd);
    }
    if (vr != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->mu);
        blood_vk_window_destroy(dev_h, (uint64_t)(uintptr_t)w);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_OUT_OF_MEMORY);
    }

    pthread_mutex_unlock(&dev->mu);
    *out_win = (uint64_t)(uintptr_t)w;
    return BLOOD_VK_OK;
}

int32_t blood_vk_window_poll(uint64_t win_h) {
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w || !w->open) return 0;

    if (w->wsi == BLOOD_WSI_WAYLAND) {
        if (!w->wl_display) return 0;
        if (w->wl.display_dispatch_pending(w->wl_display) < 0) {
            w->open = false;
            return 0;
        }
        w->wl.display_flush(w->wl_display);
        if (w->wl.display_prepare_read(w->wl_display) == 0) {
            struct pollfd pfd = {
                .fd = w->wl.display_get_fd(w->wl_display),
                .events = POLLIN,
                .revents = 0,
            };
            int pr = poll(&pfd, 1, 0);
            if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                if (w->wl.display_read_events(w->wl_display) < 0) {
                    w->open = false;
                } else {
                    if (w->wl.display_dispatch_pending(w->wl_display) < 0) w->open = false;
                }
            } else {
                w->wl.display_cancel_read(w->wl_display);
                if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR)) != 0) {
                    w->open = false;
                }
            }
        } else {
            if (w->wl.display_dispatch_pending(w->wl_display) < 0) w->open = false;
        }
        return w->open ? 1 : 0;
    }

    if (!w->conn) return 0;
    xcb_generic_event_t *ev = nullptr;
    while ((ev = w->xcb.poll_for_event(w->conn)) != nullptr) {
        uint8_t rt = ev->response_type & 0x7Fu;
        if (rt == BLOOD_XCB_CLIENT_MESSAGE) {
            const xcb_client_message_event_t *cm = (const xcb_client_message_event_t *)ev;
            if (cm->data.data32[0] == w->wm_delete) {
                w->open = false;
            }
        } else if (rt == BLOOD_XCB_FOCUS_IN || rt == BLOOD_XCB_FOCUS_OUT) {
            blood_window_set_focus(w, rt == BLOOD_XCB_FOCUS_IN);
        } else if (rt == BLOOD_XCB_KEY_PRESS || rt == BLOOD_XCB_KEY_RELEASE) {
            const xcb_key_press_event_t *kp = (const xcb_key_press_event_t *)ev;
            if (kp->detail >= 8u) {
                blood_window_apply_evdev_key(w, (uint32_t)(kp->detail - 8u), rt == BLOOD_XCB_KEY_PRESS);
            }
        } else if (rt == BLOOD_XCB_BUTTON_PRESS || rt == BLOOD_XCB_BUTTON_RELEASE) {
            const xcb_key_press_event_t *bp = (const xcb_key_press_event_t *)ev;
            bool down = (rt == BLOOD_XCB_BUTTON_PRESS);
            if (bp->detail == 1u) { if (down) w->buttons |= 1u; else w->buttons &= ~1u; }
            else if (bp->detail == 3u) { if (down) w->buttons |= 2u; else w->buttons &= ~2u; }
            else if (bp->detail == 2u) { if (down) w->buttons |= 4u; else w->buttons &= ~4u; }
            else if (down && bp->detail == 4u) { w->wheel_y -= 15.0f; }
            else if (down && bp->detail == 5u) { w->wheel_y += 15.0f; }
            w->mouse_x = (float)bp->event_x;
            w->mouse_y = (float)bp->event_y;
        } else if (rt == BLOOD_XCB_MOTION_NOTIFY) {
            const xcb_key_press_event_t *mp = (const xcb_key_press_event_t *)ev;
            float nx = (float)mp->event_x;
            float ny = (float)mp->event_y;
            if ((w->buttons & 1u) != 0u) {
                w->drag_dx += nx - w->mouse_x;
                w->drag_dy += ny - w->mouse_y;
            }
            w->mouse_x = nx;
            w->mouse_y = ny;
        } else if (rt == BLOOD_XCB_CONFIGURE_NOTIFY) {
            const xcb_configure_notify_event_t *cn = (const xcb_configure_notify_event_t *)ev;
            if (cn->width > 0u) w->wl_cfg_width = (uint32_t)cn->width;
            if (cn->height > 0u) w->wl_cfg_height = (uint32_t)cn->height;
        }
        free(ev);
    }
    return w->open ? 1 : 0;
}

int32_t blood_vk_window_poll_input(uint64_t win_h, BloodVkWindowInput *out_input) {
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w || !out_input) return BLOOD_VK_ERR_INVALID_HANDLE;
    out_input->width = (w->wl_cfg_width > 0u) ? w->wl_cfg_width : w->extent.width;
    out_input->height = (w->wl_cfg_height > 0u) ? w->wl_cfg_height : w->extent.height;
    out_input->mouse_x = w->mouse_x;
    out_input->mouse_y = w->mouse_y;
    out_input->drag_dx = w->drag_dx;
    out_input->drag_dy = w->drag_dy;
    out_input->wheel_y = w->wheel_y;
    out_input->buttons = w->buttons;
    out_input->keys_held = w->keys_held;
    out_input->keys_pressed = w->keys_pressed;
    out_input->focused = w->focused;
    out_input->fullscreen = w->fullscreen;
    w->drag_dx = 0.0f;
    w->drag_dy = 0.0f;
    w->wheel_y = 0.0f;
    w->keys_pressed = 0u;
    return BLOOD_VK_OK;
}

int32_t blood_vk_window_request_fullscreen(uint64_t win_h, uint32_t enabled) {
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w || !w->open || w->wsi != BLOOD_WSI_WAYLAND || !w->xdg_toplevel) return 0;
    struct wl_proxy *tl = (struct wl_proxy *)w->xdg_toplevel;
    uint32_t ver = w->wl.proxy_get_version(tl);
    if (enabled) {
        w->wl.proxy_marshal_flags(tl, BLOOD_XDG_TOPLEVEL_SET_FULLSCREEN, nullptr, ver, 0u, (void *)nullptr);
    } else {
        w->wl.proxy_marshal_flags(tl, BLOOD_XDG_TOPLEVEL_UNSET_FULLSCREEN, nullptr, ver, 0u);
    }
    return w->wl.display_flush(w->wl_display) >= 0 || errno == EAGAIN;
}

void blood_vk_window_set_title(uint64_t win_h, const uint8_t *title, size_t title_len) {
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w || !w->open || !title || title_len == 0u) return;
    if (w->wsi == BLOOD_WSI_WAYLAND && w->xdg_toplevel && w->wl.proxy_marshal_flags) {
        char buf[256];
        size_t copy_n = (title_len < sizeof(buf) - 1u) ? title_len : (sizeof(buf) - 1u);
        memcpy(buf, title, copy_n);
        buf[copy_n] = '\0';
        uint32_t tl_ver = w->wl.proxy_get_version((struct wl_proxy *)w->xdg_toplevel);
        w->wl.proxy_marshal_flags((struct wl_proxy *)w->xdg_toplevel, BLOOD_XDG_TOPLEVEL_SET_TITLE, nullptr, tl_ver, 0u, buf);
        if (w->wl_display && w->wl.display_flush) w->wl.display_flush(w->wl_display);
    } else if (w->wsi == BLOOD_WSI_XCB && w->conn && w->win_id && w->xcb.change_property) {
        w->xcb.change_property(
            w->conn, BLOOD_XCB_PROP_MODE_REPLACE, w->win_id,
            BLOOD_XCB_ATOM_WM_NAME, BLOOD_XCB_ATOM_STRING, 8u,
            (uint32_t)title_len, title
        );
        if (w->xcb.flush) w->xcb.flush(w->conn);
    }
}

int32_t blood_vk_window_wsi_kind(uint64_t win_h) {
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w) return 0;
    return (int32_t)w->wsi;
}

int32_t blood_vk_window_present_mode(uint64_t win_h) {
    const BloodVkWindow *w = (const BloodVkWindow *)(uintptr_t)win_h;
    return w ? (int32_t)w->present_mode : -1;
}

int32_t blood_vk_window_present_texture(uint64_t dev_h, uint64_t win_h, uint64_t tex_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!dev || !w || !w->open || w->swapchain == VK_NULL_HANDLE) return BLOOD_VK_ERR_INVALID_HANDLE;

    pthread_mutex_lock(&dev->mu);
    BloodVkTexture *src = nullptr;
    BLOOD_TABLE_LOOKUP(dev->textures, dev->textures_cap, tex_h, src);
    if (!src || src->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        pthread_mutex_unlock(&dev->mu);
        return BLOOD_VK_ERR_INVALID_HANDLE;
    }

    if (w->wl_cfg_width > 0u && w->wl_cfg_height > 0u &&
        (w->wl_cfg_width != w->extent.width || w->wl_cfg_height != w->extent.height)) {
        recreate_window_swapchain_locked(dev, w, w->wl_cfg_width, w->wl_cfg_height);
    }

    uint32_t img_idx = 0u;
    VkResult vr = dev->vk.AcquireNextImageKHR(
        dev->device, w->swapchain, UINT64_MAX, w->img_avail, VK_NULL_HANDLE, &img_idx
    );
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        uint32_t rw = (w->wl_cfg_width > 0u) ? w->wl_cfg_width : w->extent.width;
        uint32_t rh = (w->wl_cfg_height > 0u) ? w->wl_cfg_height : w->extent.height;
        if (!recreate_window_swapchain_locked(dev, w, rw, rh)) {
            pthread_mutex_unlock(&dev->mu);
            return BLOOD_VK_OK;
        }
        vr = dev->vk.AcquireNextImageKHR(
            dev->device, w->swapchain, UINT64_MAX, w->img_avail, VK_NULL_HANDLE, &img_idx
        );
    }
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        pthread_mutex_unlock(&dev->mu);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    }

    // The timeline wait at the end of this call retires the previous use.
    VkCommandBuffer cb = w->present_cmd;
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vr = dev->vk.ResetCommandPool(dev->device, w->present_pool, 0u);
    if (vr == VK_SUCCESS) vr = dev->vk.BeginCommandBuffer(cb, &bi);
    if (vr != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->mu);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    }

    vk_transition_texture(dev, cb, src,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

    VkImageMemoryBarrier2 to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
        .srcAccessMask = VK_ACCESS_2_NONE,
        .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = w->images[img_idx],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    VkDependencyInfo dep1 = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1u,
        .pImageMemoryBarriers = &to_dst,
    };
    dev->vk.CmdPipelineBarrier2(cb, &dep1);

    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)src->width, (int32_t)src->height, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)w->extent.width, (int32_t)w->extent.height, 1 } },
    };
    dev->vk.CmdBlitImage(
        cb, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        w->images[img_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1u, &blit, VK_FILTER_LINEAR
    );

    VkImageMemoryBarrier2 to_present = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
        .dstAccessMask = VK_ACCESS_2_NONE,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = w->images[img_idx],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    VkDependencyInfo dep2 = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1u,
        .pImageMemoryBarriers = &to_present,
    };
    dev->vk.CmdPipelineBarrier2(cb, &dep2);
    vr = dev->vk.EndCommandBuffer(cb);
    if (vr != VK_SUCCESS) {
        pthread_mutex_unlock(&dev->mu);
        return map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
    }

    uint64_t wait_tl = dev->next_timeline_value;
    uint64_t sig_tl = ++dev->next_timeline_value;

    VkSemaphoreSubmitInfo waits[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = w->img_avail,
            .stageMask = VK_PIPELINE_STAGE_2_BLIT_BIT,
        },
        {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = dev->timeline_sem,
            .value = wait_tl,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        },
    };
    VkSemaphore render_done = w->render_done_sems[img_idx];
    VkSemaphoreSubmitInfo sigs[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = render_done,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        },
        {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = dev->timeline_sem,
            .value = sig_tl,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        },
    };
    VkCommandBufferSubmitInfo cb_si = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cb,
    };
    VkSubmitInfo2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = (wait_tl > 0u) ? 2u : 1u,
        .pWaitSemaphoreInfos = waits,
        .commandBufferInfoCount = 1u,
        .pCommandBufferInfos = &cb_si,
        .signalSemaphoreInfoCount = 2u,
        .pSignalSemaphoreInfos = sigs,
    };
    vr = dev->vk.QueueSubmit2(dev->queues[BLOOD_VK_QUEUE_GRAPHICS], 1u, &sub, VK_NULL_HANDLE);
    if (vr == VK_SUCCESS) {
        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1u,
            .pWaitSemaphores = &render_done,
            .swapchainCount = 1u,
            .pSwapchains = &w->swapchain,
            .pImageIndices = &img_idx,
        };
        vr = dev->vk.QueuePresentKHR(dev->queues[BLOOD_VK_QUEUE_GRAPHICS], &pi);
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &dev->timeline_sem,
            .pValues = &sig_tl,
        };
        VkResult waited = dev->vk.WaitSemaphores(dev->device, &wi, UINT64_MAX);
        if (waited != VK_SUCCESS) vr = waited;
    }
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_SUBOPTIMAL_KHR) {
        uint32_t rw = (w->wl_cfg_width > 0u) ? w->wl_cfg_width : w->extent.width;
        uint32_t rh = (w->wl_cfg_height > 0u) ? w->wl_cfg_height : w->extent.height;
        recreate_window_swapchain_locked(dev, w, rw, rh);
        vr = VK_SUCCESS;
    }
    pthread_mutex_unlock(&dev->mu);
    return (vr == VK_SUCCESS) ? BLOOD_VK_OK : map_vk_result(dev, vr, BLOOD_VK_ERR_SUBMIT_FAILED);
}

void blood_vk_window_destroy(uint64_t dev_h, uint64_t win_h) {
    BloodVkDevice *dev = dev_from_u64(dev_h);
    BloodVkWindow *w = (BloodVkWindow *)(uintptr_t)win_h;
    if (!w) return;

    if (dev && dev->device != VK_NULL_HANDLE) {
        pthread_mutex_lock(&dev->mu);
        dev->vk.DeviceWaitIdle(dev->device);
        if (w->present_pool != VK_NULL_HANDLE) dev->vk.DestroyCommandPool(dev->device, w->present_pool, nullptr);
        if (w->img_avail != VK_NULL_HANDLE) dev->vk.DestroySemaphore(dev->device, w->img_avail, nullptr);
        if (w->render_done_sems) {
            for (uint32_t i = 0u; i < w->image_count; i++) {
                if (w->render_done_sems[i] != VK_NULL_HANDLE) {
                    dev->vk.DestroySemaphore(dev->device, w->render_done_sems[i], nullptr);
                }
            }
        }
        if (w->swapchain != VK_NULL_HANDLE && dev->vk.DestroySwapchainKHR) {
            dev->vk.DestroySwapchainKHR(dev->device, w->swapchain, nullptr);
        }
        if (w->surface != VK_NULL_HANDLE && dev->vk.DestroySurfaceKHR) {
            dev->vk.DestroySurfaceKHR(dev->instance, w->surface, nullptr);
        }
        pthread_mutex_unlock(&dev->mu);
    }
    free(w->render_done_sems);
    free(w->images);
    if (w->conn) {
        if (w->win_id && w->xcb.destroy_window) w->xcb.destroy_window(w->conn, w->win_id);
        if (w->xcb.disconnect) w->xcb.disconnect(w->conn);
    }
    if (w->xcb_lib) dlclose(w->xcb_lib);
    cleanup_wayland_window_handles(w);
    free(w);
}
