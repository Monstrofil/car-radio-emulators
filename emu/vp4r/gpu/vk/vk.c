/*
 * Vulkan, loaded at run time. Colours are a storage image of 32-bit words that
 * the fragment shaders read and write under pixel interlock: the SGX blends in
 * the shader. Depth and stencil are an attachment.
 *
 * One command buffer per scene, submitted when the scene ends or has much to
 * do; one more, before it, for the uploads of textures. Each submission is
 * waited for.
 *
 * Only the process sgx-vulkan has this file in it: see vk.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "vk.h"
#include <dlfcn.h>
#include <stdarg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const uint32_t quad_vert[] = {
#include "shaders/quad.vert.inc"
};

#define FUNCTIONS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) \
    X(InvalidateMappedMemoryRanges) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(BindBufferMemory) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) \
    X(CreateSampler) X(DestroySampler) \
    X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreatePipelineCache) X(DestroyPipelineCache) X(GetPipelineCacheData) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateCommandPool) X(DestroyCommandPool) X(ResetCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
    X(CmdPipelineBarrier2) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) \
    X(CmdClearColorImage) \
    X(CmdBeginRendering) X(CmdEndRendering) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdBindIndexBuffer) X(CmdPushConstants) \
    X(CmdSetViewport) X(CmdSetScissor) X(CmdSetCullMode) X(CmdSetFrontFace) \
    X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) \
    X(CmdSetDepthCompareOp) X(CmdSetStencilTestEnable) X(CmdSetStencilOp) \
    X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) \
    X(CmdSetStencilReference) X(CmdSetDepthBiasEnable) X(CmdSetDepthBias) \
    X(CmdSetLineWidth) X(CmdDrawIndexed)

/*
 * Limits on what a guest's programs can cost. A submission that has not ended
 * after TIMEOUT_NS is not waited for any longer, and the device is given up. To
 * stay far below that, a scene is cut into submissions of at most
 * so many instructions, counted as if every triangle filled its rectangle and
 * every program took its longest way. A scene that has taken SCENE_SECONDS gets
 * no more draws. A GPU is shared, and mostly not interrupted within a draw, so
 * its submissions are shorter.
 */
#define TIMEOUT_NS          5000000000u
#define CPU_MOST_WORK       4e9f
#define GPU_MOST_WORK       2.5e8f
#define SCENE_SECONDS       4.0

/* memory in big pieces, given back as a whole when nothing in them is used */
#define BLOCK_SIZE          (16u << 20)
#define MAX_BLOCKS          256
typedef struct { VkDeviceSize at, size; } Span;
typedef struct {
    VkDeviceMemory memory;
    VkDeviceSize size;
    unsigned type;
    Span *span;                 /* what is used, in order */
    unsigned spans, room;
} Block;
typedef struct {
    int block;                  /* -1: none */
    VkDeviceSize at;
} Place;

/* what the shaders read, and texels on their way */
#define CHUNK_SIZE          (4u << 20)
#define MAX_CHUNKS          64
typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint8_t *map;
    VkDeviceSize size, used, allocated;
} Chunk;
typedef struct {
    Chunk chunk[MAX_CHUNKS];
    unsigned chunks;
} Arena;

struct GpuModule {
    VkShaderModule module;
    uint32_t id;
};

struct GpuTexture {
    VkImage image;
    VkImageView view;
    Place place;
    bool nearest;               /* the device cannot filter the format */
};

typedef struct {
    uint32_t vertex, fragment;
    bool lines;
    VkPipeline pipeline;
    uint64_t used;
    uint32_t canvases;          /* open ones that draw with it, a bit each */
} Pipeline;
#define MAX_PIPELINES       512

#define MAX_DATA            (1u << 20)
#define SETS_PER_POOL       256
#define MAX_POOLS           256
struct Canvas {
    unsigned width, height;
    VkImage colour, depth;
    VkImageView colour_view, depth_view;
    Place colour_place, depth_place;
    VkCommandPool pool;
    VkCommandBuffer commands;
    Arena arena;
    struct { uint32_t chunk, offset, size; } *data;
    unsigned data_count, data_size;
    VkDescriptorPool sets[MAX_POOLS];
    unsigned pools, sets_left, pool_at;
    VkDescriptorSet pixel_set;
    unsigned bit;               /* its number among the open ones */
    float work;                 /* recorded since the last submission */
    double seconds;             /* all submissions of the scene */
    bool over;                  /* SCENE_SECONDS are used up */
    bool filled;                /* its first contents are an upload */
    Canvas *next;                       /* in the list of the unused ones */
};
#define KEPT_CANVASES       4

#define MAX_SAMPLERS        512
struct Vk {
    VkLog log;
    VkSettings settings;
    size_t memory_limit, memory_used;
    CanvasResult result;
    uint32_t *depths;           /* that are being uploaded, or NULL */
    size_t depth_count;
    void *library;
    PFN_vkGetInstanceProcAddr get;
    VkInstance instance;
    PFN_vkDestroyInstance destroy_instance;
    VkDebugUtilsMessengerEXT messenger;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    bool lost, wide_lines, thin_lines;  /* the last: it was said */
    float max_line;
    float most_work;            /* instructions in a submission */
    unsigned max_size;
    VkDeviceSize storage_align;
    VkFormat depth_format;
    VkPhysicalDeviceMemoryProperties memory;
    bool linear[HOST_FORMATS];          /* can be filtered */
#define X(name) PFN_vk##name name;
    FUNCTIONS(X)
#undef X
    Block block[MAX_BLOCKS];
    VkDescriptorSetLayout set_layout[3];
    VkPipelineLayout layout;
    VkPipelineCache cache;
    Pipeline pipeline[MAX_PIPELINES];
    unsigned pipelines;
    uint64_t draws;
    uint32_t modules, open;
    VkSampler sampler[MAX_SAMPLERS];
    VkCommandPool pool;
    VkCommandBuffer upload;
    bool uploading;
    Arena staging;
    Chunk readback, status;     /* status: where programs report */
    VkFence fence;
    Canvas *unused;
};

static void watch(Vk *vk, bool compiling)
{
    if (vk->settings.watch) {
        vk->settings.watch(vk->settings.opaque, compiling);
    }
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void __attribute__((format(printf, 3, 4)))
say(Vk *vk, SgxLogLevel level, const char *format, ...)
{
    char text[600];
    va_list args;

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (vk->log.log) {
        vk->log.log(vk->log.opaque, level, text);
    }
}

/* False: failed; says so. */
static bool check(Vk *vk, VkResult result, const char *what)
{
    if (result == VK_SUCCESS) {
        return true;
    }
    if (result == VK_ERROR_DEVICE_LOST || result == VK_TIMEOUT) {
        vk->lost = true;
    }
    if (result == VK_ERROR_OUT_OF_HOST_MEMORY ||
        result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        vk->result.no_memory = true;    /* something is left out */
    }
    say(vk, SGX_HOST, "Vulkan: %s: error %d%s", what, result,
        result == VK_ERROR_DEVICE_LOST ? ", the device is lost" :
        result == VK_TIMEOUT ? ", no answer in time" : "");
    return false;
}
#define CHECK(call)         check(vk, vk->call, #call)

/* ---- memory ---- */

static int memory_type(const Vk *vk, uint32_t allowed, uint32_t wanted)
{
    for (uint32_t i = 0; i < vk->memory.memoryTypeCount; i++) {
        if ((allowed >> i) & 1 &&
            (vk->memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return -1;
}

static void canvas_free(Vk *vk, Canvas *c);
static bool submit(Vk *vk, VkCommandBuffer commands);

/*
 * All memory of the device is asked for here. The limit is ours, not the
 * device's: others use it too. If it fails, and make_room() does something, it
 * is worth another try.
 */
static bool allocate(Vk *vk, VkDeviceSize size, unsigned type,
                     VkDeviceMemory *memory)
{
    VkMemoryAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = size, .memoryTypeIndex = type,
    };

    *memory = VK_NULL_HANDLE;
    while (vk->memory_used + size > vk->memory_limit && vk->unused) {
        Canvas *c = vk->unused;

        vk->unused = c->next;
        canvas_free(vk, c);
    }
    if (vk->memory_used + size > vk->memory_limit) {
        return false;
    }
    if (!CHECK(AllocateMemory(vk->device, &info, NULL, memory))) {
        *memory = VK_NULL_HANDLE;
        return false;
    }
    vk->memory_used += size;
    return true;
}

/* Uploads that wait for the next scene take memory twice. */
static bool make_room(Vk *vk)
{
    return vk->uploading && submit(vk, VK_NULL_HANDLE);
}

static void no_memory(Vk *vk, VkDeviceSize size)
{
    if (!vk->result.no_memory) {
        say(vk, SGX_HOST, "Vulkan: no memory for %llu more bytes, with %zu of "
            "%zu in use", (unsigned long long)size, vk->memory_used,
            vk->memory_limit);
    }
    vk->result.no_memory = true;
}

/* The first gap that fits. False: there is none. */
static bool block_take(Block *b, VkDeviceSize size, VkDeviceSize align,
                       VkDeviceSize *at)
{
    unsigned i;

    *at = 0;
    for (i = 0; i <= b->spans; i++) {
        VkDeviceSize end = i < b->spans ? b->span[i].at : b->size;

        if (*at + size <= end) {
            break;
        }
        if (i < b->spans) {
            *at = (end + b->span[i].size + align - 1) & ~(align - 1);
        }
    }
    if (i > b->spans) {
        return false;
    }
    if (b->spans == b->room) {
        unsigned room = b->room ? b->room * 2 : 16;
        Span *p = realloc(b->span, room * sizeof(*p));

        if (!p) {
            return false;
        }
        b->span = p;
        b->room = room;
    }
    memmove(&b->span[i + 1], &b->span[i], (b->spans - i) * sizeof(Span));
    b->span[i] = (Span) { *at, size };
    b->spans++;
    return true;
}

static void image_memory_free(Vk *vk, Place p)
{
    Block *b;

    if (p.block < 0) {
        return;
    }
    b = &vk->block[p.block];
    for (unsigned i = 0; i < b->spans; i++) {
        if (b->span[i].at == p.at) {
            b->spans--;
            memmove(&b->span[i], &b->span[i + 1],
                    (b->spans - i) * sizeof(Span));
            break;
        }
    }
    if (!b->spans) {
        vk->FreeMemory(vk->device, b->memory, NULL);
        vk->memory_used -= b->size;
        free(b->span);
        *b = (Block) { 0 };
    }
}

/* Give the image memory; block -1: failed. */
static Place image_memory(Vk *vk, VkImage image)
{
    VkMemoryRequirements need;
    Place p = { -1, 0 };
    int type, empty = -1;

    vk->GetImageMemoryRequirements(vk->device, image, &need);
    type = memory_type(vk, need.memoryTypeBits,
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type < 0) {
        type = memory_type(vk, need.memoryTypeBits, 0);
    }
    for (int i = 0; i < MAX_BLOCKS && type >= 0 && p.block < 0; i++) {
        Block *b = &vk->block[i];

        if (!b->memory) {
            empty = empty < 0 ? i : empty;
        } else if (b->type == (unsigned)type &&
                   block_take(b, need.size, need.alignment, &p.at)) {
            p.block = i;
        }
    }
    if (p.block < 0 && type >= 0 && empty >= 0) {
        Block *b = &vk->block[empty];
        VkDeviceSize size = need.size > BLOCK_SIZE / 4 ? need.size : BLOCK_SIZE;
        VkDeviceMemory memory;

        if (!allocate(vk, size, type, &memory) &&
            (!make_room(vk) || !allocate(vk, size, type, &memory))) {
            no_memory(vk, size);
            return p;
        }
        *b = (Block) { .memory = memory, .size = size, .type = type };
        if (!block_take(b, need.size, need.alignment, &p.at)) {
            vk->FreeMemory(vk->device, memory, NULL);
            vk->memory_used -= size;
            *b = (Block) { 0 };
            vk->result.no_memory = true;
            return p;
        }
        p.block = empty;
    }
    if (p.block < 0) {
        say(vk, SGX_HOST, "Vulkan: no memory for an image");
        vk->result.no_memory = true;
    } else if (!CHECK(BindImageMemory(vk->device, image,
                                      vk->block[p.block].memory, p.at))) {
        image_memory_free(vk, p);
        p.block = -1;
    }
    return p;
}

static void chunk_free(Vk *vk, Chunk *c)
{
    vk->DestroyBuffer(vk->device, c->buffer, NULL);
    if (c->memory) {
        vk->FreeMemory(vk->device, c->memory, NULL);    /* and its mapping */
        vk->memory_used -= c->allocated;
    }
    *c = (Chunk) { 0 };
}

static bool chunk_new(Vk *vk, Chunk *c, VkDeviceSize size,
                      VkBufferUsageFlags usage, uint32_t properties)
{
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size, .usage = usage,
    };
    VkMemoryRequirements need;
    void *map;
    int type;

    *c = (Chunk) { .size = size };
    if (!CHECK(CreateBuffer(vk->device, &info, NULL, &c->buffer))) {
        c->buffer = VK_NULL_HANDLE;
        return false;
    }
    vk->GetBufferMemoryRequirements(vk->device, c->buffer, &need);
    type = memory_type(vk, need.memoryTypeBits, properties);
    if (type < 0) {
        type = memory_type(vk, need.memoryTypeBits,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (!allocate(vk, need.size, type, &c->memory)) {
        chunk_free(vk, c);
        return false;
    }
    c->allocated = need.size;
    if (!CHECK(BindBufferMemory(vk->device, c->buffer, c->memory, 0)) ||
        !CHECK(MapMemory(vk->device, c->memory, 0, VK_WHOLE_SIZE, 0, &map))) {
        chunk_free(vk, c);
        return false;
    }
    c->map = map;
    return true;
}

/* The number of the chunk that has "size" bytes at *offset, or -1. */
static bool arena_grow(Vk *vk, Arena *a, VkDeviceSize size)
{
    return a->chunks < MAX_CHUNKS &&
           chunk_new(vk, &a->chunk[a->chunks],
                     size > CHUNK_SIZE ? size : CHUNK_SIZE,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

static int arena_take(Vk *vk, Arena *a, VkDeviceSize size, VkDeviceSize align,
                      VkDeviceSize *offset)
{
    for (unsigned i = 0; i < a->chunks; i++) {
        Chunk *c = &a->chunk[i];

        *offset = (c->used + align - 1) & ~(align - 1);
        if (*offset + size <= c->size) {
            c->used = *offset + size;
            return i;
        }
    }
    /* making room can take chunks away, so "chunks" is looked at again */
    for (bool again = true; !arena_grow(vk, a, size); again = false) {
        if (!again || !make_room(vk)) {
            no_memory(vk, size);
            return -1;
        }
    }
    a->chunk[a->chunks].used = size;
    *offset = 0;
    return a->chunks++;
}

/* Keep one chunk of the usual size for the next time, unless "all". */
static void arena_reset(Vk *vk, Arena *a, bool all)
{
    unsigned keep = !all && a->chunks && a->chunk[0].size == CHUNK_SIZE;

    for (unsigned i = keep; i < a->chunks; i++) {
        chunk_free(vk, &a->chunk[i]);
    }
    a->chunks = keep;
    a->chunk[0].used = 0;
}

/* ---- setting up ---- */

static VKAPI_ATTR VkBool32 VKAPI_CALL
validation_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                   VkDebugUtilsMessageTypeFlagsEXT type,
                   const VkDebugUtilsMessengerCallbackDataEXT *data,
                   void *opaque)
{
    (void)severity;
    (void)type;
    say(opaque, SGX_HOST, "validation: %s", data->pMessage);
    return VK_FALSE;
}

#define INSTANCE(name) PFN_vk##name name = \
        (PFN_vk##name)vk->get(vk->instance, "vk" #name)

static bool make_instance(Vk *vk, bool validation)
{
    static const char *const layer = "VK_LAYER_KHRONOS_validation";
    static const char *const debug = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    INSTANCE(EnumerateInstanceVersion);
    INSTANCE(CreateInstance);
    INSTANCE(EnumerateInstanceLayerProperties);
    VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vp4r", .apiVersion = VK_API_VERSION_1_3,
    };
    VkDebugUtilsMessengerCreateInfoEXT messages = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
        .pfnUserCallback = validation_message, .pUserData = vk,
    };
    VkValidationFeatureEnableEXT sync =
        VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT features = {
        .sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        .pNext = &messages, .enabledValidationFeatureCount = 1,
        .pEnabledValidationFeatures = &sync,
    };
    VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
    };
    uint32_t api = 0;
    bool found = false;
    VkResult result;

    if (!EnumerateInstanceVersion || !CreateInstance ||
        EnumerateInstanceVersion(&api) != VK_SUCCESS ||
        api < VK_API_VERSION_1_3) {
        say(vk, SGX_HOST, "Vulkan 1.3 is needed");
        return false;
    }
    if (validation) {
        VkLayerProperties list[64];
        uint32_t count = 64;

        EnumerateInstanceLayerProperties(&count, list);
        for (uint32_t i = 0; i < count; i++) {
            found |= !strcmp(list[i].layerName, layer);
        }
        if (found) {
            info.pNext = &features;
            info.enabledLayerCount = info.enabledExtensionCount = 1;
            info.ppEnabledLayerNames = &layer;
            info.ppEnabledExtensionNames = &debug;
        } else {
            say(vk, SGX_HOST, "the Vulkan validation layer is not installed");
        }
    }
    result = CreateInstance(&info, NULL, &vk->instance);
    if (!check(vk, result, "vkCreateInstance")) {
        vk->instance = VK_NULL_HANDLE;
        return false;
    }
    vk->destroy_instance = (PFN_vkDestroyInstance)
        vk->get(vk->instance, "vkDestroyInstance");
    if (found) {
        INSTANCE(CreateDebugUtilsMessengerEXT);

        CreateDebugUtilsMessengerEXT(vk->instance, &messages, NULL,
                                     &vk->messenger);
    }
    return true;
}

typedef struct {
    VkPhysicalDeviceFeatures2 core;
    VkPhysicalDeviceVulkan12Features v12;
    VkPhysicalDeviceVulkan13Features v13;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock;
} Features;

static void link_features(Features *f)
{
    memset(f, 0, sizeof(*f));
    f->core.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f->core.pNext = &f->v12;
    f->v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f->v12.pNext = &f->v13;
    f->v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    f->v13.pNext = &f->interlock;
    f->interlock.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT;
}

/* What is missing for us in a device, or NULL */
static const char *device_lacks(Vk *vk, VkPhysicalDevice device,
                                const VkPhysicalDeviceProperties *p,
                                Features *have)
{
    INSTANCE(EnumerateDeviceExtensionProperties);
    INSTANCE(GetPhysicalDeviceFeatures2);
    VkExtensionProperties *list;
    uint32_t count = 0;
    bool interlock = false;

    if (p->apiVersion < VK_API_VERSION_1_3) {
        return "Vulkan 1.3";
    }
    EnumerateDeviceExtensionProperties(device, NULL, &count, NULL);
    list = calloc(count ? count : 1, sizeof(*list));
    if (list) {
        EnumerateDeviceExtensionProperties(device, NULL, &count, list);
        for (uint32_t i = 0; i < count; i++) {
            interlock |= !strcmp(list[i].extensionName,
                                 VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
        }
        free(list);
    }
    if (!interlock) {
        return VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    }
    link_features(have);
    GetPhysicalDeviceFeatures2(device, &have->core);
    if (!have->interlock.fragmentShaderPixelInterlock) {
        return "fragmentShaderPixelInterlock";
    }
    if (!have->core.features.fragmentStoresAndAtomics) {
        return "fragmentStoresAndAtomics";
    }
    if (!have->core.features.vertexPipelineStoresAndAtomics) {
        return "vertexPipelineStoresAndAtomics";
    }
    if (!have->v12.descriptorBindingPartiallyBound) {
        return "descriptorBindingPartiallyBound";
    }
    if (!have->v13.dynamicRendering || !have->v13.synchronization2) {
        return "dynamicRendering and synchronization2";
    }
    return NULL;
}

static int queue_family(Vk *vk, VkPhysicalDevice device)
{
    INSTANCE(GetPhysicalDeviceQueueFamilyProperties);
    VkQueueFamilyProperties family[32];
    uint32_t count = 32;

    GetPhysicalDeviceQueueFamilyProperties(device, &count, family);
    for (uint32_t i = 0; i < count; i++) {
        if (family[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            return i;
        }
    }
    return -1;
}

static bool choose_device(Vk *vk, SgxDevice wanted, Features *have)
{
    INSTANCE(EnumeratePhysicalDevices);
    INSTANCE(GetPhysicalDeviceProperties);
    VkPhysicalDevice list[16];
    uint32_t count = 16;
    int best = 0;
    VkResult result = EnumeratePhysicalDevices(vk->instance, &count, list);

    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        count = 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;
        Features features;
        const char *lack;
        bool cpu;
        int rank;

        GetPhysicalDeviceProperties(list[i], &p);
        cpu = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        if (wanted == (cpu ? SGX_DEVICE_GPU : SGX_DEVICE_CPU)) {
            continue;
        }
        lack = device_lacks(vk, list[i], &p, &features);
        if (!lack && queue_family(vk, list[i]) < 0) {
            lack = "a graphics queue";
        }
        if (lack) {
            say(vk, SGX_INFO, "Vulkan device \"%s\" is not used: it lacks %s",
                p.deviceName, lack);
            continue;
        }
        rank = cpu ? 1 :
               p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : 2;
        if (rank > best) {
            best = rank;
            vk->physical = list[i];
            vk->family = queue_family(vk, list[i]);
            *have = features;
            vk->storage_align = p.limits.minStorageBufferOffsetAlignment;
            vk->max_line = p.limits.lineWidthRange[1];
            vk->max_size = p.limits.maxImageDimension2D;
            vk->most_work = cpu ? CPU_MOST_WORK : GPU_MOST_WORK;
            memcpy(vk->name, p.deviceName, sizeof(vk->name));
        }
    }
    if (!best) {
        say(vk, SGX_HOST, "no usable Vulkan device (%u seen)", count);
        return false;
    }
    if (best == 1 && wanted == SGX_DEVICE_AUTO) {
        say(vk, SGX_INFO, "NOTICE: no usable GPU, drawing on the CPU with "
            "\"%s\", which is slow", vk->name);
    } else {
        say(vk, SGX_INFO, "drawing with \"%s\"", vk->name);
    }
    return true;
}

static const VkFormat host_format[HOST_FORMATS] = {
    [HOST_R8] = VK_FORMAT_R8_UNORM, [HOST_R8S] = VK_FORMAT_R8_SNORM,
    [HOST_RG8] = VK_FORMAT_R8G8_UNORM, [HOST_RG8S] = VK_FORMAT_R8G8_SNORM,
    [HOST_RGBA8] = VK_FORMAT_R8G8B8A8_UNORM,
    [HOST_RGBA8S] = VK_FORMAT_R8G8B8A8_SNORM,
    [HOST_R16] = VK_FORMAT_R16_UNORM, [HOST_R16S] = VK_FORMAT_R16_SNORM,
    [HOST_R16F] = VK_FORMAT_R16_SFLOAT, [HOST_RG16] = VK_FORMAT_R16G16_UNORM,
    [HOST_RG16S] = VK_FORMAT_R16G16_SNORM,
    [HOST_RG16F] = VK_FORMAT_R16G16_SFLOAT,
    [HOST_RGBA16] = VK_FORMAT_R16G16B16A16_UNORM,
    [HOST_RGBA16S] = VK_FORMAT_R16G16B16A16_SNORM,
    [HOST_RGBA16F] = VK_FORMAT_R16G16B16A16_SFLOAT,
    [HOST_R32F] = VK_FORMAT_R32_SFLOAT, [HOST_RG32F] = VK_FORMAT_R32G32_SFLOAT,
    [HOST_RGB10A2] = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
    [HOST_RGB9E5] = VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
    [HOST_RG11B10F] = VK_FORMAT_B10G11R11_UFLOAT_PACK32,
};

static bool make_device(Vk *vk, const Features *have)
{
    static const char *const extension =
        VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    INSTANCE(CreateDevice);
    INSTANCE(GetDeviceProcAddr);
    INSTANCE(GetPhysicalDeviceMemoryProperties);
    INSTANCE(GetPhysicalDeviceFormatProperties);
    float priority = 1;
    VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->family, .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    Features want;
    VkDeviceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &want.core,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension,
    };
    VkFormatProperties format;
    VkResult result;

    link_features(&want);
    want.core.features.fragmentStoresAndAtomics = VK_TRUE;
    want.core.features.vertexPipelineStoresAndAtomics = VK_TRUE;
    /* what the guest's indices reach stays inside of what they are given */
    want.core.features.robustBufferAccess = VK_TRUE;
    want.core.features.wideLines = have->core.features.wideLines;
    /* the translator may use these */
    want.core.features.shaderInt16 = have->core.features.shaderInt16;
    want.core.features.shaderInt64 = have->core.features.shaderInt64;
    want.v13.shaderDemoteToHelperInvocation =
        have->v13.shaderDemoteToHelperInvocation;
    want.v12.descriptorBindingPartiallyBound = VK_TRUE;
    want.v13.dynamicRendering = VK_TRUE;
    want.v13.synchronization2 = VK_TRUE;
    want.interlock.fragmentShaderPixelInterlock = VK_TRUE;
    vk->wide_lines = have->core.features.wideLines;
    result = CreateDevice(vk->physical, &info, NULL, &vk->device);
    if (!check(vk, result, "vkCreateDevice")) {
        vk->device = VK_NULL_HANDLE;
        return false;
    }
#define X(name) \
    vk->name = (PFN_vk##name)GetDeviceProcAddr(vk->device, "vk" #name);
    FUNCTIONS(X)
#undef X
    vk->GetDeviceQueue(vk->device, vk->family, 0, &vk->queue);
    GetPhysicalDeviceMemoryProperties(vk->physical, &vk->memory);
    for (int i = 0; i < HOST_FORMATS; i++) {
        GetPhysicalDeviceFormatProperties(vk->physical, host_format[i],
                                          &format);
        vk->linear[i] = format.optimalTilingFeatures &
                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    }
    vk->depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    GetPhysicalDeviceFormatProperties(vk->physical, vk->depth_format, &format);
    if (!(format.optimalTilingFeatures &
          VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        vk->depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
        say(vk, SGX_HOST, "Vulkan: depth has only 24 bits on this device");
    }
    return true;
}

static bool make_layouts(Vk *vk)
{
    VkDescriptorSetLayoutBinding registers[4] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT,
          NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT,
          NULL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
          NULL },
        { USSE_BINDING_STATUS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
          VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutBinding textures[USSE_MAX_TEXTURES];
    VkDescriptorBindingFlags partial[USSE_MAX_TEXTURES];
    VkDescriptorSetLayoutBindingFlagsCreateInfo flags = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = USSE_MAX_TEXTURES, .pBindingFlags = partial,
    };
    VkDescriptorSetLayoutBinding pixel = {
        0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
        NULL
    };
    VkDescriptorSetLayoutCreateInfo info[3] = {
        [USSE_SET_REGISTERS] = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 4, .pBindings = registers },
        [USSE_SET_TEXTURES] = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = &flags, .bindingCount = USSE_MAX_TEXTURES,
            .pBindings = textures },
        [USSE_SET_PIXEL] = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 1, .pBindings = &pixel },
    };
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 3, .pSetLayouts = vk->set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };

    for (int i = 0; i < USSE_MAX_TEXTURES; i++) {
        textures[i] = (VkDescriptorSetLayoutBinding) {
            i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL
        };
        partial[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    }
    for (int i = 0; i < 3; i++) {
        if (!CHECK(CreateDescriptorSetLayout(vk->device, &info[i], NULL,
                                             &vk->set_layout[i]))) {
            return false;
        }
    }
    return CHECK(CreatePipelineLayout(vk->device, &layout, NULL, &vk->layout));
}

/* The driver checks what it is given: data of another device is ignored. */
static bool make_cache(Vk *vk, const void *data, size_t size)
{
    VkPipelineCacheCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = data ? size : 0, .pInitialData = data,
    };

    return CHECK(CreatePipelineCache(vk->device, &info, NULL, &vk->cache));
}

void *vk_cache(Vk *vk, size_t *size)
{
    void *data = NULL;

    *size = 0;
    if (!vk->lost &&
        CHECK(GetPipelineCacheData(vk->device, vk->cache, size, NULL)) &&
        *size && (data = malloc(*size)) &&
        !CHECK(GetPipelineCacheData(vk->device, vk->cache, size, data))) {
        free(data);
        data = NULL;
    }
    return data;
}

static bool make_pool(Vk *vk, VkCommandPool *pool, VkCommandBuffer *commands)
{
    VkCommandPoolCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = vk->family,
    };
    VkCommandBufferAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };

    if (!CHECK(CreateCommandPool(vk->device, &info, NULL, pool))) {
        *pool = VK_NULL_HANDLE;
        return false;
    }
    allocate.commandPool = *pool;
    return CHECK(AllocateCommandBuffers(vk->device, &allocate, commands));
}

Vk *vk_new(const VkSettings *settings, const VkLog *log)
{
    Vk *vk = calloc(1, sizeof(*vk));
    VkFenceCreateInfo fence = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    Features have = { 0 };

    if (!vk) {
        return NULL;
    }
    vk->log = *log;
    vk->memory_limit = settings->memory;
    vk->settings = *settings;
    vk->library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (vk->library) {
        vk->get = (PFN_vkGetInstanceProcAddr)dlsym(vk->library,
                                                   "vkGetInstanceProcAddr");
    }
    if (!vk->get) {
        say(vk, SGX_HOST, "libvulkan.so.1 cannot be loaded");
    } else if (make_instance(vk, settings->validation) &&
               choose_device(vk, settings->device, &have) && make_device(vk, &have) &&
               make_layouts(vk) && make_cache(vk, settings->cache, settings->cache_size) &&
               make_pool(vk, &vk->pool, &vk->upload) &&
               CHECK(CreateFence(vk->device, &fence, NULL, &vk->fence)) &&
               chunk_new(vk, &vk->status, 256,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        memset(vk->status.map, 0, 256);
        return vk;
    }
    vk_free(vk);
    return NULL;
}

void vk_free(Vk *vk)
{
    if (!vk) {
        return;
    }
    if (vk->device) {
        vk->DeviceWaitIdle(vk->device);
        while (vk->unused) {
            Canvas *c = vk->unused;

            vk->unused = c->next;
            canvas_free(vk, c);
        }
        for (int i = 0; i < MAX_SAMPLERS; i++) {
            vk->DestroySampler(vk->device, vk->sampler[i], NULL);
        }
        for (unsigned i = 0; i < vk->pipelines; i++) {
            vk->DestroyPipeline(vk->device, vk->pipeline[i].pipeline, NULL);
        }
        arena_reset(vk, &vk->staging, true);
        chunk_free(vk, &vk->readback);
        chunk_free(vk, &vk->status);
        vk->DestroyFence(vk->device, vk->fence, NULL);
        vk->DestroyCommandPool(vk->device, vk->pool, NULL);
        vk->DestroyPipelineCache(vk->device, vk->cache, NULL);
        vk->DestroyPipelineLayout(vk->device, vk->layout, NULL);
        for (int i = 0; i < 3; i++) {
            vk->DestroyDescriptorSetLayout(vk->device, vk->set_layout[i],
                                           NULL);
        }
        for (int i = 0; i < MAX_BLOCKS; i++) {
            vk->FreeMemory(vk->device, vk->block[i].memory, NULL);
            free(vk->block[i].span);
        }
        vk->DestroyDevice(vk->device, NULL);
    }
    if (vk->messenger) {
        INSTANCE(DestroyDebugUtilsMessengerEXT);

        DestroyDebugUtilsMessengerEXT(vk->instance, vk->messenger, NULL);
    }
    if (vk->instance) {
        vk->destroy_instance(vk->instance, NULL);
    }
    if (vk->library) {
        dlclose(vk->library);
    }
    free(vk);
}

const char *vk_name(const Vk *vk)
{
    return vk->name;
}

bool vk_lost(const Vk *vk)
{
    return vk->lost;
}

unsigned vk_pipelines(const Vk *vk)
{
    return vk->pipelines;
}

/* ---- shaders ---- */

GpuModule *vk_module(Vk *vk, const uint32_t *words, size_t count)
{
    VkShaderModuleCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = words ? count * 4 : sizeof(quad_vert),
        .pCode = words ? words : quad_vert,
    };
    GpuModule *m = calloc(1, sizeof(*m));

    if (m && !CHECK(CreateShaderModule(vk->device, &info, NULL,
                                       &m->module))) {
        free(m);
        return NULL;
    }
    if (m) {
        m->id = ++vk->modules;
    }
    return m;
}

static void pipeline_free(Vk *vk, unsigned i)
{
    vk->DestroyPipeline(vk->device, vk->pipeline[i].pipeline, NULL);
    vk->pipeline[i] = vk->pipeline[--vk->pipelines];
}

void vk_module_free(Vk *vk, GpuModule *m)
{
    if (m) {
        for (unsigned i = vk->pipelines; i-- > 0;) {
            if (vk->pipeline[i].vertex == m->id ||
                vk->pipeline[i].fragment == m->id) {
                pipeline_free(vk, i);
            }
        }
        vk->DestroyShaderModule(vk->device, m->module, NULL);
        free(m);
    }
}

static VkPipeline find_pipeline(Vk *vk, const Canvas *c, const DrawCall *d)
{
    static const VkDynamicState dynamic[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };
    uint32_t fragment = d->fragment ? d->fragment->id : 0;
    VkPipelineShaderStageCreateInfo stage[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = d->vertex->module, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = d->fragment ? d->fragment->module : VK_NULL_HANDLE,
          .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = d->lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST :
                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1,
    };
    VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    };
    VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    };
    VkPipelineDynamicStateCreateInfo dynamics = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = sizeof(dynamic) / sizeof(dynamic[0]),
        .pDynamicStates = dynamic,
    };
    VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .depthAttachmentFormat = vk->depth_format,
        .stencilAttachmentFormat = vk->depth_format,
    };
    VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering, .stageCount = d->fragment ? 2 : 1,
        .pStages = stage, .pVertexInputState = &input,
        .pInputAssemblyState = &assembly, .pViewportState = &viewport,
        .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pDepthStencilState = &depth, .pColorBlendState = &blend,
        .pDynamicState = &dynamics, .layout = vk->layout,
    };
    Pipeline *p;

    for (unsigned i = 0; i < vk->pipelines; i++) {
        p = &vk->pipeline[i];
        if (p->vertex == d->vertex->id && p->fragment == fragment &&
            p->lines == d->lines) {
            p->used = ++vk->draws;
            p->canvases |= 1u << c->bit;
            return p->pipeline;
        }
    }
    if (vk->pipelines == MAX_PIPELINES) {
        unsigned oldest = MAX_PIPELINES;

        for (unsigned i = 0; i < vk->pipelines; i++) {
            if (!vk->pipeline[i].canvases && (oldest == MAX_PIPELINES ||
                vk->pipeline[i].used < vk->pipeline[oldest].used)) {
                oldest = i;
            }
        }
        if (oldest == MAX_PIPELINES) {
            say(vk, SGX_HOST, "Vulkan: more than %d pipelines in use",
                MAX_PIPELINES);
            return VK_NULL_HANDLE;
        }
        pipeline_free(vk, oldest);
    }
    p = &vk->pipeline[vk->pipelines++];
    *p = (Pipeline) { d->vertex->id, fragment, d->lines, VK_NULL_HANDLE,
                      ++vk->draws, 1u << c->bit };
    watch(vk, true);
    if (!CHECK(CreateGraphicsPipelines(vk->device, vk->cache, 1, &info, NULL,
                                       &p->pipeline))) {
        p->pipeline = VK_NULL_HANDLE;   /* remembered: not tried again */
    }
    watch(vk, false);
    return p->pipeline;
}

/* ---- images ---- */

static bool make_image(Vk *vk, VkFormat format, unsigned width, unsigned height,
                       unsigned levels, unsigned faces,
                       VkImageUsageFlags usage,
                       VkImageAspectFlags aspect,
                       const VkComponentMapping *order, VkImage *image,
                       VkImageView *view, Place *place)
{
    VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = { width, height, 1 }, .mipLevels = levels, .arrayLayers = faces,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .flags = faces == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
    };
    VkImageViewCreateInfo look = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .format = format,
        .viewType = faces == 6 ? VK_IMAGE_VIEW_TYPE_CUBE :
                                 VK_IMAGE_VIEW_TYPE_2D,
        .subresourceRange = { aspect, 0, levels, 0, faces },
    };

    *view = VK_NULL_HANDLE;
    *place = (Place) { -1, 0 };
    if (order) {
        look.components = *order;
    }
    if (width > vk->max_size || height > vk->max_size) {
        say(vk, SGX_HOST, "Vulkan: an image of %ux%u is too big", width,
            height);
        *image = VK_NULL_HANDLE;
        return false;
    }
    if (!CHECK(CreateImage(vk->device, &info, NULL, image))) {
        *image = VK_NULL_HANDLE;
        return false;
    }
    *place = image_memory(vk, *image);
    look.image = *image;
    if (place->block < 0 ||
        !CHECK(CreateImageView(vk->device, &look, NULL, view))) {
        vk->DestroyImage(vk->device, *image, NULL);
        image_memory_free(vk, *place);
        *image = VK_NULL_HANDLE;
        *view = VK_NULL_HANDLE;
        *place = (Place) { -1, 0 };
        return false;
    }
    return true;
}

typedef struct {
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
    VkImageLayout layout;
} Use;

static const Use unused = { 0, 0, VK_IMAGE_LAYOUT_UNDEFINED };
static const Use copied_to = {
    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
};
static const Use cleared = {
    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
};
static const Use copied_from = {
    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
    VK_IMAGE_LAYOUT_GENERAL
};
static const Use sampled = {
    VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
};
static const Use pixels = {
    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
    VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
    VK_IMAGE_LAYOUT_GENERAL
};
static const Use depth_test = {
    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
    VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
};

static void barrier(Vk *vk, VkCommandBuffer commands, VkImage image,
                    VkImageAspectFlags aspect, const Use *before,
                    const Use *after)
{
    VkImageMemoryBarrier2 change = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = before->stage, .srcAccessMask = before->access,
        .dstStageMask = after->stage, .dstAccessMask = after->access,
        .oldLayout = before->layout, .newLayout = after->layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0,
                              VK_REMAINING_ARRAY_LAYERS },
    };
    VkDependencyInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &change,
    };

    vk->CmdPipelineBarrier2(commands, &info);
}

static bool begin(Vk *vk, VkCommandPool pool, VkCommandBuffer commands)
{
    VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    return CHECK(ResetCommandPool(vk->device, pool, 0)) &&
           CHECK(BeginCommandBuffer(commands, &info));
}

/* Depths are floats outside, but 24 bits in the image of some devices. */
static void convert_depths(const Vk *vk, uint32_t *depth, size_t count,
                           bool to_float)
{
    if (vk->depth_format != VK_FORMAT_D24_UNORM_S8_UINT) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        float f;

        if (to_float) {
            f = (depth[i] & 0xffffff) / 16777215.0f;
            memcpy(&depth[i], &f, 4);
        } else {
            memcpy(&f, &depth[i], 4);
            depth[i] = f >= 0 && f <= 1 ? lrint(f * 16777215.0) : 0xffffff;
        }
    }
}

/* The uploads so far, then "commands" (or nothing); waits for them. */
static bool submit(Vk *vk, VkCommandBuffer commands)
{
    VkCommandBuffer list[2];
    VkSubmitInfo info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pCommandBuffers = list,
    };
    double start = now(), took;
    bool ok;

    if (vk->uploading) {
        vk->uploading = false;
        if (vk->depths) {       /* written by now */
            convert_depths(vk, vk->depths, vk->depth_count, false);
            vk->depths = NULL;
        }
        if (!CHECK(EndCommandBuffer(vk->upload))) {
            vk->lost = true;    /* the images' contents would be missing */
            return false;
        }
        list[info.commandBufferCount++] = vk->upload;
    }
    if (commands) {
        list[info.commandBufferCount++] = commands;
    }
    if (!info.commandBufferCount) {
        return true;
    }
    ok = !vk->lost && CHECK(QueueSubmit(vk->queue, 1, &info, vk->fence)) &&
         CHECK(WaitForFences(vk->device, 1, &vk->fence, VK_TRUE,
                             TIMEOUT_NS)) &&
         CHECK(ResetFences(vk->device, 1, &vk->fence));
    if (!ok) {
        vk->lost = true;        /* what is still being used is not known */
        return false;
    }
    took = now() - start;
    if (took > vk->result.longest) {
        vk->result.longest = took;
    }
    arena_reset(vk, &vk->staging, false);
    if (*(volatile uint32_t *)vk->status.map) {
        *(volatile uint32_t *)vk->status.map = 0;
        vk->result.turns = true;
    }
    watch(vk, false);
    return true;
}

GpuTexture *vk_texture(Vk *vk, const TexturePlan *plan, uint8_t **texels)
{
    static const VkComponentSwizzle order[] = {
        [CH_0] = VK_COMPONENT_SWIZZLE_ZERO, [CH_1] = VK_COMPONENT_SWIZZLE_ONE,
        [CH_C0] = VK_COMPONENT_SWIZZLE_R, [CH_C1] = VK_COMPONENT_SWIZZLE_G,
        [CH_C2] = VK_COMPONENT_SWIZZLE_B, [CH_C3] = VK_COMPONENT_SWIZZLE_A,
    };
    VkComponentMapping map = {
        order[plan->channel[0]], order[plan->channel[1]],
        order[plan->channel[2]], order[plan->channel[3]],
    };
    VkBufferImageCopy copy[TEXTURE_MAX_LEVELS * 6];
    unsigned copies = 0;
    GpuTexture *t;
    VkDeviceSize offset;
    int chunk;

    if (vk->lost || !(t = calloc(1, sizeof(*t)))) {
        return NULL;
    }
    if (!make_image(vk, host_format[plan->format], plan->level[0].width,
                    plan->level[0].height, plan->levels, plan->faces,
                    VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                    &map, &t->image, &t->view, &t->place)) {
        free(t);
        return NULL;
    }
    t->nearest = !vk->linear[plan->format];
    chunk = arena_take(vk, &vk->staging, plan->host_size, 16, &offset);
    if (chunk < 0 || (!vk->uploading &&
                      !(vk->uploading = begin(vk, vk->pool, vk->upload)))) {
        vk_texture_free(vk, t);
        return NULL;
    }
    for (unsigned n = 0; n < plan->faces; n++) {
        for (unsigned l = 0; l < plan->levels; l++) {
            copy[copies++] = (VkBufferImageCopy) {
                .bufferOffset = offset + plan->level[l].host +
                                n * (plan->host_size / plan->faces),
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, n, 1 },
                .imageExtent = { plan->level[l].width, plan->level[l].height,
                                 1 },
            };
        }
    }
    barrier(vk, vk->upload, t->image, VK_IMAGE_ASPECT_COLOR_BIT, &unused,
            &copied_to);
    vk->CmdCopyBufferToImage(vk->upload, vk->staging.chunk[chunk].buffer,
                             t->image, copied_to.layout, copies, copy);
    barrier(vk, vk->upload, t->image, VK_IMAGE_ASPECT_COLOR_BIT, &copied_to,
            &sampled);
    *texels = vk->staging.chunk[chunk].map + offset;
    return t;
}

void vk_texture_free(Vk *vk, GpuTexture *t)
{
    if (t) {
        submit(vk, VK_NULL_HANDLE);     /* its upload, if that waits */
        vk->DestroyImageView(vk->device, t->view, NULL);
        vk->DestroyImage(vk->device, t->image, NULL);
        image_memory_free(vk, t->place);
        free(t);
    }
}

/* GXM's numbers; those with a border colour are treated as clamping */
static const VkSamplerAddressMode wrap_mode[8] = {
    VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
    VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
};

static VkSampler find_sampler(Vk *vk, SamplerKey k, bool nearest)
{
    unsigned at;

    if (nearest) {
        k.min_linear = k.mag_linear = k.mip_linear = false;
    }
    at = (k.wrap_s & 7) | (k.wrap_t & 7) << 3 | k.min_linear << 6 |
         k.mag_linear << 7 | k.mip_linear << 8;
    if (!vk->sampler[at]) {
        VkSamplerCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = k.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .minFilter = k.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .mipmapMode = k.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR :
                                         VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = wrap_mode[k.wrap_s & 7],
            .addressModeV = wrap_mode[k.wrap_t & 7],
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .maxLod = VK_LOD_CLAMP_NONE,
        };

        if (!CHECK(CreateSampler(vk->device, &info, NULL,
                                 &vk->sampler[at]))) {
            vk->sampler[at] = VK_NULL_HANDLE;
        }
    }
    return vk->sampler[at];
}

/* ---- scenes ---- */

#define DEPTH_ASPECTS       (VK_IMAGE_ASPECT_DEPTH_BIT | \
                             VK_IMAGE_ASPECT_STENCIL_BIT)

static void canvas_free(Vk *vk, Canvas *c)
{
    arena_reset(vk, &c->arena, true);
    for (unsigned i = 0; i < c->pools; i++) {
        vk->DestroyDescriptorPool(vk->device, c->sets[i], NULL);
    }
    vk->DestroyCommandPool(vk->device, c->pool, NULL);
    vk->DestroyImageView(vk->device, c->colour_view, NULL);
    vk->DestroyImageView(vk->device, c->depth_view, NULL);
    vk->DestroyImage(vk->device, c->colour, NULL);
    vk->DestroyImage(vk->device, c->depth, NULL);
    image_memory_free(vk, c->colour_place);
    image_memory_free(vk, c->depth_place);
    free(c->data);
    free(c);
}

static VkDescriptorSet descriptor_set(Vk *vk, Canvas *c, int layout)
{
    static const VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS_PER_POOL * 4 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          SETS_PER_POOL * USSE_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SETS_PER_POOL },
    };
    VkDescriptorPoolCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = SETS_PER_POOL, .poolSizeCount = 3, .pPoolSizes = sizes,
    };
    VkDescriptorSetAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 1, .pSetLayouts = &vk->set_layout[layout],
    };
    VkDescriptorSet set;

    if (!c->sets_left) {
        if (c->pool_at == c->pools) {
            if (c->pools == MAX_POOLS) {
                say(vk, SGX_HOST, "Vulkan: more than %u draws in a scene",
                    MAX_POOLS * SETS_PER_POOL / 2);
                return VK_NULL_HANDLE;
            }
            if (!CHECK(CreateDescriptorPool(vk->device, &info, NULL,
                                            &c->sets[c->pools]))) {
                return VK_NULL_HANDLE;
            }
            c->pools++;
        } else if (!CHECK(ResetDescriptorPool(vk->device,
                                              c->sets[c->pool_at], 0))) {
            return VK_NULL_HANDLE;
        }
        c->pool_at++;
        c->sets_left = SETS_PER_POOL;
    }
    allocate.descriptorPool = c->sets[c->pool_at - 1];
    c->sets_left--;
    return CHECK(AllocateDescriptorSets(vk->device, &allocate, &set)) ?
           set : VK_NULL_HANDLE;
}

static Canvas *canvas_new(Vk *vk, unsigned width, unsigned height)
{
    Canvas *c = calloc(1, sizeof(*c));

    if (!c) {
        return NULL;
    }
    c->width = width;
    c->height = height;
    c->colour_place.block = c->depth_place.block = -1;
    if (make_image(vk, VK_FORMAT_R32_UINT, width, height, 1, 1,
                   VK_IMAGE_USAGE_STORAGE_BIT |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                   NULL, &c->colour, &c->colour_view, &c->colour_place) &&
        make_image(vk, vk->depth_format, width, height, 1, 1,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT, DEPTH_ASPECTS, NULL,
                   &c->depth, &c->depth_view, &c->depth_place) &&
        make_pool(vk, &c->pool, &c->commands)) {
        return c;
    }
    canvas_free(vk, c);
    return NULL;
}

/* None of its commands are being executed. */
void vk_canvas_drop(Vk *vk, Canvas *c)
{
    unsigned kept = 0;

    if (!c) {
        return;
    }
    if (c->filled) {
        submit(vk, VK_NULL_HANDLE);     /* unless that is over already */
    }
    vk->open &= ~(1u << c->bit);
    for (unsigned i = 0; i < vk->pipelines; i++) {
        vk->pipeline[i].canvases &= ~(1u << c->bit);
    }
    c->next = vk->unused;
    vk->unused = c;
    /* few sizes are in use at a time: the one unused for longest goes */
    for (Canvas **link = &vk->unused; *link; link = &(*link)->next) {
        if (++kept > KEPT_CANVASES) {
            Canvas *old = *link;

            *link = NULL;
            canvas_free(vk, old);
            break;
        }
    }
}

/* The three parts of a canvas in a buffer */
static void canvas_parts(const Canvas *c, VkDeviceSize at,
                         VkBufferImageCopy part[3])
{
    static const VkImageAspectFlags aspect[3] = {
        VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
        VK_IMAGE_ASPECT_STENCIL_BIT
    };

    for (int i = 0; i < 3; i++) {
        part[i] = (VkBufferImageCopy) {
            .bufferOffset = at + (VkDeviceSize)c->width * c->height * 4 * i,
            .imageSubresource = { aspect[i], 0, 0, 1 },
            .imageExtent = { c->width, c->height, 1 },
        };
    }
}

/* Fill a canvas that nothing is recorded for: with the next uploads */
static bool canvas_upload(Vk *vk, Canvas *c, CanvasInit init,
                          uint8_t **contents)
{
    size_t count = (size_t)c->width * c->height;
    bool all = init == CANVAS_SAVED;
    VkBufferImageCopy part[3];
    VkDeviceSize offset;
    int chunk;
    VkBuffer from;

    if (vk->depths) {
        submit(vk, VK_NULL_HANDLE);     /* only one at a time is noted */
    }
    chunk = arena_take(vk, &vk->staging, count * (all ? CANVAS_BYTES : 4), 16,
                       &offset);
    if (chunk < 0 || (!vk->uploading &&
                      !(vk->uploading = begin(vk, vk->pool, vk->upload)))) {
        return false;
    }
    from = vk->staging.chunk[chunk].buffer;
    *contents = vk->staging.chunk[chunk].map + offset;
    canvas_parts(c, offset, part);
    barrier(vk, vk->upload, c->colour, VK_IMAGE_ASPECT_COLOR_BIT, &unused,
            &copied_to);
    vk->CmdCopyBufferToImage(vk->upload, from, c->colour, copied_to.layout, 1,
                             part);
    barrier(vk, vk->upload, c->colour, VK_IMAGE_ASPECT_COLOR_BIT, &copied_to,
            &pixels);
    if (all) {
        vk->depths = (uint32_t *)(*contents + count * 4);
        vk->depth_count = count;
        barrier(vk, vk->upload, c->depth, DEPTH_ASPECTS, &unused, &copied_to);
        vk->CmdCopyBufferToImage(vk->upload, from, c->depth, copied_to.layout,
                                 2, part + 1);
        barrier(vk, vk->upload, c->depth, DEPTH_ASPECTS, &copied_to,
                &depth_test);
    }
    c->filled = true;
    return true;
}

/* Start recording draws; "depth" NULL: with the depths that there are */
static void begin_drawing(Vk *vk, Canvas *c, const float *depth)
{
    VkRenderingAttachmentInfo attachment = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = c->depth_view, .imageLayout = depth_test.layout,
        .loadOp = depth ? VK_ATTACHMENT_LOAD_OP_CLEAR :
                          VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { c->width, c->height } }, .layerCount = 1,
        .pDepthAttachment = &attachment, .pStencilAttachment = &attachment,
    };
    VkViewport viewport = { 0, 0, c->width, c->height, 0, 1 };

    if (depth) {
        attachment.clearValue.depthStencil.depth =
            *depth >= 0 && *depth <= 1 ? *depth : 1;
    }
    vk->CmdBeginRendering(c->commands, &rendering);
    vk->CmdSetViewport(c->commands, 0, 1, &viewport);
    vk->CmdBindDescriptorSets(c->commands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              vk->layout, USSE_SET_PIXEL, 1, &c->pixel_set, 0,
                              NULL);
}

Canvas *vk_canvas(Vk *vk, unsigned width, unsigned height, float depth,
                  CanvasInit init, uint8_t **contents)
{
    static const VkClearColorValue black = { .uint32 = { 0 } };
    static const VkImageSubresourceRange all = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1
    };
    VkDescriptorImageInfo pixel = { .imageLayout = pixels.layout };
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &pixel,
    };
    unsigned bit = 0;
    Canvas *c = NULL;

    while (bit < 32 && vk->open >> bit & 1) {
        bit++;
    }
    if (vk->lost || bit == 32) {
        return NULL;
    }
    for (Canvas **link = &vk->unused; *link; link = &(*link)->next) {
        if ((*link)->width == width && (*link)->height == height) {
            c = *link;
            *link = c->next;
            break;
        }
    }
    if (!c && !(c = canvas_new(vk, width, height))) {
        return NULL;
    }
    c->next = NULL;
    c->data_count = 0;
    c->sets_left = c->pool_at = 0;
    c->bit = bit;
    c->work = c->seconds = 0;
    c->over = c->filled = false;
    arena_reset(vk, &c->arena, false);
    c->pixel_set = write.dstSet = descriptor_set(vk, c, USSE_SET_PIXEL);
    vk->open |= 1u << bit;
    if (!write.dstSet || !begin(vk, c->pool, c->commands) ||
        (init != CANVAS_CLEAR && !canvas_upload(vk, c, init, contents))) {
        vk_canvas_drop(vk, c);
        return NULL;
    }
    pixel.imageView = c->colour_view;
    vk->UpdateDescriptorSets(vk->device, 1, &write, 0, NULL);
    if (init == CANVAS_CLEAR) {
        /* or a scene would show what another client's has left here */
        barrier(vk, c->commands, c->colour, VK_IMAGE_ASPECT_COLOR_BIT, &unused,
                &cleared);
        vk->CmdClearColorImage(c->commands, c->colour, cleared.layout, &black,
                               1, &all);
        barrier(vk, c->commands, c->colour, VK_IMAGE_ASPECT_COLOR_BIT,
                &cleared, &pixels);
    }
    if (init != CANVAS_SAVED) {
        barrier(vk, c->commands, c->depth, DEPTH_ASPECTS, &unused, &depth_test);
    }
    begin_drawing(vk, c, init == CANVAS_SAVED ? NULL : &depth);
    return c;
}

Data vk_data(Vk *vk, Canvas *c, size_t words)
{
    VkDeviceSize offset, size = (words ? words : 1) * (VkDeviceSize)4;
    Data none = { 0, NULL };
    int chunk;

    if (c->data_count == c->data_size) {
        unsigned bigger = c->data_size ? c->data_size * 2 : 256;
        void *data = bigger > MAX_DATA ? NULL :
                     realloc(c->data, bigger * sizeof(*c->data));

        if (!data) {
            return none;
        }
        c->data = data;
        c->data_size = bigger;
    }
    chunk = size > (256u << 20) ? -1 :
            arena_take(vk, &c->arena, size,
                       vk->storage_align > 16 ? vk->storage_align : 16,
                       &offset);
    if (chunk < 0) {
        return none;
    }
    c->data[c->data_count].chunk = chunk;
    c->data[c->data_count].offset = offset;
    c->data[c->data_count].size = size;
    return (Data) { c->data_count++,
                    (uint32_t *)(c->arena.chunk[chunk].map + offset) };
}

static VkDescriptorBufferInfo buffer_info(const Canvas *c, uint32_t data)
{
    return (VkDescriptorBufferInfo) {
        c->arena.chunk[c->data[data].chunk].buffer, c->data[data].offset,
        c->data[data].size
    };
}

/*
 * Vulkan's numbers of comparisons and stencil operations are the guest's, so
 * they need no table.
 */
_Static_assert(VK_COMPARE_OP_NEVER == 0 && VK_COMPARE_OP_LESS == 1 &&
               VK_COMPARE_OP_EQUAL == 2 && VK_COMPARE_OP_LESS_OR_EQUAL == 3 &&
               VK_COMPARE_OP_GREATER == 4 && VK_COMPARE_OP_NOT_EQUAL == 5 &&
               VK_COMPARE_OP_GREATER_OR_EQUAL == 6 &&
               VK_COMPARE_OP_ALWAYS == 7, "comparisons");
_Static_assert(VK_STENCIL_OP_KEEP == 0 && VK_STENCIL_OP_ZERO == 1 &&
               VK_STENCIL_OP_REPLACE == 2 &&
               VK_STENCIL_OP_INCREMENT_AND_CLAMP == 3 &&
               VK_STENCIL_OP_DECREMENT_AND_CLAMP == 4 &&
               VK_STENCIL_OP_INVERT == 5 &&
               VK_STENCIL_OP_INCREMENT_AND_WRAP == 6 &&
               VK_STENCIL_OP_DECREMENT_AND_WRAP == 7, "stencil operations");

static void stencil_face(Vk *vk, VkCommandBuffer commands,
                         VkStencilFaceFlags face, const StencilFace *f)
{
    vk->CmdSetStencilOp(commands, face, (VkStencilOp)(f->fail & 7),
                        (VkStencilOp)(f->pass & 7),
                        (VkStencilOp)(f->depth_fail & 7),
                        (VkCompareOp)(f->function & 7));
    vk->CmdSetStencilCompareMask(commands, face, f->compare);
    vk->CmdSetStencilWriteMask(commands, face, f->write);
    vk->CmdSetStencilReference(commands, face, f->reference);
}

typedef struct {
    VkPipeline pipeline;
    VkDescriptorSet sets[2];
    VkBuffer indices;
    VkDeviceSize offset;
} Bound;

static void bind_draw(Vk *vk, Canvas *c, const DrawCall *d, const Bound *b)
{
    VkCommandBuffer commands = c->commands;
    bool bias = d->bias_constant != 0 || d->bias_slope != 0;
    float push[8], line = d->line_width;

    vk->CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, b->pipeline);
    vk->CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              vk->layout, 0, 2, b->sets, 0, NULL);
    vk->CmdBindIndexBuffer(commands, b->indices, b->offset,
                           VK_INDEX_TYPE_UINT32);
    memcpy(push, d->scale, 16);
    memcpy(push + 4, d->offset, 16);
    vk->CmdPushConstants(commands, vk->layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                         32, push);
    /*
     * The viewport is not flipped: y points down in both, so clockwise on the
     * screen is clockwise for Vulkan.
     */
    vk->CmdSetFrontFace(commands, VK_FRONT_FACE_CLOCKWISE);
    vk->CmdSetCullMode(commands, d->cull == 1 ? VK_CULL_MODE_FRONT_BIT :
                       d->cull == 2 ? VK_CULL_MODE_BACK_BIT :
                       VK_CULL_MODE_NONE);
    vk->CmdSetDepthTestEnable(commands, d->depth_function != 7 ||
                              d->depth_write);
    vk->CmdSetDepthWriteEnable(commands, d->depth_write);
    vk->CmdSetDepthCompareOp(commands, (VkCompareOp)(d->depth_function & 7));
    vk->CmdSetStencilTestEnable(commands, d->stencil);
    stencil_face(vk, commands, VK_STENCIL_FACE_FRONT_BIT, &d->clockwise);
    stencil_face(vk, commands, VK_STENCIL_FACE_BACK_BIT, &d->counter);
    vk->CmdSetDepthBiasEnable(commands, bias);
    vk->CmdSetDepthBias(commands, d->bias_constant, 0, d->bias_slope);
    line = !vk->wide_lines || line < 1 ? 1 :
           line > vk->max_line ? vk->max_line : line;
    if (line < d->line_width && !vk->thin_lines) {
        vk->thin_lines = true;
        say(vk, SGX_HOST, "Vulkan: lines of %g pixels are %g wide on this "
            "device", d->line_width, line);
    }
    vk->CmdSetLineWidth(commands, line);
}

/* Execute what is recorded, and go on recording. False: no more of this. */
static bool flush(Vk *vk, Canvas *c)
{
    double start = now();

    if (c->over) {
        return false;
    }
    vk->CmdEndRendering(c->commands);
    barrier(vk, c->commands, c->colour, VK_IMAGE_ASPECT_COLOR_BIT, &pixels,
            &pixels);
    barrier(vk, c->commands, c->depth, DEPTH_ASPECTS, &depth_test, &depth_test);
    if (!CHECK(EndCommandBuffer(c->commands)) || !submit(vk, c->commands) ||
        !begin(vk, c->pool, c->commands)) {
        vk->lost = true;        /* there is nothing to record into */
        return false;
    }
    begin_drawing(vk, c, NULL);
    c->work = 0;
    c->seconds += now() - start;
    if (c->seconds > SCENE_SECONDS) {
        say(vk, SGX_HOST, "a scene is given up after %.1f s of drawing: the "
            "rest of it is left out", c->seconds);
        c->over = true;
    }
    return !c->over;
}

/* A part of a draw, in a submission of its own if it is too much for this one */
static bool draw_part(Vk *vk, Canvas *c, const DrawCall *d, const Bound *b,
                      float work, unsigned first, unsigned count, VkRect2D area)
{
    if (c->work > 0 && c->work + work > vk->most_work) {
        if (!flush(vk, c)) {
            return false;
        }
        bind_draw(vk, c, d, b);
    }
    c->work += work;
    vk->CmdSetScissor(c->commands, 0, 1, &area);
    vk->CmdDrawIndexed(c->commands, count, 1, first, 0, 0);
    return true;
}

bool vk_draw(Vk *vk, Canvas *c, const DrawCall *d)
{
    VkDescriptorBufferInfo buffers[4], indices;
    VkDescriptorImageInfo images[USSE_MAX_TEXTURES];
    VkWriteDescriptorSet write[5];
    unsigned corners = d->lines ? 2 : 3, count = d->index_count / corners;
    Bound b;

    if (vk->lost || c->over || d->vertex_secondary >= c->data_count ||
        d->primary >= c->data_count || d->fragment_secondary >= c->data_count ||
        d->indices >= c->data_count) {
        return false;
    }
    buffers[USSE_BINDING_VERTEX_SECONDARY] = buffer_info(c,
                                                         d->vertex_secondary);
    buffers[USSE_BINDING_VERTEX_PRIMARY] = buffer_info(c, d->primary);
    buffers[USSE_BINDING_FRAGMENT_SECONDARY] =
        buffer_info(c, d->fragment_secondary);
    buffers[USSE_BINDING_STATUS] = (VkDescriptorBufferInfo) {
        vk->status.buffer, 0, 256
    };
    indices = buffer_info(c, d->indices);
    b.indices = indices.buffer;
    b.offset = indices.offset;
    b.pipeline = find_pipeline(vk, c, d);
    if (!b.pipeline) {
        return false;
    }
    b.sets[USSE_SET_REGISTERS] = descriptor_set(vk, c, USSE_SET_REGISTERS);
    b.sets[USSE_SET_TEXTURES] = descriptor_set(vk, c, USSE_SET_TEXTURES);
    if (!b.sets[0] || !b.sets[1]) {
        return false;
    }
    for (int i = 0; i < 5; i++) {
        bool texture = i == 4;

        write[i] = (VkWriteDescriptorSet) {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = b.sets[texture ? USSE_SET_TEXTURES : USSE_SET_REGISTERS],
            .dstBinding = texture ? 0 : i,
            .descriptorCount = texture ? d->textures : 1,
            .descriptorType = texture ?
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER :
                              VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = texture ? NULL : &buffers[i],
            .pImageInfo = images,
        };
    }
    for (unsigned i = 0; i < d->textures; i++) {
        images[i] = (VkDescriptorImageInfo) {
            find_sampler(vk, d->sampler[i], d->texture[i]->nearest),
            d->texture[i]->view, sampled.layout
        };
        if (!images[i].sampler) {
            return false;
        }
    }
    vk->UpdateDescriptorSets(vk->device, d->textures ? 5 : 4, write, 0, NULL);
    bind_draw(vk, c, d, &b);
    for (unsigned i = 0; i < d->rectangles; i++) {
        const Rectangle *r = &d->rectangle[i];
        unsigned width = r->right - r->left, height = r->bottom - r->top;
        VkRect2D area = { { r->left, r->top }, { width, height } };
        float row, one, vertices = d->vertex_work * corners;

        if (r->right <= r->left || r->bottom <= r->top || r->left < 0 ||
            r->top < 0) {
            continue;
        }
        row = d->pixel_work * (d->lines ? d->line_width + 1 : width);
        one = row * (d->lines ? width + height : height) + vertices;
        if (one * count <= vk->most_work) {
            if (!draw_part(vk, c, d, &b, one * count, 0, count * corners,
                           area)) {
                return false;
            }
        } else if (one <= vk->most_work || d->lines) {
            unsigned step = one < vk->most_work ? vk->most_work / one : 1;

            for (unsigned k = 0; k < count; k += step) {
                unsigned n = count - k < step ? count - k : step;

                if (!draw_part(vk, c, d, &b, one * n, k * corners, n * corners,
                               area)) {
                    return false;
                }
            }
        } else {
            unsigned step = row < vk->most_work ? vk->most_work / row : 1;

            for (unsigned k = 0; k < count; k++) {
                for (unsigned y = 0; y < height; y += step) {
                    area.offset.y = r->top + y;
                    area.extent.height = height - y < step ? height - y : step;
                    if (!draw_part(vk, c, d, &b, row * area.extent.height +
                                   vertices, k * corners, corners, area)) {
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

/* Draw, then copy "part" of the pixels, or if there are three the depths and
 * stencils too, "size" bytes in all. */
static const uint8_t *read_canvas(Vk *vk, Canvas *c, VkDeviceSize size,
                                  const VkBufferImageCopy *part, unsigned parts,
                                  CanvasResult *result)
{
    VkMemoryBarrier2 to_host = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &to_host,
    };
    VkMappedMemoryRange range = {
        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .size = VK_WHOLE_SIZE,
    };
    bool ok;

    vk->CmdEndRendering(c->commands);
    if (vk->readback.size < size) {
        chunk_free(vk, &vk->readback);
        chunk_new(vk, &vk->readback, size > CHUNK_SIZE ? size : CHUNK_SIZE,
                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
    ok = !vk->lost && vk->readback.map;
    if (!vk->readback.map) {
        no_memory(vk, size);
    }
    if (ok) {
        barrier(vk, c->commands, c->colour, VK_IMAGE_ASPECT_COLOR_BIT, &pixels,
                &copied_from);
        vk->CmdCopyImageToBuffer(c->commands, c->colour, copied_from.layout,
                                 vk->readback.buffer, 1, part);
        if (parts > 1) {
            barrier(vk, c->commands, c->depth, DEPTH_ASPECTS, &depth_test,
                    &copied_from);
            vk->CmdCopyImageToBuffer(c->commands, c->depth, copied_from.layout,
                                     vk->readback.buffer, parts - 1, part + 1);
        }
        vk->CmdPipelineBarrier2(c->commands, &dependency);
        range.memory = vk->readback.memory;
        ok = CHECK(EndCommandBuffer(c->commands)) && submit(vk, c->commands) &&
             CHECK(InvalidateMappedMemoryRanges(vk->device, 1, &range));
    }
    vk_canvas_drop(vk, c);
    *result = vk->result;
    vk->result = (CanvasResult) { 0 };
    return ok ? vk->readback.map : NULL;
}

const uint32_t *vk_canvas_finish(Vk *vk, Canvas *c, Rectangle area,
                                 CanvasResult *result)
{
    unsigned width = area.right - area.left, height = area.bottom - area.top;
    VkBufferImageCopy part = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { area.left, area.top, 0 },
        .imageExtent = { width, height, 1 },
    };

    return (const uint32_t *)read_canvas(vk, c, (VkDeviceSize)width * height * 4,
                                         &part, 1, result);
}

const uint8_t *vk_canvas_save(Vk *vk, Canvas *c, CanvasResult *result)
{
    size_t count = (size_t)c->width * c->height;
    VkBufferImageCopy part[3];
    const uint8_t *data;

    canvas_parts(c, 0, part);
    data = read_canvas(vk, c, count * CANVAS_BYTES, part, 3, result);
    if (data) {
        convert_depths(vk, (uint32_t *)(data + count * 4), count, true);
    }
    return data;
}
