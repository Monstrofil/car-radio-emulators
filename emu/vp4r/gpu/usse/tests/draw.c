/*
 * Draw with translated vertex and fragment programs, and compare every pixel
 * with the interpreter: the interface to the renderer, the order of the
 * components (all of them distinct) and the read of the pixel for blending.
 * The programs are written here.
 *
 *   VK_ICD_FILENAMES=... usse-draw [-o DIRECTORY]
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "../numeric.h"
#include "assemble.h"
#include "vk.h"

#define SIZE            64
#define VERTEX_CODE     0xfe000000u
#define FRAGMENT_CODE   0xf9000000u
#define VERTEX_WORDS    8       /* x y z w, u v, colour, 0 */
#define TEXELS          4
#define CLEARED         0x04030201u

typedef struct {
    const char *name;
    uint64_t code[4];
    unsigned inputs;
    UsseInput input[2];
    bool reads;
    uint32_t colour[2];     /* of the two rectangles, one on the other */
} Case;

static Gpu gpu;
static uint64_t vertex_code[2];
static uint32_t texels[TEXELS * TEXELS];
static const char *keep;

static bool read_vertex(void *opaque, uint32_t address, uint32_t *word)
{
    unsigned n = (address - VERTEX_CODE) / 4;

    (void)opaque;
    *word = n < 4 ? vertex_code[n / 2] >> (n % 2 * 32) : 0;
    return n < 4;
}

static bool read_fragment(void *opaque, uint32_t address, uint32_t *word)
{
    const Case *c = opaque;
    unsigned n = (address - FRAGMENT_CODE) / 4;

    *word = n < 8 ? c->code[n / 2] >> (n % 2 * 32) : 0;
    return n < 8;
}

static uint32_t *translate(const UsseConfig *config, const char *name,
                           size_t *count, UsseReflection *r)
{
    UsseError e;
    uint32_t *words;

    if (!usse_translate(config, &words, count, r, &e)) {
        fprintf(stderr, "%s: %08x: %s\n", name, e.address, e.reason);
        exit(3);
    }
    if (keep) {
        char path[512];
        FILE *f;

        snprintf(path, sizeof(path), "%s/draw-%s-%d.spv", keep, name,
                 config->stage);
        f = fopen(path, "wb");
        if (f) {
            fwrite(words, 4, *count, f);
            fclose(f);
        }
    }
    return words;
}

/* ---- images ---- */

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
} Image;

static void image_open(Image *m, unsigned size, VkFormat format,
                       VkImageUsageFlags usage)
{
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format,
        .extent = { size, size, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage };
    VkMemoryRequirements need;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };

    VK(vkCreateImage(gpu.device, &ici, NULL, &m->image));
    vkGetImageMemoryRequirements(gpu.device, m->image, &need);
    mai.allocationSize = need.size;
    mai.memoryTypeIndex = gpu_memory_type(&gpu, need.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(gpu.device, &mai, NULL, &m->memory));
    VK(vkBindImageMemory(gpu.device, m->image, m->memory, 0));
    vci.image = m->image;
    VK(vkCreateImageView(gpu.device, &vci, NULL, &m->view));
}

static void image_close(Image *m)
{
    vkDestroyImageView(gpu.device, m->view, NULL);
    vkDestroyImage(gpu.device, m->image, NULL);
    vkFreeMemory(gpu.device, m->memory, NULL);
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from,
                    VkImageLayout to)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };

    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &b);
}

/* ---- what is expected ---- */

static bool sample(Cpu *cpu, int state, const float at[2], int lod, float level,
                   float texel[4])
{
    unsigned x = at[0] * TEXELS, y = at[1] * TEXELS;

    (void)cpu;
    (void)level;
    for (int k = 0; k < 4; k++) {
        texel[k] = f32_from_scaled(texels[y * TEXELS + x] >> (8 * k) & 0xff, 0,
                                   1 / 255.0f);
    }
    return state == 0 && lod == 0;
}

static uint32_t expected(const Case *c, const Program *p, const uint32_t *sa,
                         unsigned x, unsigned y)
{
    uint32_t pixel = CLEARED, constants[4];
    UsseError e;

    memcpy(constants, sa, sizeof(constants));
    for (int layer = 0; layer < 2; layer++) {
        uint32_t pa[USSE_MAX_REGS] = { 0 };
        static Cpu cpu;

        for (unsigned n = 0; n < c->inputs; n++) {
            const UsseInput *in = &c->input[n];
            uint32_t v = in->sampled
                         ? texels[y * TEXELS / SIZE * TEXELS + x * TEXELS / SIZE]
                         : c->colour[layer];

            if (in->format == USSE_F32) {       /* a texture coordinate */
                pa[in->reg] = bits_from_f32((x + 0.5f) / SIZE);
                pa[in->reg + 1] = bits_from_f32((y + 0.5f) / SIZE);
                continue;
            }
            for (int k = 0; k < 4; k++) {
                float f = f32_from_scaled(v >> (8 * k) & 0xff, 0, 1 / 255.0f);
                uint32_t *to = &pa[in->reg];

                if (in->format == USSE_U8) {
                    to[0] = v;
                } else if (in->format == USSE_F16) {
                    to[k / 2] |= f16_from_f32(f) << (k % 2 * 16);
                } else if (k < 3) {
                    to[0] |= (v >> (8 * k) & 0xff) << (10 * k);
                } else {
                    to[0] |= v >> 24 << 30;
                    to[1] = v >> 26;
                }
            }
        }
        memset(&cpu, 0, sizeof(cpu));
        cpu.o[0] = pixel;
        cpu.pa = pa;
        cpu.pa_words = USSE_MAX_REGS;
        cpu.sa = constants;
        cpu.sa_words = 4;
        cpu.sample = sample;
        if (!usse_run(p, &cpu, &e)) {
            fprintf(stderr, "%s: %s\n", c->name, e.reason);
            exit(3);
        }
        pixel = cpu.killed ? pixel : cpu.o[0];
    }
    return pixel;
}

/* ---- drawing ---- */

static unsigned draw(const Case *c, Memory *vertices, Memory *constants,
                     Memory *copy, Image *target, Image *texture,
                     VkSampler sampler)
{
    VkDescriptorSetLayoutBinding regs[3] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL } };
    VkDescriptorSetLayoutBinding tex = { 0,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL };
    VkDescriptorSetLayoutBinding pix = { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
        VK_SHADER_STAGE_ALL };
    VkDescriptorSetLayoutCreateInfo lci[3] = {
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 3, .pBindings = regs },
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 1, .pBindings = &tex },
        { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 1, .pBindings = &pix } };
    VkDescriptorSetLayout layouts[3];
    VkPushConstantRange push = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo plci = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3,
        .pSetLayouts = layouts, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push };
    VkPipelineLayout layout;
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 } };
    VkDescriptorPoolCreateInfo dpci = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 3,
        .poolSizeCount = 3, .pPoolSizes = sizes };
    VkDescriptorPool pool;
    VkDescriptorSetAllocateInfo dai = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 3,
        .pSetLayouts = layouts };
    VkDescriptorSet sets[3];
    /* the vertex program's constants are other ones than the fragment's */
    VkDescriptorBufferInfo bi[3] = { { vertices->buffer, 0, VK_WHOLE_SIZE },
                                     { vertices->buffer, 0, VK_WHOLE_SIZE },
                                     { constants->buffer, 0, VK_WHOLE_SIZE } };
    VkDescriptorImageInfo ti = { sampler, texture->view,
                                 VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo pi = { VK_NULL_HANDLE, target->view,
                                 VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint =
                                     VK_PIPELINE_BIND_POINT_GRAPHICS };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                    .subpassCount = 1, .pSubpasses = &sub };
    VkRenderPass pass;
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .width = SIZE, .height = SIZE, .layers = 1 };
    VkFramebuffer framebuffer;
    UsseConfig vc = { .stage = USSE_VERTEX, .address = VERTEX_CODE,
                      .code_base = VERTEX_CODE, .read = read_vertex,
                      .primary_words = VERTEX_WORDS, .varyings = 2,
                      .varying = { { 0, 4, 2, USSE_F32 },
                                   { USSE_SLOT_COLOUR, 6, 4, USSE_U8 } } };
    UsseConfig fc = { .stage = USSE_FRAGMENT, .address = FRAGMENT_CODE,
                      .code_base = FRAGMENT_CODE, .read = read_fragment,
                      .opaque = (void *)c, .inputs = c->inputs,
                      .pixel = USSE_PIXEL_INTERLOCK };
    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport viewport = { 0, 0, SIZE, SIZE, 0, 1 };
    VkRect2D scissor = { { 0, 0 }, { SIZE, SIZE } };
    VkPipelineViewportStateCreateInfo vp = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1,
        .pScissors = &scissor };
    VkPipelineRasterizationStateCreateInfo rs = {
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = {
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkGraphicsPipelineCreateInfo gpci = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms };
    VkPipeline pipeline;
    VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderArea = scissor };
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { SIZE, SIZE, 1 } };
    VkClearColorValue clear = { .uint32 = { CLEARED } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    static const float viewport_constants[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    static const float corner[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 },
                                        { 0, 1 }, { 1, 0 }, { 1, 1 } };
    uint32_t *v = vertices->map, *words;
    const uint32_t *got = copy->map;
    UsseReflection r;
    VkCommandBuffer cmd;
    size_t count;
    unsigned wrong = 0;
    Program program;
    UsseError e;

    memcpy(fc.input, c->input, sizeof(c->input));
    for (int n = 0; n < 12; n++, v += VERTEX_WORDS) {
        const float *k = corner[n % 6];
        float f[6] = { k[0] * 2 - 1, k[1] * 2 - 1, 0.5f, 1, k[0], k[1] };

        memcpy(v, f, sizeof(f));
        v[6] = c->colour[n / 6];
        v[7] = 0;
    }
    for (int n = 0; n < 3; n++) {
        VK(vkCreateDescriptorSetLayout(gpu.device, &lci[n], NULL, &layouts[n]));
    }
    VK(vkCreatePipelineLayout(gpu.device, &plci, NULL, &layout));
    VK(vkCreateDescriptorPool(gpu.device, &dpci, NULL, &pool));
    dai.descriptorPool = pool;
    VK(vkAllocateDescriptorSets(gpu.device, &dai, sets));
    VkWriteDescriptorSet w[3] = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[0],
          .descriptorCount = 3,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = bi },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[1],
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
          .pImageInfo = &ti },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[2],
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
          .pImageInfo = &pi } };
    vkUpdateDescriptorSets(gpu.device, 3, w, 0, NULL);
    VK(vkCreateRenderPass(gpu.device, &rpci, NULL, &pass));
    fci.renderPass = pass;
    VK(vkCreateFramebuffer(gpu.device, &fci, NULL, &framebuffer));

    words = translate(&vc, c->name, &count, &r);
    stages[0].module = gpu_shader(&gpu, words, count);
    free(words);
    words = translate(&fc, c->name, &count, &r);
    stages[1].module = gpu_shader(&gpu, words, count);
    free(words);
    if (r.reads_pixel != c->reads) {
        printf("%s: reads_pixel is wrong\n", c->name);
        wrong++;
    }
    gpci.layout = layout;
    gpci.renderPass = pass;
    VK(vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &gpci, NULL,
                                 &pipeline));

    cmd = gpu_begin(&gpu);
    barrier(cmd, target->image, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdClearColorImage(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1,
                         &all);
    barrier(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    rbi.renderPass = pass;
    rbi.framebuffer = framebuffer;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 3,
                            sets, 0, NULL);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                       viewport_constants);
    vkCmdDraw(cmd, 12, 1, 0, 0);        /* both rectangles in one draw */
    vkCmdEndRenderPass(cmd);
    barrier(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImageToBuffer(cmd, target->image, VK_IMAGE_LAYOUT_GENERAL,
                           copy->buffer, 1, &region);
    gpu_submit(&gpu);

    if (!usse_load(FRAGMENT_CODE, FRAGMENT_CODE, read_fragment, (void *)c,
                   &program, &e)) {
        exit(3);
    }
    for (unsigned y = 0; y < SIZE; y++) {
        for (unsigned x = 0; x < SIZE; x++) {
            uint32_t want = expected(c, &program, constants->map, x, y);

            if (got[y * SIZE + x] != want && !wrong++) {
                printf("%s: pixel %u,%u is %08x, not %08x\n", c->name, x, y,
                       got[y * SIZE + x], want);
            }
        }
    }
    /* without blending the vertex colour must arrive as it is, byte by byte */
    if (!c->reads && c->inputs && c->colour[1] && got[0] != c->colour[1]) {
        printf("%s: components reordered\n", c->name);
        wrong++;
    }
    printf("%-10s first pixel %08x, %u of %u pixels wrong\n", c->name, got[0],
           wrong, SIZE * SIZE);
    usse_unload(&program);
    vkDestroyPipeline(gpu.device, pipeline, NULL);
    vkDestroyShaderModule(gpu.device, stages[0].module, NULL);
    vkDestroyShaderModule(gpu.device, stages[1].module, NULL);
    vkDestroyFramebuffer(gpu.device, framebuffer, NULL);
    vkDestroyRenderPass(gpu.device, pass, NULL);
    vkDestroyDescriptorPool(gpu.device, pool, NULL);
    vkDestroyPipelineLayout(gpu.device, layout, NULL);
    for (int n = 0; n < 3; n++) {
        vkDestroyDescriptorSetLayout(gpu.device, layouts[n], NULL);
    }
    return wrong;
}

int main(int argc, char **argv)
{
    /*
     * Fields: VBW o2 b1 is OR; k is the bank of the destination, 0 r, 1 o,
     * 2 pa; f that of source 1, 2 pa, 3 sa; g2 x1 is an immediate. SOP2: t is
     * the bank of the destination, k and j those of the sources, z and A their
     * numbers, 64 more for C10; g and h the colour factors, 1 and 2 source 1
     * and 2, 3 source 1's alpha; m and i take 1 - factor; a and l the alpha
     * factors, f 1 - factor.
     */
    uint64_t copy = assemble("VBW", "o2 b1 k1 f2 g2 x1 e1");
    uint64_t blend = assemble("SOP2", "t1 k2 j1 g3 h3 m1 a0 f1 l1 i1 e1");
    Case cases[] = {
        { "copy", { copy }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, false, { 0x44332211, 0x88776655 } },
        { "constant", { assemble("VBW", "o2 b1 k1 f3 m1 g2 x1 e1") }, 0,
          { { 0 } }, false, { 0, 0 } },
        { "blend", { blend }, 1,
          { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
              .format = USSE_U8 } }, true, { 0xc0906030, 0x60e0a020 } },
        /* the texel in pa1 times the C10 colour in pa2, into pa0; blended */
        { "texture", { assemble("SOP2", "t2 k2 j2 z1 A66 g2 a2"), blend }, 2,
          { { .slot = 0, .reg = 1, .components = 4, .format = USSE_U8,
              .sampled = true, .unit = 0 },
            { .slot = USSE_SLOT_COLOUR, .reg = 2, .components = 4,
              .format = USSE_C10 } }, true, { 0xff80c040, 0xa0ff20e0 } },
        /* F16x4 to U8x4 */
        { "pack", { assemble("VPCK", "f5 t0 m15 h1 b2 k2 i1 j2 o3"), copy },
          1, { { .slot = USSE_SLOT_COLOUR, .reg = 0, .components = 4,
                 .format = USSE_F16 } }, false, { 0x44332211, 0x99bbddee } },
        /* the program samples: coordinates pa0, state sa0, F32 to r0; pack */
        { "sample", { assemble("SMP", "d1 f3 k1 i3"),
                      assemble("VPCK", "f6 t0 m15 h1 b1 w1 i1 j2 o3 e1") }, 1,
          { { .slot = 0, .reg = 0, .components = 2, .format = USSE_F32 } },
          false, { 0, 0 } },
    };
    static const uint32_t constant[4] = { 0x0c0b0a09, 0xd4c3b2a1, 0, 0 };
    Memory vertices, constants, readback, upload;
    Image target, texture;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    VkSampler sampler;
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { TEXELS, TEXELS, 1 } };
    VkCommandBuffer cmd;
    unsigned wrong = 0;

    if (argc == 3 && !strcmp(argv[1], "-o")) {
        keep = argv[2];
    }
    vertex_code[0] = assemble("VBW", "o2 b1 k1 f2 g2 x1 a7");  /* pa0..7 */
    vertex_code[1] = assemble("EMIT", "t5 e1 k2 d2 c1 b1");
    for (unsigned n = 0; n < TEXELS * TEXELS; n++) {
        texels[n] = 0x10203040u + n * 0x0b070305u;
    }
    gpu_open(&gpu);
    printf("device: %s\n", gpu.name);
    if (!gpu.interlock) {
        printf("no fragment shader interlock: not tested\n");
        gpu_close(&gpu);
        return 0;
    }
    memory_open(&gpu, &vertices, 12 * VERTEX_WORDS * 4,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &constants, sizeof(constant),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memcpy(constants.map, constant, sizeof(constant));
    memory_open(&gpu, &readback, SIZE * SIZE * 4,
                VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    memory_open(&gpu, &upload, sizeof(texels), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    memcpy(upload.map, texels, sizeof(texels));
    image_open(&target, SIZE, VK_FORMAT_R32_UINT,
               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    image_open(&texture, TEXELS, VK_FORMAT_R8G8B8A8_UNORM,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VK(vkCreateSampler(gpu.device, &sci, NULL, &sampler));
    cmd = gpu_begin(&gpu);
    barrier(cmd, texture.image, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyBufferToImage(cmd, upload.buffer, texture.image,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    barrier(cmd, texture.image, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    gpu_submit(&gpu);

    for (unsigned n = 0; n < sizeof(cases) / sizeof(*cases); n++) {
        wrong += draw(&cases[n], &vertices, &constants, &readback, &target,
                      &texture, sampler);
    }
    vkDestroySampler(gpu.device, sampler, NULL);
    image_close(&target);
    image_close(&texture);
    memory_close(&gpu, &vertices);
    memory_close(&gpu, &constants);
    memory_close(&gpu, &readback);
    memory_close(&gpu, &upload);
    gpu_close(&gpu);
    return wrong != 0;
}
