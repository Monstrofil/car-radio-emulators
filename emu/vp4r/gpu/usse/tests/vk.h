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
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
} Image;

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    char name[256];
    bool interlock;
    Image plane, cube;      /* the textures of test_sample */
    VkSampler sampler;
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

/* 6 layers make a cube */
void image_open(Gpu *g, Image *m, unsigned size, unsigned layers,
                VkFormat format, VkImageUsageFlags usage);
void image_close(Gpu *g, Image *m);
void image_barrier(Gpu *g, const Image *m, VkImageLayout from,
                   VkImageLayout to);

/*
 * What the texture of the tests has at "at" (3 floats for the cube): 4x4 texels, or six faces of them,
 * all different in all components, nearest texel, clamped. False: so near to
 * an edge between texels that a GPU may take either.
 */
bool test_sample(bool cube, const float *at, float texel[4]);

/* Run a module of usse_emit(test) on "states" states; every unit has the
 * texture of test_sample. "status": what the module may set to 1 */
void gpu_run_states(Gpu *g, const uint32_t *words, size_t count, Memory *sa,
                    Memory *state, Memory *status, unsigned states);

#endif
