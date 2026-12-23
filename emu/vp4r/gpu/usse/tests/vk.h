/*
 * The little of Vulkan that the tests need. Any error ends the program.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_TEST_VK_H
#define USSE_TEST_VK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    char name[256];
    bool interlock;
} Gpu;

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *map;
    VkDeviceSize size;
} Memory;

#define VK(x) vk_check(x, #x)
void vk_check(VkResult r, const char *what);

void gpu_open(Gpu *g);
void gpu_close(Gpu *g);
uint32_t gpu_memory_type(Gpu *g, uint32_t allowed, VkMemoryPropertyFlags want);
void memory_open(Gpu *g, Memory *m, VkDeviceSize size, VkBufferUsageFlags use);
void memory_close(Gpu *g, Memory *m);
VkShaderModule gpu_shader(Gpu *g, const uint32_t *words, size_t count);
VkCommandBuffer gpu_begin(Gpu *g);
void gpu_submit(Gpu *g);

/* Run a module of usse_emit(test) on "states" states */
void gpu_run_states(Gpu *g, const uint32_t *words, size_t count, Memory *sa,
                    Memory *state, unsigned states);

#endif
