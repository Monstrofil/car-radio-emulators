/*
 * The little of Vulkan that the tests need.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "vk.h"

void vk_check(VkResult r, const char *what)
{
    if (r != VK_SUCCESS) {
        fprintf(stderr, "vulkan: %s: %d\n", what, r);
        exit(3);
    }
}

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
                   have.features.fragmentStoresAndAtomics;
    if (g->interlock) {
        features.fragmentStoresAndAtomics = VK_TRUE;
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
}

void gpu_close(Gpu *g)
{
    vkDestroyCommandPool(g->device, g->pool, NULL);
    vkDestroyDevice(g->device, NULL);
    vkDestroyInstance(g->instance, NULL);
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
                    Memory *state, unsigned states)
{
    VkDescriptorSetLayoutBinding bindings[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo lci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2,
        .pBindings = bindings };
    VkDescriptorSetLayout layout;
    VkPipelineLayoutCreateInfo plci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &layout };
    VkPipelineLayout pipeline_layout;
    VkComputePipelineCreateInfo cpci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main" } };
    VkPipeline pipeline;
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    VkDescriptorPoolCreateInfo dpci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
        .poolSizeCount = 1, .pPoolSizes = &size };
    VkDescriptorPool pool;
    VkDescriptorSetAllocateInfo dai = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1,
        .pSetLayouts = &layout };
    VkDescriptorSet set;
    VkDescriptorBufferInfo bi[2] = { { sa->buffer, 0, VK_WHOLE_SIZE },
                                     { state->buffer, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .descriptorCount = 2,
                               .descriptorType =
                                   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                               .pBufferInfo = bi };
    VkShaderModule module = gpu_shader(g, words, count);
    VkCommandBuffer cmd;

    VK(vkCreateDescriptorSetLayout(g->device, &lci, NULL, &layout));
    VK(vkCreatePipelineLayout(g->device, &plci, NULL, &pipeline_layout));
    cpci.stage.module = module;
    cpci.layout = pipeline_layout;
    VK(vkCreateComputePipelines(g->device, VK_NULL_HANDLE, 1, &cpci, NULL,
                                &pipeline));
    VK(vkCreateDescriptorPool(g->device, &dpci, NULL, &pool));
    dai.descriptorPool = pool;
    VK(vkAllocateDescriptorSets(g->device, &dai, &set));
    w.dstSet = set;
    vkUpdateDescriptorSets(g->device, 1, &w, 0, NULL);

    cmd = gpu_begin(g);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            pipeline_layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cmd, states / STATE_GROUP, 1, 1);
    gpu_submit(g);

    vkDestroyDescriptorPool(g->device, pool, NULL);
    vkDestroyPipeline(g->device, pipeline, NULL);
    vkDestroyPipelineLayout(g->device, pipeline_layout, NULL);
    vkDestroyDescriptorSetLayout(g->device, layout, NULL);
    vkDestroyShaderModule(g->device, module, NULL);
}
