/*
 * The little of Vulkan that the tests need.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "../usse.h"
#include "vk.h"

void vk_check(VkResult r, const char *what)
{
    if (r != VK_SUCCESS) {
        fprintf(stderr, "vulkan: %s: %d\n", what, r);
        exit(3);
    }
}

static void open_textures(Gpu *g);

void gpu_open(Gpu *g)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app };
    const char *layers[] = { "VK_LAYER_KHRONOS_validation" };
    uint32_t n = 1;
    VkPhysicalDeviceProperties props;
    float priority = 1;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT lock = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 have = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &lock };
    VkPhysicalDeviceFeatures features = { 0 };
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueCount = 1,
                                    .pQueuePriorities = &priority };
    const char *extensions[] = { "VK_EXT_fragment_shader_interlock" };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &qci,
                               .pEnabledFeatures = &features };
    VkCommandPoolCreateInfo pci = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VkCommandBufferAllocateInfo cai = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };

    if (!getenv("VK_ICD_FILENAMES")) {      /* not by accident on a real GPU */
        fprintf(stderr, "choose a device with VK_ICD_FILENAMES, for example "
                "/usr/share/vulkan/icd.d/lvp_icd.json\n");
        exit(3);
    }
    if (getenv("USSE_VALIDATION")) {
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = layers;
    }
    VK(vkCreateInstance(&ici, NULL, &g->instance));
    vk_check(vkEnumeratePhysicalDevices(g->instance, &n, &g->physical) < 0,
             "no device");
    if (!n) {
        fprintf(stderr, "vulkan: no device\n");
        exit(3);
    }
    vkGetPhysicalDeviceProperties(g->physical, &props);
    snprintf(g->name, sizeof(g->name), "%s", props.deviceName);
    vkGetPhysicalDeviceFeatures2(g->physical, &have);
    g->interlock = lock.fragmentShaderPixelInterlock &&
                   have.features.fragmentStoresAndAtomics &&
                   have.features.vertexPipelineStoresAndAtomics;
    if (g->interlock) {
        features.fragmentStoresAndAtomics = VK_TRUE;
        features.vertexPipelineStoresAndAtomics = VK_TRUE;
        lock.fragmentShaderSampleInterlock = VK_FALSE;
        lock.fragmentShaderShadingRateInterlock = VK_FALSE;
        dci.pNext = &lock;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = extensions;
    }
    VK(vkCreateDevice(g->physical, &dci, NULL, &g->device));
    vkGetDeviceQueue(g->device, 0, 0, &g->queue);
    VK(vkCreateCommandPool(g->device, &pci, NULL, &g->pool));
    cai.commandPool = g->pool;
    VK(vkAllocateCommandBuffers(g->device, &cai, &g->cmd));
    open_textures(g);
}

void gpu_close(Gpu *g)
{
    vkDestroySampler(g->device, g->sampler, NULL);
    image_close(g, &g->plane);
    image_close(g, &g->cube);
    vkDestroyCommandPool(g->device, g->pool, NULL);
    vkDestroyDevice(g->device, NULL);
    vkDestroyInstance(g->instance, NULL);
}

/* ---- images ---- */

void image_open(Gpu *g, Image *m, unsigned size, unsigned layers,
                VkFormat format, VkImageUsageFlags usage)
{
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = layers == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = { size, size, 1 }, .mipLevels = 1, .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage };
    VkMemoryRequirements need;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE
                                : VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };

    VK(vkCreateImage(g->device, &ici, NULL, &m->image));
    vkGetImageMemoryRequirements(g->device, m->image, &need);
    mai.allocationSize = need.size;
    mai.memoryTypeIndex = gpu_memory_type(g, need.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(g->device, &mai, NULL, &m->memory));
    VK(vkBindImageMemory(g->device, m->image, m->memory, 0));
    vci.image = m->image;
    VK(vkCreateImageView(g->device, &vci, NULL, &m->view));
}

void image_close(Gpu *g, Image *m)
{
    vkDestroyImageView(g->device, m->view, NULL);
    vkDestroyImage(g->device, m->image, NULL);
    vkFreeMemory(g->device, m->memory, NULL);
}

void image_barrier(Gpu *g, const Image *m, VkImageLayout from,
                   VkImageLayout to)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .image = m->image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                              VK_REMAINING_ARRAY_LAYERS } };

    vkCmdPipelineBarrier(g->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &b);
}

/* ---- the texture of the tests ---- */

#define TEXELS          4
#define EDGE            (1 / 32.0f)

/* exact in F16 */
static float texel_at(unsigned face, unsigned x, unsigned y, unsigned c)
{
    unsigned n = (face * TEXELS + y) * TEXELS + x;

    return (n * (2 * c + 3) + 11 * c + 5) % 128 / 128.0f;
}

/* The texel at a coordinate; -1: at an edge, or no number */
static int nearest(float u)
{
    float t = u * TEXELS, edge = floorf(t + 0.5f);

    if (!(fabsf(t) < 1e6f) ||
        (edge > 0 && edge < TEXELS && fabsf(t - edge) < EDGE)) {
        return -1;
    }
    return t < 0 ? 0 : t >= TEXELS ? TEXELS - 1 : (int)t;
}

bool test_sample(bool cube, const float *at, float texel[4])
{
    float u = at[0], v = at[1];
    int face = 0, x, y;

    if (cube) {                     /* Vulkan, "Cube Map Face Selection" */
        float size[3] = { fabsf(at[0]), fabsf(at[1]), fabsf(at[2]) };
        int m = size[2] >= size[0] && size[2] >= size[1] ? 2
                : size[1] >= size[0] ? 1 : 0;
        float sign = at[m] < 0 ? -1 : 1;
        float next = fmaxf(size[(m + 1) % 3], size[(m + 2) % 3]);

        if (!(next < size[m] * (1 - EDGE / 2))) {
            return false;
        }
        u = m == 0 ? -sign * at[2] : m == 1 ? at[0] : sign * at[0];
        v = m == 1 ? sign * at[2] : -at[1];
        u = (u / size[m] + 1) / 2;
        v = (v / size[m] + 1) / 2;
        face = m * 2 + (sign < 0);
    }
    x = nearest(u);
    y = nearest(v);
    for (int c = 0; c < 4; c++) {
        texel[c] = x < 0 || y < 0 ? 0 : texel_at(face, x, y, c);
    }
    return x >= 0 && y >= 0;
}

static void open_textures(Gpu *g)
{
    enum { FACES = 6 };
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    Memory upload;
    float *to;

    VK(vkCreateSampler(g->device, &sci, NULL, &g->sampler));
    memory_open(g, &upload, FACES * TEXELS * TEXELS * 16,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    to = upload.map;
    for (unsigned n = 0; n < FACES * TEXELS * TEXELS * 4; n++) {
        *to++ = texel_at(n / (TEXELS * TEXELS * 4), n / 4 % TEXELS,
                         n / (TEXELS * 4) % TEXELS, n % 4);
    }
    for (int cube = 0; cube < 2; cube++) {
        Image *m = cube ? &g->cube : &g->plane;
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0,
                                  cube ? FACES : 1 },
            .imageExtent = { TEXELS, TEXELS, 1 } };

        image_open(g, m, TEXELS, cube ? FACES : 1,
                   VK_FORMAT_R32G32B32A32_SFLOAT,
                   VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        gpu_begin(g);
        image_barrier(g, m, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdCopyBufferToImage(g->cmd, upload.buffer, m->image,
                               VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        image_barrier(g, m, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        gpu_submit(g);
    }
    memory_close(g, &upload);
}

uint32_t gpu_memory_type(Gpu *g, uint32_t allowed, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties p;

    vkGetPhysicalDeviceMemoryProperties(g->physical, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; i++) {
        if (allowed >> i & 1 &&
            (p.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    fprintf(stderr, "vulkan: no memory of the kind wanted\n");
    exit(3);
}

void memory_open(Gpu *g, Memory *m, VkDeviceSize size, VkBufferUsageFlags use)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = use };
    VkMemoryRequirements need;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

    VK(vkCreateBuffer(g->device, &bci, NULL, &m->buffer));
    vkGetBufferMemoryRequirements(g->device, m->buffer, &need);
    mai.allocationSize = need.size;
    mai.memoryTypeIndex = gpu_memory_type(g, need.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(g->device, &mai, NULL, &m->memory));
    VK(vkBindBufferMemory(g->device, m->buffer, m->memory, 0));
    VK(vkMapMemory(g->device, m->memory, 0, VK_WHOLE_SIZE, 0, &m->map));
    m->size = size;
}

void memory_close(Gpu *g, Memory *m)
{
    vkDestroyBuffer(g->device, m->buffer, NULL);
    vkFreeMemory(g->device, m->memory, NULL);
}

VkShaderModule gpu_shader(Gpu *g, const uint32_t *words, size_t count)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = count * 4, .pCode = words };
    VkShaderModule module;

    VK(vkCreateShaderModule(g->device, &ci, NULL, &module));
    return module;
}

VkCommandBuffer gpu_begin(Gpu *g)
{
    VkCommandBufferBeginInfo bi = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };

    VK(vkResetCommandBuffer(g->cmd, 0));
    VK(vkBeginCommandBuffer(g->cmd, &bi));
    return g->cmd;
}

void gpu_submit(Gpu *g)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                        .pCommandBuffers = &g->cmd };

    VK(vkEndCommandBuffer(g->cmd));
    VK(vkQueueSubmit(g->queue, 1, &si, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(g->queue));
}

void gpu_run_states(Gpu *g, const uint32_t *words, size_t count, Memory *sa,
                    Memory *state, Memory *status, unsigned states)
{
    VkDescriptorSetLayoutBinding bindings[3] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { USSE_BINDING_STATUS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
          VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutBinding units[USSE_MAX_TEXTURES];
    VkDescriptorSetLayoutCreateInfo lci[2] = {
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 3, .pBindings = bindings },
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = USSE_MAX_TEXTURES, .pBindings = units } };
    VkDescriptorSetLayout layout[2];
    VkPipelineLayoutCreateInfo plci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2,
        .pSetLayouts = layout };
    VkPipelineLayout pipeline_layout;
    VkComputePipelineCreateInfo cpci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main" } };
    VkPipeline pipeline;
    VkDescriptorPoolSize size[2] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, USSE_MAX_TEXTURES } };
    VkDescriptorPoolCreateInfo dpci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2,
        .poolSizeCount = 2, .pPoolSizes = size };
    VkDescriptorPool pool;
    VkDescriptorSetAllocateInfo dai = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 2,
        .pSetLayouts = layout };
    VkDescriptorSet set[2];
    VkDescriptorBufferInfo bi[2] = { { sa->buffer, 0, VK_WHOLE_SIZE },
                                     { state->buffer, 0, VK_WHOLE_SIZE } };
    VkDescriptorBufferInfo si = { status->buffer, 0, VK_WHOLE_SIZE };
    VkDescriptorImageInfo ii = { g->sampler, g->plane.view,
                                 VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w[2 + USSE_MAX_TEXTURES];
    VkShaderModule module = gpu_shader(g, words, count);
    VkCommandBuffer cmd;

    for (unsigned u = 0; u < USSE_MAX_TEXTURES; u++) {
        units[u] = (VkDescriptorSetLayoutBinding) { u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
            VK_SHADER_STAGE_COMPUTE_BIT };
    }
    VK(vkCreateDescriptorSetLayout(g->device, &lci[0], NULL, &layout[0]));
    VK(vkCreateDescriptorSetLayout(g->device, &lci[1], NULL, &layout[1]));
    VK(vkCreatePipelineLayout(g->device, &plci, NULL, &pipeline_layout));
    cpci.stage.module = module;
    cpci.layout = pipeline_layout;
    VK(vkCreateComputePipelines(g->device, VK_NULL_HANDLE, 1, &cpci, NULL,
                                &pipeline));
    VK(vkCreateDescriptorPool(g->device, &dpci, NULL, &pool));
    dai.descriptorPool = pool;
    VK(vkAllocateDescriptorSets(g->device, &dai, set));
    w[0] = (VkWriteDescriptorSet) { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set[0], .descriptorCount = 2,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = bi };
    for (unsigned u = 0; u < USSE_MAX_TEXTURES; u++) {
        w[1 + u] = (VkWriteDescriptorSet) {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set[1],
            .dstBinding = u, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &ii };
    }
    w[1 + USSE_MAX_TEXTURES] = (VkWriteDescriptorSet) {
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set[0],
        .dstBinding = USSE_BINDING_STATUS, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &si };
    vkUpdateDescriptorSets(g->device, 2 + USSE_MAX_TEXTURES, w, 0, NULL);

    cmd = gpu_begin(g);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            pipeline_layout, 0, 2, set, 0, NULL);
    vkCmdDispatch(cmd, states / STATE_GROUP, 1, 1);
    gpu_submit(g);

    vkDestroyDescriptorPool(g->device, pool, NULL);
    vkDestroyPipeline(g->device, pipeline, NULL);
    vkDestroyPipelineLayout(g->device, pipeline_layout, NULL);
    vkDestroyDescriptorSetLayout(g->device, layout[0], NULL);
    vkDestroyDescriptorSetLayout(g->device, layout[1], NULL);
    vkDestroyShaderModule(g->device, module, NULL);
}
